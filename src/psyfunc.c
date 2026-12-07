/*
 * Compile-time Python-to-Python calls (psyco_call_pyfunc). When the callee and
 * its argument count are known at compile time, the arguments are bound now,
 * by the binder translated from ceval.c (below), which owns a
 * reference to each value it binds; a binding it can't do is the real call.
 * The callee is then either inlined into the caller (the EInline
 * pseudo-exception swaps po->vlocals) or compiled separately and called with
 * the Psyco calling convention (psyco_call_psyco). Closure code is called this
 * way too: the closure's cells are passed as extra inputs into the
 * free-variable slots, where LOAD_DEREF reads them as the borrowed cells of
 * a frame. They are the virtual closure tuple's items while the function is
 * still the one MAKE_FUNCTION made (comprehensions, local lambdas),
 * constants read now for a constant function (a method, a decorated
 * global), or loaded at run time from func_closure (psyco_call_closure).
 * The code's own cells are made by the binder, as CPython makes them for
 * the call, and are the callee frame's to free.
 * Keyword arguments are bound the same way, from the call's pending
 * keywords (pdictobject.c). Anything else (keyword-only arguments, a
 * **kwargs dict, unknown arity,
 * recursion depth used up) becomes a residual call of the function object,
 * as does a call made while a trace or profile function is set, or while
 * an eval hook other than LeJIT's is installed (tested at run time:
 * call_refused).
 */
#include "psyfunc.h"
#include "returns.h"
#include "Objects/pdictobject.h"
#include "Objects/pfuncobject.h"
#include "Objects/plistobject.h"
#include "Objects/plongobject.h"
#include "Objects/pabstract.h"
#include "Objects/ptupleobject.h"
#include "Objects/punicodeobject.h"
#include "Python/frames.h"
#include "Python/pyruntime.h"
#include "Python/genrecord.h"
#include "generators.h"
#include "Python/pycompiler.h"
#include "codemanager.h"
#include "mergepoints.h"
#include "bytecode.h"
#include "pycodegen.h"
#include "vcompiler.h"
#include "segments.h"
#include "Python/settings.h"
/* le_tracing_test */
#include "mechanisms/tracing.h"
/* le_tstate_load and the recursion count */
#include "mechanisms/tstate.h"
#include "mechanisms/recursion.h"
#include "mechanisms/frames.h"
#if LE_HAS_TSTATE_EVAL_BREAKER
/* ceval's eval_breaker is the running thread's, in its state, and its
   events are its low byte (Python/pyruntime.c, with the handler):
   compiled code loads the thread state and tests that byte */
static inline condition_code_t
le_eval_breaker_test_on(PsycoObject *po, vinfo_t *vts)
{
    condition_code_t cc;
    vinfo_t *vevents =
        psyco_get_field_offset(po, vts, FMUT(DEF_ARRAY(unsigned char, 0)),
                               offsetof(PyThreadState, eval_breaker));
    if (vevents == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, vevents);
    vinfo_decref(vevents, po);
    return cc;
}

static inline condition_code_t
le_eval_breaker_test(PsycoObject *po)
{
    condition_code_t cc;
    vinfo_t *vts = le_tstate_load(po);
    if (vts == NULL)
        return CC_ERROR;
    cc = le_eval_breaker_test_on(po, vts);
    vinfo_decref(vts, po);
    return cc;
}

static inline bool
le_eval_breaker_check(void)
{
    return true;
}
#else
/* ceval's eval_breaker is a 32-bit int at an address fixed for the
   process: compiled code compares it with 0 in place. The
   address and the handler are Python/pyruntime.c's. */

static inline condition_code_t
le_eval_breaker_test(PsycoObject *po)
{
    return psyco_int32_nonzero_at(po, le_eval_breaker_address());
}
/* the same: the thread state 'vts' isn't needed */
static inline condition_code_t
le_eval_breaker_test_on(PsycoObject *po, vinfo_t *vts)
{
    (void)vts;
    return le_eval_breaker_test(po);
}

/* at start-up */
static inline bool
le_eval_breaker_check(void)
{
    return le_eval_breaker_address() != NULL;
}
#endif

/***************************************************************/
/***   Frame and arguments building                            ***/
/***************************************************************/

static void
fix_run_time_args(PsycoObject *po, vinfo_array_t *target,
                  vinfo_array_t *source, RunTimeSource *sources)
{
    int i = target->count;
    extra_assert(target->count <= source->count);
    while (i--) {
        vinfo_t *a = source->items[i];
        if (a != NULL && a->tmp != NULL) {
            vinfo_t *b = a->tmp;
            if (is_runtime(a->source)) {
                if (target->items[i] == NULL)
                    continue; /* item was removed by psyco_simplify_array() */
                if (sources != NULL) {
                    int argc =
                        (po->stack_depth - INITIAL_STACK_DEPTH) / sizeof(long);
                    sources[argc] = a->source;
                }
                po->stack_depth += sizeof(long);
                /* arguments get borrowed references */
                b->source = RunTime_NewStack(po->stack_depth, false, false);
            }
            extra_assert(b == target->items[i]);
            a->tmp = NULL;
            if (a->array != NullArray)
                fix_run_time_args(po, b->array, a->array, sources);
        }
    }
}

struct fncall_arg_s {
    PyCodeObject *co;
    co_report_t *merge_points;
    /* the callee frame's vlocals up to its stack: globals, builtins, the
       bound locals (a known NULL where unbound), the code's own cells and
       the free cells, then any extra slots; each item owned */
    vinfo_array_t *inputvinfos;
    int po_size;
};

/* What LeJIT's frames support, tested before anything is emitted: free
   variables only when the caller has the cells (psyco_call_pyfunc), and
   a function's code, not module code made into a function, whose frame
   has its globals as its locals mapping */
static bool
fncall_init(struct fncall_arg_s *fncall, PyCodeObject *co, int nfrees)
{
    if (le_code_nfrees(co) != nfrees || !(co->co_flags & CO_OPTIMIZED)) {
        return false;
    }
    fncall->co = co;
    fncall->merge_points = psyco_get_merge_points(co);
    return fncall->merge_points != NULL;
}

/* The frame's own cells, as CPython makes them for a call: a cell
   starts with its argument's value, if it is one, else empty. Where the
   cell has a slot of its own (ceval.c:_PyEval_EvalCodeWithName), the
   argument's slot is left unbound; where it is the argument's slot
   (MAKE_CELL), it holds the cell. False on an error. */
static bool
bind_cells(PsycoObject *po, PyCodeObject *co, vinfo_t **f_localsplus)
{
    int i;
    for (i = 0; i < le_code_ncells(co); i++) {
        int slot = le_code_cell_slot(co, i), arg = le_code_cell_arg(co, i);
        vinfo_t *start = arg >= 0 ? f_localsplus[arg] : NULL;
        vinfo_t *cell;
        if (start != NULL)
            cell = psyco_generic_call(po, PyCell_New,
                                      CfCommonNewRefPyObject | CfNoPython, "v",
                                      start);
        else
            cell = psyco_generic_call(po, PyCell_New,
                                      CfCommonNewRefPyObject | CfNoPython, "l",
                                      (long)0);
        if (cell == NULL)
            return false;
        if (arg >= 0 && arg != slot) {
            vinfo_decref(f_localsplus[arg], po);
            f_localsplus[arg] = NULL;
        }
        vinfo_xdecref(f_localsplus[slot], po);
        f_localsplus[slot] = cell;
    }
    return true;
}

/* the most keyword arguments a call's **kwargs takes when it is compiled;
   more is the real call */
#define LE_MAX_KEYWORDS_LEFT 16

/* The parameter a keyword argument named 'name' binds, as ceval's binder
   finds it: among those after the positional-only ones, the same object
   first, then an equal string (both are exact str constants, so comparing
   runs no code). -1 for none. */
static Py_ssize_t
keyword_slot(PyCodeObject *co, PyObject *name)
{
    Py_ssize_t i, total_args = co->co_argcount + co->co_kwonlyargcount;
#if LE_HAS_CODE_POSONLY_ARGS
    Py_ssize_t first = co->co_posonlyargcount;
#else
    Py_ssize_t first = 0;
#endif
    for (i = first; i < total_args; i++)
        if (le_code_local_name(co, (int)i) == name)
            return i;
    for (i = first; i < total_args; i++)
        if (PyUnicode_Compare(le_code_local_name(co, (int)i), name) == 0)
            return i;
    return -1;
}

/* the parameters of 'co' a keyword can name, after the first 'npos' that
   positional arguments fill: [*base, total) */
static Py_ssize_t
keyword_params_left(PyCodeObject *co, Py_ssize_t npos, Py_ssize_t *base)
{
    Py_ssize_t total_args = co->co_argcount + co->co_kwonlyargcount;
#if LE_HAS_CODE_POSONLY_ARGS
    Py_ssize_t first = co->co_posonlyargcount;
#else
    Py_ssize_t first = 0;
#endif
    if (npos > co->co_argcount)
        npos = co->co_argcount;
    *base = npos > first ? npos : first;
    return total_args - *base;
}

/* a new dict of the items of 'd' before the one PyDict_Next stepped to
   'end' over */
static PyObject *
dict_of_first(PyObject *d, Py_ssize_t end)
{
    PyObject *first = PyDict_New(), *key, *value;
    Py_ssize_t pos = 0;
    if (first == NULL)
        return NULL;
    while (PyDict_Next(d, &pos, &key, &value) && pos < end) {
        if (PyDict_SetItem(first, key, value) < 0) {
            Py_DECREF(first);
            return NULL;
        }
    }
    return first;
}

/* a bit for each hash a parameter of 'co' that a keyword can name has
   (keyword_slot), by its low six bits: a key whose bit is clear names
   none of them, as equal strings have equal hashes */
static unsigned long
keyword_hash_bits(PyCodeObject *co)
{
    Py_ssize_t i, total_args = co->co_argcount + co->co_kwonlyargcount;
#if LE_HAS_CODE_POSONLY_ARGS
    Py_ssize_t first = co->co_posonlyargcount;
#else
    Py_ssize_t first = 0;
#endif
    unsigned long bits = 0;
    for (i = first; i < total_args; i++) {
        Py_hash_t h = PyObject_Hash(le_code_local_name(co, (int)i));
        if (h == -1) {
            PyErr_Clear();
            return ~0UL;
        }
        bits |= 1UL << (h & 63);
    }
    return bits;
}

/* The keyword arguments of an f(*a, **d) call of the function 'func',
   whose code 'co' was compiled with 'npos' positional arguments, bound as
   ceval's binder binds them: out[i] gets the parameter base + i
   (keyword_params_left) from the exact dict 'd', or its default from
   'func', then, where co takes **kwargs, a dict of the rest, in d's
   order: d itself where 'own' (the call site made d, so nothing else
   holds it) and every key is left over, else a new one; 'bits' is
   keyword_hash_bits(co). Each a new reference. 1 when bound; 0 where ceval's
   binder raises, or would compare a key that isn't an exact str by running
   code: every out[] is then None, and the real call follows; -1 on an error.
   No code runs: the keys are exact str. */
static int
bind_dict(PyObject *func, PyCodeObject *co, long npos, PyObject *d, long own,
          unsigned long bits, PyObject **out)
{
    Py_ssize_t base, nleft = keyword_params_left(co, npos, &base);
    Py_ssize_t i, j, pos = 0, total_args = base + nleft;
#if LE_HAS_CODE_POSONLY_ARGS
    Py_ssize_t first = co->co_posonlyargcount;
#else
    Py_ssize_t first = 0;
#endif
    bool varkw = (co->co_flags & CO_VARKEYWORDS) != 0;
    /* d becomes **kwargs while every key seen so far is left over */
    bool keep = own && varkw;
    PyObject *key, *value, *rest = NULL;
    int r = 0;
    for (i = 0; i < nleft; i++) out[i] = NULL;
    if (varkw && !keep && (rest = PyDict_New()) == NULL) {
        r = -1;
        goto fail;
    }
    while (PyDict_Next(d, &pos, &key, &value)) {
        Py_hash_t hash;
        if (!PyUnicode_CheckExact(key))
            goto fail;
        /* names are unique, so one pass finds what ceval's two (the same
           object, then an equal string) find; a key in a dict has its hash
           cached, and differing cached hashes are differing strings */
        hash = ((PyASCIIObject *)key)->hash;
        /* a clear bit: the key names no parameter */
        j = hash != -1 && !(bits & (1UL << (hash & 63))) ? total_args : first;
        for (; j < total_args; j++) {
            PyObject *name = le_code_local_name(co, (int)j);
            Py_hash_t h = ((PyASCIIObject *)name)->hash;
            if (name == key || ((h == hash || h == -1 || hash == -1) &&
                                le_unicode_eq(name, key)))
                break;
        }
        if (j < base)
            goto fail; /* multiple values */
        if (j < total_args) {
            if (keep) {
                /* a parameter: the keys before it are the rest */
                if ((rest = dict_of_first(d, pos)) == NULL) {
                    r = -1;
                    goto fail;
                }
                keep = false;
            }
            Py_INCREF(value);
            out[j - base] = value;
        }
        else if (keep)
            continue;
        else if (rest == NULL)
            goto fail; /* unexpected, or positional-only */
        else if (PyDict_SetItem(rest, key, value) < 0) {
            r = -1;
            goto fail;
        }
    }
    for (i = 0; i < nleft; i++) {
        if (out[i] != NULL)
            continue;
        j = base + i;
        if (j < co->co_argcount) {
            PyObject *defs = PyFunction_GET_DEFAULTS(func);
            Py_ssize_t m =
                co->co_argcount - (defs == NULL ? 0 : PyTuple_GET_SIZE(defs));
            if (j < m)
                goto fail; /* missing */
            value = PyTuple_GET_ITEM(defs, j - m);
        }
        else {
            PyObject *kwdefs = PyFunction_GET_KW_DEFAULTS(func);
            value = kwdefs == NULL
                        ? NULL
                        : PyDict_GetItemWithError(
                              kwdefs, le_code_local_name(co, (int)j));
            if (value == NULL) {
                if (PyErr_Occurred())
                    r = -1;
                goto fail; /* missing */
            }
        }
        Py_INCREF(value);
        out[i] = value;
    }
    if (keep) {
        Py_INCREF(d);
        rest = d;
    }
    if (varkw)
        out[nleft] = rest;
    return 1;

fail:
    for (i = 0; i < nleft; i++) {
        Py_XDECREF(out[i]);
        Py_INCREF(Py_None);
        out[i] = Py_None;
    }
    if (varkw) {
        Py_XDECREF(rest);
        Py_INCREF(Py_None);
        out[nleft] = Py_None;
    }
    return r;
}

/* bind_dict's constants, in one block its compiled caller's owner holds,
   so that the call takes no stack arguments, which would sit where the
   caller's frame base goes (x64/iencoding.h:FRAME_BASE_OFFSET) */
typedef struct {
    PyCodeObject *co;
    long npos, own;
    unsigned long bits;
} bind_dict_consts_t;

static int
cimpl_bind_dict(PyObject *func, const bind_dict_consts_t *k, PyObject *d,
                PyObject **out)
{
    return bind_dict(func, k->co, k->npos, d, k->own, k->bits, out);
}

/* the arguments' part of ceval.c:_PyEval_EvalCodeWithName: -1 where it
   needs the real call, -2 on an error */
DEFINEFN
int
_PsycoEval_EvalCodeWithName(PsycoObject *po, PyObject *_co,
                            vinfo_t **f_localsplus, vinfo_t **args,
                            Py_ssize_t argcount, PyObject *kwnames,
                            vinfo_t **kwargs, vinfo_t *kwdict, vinfo_t **defs,
                            Py_ssize_t defcount, PyObject *kwdefs,
                            vinfo_t **closure, enum bind_make make)
{
    PyCodeObject *co = (PyCodeObject *)_co;
    Py_ssize_t total_args = co->co_argcount + co->co_kwonlyargcount;
    vinfo_t **fastlocals = f_localsplus;
    Py_ssize_t i, n, m, missing;
    vinfo_t *x;
    /* the keyword arguments **kwargs takes, made last, once the binding is
       known not to need the real call */
    Py_ssize_t left[LE_MAX_KEYWORDS_LEFT], nleft = 0;

    n = argcount > co->co_argcount ? co->co_argcount : argcount;
    for (i = 0; i < n; i++) {
        x = args[i];
        vinfo_incref(x);
        vinfo_xdecref(fastlocals[i], po);
        fastlocals[i] = x;
    }
    if (co->co_flags & CO_VARARGS) {
        vinfo_t *u;
        if (argcount - n > 15)
            return -1; /* a PyTuple_Type of more than CT_TUPLE_LOAD_SIZE_LIMIT
                          items: the real call */
        u = PsycoTuple_New(argcount - n, NULL);
        vinfo_xdecref(fastlocals[total_args], po);
        fastlocals[total_args] = u;
        for (i = n; i < argcount; i++) {
            x = args[i];
            vinfo_incref(x);
            PsycoTuple_GET_ITEM(u, i - n) = x;
        }
    }
    if (kwnames != NULL) {
        Py_ssize_t k;
        for (k = 0; k < PyTuple_GET_SIZE(kwnames); k++) {
            Py_ssize_t j = keyword_slot(co, PyTuple_GET_ITEM(kwnames, k));
            if (j < 0) {
                /* unexpected, or positional-only: into **kwargs, else the
                   real call */
                if (!(co->co_flags & CO_VARKEYWORDS) ||
                    nleft == LE_MAX_KEYWORDS_LEFT) {
                    return -1;
                }
                left[nleft++] = k;
                continue;
            }
            if (fastlocals[j] != NULL) {
                return -1; /* multiple values: the real call */
            }
            x = kwargs[k];
            vinfo_incref(x);
            fastlocals[j] = x;
        }
    }
    if (argcount > co->co_argcount && !(co->co_flags & CO_VARARGS)) {
        return -1; /* too_many_positional: the real call */
    }
    if (argcount < co->co_argcount) {
        m = co->co_argcount - defcount;
        missing = 0;
        for (i = argcount; i < m; i++) {
            if (fastlocals[i] == NULL) {
                missing++;
            }
        }
        if (missing) {
            return -1; /* missing_arguments: the real call */
        }
        for (i = n > m ? n - m : 0; i < defcount; i++) {
            if (fastlocals[m + i] == NULL) {
                x = defs[i];
                vinfo_incref(x);
                fastlocals[m + i] = x;
            }
        }
    }
    if (co->co_kwonlyargcount > 0) {
        for (i = co->co_argcount; i < total_args; i++) {
            PyObject *def;
            if (fastlocals[i] != NULL) {
                continue;
            }
            if (kwdefs == NULL) {
                return -1; /* the defaults aren't known: the real call */
            }
            /* only exact str keys: the lookup runs no code */
            def = PyDict_GetItemWithError(kwdefs,
                                          le_code_local_name(co, (int)i));
            if (def == NULL) {
                /* missing_arguments: the real call */
                return PyErr_Occurred() ? -2 : -1;
            }
            Py_INCREF(def);
            fastlocals[i] =
                vinfo_new(CompileTime_NewSk(sk_new((long)def, SkFlagPyObj)));
        }
    }
    if (co->co_flags & CO_VARKEYWORDS) {
        /* a new dict, as CPython makes for every call, in the call's order */
        Py_ssize_t slot = total_args + ((co->co_flags & CO_VARARGS) ? 1 : 0);
        vinfo_t *d;
        if (kwdict != NULL) {
            vinfo_incref(kwdict);
            d = kwdict;
        }
        else {
            d = psyco_generic_call(po, PyDict_New, CfCommonNewRefPyObject, "");
            if (d == NULL) {
                return -2;
            }
            for (i = 0; i < nleft; i++) {
                if (!PsycoDict_SetItemC(po, d,
                                        PyTuple_GET_ITEM(kwnames, left[i]),
                                        kwargs[left[i]])) {
                    vinfo_decref(d, po);
                    return -2;
                }
            }
        }
        vinfo_xdecref(fastlocals[slot], po);
        fastlocals[slot] = d;
    }
    if (make != BIND_PARAMS && !bind_cells(po, co, f_localsplus)) {
        return -2;
    }
    for (i = 0; i < le_code_nfrees(co); i++) {
        x = closure[i];
        vinfo_incref(x);
        f_localsplus[le_code_free_slot(co, (int)i)] = x;
    }
    return 0;
}

/* the parameters of 'co': its positional and keyword-only ones, then
 *args and **kwargs where it takes them, its first locals */
static int
code_nparams(PyCodeObject *co)
{
    return co->co_argcount + co->co_kwonlyargcount +
           ((co->co_flags & CO_VARARGS) ? 1 : 0) +
           ((co->co_flags & CO_VARKEYWORDS) ? 1 : 0);
}

/* The frame's locals from its parameters' values already bound, 'params'
   (bound_params), with its own cells made and its free cells, as the
   binder leaves them: 0, or -2 on an error */
static int
bind_given_params(PsycoObject *po, PyCodeObject *co, vinfo_t **f_localsplus,
                  vinfo_t **params, vinfo_t **closure)
{
    int i;
    for (i = 0; i < code_nparams(co); i++) {
        vinfo_incref(params[i]);
        f_localsplus[i] = params[i];
    }
    if (!bind_cells(po, co, f_localsplus))
        return -2;
    for (i = 0; i < le_code_nfrees(co); i++) {
        vinfo_incref(closure[i]);
        f_localsplus[le_code_free_slot(co, i)] = closure[i];
    }
    return 0;
}

/* The callee frame's locals: the call's arguments (keyword ones named by
   'kwnames', or none), defaults, cells and free variables bound as
   _PyEval_EvalCodeWithName binds them (the translated binder), and the
   'nextra' values of 'extra' after them. 'make' says what is made (enum
   bind_make); 'kwdict', if not NULL, is the **kwargs made at run time
   (dict_keywords). 0 when that binding needs the real call: a wrong count
   or a keyword it doesn't take (whose TypeError's wording CPython's own
   call gives), or more extra positional arguments than a virtual tuple
   holds; -1 on an error. */
static int
fncall_bind(struct fncall_arg_s *fncall, PsycoObject *po, vinfo_t *vglobals,
            vinfo_t *vbuiltins, vinfo_t **argarray, int argcount,
            PyObject *kwnames, vinfo_t **kwargs, vinfo_t *kwdict,
            vinfo_t **defarray, int defcount, PyObject *kwdefs,
            vinfo_t **frees, int nextra, vinfo_t **extra, enum bind_make make)
{
    PyCodeObject *co = fncall->co;
    int i, nlocals = le_code_nlocals(co), nslots = le_code_nlocalsplus(co);
    vinfo_array_t *a = array_new(INDEX_LOC_LOCALS_PLUS + nslots + nextra);
    vinfo_t **locals = a->items + INDEX_LOC_LOCALS_PLUS;
    int bound;

    vinfo_incref(vglobals);
    a->items[INDEX_LOC_GLOBALS] = vglobals;
    vinfo_incref(vbuiltins);
    a->items[INDEX_LOC_BUILTINS] = vbuiltins;
    if (po->vlocals.count > INDEX_LOC_SEGMENT && LOC_SEGMENT != NULL) {
        vinfo_incref(LOC_SEGMENT);
        a->items[INDEX_LOC_SEGMENT] = LOC_SEGMENT;
    }
    if (make == BIND_GIVEN) {
        psyco_assert(argcount == code_nparams(co));
        bound = bind_given_params(po, co, locals, argarray, frees);
    }
    else
        bound = _PsycoEval_EvalCodeWithName(
            po, (PyObject *)co, locals, argarray, argcount, kwnames, kwargs,
            kwdict, defarray, defcount, kwdefs, frees, make);
    if (bound < 0) {
        array_delete(a, po);
        return bound == -1 ? 0 : -1;
    }
    /* LeJIT's unbound local is a known NULL, as LOAD_FAST tests it */
    for (i = 0; i < nlocals; i++)
        if (locals[i] == NULL)
            locals[i] = psyco_vi_Zero();
    for (i = 0; i < nextra; i++) {
        vinfo_incref(extra[i]);
        locals[nslots + i] = extra[i];
    }
    fncall->inputvinfos = a;
    fncall->po_size =
        INDEX_LOC_LOCALS_PLUS + co->co_stacksize + nslots + nextra;
    return 1;
}

PSY_INLINE void
fncall_finish_store(struct fncall_arg_s *fncall, PsycoObject *po)
{
    array_release(fncall->inputvinfos);

    /* store the code object */
    /* borrowed: the code object's record owns its compiled code, so an
       owned reference here would be a cycle through the code object.
       Whenever this code can run, something else holds the code: the frame
       the eval hook was given, or the caller's promotion cache, which keeps
       every function it switched on */
    po->pr.co = fncall->co;
    pyc_data_build(po, fncall->merge_points);
}

/* moves the bound locals into the frame's vlocals (the array keeps only
   its storage, for array_release); the rest of vlocals is the currently
   empty stack, NULL from array_new() */
static void
fncall_store_arguments(struct fncall_arg_s *fncall, vinfo_t **vlocals)
{
    vinfo_array_t *a = fncall->inputvinfos;
    memcpy(vlocals, a->items, a->count * sizeof(vinfo_t *));
}

/* The cells and the **kwargs dict the binder made are the callee's, which
   frees them with its other locals, in CPython's order
   (pycompiler.c:exit_function): the
   reference goes from the caller's value, so that releasing it emits
   nothing, to the callee's argument. The caller's value goes as the bound
   locals do, before the call is emitted; nothing emitted in between uses
   its register, which the call pushes (psyco_call_psyco). */
static void
give_slot(struct fncall_arg_s *fncall, vinfo_array_t *callee, int slot)
{
    int k = INDEX_LOC_LOCALS_PLUS + slot;
    vinfo_t *mine = fncall->inputvinfos->items[k];
    vinfo_t *theirs = callee->items[k];
    if (mine != NULL && theirs != NULL && has_rtref(mine->source) &&
        is_runtime(theirs->source)) {
        mine->source = remove_rtref(mine->source);
        theirs->source = add_rtref(theirs->source);
    }
}
static void
give_cells(struct fncall_arg_s *fncall, vinfo_array_t *callee)
{
    PyCodeObject *co = fncall->co;
    int i;
    for (i = 0; i < le_code_ncells(co); i++)
        give_slot(fncall, callee, le_code_cell_slot(co, i));
    if (co->co_flags & CO_VARKEYWORDS)
        give_slot(fncall, callee,
                  co->co_argcount + co->co_kwonlyargcount +
                      ((co->co_flags & CO_VARARGS) ? 1 : 0));
}

/* Build a PsycoObject "frame" corresponding to the call of a Python
   function.  If 'sources!=NULL', it is set to an array of the sources of
   the values that must be pushed to make the call. The bound locals are
   the caller's values, released in 'caller' once copied. */
static PsycoObject *
psyco_build_frame(PsycoObject *caller, struct fncall_arg_s *fncall,
                  int recursion, RunTimeSource **sources)
{
    /* build a "frame" in a PsycoObject according to the given code object. */
    vinfo_array_t *arraycopy;
    PsycoObject *po;
    int rtcount;
    RunTimeSource *source1;

    po = PsycoObject_New(fncall->po_size);
    po->stack_depth = INITIAL_STACK_DEPTH;
    po->vlocals.count = fncall->po_size;
    INIT_PROCESSOR_PSYCOOBJECT(po);
    po->pr.auto_recursion = AUTO_RECURSION(recursion);
    /* a call from code on a generator's segment runs on the thread's
       stack (x64/iencoding.c:switch_to_thread): only frames inlined in
       that code are compiled for the segment */
    if (fncall->inputvinfos->items[INDEX_LOC_SEGMENT] != NULL) {
        vinfo_decref(fncall->inputvinfos->items[INDEX_LOC_SEGMENT], caller);
        fncall->inputvinfos->items[INDEX_LOC_SEGMENT] = NULL;
    }

    /* duplicate the inputvinfos. If two arguments share some common part, they
       will also share it in the copy. */
    clear_tmp_marks(fncall->inputvinfos);
    arraycopy = array_new(fncall->inputvinfos->count);
    duplicate_array(arraycopy, fncall->inputvinfos);

    /* simplify arraycopy in the sense of psyco_simplify_array() */
    rtcount = psyco_simplify_array(arraycopy, NULL);

    /* all run-time arguments or argument parts must be corrected: in the
       input vinfo_t's they have arbitrary sources, but in the new frame's
       sources they will have to be fetched from the machine stack, where
       the caller will have pushed them. */
    if (sources != NULL) {
        source1 = PyMem_NEW(RunTimeSource, rtcount);
        if (source1 == NULL && rtcount > 0)
            OUT_OF_MEMORY();
        *sources = source1;
    }
    else
        source1 = NULL;
    fix_run_time_args(po, arraycopy, fncall->inputvinfos, source1);
    give_cells(fncall, arraycopy);
    array_delete(fncall->inputvinfos, caller);
    fncall->inputvinfos = arraycopy;

    /* initialize po->vlocals */
    fncall_store_arguments(fncall, po->vlocals.items);
    fncall_finish_store(fncall, po);

    /* set up the CALL return address */
    /* the caller's frame base, then the return address */
    po->stack_depth += 2 * sizeof(long);
    LOC_CONTINUATION =
        vinfo_new(RunTime_NewStack(po->stack_depth, false, false));
    return po;
}

/* LOC_INLINE_FUNC for a call of 'vfunc' (Python/pycheader.h) */
static long
inline_func_item(PsycoObject *po, vinfo_t *vfunc)
{
    int i;
    if (vfunc == NULL)
        return 0;
    if (is_compiletime(vfunc->source))
        return CompileTime_Get(vfunc->source)->value;
    if (!is_runtime(vfunc->source))
        return 0;
    for (i = 0; i < po->vlocals.count; i++)
        if (po->vlocals.items[i] == vfunc)
            return ((long)i << 1) | 1;
    return 0;
}

/* a fixed constant for LOC_INLINE_CONT's array (Python/pycheader.h) */
static vinfo_t *
fixed_item(long value)
{
    return vinfo_new(CompileTime_NewSk(sk_new(value, SkFlagFixed)));
}

/* LOC_INLINE_CONT: the instruction's tail and the step, if any */
static vinfo_t *
inline_cont_new(long tail, struct inline_step_s *step)
{
    int i, n = step != NULL ? step->nsaved : 0;
    vinfo_t *v = vinfo_new(SOURCE_NOT_IMPORTANT);
    v->array = array_new(LE_CONT_SAVED + n);
    v->array->items[LE_CONT_TAIL] = fixed_item(tail);
    v->array->items[LE_CONT_STEP] =
        fixed_item(step != NULL ? (long)step->fn : 0);
    v->array->items[LE_CONT_STEP_NO] = fixed_item(step != NULL ? step->no : 0);
    for (i = 0; i < n; i++) {
        vinfo_incref(step->saved[i]);
        v->array->items[LE_CONT_SAVED + i] = step->saved[i];
    }
    return v;
}

/* Moves the bound locals into an EInline pseudo-exception, which the main
   loop compiles the body from (pycompiler.c); the body's result returns
   into the calling instruction, whose tail is 'tail' (pr.inline_tail),
   through 'step' if not NULL. NULL. */
static vinfo_t *
call_with_inline_frame(PsycoObject *po, struct fncall_arg_s *fncall,
                       vinfo_t *vfunc, int tail, struct inline_step_s *step)
{
    vinfo_t *v = vinfo_new(SOURCE_NOT_IMPORTANT);
    long cont = tail;
    if (po->pr.python_call)
        cont |= LE_INLINE_CONT_PYTHON;
    if (po->pr.proxy_write)
        cont |= LE_INLINE_CONT_PROXY;
    if (po->blocking_call)
        cont |= LE_INLINE_CONT_BLOCKING;
    v->array = array_new(TOTAL_LOC_INLINE + fncall->po_size);
    v->array->items[LOC_INLINE_CO] =
        vinfo_new(CompileTime_New((long)fncall->co)); /* borrowed, as above */
    /* borrowed: the constant the call knows it by holds it, or the
       caller's stack does */
    v->array->items[LOC_INLINE_FUNC] = fixed_item(inline_func_item(po, vfunc));
    v->array->items[LOC_INLINE_CONT] = inline_cont_new(cont, step);
    fncall_store_arguments(fncall, v->array->items + TOTAL_LOC_INLINE);
    array_release(fncall->inputvinfos);
    PycException_Raise(po, vinfo_new(VirtualTime_New(&EInline)), v);
    return NULL;
}

DEFINEFN
vinfo_t *
psyco_call_with_step(PsycoObject *po, PyObject *f, vinfo_t *self,
                     vinfo_t **args, int n, struct inline_step_s *step,
                     bool inline_ok)
{
    vinfo_t *vf, *targs, *r;
    int i;
    targs = PsycoTuple_New(n + 1, NULL);
    vinfo_incref(self);
    PsycoTuple_GET_ITEM(targs, 0) = self;
    for (i = 0; i < n; i++) {
        vinfo_incref(args[i]);
        PsycoTuple_GET_ITEM(targs, i + 1) = args[i];
    }
    Py_INCREF(f);
    vf = vinfo_new(CompileTime_NewSk(sk_new((long)f, SkFlagPyObj)));
    /* the step goes with the tail to the call that takes it */
    if (inline_ok && po->pr.inline_tail != 0)
        po->pr.inline_step = step;
    r = pfunction_simple_call(po, vf, f, targs, NULL,
                              inline_ok && po->pr.inline_tail != 0);
    po->pr.inline_step = NULL;
    vinfo_decref(vf, po);
    vinfo_decref(targs, po);
    if (r == NULL)
        return NULL;
    return step->fn(po, r, step->no, step->saved, false);
}

DEFINEFN
vinfo_t *
psyco_inline_continue(PsycoObject *po, vinfo_t *cont, vinfo_t *r)
{
    vinfo_t **items = cont->array->items, *x;
    inline_step_fn fn =
        (inline_step_fn)CompileTime_Get(items[LE_CONT_STEP]->source)->value;
    long tail = CompileTime_Get(items[LE_CONT_TAIL]->source)->value;
    if (fn == NULL)
        return r;
    /* a further call the step makes may be inlined too */
    po->pr.inline_tail =
        (int)(tail &
              (LE_INLINE_CONT_POPS | LE_INLINE_CONT_CALL | LE_INLINE_CONT_OP));
    po->pr.in_step = 1;
    x = fn(po, r, CompileTime_Get(items[LE_CONT_STEP_NO]->source)->value,
           items + LE_CONT_SAVED, true);
    po->pr.in_step = 0;
    po->pr.inline_tail = 0;
    po->pr.inline_step = NULL;
    return x;
}

DEFINEFN
vinfo_t *
psyco_save_inline_po(PsycoObject *po, vinfo_t *func, vinfo_t *cont)
{
    le_code_extra_t *x;
    int i = po->vlocals.count;
    vinfo_t **pp = po->vlocals.items;
    vinfo_t *v = vinfo_new(VirtualTime_New(&EInline));
    v->array = array_new(TOTAL_LOC_INLINE + i);
    /* fixed: the return reads them at compile time, so a match must never
       make them run-time */
    v->array->items[LOC_INLINE_CO] =
        vinfo_new(CompileTime_NewSk(sk_new((long)po->pr.co, SkFlagFixed)));
    v->array->items[LOC_INLINE_NEXT_INSTR] =
        vinfo_new(CompileTime_NewSk(sk_new(po->pr.next_instr, SkFlagFixed)));
    /* The caller's code object is borrowed, so once it dies another can take
       its address: the serial keeps a block compiled for the dead caller
       from matching a new one. */
    x = le_code_extra(po->pr.co);
    psyco_assert(x != NULL); /* made with the merge points */
    v->array->items[LOC_INLINE_SERIAL] =
        vinfo_new(CompileTime_NewSk(sk_new(x->serial, SkFlagFixed)));
    v->array->items[LOC_INLINE_FUNC] = func;
    v->array->items[LOC_INLINE_CONT] = cont;
    while (i--) {
        v->array->items[TOTAL_LOC_INLINE + i] = pp[i];
        pp[i] = NULL;
    }
    return v;
}

/* whether a call of code 'co', whose merge points are 'mps', may be
   inlined in the frame being compiled: an inlinable body, at most
   LE_INLINE_DEPTH frames deep, and not code already on the chain, which
   bounds recursion through cells and closures; the bodies inlined in the
   machine frame weigh at most LE_INLINE_CHAIN_WEIGHT. A generator body
   compiled into its consumer's loop isn't weighed: its places bound it
   (mergepoints.c:inlinable_generator). */
static bool
inline_room(PsycoObject *po, PyCodeObject *co, co_report_t *mps)
{
    int k, weight;
    if (!(psyco_mp_flags(mps) & MP_FLAGS_INLINABLE) ||
        po->pr.inline_depth >= LE_INLINE_DEPTH)
        return false;
    weight = psyco_inline_weight(mps);
    for (k = 0; k <= po->pr.inline_depth; k++) {
        PyCodeObject *c = psyco_level_code(po, k);
        if (c == co)
            return false;
        if (k > 0 && !(c->co_flags & LE_BODY_FLAGS))
            weight += psyco_inline_weight(psyco_get_merge_points(c));
    }
    return weight <= LE_INLINE_CHAIN_WEIGHT;
}

DEFINEFN
PsycoObject *
psyco_restore_inline_po(PsycoObject *po, vinfo_array_t **a, int depth)
{
    int i, oldcount = po->vlocals.count;
    vinfo_t *v;
    vinfo_t **old;
    vinfo_array_t *array = *a;
    *a = NullArray;

    /* the current locals are dropped only once the restored frame is in
       place: a decref may call a dealloc, and C calls are aligned from the
       current frame's return address (STACK_DEPTH_SINCE_CALL), which the
       inlined frame being left doesn't have */
    old = PyMem_Malloc((oldcount + 1) * sizeof(vinfo_t *));
    if (old == NULL)
        OUT_OF_MEMORY();
    memcpy(old, po->vlocals.items, oldcount * sizeof(vinfo_t *));

    i = array->count - TOTAL_LOC_INLINE;
    po = PsycoObject_Resize(po, i);
    po->vlocals.count =
        i; /* attention, vlocals.count cannot be larger than i
              even if there is enough memory already allocated */
    while (i--) po->vlocals.items[i] = array->items[TOTAL_LOC_INLINE + i];

    v = array->items[LOC_INLINE_CO];
    po->pr.co = (PyCodeObject *)CompileTime_Get(v->source)->value;
    vinfo_decref(v, NULL);
    v = array->items[LOC_INLINE_NEXT_INSTR];
    po->pr.next_instr = v ? CompileTime_Get(v->source)->value : 0;
    vinfo_xdecref(v, NULL);
    vinfo_xdecref(array->items[LOC_INLINE_SERIAL], NULL);
    vinfo_xdecref(array->items[LOC_INLINE_FUNC], NULL);
    vinfo_xdecref(array->items[LOC_INLINE_CONT], NULL);
    array_release(array);

    pyc_data_build(po, psyco_get_merge_points(po->pr.co));

    /* the restored frame's depth: leaving an inlined frame, its parent's;
       on entry the old locals were already moved out
       (psyco_save_inline_po) */
    po->pr.inline_depth = depth;
    /* in CPython's order, as the end of a called frame (pycompiler.c:
       exit_function) */
    for (i = 0; i < oldcount; i++)
        vinfo_xdecref(
            old[LE_HAS_FRAME_CLEARED_LAST_FIRST ? oldcount - 1 - i : i], po);
    PyMem_Free(old);
    return po;
}

/***************************************************************/
/***   Recursion depth of compiled calls                       ***/
/***************************************************************/

/* the running thread's state, read at run time (mechanisms/tstate.h) */
static vinfo_t *
load_tstate(PsycoObject *po)
{
    return le_tstate_load(po);
}

/* after a compiled call: where 'through_c' isn't LE_C_NONE, the C count
   it took for a frame CPython runs from C (c_level_enter) given back */
DEFINEFN
bool
psyco_c_level_leave(PsycoObject *po, int through_c)
{
    vinfo_t *vts;
    bool ok;
    if (through_c == LE_C_NONE || !LE_C_RECURSION_CHECKED)
        return true;
    vts = load_tstate(po);
    if (vts == NULL)
        return false;
    ok = c_level_leave(po, vts, through_c);
    vinfo_decref(vts, po);
    return ok;
}

DEFINEFN
condition_code_t
psyco_recursion_levels_over(PsycoObject *po, int levels)
{
    return psyco_depth_low(po, levels);
}

/* ceval's test of eval_breaker before an instruction:
   le_eval_breaker_test, inline, and only when it is set a call
   to the C helper that does what ceval does then (pending calls and signal
   handlers, a GIL drop for other threads, an async exception). The helper
   can run any Python code, as any residual call can. Its branch is a
   runtime_condition_f respawn point, compiled when first taken. */
DEFINEFN
bool
psyco_check_eval_breaker(PsycoObject *po, int at)
{
    bool ok;
    condition_code_t cc = le_eval_breaker_test(po);
    if (cc == CC_ERROR)
        return false;
    if (!runtime_condition_f(po, cc))
        return true;
    po->pr.breaker_at = at + 1;
    ok = psyco_generic_call(po, le_eval_breaker_run, CfCommonIntZeroOk, "") !=
         NULL;
    po->pr.breaker_at = 0;
    return ok;
}

/* The C functions after which a CALL_* needs no eval_breaker test
   (pycompiler.c:breaker_after_call). Each runs briefly, can't block or
   release the GIL, and runs only CPython's own code for builtin types, so
   what arrives during it waits only until the next test, as it would
   during any other instruction. Allocation can collect garbage and so run
   finalisers, as at any allocation in compiled code; the str methods can
   call an argument's __index__. A Python function's tp_call runs Python
   code, which tests eval_breaker itself (ceval, or compiled code entered
   through LeCode_Run), as an inlined or directly compiled callee does.
   Left out, though common at call sites: whatever can call back into
   arbitrary objects (dict lookups, PyObject_IsTrue, getattr, isinstance,
   a class's tp_call, list.extend, str.join), since that may be C code
   that blocks. Filled at start-up. */
#define CANNOT_BLOCK_MAX 40
static void *cannot_block[CANNOT_BLOCK_MAX];
static int cannot_block_count = 0;

DEFINEFN
bool
psyco_cannot_block(void *c_function)
{
    int i;
    for (i = 0; i < cannot_block_count; i++)
        if (cannot_block[i] == c_function)
            return true;
    return false;
}

static void
add_cannot_block(void *c_function)
{
    psyco_assert(c_function != NULL && cannot_block_count < CANNOT_BLOCK_MAX);
    cannot_block[cannot_block_count++] = c_function;
}

/* The C functions that run no Python code, so that a call of one keeps
   virtual and compact instances as they are (codegen.c:generic_call). One
   goes in only if it calls no slot of an object it is given and drops no
   reference that may be the last, since a dealloc can run __del__ or a
   weakref callback. Its allocations count as making its result, as
   compiled code's own do. The str methods qualify only while every
   argument is an exact str or int, or None, since they take an int
   argument by __index__. Filled at start-up. */
#define NO_PYTHON_MAX 40
static struct {
    void *c_function;
    int kind; /* NO_PYTHON_..., codegen.h */
} no_python[NO_PYTHON_MAX];
static int no_python_count = 0;

static void
add_no_python(void *c_function, int kind)
{
    psyco_assert(c_function != NULL && no_python_count < NO_PYTHON_MAX);
    no_python[no_python_count].c_function = c_function;
    no_python[no_python_count++].kind = kind;
}

static bool
arg_exact(vinfo_t *v)
{
    PyTypeObject *tp;
    if (v == NULL)
        return true;
    tp = Psyco_KnownType(v);
    return tp == &PyUnicode_Type || tp == &PyLong_Type ||
           tp == Py_TYPE(Py_None);
}

DEFINEFN
int
psyco_runs_no_python(void *c_function, const char *arguments, va_list vargs)
{
    int i, j;
    for (i = 0; i < no_python_count; i++)
        if (no_python[i].c_function == c_function)
            break;
    if (i == no_python_count)
        return NO_PYTHON_NOT;
    if (no_python[i].kind != NO_PYTHON_EXACT_ARGS)
        return no_python[i].kind;
    for (; *arguments; arguments++) {
        long arg = va_arg(vargs, long);
        switch (*arguments) {
            case 'l':
                break;
            case 'v':
                if (!arg_exact((vinfo_t *)arg))
                    return NO_PYTHON_NOT;
                break;
            case 'i': {
                vinfo_array_t *array = (vinfo_array_t *)arg;
                for (j = 0; j < array->count; j++)
                    if (!arg_exact(array->items[j]))
                        return NO_PYTHON_NOT;
                break;
            }
            default:
                return NO_PYTHON_NOT;
        }
    }
    return NO_PYTHON;
}

/* by ml_meth: a builtin type's method, or a builtin function (below) */
static void *
method_of(PyTypeObject *tp, const char *name)
{
    PyObject *d = PyDict_GetItemString(le_type_dict(tp), name);
    psyco_assert(d != NULL && Py_TYPE(d) == &PyMethodDescr_Type);
    return ((PyMethodDescrObject *)d)->d_method->ml_meth;
}

static void
add_method(PyTypeObject *tp, const char *name)
{
    add_cannot_block(method_of(tp, name));
}

static void
add_builtin(PyObject *builtins, const char *name)
{
    PyObject *f = PyObject_GetAttrString(builtins, name);
    psyco_assert(f != NULL && PyCFunction_Check(f));
    add_cannot_block(((PyCFunctionObject *)f)->m_ml->ml_meth);
    Py_DECREF(f);
}

static void
cannot_block_init(void)
{
    static const char *const str_methods[] = {
        "find",     "rfind",     "index",      "rindex",  "startswith",
        "endswith", "partition", "rpartition", "lower",   "upper",
        "strip",    "lstrip",    "rstrip",     "replace", "split",
        "isdigit",  "isalpha",   "isspace",    NULL};
    const char *const *m;
    PyObject *builtins = PyImport_ImportModule("builtins");
    psyco_assert(builtins != NULL);
    add_cannot_block(PyTuple_New);
    add_cannot_block(PyList_New);
    add_cannot_block(PyDict_New);
    add_cannot_block(_PyDict_NewPresized);
    add_cannot_block(PyLong_FromLong);
    add_cannot_block(PyFloat_FromDouble);
    add_cannot_block(PyFunction_NewWithQualName);
    add_cannot_block(PyMethod_New);
    add_cannot_block(PyThreadState_Get);
    add_cannot_block(PyLong_Type.tp_richcompare);
    add_cannot_block(PyFloat_Type.tp_richcompare);
    add_cannot_block(le_function_tp_call());
    add_method(&PyList_Type, "append");
    add_method(&PyList_Type, "reverse");
    add_method(&PyDict_Type, "keys");
    add_method(&PyDict_Type, "items");
    add_method(&PyDict_Type, "values");
    for (m = str_methods; *m != NULL; m++) add_method(&PyUnicode_Type, *m);
    add_builtin(builtins, "ord");
    add_builtin(builtins, "chr");
    add_builtin(builtins, "callable");
    Py_DECREF(builtins);

    add_no_python(method_of(&PyList_Type, "append"), NO_PYTHON_CHANGES_LIST);
    add_no_python(PyList_Append, NO_PYTHON_CHANGES_LIST);
    add_no_python(method_of(&PyList_Type, "reverse"), NO_PYTHON_CHANGES_LIST);
    add_no_python(PyList_Type.tp_as_sequence->sq_length, NO_PYTHON);
    add_no_python(PyTuple_Type.tp_as_sequence->sq_length, NO_PYTHON);
    add_no_python(PyUnicode_Type.tp_as_sequence->sq_length, NO_PYTHON);
    add_no_python(PyDict_Type.tp_as_mapping->mp_length, NO_PYTHON);
    for (m = str_methods; *m != NULL; m++)
        add_no_python(method_of(&PyUnicode_Type, *m), NO_PYTHON_EXACT_ARGS);
}

/* Whether a trace or profile function is set in this thread: a
   compiled call or inlined frame skips the eval hook, which runs frames
   interpreted while the thread is tracing, so each one tests that first
   (le_tracing_test, mechanisms/tracing.h). When set, the
   caller makes the real call instead (rare path: a runtime_condition_f
   respawn point, compiled when first taken). A frame already running
   compiled code when tracing starts goes on interpreted after its next
   call (pycompiler.c:resume_if_tracing). use_tracing is per thread and
   set by every way in, C ones too
   (PyEval_SetTrace and PyEval_SetProfile, as cProfile uses). */
static int
tracing_on(PsycoObject *po, vinfo_t *vts, PyCodeObject *co)
{
#if LE_HAS_MONITORING
    if (!runtime_condition_f(po, le_tracing_test(po, vts, co)))
        return le_code_tools_on(po, co);
#else
    if (!runtime_condition_f(po, le_tracing_test(po, vts, co)))
        return 0;
#endif
#if LE_HAS_MONITORING
    {
        /* the test above is the version's: the exact one, on its rare
           path, also brings le_quiet_version up to date */
        condition_code_t cc;
        vinfo_t *v = psyco_generic_call(
            po, le_tracing_recheck, CfReturnTypeInt | CfNoBlock | CfNoPython,
            "l", (long)co);
        if (v == NULL)
            return -1;
        cc = integer_non_null(po, v);
        vinfo_decref(v, po);
        if (cc == CC_ERROR)
            return -1;
        return runtime_condition_f(po, cc);
    }
#else
    return 1;
#endif
}

/* Whether a compiled call or inlined frame must be the real call
   instead, which is tracing_on or another eval hook installed over
   LeJIT's (le_direct_call_refused) */
static bool
direct_call_refused(PsycoObject *po, vinfo_t *vts, PyCodeObject *co)
{
    return le_direct_call_refused(po, vts, co);
}

/* A compiled call's settings, its level's room under the recursion limit
   (mechanisms/recursion.h:le_depth_t), and where compiled calls move to
   stack segments its low stack, are tested by one compare of the stack
   pointer with the thread's threshold (Python/threadstate.h:
   c_stack_soft_limit); an inlined frame's entry makes the same compare,
   which the threshold's placement allows for (mechanisms/recursion.h:
   le_depth_low_for).
   Only below it does the call ask le_call_guard (Python/settings.h), on a
   rare path compiled when first taken: 1 where the call makes its exact
   tests (direct_call_refused and the like, and psyco_stack_low), 0 where
   it goes on direct, -1 with an exception set in 'po'. From code on a
   generator's own stack the compare is of the thread's stack pointer,
   where the call runs (x64/iencoding.c:call_stack_compare). Where an eval
   hook
   can be installed with no setter LeJIT can replace, so that no threshold
   is tripped, each call also compares the interpreter's eval_frame on
   thread state 'vts' itself, and makes the exact tests where it is
   another's. */
static int
call_checked(PsycoObject *po, vinfo_t *vts)
{
    condition_code_t cc;
    vinfo_t *v;
#if !LE_HAS_EVAL_FRAME_SETTER
    if (le_hook_replaced(po, vts))
        return 1;
#else
    (void)vts;
#endif
    if (!runtime_condition_f(po, psyco_call_threshold(po)))
        return 0;
    v = psyco_generic_call(po, le_call_guard,
                           CfReturnTypeInt | CfNoBlock | CfNoPython | CfWalks,
                           "");
    if (v == NULL)
        return -1;
    cc = integer_non_null(po, v);
    vinfo_decref(v, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}

/* Whether a compiled call of code 'co', or an inlined frame of it, must
   be the real call instead (call_checked, then direct_call_refused where
   it says to): 1 or 0, -1 with an exception set in 'po'. */
static int
call_refused(PsycoObject *po, vinfo_t *vts, PyCodeObject *co)
{
    int checked = call_checked(po, vts);
    if (checked != 0)
        return checked < 0 ? -1 : direct_call_refused(po, vts, co);
    return 0;
}

DEFINEFN
int
psyco_tracing_on(PsycoObject *po)
{
    int on;
    vinfo_t *vts;
#if LE_HAS_MONITORING
    vts = NULL; /* le_tracing_test reads none */
#else
    vts = load_tstate(po);
    if (vts == NULL)
        return -1;
#endif
    on = tracing_on(po, vts, po->pr.co);
    vinfo_xdecref(vts, po);
    return on;
}

#define COMPUTE_DEFCOUNT()                                       \
    do {                                                         \
        /* is vdefaults!=NULL at run-time ? */                   \
        condition_code_t cc = object_non_null(po, vdefaults);    \
        if (cc == CC_ERROR) /* error or more likely promotion */ \
            return NULL;                                         \
        if (runtime_condition_t(po, cc))                         \
            defcount = PsycoTuple_LoadDefaults(vdefaults);       \
        else                                                     \
            defcount = 0; /* vdefaults==NULL at run-time */      \
    } while (0)

/* The callee frame's builtins, as frameobject.c:_PyFrame_New_NoTrack picks
   them, in *out as a new reference: 1, or 0 if they aren't known now, or -1
   on an error. Where they are the function's (func_builtins, set when it
   was made): those of a function known now, the caller's for one this frame
   made, and for a closure known only at run time (psyco_call_closure, which
   tested that its globals are this frame's) the caller's after a run-time
   test that they are the same, the call being the real one where not. Else
   the caller's when the globals are the same, or the globals'
   __builtins__ as first seen for them (psyco_record, so a replay finds the
   same), which compiled code checks at the call ('at_call'), the call being
   the real one where they changed. A pending generator's frame took its
   builtins at the call, so its later uses check nothing. */
static bool
same_globals(PsycoObject *po, vinfo_t *vglobals)
{
    return vglobals == LOC_GLOBALS ||
           (is_compiletime(vglobals->source) &&
            is_compiletime(LOC_GLOBALS->source) &&
            CompileTime_Get(vglobals->source)->value ==
                CompileTime_Get(LOC_GLOBALS->source)->value);
}

static int
callee_builtins(PsycoObject *po, vinfo_t *vfunc, vinfo_t *vglobals,
                bool at_call, vinfo_t **out)
{
    PyObject *b;
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    if (vfunc == NULL)
        return 0;
    if (is_compiletime(vfunc->source)) {
        b = ((PyFunctionObject *)CompileTime_Get(vfunc->source)->value)
                ->func_builtins;
        if (is_compiletime(LOC_BUILTINS->source) &&
            (PyObject *)CompileTime_Get(LOC_BUILTINS->source)->value == b) {
            vinfo_incref(LOC_BUILTINS);
            *out = LOC_BUILTINS;
            return 1;
        }
        Py_INCREF(b); /* owned by the constant, as in PsycoObject_FromCode */
        *out = vinfo_new(CompileTime_NewSk(sk_new((long)b, SkFlagPyObj)));
        return 1;
    }
    if (!same_globals(po, vglobals))
        return 0;
    if (is_runtime(vfunc->source)) {
        condition_code_t cc;
        vinfo_t *vb = psyco_get_field_offset(
            po, vfunc,
            FMUT(DEF_FIELD(PyFunctionObject, func_builtins, NO_PREV_FIELD)),
            0);
        if (vb == NULL)
            return -1;
        cc = integer_cmp(po, vb, LOC_BUILTINS, Py_NE);
        vinfo_decref(vb, po);
        if (cc == CC_ERROR)
            return -1;
        if (runtime_condition_f(po, cc))
            return 0;
    }
    vinfo_incref(LOC_BUILTINS);
    *out = LOC_BUILTINS;
    return 1;
#else
    /* globals -> their builtins first seen */
    static le_addrmap_t seen_builtins;
    PyObject *globals, **rec;
    if (same_globals(po, vglobals)) {
        vinfo_incref(LOC_BUILTINS);
        *out = LOC_BUILTINS;
        return 1;
    }
    if (!is_compiletime(vglobals->source))
        return 0;
    globals = (PyObject *)CompileTime_Get(vglobals->source)->value;
    rec = psyco_record(&seen_builtins, globals);
    if (*rec == NULL) {
        *rec = psy_get_builtins(globals);
        Py_INCREF(*rec);
    }
    b = *rec;
    if (at_call) {
        condition_code_t cc;
        vinfo_t *vexp, *vb = psyco_generic_call(po, psy_get_builtins,
                                                CfReturnTypePtr | CfNoPython,
                                                "v", vglobals);
        if (vb == NULL)
            return -1;
        vexp = vinfo_new(CompileTime_New((long)b));
        cc = integer_cmp(po, vb, vexp, Py_NE);
        vinfo_decref(vexp, po);
        vinfo_decref(vb, po);
        if (cc == CC_ERROR)
            return -1;
        if (runtime_condition_f(po, cc))
            return 0;
    }
    Py_INCREF(b); /* owned by the constant, as in PsycoObject_FromCode */
    *out = vinfo_new(CompileTime_NewSk(sk_new((long)b, SkFlagPyObj)));
    return 1;
#endif
}

#define MAX_CALL_FREES 64

/* The cells of the free variables of 'vfunc' (not NULL), whose code has
   'nfrees' of them, in *frees: a function still virtual (MAKE_FUNCTION
   here: a comprehension, say) has them as its closure tuple's items, any
   other in func_closure, read into buf. func_closure can't be set from
   Python, and its length is the code's number of free variables
   (funcobject.c:func_set_code checks it), as ceval assumes. A constant
   function's cells are constants read now: borrowed, since code compiled
   for a cell only ever uses its address, which a new cell at the same
   address may as well share. 1, or 0 where they aren't known, or -1 on an
   error. */
static int
load_frees(PsycoObject *po, vinfo_t *vfunc, int nfrees, vinfo_t **buf,
           vinfo_t ***frees)
{
    vinfo_t *closure;
    int i;
    if (nfrees > MAX_CALL_FREES)
        return 0;
    if (is_virtualtime(vfunc->source)) {
        closure = vinfo_getitem(vfunc, iFUNC_CLOSURE);
        if (closure == NULL || PsycoTuple_Load(closure) != nfrees)
            return 0;
        *frees = &PsycoTuple_GET_ITEM(closure, 0);
        return 1;
    }
    closure = psyco_get_const(po, vfunc, FUNC_closure);
    for (i = 0; closure != NULL && i < nfrees; i++)
        if ((buf[i] = psyco_get_nth_const(po, closure, TUPLE_ob_item, i)) ==
            NULL)
            closure = NULL;
    if (closure == NULL)
        return -1;
    *frees = buf;
    return 1;
}

/* The parameters' values a generator's call bound in 'fncall'
   (BIND_PARAMS), in their order (code_nparams): a new virtual tuple */
static vinfo_t *
bound_params(struct fncall_arg_s *fncall)
{
    int i, n = code_nparams(fncall->co);
    vinfo_t *t = PsycoTuple_New(n, NULL);
    for (i = 0; i < n; i++) {
        vinfo_t *x = fncall->inputvinfos->items[INDEX_LOC_LOCALS_PLUS + i];
        vinfo_incref(x);
        PsycoTuple_GET_ITEM(t, i) = x;
    }
    return t;
}

static void
pin_constant(source_known_t *sk)
{
    if ((sk->refcount1_flags & (SkFlagPyObj | SkFlagBorrowed)) == SkFlagPyObj)
        le_piece_pin((PyObject *)sk->value);
}

/* the callee's owner holds every constant object it is given, and every
   type hinted: its code may use one after the caller's last reference has
   gone */
static void
pin_constants(vinfo_array_t *a)
{
    int i;
    for (i = a->count; i--;) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (is_compiletime(v->source))
            pin_constant(CompileTime_Get(v->source));
        if (v->type_hint != NULL)
            pin_constant(v->type_hint);
        if (v->array != NullArray)
            pin_constants(v->array);
    }
}

/* the current owner holds 'v', an object, if it is a constant that no
   owner holds (a caller's LOAD_CONST, which the caller's code object
   holds), and so the objects a virtual 'v' is made of (the items its
   source's pyobject_mask marks) */
static void
pin_unowned_object(vinfo_t *v)
{
    if (v == NULL)
        return;
    if (is_compiletime(v->source)) {
        source_known_t *sk = CompileTime_Get(v->source);
        if ((sk->refcount1_flags & SkFlagPyObj) == 0 && sk->value != 0)
            le_piece_pin((PyObject *)sk->value);
    }
    else if (is_virtualtime(v->source)) {
        long mask = VirtualTime_Get(v->source)->pyobject_mask;
        int i;
        for (i = 0; i < v->array->count; i++)
            if (i < LONG_BIT - 1 ? (mask >> i) & 1 : mask < 0)
                pin_unowned_object(v->array->items[i]);
    }
}

/* the callee's owner holds the constant objects its locals start with:
   otherwise, once the caller's code object dies with them, a new object
   at the same address would match code compiled for the old one */
static void
pin_local_constants(PsycoObject *po, PyCodeObject *co)
{
    int i;
    for (i = le_code_nlocals(co); i--;) pin_unowned_object(LOC_LOCALS_PLUS[i]);
}

/* Compile a direct call's callee, as a piece of its code object
   (codemanager.h). The caller's code calls into it, an edge, and the
   caller holds the callee's code object. Arguments that may die soon (a
   class made per call) are the piece's promoted values, so that the
   callee's code object doesn't keep them. */
static CodeBufferObject *
compile_callee(PsycoObject *mypo, PyCodeObject *co)
{
    CodeBufferObject *codebuf;
    le_code_extra_t *x = le_code_extra_get(co);
    psyco_assert(x != NULL); /* made with the merge points */
    le_piece_pin((PyObject *)co);
    {
        LE_PIECE_ENTER(le_piece_begin(x, NULL));
        le_edge_add(_le_prev_piece, le_current_piece, 0);
        le_piece_add_keys(&mypo->vlocals);
        pin_constants(&mypo->vlocals);
        pin_local_constants(mypo, co);
        codebuf = psyco_compile_code(mypo, PsycoObject_Ready(mypo));
        /* an exact match: the code compiled before for this state */
        if (codebuf->piece != le_current_piece) {
            le_edge_drop(_le_prev_piece, le_current_piece, 0);
            le_edge_add(_le_prev_piece, codebuf->piece, 0);
        }
        LE_PIECE_LEAVE();
    }
    return codebuf;
}

/* whether a generator of 'co' can be stepped as a virtual one
   (gen_send), so is worth keeping pending */
static bool
pending_steppable(PyCodeObject *co)
{
    return (co->co_flags & CO_GENERATOR) && psyco_is_resumable_generator(co);
}

/* an async generator of 'co' made by compiled code stays pending, to be
   made compact, as a generator (psyco_gen_make_compact) */
static bool
pending_async(PyCodeObject *co)
{
    return (co->co_flags & CO_ASYNC_GENERATOR) &&
           psyco_is_resumable_generator(co);
}

#define TSTATE_origin_depth                                        \
    FMUT(DEF_FIELD(PyThreadState, coroutine_origin_tracking_depth, \
                   NO_PREV_FIELD))
#if LE_HAS_COROUTINE_WRAPPER
#define TSTATE_coroutine_wrapper \
    FMUT(DEF_FIELD(PyThreadState, coroutine_wrapper, NO_PREV_FIELD))
#endif
/* Emits the tests of whether a coroutine CPython makes now on the thread
   'vts' would record its origin (sys.set_coroutine_origin_tracking_depth)
   or be given to a wrapper: 1 if so, 0 if not, -1 with an exception */
static int
coro_watched(PsycoObject *po, vinfo_t *vts)
{
    vinfo_t *vfield = psyco_get_field(po, vts, TSTATE_origin_depth);
    condition_code_t cc =
        vfield == NULL ? CC_ERROR : integer_non_null(po, vfield);
    int on;
    vinfo_xdecref(vfield, po);
    on = cc == CC_ERROR ? -1 : runtime_condition_f(po, cc);
#if LE_HAS_COROUTINE_WRAPPER
    if (!on) {
        vfield = psyco_get_field(po, vts, TSTATE_coroutine_wrapper);
        cc = vfield == NULL ? CC_ERROR : object_non_null(po, vfield);
        vinfo_xdecref(vfield, po);
        on = cc == CC_ERROR ? -1 : runtime_condition_f(po, cc);
    }
#endif
    return on;
}

/* whether the coroutine of 'co' that the call being compiled makes is
   awaited at once, by the next instruction of a coroutine compiled to run
   its awaits (GET_AWAITABLE), and its body can run as a call there; in a
   body (GENEXPR_BODY), also one the await steps as a compact coroutine
   where it can't (psyco_coro_start) */
static bool
awaited_at_once(PsycoObject *po, PyCodeObject *co)
{
    PyCodeObject *caller = po->pr.co;
    long mode = psyco_generator_mode(po);
    le_code_t c;
    le_instr_t in;
    if (!(caller->co_flags & CO_COROUTINE) ||
        (mode == GENEXPR_BODY
             ? !psyco_is_resumable_generator(co)
             : (mode != GENEXPR_RESUMABLE && mode != GENEXPR_DIRECT) ||
                   !psyco_is_startable_coroutine(co)))
        return false;
    c = le_code(caller);
    in = le_instr(c, po->pr.next_instr);
    return in.next < c.size && le_instr(c, in.next).op == GET_AWAITABLE;
}

DEFINEFN
bool
psyco_dict_keywords(PsycoObject *po, vinfo_t *kw)
{
    vinfo_t **values;
    return po->pr.ex_keywords && kw != NULL && !psyco_known_NULL(kw) &&
           PsycoDict_PendingNames(kw, &values) == NULL;
}

/* The keyword parameters of a call to 'vfunc' (code 'co') with 'npos'
   positional arguments and the run-time dict 'kw', bound by
   cimpl_bind_dict: *names (a new tuple) and *values the parameters and
   their values, then **kwargs in values->items[count of names] where co
   takes it, which is kw itself where 'own' (the call site made kw) and
   nothing else names a parameter. 1, or 0 for the real call (tested at
   run time), or -1 on an error. */
static int
bind_dict_keywords(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co, int npos,
                   vinfo_t *kw, bool own, PyObject **names,
                   vinfo_array_t **values)
{
    Py_ssize_t i, base, nleft = keyword_params_left(co, npos, &base);
    bool varkw = (co->co_flags & CO_VARKEYWORDS) != 0;
    vinfo_array_t *out;
    vinfo_t *status;
    bind_dict_consts_t *k;
    int r;
    *names = PyTuple_New(nleft);
    if (*names == NULL)
        OUT_OF_MEMORY();
    for (i = 0; i < nleft; i++) {
        PyObject *name = le_code_local_name(co, (int)(base + i));
        Py_INCREF(name);
        PyTuple_SET_ITEM(*names, i, name);
    }
    out = array_new(nleft + varkw);
    k = le_piece_alloc(sizeof *k);
    k->co = co;
    k->npos = npos;
    k->own = own;
    k->bits = keyword_hash_bits(co);
    status =
        psyco_generic_call(po, cimpl_bind_dict, CfReturnTypeInt | CfPyErrIfNeg,
                           "vlvA", vfunc, (long)k, kw, out);
    r = status == NULL ? -1 : runtime_NON_NULL_t(po, status);
    if (r <= 0) {
        array_delete(out, po);
        Py_CLEAR(*names);
        return r;
    }
    *values = out;
    return 1;
}

/* Virtual tuples go into a separately compiled callee virtual, sharing an
   identity word on this frame's stack (ptupleobject.h:PsycoTuple_Share) */
static bool
tuple_spared(vinfo_t *v)
{
    return PsycoTuple_IsPlain(v) || PsycoTuple_IsShared(v);
}

/* virtual and compact instances, virtual lists and shaped dicts stay so
   into an inlined body, which shares the caller's vinfo_t's and runs no
   Python while the instances are; a call that isn't inlined makes the
   lists and dicts its arguments are or hold compact or real with them */
static bool
instance_spared(vinfo_t *v)
{
    return PsycoInstance_IsVirtual(v) || PsycoInstance_IsCompact(v) ||
           PsycoList_IsVirtual(v) || PsycoDict_IsShaped(v);
}

static bool
tuple_or_instance_spared(vinfo_t *v)
{
    return tuple_spared(v) || instance_spared(v);
}

/* compact instances go into a separately compiled callee as they are: it
   reads and writes the caller's block (pobject.c:PsycoInstance_MakeCompact) */
static bool
tuple_or_compact_spared(vinfo_t *v)
{
    return tuple_spared(v) || PsycoInstance_IsCompact(v);
}

#define MAX_SHARED_TUPLES 8
struct shared_tuple_s {
    vinfo_t *v;
    int word; /* the identity word's stack depth */
};

/* each plain virtual tuple in 'a', at any depth, shared with a new word,
   pushed as NULL with its address above it; past MAX_SHARED_TUPLES, forced.
   The binder's *args tuple 'own' is the callee's alone, as no frame here
   holds it: it goes plain, as CPython's is a new object too, and only its
   items are shared. */
static bool
share_tuples(PsycoObject *po, vinfo_array_t *a, vinfo_t *own,
             struct shared_tuple_s *shared, int *n)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        if (vi == NULL || !is_virtualtime(vi->source))
            continue;
        if (vi != own && PsycoTuple_IsPlain(vi)) {
            if (*n == MAX_SHARED_TUPLES) {
                if (!compute_vinfo(vi, po))
                    return false;
                continue;
            }
            BEGIN_CODE
            RESERVE_FRAME_WORD();
            PUSH_I8(0);
            psyco_inc_stackdepth(po);
            shared[*n].word = po->stack_depth;
            PUSH_R(REG_X64_RSP);
            psyco_inc_stackdepth(po);
            END_CODE
            PsycoTuple_Share(vi, vinfo_new(RunTime_NewStack(po->stack_depth,
                                                            false, false)));
            vinfo_incref(vi);
            shared[(*n)++].v = vi;
        }
        if (!share_tuples(po, vi->array, NULL, shared, n))
            return false;
    }
    return true;
}

/* the word at stack depth 'word' made plain again if still NULL, else its
   object, with its reference, becomes the tuple 'v' */
static void
take_word(PsycoObject *po, vinfo_t *v, int word)
{
    vinfo_t *vw = vinfo_new(RunTime_NewStack(word, false, false));
    condition_code_t cc = integer_non_null(po, vw);
    if (runtime_condition_f(po, cc)) {
        vw->source = add_rtref(vw->source);
        PsycoTuple_Unshare(po, v, vw);
    }
    else {
        vinfo_decref(vw, po);
        PsycoTuple_Unshare(po, v, NULL);
    }
}

/* the shared tuple in 'a', at any depth, whose identity word is at stack
   depth 'word' (its address was pushed just above it) */
static vinfo_t *
find_shared(vinfo_array_t *a, int word)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i], *found;
        if (vi == NULL || !is_virtualtime(vi->source))
            continue;
        if (PsycoTuple_IsShared(vi)) {
            vinfo_t *vaddr = vi->array->items[vi->array->count - 1];
            if (getstack(vaddr->source) == word + (int)sizeof(long))
                return vi;
        }
        if ((found = find_shared(vi->array, word)) != NULL)
            return found;
    }
    return NULL;
}

/* After the call the tuples stay shared until the instruction ends
   (psyco_take_shared_tuples), when the code that called knows whether it
   still holds each */
static void
take_shared_tuples(PsycoObject *po, struct shared_tuple_s *shared, int n)
{
    int k;
    for (k = 0; k < n; k++) {
        if (po->pr.shared_pending == LE_SHARED_PENDING)
            take_word(po, shared[k].v, shared[k].word);
        else
            po->pr.shared_words[po->pr.shared_pending++] = shared[k].word;
        vinfo_decref(shared[k].v, po);
    }
}

/* At the end of an instruction that made a direct call, or raised after
   one: a tuple the frame still holds is taken as above (take_word); one it
   doesn't hold is gone, and only the word's reference, if a callee made the
   object, is dropped. So a tuple made for the call and kept by the callee
   costs no new compile. */
DEFINEFN
void
psyco_take_shared_tuples(PsycoObject *po)
{
    while (po->pr.shared_pending > 0) {
        int word = po->pr.shared_words[--po->pr.shared_pending];
        vinfo_t *v = find_shared(&po->vlocals, word);
        if (v != NULL)
            take_word(po, v, word);
        else {
            vinfo_t *vw = vinfo_new(RunTime_NewStack(word, true, false) |
                                    RunTime_MaybeNull);
            vinfo_decref(vw, po);
        }
    }
}

static int
coro_make(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co, vinfo_t *args,
          bool untested, vinfo_t **out);

/* psyco_call_pyfunc, leaving the values a dict's keywords bound to in
   'held', for the caller to keep until the call is emitted */
static vinfo_t *
call_pyfunc(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
            vinfo_t *vglobals, vinfo_t *vdefaults, vinfo_t *arg_tuple,
            vinfo_t *kw, PyObject *kwdefs, int recursion, bool allow_inline,
            vinfo_array_t **held)
{
    PyObject *kwnames = NULL;
    vinfo_t **kwargs = NULL;
    CodeBufferObject *codebuf;
    PsycoObject *mypo;
    Source *sources;
    vinfo_t *result;
    int tuple_size, argcount, defcount = -2;
    int nfrees, bound;
    bool inlining, generator, coroutine, made_here, may_inline;
    vinfo_t *vbuiltins;
    vinfo_t **frees = NULL;
    vinfo_t *freebuf[MAX_CALL_FREES];
    struct shared_tuple_s shared[MAX_SHARED_TUPLES];
    struct fncall_arg_s fncall;
    /* an f(*a, **d) call's dict, bound at run time (bind_dict_keywords) */
    bool dict_kw = psyco_dict_keywords(po, kw);
    bool own_dict = po->pr.ex_keywords == EX_KEYWORDS_OWN;
    vinfo_array_t *dict_values = NULL;
    vinfo_t *kwdict = NULL;
    /* a bound method's f(*a, **kw) call, which CPython runs from C */
    int through_c = po->pr.ex_method ? LE_C_EX_METHOD : LE_C_NONE;
    /* an f(*a, **kw) call: its frame is counted untested, here or where
       the real call's frame is entered (le_ex_callee). Set only where
       LE_HAS_EX_CALL_SKIPS_RECURSION_TEST. */
    bool untested = po->pr.ex_call;
    /* only the call its instruction's tail names returns into it: the
       first one reached, and only a CALL_*'s without a step */
    struct inline_step_s *step = po->pr.inline_step;
    int tail = step != NULL || (po->pr.inline_tail & LE_INLINE_CONT_CALL)
                   ? po->pr.inline_tail
                   : 0;
    po->pr.inline_tail = 0;
    po->pr.inline_step = NULL;
    po->pr.ex_call = 0;
    po->pr.ex_keywords = 0;
    po->pr.ex_method = 0;

    /* a generator is run only by a consumer that knows it
       (psyco_call_genexpr): until then it is a pending generator, of a
       function known now or still virtual, whose arguments bind here; a
       coroutine too, where it is awaited at once (psyco_coro_start). Any
       other coroutine is made here (coro_make). */
    generator = (co->co_flags & LE_BODY_FLAGS) != 0;
    coroutine = generator && (co->co_flags & CO_COROUTINE);
    made_here = coroutine && !awaited_at_once(po, co);
    if (--recursion < 0)
        goto fail_to_default;
    if (generator && !made_here &&
        (vfunc == NULL || is_runtime(vfunc->source) ||
         !(psyco_is_fusable_generator(co) || awaited_at_once(po, co) ||
           pending_steppable(co) || pending_async(co))))
        goto fail_to_default;
    if (made_here && vfunc == NULL)
        goto fail_to_default;
    /* keyword arguments, pending (pdictobject.c) for the binder */
    if (dict_kw && (vfunc == NULL || is_virtualtime(vfunc->source)))
        goto fail_to_default;
    if (kw != NULL && !psyco_known_NULL(kw) && !dict_kw) {
        kwnames = PsycoDict_PendingNames(kw, &kwargs);
        if (kwnames == NULL)
            goto fail_to_default;
    }
    /* closure code: the cells, read below (load_frees) */
    nfrees = PyCode_GetNumFree(co);
    if (nfrees != 0 && (vfunc == NULL || nfrees > MAX_CALL_FREES))
        goto fail_to_default;

    tuple_size = PsycoTuple_Load(arg_tuple);
    if (tuple_size == -1)
        goto fail_to_default;
    /* too many positional arguments: the real call, before any binding */
    if (dict_kw && tuple_size > co->co_argcount &&
        !(co->co_flags & CO_VARARGS))
        goto fail_to_default;
    /* XXX calling with an unknown-at-compile-time number of arguments
       is not implemented, revert to the default behaviour */

    COMPUTE_DEFCOUNT();
    if (defcount == -1)
        goto fail_to_default;
    /* calling with an unknown-at-compile-time number of default arguments
       is not implemented (but this is probably not useful to implement);
       revert to the default behaviour */

    /* Force mutable arguments out of virtual-time,
       including the processor condition codes */
    /* This is expected to have already been done on default arguments;
       see PsycoFunction_New() */
    /* a call keeps its virtual instances until it is known whether it is
       inlined, and they go compact if it isn't; a generator's go compact,
       its frame holding them as a callee's does */
    may_inline = !generator && tail != 0 && allow_inline;
    if (!(generator ? PsycoInstance_MakeCompact(po, arg_tuple->array) >= 0 &&
                          psyco_limit_nested_weight_ex(
                              po, arg_tuple->array, NWI_FUNCALL,
                              NESTED_WEIGHT_END, PsycoInstance_IsCompact)
                    : psyco_limit_nested_weight_ex(
                          po, arg_tuple->array, NWI_FUNCALL, NESTED_WEIGHT_END,
                          tuple_or_instance_spared)) ||
        (kwnames != NULL && !psyco_forking(po, kw->array)))
        return NULL;

    /* prepare a frame */
    if (!fncall_init(&fncall, co, nfrees))
        goto fail_to_default; /* unsupported bytecode features */
    switch (callee_builtins(po, vfunc, vglobals, true, &vbuiltins)) {
        case 1:
            break;
        case 0:
            goto fail_to_default;
        default:
            return NULL;
    }
    if (nfrees != 0) {
        switch (load_frees(po, vfunc, nfrees, freebuf, &frees)) {
            case 1:
                break;
            case 0:
                vinfo_decref(vbuiltins, po);
                goto fail_to_default;
            default:
                vinfo_decref(vbuiltins, po);
                return NULL;
        }
    }
    /* Not a frame CPython runs from C, whose level counts C too. Only
       where the instruction has said what it does with the result
       (pr.inline_tail). */
    inlining = !generator && tail != 0 && through_c == LE_C_NONE &&
               allow_inline && inline_room(po, co, fncall.merge_points);
    /* an inlined body shares the caller's vinfo_t's, but a frame read of an
       inlined frame rebuilds a virtual tuple: forced, as before. A call
       that isn't inlined makes its arguments' instances compact, as the
       ones it may hold through the frame are below. */
    if (inlining
            ? !psyco_limit_nested_weight_ex(po, arg_tuple->array, NWI_FUNCALL,
                                            NESTED_WEIGHT_END, instance_spared)
            : !generator &&
                  (PsycoInstance_MakeCompact(po, arg_tuple->array) < 0 ||
                   !psyco_limit_nested_weight_ex(
                       po, arg_tuple->array, NWI_FUNCALL, NESTED_WEIGHT_END,
                       tuple_or_compact_spared))) {
        vinfo_decref(vbuiltins, po);
        return NULL;
    }
    /* a generator's binding is checked here and done again by its
       consumer */
    if (dict_kw) {
        switch (bind_dict_keywords(po, vfunc, co, tuple_size, kw, own_dict,
                                   &kwnames, &dict_values)) {
            case 1:
                break;
            case 0:
                vinfo_decref(vbuiltins, po);
                goto fail_to_default;
            default:
                vinfo_decref(vbuiltins, po);
                return NULL;
        }
        kwargs = dict_values->items;
        if (co->co_flags & CO_VARKEYWORDS)
            kwdict = dict_values->items[PyTuple_GET_SIZE(kwnames)];
    }
    bound = fncall_bind(&fncall, po, vglobals, vbuiltins,
                        &PsycoTuple_GET_ITEM(arg_tuple, 0), tuple_size,
                        kwnames, kwargs, kwdict,
                        &PsycoTuple_GET_ITEM(vdefaults, 0), defcount, kwdefs,
                        frees, 0, NULL, generator ? BIND_PARAMS : BIND_ALL);
    if (dict_kw) {
        *held = dict_values;
        Py_DECREF(kwnames);
    }
    switch (bound) {
        case 1:
            break;
        case 0:
            /* the wrong number of arguments: the real call raises CPython's
               TypeError, whose wording depends on the defaults and
               keyword-only arguments (ceval.c:too_many_positional,
               missing_arguments) */
            vinfo_decref(vbuiltins, po);
            goto fail_to_default;
        default:
            vinfo_decref(vbuiltins, po);
            return NULL;
    }
    if (generator) {
        int i;
        vinfo_t *args = bound_params(&fncall);
        /* an argument can be borrowed from an object the caller drops
           before the generator is made (a bound method's self) */
        for (i = PsycoTuple_Load(args); i--;)
            need_reference(po, PsycoTuple_GET_ITEM(args, i));
        array_delete(fncall.inputvinfos, po);
        vinfo_decref(vbuiltins, po);
        if (made_here) {
            int r = coro_make(po, vfunc, co, args, untested, &result);
            vinfo_decref(args, po);
            if (r == 0)
                goto fail_to_default;
            return r < 0 ? NULL : result;
        }
        result = PsycoGenexpr_New(vfunc, args, vglobals, co, untested);
        vinfo_decref(args, po);
        return result;
    }
    if (inlining && frees == freebuf && is_runtime(vfunc->source)) {
        /* Cells loaded from a run-time function are borrowed from it, which is
           enough for a call: the caller holds the function until it returns a
           real object. An inlined body's result can still be virtual and hold
           a cell (a closure it made), and the caller drops the function before
           computing it: the cell could be freed first. So each
           cell gets a reference of its own, dropped with its last vinfo_t. */
        int i;
        for (i = 0; i < nfrees; i++) need_reference(po, freebuf[i]);
    }
    /* a traced call, or one under another eval hook, goes through the
       hook (call_refused) */
    {
        bool refused, entered = true;
        int checked;
        vinfo_t *vts = load_tstate(po);
        if (vts == NULL) {
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            return NULL;
        }
        checked = call_checked(po, vts);
        if (checked < 0)
            refused = true, entered = false;
        else if (checked)
            refused = direct_call_refused(po, vts, co);
        else
            refused = false;
        /* ceval tests eval_breaker as the callee's frame starts, and a
           direct call skips that test: with an event flagged that can't
           raise (a GC run, a GIL drop) it is handled here, holding this
           frame's compact instances, and the call stays direct; with any
           other it is the real call instead, whose entry handles the
           event (LeCode_Run), and which makes the arguments real. Frames
           inlined in an inlined frame aren't tested: their group is, as
           its outermost starts, so an event waits at most for the
           group. */
        if (!refused && (!inlining || !po->pr.inline_depth) &&
            !BREAKER_SKIPS(le_op(le_code(co), 0))) {
            condition_code_t cc = le_eval_breaker_test_on(po, vts);
            if (cc == CC_ERROR)
                entered = false;
            else if (runtime_condition_f(po, cc)) {
                /* not the call the instruction is for */
                char main_call = po->pr.main_call;
                vinfo_t *handled;
                po->pr.main_call = 0;
                handled =
                    psyco_generic_call(po, le_eval_breaker_handle_quiet,
                                       CfReturnTypeInt | CfPyErrIfNeg, "");
                po->pr.main_call = main_call;
                cc =
                    handled == NULL ? CC_ERROR : integer_non_null(po, handled);
                vinfo_xdecref(handled, po);
                if (cc == CC_ERROR)
                    entered = false;
                else
                    refused = !runtime_condition_t(po, cc);
            }
        }
#if LE_STACK_SEGMENTS
        /* with the stack low, the real call instead, on a segment */
        if (checked > 0 && !refused && entered && !inlining)
            refused = runtime_condition_f(po, psyco_stack_low(po));
#endif
        /* a level that could pass the recursion limit is the real call
           instead, whose entry counts it and tests the limit as ceval's
           does (mechanisms/recursion.h:le_depth_t); one CPython counts
           untested isn't tested */
        if (checked > 0 && !refused && entered && !untested)
            refused = runtime_condition_f(po, psyco_depth_low(po, 1));
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
        /* the frame isn't entered through LeCode_Run, so no other frame
           may take le_ex_callee's place */
        if (untested && !refused && entered) {
            vinfo_t *zero = psyco_vi_Zero();
            entered = ex_callee_store(po, zero);
            vinfo_decref(zero, po);
        }
#endif
        /* a frame CPython runs from C takes its C count, given back after
           the call (psyco_call_psyco) */
        if (!refused && entered && !inlining)
            entered = c_level_enter(po, vts, through_c);
        vinfo_decref(vts, po);
        if (refused || !entered) {
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            if (!entered)
                return NULL;
            goto fail_to_default;
        }
    }

    /* try to inline the call */
    if (inlining) {
        /* inlining call: the inlined frame names the callee's code until
           this owner dies */
        le_piece_pin((PyObject *)co);
        /* its arguments may hold a virtual instance that a walk of the
           locals since (a binding's call) didn't reach */
        if (may_inline)
            po->pr.instances = 1;
        result = call_with_inline_frame(po, &fncall, vfunc, tail, step);
    }
    else {
        /* non-inlining call: the callee's entry compares the arguments' known
           types, after what this instruction called so far */
        int nshared = 0;
        vinfo_t *own =
            co->co_flags & CO_VARARGS
                ? fncall.inputvinfos
                      ->items[INDEX_LOC_LOCALS_PLUS + co->co_argcount +
                              co->co_kwonlyargcount]
                : NULL;
        /* the callee is compiled for the compact instances it is given,
           and this frame's own stay compact across the call: one block
           each, which both read and write. The arguments may hold one
           that no local does yet (the instance a class call makes). */
        int held = PsycoInstance_MakeCompact(po, &po->vlocals);
        if (held >= 0) {
            int in_args = PsycoInstance_MakeCompact(po, arg_tuple->array);
            held = in_args < 0 ? -1 : held | in_args;
        }
        /* before the arguments' sources are taken (psyco_build_frame): the
           callee borrows them, so what this frame borrows is owned first */
        if (held < 0 || !PsycoCompact_OwnBorrowed(po, fncall.inputvinfos)) {
            psyco_c_level_leave(po, through_c);
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            return NULL;
        }
        Psyco_ForgetClasses(po);
        if (!share_tuples(po, fncall.inputvinfos, own, shared, &nshared)) {
            /* no frame has seen the words */
            while (nshared--) {
                PsycoTuple_Unshare(po, shared[nshared].v, NULL);
                vinfo_decref(shared[nshared].v, po);
            }
            psyco_c_level_leave(po, through_c);
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            return NULL;
        }
        mypo = psyco_build_frame(po, &fncall, recursion, &sources);
        if (mypo == NULL) {
            psyco_c_level_leave(po, through_c);
            goto pyerr;
        }
        argcount = get_arguments_count(&mypo->vlocals);
        if (held)
            mypo->pr.instances = 1;

        /* compile the function (this frees mypo) */
        codebuf = compile_callee(mypo, co);

        /* a frame handed to ceval in a call sharing tuples would keep the
           words' references (frames.c:le_hand_off_thread) */
        if (nshared > 0 || po->pr.shared_pending > 0)
            po->pr.main_call = 0;
        /* get the run-time argument sources and push them on the stack
           and write the actual CALL */
        result = psyco_call_psyco(po, codebuf, le_returns_of(co), sources,
                                  argcount, through_c, vfunc);
        PyMem_FREE(sources);
        if (result != NULL && held &&
            !PsycoInstance_AfterCall(po, arg_tuple->array)) {
            vinfo_decref(result, po);
            result = NULL;
        }
        take_shared_tuples(po, shared, nshared);
    }
    vinfo_decref(vbuiltins, po);
    return result;

fail_to_default:
    /* call the function object itself: rebuilding the call from its code,
       globals and defaults, as upstream's cimpl_call_pyfunc did, would lose
       its name and qualname (generators take co_name), closure and
       keyword-only defaults. Only a call that runs the body can recurse. */
    return PsycoFunction_RealCall(po, vfunc, arg_tuple, kw, !generator);

pyerr:
    psyco_virtualize_exception(po);
    return NULL;
}

DEFINEFN
vinfo_t *
psyco_call_pyfunc(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
                  vinfo_t *vglobals, vinfo_t *vdefaults, vinfo_t *arg_tuple,
                  vinfo_t *kw, PyObject *kwdefs, int recursion,
                  bool allow_inline)
{
    /* the values cimpl_bind_dict gives are owned here: the callee's frame
       borrows them */
    vinfo_array_t *held = NULL;
    vinfo_t *result, *promoted = NULL;
    /* a coroutine awaited at once (f(*a) with a run-time a): its length
       promoted, so that its body starts from the await as for a tuple of
       known length, and an f(*a, **kw) call's await counts its level as
       the call does (psyco_call_genexpr) */
    if ((co->co_flags & CO_COROUTINE) && PsycoTuple_Load(arg_tuple) < 0 &&
        is_runtime(arg_tuple->source) &&
        Psyco_KnownType(arg_tuple) == &PyTuple_Type &&
        awaited_at_once(po, co)) {
        promoted = PsycoTuple_LengthPromoted(po, arg_tuple);
        if (promoted == NULL)
            return NULL;
        arg_tuple = promoted;
    }
    result = call_pyfunc(po, vfunc, co, vglobals, vdefaults, arg_tuple, kw,
                         kwdefs, recursion, allow_inline, &held);
    if (held != NULL)
        array_delete(held, po);
    vinfo_xdecref(promoted, po);
    return result;
}

/* A nested function (CO_NESTED) known only at run time, with its code 'co'
   promoted (nested functions are new function objects on every run of the
   code that makes them, but their code is not). Neither the function nor
   anything it holds is made a constant, which would keep each one alive and
   specialise per object: its cells are loaded from func_closure at each call.
   The globals must be this frame's (a run-time test), as for a closure made
   here, so that they and the builtins stay constants that no promotion holds.
   Defaults are per function object, so a call that would use them is the real
   one; keyword-only arguments never come here (pfunction_call). */
DEFINEFN
vinfo_t *
psyco_call_closure(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
                   vinfo_t *arg_tuple)
{
    vinfo_t *vglobals, *vnodefaults, *result;
    condition_code_t cc;
    int n = PsycoTuple_Load(arg_tuple);
    if (n < co->co_argcount)
        goto fallback; /* unknown count, or defaults wanted */
    vglobals = psyco_get_const(po, vfunc, FUNC_globals);
    if (vglobals == NULL)
        return NULL;
    cc = integer_cmp(po, vglobals, LOC_GLOBALS, Py_NE);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc))
        goto fallback;
    vnodefaults = psyco_vi_Zero();
    result =
        psyco_call_pyfunc(po, vfunc, co, LOC_GLOBALS, vnodefaults, arg_tuple,
                          NULL, NULL, po->pr.auto_recursion, true);
    vinfo_decref(vnodefaults, po);
    return result;

fallback:
    return PsycoFunction_RealCall(po, vfunc, arg_tuple, NULL, true);
}

/* the code of a pending generator */
static PyCodeObject *
pending_code(vinfo_t *vgen)
{
    vinfo_t *vcode = vgen->array->items[iGENEXPR_CODE];
    return (PyCodeObject *)CompileTime_Get(vcode->source)->value;
}

/* the limit's test of a new level from compiled code, whose call sets
   current_frame: the mark moved on where there is room
   (mechanisms/recursion.h:le_depth_move_on), else ceval's count brought
   up to date in C and tested as ceval's entry tests it */
static int
cimpl_depth_test(void)
{
    PyThreadState *ts = PyThreadState_GET();
    if (le_depth_move_on(ts, le_depth_caller_top(le_thread_state_get())))
        return 0;
    return le_depth_test(ts);
}

/* A new level's test of the recursion limit, where it has no real call
   to be instead (psyco_call_pyfunc): made in C (cimpl_depth_test) only
   where the level could pass the limit (psyco_depth_low). False with an
   exception set in 'po'. */
static bool
depth_tested(PsycoObject *po)
{
    condition_code_t cc = psyco_depth_low(po, 1);
    if (cc == CC_ERROR)
        return false;
    return !runtime_condition_f(po, cc) ||
           psyco_generic_call(po, cimpl_depth_test, CfCommonIntZeroOk, "") !=
               NULL;
}

/* a new level's test (depth_tested), unless 'untested', and where CPython
   enters it from C, the way 'through_c', its C count */
static bool
enter_maybe_untested(PsycoObject *po, vinfo_t *vts, int through_c,
                     bool untested)
{
    return (untested || depth_tested(po)) && c_level_enter(po, vts, through_c);
}

/* whether the call that made a pending generator counted its frame
   without testing the recursion limit */
static bool
pending_untested(vinfo_t *vgen)
{
    return CompileTime_Get(vgen->array->items[iGENEXPR_UNTESTED]->source)
               ->value != 0;
}

/* The frame of the pending generator 'vgen' bound in 'fncall', from its
   parameters' values: 'mode', 'acc', 'comp' and 'key' in the GENEXPR slots
   (pycheader.h). 1, or -1 on an error. */
static int
genexpr_bind(PsycoObject *po, vinfo_t *vgen, int mode, vinfo_t *acc,
             vinfo_t *comp, vinfo_t *key, struct fncall_arg_s *fncall)
{
    vinfo_t *vfunc = vgen->array->items[iGENEXPR_FUNC];
    vinfo_t *args = vgen->array->items[iGENEXPR_ARGS];
    vinfo_t *vglobals = vgen->array->items[iGENEXPR_GLOBALS];
    PyCodeObject *co = pending_code(vgen);
    vinfo_t *vbuiltins, *vmode;
    vinfo_t *extra[GENEXPR_SLOTS], *freebuf[MAX_CALL_FREES];
    vinfo_t **frees = NULL;
    int nfrees = PyCode_GetNumFree(co), r;

    /* each checked by the consumer (psyco_genexpr_fusable) */
    if (nfrees != 0 && load_frees(po, vfunc, nfrees, freebuf, &frees) != 1)
        psyco_fatal_msg("generator closure");
    /* compact instances go into a generator inlined in its loop as into
       an inlined call */
    if (!(mode == GENEXPR_INLINED
              ? psyco_limit_nested_weight_ex(po, args->array, NWI_FUNCALL,
                                             NESTED_WEIGHT_END,
                                             PsycoInstance_IsCompact)
              : psyco_forking(po, args->array)) ||
        !fncall_init(fncall, co, nfrees))
        psyco_fatal_msg("generator call");
    /* fixed: the fused code reads it at compile time (pycompiler.c), so a
       snapshot for another consumer must not match by un-promoting it */
    vmode = vinfo_new(CompileTime_NewSk(sk_new(mode, SkFlagFixed)));
    extra[0] = vmode;
    extra[1] = acc;
    if (comp != NULL)
        vinfo_incref(comp);
    else
        comp = psyco_vi_Zero();
    extra[2] = comp;
    if (key != NULL)
        vinfo_incref(key);
    else
        key = psyco_vi_Zero();
    extra[3] = key;
    if (callee_builtins(po, vfunc, vglobals, false, &vbuiltins) != 1)
        psyco_fatal_msg("generator builtins");
    r = fncall_bind(fncall, po, vglobals, vbuiltins,
                    &PsycoTuple_GET_ITEM(args, 0), PsycoTuple_Load(args), NULL,
                    NULL, NULL, NULL, 0, NULL, frees, GENEXPR_SLOTS, extra,
                    BIND_GIVEN);
    if (r == 0)
        psyco_fatal_msg("generator arguments");
    vinfo_decref(vmode, po);
    vinfo_decref(comp, po);
    vinfo_decref(key, po);
    vinfo_decref(vbuiltins, po);
    return r;
}

/* Run a pending generator (PsycoGenexpr_New) for its consumer: its code
   compiled with 'mode' and 'acc' in the two GENEXPR slots (pycheader.h),
   called like a function of its arguments, returning the consumer's result
   as a new reference. */
DEFINEFN
vinfo_t *
psyco_call_genexpr(PsycoObject *po, vinfo_t *vgen, int mode, vinfo_t *acc,
                   vinfo_t *comp, vinfo_t *key)
{
    vinfo_t *vfunc = vgen->array->items[iGENEXPR_FUNC];
    PyCodeObject *co = pending_code(vgen);
    vinfo_t *result, *vts;
    CodeBufferObject *codebuf;
    PsycoObject *mypo;
    Source *sources;
    int argcount;
    int through_c;
    /* zeroed: gcc can't see that psyco_fatal_msg doesn't return */
    struct fncall_arg_s fncall = {0};

    if (genexpr_bind(po, vgen, mode, acc, comp, key, &fncall) < 0)
        return NULL;

    /* as psyco_call_pyfunc's non-inlining call; CPython runs the body from
       C, its consumer's, but awaits a coroutine with no C between. Where
       the call that made it counted its frame untested, so does its await,
       as ceval's SEND does. */
    result = NULL;
    through_c = mode != GENEXPR_DIRECT ? LE_C_CONSUMER : LE_C_NONE;
    if (!PsycoInstance_MakeReal(po)) {
        array_delete(fncall.inputvinfos, po);
        return NULL;
    }
    vts = load_tstate(po);
    if (vts != NULL && enter_maybe_untested(
                           po, vts, through_c,
                           mode == GENEXPR_DIRECT && pending_untested(vgen))) {
        vinfo_decref(vts, po);
        vts = NULL;
        Psyco_ForgetClasses(po);
        mypo = psyco_build_frame(po, &fncall, po->pr.auto_recursion, &sources);
        if (mypo == NULL) {
            psyco_c_level_leave(po, through_c);
            psyco_virtualize_exception(po);
        }
        else {
            argcount = get_arguments_count(&mypo->vlocals);
            codebuf = compile_callee(mypo, co);
            po->call_coro = mode == GENEXPR_DIRECT;
            result = psyco_call_psyco(po, codebuf, le_returns_of(co), sources,
                                      argcount, through_c, vfunc);
            po->call_coro = 0;
            PyMem_FREE(sources);
        }
    }
    else
        array_delete(fncall.inputvinfos, po);
    vinfo_xdecref(vts, po);
    return result;
}

/* whether iter() of an object of type 'tp' can't raise but for memory,
   nor run Python: so that taking it in a generator expression's
   consumer, not in the body before RETURN_GENERATOR, can't be seen. A
   heap type's tp_iter is read as first seen, behind a guard
   (Psyco_TypeSlot): 0 on the path where it changed. 1, 0 or -1. */
static int
iter_cannot_raise(PsycoObject *po, PyTypeObject *tp)
{
    static PyTypeObject *const iterables[] = {
        &PyList_Type,     &PyTuple_Type,      &PyRange_Type,
        &PyDict_Type,     &PySet_Type,        &PyFrozenSet_Type,
        &PyUnicode_Type,  &PyBytes_Type,      &PyByteArray_Type,
        &PyDictKeys_Type, &PyDictValues_Type, &PyDictItems_Type};
    getiterfunc iter;
    size_t i;
    int r = Psyco_TypeSlot(po, tp, &tp->tp_iter, (void **)&iter);
    if (r <= 0)
        return r;
    if (iter == PyObject_SelfIter)
        return 1;
    for (i = 0; i < sizeof(iterables) / sizeof(iterables[0]); i++)
        if (iter == iterables[i]->tp_iter)
            return 1;
    return 0;
}

#if LE_HAS_INTERPRETER_FRAME
/* A generator's fields and its frame's (mechanisms/frames.h), and the
   thread state's that a step changes. The code is the one field known
   once read: the frame never changes it. On 3.14 the word is a
   _PyStackRef, kept here as the object (code_of). */
#define GEN_code \
    DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, LE_FRAME_CODE_WORD, OB_type)
#define iGEN_CODE FIELD_INDEX(GEN_code)
#define GEN_code_word FMUT(GEN_code)
#define GEN_globals \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, f_globals, GEN_code))
#define GEN_builtins \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, f_builtins, GEN_code))
#define GEN_locals \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, f_locals, GEN_code))
#define GEN_place                                                         \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, LE_FRAME_PLACE_FIELD, \
                      GEN_code))
#define GEN_previous \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, previous, GEN_code))
#define GEN_frame_state FMUT(DEF_FIELD(PyGenObject, gi_frame_state, GEN_code))
#define GEN_exc_previous \
    FMUT(DEF_FIELD(PyGenObject, gi_exc_state.previous_item, GEN_code))
#if LE_HAS_FRAME_STACKREFS
#define GEN_stackpointer \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, stackpointer, GEN_code))
#else
#define GEN_stacktop \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, stacktop, GEN_code))
#endif
#define TSTATE_exc_info FMUT(DEF_FIELD(PyThreadState, exc_info, NO_PREV_FIELD))
#if LE_HAS_TSTATE_CURRENT_FRAME
#define TSTATE_current_frame \
    FMUT(DEF_FIELD(PyThreadState, current_frame, NO_PREV_FIELD))
#else
typedef __typeof__(*((PyThreadState *)0)->cframe) le_gen_cframe_t;
#define TSTATE_gen_cframe FMUT(DEF_FIELD(PyThreadState, cframe, NO_PREV_FIELD))
#define CFRAME_current_frame \
    FMUT(DEF_FIELD(le_gen_cframe_t, current_frame, NO_PREV_FIELD))
#endif
#else
/* A generator's fields and its frame object's (gi_frame), and the thread
   state's that a step changes. The code is the one field known once read:
   the generator never changes it. */
#define GEN_code DEF_FIELD(PyGenObject, gi_code, OB_type)
#define iGEN_CODE FIELD_INDEX(GEN_code)
#define GEN_code_word FMUT(GEN_code)
#define GEN_frame FMUT(DEF_FIELD(PyGenObject, gi_frame, NO_PREV_FIELD))
#define GEN_exc_previous \
    FMUT(DEF_FIELD(PyGenObject, gi_exc_state.previous_item, NO_PREV_FIELD))
#define FO_globals FMUT(DEF_FIELD(PyFrameObject, f_globals, NO_PREV_FIELD))
#define FO_builtins FMUT(DEF_FIELD(PyFrameObject, f_builtins, NO_PREV_FIELD))
#define FO_locals FMUT(DEF_FIELD(PyFrameObject, f_locals, NO_PREV_FIELD))
#define FO_back FMUT(DEF_FIELD(PyFrameObject, f_back, NO_PREV_FIELD))
#define FO_lasti FMUT(DEF_FIELD(PyFrameObject, f_lasti, NO_PREV_FIELD))
#if LE_HAS_FRAME_STATE
#define FO_state FMUT(DEF_FIELD(PyFrameObject, f_state, NO_PREV_FIELD))
#define FO_stackdepth \
    FMUT(DEF_FIELD(PyFrameObject, f_stackdepth, NO_PREV_FIELD))
#else
#define GEN_running FMUT(DEF_FIELD(PyGenObject, gi_running, NO_PREV_FIELD))
#define FO_executing FMUT(DEF_FIELD(PyFrameObject, f_executing, NO_PREV_FIELD))
#define FO_stacktop FMUT(DEF_FIELD(PyFrameObject, f_stacktop, NO_PREV_FIELD))
#endif
#define TSTATE_exc_info FMUT(DEF_FIELD(PyThreadState, exc_info, NO_PREV_FIELD))
#define TSTATE_frame FMUT(DEF_FIELD(PyThreadState, frame, NO_PREV_FIELD))
#endif
/* a code's layout (psyco.h:le_gen_layout_t) */
#define LAYOUT_globals FMUT(DEF_FIELD(le_gen_layout_t, globals, NO_PREV_FIELD))
#define LAYOUT_builtins \
    FMUT(DEF_FIELD(le_gen_layout_t, builtins, NO_PREV_FIELD))
/* by le_gen_layout_index less one: the place's unit */
#define LAYOUT_entries       \
    FMUT(DEF_ARRAY(code_t *, \
                   offsetof(le_gen_layout_t, entries) + sizeof(code_t *)))

/* What a step reads and writes of a generator, or of a virtual one's
   record (mechanisms/frames.h:le_gen_record_t), which keeps the same
   fields; both end a step that didn't pause in the usual way with
   le_gen_step_end and its two forms. The fields of the frame (globals,
   builtins, locals) are read on the frame's base (gen_frame_base). */
struct gen_layout {
    defield_t exc_previous, locals, globals, builtins;
#if LE_HAS_INTERPRETER_FRAME
    defield_t state, place, previous, stack;
    long frame_ofs;
#endif
    long exc_ofs;
};
/* a record's word that names the record its yield from steps, or its
   chain's top while a chain's step runs it (eval_hook.c) */
#define GEN_chain FMUT(DEF_FIELD(PyGenObject, gi_weakreflist, NO_PREV_FIELD))
/* a plain generator's record's segment, or NULL (segments.h) */
#define GEN_seg \
    FMUT(DEF_FIELD(LE_GEN_SEG_HOLDER, LE_GEN_SEG_FIELD, NO_PREV_FIELD))
/* a segment's call address */
#define SEG_call FMUT(DEF_FIELD(le_gen_seg_t, call, NO_PREV_FIELD))
static struct gen_layout gen_layout, record_layout;
#if LE_HAS_INTERPRETER_FRAME
/* a record's words, as its frame's */
#define REC_words                                                 \
    FMUT(DEF_ARRAY(PyObject *, offsetof(PyGenObject, gi_iframe) + \
                                   offsetof(le_frame_t, localsplus)))
static void
gen_layouts_init(void)
{
    struct gen_layout g = {
        GEN_exc_previous, GEN_locals,
        GEN_globals,      GEN_builtins,
        GEN_frame_state,  GEN_place,
        GEN_previous,
#if LE_HAS_FRAME_STACKREFS
        GEN_stackpointer,
#else
        GEN_stacktop,
#endif
        LE_GEN_FRAME_OFS, offsetof(PyGenObject, gi_exc_state)};
    /* a record is laid out as a generator */
    gen_layout = g;
    record_layout = g;
}

/* the base the fields of the frame of 'vobj', a generator or record, are
   read on: itself, its frame inside it */
static vinfo_t *
gen_frame_base(PsycoObject *po, vinfo_t *vobj)
{
    (void)po;
    vinfo_incref(vobj);
    return vobj;
}
#else
/* a record's words, its frame object's */
#define REC_words FMUT(DEF_ITEMS(PyFrameObject, f_localsplus))
static void
gen_layouts_init(void)
{
    /* a record is a generator, its runs ended as a generator's */
    struct gen_layout g = {GEN_exc_previous, FO_locals, FO_globals,
                           FO_builtins, offsetof(PyGenObject, gi_exc_state)};
    gen_layout = g;
    record_layout = g;
}

static vinfo_t *
gen_frame_base(PsycoObject *po, vinfo_t *vobj)
{
    return psyco_get_field(po, vobj, GEN_frame);
}
#endif

/* the code object in the field 'df' of the generator, or of the record a
   frame word holds (yield_resumable), 'vgen': read once, kept in its
   vinfo, so that it can be promoted */
static vinfo_t *
code_of(PsycoObject *po, vinfo_t *vgen, defield_t df)
{
    vinfo_t *v = vinfo_getitem(vgen, iGEN_CODE);
    if (v != NULL) {
        vinfo_incref(v);
        return v;
    }
    v = psyco_get_field(po, vgen, df);
    if (v == NULL)
        return NULL;
#if LE_HAS_FRAME_STACKREFS
    {
        vinfo_t *vmask = vinfo_new(CompileTime_New(~(long)Py_TAG_BITS));
        vinfo_t *vo = integer_and(po, v, vmask);
        vinfo_decref(vmask, po);
        vinfo_decref(v, po);
        if (vo == NULL)
            return NULL;
        v = vo;
    }
#endif
    vinfo_incref(v);
    vinfo_setitem(po, vgen, iGEN_CODE, v);
    return v;
}

/* whether 'cc' holds at run time, -1 on error (or a promotion) */
static int
gen_test(PsycoObject *po, condition_code_t cc)
{
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}

/* the same, with a constant */
static int
gen_field_test_i(PsycoObject *po, vinfo_t *vi, defield_t df, long value,
                 int op)
{
    condition_code_t cc;
    vinfo_t *vf = psyco_get_field(po, vi, df);
    if (vf == NULL)
        return -1;
    cc = integer_cmp_i(po, vf, value, op);
    vinfo_decref(vf, po);
    return gen_test(po, cc);
}

#if !LE_HAS_INTERPRETER_FRAME
/* whether the generator's frame object 'vbase' ended its step not paused,
   as gen_send_ex tells: 1, 0, or -1 on an error */
static int
gen_frame_ended(PsycoObject *po, vinfo_t *vbase)
{
#if LE_HAS_FRAME_STATE
    return gen_field_test_i(po, vbase, FO_state, FRAME_SUSPENDED, Py_NE);
#else
    return gen_field_test_i(po, vbase, FO_stacktop, 0, Py_EQ);
#endif
}
#endif

/* stores the constant 'value' in the field 'df' of 'vi' */
static bool
gen_put_i(PsycoObject *po, vinfo_t *vi, defield_t df, long value)
{
    vinfo_t *v = vinfo_new(CompileTime_New(value));
    bool ok = psyco_put_field(po, vi, df, v);
    vinfo_decref(v, po);
    return ok;
}

#if LE_HAS_INTERPRETER_FRAME
/* the thread's innermost frame */
static vinfo_t *
gen_current_frame(PsycoObject *po, vinfo_t *vts)
{
#if LE_HAS_TSTATE_CURRENT_FRAME
    return psyco_get_field(po, vts, TSTATE_current_frame);
#else
    vinfo_t *v, *vcframe = psyco_get_field(po, vts, TSTATE_gen_cframe);
    if (vcframe == NULL)
        return NULL;
    v = psyco_get_field(po, vcframe, CFRAME_current_frame);
    vinfo_decref(vcframe, po);
    return v;
#endif
}
#endif

/* the entry in the table 't' at 'vindex' (le_gen_layout_index), tested:
   1 with it in '*ventry' if there is one, 0 if none, -1 on error */
static int
gen_entry_at(PsycoObject *po, vinfo_t *vt, vinfo_t *vindex, vinfo_t **ventry)
{
    vinfo_t *ve = psyco_get_field_array(po, vt, LAYOUT_entries, vindex);
    int r;
    if (ve == NULL)
        return -1;
    r = gen_test(po, integer_cmp_i(po, ve, 0, Py_EQ));
    if (r != 0) {
        vinfo_decref(ve, po);
        return r < 0 ? -1 : 0;
    }
    *ventry = ve;
    return 1;
}

/* le_gen_layout_index less one, as LAYOUT_entries is indexed, of the
   frame whose base is 'vbase' (gen_frame_base), of code 'co' */
static vinfo_t *
gen_direct_index(PsycoObject *po, PyCodeObject *co, vinfo_t *vbase)
{
#if LE_HAS_INTERPRETER_FRAME
    vinfo_t *vstart, *vdiff, *vindex, *vplace;
    vplace = psyco_get_field(po, vbase, GEN_place);
    if (vplace == NULL)
        return NULL;
    vstart = vinfo_new(CompileTime_New((long)_PyCode_CODE(co)));
    vdiff = integer_sub(po, vplace, vstart, false);
    vinfo_decref(vstart, po);
    vinfo_decref(vplace, po);
    vindex = vdiff == NULL ? NULL : integer_urshift_i(po, vdiff, 1);
    vinfo_xdecref(vdiff, po);
    return vindex;
#else
    /* f_lasti in units: a new frame's -1 stays -1 */
    vinfo_t *vlasti = psyco_get_field(po, vbase, FO_lasti), *v;
    (void)co;
    if (vlasti == NULL || LE_HAS_LASTI_IN_INSTRUCTIONS)
        return vlasti;
    v = integer_rshift_i(po, vlasti, 1);
    vinfo_decref(vlasti, po);
    return v;
#endif
}

/* 'vg', or the field 'df' of 'vgen' where 'vg' is NULL, compared with
   'v' by 'op', as gen_test */
static int
gen_value_test(PsycoObject *po, vinfo_t *vg, vinfo_t *vgen, defield_t df,
               vinfo_t *v, int op)
{
    condition_code_t cc;
    vinfo_t *vf =
        vg != NULL ? (vinfo_incref(vg), vg) : psyco_get_field(po, vgen, df);
    if (vf == NULL)
        return -1;
    cc = integer_cmp(po, vf, v, op);
    vinfo_decref(vf, po);
    return gen_test(po, cc);
}

/* eval_breaker tested before a step, as gen_test: set, the step is left
   to its fallback, whose entry handles the event. But for the first step
   of a pending generator ('starting'), which nothing but compiled code
   can reach, an event that can't raise (a GC run, a GIL drop) is handled
   here, as a direct call's is (psyco_call_pyfunc), and the step stays
   direct: a collection scheduled as the step comes would otherwise make
   the generator real, and with it every generator its body steps. */
static int
gen_breaker_test(PsycoObject *po, vinfo_t *vts, bool starting)
{
    condition_code_t cc = le_eval_breaker_test_on(po, vts);
    vinfo_t *handled;
    if (!starting || cc == CC_ERROR)
        return gen_test(po, cc);
    if (!runtime_condition_f(po, cc))
        return 0;
    {
        char main_call = po->pr.main_call;
        po->pr.main_call = 0;
        handled = psyco_generic_call(po, le_eval_breaker_handle_quiet,
                                     CfReturnTypeInt | CfPyErrIfNeg, "");
        po->pr.main_call = main_call;
    }
    cc = handled == NULL ? CC_ERROR : integer_non_null(po, handled);
    vinfo_xdecref(handled, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_t(po, cc) ? 0 : 1;
}

/* the tests that don't depend on the generator's state: tracing or
   another eval hook, a pending event, and globals and builtins other than
   those the entries of the table 'vt' were compiled for: 'vg' and 'vb',
   or where those are NULL the fields of 'vgen' laid out as 'L'; as
   gen_test. Where 'resumed' (resumed_with_tests), of the first three only
   a call's threshold is compared, which a code given events of its own
   trips, and only where 'co' isn't the code being compiled. A record already
   made ('vgen' laid out as a record) has its globals and builtins untested:
   vgen_start made it only for the table's, which the table keeps
   (eval_hook.c:le_gen_layout_clear), and a frame's never change.
   'starting' as for gen_breaker_test. */
static int
gen_run_tests(PsycoObject *po, PyCodeObject *co, vinfo_t *vt, vinfo_t *vts,
              vinfo_t *vgen, const struct gen_layout *L, vinfo_t *vg,
              vinfo_t *vb, bool resumed, bool starting)
{
    vinfo_t *tg, *tb;
    int r;
    if (resumed) {
        if (co != po->pr.co && (r = call_refused(po, vts, co)) != 0)
            return r;
    }
    else {
        if ((r = call_refused(po, vts, co)) != 0)
            return r;
        if ((r = gen_breaker_test(po, vts, starting)) != 0)
            return r;
#if !LE_HAS_INTERPRETER_FRAME
        /* the frame links to the thread's innermost frame while it runs;
           with none (compiled code run from C without one) the step is
           left to gen_send_ex */
        if ((r = gen_field_test_i(po, vts, TSTATE_frame, 0, Py_EQ)) != 0)
            return r;
#endif
    }
    if (L == &record_layout && vg == NULL)
        return 0;
    tg = psyco_get_field(po, vt, LAYOUT_globals);
    tb = psyco_get_field(po, vt, LAYOUT_builtins);
    r = tg == NULL || tb == NULL
            ? -1
            : gen_value_test(po, vg, vgen, L->globals, tg, Py_NE);
    if (r == 0)
        r = gen_value_test(po, vb, vgen, L->builtins, tb, Py_NE);
    vinfo_xdecref(tg, po);
    vinfo_xdecref(tb, po);
    return r;
}

/* The tests before a direct step of the run-time generator, or virtual
   generator's record, 'vgen' (laid out as 'L') of code 'co', whose table
   is 't', on the thread state 'vts': 1 if all pass, with the entry to
   call in '*ventry' and the frame's base (gen_frame_base) in '*vbase', 0
   for the step's fallback instead (anything gen_send_ex2 or face_step
   would do other than run the entry: the generator running or finished,
   or not started when the value sent may not be None, frame locals made,
   gen_run_tests, no entry compiled yet), -1 on error. 'resumed' as for
   gen_run_tests. */
static int
gen_step_tests(PsycoObject *po, const struct gen_layout *L, vinfo_t *vgen,
               PyCodeObject *co, le_gen_layout_t *t, vinfo_t *vts,
               bool sends_any, bool resumed, vinfo_t **vbase, vinfo_t **ventry)
{
    vinfo_t *vt, *vindex, *vb;
    int r;
#if LE_HAS_INTERPRETER_FRAME
    if ((r = gen_field_test_i(po, vgen, L->state, FRAME_EXECUTING, Py_GE)) !=
            0 ||
        (sends_any && (r = gen_field_test_i(po, vgen, L->state, FRAME_CREATED,
                                            Py_EQ)) != 0))
        return r < 0 ? -1 : 0;
    vb = gen_frame_base(po, vgen);
#else
    /* finished (no frame), or running */
#if !LE_HAS_FRAME_STATE
    if ((r = gen_field_test_i(po, vgen, GEN_running, 0, Py_NE)) != 0)
        return r < 0 ? -1 : 0;
#endif
    vb = gen_frame_base(po, vgen);
    if (vb == NULL)
        return -1;
    r = gen_test(po, integer_cmp_i(po, vb, 0, Py_EQ));
#if LE_HAS_FRAME_STATE
    if (r == 0)
        r = gen_field_test_i(po, vb, FO_state, FRAME_EXECUTING, Py_GE);
    if (r == 0 && sends_any)
        r = gen_field_test_i(po, vb, FO_state, FRAME_CREATED, Py_EQ);
#else
    if (r == 0)
        r = gen_field_test_i(po, vb, FO_stacktop, 0, Py_EQ);
    if (r == 0 && sends_any)
        r = gen_field_test_i(po, vb, FO_lasti, -1, Py_EQ);
#endif
    if (r != 0) {
        vinfo_decref(vb, po);
        return r < 0 ? -1 : 0;
    }
#endif
    if ((r = gen_field_test_i(po, vb, L->locals, 0, Py_NE)) != 0) {
        vinfo_decref(vb, po);
        return r < 0 ? -1 : 0;
    }
    vt = vinfo_new(CompileTime_New((long)t));
    r = gen_run_tests(po, co, vt, vts, vb, L, NULL, NULL, resumed, false);
    if (r == 0) {
        /* the entry at the frame's place */
        vindex = gen_direct_index(po, co, vb);
        r = vindex == NULL ? -1 : gen_entry_at(po, vt, vindex, ventry);
        vinfo_xdecref(vindex, po);
    }
    else
        r = r < 0 ? -1 : 0;
    vinfo_decref(vt, po);
    if (r != 1) {
        vinfo_decref(vb, po);
        return r;
    }
    *vbase = vb;
    return 1;
}

/* whether the pending generator 'vgen' of code 'co' can become virtual
   at its first step: a plain generator whose body runs compiled, bound
   from its positional arguments alone. One whose body takes the iterator
   of its argument has it taken by the consumer instead, so only from an
   iterable whose iter() can't be seen, its type promoted here (at a site
   that has seen too many, it is made real). 1, 0, or -1 (a promotion or
   an error). */
static int
vgen_startable(PsycoObject *po, vinfo_t *vgen, PyCodeObject *co)
{
    vinfo_t *args = vgen->array->items[iGENEXPR_ARGS];
    bool takes_iter;
    PyTypeObject *tp;
    int r;
    if (!pending_steppable(co) || args == NULL ||
        PsycoTuple_Load(args) != co->co_argcount ||
        le_gen_record_start_unit(co, &takes_iter) < 0)
        return 0;
    if (!takes_iter)
        return 1;
    r = Psyco_NeedTypeMega(po, PsycoTuple_GET_ITEM(args, 0), &tp);
    return r > 0 ? iter_cannot_raise(po, tp) : r;
}

/* 'v' put in word 'k' of a record whose words are on 'vwords' (its
   frame's base, gen_frame_base), made real first, the word taking a
   reference to it */
static bool
record_word_put(PsycoObject *po, vinfo_t *vwords, int k, vinfo_t *v)
{
    vinfo_t *w;
    bool ok;
    if (!compute_vinfo(v, po))
        return false;
#if LE_HAS_FRAME_STACKREFS
    w = psyco_stackref_from_steal(po, v);
#else
    w = v;
    vinfo_incref(w);
#endif
    ok = w != NULL && psyco_put_nth_field(po, vwords, REC_words, k, w);
    vinfo_xdecref(w, po);
    if (ok)
        consume_reference(po, v);
    return ok;
}

/* the free variables' cells of the function 'vfunc' of code 'co' put in
   the words of its record, on 'vwords' (record_word_put), as its
   COPY_FREE_VARS would (genrecord.c:le_gen_record_start does it in C): 1,
   or 0 where the cells aren't known, or -1 on error */
static int
record_frees_put(PsycoObject *po, vinfo_t *vwords, vinfo_t *vfunc,
                 PyCodeObject *co)
{
    vinfo_t *freebuf[MAX_CALL_FREES], **frees = NULL;
    int nfrees = le_code_nfrees(co), ofs = le_code_nlocalsplus(co) - nfrees;
    int i, r = load_frees(po, vfunc, nfrees, freebuf, &frees);
    for (i = 0; r > 0 && i < nfrees; i++)
        if (!record_word_put(po, vwords, ofs + i, frees[i]))
            r = -1;
    return r;
}

#if LE_HAS_INTERPRETER_FRAME && !ALL_CHECKS
#define BLOCK_word FMUT(DEF_ARRAY(long, offsetof(le_compact_t, slots)))
/* le_gen_block_new's block for the function 'vfunc' of code 'co', its
   globals 'vglobals' and builtins 'vbuiltins', made inline: the block
   from the reuse lists where one is kept (psyco_compact_new), its words
   stored as the C would leave them (genrecord.c:le_gen_record_template),
   zeros too: a reused block holds what it held when it was freed.
   NULL with a Python exception raised, or with 'po' untouched and no
   exception where the words can't be had, for the call instead. */
static vinfo_t *
gen_block_inline(PsycoObject *po, PyCodeObject *co, long start, long nstack,
                 le_layout_t *layout, vinfo_t *vfunc, vinfo_t *vglobals,
                 vinfo_t *vbuiltins, bool *called)
{
    size_t n, i;
    long at[4];
    bool code_ref, ok = true;
    uintptr_t *w =
        le_gen_record_template(co, start, nstack, &n, at, &code_ref);
    vinfo_t *vblock, *v, *fields[4];
    *called = w == NULL;
    if (w == NULL) {
        PyErr_Clear();
        return NULL;
    }
    if (!compute_vinfo(vfunc, po) || !compute_vinfo(vglobals, po) ||
        !compute_vinfo(vbuiltins, po)) {
        PyMem_Free(w);
        return NULL;
    }
    vblock = psyco_compact_new(po, layout);
    if (runtime_condition_f(po, CC_E)) {
        PyMem_Free(w);
        vinfo_decref(vblock, po);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return NULL;
    }
    for (i = 0; ok && i < n; i++) {
        long ofs = (long)(i * sizeof(uintptr_t));
        if (ofs == at[1] || ofs == at[2] || ofs == at[3])
            continue;
        v = NULL;
        if (w[i] >= (uintptr_t)w && w[i] < (uintptr_t)(w + n))
            /* a pointer into the record itself (its frame's stack's) */
            v = integer_add_i(po, vblock,
                              (long)offsetof(le_compact_t, slots) +
                                  (long)(w[i] - (uintptr_t)w),
                              false);
        else
            v = vinfo_new(CompileTime_New((long)w[i]));
        ok = v != NULL &&
             psyco_put_field_offset(po, vblock, BLOCK_word, ofs, v);
        vinfo_xdecref(v, po);
    }
    PyMem_Free(w);
    if (ok && code_ref) {
        v = vinfo_new(CompileTime_New((long)co));
        ok = psyco_incref_v(po, v);
        vinfo_decref(v, po);
    }
    /* the frame's function, a reference it holds */
    fields[1] = NULL;
    if (ok && psyco_incref_v(po, vfunc)) {
#if LE_HAS_FRAME_STACKREFS
        fields[1] = psyco_stackref_from_steal(po, vfunc);
#else
        fields[1] = vfunc;
        vinfo_incref(vfunc);
#endif
    }
    fields[2] = vglobals;
    fields[3] = vbuiltins;
    ok = fields[1] != NULL;
    for (i = 1; ok && i < 4; i++)
        ok = psyco_put_field_offset(po, vblock, BLOCK_word, at[i], fields[i]);
    vinfo_xdecref(fields[1], po);
    if (!ok) {
        vinfo_decref(vblock, po);
        return NULL;
    }
    return vblock;
}
#endif

#if LE_HAS_INTERPRETER_FRAME && !ALL_CHECKS
#define REC_head FMUT(DEF_ARRAY(long, -(long)offsetof(le_compact_t, slots)))
#define REC_frame_obj \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, frame_obj, GEN_code))
#define REC_owner \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, owner, GEN_code))
#if LE_HAS_FRAME_STACKREFS || LE_HAS_FRAME_FUNCOBJ
#define REC_func \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, f_funcobj, GEN_code))
#else
#define REC_func \
    FMUT(DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, f_func, GEN_code))
#endif
#define REC_exc_value \
    FMUT(DEF_FIELD(PyGenObject, gi_exc_state.exc_value, GEN_code))
#if LE_HAS_FRAME_STACKREFS
#define WORD_NULL ((long)PyStackRef_NULL.bits)
#else
#define WORD_NULL 0L
#endif

/* the reference a frame's word 'w', just taken from it, held let go as
   frames.c's word_clear lets it go: a record's block dropped, anything
   else decref'd; nothing for NULL or, where words are _PyStackRefs, a
   tagged word, which holds none */
static bool
record_word_drop(PsycoObject *po, vinfo_t *w)
{
    condition_code_t cc;
    vinfo_t *vt;
    int r;
#if LE_HAS_FRAME_STACKREFS
    vinfo_t *vtag = vinfo_new(CompileTime_New(Py_TAG_BITS));
    vt = integer_and(po, w, vtag);
    vinfo_decref(vtag, po);
    if (vt == NULL)
        return false;
    cc = integer_non_null(po, vt);
    vinfo_decref(vt, po);
#else
    cc = integer_cmp_i(po, w, 0, Py_EQ);
#endif
    if ((r = gen_test(po, cc)) != 0)
        return r > 0;
    vt = psyco_get_field(po, w, OB_type);
    if (vt == NULL)
        return false;
    r = gen_test(po, integer_cmp_i(po, vt, (long)&le_gen_record_type, Py_EQ));
    vinfo_decref(vt, po);
    if (r < 0)
        return false;
    if (r > 0) {
        vinfo_t *vb =
            integer_add_i(po, w, -(long)offsetof(le_compact_t, slots), false);
        vinfo_t *v = vb == NULL ? NULL
                                : psyco_generic_call(po, le_compact_drop,
                                                     CfNoReturnValue, "v", vb);
        vinfo_xdecref(vb, po);
        if (v == NULL)
            return false;
        vinfo_decref(v, po);
        return true;
    }
    psyco_decref_rt(po, w);
    return true;
}

/* The end of a step of the record 'vobj' of code 'co' whose body
   returned 'vresult', run as le_gen_step_send_status runs it
   (genrecord.c:record_finish): where nothing but the frame's words and
   function need letting go, the record is marked ended and those let go
   inline, with 0 for the status and 'vresult' in 'out'. 1 for that, 0 for
   the C call instead, -1 on error. */
static int
record_end_inline(PsycoObject *po, const struct gen_layout *L, vinfo_t *vts,
                  vinfo_t *vobj, vinfo_t *vresult, PyCodeObject *co,
                  vinfo_array_t *out, vinfo_t **status)
{
    int k, r, n = le_code_nlocalsplus(co);
    vinfo_t *v, *vexpect;
    condition_code_t cc;
    if ((r = gen_test(po, integer_cmp_i(po, vresult, 0, Py_EQ))) != 0)
        return r < 0 ? -1 : 0;
    /* no face, run only here, not paused, with nothing of its own but
       its words and an empty stack */
    v = psyco_get_field(po, vobj, REC_head);
    if (v == NULL)
        return -1;
    vexpect = vinfo_new(CompileTime_New(LE_COMPACT_TAG));
    {
        vinfo_t *vt = integer_and(po, v, vexpect);
        vinfo_decref(vexpect, po);
        vinfo_decref(v, po);
        if (vt == NULL)
            return -1;
        cc = integer_non_null(po, vt);
        vinfo_decref(vt, po);
    }
    if ((r = gen_test(po, cc)) != 0 ||
        (r = gen_field_test_i(po, vobj, REC_owner, LE_FRAME_OWNED_BY_RECORD,
                              Py_NE)) != 0 ||
        (r = gen_field_test_i(po, vobj, L->state, FRAME_EXECUTING, Py_LT)) !=
            0 ||
        (r = gen_field_test_i(po, vobj, REC_frame_obj, 0, Py_NE)) != 0 ||
        (r = gen_field_test_i(po, vobj, L->locals, 0, Py_NE)) != 0 ||
        (r = gen_field_test_i(po, vobj, REC_exc_value, 0, Py_NE)) != 0)
        return r < 0 ? -1 : 0;
#if LE_HAS_FRAME_STACKREFS
    v = psyco_get_field(po, vobj, L->stack);
    vexpect = integer_add_i(po, vobj,
                            L->frame_ofs + offsetof(le_frame_t, localsplus) +
                                n * sizeof(_PyStackRef),
                            false);
    cc = v == NULL || vexpect == NULL ? CC_ERROR
                                      : integer_cmp(po, v, vexpect, Py_NE);
    vinfo_xdecref(v, po);
    vinfo_xdecref(vexpect, po);
    r = gen_test(po, cc);
#else
    r = gen_field_test_i(po, vobj, L->stack,
                         LE_HAS_RUNNING_STACK_HIDDEN ? -1 : n, Py_NE);
#endif
    if (r != 0)
        return r < 0 ? -1 : 0;

    /* ended: unlinked, then its words and function let go in the order
       CPython lets them go (genrecord.c:le_frame_clear) */
    v = psyco_get_field(po, vobj, L->exc_previous);
    if (v == NULL || !psyco_put_field(po, vts, TSTATE_exc_info, v)) {
        vinfo_xdecref(v, po);
        return -1;
    }
    vinfo_decref(v, po);
    if (!gen_put_i(po, vobj, L->exc_previous, 0) ||
        !gen_put_i(po, vobj, L->previous, 0) ||
        !gen_put_i(po, vobj, L->state, FRAME_CLEARED))
        return -1;
#if !LE_HAS_FRAME_STACKREFS
    if (LE_HAS_RUNNING_STACK_HIDDEN && !gen_put_i(po, vobj, L->stack, n))
        return -1;
#endif
    for (k = 0; k < n; k++) {
        int i = LE_HAS_FRAME_CLEARED_LAST_FIRST ? n - 1 - k : k;
        bool ok;
        v = psyco_get_nth_field(po, vobj, REC_words, i);
        if (v == NULL)
            return -1;
        {
            vinfo_t *vnull = vinfo_new(CompileTime_New(WORD_NULL));
            ok = psyco_put_nth_field(po, vobj, REC_words, i, vnull) &&
                 record_word_drop(po, v);
            vinfo_decref(vnull, po);
        }
        vinfo_decref(v, po);
        if (!ok)
            return -1;
    }
    v = psyco_get_field(po, vobj, REC_func);
    if (v == NULL)
        return -1;
    {
        vinfo_t *vnull = vinfo_new(CompileTime_New(WORD_NULL));
        bool ok = psyco_put_field(po, vobj, REC_func, vnull) &&
                  record_word_drop(po, v);
        vinfo_decref(vnull, po);
        vinfo_decref(v, po);
        if (!ok)
            return -1;
    }
    vresult->source = add_rtref(vresult->source);
    out->items[0] = vresult;
    *status = psyco_vi_Zero();
    return 1;
}
#endif

/* The first step of the pending generator 'vgen' of code 'co'
   (vgen_startable), whose table is 't': if its start has an entry and nothing
   would stop a direct step (gen_run_tests), it becomes a virtual generator,
   its record made with its arguments in its words, which the entry runs; 1
   with the entry in '*ventry', 0 for the step's fallback (the pending
   generator is made real), -1 on error. */
static int
vgen_start(PsycoObject *po, vinfo_t *vgen, PyCodeObject *co,
           le_gen_layout_t *t, vinfo_t *vts, vinfo_t **ventry)
{
    vinfo_t *vfunc = vgen->array->items[iGENEXPR_FUNC];
    vinfo_t *vglobals = vgen->array->items[iGENEXPR_GLOBALS];
    vinfo_t *args = vgen->array->items[iGENEXPR_ARGS];
    vinfo_t *vt, *vb, *vindex, *vrec, *vblock, *vc, *vwords, *viter = NULL;
    bool takes_iter;
    long start = le_gen_record_start_unit(co, &takes_iter);
    long nstack = takes_iter ? 1 + LE_HAS_GET_ITER_INDEX : 0;
    le_layout_t *layout = le_gen_block_layout(co);
    int r, i;
    if (layout == NULL) {
        PyErr_Clear(); /* out of memory */
        return 0;
    }
    if (callee_builtins(po, vfunc, vglobals, false, &vb) != 1)
        return 0;
    vt = vinfo_new(CompileTime_New((long)t));
    r = gen_run_tests(po, co, vt, vts, NULL, &record_layout, vglobals, vb,
                      false, true);
    if (r == 0) {
        /* the start's entry */
#if LE_HAS_INTERPRETER_FRAME
        vindex = vinfo_new(CompileTime_New(start + LE_HAS_FRAME_INSTR_PTR));
#else
        vindex = vinfo_new(CompileTime_New(-1));
#endif
        r = gen_entry_at(po, vt, vindex, ventry);
        vinfo_decref(vindex, po);
    }
    else
        r = r < 0 ? -1 : 0;
    vinfo_decref(vt, po);
    if (r <= 0) {
        vinfo_decref(vb, po);
        return r;
    }

    /* the iterator the body would take before RETURN_GENERATOR; then
       the record, which the virtual generator holds in place of its
       arguments, then its words, that iterator (and NULL) its stack */
    if (takes_iter) {
        viter = PsycoObject_GetIter(po, PsycoTuple_GET_ITEM(args, 0));
        if (viter == NULL)
            goto error;
    }
#if LE_HAS_INTERPRETER_FRAME && !ALL_CHECKS
    {
        bool called;
        vblock = gen_block_inline(po, co, start, nstack, layout, vfunc,
                                  vglobals, vb, &called);
        if (called)
#endif
            vblock = psyco_generic_call(
                po, le_gen_block_new, CfReturnTypePtr | CfPyErrIfNull, "vlll",
                vfunc, start, nstack, (long)layout);
#if LE_HAS_INTERPRETER_FRAME && !ALL_CHECKS
    }
#endif
    vinfo_decref(vb, po);
    vb = NULL;
    if (vblock == NULL)
        goto error;
    vrec = integer_add_i(po, vblock, offsetof(le_compact_t, slots), true);
    if (vrec == NULL) {
        vinfo_decref(vblock, po);
        goto error;
    }
    vc = PsycoCompact_New(po, vblock, layout);
    vinfo_incref(args);
    PsycoVgen_FromPending(po, vgen, vrec, vc);
    vwords = gen_frame_base(po, vrec);
    if (vwords == NULL) {
        vinfo_decref(args, po);
        goto error;
    }
    for (i = 0; i < co->co_argcount; i++)
        if (!record_word_put(po, vwords, i, PsycoTuple_GET_ITEM(args, i))) {
            vinfo_decref(vwords, po);
            vinfo_decref(args, po);
            goto error;
        }
    vinfo_decref(args, po);
    if (viter != NULL) {
        if (!record_word_put(po, vwords, le_code_nlocalsplus(co), viter)) {
            vinfo_decref(vwords, po);
            goto error;
        }
        vinfo_decref(viter, po);
        viter = NULL;
    }
    if (le_code_ncells(co) == 0 && le_code_nfrees(co) > 0) {
        r = record_frees_put(po, vwords, vfunc, co);
        if (r != 0)
            vinfo_decref(vwords, po);
        if (r < 0)
            goto error;
        if (r > 0)
            return 1;
    }
    vinfo_decref(vwords, po);
    if (le_code_ncells(co) > 0 || le_code_nfrees(co) > 0) {
        vinfo_t *vstatus = psyco_generic_call(po, le_gen_record_start,
                                              CfReturnTypeInt | CfPyErrIfNeg,
                                              "vv", vrec, vfunc);
        if (vstatus == NULL)
            goto error;
        vinfo_decref(vstatus, po);
    }
    return 1;

error:
    vinfo_xdecref(vb, po);
    vinfo_xdecref(viter, po);
    vinfo_decref(*ventry, po);
    *ventry = NULL;
    return -1;
}

/* The coroutine a call of 'vfunc' (code 'co') makes, its parameters
   bound to 'args' (bound_params), written here as CPython's call and
   RETURN_GENERATOR write it (frames.c:le_gen_new), its parameters in its
   words and its cells made as vgen_start makes a record's. Not where
   CPython would record its origin or give it to a wrapper, nor while
   tracing or under another eval hook. Where a generator's call runs its
   frame in ceval, which counts it, the recursion limit is tested as for a
   direct call; not where the call counts it 'untested' (an f(*a, **kw)
   call). 1 with the
   coroutine in '*out', 0 for the real call, -1 with an exception. */
static int
coro_make(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co, vinfo_t *args,
          bool untested, vinfo_t **out)
{
    bool takes_iter;
    long start = le_gen_record_start_unit(co, &takes_iter);
    int i, r, n = PsycoTuple_Load(args);
    vinfo_t *vts, *vgen, *vwords;
    if (start < 0 || takes_iter || n != code_nparams(co))
        return 0;
    vts = load_tstate(po);
    if (vts == NULL)
        return -1;
    r = call_checked(po, vts);
    if (r > 0)
        r = direct_call_refused(po, vts, co) ? 1 : coro_watched(po, vts);
#if LE_HAS_INTERPRETER_FRAME
    /* a level that could pass the limit is the real call */
    if (r == 0 && !untested) {
        condition_code_t cc = psyco_depth_low(po, 1);
        r = cc == CC_ERROR ? -1 : runtime_condition_f(po, cc);
    }
#else
    (void)untested;
#endif
    vinfo_decref(vts, po);
    if (r != 0)
        return r < 0 ? -1 : 0;
    /* the arguments made real before the coroutine, whose words are NULL
       until they are written */
    for (i = 0; i < n; i++)
        if (!compute_vinfo(PsycoTuple_GET_ITEM(args, i), po))
            return -1;
    vgen = psyco_generic_call(po, le_gen_new, CfCommonNewRefPyObject, "vl",
                              vfunc, start);
    if (vgen == NULL)
        return -1;
    Psyco_AssertType(po, vgen, &PyCoro_Type);
    vwords = gen_frame_base(po, vgen);
    if (vwords == NULL)
        goto error;
    for (i = 0; i < n; i++)
        if (!record_word_put(po, vwords, i, PsycoTuple_GET_ITEM(args, i))) {
            vinfo_decref(vwords, po);
            goto error;
        }
    r = 0;
    if (le_code_ncells(co) == 0 && le_code_nfrees(co) > 0)
        r = record_frees_put(po, vwords, vfunc, co);
    vinfo_decref(vwords, po);
    if (r < 0)
        goto error;
    if (r == 0 && (le_code_ncells(co) > 0 || le_code_nfrees(co) > 0)) {
        vinfo_t *status = psyco_generic_call(po, le_gen_record_start,
                                             CfReturnTypeInt | CfPyErrIfNeg,
                                             "vv", vgen, vfunc);
        if (status == NULL)
            goto error;
        vinfo_decref(status, po);
    }
    *out = vgen;
    return 1;

error:
    vinfo_decref(vgen, po);
    return -1;
}

/* whether the instruction being compiled is the FOR_ITER of a loop with
   no yield in it, so that a generator it steps is dropped before the body
   pauses, or made real at the pause if something still holds it */
static bool
loop_has_no_yield(PsycoObject *po)
{
    le_code_t c = le_code(po->pr.co);
    le_instr_t in = le_instr(c, po->pr.next_instr);
    int pos;
    if (in.op != FOR_ITER)
        return false;
    for (pos = in.next; pos < in.target;) {
        le_instr_t body = le_instr(c, pos);
        if (body.op == YIELD_VALUE || body.op == YIELD_FROM)
            return false;
        pos = body.next;
    }
    return true;
}

/* le_iter_send of the real generator of the record 'rec' a frame word
   holds (yield_resumable) */
static int
record_iter_send(PyObject *rec, PyObject *v, PyObject *out[])
{
    PyObject *gen;
    int r;
    if (rec == le_gen_chain_ended)
        return le_gen_chain_take(out);
    gen = le_gen_record_real(rec);
    if (gen == NULL)
        return -1;
    r = le_iter_send(gen, v, out);
    Py_DECREF(gen);
    return r;
}

#if LE_STACK_SEGMENTS
/* le_iter_send, its result widened for le_call_as_direct */
static long
iter_send_long(PyObject *iter, PyObject *v, PyObject *out[])
{
    return le_iter_send(iter, v, out);
}
static long
record_iter_send_long(PyObject *rec, PyObject *v, PyObject *out[])
{
    return record_iter_send(rec, v, out);
}
#endif

/* Whether a record held in the frame being compiled (pycompiler.c:
   records_held) is stepped just after the step that resumed that frame
   tested tracing, the eval hook and pending events for its code, with
   nothing run since. A held record is only ever in a word of a paused
   record's frame, under the value of the yield from that steps it; only
   compiled code resumes such a frame, at that yield, which goes straight
   back to the send, or C stepping the chain the frame is in at its
   innermost (eval_hook.c:le_gen_chain_send_status), after the step of the
   chain's top tested them for that top's code (and the walk, sys.
   monitoring's tools of each level's). (ceval doesn't test eval_breaker
   after a yield from either.) Not in a frame inlined into the one being
   compiled. */
static bool
resumed_with_tests(PsycoObject *po)
{
    return !po->pr.inline_depth &&
           psyco_generator_mode(po) == GENEXPR_RESUMABLE;
}

/* A chain's innermost stepped by compiled code (gen_send): the record
   'vtop' the step was of, of code 'co', and the thread's recursion count
   before le_gen_chain_enter counted the levels above. Where 'mixed', the
   levels' code is not all co. Where 'ended', the innermost ended and the
   level stepped is its parent, sent its outcome
   (le_gen_chain_ended_status). */
struct chain_step {
    vinfo_t *vtop, *vcount;
    PyCodeObject *co;
    bool mixed, ended;
};

static vinfo_t *
gen_send(PsycoObject *po, vinfo_t *vgen, vinfo_t *varg, PyCFunction send,
         vinfo_array_t *out, int through_c, const struct chain_step *chain);

/* the step of the record 'vobj' whose word says it steps a chain, as
   le_gen_chain_send_status makes it, on the thread state 'vts': as
   gen_send */
static vinfo_t *
gen_chain_step(PsycoObject *po, vinfo_t *vts, vinfo_t *vobj, vinfo_t *varg,
               vinfo_array_t *out)
{
    vinfo_t *vsent =
        varg != NULL ? (vinfo_incref(varg), varg) : psyco_vi_None();
    vinfo_t *v;
    if (out != NULL)
        v = psyco_generic_call(po, le_gen_chain_send_status,
                               CfReturnTypeInt | CfPyErrIfNeg, "vvvA", vts,
                               vobj, vsent, out);
    else if (varg != NULL)
        v = psyco_generic_call(po, le_gen_chain_send, CfCommonNewRefPyObject,
                               "vvv", vts, vobj, vsent);
    else
        v = psyco_generic_call(po, le_gen_chain_next, CfCommonIterNext, "vvv",
                               vts, vobj, vsent);
    vinfo_decref(vsent, po);
    return v;
}

/* While a chain's step is compiled, the top record's vinfo holds its
   innermost, the count before the step, the top's code and, where the
   levels' code differs, a mark: so that the innermost's code can be
   promoted, the promotion compiling the step again from there (gen_send).
   No field of a run-time record is kept at these indices: only its type
   and code are. The code is a fixed constant, so that the state is never
   taken for a merge point's that lacks these: deep in a virtual value (a
   generator a zip or enumerate steps), what a snapshot lacks is otherwise
   dropped, and the step would start again from the top, counting its
   levels again, for ever. */
#define iGEN_CHAIN_INNER (iGEN_CODE + 8)
#define iGEN_CHAIN_COUNT (iGEN_CHAIN_INNER + 1)
#define iGEN_CHAIN_CODE (iGEN_CHAIN_INNER + 2)
#define iGEN_CHAIN_MIXED (iGEN_CHAIN_INNER + 3)

/* the step of 'chain' compiled, or failed other than by the promotion
   of its innermost's code (whose compile goes on from it): the top's
   vinfo no longer holds it (gen_chain_inner) */
static void
chain_compiled(PsycoObject *po, const struct chain_step *chain)
{
    if (PycException_Occurred(po) && is_virtualtime(po->pr.exc->source) &&
        psyco_vsource_is_promotion(po->pr.exc->source))
        return;
    vinfo_setitem(po, chain->vtop, iGEN_CHAIN_INNER, NULL);
    vinfo_setitem(po, chain->vtop, iGEN_CHAIN_COUNT, NULL);
    vinfo_setitem(po, chain->vtop, iGEN_CHAIN_MIXED, NULL);
    vinfo_setitem(po, chain->vtop, iGEN_CHAIN_CODE, NULL);
}

/* The step of the record 'vtop' of code 'co' whose word says it steps a
   chain, made at the chain's innermost (le_gen_chain_enter) by a direct
   call, as gen_send steps a record a frame word holds, where it has
   compiled code; else from C. With the innermost already in vtop's vinfo,
   the step goes on from there. As gen_send. */
static vinfo_t *
gen_chain_inner(PsycoObject *po, vinfo_t *vts, vinfo_t *vtop, PyCodeObject *co,
                vinfo_t *varg, PyCFunction send, vinfo_array_t *out,
                int through_c)
{
    struct chain_step chain = {vtop, NULL, co, false, false};
    vinfo_t *vinner = vinfo_getitem(vtop, iGEN_CHAIN_INNER), *v;
    if (vinner != NULL) {
        chain.co = (PyCodeObject *)CompileTime_Get(
                       vinfo_getitem(vtop, iGEN_CHAIN_CODE)->source)
                       ->value;
        chain.vcount = vinfo_getitem(vtop, iGEN_CHAIN_COUNT);
        chain.mixed = vinfo_getitem(vtop, iGEN_CHAIN_MIXED) != NULL;
        v = gen_send(po, vinner, varg, send, out, through_c, &chain);
        chain_compiled(po, &chain);
        return v;
    }
    chain.vcount = psyco_get_field(po, vts, TSTATE_depth);
    if (chain.vcount == NULL)
        return NULL;
    vinner = psyco_generic_call(po, le_gen_chain_enter,
                                CfReturnTypePtr | CfNoPython | CfNoBlock, "vv",
                                vts, vtop);
#if LE_HAS_MONITORING
    if (vinner != NULL) {
        vinfo_t *vmask = vinfo_new(CompileTime_New(LE_GEN_CHAIN_MIXED));
        int r;
        v = integer_and(po, vinner, vmask);
        vinfo_decref(vmask, po);
        r = v == NULL ? -1 : gen_test(po, integer_NON_NULL(po, v));
        if (r != 0) {
            vmask = vinfo_new(CompileTime_New(~(long)LE_GEN_CHAIN_MIXED));
            v = r < 0 ? NULL : integer_and(po, vinner, vmask);
            vinfo_decref(vmask, po);
            vinfo_decref(vinner, po);
            vinner = v;
            chain.mixed = true;
        }
    }
#endif
    if (vinner == NULL) {
        vinfo_decref(chain.vcount, po);
        return NULL;
    }
    Psyco_AssertType(po, vinner, &le_gen_record_type);
    vinfo_setitem(po, vtop, iGEN_CHAIN_INNER, vinner);
    vinfo_setitem(po, vtop, iGEN_CHAIN_COUNT, chain.vcount);
    vinfo_setitem(po, vtop, iGEN_CHAIN_CODE,
                  vinfo_new(CompileTime_NewSk(sk_new((long)co, SkFlagFixed))));
    if (chain.mixed)
        vinfo_setitem(po, vtop, iGEN_CHAIN_MIXED, psyco_vi_One());
    v = gen_send(po, vinner, varg, send, out, through_c, &chain);
    chain_compiled(po, &chain);
    return v;
}

/* the code of every level of 'chain', or 0 where they differ, for
   eval_hook.c */
static long
chain_one(const struct chain_step *chain)
{
    return chain->mixed ? 0 : (long)chain->co;
}

/* the thread's recursion count put back as it was before 'chain''s
   step counted its levels */
static bool
chain_count_back(PsycoObject *po, vinfo_t *vts, const struct chain_step *chain)
{
    return psyco_generic_call(po, le_gen_chain_count_back,
                              CfNoReturnValue | CfNoPython | CfNoBlock, "vv",
                              vts, chain->vcount) != NULL;
}

/* The innermost 'vobj' of 'chain' ended its run with 'vresult': its
   parent stepped by a direct call where le_gen_chain_ended_status says it
   can be, its outcome sent, as gen_send steps the innermost; else the
   outcome of the whole step. As gen_send. */
static vinfo_t *
gen_chain_parent(PsycoObject *po, vinfo_t *vts, vinfo_t *vobj,
                 vinfo_t *vresult, vinfo_t *varg, PyCFunction send,
                 vinfo_array_t *out, int through_c,
                 const struct chain_step *chain)
{
    vinfo_array_t *got = array_new(1);
    vinfo_t *vst, *vgot, *v;
    int r;
    vst = psyco_generic_call(
        po, le_gen_chain_ended_status, CfReturnTypeInt | CfPyErrIfNeg,
        "vvvvlA", vts, chain->vtop, vobj, vresult, chain_one(chain), got);
    vgot = got->items[0];
    array_release(got);
    if (vst == NULL)
        return NULL;
    r = gen_test(po, integer_cmp_i(po, vst, LE_GEN_CHAIN_PARENT, Py_NE));
    if (r == 0) {
        struct chain_step parent = *chain;
        parent.ended = true;
        /* borrowed: its holder still holds it */
        vgot->source = remove_rtref(vgot->source);
        Psyco_AssertType(po, vgot, &le_gen_record_type);
        v = gen_send(po, vgot, varg, send, out, through_c, &parent);
        vinfo_decref(vgot, po);
    }
    else if (r < 0) {
        vinfo_decref(vgot, po);
        v = NULL;
    }
    else if (out != NULL) {
        /* the step's own outcome */
        out->items[0] = vgot;
        vinfo_incref(vst);
        v = vst;
    }
    else {
        consume_reference(po, vgot);
        v = psyco_generic_call(
            po, le_gen_chain_outcome,
            varg != NULL ? CfCommonNewRefPyObject : CfCommonIterNext, "vvl",
            vst, vgot, (long)(varg != NULL));
        vinfo_decref(vgot, po);
    }
    vinfo_decref(vst, po);
    return v;
}

/* After the innermost 'vobj' of 'chain', of code 'co', paused: its word's
   tag (le_gen_chain_enter) taken off where its pause left it, and whether
   the rest is le_gen_chain_yielded's: a frame walk marked levels, or a
   tool may want their yields (eval_hook.c:chain_traced). 1, 0, or -1. */
static int
chain_paused(PsycoObject *po, vinfo_t *vts, vinfo_t *vobj, PyCodeObject *co,
             const struct chain_step *chain)
{
    vinfo_t *vw = psyco_get_field(po, vobj, GEN_chain), *vone, *vbit, *v;
    bool ok;
    int r;
    if (vw == NULL)
        return -1;
    /* the word less its tag where the tag is set: w & ((w & 1) - 1) */
    vone = vinfo_new(CompileTime_New(LE_GEN_CHAIN_TOP));
    vbit = integer_and(po, vw, vone);
    vinfo_decref(vone, po);
    v = vbit == NULL ? NULL : integer_add_i(po, vbit, -1, true);
    vinfo_xdecref(vbit, po);
    vbit = v == NULL ? NULL : integer_and(po, vw, v);
    vinfo_xdecref(v, po);
    vinfo_decref(vw, po);
    ok = vbit != NULL && psyco_put_field(po, vobj, GEN_chain, vbit);
    vinfo_xdecref(vbit, po);
    if (!ok)
        return -1;
    if (chain->mixed)
        return 1;
    if ((r = gen_test(
             po, psyco_int32_nonzero_at(po, &psyco_gen_chain_marks))) != 0 ||
        ((r = call_checked(po, vts)) > 0 &&
         (r = gen_test(po, le_tracing_test(po, vts, co))) != 0) ||
        r < 0)
        return r;
#if LE_HAS_MONITORING
    /* every level's code is co: a tool of its own (chain_traced) */
    v = vinfo_new(CompileTime_New((long)&co->_co_monitoring));
    vw = psyco_get_field_offset(po, v, FMUT(DEF_ARRAY(long, 0)), 0);
    vinfo_decref(v, po);
    if (co != po->pr.co && !is_respawning(po))
        le_piece_pin((PyObject *)co);
    return runtime_NON_NULL_f(po, vw);
#else
    return 0;
#endif
}

/* Whether ceval counts the frame of this step of a generator without
   testing the limit: its specialised yield from (SEND_GEN, 'out') where
   it does, not a for loop nor a step from C ('through_c') */
static bool
step_skips_recursion_test(vinfo_array_t *out, int through_c)
{
    return LE_HAS_SEND_GEN_SKIPS_RECURSION_TEST && out != NULL &&
           through_c == LE_C_NONE;
}

/* the step's own level, tested unless 'untested', and where CPython
   steps it from C, the way 'through_c', its C count taken in 'vts': 1 if
   so, 0 if the level could pass the limit or a C test could fail
   (nothing taken: the step through C instead tests them), -1 with an
   exception set in 'po' */
static int
step_enter(PsycoObject *po, vinfo_t *vts, int through_c, bool untested)
{
    if (!untested) {
        condition_code_t cc = psyco_depth_low(po, 1);
        if (cc == CC_ERROR)
            return -1;
        if (runtime_condition_f(po, cc))
            return 0;
    }
    return c_level_enter_or_not(po, vts, through_c);
}

/* Compiled code's step of the generator 'vgen' (next(), a for loop, or
   send(varg) when 'varg' isn't NULL): the one step, as the eval hook makes
   it for a face (eval_hook.c:face_step) but made here: a direct call of the
   compiled entry at the frame's place, doing what gen_send_ex2 and ceval's
   FOR_ITER_GEN do around the run, inline. The frame is linked to the
   thread's innermost and the generator's exception state into the
   thread's, but the frame isn't pushed: the body's own records say it
   runs on it (frames.c:record_gen_frame), so that the frame walk finds
   it there. A pending generator's first step makes it a virtual one
   (vgen_start) and a virtual one's steps run on its record the same way.
   Anything else is the generator type's tp_iternext's, or for send() the
   C function 'send' (gen_send), on the real generator. A record a frame word
   holds (yield_resumable), known by its type, is stepped as a virtual one's,
   its fallback on its real generator. With 'out', for yield from's SEND,
   the result is an int, as le_iter_send's: 1 with what the body yielded
   in out's item, 0 with what it returned. 'through_c' how CPython runs the
   step from C (next(), send()), or LE_C_NONE as FOR_ITER_GEN and SEND_GEN
   run it. */
PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyObject *);

/* The StopIteration a generator's end gives next() and send(), as
   gen_send_ex2 sets it; always -1 */
static int
cimpl_gen_stop(PyObject *value)
{
    if (value == Py_None)
        PyErr_SetNone(PyExc_StopIteration);
    else
        _PyGen_SetStopIterationValue(value);
    return -1;
}

/* After a resume came back in context 'context' with 'vres': the step's
   outcome for gen_send, the generator's end told by its call address
   (generators.h): NULL with the exception set in 'po' */
static vinfo_t *
gen_resumed(PsycoObject *po, vinfo_t *vwords, vinfo_t *vres, int context,
            vinfo_array_t *out, int through_c)
{
    vinfo_t *vcall, *v;
    condition_code_t cc;
    int r;
    if (context == LE_RETURN_ERROR) {
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return NULL;
    }
    if (context == 0)
        vres->source = add_rtref(vres->source);
    vcall = psyco_get_field_offset(po, vwords, FMUT(DEF_ARRAY(long, 0)),
                                   offsetof(le_gen_words_t, call));
    v = vcall == NULL
            ? NULL
            : integer_add_i(po, vcall, -(long)le_gen_finished_stubs, false);
    vinfo_xdecref(vcall, po);
    cc = v == NULL ? CC_ERROR
                   : integer_cmp_i(po, v, LE_GEN_KINDS * LE_GEN_STUB_SIZE,
                                   Py_LT | COMPARE_UNSIGNED);
    vinfo_xdecref(v, po);
    r = gen_test(po, cc);
    if (r < 0) {
        vinfo_decref(vres, po);
        return NULL;
    }
    if (out != NULL) {
        out->items[0] = vres;
        return r ? psyco_vi_Zero() : psyco_vi_One();
    }
    if (!r)
        return vres;
    /* ended: a for loop's end, or next()'s and send()'s StopIteration */
    if (through_c == LE_C_NONE) {
        vinfo_decref(vres, po);
        PycException_SetVInfo(po, PyExc_StopIteration, psyco_vi_None());
        return NULL;
    }
    v = psyco_generic_call(po, cimpl_gen_stop, CfReturnTypeInt | CfPyErrAlways,
                           "v", vres);
    vinfo_decref(vres, po);
    extra_assert(v == NULL);
    return NULL;
}

/* whether the generator of words 'vwords' has ended (its call address
   one of the finished stubs): 1, 0, -1 */
static int
gen_words_finished(PsycoObject *po, vinfo_t *vwords)
{
    vinfo_t *vcall, *v;
    condition_code_t cc;
    vcall = psyco_get_field_offset(po, vwords, FMUT(DEF_ARRAY(long, 0)),
                                   offsetof(le_gen_words_t, call));
    v = vcall == NULL
            ? NULL
            : integer_add_i(po, vcall, -(long)le_gen_finished_stubs, false);
    vinfo_xdecref(vcall, po);
    cc = v == NULL ? CC_ERROR
                   : integer_cmp_i(po, v, LE_GEN_KINDS * LE_GEN_STUB_SIZE,
                                   Py_LT | COMPARE_UNSIGNED);
    vinfo_xdecref(v, po);
    return gen_test(po, cc);
}

/* After an async generator's resume for an await of its __anext__() came
   back in context 'context' with 'vres' (GS 39, 40): out's item and 1
   where an await in its body paused, 'vres' then yielded on up by the
   await; 0 with what a yield of its own gave, the await's value; NULL
   with StopAsyncIteration where it ended, or with its exception. The
   context says which: nothing is read but where a value's context comes
   from a yield or the end. */
static vinfo_t *
agen_resumed(PsycoObject *po, vinfo_t *vwords, vinfo_t *vres, int context,
             vinfo_array_t *out)
{
    int r;
    if (context == LE_RETURN_ERROR) {
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return NULL;
    }
    if (context == 0 || context == LE_GEN_AWAIT_PAUSE)
        vres->source = add_rtref(vres->source);
    if (context == LE_GEN_AWAIT_PAUSE) {
        out->items[0] = vres;
        return psyco_vi_One();
    }
    r = gen_words_finished(po, vwords);
    if (r < 0) {
        vinfo_decref(vres, po);
        return NULL;
    }
    if (!r) {
        out->items[0] = vres;
        return psyco_vi_Zero();
    }
    /* ended: what it returned is None, which the end drops */
    vinfo_decref(vres, po);
    PycException_SetVInfo(po, PyExc_StopAsyncIteration, psyco_vi_None());
    return NULL;
}

/* A compact generator's code, a fixed item where the code that made it
   knows it (psyco_gen_make_compact) */
#define iGENCOMPACT_CODE (iCOMPACT_LENDER + 2)
#define GENBLOCK_word FMUT(DEF_ARRAY(long, 0))
#define GENBLOCK_SLOT(s) \
    ((long)offsetof(le_compact_t, slots) + (long)(s) * (long)sizeof(long))

/* The pending generator 'vgen' made compact at its first step (GS 5, 11):
   a block of its code's generator layout made inline, holding its
   function and its call's parameters, its call address the start stub,
   no stack (generators.h). */
DEFINEFN int
psyco_gen_make_compact(PsycoObject *po, vinfo_t *vgen)
{
    PyCodeObject *co = pending_code(vgen);
    vinfo_t *vfunc = vgen->array->items[iGENEXPR_FUNC];
    vinfo_t *args = vgen->array->items[iGENEXPR_ARGS];
    vinfo_t *vcode = vgen->array->items[iGENEXPR_CODE];
    vinfo_t *vblock, *v;
    le_layout_t *layout;
    int i, n, r;
    bool ok = true;
    if (vfunc == NULL || args == NULL ||
        (n = PsycoTuple_Load(args)) != code_nparams(co))
        return 0;
    r = le_gen_code_compiled(co);
    layout = r > 0 ? le_gen_layout(co) : NULL;
    if (layout == NULL) {
        PyErr_Clear(); /* out of memory: made real instead */
        return 0;
    }
    if (!compute_vinfo(vfunc, po))
        return -1;
    for (i = 0; i < n; i++)
        if (!compute_vinfo(PsycoTuple_GET_ITEM(args, i), po))
            return -1;
    vblock = psyco_compact_new(po, layout);
    if (runtime_condition_f(po, CC_E)) {
        vinfo_decref(vblock, po);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return -1;
    }
    PsycoCompact_Owned(po, vblock);
    for (i = 0; ok && i < 3 + n; i++) {
        if (i < 2) {
            v = vinfo_new(CompileTime_New(i == 0 ? (long)le_gen_start_stub
                                                 : (long)le_gen_no_stack));
        }
        else {
            v = i == 2 ? vfunc : PsycoTuple_GET_ITEM(args, i - 3);
            vinfo_incref(v);
            consume_reference(po, v);
        }
        ok = psyco_put_field_offset(po, vblock, GENBLOCK_word,
                                    GENBLOCK_SLOT(i), v);
        vinfo_decref(v, po);
    }
    if (!ok) {
        vinfo_decref(vblock, po);
        return -1;
    }
    vinfo_incref(vcode);
    PsycoCompact_Become(po, vgen, vblock, layout);
    vinfo_array_grow(vgen, iGENCOMPACT_CODE + 1);
    vgen->array->items[iGENCOMPACT_CODE] = vcode;
    return 1;
}

DEFINEFN vinfo_t *
psyco_gen_compact_of_block(PsycoObject *po, vinfo_t *vblock, PyCodeObject *co)
{
    le_layout_t *layout = le_gen_layout(co);
    vinfo_t *v;
    if (layout == NULL)
        OUT_OF_MEMORY();
    v = PsycoCompact_New(po, vblock, layout);
    vinfo_array_grow(v, iGENCOMPACT_CODE + 1);
    v->array->items[iGENCOMPACT_CODE] = vinfo_new(CompileTime_New((long)co));
    return v;
}

DEFINEFN PyCodeObject *
psyco_gen_compact_code(vinfo_t *v)
{
    if (!PsycoInstance_IsCompact(v) || v->array->count <= iGENCOMPACT_CODE ||
        v->array->items[iGENCOMPACT_CODE] == NULL)
        return NULL;
    return (PyCodeObject *)CompileTime_Get(
               v->array->items[iGENCOMPACT_CODE]->source)
        ->value;
}

/* the code of the compact generator 'vgen', not made real: the item its
   maker left, else its block's function's, promoted. 1, 0 where it can't
   be known now, -1. */
static int
gen_compact_code(PsycoObject *po, vinfo_t *vgen, PyCodeObject **pco)
{
    vinfo_t *vf, *vc;
    PyObject *o;
    int r;
    if (vgen->array->count > iGENCOMPACT_CODE &&
        vgen->array->items[iGENCOMPACT_CODE] != NULL) {
        *pco = (PyCodeObject *)CompileTime_Get(
                   vgen->array->items[iGENCOMPACT_CODE]->source)
                   ->value;
        return 1;
    }
    vf = psyco_get_field_offset(po, vgen->array->items[iCOMPACT_BLOCK],
                                GENBLOCK_word, GENBLOCK_SLOT(2));
    if (vf == NULL)
        return -1;
    vc = psyco_get_field(po, vf, FUNC_code);
    vinfo_decref(vf, po);
    if (vc == NULL)
        return -1;
    r = psyco_pyobj_atcompiletime_mega(po, vc, &o);
    vinfo_decref(vc, po);
    if (r > 0)
        *pco = (PyCodeObject *)o;
    return r;
}

/* The resume itself (GS 2, generators.h) of the generator of code 'co'
   whose words are 'vwords' (consumed): load the call address, store the
   kind's running stub, call. Nothing else, but for the real 'vreal' (or
   NULL), CPython's view of it: "executing" before (stores), the rest
   after (genreal.c:psyco_gen_publish). As gen_resume_step. */
static int
gen_resume_words(PsycoObject *po, vinfo_t *vwords, PyCodeObject *co,
                 vinfo_t *vreal, vinfo_t *varg, vinfo_array_t *out,
                 int through_c, vinfo_t **result)
{
    le_code_extra_t *x;
    vinfo_t *vts, *vsent, *v;
    Source sources[2];
    int r, context;
    /* its return contexts are kept with its merge points */
    x = le_code_extra(co);
    if (x == NULL ||
        (x->merge_points == NULL && psyco_analyse_code(co, x) == NULL)) {
        PyErr_Clear();
        vinfo_decref(vwords, po);
        return 0;
    }
    /* a call's one test: the threshold, which a changed setting trips;
       the thread state is read only past it, where the tests need it */
#if LE_HAS_EVAL_FRAME_SETTER
    r = call_checked(po, NULL);
    if (r > 0) {
        vts = le_tstate_load(po);
        r = vts == NULL ? -1 : direct_call_refused(po, vts, co);
        vinfo_xdecref(vts, po);
    }
#else
    vts = le_tstate_load(po);
    r = vts == NULL ? -1 : call_refused(po, vts, co);
    vinfo_xdecref(vts, po);
#endif
    if (r != 0) {
        vinfo_decref(vwords, po);
        return r < 0 ? -1 : 0;
    }
    /* the value sent, a new reference: the one the sender holds where
       nothing else uses it */
    if (varg != NULL) {
        if (!compute_vinfo(varg, po)) {
            vinfo_decref(vwords, po);
            return -1;
        }
        consume_reference(po, varg);
        vinfo_incref(varg);
        vsent = varg;
    }
    else {
        vsent = psyco_vi_None();
        psyco_incref_v(po, vsent);
    }
    if (vreal != NULL && !psyco_gen_publish_running(po, vreal)) {
        vinfo_decref(vsent, po);
        vinfo_decref(vwords, po);
        return -1;
    }
    sources[0] = vsent->source;
    sources[1] = vwords->source;
    v = psyco_gen_resume_call(po, sources, vwords,
                              LE_GEN_RUNNING_STUB(le_gen_kind_of(co)), 0,
                              le_returns_of(co), &context);
    vinfo_decref(vsent, po);
    if (v == NULL) {
        vinfo_decref(vwords, po);
        return -1;
    }
    if (vreal != NULL)
        psyco_gen_publish(po, vreal, 0);
    *result = le_gen_kind_of(co) == LE_GEN_ASYNC
                  ? agen_resumed(po, vwords, v, context, out)
                  : gen_resumed(po, vwords, v, context, out, through_c);
    vinfo_decref(vwords, po);
    return 1;
}

/* the type of a generator of code 'co' */
static PyTypeObject *
gen_type_of_code(PyCodeObject *co)
{
    return (co->co_flags & CO_ASYNC_GENERATOR) ? &PyAsyncGen_Type
           : (co->co_flags & CO_COROUTINE)     ? &PyCoro_Type
                                               : &PyGen_Type;
}

/* The words of 'vgen', of the type 'tp' (PyGen_Type, PyCoro_Type or
   PyAsyncGen_Type), for a compiled resume: a pending one made compact
   first (psyco_gen_make_compact); a compact one's block's; a real one of
   ours, of a code known here, the words after its frame (genreal.c:
   psyco_gen_real_words), '*pvreal' then 'vgen' itself, else NULL. 1 with
   its code in '*pco' and the words in '*pwords', 0 where it is stepped
   through its slots instead (on the path being compiled), -1 with an
   exception. */
static int
gen_words_of(PsycoObject *po, vinfo_t *vgen, PyTypeObject *tp,
             PyCodeObject **pco, vinfo_t **pvreal, vinfo_t **pwords)
{
    PyCodeObject *co;
    vinfo_t *v;
    int r;
    *pvreal = NULL;
    if (PsycoGenexpr_Check(vgen) && psyco_gen_make_compact(po, vgen) < 0)
        return -1;
    if (PsycoInstance_IsCompact(vgen) && Psyco_KnownType(vgen) == tp) {
        vinfo_t *vblock = vgen->array->items[iCOMPACT_BLOCK], *vtag, *vbit;
        /* what it holds borrowed is owned first: the step runs Python */
        if (!PsycoCompact_OwnBorrowed(po, NULL))
            return -1;
        v = psyco_get_field_offset(po, vblock, GENBLOCK_word,
                                   offsetof(le_compact_t, head));
        vtag = vinfo_new(CompileTime_New(LE_COMPACT_TAG));
        vbit = v == NULL ? NULL : integer_and(po, v, vtag);
        vinfo_xdecref(v, po);
        vinfo_decref(vtag, po);
        r = vbit == NULL ? -1 : gen_test(po, integer_non_null(po, vbit));
        vinfo_xdecref(vbit, po);
        if (r < 0)
            return -1;
        if (r == 0) {
            r = gen_compact_code(po, vgen, pco);
            if (r <= 0)
                return r;
            *pwords = integer_add_i(
                po, vblock, (long)offsetof(le_compact_t, slots), false);
            return *pwords == NULL ? -1 : 1;
        }
        /* C code made it real meanwhile: stepped as a real one */
    }
    if (PsycoGenexpr_Check(vgen)) {
        co = (PyCodeObject *)CompileTime_Get(
                 vgen->array->items[iGENEXPR_CODE]->source)
                 ->value;
        if (!compute_vinfo(vgen, po))
            return -1;
        Psyco_AssertType(po, vgen, tp);
    }
    else {
        PyObject *o;
        if (!compute_vinfo(vgen, po))
            return -1;
        if (Psyco_NeedType(po, vgen) != tp)
            return PyErr_Occurred() ? -1 : 0;
        v = code_of(po, vgen, GEN_code_word);
        if (v == NULL)
            return -1;
        r = psyco_pyobj_atcompiletime_mega(po, v, &o);
        vinfo_decref(v, po);
        if (r <= 0)
            return r;
        co = (PyCodeObject *)o;
    }
    if (!is_runtime(vgen->source))
        return 0;
    r = psyco_gen_real_words(po, vgen, co, pwords);
    if (r <= 0)
        return r;
    *pco = co;
    *pvreal = vgen;
    return 1;
}

/* Compiled code's resume of 'vgen' (generators.h:psyco_gen_resume), as
   gen_send steps it: 1 with '*result' set (NULL with the exception set in
   'po'), 0 where the step goes through the generator's slots instead (on
   the path being compiled), -1 with an exception (gen_words_of). */
static int
gen_resume_step(PsycoObject *po, vinfo_t *vgen, vinfo_t *varg,
                vinfo_array_t *out, int through_c, vinfo_t **result)
{
    PyCodeObject *co;
    PyTypeObject *tp;
    vinfo_t *vwords, *vreal;
    int r;
    if (PsycoGenexpr_Check(vgen))
        tp = gen_type_of_code(pending_code(vgen));
    else if (PsycoInstance_IsCompact(vgen))
        tp = Psyco_KnownType(vgen);
    else {
        if (!compute_vinfo(vgen, po))
            return -1;
        tp = Psyco_NeedType(po, vgen);
        if (tp == NULL)
            return -1;
    }
    if (tp != &PyGen_Type && tp != &PyCoro_Type)
        return 0;
    r = gen_words_of(po, vgen, tp, &co, &vreal, &vwords);
    if (r <= 0)
        return r;
    if (le_gen_kind_of(co) == LE_GEN_ASYNC) {
        vinfo_decref(vwords, po);
        return 0;
    }
    return gen_resume_words(po, vwords, co, vreal, varg, out, through_c,
                            result);
}

/*** async for's __anext__() (GS 33, 39, 40) ***/

/* __anext__() of an async generator of ours, made at GET_ANEXT for the
   await that follows, is kept virtual: that await steps the generator
   directly, nothing made. Its items: the generator, its code, and its
   state, AW_INIT until the first send, then AW_ITER (genasync.c). Forced
   (an await of it that pauses, its awaiter made real), it is our own
   awaitable in the same state (genasync.c:le_agen_anext_made). */
static source_virtual_t virtual_anext;
#define iANEXT_GEN (iOB_TYPE + 1)
#define iANEXT_CODE (iOB_TYPE + 2)
#define iANEXT_STATE (iOB_TYPE + 3)
#define ANEXT_ITER 1
#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
#define AGEN_running_async \
    FMUT(DEF_FIELD(PyAsyncGenObject, ag_running_async, GEN_code))
#endif
#define AGEN_hooks_inited \
    FMUT(DEF_FIELD(PyAsyncGenObject, ag_hooks_inited, GEN_code))
#define TSTATE_agen_firstiter \
    FMUT(DEF_FIELD(PyThreadState, async_gen_firstiter, NO_PREV_FIELD))
#define TSTATE_agen_finalizer \
    FMUT(DEF_FIELD(PyThreadState, async_gen_finalizer, NO_PREV_FIELD))

static bool
compute_anext(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *a = psyco_generic_call(
        po, le_agen_anext_made, CfCommonNewRefPyObject | CfNoPython, "vv",
        v->array->items[iANEXT_GEN], v->array->items[iANEXT_STATE]);
    if (a == NULL)
        return false;
    vinfo_move(po, v, a);
    return true;
}

/* the same from a record's values (vcompiler.c:direct_xobj_vinfo) */
static PyObject *
direct_compute_anext(vinfo_t *v, char *data)
{
    PyObject *gen = direct_xobj_vinfo(v->array->items[iANEXT_GEN], data), *a;
    if (gen == NULL)
        return NULL;
    a = le_agen_anext_made(
        gen, CompileTime_Get(v->array->items[iANEXT_STATE]->source)->value);
    Py_DECREF(gen);
    return a;
}

DEFINEFN bool
psyco_anext_check(vinfo_t *v)
{
    return v->source == VirtualTime_New(&virtual_anext);
}

/* the async generator 'vgen', of ours, its words 'vwords' (consumed), a
   compact one: whether its first step must make it real, as the hooks
   asyncio sets need (GS 33): unstarted, with a hook set. 1, 0, -1. */
static int
agen_hooks_need_real(PsycoObject *po, vinfo_t *vwords)
{
    vinfo_t *vcall, *vts, *v;
    condition_code_t cc;
    int r;
    vcall = psyco_get_field_offset(po, vwords, FMUT(DEF_ARRAY(long, 0)),
                                   offsetof(le_gen_words_t, call));
    vinfo_decref(vwords, po);
    cc = vcall == NULL
             ? CC_ERROR
             : integer_cmp_i(po, vcall, (long)le_gen_start_stub, Py_EQ);
    vinfo_xdecref(vcall, po);
    r = gen_test(po, cc);
    if (r <= 0)
        return r;
    vts = le_tstate_load(po);
    if (vts == NULL)
        return -1;
    v = psyco_get_field(po, vts, TSTATE_agen_firstiter);
    cc = v == NULL ? CC_ERROR : integer_non_null(po, v);
    vinfo_xdecref(v, po);
    r = gen_test(po, cc);
    if (r == 0) {
        v = psyco_get_field(po, vts, TSTATE_agen_finalizer);
        cc = v == NULL ? CC_ERROR : integer_non_null(po, v);
        vinfo_xdecref(v, po);
        r = gen_test(po, cc);
    }
    vinfo_decref(vts, po);
    return r;
}

DEFINEFN int
psyco_get_anext(PsycoObject *po, vinfo_t *vaiter, vinfo_t **result)
{
    PyTypeObject *tp;
    PyCodeObject *co;
    vinfo_t *vreal, *vwords, *a;
    int r;
    if (PsycoGenexpr_Check(vaiter))
        tp = gen_type_of_code(pending_code(vaiter));
    else if (PsycoInstance_IsCompact(vaiter))
        tp = Psyco_KnownType(vaiter);
    else {
        tp = Psyco_NeedType(po, vaiter);
        if (tp == NULL)
            return -1;
    }
    if (tp != &PyAsyncGen_Type)
        return 0;
    r = gen_words_of(po, vaiter, tp, &co, &vreal, &vwords);
    if (r <= 0)
        return r;
    if (vreal == NULL) {
        r = agen_hooks_need_real(po, vwords);
        if (r < 0)
            return -1;
        if (r > 0) {
            /* made real, to be given to the hooks */
            if (!compute_vinfo(vaiter, po))
                return -1;
            r = gen_words_of(po, vaiter, tp, &co, &vreal, &vwords);
            if (r <= 0)
                return r;
        }
    }
    if (vreal != NULL) {
        vinfo_decref(vwords, po);
        /* as __anext__() first does (genasync.c:le_agen_first_step) */
        r = gen_field_test_i(po, vreal, AGEN_hooks_inited, 0, Py_EQ);
        if (r < 0 || (r > 0 && psyco_generic_call(po, le_agen_first_step,
                                                  CfCommonIntZeroOk, "v",
                                                  vreal) == NULL))
            return -1;
    }
    a = vinfo_new(VirtualTime_New(&virtual_anext));
    a->array = array_new(iANEXT_STATE + 1);
    a->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)&le_asend_type));
    vinfo_incref(vaiter);
    a->array->items[iANEXT_GEN] = vaiter;
    a->array->items[iANEXT_CODE] = vinfo_new(CompileTime_New((long)co));
    a->array->items[iANEXT_STATE] = psyco_vi_Zero();
    *result = a;
    return 1;
}

#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
/* "asynchronous generator is already running" where a step starts a new
   __anext__() (GS 39): a real one 'vreal' by CPython's own flag, a
   compact one, of words 'vwords', where its call address is its running
   stub or the address after an await's pause, whose record says so. 1
   with the error raised in 'po', 0, -1. */
static int
agen_running(PsycoObject *po, vinfo_t *vreal, vinfo_t *vwords)
{
    vinfo_t *vcall, *v, *vdisp, *vrec, *vflag;
    condition_code_t cc;
    int r;
    if (vreal != NULL)
        r = gen_field_test_i(po, vreal, AGEN_running_async, 0, Py_NE);
    else {
        vcall = psyco_get_field_offset(po, vwords, FMUT(DEF_ARRAY(long, 0)),
                                       offsetof(le_gen_words_t, call));
        if (vcall == NULL)
            return -1;
        v = integer_add_i(po, vcall, -(long)le_gen_running_stubs, false);
        cc = v == NULL ? CC_ERROR
                       : integer_cmp_i(po, v, LE_GEN_KINDS * LE_GEN_STUB_SIZE,
                                       Py_LT | COMPARE_UNSIGNED);
        r = gen_test(po, cc);
        if (r == 0) {
            /* a stub, which has no record: the start and the finished
               stubs sit with the running ones, the start stub last */
            cc = integer_cmp_i(
                po, v, (long)(le_gen_start_stub - le_gen_running_stubs),
                Py_LE | COMPARE_UNSIGNED);
            r = gen_test(po, cc);
            if (r == 0) {
                /* the yield's record, which the 7-byte no-op at the call
                   address leads to (psyco_call_record_at) */
                vdisp = psyco_get_field_offset(po, vcall,
                                               FMUT(DEF_ARRAY(int32_t, 0)), 3);
                vrec = vdisp == NULL ? NULL
                                     : integer_add(po, vcall, vdisp, false);
                vinfo_xdecref(vdisp, po);
                vflag = vrec == NULL
                            ? NULL
                            : psyco_get_field_offset(
                                  po, vrec, FMUT(DEF_ARRAY(char, 0)),
                                  CALL_RECORD_NOP_SIZE +
                                      offsetof(le_call_record_t, await_pause));
                vinfo_xdecref(vrec, po);
                cc = vflag == NULL ? CC_ERROR : integer_non_null(po, vflag);
                vinfo_xdecref(vflag, po);
                r = gen_test(po, cc);
            }
            else if (r > 0)
                r = 0;
        }
        vinfo_xdecref(v, po);
        vinfo_decref(vcall, po);
    }
    if (r > 0)
        PycException_SetString(
            po, PyExc_RuntimeError,
            "anext(): asynchronous generator is already running");
    return r;
}
#endif

DEFINEFN vinfo_t *
psyco_anext_send_status(PsycoObject *po, vinfo_t *vanext, vinfo_t *varg,
                        vinfo_array_t *out)
{
    vinfo_t *vgen = vanext->array->items[iANEXT_GEN], *vreal, *vwords, *v;
    PyCodeObject *co;
    bool init =
        !CompileTime_Get(vanext->array->items[iANEXT_STATE]->source)->value;
    int r;
    r = gen_words_of(po, vgen, &PyAsyncGen_Type, &co, &vreal, &vwords);
    if (r < 0)
        return NULL;
    if (r == 0)
        return psyco_generic_call(po, le_iter_send,
                                  CfReturnTypeInt | CfPyErrIfNeg, "vvA",
                                  vanext, varg, out);
    if (init) {
#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
        r = agen_running(po, vreal, vwords);
        if (r != 0) {
            vinfo_decref(vwords, po);
            return NULL;
        }
        if (vreal != NULL && !gen_put_i(po, vreal, AGEN_running_async, 1)) {
            vinfo_decref(vwords, po);
            return NULL;
        }
#endif
        vinfo_setitem(po, vanext, iANEXT_STATE,
                      vinfo_new(CompileTime_New(ANEXT_ITER)));
    }
    r = gen_resume_words(po, vwords, co, vreal, varg, out, LE_C_NONE, &v);
    if (r < 0)
        return NULL;
    if (r == 0)
        return psyco_generic_call(po, le_iter_send,
                                  CfReturnTypeInt | CfPyErrIfNeg, "vvA",
                                  vanext, varg, out);
    return v;
}

static vinfo_t *
gen_send(PsycoObject *po, vinfo_t *vgen, vinfo_t *varg, PyCFunction send,
         vinfo_array_t *out, int through_c, const struct chain_step *chain)
{
    const struct gen_layout *L = &gen_layout;
    PyCodeObject *co = NULL;
    vinfo_t *vobj = vgen, *vcode, *vts = NULL, *ventry = NULL, *vf = NULL;
    vinfo_t *v, *vresult = NULL, *vsent = NULL, *vbase = NULL;
    vinfo_t *vprevious = NULL;
    PyObject *o;
    le_code_extra_t *x;
    le_gen_layout_t *t;
    Source sources[2];
    bool sends_any;
    int r, startable = 1, context;
    bool held = false, starting = false;
#if LE_STACK_SEGMENTS
    bool as_direct = false;
#endif
    /* a step, not through C, of a plain generator, which runs on its own
       segment; the record's segment, where it runs on one */
    bool seg_step = false, on_seg = false, paused_on_seg = false;
    vinfo_t *vseg = NULL;
    if (!PsycoInstance_MakeReal(po))
        return NULL;
    if (chain == NULL) {
        r = gen_resume_step(po, vgen, varg, out, through_c, &v);
        if (r != 0)
            return r < 0 ? NULL : v;
    }
    if (!compute_vinfo(vgen, po))
        return NULL;
    goto generic;
    if (chain == NULL && !PsycoGenexpr_Check(vgen)) {
        /* a chain's step whose innermost's code was just promoted: the
           top's tests and the walk ran already */
        vinfo_t *vtop = PsycoGen_Record(vgen);
        if (vtop == NULL)
            vtop = vgen;
        if (vtop != NULL && vinfo_getitem(vtop, iGEN_CHAIN_INNER) != NULL) {
            vts = le_tstate_load(po);
            v = vts == NULL ? NULL
                            : gen_chain_inner(po, vts, vtop, NULL, varg, send,
                                              out, through_c);
            vinfo_xdecref(vts, po);
            return v;
        }
    }
    if (PsycoGenexpr_Check(vgen) || PsycoVgen_Check(vgen)) {
        co = pending_code(vgen);
        /* a generator's body pausing would make one it steps real at
           once, its record in the body's frame: such a one is made real
           now and stepped as a real one, unless a for loop with no yield
           in it steps it. yield from's is kept in the frame's word as a
           record (yield_resumable). */
        if (PsycoGenexpr_Check(vgen))
            startable = psyco_generator_mode(po) == GENEXPR_RESUMABLE &&
                                out == NULL && !loop_has_no_yield(po)
                            ? 0
                            : vgen_startable(po, vgen, co);
        if (startable < 0)
            return NULL;
        if (startable == 0) {
            if (!compute_vinfo(vgen, po))
                return NULL;
        }
        else
            L = &record_layout;
    }
    else if (PsycoGenBlock_Check(vgen) ||
             ((out != NULL || chain != NULL) && is_runtime(vgen->source) &&
              Psyco_KnownType(vgen) == &le_gen_record_type)) {
        L = &record_layout;
        held = true;
        if (PsycoGenBlock_Check(vgen))
            vobj = PsycoGen_Record(vgen);
    }
    if (L == &gen_layout && !is_runtime(vgen->source))
        goto generic;
    /* the value sent is made real before anything is changed */
    if (varg != NULL && !compute_vinfo(varg, po))
        return NULL;
    sends_any = varg != NULL &&
                !(is_compiletime(varg->source) &&
                  CompileTime_Get(varg->source)->value == (long)Py_None);
    if (chain != NULL && chain->ended) {
        /* the top's code, tested: a promotion would compile the step again
           from the top's innermost */
        vcode = code_of(po, vgen, GEN_code_word);
        r = vcode == NULL
                ? -1
                : gen_test(po,
                           integer_cmp_i(po, vcode, (long)chain->co, Py_NE));
        vinfo_xdecref(vcode, po);
        if (r < 0)
            return NULL;
        if (r > 0)
            goto generic;
        co = chain->co;
    }
    else if (L == &gen_layout || held) {
        vcode = code_of(po, vobj, GEN_code_word);
        if (vcode == NULL)
            return NULL;
        r = psyco_pyobj_atcompiletime_mega(po, vcode, &o);
        vinfo_decref(vcode, po);
        if (r < 0)
            return NULL;
        if (r == 0)
            goto generic;
        co = (PyCodeObject *)o;
    }
    if (!PyCode_Check(co) || (x = le_code_extra(co)) == NULL) {
        PyErr_Clear(); /* out of memory */
        goto generic;
    }
    if ((t = le_gen_layout_of(co, x)) == NULL)
        goto generic;
    if (held && chain == NULL && out != NULL && !PsycoGenBlock_Check(vgen)) {
        /* the word's record, the local's from now on */
        le_layout_t *layout = le_gen_block_layout(co);
        if (layout == NULL) {
            PyErr_Clear(); /* out of memory */
            goto generic;
        }
        if (!PsycoGenBlock_FromHeld(po, vgen, layout))
            return NULL;
        vobj = PsycoGen_Record(vgen);
    }

    seg_step =
        through_c == LE_C_NONE && chain == NULL &&
        (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                         CO_ITERABLE_COROUTINE)) == CO_GENERATOR;
    if (L == &record_layout && !PsycoGenexpr_Check(vgen) &&
        (co->co_flags & CO_GENERATOR)) {
        vinfo_t *vrec = PsycoVgen_Check(vgen) ? PsycoGen_Record(vgen) : vobj;
        condition_code_t cc;
        vseg = psyco_get_field(po, vrec, GEN_seg);
        cc = vseg == NULL ? CC_ERROR : integer_cmp_i(po, vseg, 0, Py_NE);
        if (cc == CC_ERROR) {
            vinfo_xdecref(vseg, po);
            return NULL;
        }
        r = seg_step ? runtime_condition_t(po, cc)
                     : runtime_condition_f(po, cc);
        if (r && !seg_step) {
            /* any other step finds the body's words in its frame */
            if (psyco_generic_call(po, le_gen_seg_spill, CfNoReturnValue, "v",
                                   vrec) == NULL) {
                vinfo_decref(vseg, po);
                return NULL;
            }
            r = 0;
        }
        else if (r) {
            /* its state is its call address: one that runs is stepped as
               CPython steps it, which raises */
            int running;
            v = psyco_get_field(po, vseg, SEG_call);
            running = v == NULL
                          ? -1
                          : gen_test(po, integer_cmp_i(
                                             po, v, (long)le_gen_seg_running,
                                             Py_EQ));
            vinfo_xdecref(v, po);
            if (running != 0) {
                vinfo_decref(vseg, po);
                if (running < 0)
                    return NULL;
                goto generic;
            }
        }
        vinfo_decref(vseg, po);
        vseg = NULL;
        on_seg = r;
    }
    vts = le_tstate_load(po);
    if (vts == NULL)
        return NULL;
    if (PsycoGenexpr_Check(vgen)) {
        /* not started: CPython's TypeError for anything but None */
        r = sends_any ? 0 : vgen_start(po, vgen, co, t, vts, &ventry);
        starting = true;
    }
    else if (on_seg) {
        /* a resume is a call, with a call's one test: the threshold,
           which a changed setting trips too; none where a held record of
           the same code is stepped with its holder's resume */
        if (PsycoVgen_Check(vgen))
            vobj = PsycoGen_Record(vgen);
        if (held && resumed_with_tests(po) && co == po->pr.co)
            r = 0;
        else
            r = call_refused(po, vts, co);
        r = r < 0 ? -1 : r == 0;
        if (r == 1 && (vbase = gen_frame_base(po, vobj)) == NULL)
            r = -1;
    }
    else {
        /* a record has had its first step: it was made for it */
        bool may_be_new = !held && !PsycoVgen_Check(vgen);
        if (PsycoVgen_Check(vgen))
            vobj = PsycoGen_Record(vgen);
        r = gen_step_tests(po, L, vobj, co, t, vts, sends_any && may_be_new,
                           held && (chain != NULL || resumed_with_tests(po)),
                           &vbase, &ventry);
    }
    if (r == 1 && vbase == NULL) {
        /* a new virtual generator's: its record's frame */
        vbase = gen_frame_base(po, vgen->array->items[iVGEN_RECORD]);
        if (vbase == NULL)
            r = -1;
    }
#if LE_STACK_SEGMENTS
    /* with the stack low, the step through C instead, on a segment. A
       step that switches to a segment needs no room. */
    if (r == 1 && chain == NULL && through_c == LE_C_NONE && !on_seg &&
        !(starting && seg_step) &&
        runtime_condition_f(po, psyco_stack_low(po))) {
        vinfo_decref(vts, po);
        vinfo_xdecref(ventry, po);
        vinfo_xdecref(vbase, po);
        as_direct = true;
        goto generic;
    }
#endif
    /* a record paused at a yield from that steps another record: the
       chain is stepped at its innermost (eval_hook.c) */
    if (r == 1 && chain == NULL && L == &record_layout && !on_seg &&
        !PsycoGenexpr_Check(vgen) && (co->co_flags & CO_GENERATOR)) {
        if (PsycoVgen_Check(vgen))
            vobj = PsycoGen_Record(vgen);
        v = psyco_get_field(po, vobj, GEN_chain);
        r = v == NULL ? -1 : gen_test(po, integer_cmp_i(po, v, 0, Py_NE));
        vinfo_xdecref(v, po);
        if (r != 0) {
            vinfo_xdecref(ventry, po);
            vinfo_xdecref(vbase, po);
#if LE_HAS_SEND_GEN_SKIPS_RECURSION_TEST
            /* the levels below the top resume untested, as SEND_GEN
               resumes them (step_enter): the top's own test is here,
               where its step makes one */
            if (r > 0 && !step_skips_recursion_test(out, through_c)) {
                condition_code_t cc = psyco_depth_low(po, 1);
                r = cc == CC_ERROR ? -1 : runtime_condition_f(po, cc) ? 0 : 1;
                if (r == 0) {
                    vinfo_decref(vts, po);
                    goto generic;
                }
            }
#endif
            v = r < 0 ? NULL
                      : gen_chain_inner(po, vts, vobj, co, varg, send, out,
                                        through_c);
            vinfo_decref(vts, po);
            return v;
        }
        r = 1;
    }
    /* a chain's innermost, or its parent when it ended, is resumed by its
       parent's yield from, or by the return into it. A new one's first
       step is tested all the same: CPython tests the limit at the call
       that made it, whose frame runs to RETURN_GENERATOR. */
    if (r == 1)
        r = step_enter(
            po, vts, through_c,
            chain != NULL ? LE_HAS_SEND_GEN_SKIPS_RECURSION_TEST
            : on_seg      ? true
                     : !starting && step_skips_recursion_test(out, through_c));
    if (r <= 0) {
        vinfo_decref(vts, po);
        vinfo_xdecref(ventry, po);
        vinfo_xdecref(vbase, po);
        if (r < 0)
            return NULL;
        goto generic;
    }
    if (PsycoVgen_Check(vgen))
        vobj = PsycoGen_Record(vgen);
    vinfo_incref(vobj); /* until the step ends */

    /* the run, as gen_send_ex2 starts it: nothing above may respawn now */
    v = psyco_get_field(po, vts, TSTATE_exc_info);
    if (v == NULL || !psyco_put_field(po, vobj, L->exc_previous, v))
        goto error;
    vinfo_decref(v, po);
    v = integer_add_i(po, vobj, L->exc_ofs, true);
    if (v == NULL || !psyco_put_field(po, vts, TSTATE_exc_info, v))
        goto error;
    vinfo_decref(v, po);
#if LE_HAS_INTERPRETER_FRAME
    /* a body on its segment puts its state as it resumes
       (pycompiler.c:yield_on_segment), and has its frame's link and place
       written only where something reads them: a spill
       (segments.c:le_gen_seg_spill) */
    if (on_seg)
        goto placed;
    if (!gen_put_i(po, vobj, L->state, FRAME_EXECUTING))
        goto error_nov;
    v = gen_current_frame(po, vts);
    if (v == NULL || !psyco_put_field(po, vobj, L->previous, v))
        goto error;
    vinfo_decref(v, po);
    /* as le_gen_frame_run: the place moves off the yield, and the stack
       is held by the body */
    v = psyco_get_field(po, vobj, L->place);
    if (v != NULL) {
        vinfo_t *vnext = integer_add_i(po, v, LE_GEN_RUN_STEP, true);
        vinfo_decref(v, po);
        v = vnext;
    }
    if (v == NULL || !psyco_put_field(po, vobj, L->place, v))
        goto error;
    vinfo_decref(v, po);
placed:
    /* and its stack as its start left it, the same at each yield
       (pycompiler.c:gen_frame_pause) */
    if (on_seg)
        goto stacked;
#if LE_HAS_FRAME_STACKREFS
    v = integer_add_i(po, vobj,
                      L->frame_ofs + offsetof(le_frame_t, localsplus) +
                          le_code_nlocalsplus(co) * sizeof(_PyStackRef),
                      true);
    if (v == NULL || !psyco_put_field(po, vobj, L->stack, v))
        goto error;
    vinfo_decref(v, po);
#else
    if (!gen_put_i(po, vobj, L->stack,
                   LE_HAS_RUNNING_STACK_HIDDEN ? -1 : le_code_nlocalsplus(co)))
        goto error_nov;
#endif
stacked:
#else
    /* linked to the thread's innermost frame, as gen_send_ex links it,
       and running as ceval's prologue leaves it (le_gen_frame_run); a body
       on its segment leaves its frame as its start left it, its call
       address saying whether it runs, and a spill writes it
       (segments.c:le_gen_seg_spill) */
    if (on_seg)
        goto linked;
    v = psyco_get_field(po, vts, TSTATE_frame);
    if (v == NULL || !psyco_incref_v(po, v) ||
        !psyco_put_field(po, vbase, FO_back, v))
        goto error;
    vinfo_decref(v, po);
#if LE_HAS_FRAME_STATE
    if (!gen_put_i(po, vbase, FO_stackdepth, -1) ||
        !gen_put_i(po, vbase, FO_state, FRAME_EXECUTING))
        goto error_nov;
#else
    if (!gen_put_i(po, vobj, GEN_running, 1) ||
        !gen_put_i(po, vbase, FO_stacktop, 0) ||
        !gen_put_i(po, vbase, FO_executing, 1))
        goto error_nov;
#endif
linked:
#endif

    /* the value sent, as gen_send_ex2 sends it, and the frame. yield
       from's caller drops its value after the step, so a reference it
       owns alone is the one sent. */
    if (chain != NULL && chain->ended)
        vsent = psyco_vi_None(); /* its yield from takes the outcome kept */
    else
        vsent = varg != NULL ? (vinfo_incref(varg), varg) : psyco_vi_None();
    if (out != NULL && vsent == varg && varg->refcount == 2 &&
        has_rtref(varg->source))
        varg->source = remove_rtref(varg->source);
    else if (!compute_vinfo(vsent, po) || !psyco_incref_v(po, vsent))
        goto error_nov;
    v = make_runtime_copy(po, vsent);
    vinfo_decref(vsent, po);
    vsent = v;
#if LE_HAS_INTERPRETER_FRAME
    vf = integer_add_i(po, vobj, L->frame_ofs, true);
#else
    vf = vbase;
    vinfo_incref(vf);
#endif
    if (vsent == NULL || vf == NULL || !compute_vinfo(vf, po) ||
        (!on_seg && !compute_vinfo(ventry, po)))
        goto error_nov;
    if (!is_runtime(vf->source))
        psyco_fatal_msg("generator frame not at run time");
    sources[0] = vsent->source;
    sources[1] = vf->source;
    if (on_seg) {
        /* the segment in place of the frame */
        vseg = psyco_get_field(po, vobj, GEN_seg);
        if (vseg == NULL || !compute_vinfo(vseg, po))
            goto error_nov;
        sources[1] = vseg->source;
    }
    else if (starting && seg_step) {
        /* started on a new segment (segments.c:le_gen_seg_begin) */
        vinfo_decref(ventry, po);
        ventry = vinfo_new(CompileTime_New((long)le_gen_seg_start_code));
    }
    /* a body on a segment yields in its code's return contexts, as a
       return to the call: context 0 is an object (le_returns_of), what a
       body's end returns too; any other is a yield's. An error ends the
       step in its own context. */
    vresult = psyco_call_psyco_on_frame(po, ventry, sources, 2, vf,
                                        le_returns_of(co), &context);
    vinfo_decref(vsent, po);
    vsent = NULL;
    vinfo_decref(vf, po);
    vf = NULL;
    vinfo_xdecref(ventry, po);
    ventry = NULL;
    if (!c_level_leave(po, vts, through_c))
        goto error_nov;

    /* paused at a yield, compiled: what gen_send_ex2 does then */
    if (context == LE_RETURN_ERROR)
        r = 1;
    else if (context != 0)
        r = 0;
    else if (on_seg) {
        /* ended: its segment is free, at the finished stub */
        v = psyco_get_field(po, vseg, SEG_call);
        r = v == NULL
                ? -1
                : gen_test(po, integer_cmp_i(po, v, (long)le_gen_seg_finished,
                                             Py_EQ));
        vinfo_xdecref(v, po);
#if !LE_HAS_INTERPRETER_FRAME
        /* or it left its segment paused in its frame, as a step off it
           pauses (pycompiler.c:yield_resumable), and its record may have
           had its face made there */
        if (r > 0)
            r = gen_frame_ended(po, vbase);
#endif
    }
    else {
        r = 0;
        if (starting && seg_step) {
            /* paused on the segment it started on, whose call address
               says so: its frame is left as its start left it */
            v = psyco_get_field(po, vobj, GEN_seg);
            r = v == NULL ? -1 : gen_test(po, integer_cmp_i(po, v, 0, Py_NE));
            vinfo_xdecref(v, po);
            r = r < 0 ? -1 : r > 0 ? 2 : 0;
        }
#if LE_HAS_INTERPRETER_FRAME
        if (r == 0)
            r = gen_field_test_i(po, vobj, L->state, FRAME_EXECUTING, Py_GE);
        if (r == 0) {
            vprevious = psyco_get_field(po, vobj, L->exc_previous);
            r = vprevious == NULL
                    ? -1
                    : gen_test(po, integer_cmp_i(po, vprevious, 0, Py_EQ));
        }
#else
        if (r == 0)
            r = gen_frame_ended(po, vbase);
#endif
        paused_on_seg = r == 2;
        (void)paused_on_seg; /* read on 3.7-3.9 only */
        if (r == 2)
            r = 0;
    }
    vinfo_xdecref(vseg, po);
    vseg = NULL;
    if (r != 0)
        vinfo_xdecref(vprevious, po);
    if (r < 0)
        goto error_nov;
    if (r > 0) {
        if (chain != NULL && !chain->ended)
            v = gen_chain_parent(po, vts, vobj, vresult, varg, send, out,
                                 through_c, chain);
        else if (chain != NULL && out != NULL)
            v = psyco_generic_call(po, le_gen_chain_end_status,
                                   CfReturnTypeInt | CfPyErrIfNeg, "vvvvlA",
                                   vts, chain->vtop, vobj, vresult,
                                   chain_one(chain), out);
        else if (chain != NULL)
            v = psyco_generic_call(
                po, le_gen_chain_end,
                varg != NULL ? CfCommonNewRefPyObject : CfCommonIterNext,
                "vvvvll", vts, chain->vtop, vobj, vresult, chain_one(chain),
                (long)(varg != NULL));
#if LE_HAS_INTERPRETER_FRAME && !ALL_CHECKS
        else if (out != NULL && L == &record_layout &&
                 (r = record_end_inline(po, L, vts, vobj, vresult, co, out,
                                        &v)) != 0) {
            if (r < 0)
                v = NULL;
            else
                vresult = NULL; /* now out's */
        }
#endif
        else if (out != NULL)
            v = psyco_generic_call(po, le_gen_step_send_status,
                                   CfReturnTypeInt | CfPyErrIfNeg, "vvvA", vts,
                                   vobj, vresult, out);
        else if (varg != NULL)
            v = psyco_generic_call(po, le_gen_step_send_end,
                                   CfCommonNewRefPyObject, "vvv", vts, vobj,
                                   vresult);
        else
            v = psyco_generic_call(po, le_gen_step_end, CfCommonIterNext,
                                   "vvv", vts, vobj, vresult);
        vinfo_decref(vts, po);
        vinfo_xdecref(vresult, po);
        vinfo_decref(vbase, po);
        vinfo_decref(vobj, po);
        return v;
    }
    v = vprevious != NULL ? vprevious
                          : psyco_get_field(po, vobj, L->exc_previous);
    if (v == NULL || !psyco_put_field(po, vts, TSTATE_exc_info, v))
        goto error;
    vinfo_decref(v, po);
    if (chain != NULL) {
        r = chain_count_back(po, vts, chain) ? 1 : -1;
        if (r > 0)
            r = chain_paused(po, vts, vobj, co, chain);
        if (r < 0)
            goto error_nov;
    }
    if (chain == NULL || r == 0) {
        vinfo_decref(vts, po);
        vts = NULL;
    }
    if (!gen_put_i(po, vobj, L->exc_previous, 0))
        goto error_nov;
#if LE_HAS_INTERPRETER_FRAME
    if (!on_seg && !gen_put_i(po, vobj, L->previous, 0))
        goto error_nov;
#else
    /* unlinked, as gen_send_ex unlinks it, and no longer running, as
       ceval's epilogue and gen_send_ex leave it (le_gen_frame_end) */
    if (on_seg)
        goto unlinked;
    v = psyco_get_field(po, vbase, FO_back);
    if (v == NULL)
        goto error_nov;
    psyco_decref_v(po, v);
    vinfo_decref(v, po);
    if (!gen_put_i(po, vbase, FO_back, 0))
        goto error_nov;
#if !LE_HAS_FRAME_STATE
    /* a body paused on its segment leaves its frame executing, as it is
       whenever the body runs; nothing can see that frame while it is
       paused (pycompiler.c:yield_on_segment). The generator isn't running,
       wherever it paused: a body that went on in ceval paused there. */
    if ((!paused_on_seg && !gen_put_i(po, vbase, FO_executing, 0)) ||
        !gen_put_i(po, vobj, GEN_running, 0))
        goto error_nov;
#endif
unlinked:
#endif
    vinfo_decref(vbase, po);
    if (context == 0)
        vresult->source = add_rtref(vresult->source);
    if (vts != NULL) {
        /* the rest of the chain's step */
        if (out != NULL)
            v = psyco_generic_call(po, le_gen_chain_yielded_status,
                                   CfReturnTypeInt | CfPyErrIfNeg, "vvvvlA",
                                   vts, chain->vtop, vobj, vresult,
                                   chain_one(chain), out);
        else
            v = psyco_generic_call(
                po, le_gen_chain_yielded,
                varg != NULL ? CfCommonNewRefPyObject : CfCommonIterNext,
                "vvvvll", vts, chain->vtop, vobj, vresult, chain_one(chain),
                (long)(varg != NULL));
        vinfo_decref(vts, po);
        vinfo_decref(vresult, po);
        vinfo_decref(vobj, po);
        return v;
    }
    vinfo_decref(vobj, po);
    if (out != NULL) {
        out->items[0] = vresult;
        return psyco_vi_One();
    }
    return vresult;

error:
    vinfo_xdecref(v, po);
error_nov:
    vinfo_xdecref(vseg, po);
    vinfo_xdecref(vsent, po);
    vinfo_xdecref(vf, po);
    vinfo_xdecref(ventry, po);
    vinfo_xdecref(vresult, po);
    vinfo_xdecref(vts, po);
    vinfo_decref(vbase, po);
    vinfo_decref(vobj, po);
    return NULL;

generic:
    if (chain != NULL && chain->ended) {
        /* the parent's run from C, with its levels counted */
        vts = le_tstate_load(po);
        if (vts == NULL)
            v = NULL;
        else if (out != NULL)
            v = psyco_generic_call(
                po, le_gen_chain_resume_status, CfReturnTypeInt | CfPyErrIfNeg,
                "vvvlA", vts, chain->vtop, vgen, chain_one(chain), out);
        else
            v = psyco_generic_call(
                po, le_gen_chain_resume,
                varg != NULL ? CfCommonNewRefPyObject : CfCommonIterNext,
                "vvvll", vts, chain->vtop, vgen, chain_one(chain),
                (long)(varg != NULL));
        vinfo_xdecref(vts, po);
        return v;
    }
    if (chain != NULL) {
        /* the chain's step from C, which steps the innermost as it can */
        vts = le_tstate_load(po);
        v = vts == NULL || !chain_count_back(po, vts, chain)
                ? NULL
                : gen_chain_step(po, vts, chain->vtop, varg, out);
        vinfo_xdecref(vts, po);
        return v;
    }
#if LE_STACK_SEGMENTS
    if (as_direct && out != NULL)
        return psyco_generic_call(
            po, le_call_as_direct, CfReturnTypeInt | CfPyErrIfNeg, "lvvA",
            (long)(held ? record_iter_send_long : iter_send_long),
            held ? vobj : vgen, varg, out);
    if (as_direct)
        return psyco_generic_call(po, le_call_as_direct, CfCommonIterNext,
                                  "lv", (long)PyGen_Type.tp_iternext, vgen);
#endif
    if (out != NULL)
        return psyco_generic_call(po, held ? record_iter_send : le_iter_send,
                                  CfReturnTypeInt | CfPyErrIfNeg, "vvA",
                                  held ? vobj : vgen, varg, out);
    if (varg != NULL)
        return psyco_generic_call(po, send, CfCommonNewRefPyObject, "vv", vgen,
                                  varg);
    return psyco_generic_call(po, PyGen_Type.tp_iternext, CfCommonIterNext,
                              "v", vgen);
}

DEFINEFN
vinfo_t *
psyco_gen_send(PsycoObject *po, vinfo_t *vgen, vinfo_t *varg, PyCFunction send)
{
    return gen_send(po, vgen, varg, send, NULL, LE_C_SEND, NULL);
}

DEFINEFN
vinfo_t *
psyco_gen_step(PsycoObject *po, vinfo_t *vgen)
{
    return gen_send(po, vgen, NULL, NULL, NULL, LE_C_NONE, NULL);
}

DEFINEFN
vinfo_t *
psyco_gen_next(PsycoObject *po, vinfo_t *vgen)
{
    return gen_send(po, vgen, NULL, NULL, NULL, LE_C_NEXT, NULL);
}

DEFINEFN
int
le_iter_send(PyObject *iter, PyObject *v, PyObject *out[])
{
    /* a level of a chain that ended, become its generator (eval_hook.c) */
    if (iter == le_gen_chain_ended)
        return le_gen_chain_take(out);
#if LE_HAS_ITER_SEND
    PySendResult r = PyIter_Send(iter, v, &out[0]);
    if (r == PYGEN_ERROR)
        return -1;
    return r == PYGEN_NEXT;
#else
    /* as ceval's YIELD_FROM sends */
    _Py_IDENTIFIER(send);
    PyObject *res;
    if (PyGen_CheckExact(iter) || PyCoro_CheckExact(iter))
        res = _PyGen_Send((PyGenObject *)iter, v);
    else if (v == Py_None)
        res = Py_TYPE(iter)->tp_iternext(iter);
    else
        res = _PyObject_CallMethodIdObjArgs(iter, &PyId_send, v, NULL);
    if (res != NULL) {
        out[0] = res;
        return 1;
    }
    if (_PyGen_FetchStopIterationValue(&out[0]) < 0)
        return -1;
    return 0;
#endif
}

DEFINEFN
vinfo_t *
psyco_gen_send_status(PsycoObject *po, vinfo_t *vgen, vinfo_t *varg,
                      vinfo_array_t *out)
{
    return gen_send(po, vgen, varg, NULL, out, LE_C_NONE, NULL);
}

/* whether psyco_call_genexpr can run 'v', a pending generator or
   coroutine */
static bool
pending_runnable(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *vfunc, *closure, *args, *vbuiltins;
    PyCodeObject *co;
    int nfrees;
    if (!PsycoGenexpr_Check(v))
        return false;
    /* only a temporary: the stack and the argument tuple hold it. A
       generator something else can still use must stay one object, which
       after a partial run (any, all, an exception) keeps its position, inner
       loops included */
    if (v->refcount > 2)
        return false;
    vfunc = v->array->items[iGENEXPR_FUNC];
    args = v->array->items[iGENEXPR_ARGS];
    if (args == NULL || PsycoTuple_Load(args) < 0)
        return false;
    co = pending_code(v);
    nfrees = PyCode_GetNumFree(co);
    if (psyco_get_merge_points(co) == NULL || nfrees > MAX_CALL_FREES)
        return false;
    /* a virtual function's cells: its closure tuple's (load_frees) */
    if (nfrees > 0 && is_virtualtime(vfunc->source)) {
        closure = vinfo_getitem(vfunc, iFUNC_CLOSURE);
        if (closure == NULL || PsycoTuple_Load(closure) != nfrees)
            return false;
    }
    /* psyco_call_genexpr's builtins: of a function known now or still
       virtual (psyco_call_pyfunc), so with nothing emitted */
    if (callee_builtins(po, vfunc, v->array->items[iGENEXPR_GLOBALS], false,
                        &vbuiltins) != 1)
        return false;
    vinfo_decref(vbuiltins, po);
    return true;
}

DEFINEFN
bool
psyco_genexpr_fusable(PsycoObject *po, vinfo_t *v)
{
    return pending_runnable(po, v) &&
           (pending_code(v)->co_flags & CO_GENERATOR) &&
           psyco_is_fusable_generator(pending_code(v));
}

/* whether a type site in the fused code of 'v' (fusable) has seen too
   many types (mergepoints.h:psyco_fuse_stopped), tested at run time: read
   now, the flag could change between a compile and its replay */
static int
fuse_stopped(PsycoObject *po, vinfo_t *v)
{
    PyCodeObject *co = pending_code(v);
    vinfo_t *vslot = vinfo_new(
        CompileTime_New((long)psyco_fuse_stopped(psyco_get_merge_points(co))));
    vinfo_t *vflag = psyco_get_field(po, vslot, INT_value);
    condition_code_t cc;
    vinfo_decref(vslot, po);
    if (vflag == NULL)
        return -1;
    cc = integer_non_null(po, vflag);
    vinfo_decref(vflag, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}

/* the fused body is the generator's frame: a tracer, or another eval
   hook, must see it */
DEFINEFN
int
psyco_genexpr_fuse(PsycoObject *po, vinfo_t *v)
{
    int on;
    vinfo_t *vts;
    if (!psyco_genexpr_fusable(po, v))
        return 0;
    vts = load_tstate(po);
    if (vts == NULL)
        return -1;
    on = call_refused(po, vts, pending_code(v));
    vinfo_decref(vts, po);
    if (on)
        return on < 0 ? -1 : 0;
    on = fuse_stopped(po, v);
    return on < 0 ? -1 : !on;
}

/***************************************************************/
/***   Generators compiled into their consumer's loop          ***/

/* where item k of the vlocals of the frame of a generator of code 'co'
   compiled into its consumer's loop goes among its words (iINLGEN_WORDS),
   so that releasing them last first, as a virtual object's are, a
   generator dropped at its yield frees its locals and stack in CPython's
   order (Python/genrecord.c:record_dealloc). The frame's other slots go
   first, and are no objects. */
static int
inlgen_word(PyCodeObject *co, int k)
{
    int nplus = le_code_nlocalsplus(co), nstack = co->co_stacksize;
    int locals = INDEX_LOC_LOCALS_PLUS, slots = locals + nplus;
    int stack = slots + GENEXPR_SLOTS, words = locals + GENEXPR_SLOTS;
    (void)nstack;
    if (k < locals)
        return k;
    if (k >= slots && k < stack)
        return k - nplus;
#if LE_HAS_FRAME_CLEARED_LAST_FIRST
    /* as _PyFrame_ClearLocals: the stack top first, then the locals last
       first */
    return k < slots ? words + (k - locals) : words + nplus + (k - stack);
#elif LE_HAS_GEN_CLOSE_UNRUN
    /* as _PyFrame_ClearLocals: the locals first to last, then the stack
       bottom first */
    return k < slots ? words + nstack + (nplus - 1 - (k - locals))
                     : words + (nstack - 1 - (k - stack));
#else
    /* as close throwing GeneratorExit in: the stack popped top first, then
       the frame cleared, its locals first to last */
    return k < slots ? words + (nplus - 1 - (k - locals))
                     : words + nplus + (k - stack);
#endif
}

static long
inlgen_fixed(vinfo_t *vgen, int item)
{
    return CompileTime_Get(vgen->array->items[item]->source)->value;
}

static void
inlgen_set_fixed(PsycoObject *po, vinfo_t *vgen, int item, long value)
{
    vinfo_decref(vgen->array->items[item], po);
    vgen->array->items[item] =
        vinfo_new(CompileTime_NewSk(sk_new(value, SkFlagFixed)));
}

static PyCodeObject *
inlgen_code(vinfo_t *vgen)
{
    return (PyCodeObject *)CompileTime_Get(
               vgen->array->items[iINLGEN_CODE]->source)
        ->value;
}

static vinfo_t *
over_stepped(vinfo_t *v);

/* the places the generator 'v' compiled into its loop, paused, can pause
   at, with those of the generators its yield from steps */
static int
inlgen_places(vinfo_t *v)
{
    int places = 1;
    while (v != NULL) {
        PyCodeObject *co =
            PsycoInlineGen_Check(v) ? inlgen_code(v) : pending_code(v);
        int p = psyco_inline_places(psyco_get_merge_points(co));
        places *= p > 0 ? p : 1;
        v = PsycoInlineGen_Check(v) ? psyco_gen_inline_delegate(v) : NULL;
    }
    return places;
}

/* the places a generator compiled into a loop of the frame being compiled,
   paused on its stack, can pause at (mergepoints.h:psyco_inline_places),
   or 0 */
DEFINEFN int
psyco_gen_inline_places_here(PsycoObject *po)
{
    int i, k;
    for (i = 0; i < po->pr.stack_level; i++) {
        vinfo_t *v = po->vlocals.items[po->pr.stack_base + i];
        if (PsycoIterOver_Check(v)) {
            /* each of a zip's generators can be at any of its places,
               while any is stepped */
            int places = 1, n = PsycoIterOver_Count(v);
            bool any = false;
            for (k = 0; k < n; k++) {
                vinfo_t *g = *PsycoIterOver_Item(v, k);
                if (PsycoInlineGen_Check(g) && PsycoInlineGen_Place(g) >= 0) {
                    places *= inlgen_places(g);
                    any = true;
                }
            }
            if (any)
                return n > 1 ? n * places : places;
        }
        if (v != NULL && PsycoInlineGen_Check(v) &&
            PsycoInlineGen_Place(v) >= 0)
            return inlgen_places(v);
    }
    return 0;
}

/* the number of locals of the generator 'vgen' compiled into its
   consumer's loop, and where its local 'k' is kept while it is paused */
DEFINEFN int
psyco_gen_inline_nlocals(vinfo_t *vgen)
{
    return le_code_nlocals(inlgen_code(vgen));
}

DEFINEFN vinfo_t **
psyco_gen_inline_local(vinfo_t *vgen, int k)
{
    return &vgen->array->items[iINLGEN_WORDS +
                               inlgen_word(inlgen_code(vgen),
                                           INDEX_LOC_LOCALS_PLUS + k)];
}

/* whether the generator 'vgen' compiled into its consumer's loop is
   paused at a loop head (mergepoints.c:inlinable_generator), where no
   generator of CPython's can be: stepped again at once, it is never made
   real there */
DEFINEFN bool
psyco_gen_inline_at_loop(vinfo_t *vgen)
{
    long place = PsycoInlineGen_Place(vgen);
    vinfo_t *d;
    int pos;
    bool push;
    if (place < 0)
        return false;
    if (psyco_inline_pause_head(psyco_get_merge_points(inlgen_code(vgen)),
                                (int)place, &pos, &push) >= 0 &&
        pos == place)
        return true;
    /* or at a yield from of one paused at a loop head */
    d = psyco_gen_inline_delegate(vgen);
    return d != NULL && PsycoInlineGen_Check(d) && psyco_gen_inline_at_loop(d);
}

/* the frame item (as inlgen_word's 'k') holding what the generator 'vgen'
   compiled into its consumer's loop, paused at a yield from, sends into;
   else -1 */
static int
inlgen_delegate_item(vinfo_t *vgen)
{
    PyCodeObject *co = inlgen_code(vgen);
    le_code_t c = le_code(co);
    long place = PsycoInlineGen_Place(vgen);
    int k, at = (int)place;
    if (place < 0)
        return -1;
#if LE_HAS_OPCODE_SEND
    if (le_prev(c, &at).op != YIELD_VALUE || le_prev(c, &at).op != SEND)
        return -1;
#else
    /* paused at the YIELD_FROM itself, as ceval pauses there */
    if (le_instr(c, at).op != YIELD_FROM)
        return -1;
#endif
    /* its stack: the iterator, a NULL where GET_ITER leaves one */
    k = (int)inlgen_fixed(vgen, iINLGEN_DEPTH) - 1 -
        (LE_HAS_GET_ITER_INDEX ? 1 : 0);
    if (k < 0)
        return -1;
    return INDEX_LOC_LOCALS_PLUS + le_code_nlocalsplus(co) + GENEXPR_SLOTS + k;
}

/* where frame item 'k' of the generator 'vgen' compiled into its
   consumer's loop, paused, is among its words: as inlgen_word, but what it
   sends into at a yield from is kept after them all, so that it goes
   first, as close closes it before it clears the frame (gen_close). Its
   place and depth are set first. */
static int
inlgen_slot(vinfo_t *vgen, int k)
{
    int nwords = vgen->array->count - iINLGEN_WORDS - 1;
    return k == inlgen_delegate_item(vgen) ? nwords
                                           : inlgen_word(inlgen_code(vgen), k);
}

/* what the generator 'vgen' compiled into its consumer's loop, paused at
   a yield from, sends into, if it is a generator that can be compiled into
   that loop too: one compiled in, not ended, or pending; else NULL */
DEFINEFN vinfo_t *
psyco_gen_inline_delegate(vinfo_t *vgen)
{
    int k = inlgen_delegate_item(vgen);
    vinfo_t *d;
    if (k < 0)
        return NULL;
    d = vgen->array->items[iINLGEN_WORDS + inlgen_slot(vgen, k)];
    if (d == NULL)
        return NULL;
    if (PsycoGenexpr_Check(d) ||
        (PsycoInlineGen_Check(d) && PsycoInlineGen_Place(d) != INLGEN_ENDED))
        return d;
    return NULL;
}

/* whether the generator of code 'co' takes the iterator of its argument
   before RETURN_GENERATOR, at the call, as a 3.15 generator expression
   does */
static bool
takes_iter_at_call(PyCodeObject *co)
{
    le_code_t c = le_code(co);
    int pos;
    bool iter = false;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        if (in.op == RETURN_GENERATOR)
            return iter;
        if (in.op == GET_ITER)
            iter = true;
        pos = in.next;
    }
    return false;
}

/* whether the frame being compiled, at a FOR_ITER, can't pause while the
   loop runs: it is no body run on its own frame, or its loop has no yield
   or await in it and its code no handler, from which one could be
   reached, but PEP 479's */
static bool
loop_cannot_pause(PsycoObject *po)
{
    long mode = psyco_generator_mode(po);
    le_code_t c = le_code(po->pr.co);
    le_instr_t in = le_instr(c, po->pr.next_instr);
    int pos;
    if (mode != GENEXPR_RESUMABLE && mode != GENEXPR_DIRECT)
        return true;
    if (!psyco_handlers_only_pep479(po->pr.co))
        return false;
    for (pos = in.next; pos < in.target;) {
        le_instr_t body = le_instr(c, pos);
        if (body.op == YIELD_VALUE || body.op == YIELD_FROM)
            return false;
        pos = body.next;
    }
    return true;
}

/* whether the FOR_ITER being compiled can compile the pending generator
   'vgen' into its loop: it steps it first, and is the only thing holding
   it, which nothing in the loop can reach (an escape would need it made
   real paused at its yield: compute_inline_gen); the code qualifies
   (mergepoints.c:inlinable_generator); the iterator a 3.15 generator
   expression takes at the call can't raise or run Python, so taking it
   in the loop instead can't be seen; the frame can't pause in the
   loop, which would make its stack real (yield_resumable); and where a
   step can come back round without yielding (psyco_inline_pause_head),
   the FOR_ITER is a merge point, where the loop it then restarts closes.
   1, 0, or -1 on error. */
static int
gen_inlinable(PsycoObject *po, vinfo_t *vgen)
{
    PyCodeObject *co;
    co_report_t *mps;
    PyTypeObject *tp;
    if (po->pr.inline_depth || vgen->refcount != 1 ||
        !pending_runnable(po, vgen))
        return 0;
    co = pending_code(vgen);
    mps = psyco_get_merge_points(co);
    /* records make it real (psyco_gen_inline_compute) */
    if (!(co->co_flags & CO_GENERATOR) || mps == NULL ||
        !(psyco_mp_flags(mps) & MP_FLAGS_GEN_INLINABLE) ||
        !le_gen_record_ready())
        return 0;
    if (psyco_inline_pause_heads(mps) > 0 &&
        psyco_exact_merge_point(po->pr.merge_points, po->pr.next_instr) ==
            NULL)
        return 0;
    if (!loop_cannot_pause(po))
        return 0;
    if (takes_iter_at_call(co)) {
        vinfo_t *args = vgen->array->items[iGENEXPR_ARGS];
        if (PsycoTuple_Load(args) < 1)
            return 0;
        tp = Psyco_KnownType(PsycoTuple_GET_ITEM(args, 0));
        if (tp == NULL)
            return 0;
        /* last, as it may add a guard */
        return iter_cannot_raise(po, tp);
    }
    return 1;
}

/* The first step of 'vgen' (gen_inlinable): its frame bound as for a
   fused consumer (psyco_call_genexpr) and entered as an inlined call's
   (pycompiler.c, EInline), which compiles its code from the start;
   'vgen' becomes the loop's inlined generator, running. -1 with EInline
   raised, or with an exception. */
static int
gen_inline_start(PsycoObject *po, vinfo_t *vgen)
{
    vinfo_t *vfunc = vgen->array->items[iGENEXPR_FUNC];
    PyCodeObject *co = pending_code(vgen);
    vinfo_t *acc = psyco_vi_Zero(), *v;
    /* zeroed: gcc can't see that psyco_fatal_msg doesn't return */
    struct fncall_arg_s fncall = {0};
    int r = genexpr_bind(po, vgen, GENEXPR_INLINED, acc, NULL, NULL, &fncall);
    vinfo_decref(acc, po);
    if (r < 0)
        return -1;
    v = vinfo_new(SOURCE_NOT_IMPORTANT);
    v->array = array_new(TOTAL_LOC_INLINE + fncall.po_size);
    v->array->items[LOC_INLINE_CO] =
        vinfo_new(CompileTime_NewSk(sk_new((long)co, SkFlagFixed)));
    v->array->items[LOC_INLINE_FUNC] = vinfo_new(
        CompileTime_NewSk(sk_new(inline_func_item(po, vfunc), SkFlagFixed)));
    v->array->items[LOC_INLINE_CONT] = inline_cont_new(0, NULL);
    fncall_store_arguments(&fncall, v->array->items + TOTAL_LOC_INLINE);
    array_release(fncall.inputvinfos);
    /* the inlined frame names its code */
    le_piece_pin((PyObject *)co);
    PsycoInlineGen_FromPending(po, vgen, fncall.po_size);
    PycException_Raise(po, vinfo_new(VirtualTime_New(&EInline)), v);
    return -1;
}

/* A step of the inlined generator 'vgen', paused: its frame entered where
   it paused, as at its start. -1, with EInline raised. */
static int
gen_inline_resume(PsycoObject *po, vinfo_t *vgen)
{
    PyCodeObject *co = inlgen_code(vgen);
    int n = vgen->array->count - iINLGEN_WORDS - 1, k;
    vinfo_t *v = vinfo_new(SOURCE_NOT_IMPORTANT), **words;
    v->array = array_new(TOTAL_LOC_INLINE + n);
    v->array->items[LOC_INLINE_CO] =
        vinfo_new(CompileTime_NewSk(sk_new((long)co, SkFlagFixed)));
    v->array->items[LOC_INLINE_NEXT_INSTR] = vinfo_new(
        CompileTime_NewSk(sk_new(PsycoInlineGen_Place(vgen), SkFlagFixed)));
    v->array->items[LOC_INLINE_FUNC] = vinfo_new(CompileTime_NewSk(sk_new(
        inline_func_item(po, vgen->array->items[iINLGEN_FUNC]), SkFlagFixed)));
    v->array->items[LOC_INLINE_CONT] = inline_cont_new(0, NULL);
    words = vgen->array->items + iINLGEN_WORDS;
    for (k = 0; k < n; k++) {
        v->array->items[TOTAL_LOC_INLINE + k] = words[inlgen_slot(vgen, k)];
        words[inlgen_slot(vgen, k)] = NULL;
    }
    /* paused at a loop head by a step that ran Python, which may have made
       its generator real around a frame object it asked for: this step is
       that step going on, with that frame and generator
       (frames.c:inline_gen_realise_lv), and lets them go at its end */
    po->pr.inlgen_kept = inlgen_fixed(vgen, iINLGEN_KEPT) == INLGEN_KEPT;
    inlgen_set_fixed(po, vgen, iINLGEN_KEPT, 0);
    PsycoInlineGen_SetPlace(po, vgen, INLGEN_RUNNING);
    PycException_Raise(po, vinfo_new(VirtualTime_New(&EInline)), v);
    return -1;
}

/* the generator the instruction being compiled steps: a FOR_ITER's
   iterator (or, for a zip, enumerate or map, the generator it is
   stepping), or what a yield from's SEND in a generator body compiled into its
   consumer's loop sends into, under the value sent and, where GET_ITER leaves
   one, a NULL */
DEFINEFN vinfo_t *
psyco_gen_inline_stepped(PsycoObject *po)
{
    int op = le_instr(le_code(po->pr.co), po->pr.next_instr).op;
    int under = op == FOR_ITER ? 1 : 2;
    vinfo_t *v = po->vlocals.items[po->pr.stack_base + po->pr.stack_level -
                                   under - (LE_HAS_GET_ITER_INDEX ? 1 : 0)];
    /* or the one a zip, enumerate or map is stepping */
    return op == FOR_ITER && PsycoIterOver_Check(v) ? over_stepped(v) : v;
}

/* FOR_ITER's step of the generator 'vgen', compiled into the loop where it
   can be (gen_inlinable): 1 with the value it yielded in '*out', as the
   instruction restarts after the yield (psyco_gen_inline_yield); 2 once it
   has returned; -1 with EInline raised to compile its code from where it
   is, or with an exception; 0 where it isn't, to step it as usual. Not
   while tracing or under another eval hook, which would see the
   generator's frame, nor once a type site in its code has seen too many
   types (fuse_stopped), as psyco_genexpr_fuse. */
DEFINEFN int
psyco_gen_inline_next(PsycoObject *po, vinfo_t *vgen, vinfo_t **out)
{
    vinfo_t *vts;
    int r;
    if (PsycoInlineGen_Check(vgen)) {
        long place = PsycoInlineGen_Place(vgen);
        if (LOC_INLINING != NULL) {
            *out = LOC_INLINING;
            LOC_INLINING = NULL;
            return 1;
        }
        if (place == INLGEN_ENDED)
            return 2;
        psyco_assert(place >= 0);
        if (inlgen_fixed(vgen, iINLGEN_KEPT) == INLGEN_ESCAPES)
            return 0;
        return gen_inline_resume(po, vgen);
    }
    if (!PsycoGenexpr_Check(vgen))
        return 0;
    r = gen_inlinable(po, vgen);
    if (r <= 0)
        return r;
    vts = load_tstate(po);
    if (vts == NULL)
        return -1;
    r = call_refused(po, vts, pending_code(vgen));
    vinfo_decref(vts, po);
    if (r)
        return r < 0 ? -1 : 0;
    r = fuse_stopped(po, vgen);
    if (r != 0)
        return r < 0 ? -1 : 0;
    return gen_inline_start(po, vgen);
}

/* The yield of the generator compiled into its consumer's loop, whose
   frame is being compiled: the frame goes into the loop's generator,
   paused after the yield, and the consumer's frame is back, its FOR_ITER
   to restart with 'value' in LOC_INLINING. With 'value' NULL, the step
   has come back round to the loop head its yield's resumption jumps to
   (mergepoints.c:inlinable_generator) without yielding, the value send()
   would push already pushed: it is paused at its yield all the same,
   which, resumed, goes on to the same loop head with the same stack, and
   the FOR_ITER restarts with no value, to step it again. Returns the
   consumer's PsycoObject. */
DEFINEFN PsycoObject *
psyco_gen_inline_yield(PsycoObject *po, vinfo_t *value)
{
    vinfo_t *parent = LOC_INLINING, *vgen;
    int n = po->vlocals.count, k, up = po->pr.inline_depth - 1;
    long place = po->pr.inlgen_place;
    /* under the value sent, which the instruction after the yield takes,
       but at a loop head */
    long depth = po->pr.stack_level - (po->pr.inlgen_at_loop ? 0 : 1);
    vinfo_array_t *words;
    words = array_new(n);
    LOC_INLINING = NULL;
    for (k = 0; k < n; k++) {
        words->items[k] = po->vlocals.items[k];
        po->vlocals.items[k] = NULL;
    }
    po = psyco_restore_inline_po(po, &parent->array, up);
    vinfo_decref(parent, po);
    vgen = psyco_gen_inline_stepped(po);
    psyco_assert(PsycoInlineGen_Check(vgen) &&
                 vgen->array->count == iINLGEN_WORDS + n + 1);
    PsycoInlineGen_SetPlace(po, vgen, place);
    inlgen_set_fixed(po, vgen, iINLGEN_DEPTH, depth);
    for (k = 0; k < n; k++)
        vgen->array->items[iINLGEN_WORDS + inlgen_slot(vgen, k)] =
            words->items[k];
    array_release(words);
    inlgen_set_fixed(po, vgen, iINLGEN_KEPT, 0);
    if (up == 0)
        LOC_INLINING = value;
    return po;
}

/* The generator 'vgen' just paused at a loop head, or at a yield from of
   a generator that did (psyco_gen_inline_at_loop), by a step that ran
   Python: the next step is that step going on (gen_inline_resume) */
DEFINEFN void
psyco_gen_inline_keep(PsycoObject *po, vinfo_t *vgen)
{
    inlgen_set_fixed(po, vgen, iINLGEN_KEPT, INLGEN_KEPT);
}

/* The generator 'vgen' just paused at a yield from of something not
   compiled into the loop, or at a yield from of a generator that did, as
   at the yield after: its next step makes it real there and steps the
   real one (psyco_gen_inline_next) */
DEFINEFN void
psyco_gen_inline_escape(PsycoObject *po, vinfo_t *vgen)
{
    inlgen_set_fixed(po, vgen, iINLGEN_KEPT, INLGEN_ESCAPES);
}

/* the place the generator body compiled into its consumer's loop whose
   yield from's SEND (or YIELD_FROM) is being compiled is paused at, once
   what it sends into has yielded: after the YIELD_VALUE after the SEND,
   or the YIELD_FROM, as ceval pauses it */
DEFINEFN int
psyco_gen_inline_yield_from_place(PsycoObject *po)
{
#if LE_HAS_OPCODE_SEND
    le_code_t c = le_code(po->pr.co);
    return le_instr(c, le_instr(c, po->pr.next_instr).next).next;
#else
    /* YIELD_FROM itself, which ceval runs again with the value sent */
    return po->pr.next_instr;
#endif
}

/* The paused generator 'vgen''s frame as CPython has it: its locals, then
   its stack under the value it yielded, all real (NULL for none); its
   yield's place in '*pos' and its stack's depth in '*depth'. NULL with an
   exception. */
static vinfo_array_t *
inlgen_frame_words(PsycoObject *po, vinfo_t *vgen, int *pos, int *depth)
{
    PyCodeObject *co = inlgen_code(vgen);
    le_code_t c = le_code(co);
    long place = PsycoInlineGen_Place(vgen);
    int nplus = le_code_nlocalsplus(co), k, at;
    int locals = INDEX_LOC_LOCALS_PLUS;
    int stack = locals + nplus + GENEXPR_SLOTS;
    vinfo_array_t *words;
    psyco_assert(place >= 0 && !psyco_gen_inline_at_loop(vgen));
    *depth =
        (int)CompileTime_Get(vgen->array->items[iINLGEN_DEPTH]->source)->value;
    for (at = 0; le_instr(c, at).next != place;) at = le_instr(c, at).next;
    *pos = at;
    words = array_new(nplus + *depth);
    for (k = 0; k < nplus + *depth; k++) {
        vinfo_t *w =
            vgen->array
                ->items[iINLGEN_WORDS +
                        inlgen_slot(
                            vgen, k < nplus ? locals + k : stack + k - nplus)];
        if (w == NULL)
            w = psyco_vi_Zero();
        else {
            if (is_virtualtime(w->source) && !compute_vinfo(w, po)) {
                array_delete(words, po);
                return NULL;
            }
            vinfo_incref(w);
        }
        words->items[k] = w;
    }
    return words;
}

/* what is known of 'vgen' goes but its type, as it becomes the run-time
   generator 'g' (a reference it takes) */
static void
inlgen_becomes(PsycoObject *po, vinfo_t *vgen, vinfo_t *g)
{
    int i;
    for (i = iOB_TYPE + 1; i < vgen->array->count; i++) {
        vinfo_xdecref(vgen->array->items[i], po);
        vgen->array->items[i] = NULL;
    }
    vinfo_move(po, vgen, g);
}

/* the topmost generator compiled into a loop of the frame being compiled,
   paused, on its stack: the one just stepped */
static vinfo_t *
inlgen_paused_on_stack(PsycoObject *po)
{
    int i = po->pr.stack_level;
    while (i-- > 0) {
        vinfo_t *v = po->vlocals.items[po->pr.stack_base + i];
        if (PsycoIterOver_Check(v))
            v = over_stepped(v);
        if (v != NULL && PsycoInlineGen_Check(v))
            return PsycoInlineGen_Place(v) >= 0 ? v : NULL;
    }
    return NULL;
}

DEFINEFN bool
psyco_gen_inline_became_real(PsycoObject *po, vinfo_t *g)
{
    vinfo_t *vgen = po->pr.inline_depth ? psyco_gen_inline_stepped(po)
                                        : inlgen_paused_on_stack(po),
            *ok;
    vinfo_array_t *words;
    int pos, depth;
    psyco_assert(vgen != NULL && PsycoInlineGen_Check(vgen));
    words = inlgen_frame_words(po, vgen, &pos, &depth);
    if (words == NULL)
        return false;
    /* releasing what its frame held before may run Python */
    ok = psyco_generic_call(po, psyco_inline_gen_pause, CfNoReturnValue,
                            "vlli", g, (long)pos, (long)depth, words);
    array_delete(words, po);
    if (ok == NULL)
        return false;
    g->source = add_rtref(g->source);
    inlgen_becomes(po, vgen, g);
    return true;
}

DEFINEFN bool
psyco_gen_inline_compute(PsycoObject *po, vinfo_t *vgen)
{
    vinfo_array_t *words;
    vinfo_t *g;
    int pos, depth;
    /* paused: running or ended, no instruction makes it real
       (pycompiler.c:psyco_can_go_interpreted) */
    words = inlgen_frame_words(po, vgen, &pos, &depth);
    if (words == NULL)
        return false;
    g = psyco_generic_call(po, psyco_inline_gen_new, CfCommonNewRefPyObject,
                           "vlli", vgen->array->items[iINLGEN_FUNC], (long)pos,
                           (long)depth, words);
    array_delete(words, po);
    if (g == NULL)
        return false;
    inlgen_becomes(po, vgen, g);
    return true;
}

/* the generator compiled into the loop of the frame being compiled, whose
   own frame has just been left by a return or an exception, has ended */
DEFINEFN void
psyco_gen_inline_ended(PsycoObject *po, vinfo_t *result)
{
    vinfo_t *vgen = psyco_gen_inline_stepped(po);
    psyco_assert(PsycoInlineGen_Check(vgen));
    PsycoInlineGen_SetPlace(po, vgen, INLGEN_ENDED);
    /* a yield from's value; a for loop drops it at once */
    if (result != NULL && po->pr.inline_depth) {
        vinfo_incref(result);
        vinfo_xdecref(vgen->array->items[iINLGEN_RESULT], po);
        vgen->array->items[iINLGEN_RESULT] = result;
    }
}

/* whether a yield from in a generator body compiled into its consumer's
   loop can compile the pending generator 'vgen' it sends into into that
   loop too, as gen_inlinable for a for loop's, one level further in: it
   is the only thing holding it, its code qualifies and isn't already on
   the chain of inlined frames, which bounds recursion, and there is room
   for another level. 1, 0, or -1 on error. */
static int
gen_nested_inlinable(PsycoObject *po, vinfo_t *vgen)
{
    PyCodeObject *co;
    co_report_t *mps;
    PyTypeObject *tp;
    int k;
    if (po->pr.inline_depth >= LE_INLINE_DEPTH || vgen->refcount != 1 ||
        !pending_runnable(po, vgen))
        return 0;
    co = pending_code(vgen);
    mps = psyco_get_merge_points(co);
    if (!(co->co_flags & CO_GENERATOR) || mps == NULL ||
        !(psyco_mp_flags(mps) & MP_FLAGS_GEN_INLINABLE) ||
        !le_gen_record_ready())
        return 0;
    for (k = 0; k <= po->pr.inline_depth; k++)
        if (psyco_level_code(po, k) == co)
            return 0;
    if (takes_iter_at_call(co)) {
        vinfo_t *args = vgen->array->items[iGENEXPR_ARGS];
        if (PsycoTuple_Load(args) < 1)
            return 0;
        tp = Psyco_KnownType(PsycoTuple_GET_ITEM(args, 0));
        if (tp == NULL)
            return 0;
        return iter_cannot_raise(po, tp);
    }
    return 1;
}

/* A yield from's SEND, with None to send, in a generator body
   compiled into its consumer's loop: what it sends into, 'vgen', is
   compiled into that loop too where it can be (gen_nested_inlinable),
   each step entering its frame from the yield from's, as
   psyco_gen_inline_next for a for loop; its yield pauses every frame out
   to the loop (pycompiler.c). 2 once it has returned, its value in
   '*out'; -1 with EInline raised, or with an exception; 0 where it isn't,
   to send as usual. */
DEFINEFN int
psyco_gen_inline_send(PsycoObject *po, vinfo_t *vgen, vinfo_t **out)
{
    vinfo_t *vts;
    int r;
    if (psyco_generator_mode(po) != GENEXPR_INLINED)
        return 0;
    if (PsycoInlineGen_Check(vgen)) {
        long place = PsycoInlineGen_Place(vgen);
        if (place == INLGEN_ENDED) {
            *out = vgen->array->items[iINLGEN_RESULT];
            vgen->array->items[iINLGEN_RESULT] = NULL;
            if (*out == NULL)
                *out = psyco_vi_None();
            return 2;
        }
        psyco_assert(place >= 0);
        return gen_inline_resume(po, vgen);
    }
    if (!PsycoGenexpr_Check(vgen))
        return 0;
    r = gen_nested_inlinable(po, vgen);
    if (r <= 0)
        return r;
    vts = load_tstate(po);
    if (vts == NULL)
        return -1;
    r = call_refused(po, vts, pending_code(vgen));
    vinfo_decref(vts, po);
    if (r)
        return r < 0 ? -1 : 0;
    r = fuse_stopped(po, vgen);
    if (r != 0)
        return r < 0 ? -1 : 0;
    return gen_inline_start(po, vgen);
}

/***************************************************************/
/***   zip, enumerate and map over generators                 ***/

/* A zip, enumerate or map made over pending generators
   (psyco_iter_over_new): its type, how many iterators it takes (a fixed
   constant), the one its FOR_ITER steps or last stepped (a fixed
   constant), enumerate's next index (an int) or map's function (NULL for
   zip), then its iterators and the values a step has had from the first
   ones while it steps the next (NULL between steps). Those go first
   where the zip or map would drop them first: a zip's last tuple, reused,
   holds them until it goes, after its iterators (over_index). A for loop
   steps each iterator as its own, compiling a generator into its body
   where it can (psyco_gen_inline_next), so neither the zip nor the
   generators exist. Anything else makes it real, over its generators
   made real. */
#define iOVER_COUNT (iOB_TYPE + 1)
#define iOVER_STEPPED (iOB_TYPE + 2)
#define iOVER_EXTRA (iOB_TYPE + 3)
#define iOVER_ITEMS (iOB_TYPE + 4)
#define OVER_MAX_ITEMS 8

static source_virtual_t psyco_iter_over;

DEFINEFN bool
PsycoIterOver_Check(vinfo_t *v)
{
    return v != NULL && is_virtualtime(v->source) &&
           VirtualTime_Get(v->source) == &psyco_iter_over;
}

DEFINEFN int
PsycoIterOver_Count(vinfo_t *v)
{
    return (int)inlgen_fixed(v, iOVER_COUNT);
}

/* where its k'th iterator is, or the value held from it: a virtual's
   items are released last first */
static int
over_index(vinfo_t *v, int k, bool held)
{
    bool zip = Psyco_KnownType(v) == &PyZip_Type;
    return iOVER_ITEMS + k + (held != zip ? PsycoIterOver_Count(v) : 0);
}

/* its k'th iterator */
DEFINEFN vinfo_t **
PsycoIterOver_Item(vinfo_t *v, int k)
{
    return &v->array->items[over_index(v, k, false)];
}

DEFINEFN vinfo_t **
PsycoIterOver_Extra(vinfo_t *v)
{
    return &v->array->items[iOVER_EXTRA];
}

static vinfo_t **
over_held(vinfo_t *v, int k)
{
    return &v->array->items[over_index(v, k, true)];
}

/* the iterator it steps, or last stepped */
static vinfo_t *
over_stepped(vinfo_t *v)
{
    return *PsycoIterOver_Item(v, (int)inlgen_fixed(v, iOVER_STEPPED));
}

/* the real zip, enumerate or map over 'iters', a tuple: 'extra' is
   enumerate's start or map's function */
static PyObject *
cimpl_iter_over_new(PyTypeObject *tp, PyObject *extra, PyObject *iters)
{
    PyObject *args, *r;
    Py_ssize_t i, n = PyTuple_GET_SIZE(iters);
    if (tp == &PyZip_Type)
        return PyObject_Call((PyObject *)tp, iters, NULL);
    args = PyTuple_New(n + 1);
    if (args == NULL)
        return NULL;
    for (i = 0; i <= n; i++) {
        PyObject *x = i < n ? PyTuple_GET_ITEM(iters, i) : extra;
        if (tp == &PyMap_Type)
            x = i == 0 ? extra : PyTuple_GET_ITEM(iters, i - 1);
        Py_INCREF(x);
        PyTuple_SET_ITEM(args, i, x);
    }
    r = PyObject_Call((PyObject *)tp, args, NULL);
    Py_DECREF(args);
    return r;
}

static bool
compute_iter_over(PsycoObject *po, vinfo_t *v)
{
    int n = PsycoIterOver_Count(v), k;
    vinfo_t *extra = *PsycoIterOver_Extra(v), *iters, *g;
    /* a step between its iterators makes nothing real
       (psyco_iter_over_can_go_interpreted) */
    for (k = 0; k < n; k++) psyco_assert(*over_held(v, k) == NULL);
    iters = PsycoTuple_New(n, PsycoIterOver_Item(v, 0));
    g = psyco_generic_call(po, cimpl_iter_over_new, CfCommonNewRefPyObject,
                           "lvv", (long)Psyco_KnownType(v),
                           extra != NULL ? extra : psyco_vi_Zero(), iters);
    vinfo_decref(iters, po);
    if (g == NULL)
        return false;
    for (k = iOB_TYPE + 1; k < v->array->count; k++) {
        vinfo_xdecref(v->array->items[k], po);
        v->array->items[k] = NULL;
    }
    vinfo_move(po, v, g);
    return true;
}

/* whether 'v' is a pending generator a zip, enumerate or map can hold
   virtual */
static bool
over_takes(vinfo_t *v)
{
    return PsycoGenexpr_Check(v) && Psyco_KnownType(v) == &PyGen_Type;
}

/* whether 'v' is a list, tuple or range, whose iter() a zip or map can
   take, as it does, with nothing seen: 1, 0, or -1 on promotion or error */
static int
over_takes_iter(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = Psyco_NeedType(po, v);
    if (tp == NULL)
        return -1;
    return tp == &PyList_Type || tp == &PyTuple_Type || tp == &PyRange_Type;
}

/* enumerate(), zip() or map(), the type 'tp', called with the positional
   arguments 'vargs' and no keywords: 1 with the virtual one in '*out'
   where its iterables are pending generators, and lists, tuples or ranges
   with at least one generator (and enumerate's start an int of one
   digit); 0 where not; -1 on error */
DEFINEFN int
psyco_iter_over_new(PsycoObject *po, PyTypeObject *tp, vinfo_t *vargs,
                    vinfo_t **out)
{
    int n = PsycoTuple_Load(vargs), first = tp == &PyMap_Type, k;
    int end = tp == &PyEnum_Type ? 1 : n;
    bool gen = false;
    vinfo_t *extra = NULL, *v, *it;
    if (n < 1 + first || n > first + OVER_MAX_ITEMS ||
        (tp == &PyEnum_Type && n > 2))
        return 0;
    for (k = first; k < end; k++)
        gen = gen || over_takes(PsycoTuple_GET_ITEM(vargs, k));
    if (!gen)
        return 0;
    for (k = first; k < end; k++) {
        int r;
        it = PsycoTuple_GET_ITEM(vargs, k);
        if (!over_takes(it) && (r = over_takes_iter(po, it)) != 1)
            return r;
    }
    if (tp == &PyEnum_Type) {
        vinfo_t *w;
        if (n == 1)
            w = psyco_vi_Zero();
        else {
            int r;
            if (Psyco_KnownType(PsycoTuple_GET_ITEM(vargs, 1)) != &PyLong_Type)
                return 0;
            r = PsycoLong_Word(po, PsycoTuple_GET_ITEM(vargs, 1), &w);
            if (r <= 0)
                return r;
        }
        extra = PsycoLong_FROM_WORD(w);
        n = 1;
    }
    else if (tp == &PyMap_Type) {
        extra = PsycoTuple_GET_ITEM(vargs, 0);
        vinfo_incref(extra);
        n--;
    }
    v = vinfo_new(VirtualTime_New(&psyco_iter_over));
    v->array = array_new(iOVER_ITEMS + 2 * n);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)tp));
    v->array->items[iOVER_COUNT] =
        vinfo_new(CompileTime_NewSk(sk_new(n, SkFlagFixed)));
    v->array->items[iOVER_STEPPED] =
        vinfo_new(CompileTime_NewSk(sk_new(0, SkFlagFixed)));
    v->array->items[iOVER_EXTRA] = extra;
    for (k = 0; k < n; k++) {
        it = PsycoTuple_GET_ITEM(vargs, first + k);
        if (over_takes(it))
            vinfo_incref(it);
        else if ((it = PsycoObject_GetIter(po, it)) == NULL) {
            vinfo_decref(v, po);
            return -1;
        }
        *PsycoIterOver_Item(v, k) = it;
    }
    *out = v;
    return 1;
}

/* What a step of 'v' makes of its iterators' values 'held': enumerate's
   (index, value), with the index counted on; zip's tuple; map's call.
   NULL with an exception. */
static vinfo_t *
over_combine(PsycoObject *po, vinfo_t *v, vinfo_t **held, int n)
{
    PyTypeObject *tp = Psyco_KnownType(v);
    vinfo_t **extra = PsycoIterOver_Extra(v), *r, *t, *w, *next;
    if (tp == &PyEnum_Type) {
        vinfo_t *pair[2];
        /* the index as a machine word, as CPython's until past
           PY_SSIZE_T_MAX; the int given out is another, which may become
           real */
        psyco_assert(PsycoLong_IsVirtual(*extra));
        w = (*extra)->array->items[iLONG_VALUE];
        next = integer_add_i(po, w, 1, false);
        if (next == NULL)
            return NULL;
        vinfo_incref(w);
        pair[0] = PsycoLong_FROM_WORD(w);
        pair[1] = held[0];
        r = PsycoTuple_New(2, pair);
        vinfo_decref(pair[0], po);
        vinfo_decref(*extra, po);
        *extra = PsycoLong_FROM_WORD(next);
        return r;
    }
    t = PsycoTuple_New(n, held);
    if (tp == &PyZip_Type)
        return t;
    w = psyco_vi_Zero();
    r = PsycoObject_Call(po, *extra, t, w);
    vinfo_decref(w, po);
    vinfo_decref(t, po);
    return r;
}

/* FOR_ITER's step of 'v' (PsycoIterOver_Check): each iterator stepped in
   turn, from the first whose value it doesn't hold, as
   psyco_gen_inline_next steps one, a generator compiled into the loop
   where it can be. As psyco_gen_inline_next: 1 with the value in '*out', 2
   once an iterator has ended, -1 with EInline raised or an exception; 3
   with '*out' an iterator's step that may have raised, for the
   instruction to test; 0 for the instruction's own step of 'v', held by
   something else too, which makes it real. */
DEFINEFN int
psyco_iter_over_next(PsycoObject *po, vinfo_t *v, vinfo_t **out)
{
    int n = PsycoIterOver_Count(v), k, r;
    vinfo_t *x, *held[OVER_MAX_ITEMS];
    if (v->refcount != 1)
        return 0;
    for (k = 0; k < n && *over_held(v, k) != NULL; k++);
    for (; k < n; k++) {
        inlgen_set_fixed(po, v, iOVER_STEPPED, k);
        r = psyco_gen_inline_next(po, *PsycoIterOver_Item(v, k), &x);
        if (r < 0 || r == 2)
            return r;
        if (r == 0) {
            x = PsycoIter_Next(po, *PsycoIterOver_Item(v, k));
            if (x == NULL) {
                *out = NULL;
                return 3;
            }
        }
        /* a generator compiled in that made its frame real is that
           generator from now on, before the next is stepped */
        else if (k + 1 < n && !psyco_inline_frame_go(po)) {
            vinfo_decref(x, po);
            return -1;
        }
        *over_held(v, k) = x;
    }
    /* held until made into the value: a promotion in a map's call
       restarts the instruction, with nothing more to step */
    for (k = 0; k < n; k++) held[k] = *over_held(v, k);
    *out = over_combine(po, v, held, n);
    if (*out == NULL)
        return -1;
    for (k = 0; k < n; k++) {
        *over_held(v, k) = NULL;
        vinfo_decref(held[k], po);
    }
    return 1;
}

/* whether the frame can go on interpreted, with 'v' made real: not in a
   step between its iterators, nor with a generator compiled in that
   ceval couldn't go on with (pycompiler.c:psyco_can_go_interpreted) */
DEFINEFN bool
psyco_iter_over_can_go_interpreted(vinfo_t *v)
{
    int n = PsycoIterOver_Count(v), k;
    for (k = 0; k < n; k++) {
        vinfo_t *g = *PsycoIterOver_Item(v, k);
        if (*over_held(v, k) != NULL)
            return false;
        if (PsycoInlineGen_Check(g) &&
            (PsycoInlineGen_Place(g) < 0 || psyco_gen_inline_at_loop(g)))
            return false;
    }
    return true;
}

/* A coroutine made by an await's call (awaited_at_once) can run its body
   as a call from the await (pycompiler.c, YIELD_FROM or SEND): nothing can
   see the coroutine object CPython would have made while the body runs,
   which becomes compact if it suspends (pycompiler.c:pause_virtual), and
   real if something could find it (frames.c:psyco_coros_realise). Not where
   CPython's coroutine would record its origin
   (sys.set_coroutine_origin_tracking_depth) or a wrapper would get it,
   nor while tracing, nor once a type site in its body has seen too many
   types (fuse_stopped): there the coroutine is made and sent into. Emits
   those tests: 1 to run the body, 0 for the usual await, -1 with an
   exception. */
DEFINEFN
int
psyco_coro_start(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *vts;
    int on;
    /* the function is known, for the coroutine made if it is realised
       (frames.c:psyco_coros_realise) */
    if (!pending_runnable(po, v) ||
        !psyco_is_startable_coroutine(pending_code(v)) ||
        !is_compiletime(v->array->items[iGENEXPR_FUNC]->source))
        return 0;
    vts = load_tstate(po);
    if (vts == NULL)
        return -1;
    on = call_checked(po, vts);
    if (on > 0) {
        on = tracing_on(po, vts, pending_code(v));
        if (!on)
            on = coro_watched(po, vts);
    }
    vinfo_decref(vts, po);
    if (on != 0)
        return on < 0 ? -1 : 0;
    on = fuse_stopped(po, v);
    return on < 0 ? -1 : !on;
}

DEFINEFN
void
psycofunction_init(void)
{
    psyco_assert(le_tstate_check());
    psyco_assert(le_eval_breaker_check());
#if LE_HAS_MONITORING
    le_tracing_recheck(NULL); /* the first version seen */
#endif
    cannot_block_init();
    gen_layouts_init();
    /* a weight of nothing, as a generator compiled into its loop */
    INIT_SVIRTUAL_NOCALL(psyco_iter_over, compute_iter_over, 0);
    INIT_SVIRTUAL(virtual_anext, compute_anext, direct_compute_anext,
                  1 << iANEXT_GEN, 1, NW_FORCE);
}
