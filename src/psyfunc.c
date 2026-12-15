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
#include "Objects/prangeobject.h"
#include "Objects/pdictobject.h"
#include "Objects/pfuncobject.h"
#include "Objects/plistobject.h"
#include "Objects/plongobject.h"
#include "Objects/pabstract.h"
#include "Objects/piterobject.h"
#include "Objects/ptupleobject.h"
#include "Objects/ptypeobject.h"
#include "Objects/punicodeobject.h"
#include "Objects/pstrbuild.h"
#include "Python/frames.h"
#include "Python/pyruntime.h"
#include "Python/genreal.h"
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
    return psyco_int8_nonzero_in(po, vts,
                                 offsetof(PyThreadState, eval_breaker));
}

static inline condition_code_t
le_eval_breaker_test(PsycoObject *po)
{
    condition_code_t cc;
    vinfo_t *vts;
#if LE_HAS_THREAD_LOCAL_TSTATE
    long offset;
    /* at every loop pass: no register taken from the loop's values */
    if (le_tstate_thread_offset(&offset))
        return psyco_thread_byte_nonzero(
            po, offset, offsetof(PyThreadState, eval_breaker));
#endif
    vts = le_tstate_load(po);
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
                /* arguments get borrowed references; a block word that
                   may be NULL (a link or None's) stays one */
                b->source = RunTime_NewStack(po->stack_depth, false, false) |
                            (a->source & RunTime_MaybeNull);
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

/* the **kwargs dict of a call, virtual where its keys fit the shaped form
   (call_pyfunc makes it real for a call not inlined); NULL otherwise */
static vinfo_t *
kwargs_virtual(PsycoObject *po, PyObject *kwnames, vinfo_t **kwargs,
               const Py_ssize_t *left, Py_ssize_t nleft)
{
    vinfo_t *keys[PsycoDict_SHAPED_MAX], *values[PsycoDict_SHAPED_MAX], *d;
    Py_ssize_t i;
    if (nleft > PsycoDict_SHAPED_MAX)
        return NULL;
    for (i = 0; i < nleft; i++) {
        PyObject *k = PyTuple_GET_ITEM(kwnames, left[i]);
        Py_INCREF(k);
        keys[i] = vinfo_new(CompileTime_NewSk(sk_new((long)k, SkFlagPyObj)));
        values[i] = kwargs[left[i]];
    }
    d = PsycoDict_ShapedDisplay(po, keys, values, (int)nleft);
    for (i = 0; i < nleft; i++) vinfo_decref(keys[i], po);
    return d;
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
        else if ((d = kwargs_virtual(po, kwnames, kwargs, left, nleft)) ==
                 NULL) {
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
    /* a call from a generator's body is an ordinary frame: only frames
       inlined in the body are compiled as its code (x64/iencoding.h:
       LE_BODY_CODE) */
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
    for (i = 0; i < po->vlocals.count; i++) {
        vinfo_t *v = po->vlocals.items[i];
        int j;
        if (v == vfunc)
            return ((long)i << 17) | 1;
        if (v == NULL || v->array == NullArray)
            continue;
        for (j = 0; j < v->array->count && j < 0xffff; j++)
            if (v->array->items[j] == vfunc)
                return ((((long)i << 16) | (j + 1)) << 1) | 1;
    }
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
    int kind;
    if (fn == NULL)
        return r;
    /* a further call the step makes may be inlined too, except at
       FOR_ITER and UNPACK_SEQUENCE, whose exhaustion is the method's */
    kind = le_cont_kind(le_instr_here(po).op);
    po->pr.inline_tail =
        kind == LE_CONT_KIND_ITER || kind == LE_CONT_KIND_AGAIN
            ? 0
            : (int)(tail & (LE_INLINE_CONT_POPS | LE_INLINE_CONT_RETURNS));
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
   inlined in the frame being compiled: a body inlinable under the tier
   (mergepoints.c:psyco_inlinable), at most the tier's inline_depth frames
   deep, and not code already on the chain, which bounds recursion through
   cells and closures; the bodies inlined in the machine frame weigh at
   most the tier's inline_chain_weight. A generator body compiled into its
   consumer's loop isn't weighed: its places bound it
   (mergepoints.c:psyco_gen_inlinable). A body isn't inlined where its
   blocks would overflow the block stack. */
static bool
inline_room(PsycoObject *po, PyCodeObject *co, co_report_t *mps)
{
    const le_tier_t *t = LE_TIER(po);
    int k, weight;
    if (!psyco_inlinable(t, mps) || po->pr.inline_depth >= t->inline_depth ||
        po->pr.iblock + psyco_inline_blocks(mps) > LE_MAXBLOCKS)
        return false;
    weight = psyco_inline_weight(mps);
    for (k = 0; k <= po->pr.inline_depth; k++) {
        PyCodeObject *c = psyco_level_code(po, k);
        if (c == co)
            return false;
        if (k > 0 && !(c->co_flags & LE_BODY_FLAGS))
            weight += psyco_inline_weight(psyco_get_merge_points(c));
    }
    return weight <= t->inline_chain_weight;
}

DEFINEFN
PsycoObject *
psyco_restore_inline_po(PsycoObject *po, vinfo_array_t **a, int depth,
                        vinfo_t *inlining)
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

    /* the restored frame's depth: leaving an inlined frame, its parent's;
       entering one, its own, whose old locals were already moved out
       (psyco_save_inline_po) */
    po->pr.inline_depth = depth;
    po->pr.from_yield = 0;
    po->pr.resume_breaker = 0;
    if (inlining != NULL) {
        extra_assert(LOC_INLINING == NULL);
        LOC_INLINING = inlining;
    }
    pyc_data_build(po, psyco_get_merge_points(po->pr.co));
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
   compiled code when tracing starts is handed to ceval from the call it
   waits in (frames.c:le_handoff_returned). use_tracing is per thread and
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

DEFINEFN bool
psyco_standin_steps(PsycoObject *po, int level)
{
    while (level > 0 &&
           (psyco_level_code(po, level)->co_flags & LE_BODY_FLAGS))
        level--;
    return le_standin_code(psyco_level_code(po, level));
}

/* ceval's eval_breaker test as a frame starts, for one compiled code
   enters itself: with an event flagged that can't raise (a GC run, a GIL
   drop) it is handled here, and the entry stays compiled; with any other
   the entry must be the real one, which handles the event in the frame
   (LeCode_Run, generators.c:breaker_at_step), and 1 says so. -1 with an
   exception. */
static int
entry_breaker_refused(PsycoObject *po, vinfo_t *vts)
{
    char main_call;
    vinfo_t *handled;
    condition_code_t cc = le_eval_breaker_test_on(po, vts);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_f(po, cc))
        return 0;
    /* not the call the instruction is for */
    main_call = po->pr.main_call;
    po->pr.main_call = 0;
    handled = psyco_generic_call(po, le_eval_breaker_handle_quiet,
                                 CfReturnTypeInt | CfPyErrIfNeg, "");
    po->pr.main_call = main_call;
    cc = handled == NULL ? CC_ERROR : integer_non_null(po, handled);
    vinfo_xdecref(handled, po);
    if (cc == CC_ERROR)
        return -1;
    return !runtime_condition_t(po, cc);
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
   another's. The callee stands for 'levels' levels under the recursion
   limit (call_pyfunc). */
static int
call_checked_for(PsycoObject *po, vinfo_t *vts, int levels)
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
                           "l", (long)levels);
    if (v == NULL)
        return -1;
    cc = integer_non_null(po, v);
    vinfo_decref(v, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}

static int
call_checked(PsycoObject *po, vinfo_t *vts)
{
    return call_checked_for(po, vts, 1);
}

/* whether an inlined level of po's machine frame made a call's tests as
   it was entered: one that isn't a standin's, which tests nothing, as the
   C it stands for */
static bool
group_tested(PsycoObject *po)
{
    int k;
    for (k = 1; k <= po->pr.inline_depth; k++)
        if (!le_standin_code(psyco_level_code(po, k)))
            return true;
    return false;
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
   test that they are the same, the call being the real one where not, and
   for a compact function of other globals, those globals' as below, as
   it gets them when made real. Else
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

/* the builtins of 'vglobals', which aren't this frame's: their
   __builtins__ as first seen for them (callee_builtins) */
static int
globals_builtins(PsycoObject *po, vinfo_t *vglobals, bool at_call,
                 vinfo_t **out)
{
    static le_addrmap_t seen_builtins;
    PyObject *globals, *b, **rec;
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
}

static int
callee_builtins(PsycoObject *po, vinfo_t *vfunc, vinfo_t *vglobals,
                bool at_call, vinfo_t **out)
{
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    PyObject *b;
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
    /* a compact function's are its globals' when it is made real */
    if (!same_globals(po, vglobals))
        return PsycoInstance_IsCompact(vfunc)
                   ? globals_builtins(po, vglobals, at_call, out)
                   : 0;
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
    if (same_globals(po, vglobals)) {
        vinfo_incref(LOC_BUILTINS);
        *out = LOC_BUILTINS;
        return 1;
    }
    return globals_builtins(po, vglobals, at_call, out);
#endif
}

#define MAX_CALL_FREES 64

/* Slot s of compact function vfunc's block (compact.h:LE_FUNC_...): its
   run-time word, borrowed, read once and kept in vfunc's own items past
   its compact ones, as a constant field is kept: a function's block never
   changes while it is compact. NULL on an error. */
#define iCFUNC_SLOTS (iCOMPACT_LENDER + 1)
static vinfo_t *
function_slot(PsycoObject *po, vinfo_t *vfunc, int s)
{
    vinfo_t *w;
    if (iCFUNC_SLOTS + s < vfunc->array->count &&
        vfunc->array->items[iCFUNC_SLOTS + s] != NULL)
        return vfunc->array->items[iCFUNC_SLOTS + s];
    w = psyco_get_field_offset(
        po, vfunc->array->items[iCOMPACT_BLOCK], FMUT(DEF_ARRAY(long, 0)),
        (long)offsetof(le_compact_t, slots) + s * (long)sizeof(long));
    if (w == NULL)
        return NULL;
    vinfo_array_grow(vfunc, iCFUNC_SLOTS + s + 1);
    vfunc->array->items[iCFUNC_SLOTS + s] = w;
    return w;
}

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
    if (PsycoInstance_IsCompact(vfunc)) {
        /* a compact function's cells are its block's last slots
           (compact.h:LE_FUNC_CELLS), borrowed as a run-time function's */
        le_layout_t *l;
        int r = PsycoCompact_Check(po, vfunc, &l);
        if (r < 0)
            return -1;
        if (r > 0) {
            if (l->tp != &PyFunction_Type ||
                l->nslots != LE_FUNC_CELLS + nfrees)
                return 0;
            for (i = 0; i < nfrees; i++)
                if ((buf[i] = function_slot(po, vfunc, LE_FUNC_CELLS + i)) ==
                    NULL)
                    return -1;
            *frees = buf;
            return 1;
        }
    }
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
        int i, n = psyco_virtual_items(v);
        for (i = 0; i < n; i++)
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
        le_edge_add(_le_prev_piece, le_compiler()->piece, 0);
        le_piece_add_keys(&mypo->vlocals);
        pin_constants(&mypo->vlocals);
        pin_local_constants(mypo, co);
        codebuf = psyco_compile_code(mypo, PsycoObject_Ready(mypo));
        /* an exact match: the code compiled before for this state */
        if (codebuf->piece != le_compiler()->piece) {
            le_edge_drop(_le_prev_piece, le_compiler()->piece, 0);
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
             : mode != GENEXPR_DIRECT || !psyco_is_startable_coroutine(co)))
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

/* Virtual values with identity that can't change (tuples, str and bytes
   views) go into a callee virtual: an inlined body shares the caller's
   vinfo_t's, and a separately compiled callee an identity word on this
   frame's stack (pobject.h:psyco_vshare) */
static bool
tuple_spared(vinfo_t *v)
{
    return psyco_vshareable(v) || psyco_vshared(v);
}

/* virtual and compact instances, virtual lists and shaped dicts stay so
   into an inlined body, which shares the caller's vinfo_t's and runs no
   Python while the instances are; a call that isn't inlined makes the
   lists and dicts its arguments are or hold compact or real with them,
   and a character real, which it would make an object of its own from */
static bool
pending_spared(vinfo_t *v);

static bool
instance_spared(vinfo_t *v)
{
    return PsycoInstance_IsVirtual(v) || PsycoInstance_IsCompact(v) ||
           PsycoCompact_IsLink(v) || PsycoList_IsVirtual(v) ||
           PsycoDict_IsShaped(v) || pending_spared(v) ||
           PsycoUnicode_IsChar(v);
}

/* a virtual range or sequence iterator too, which an inlined body shares
   as it is, so its identity holds; a call that isn't inlined makes it
   real below */
static bool
tuple_or_instance_spared(vinfo_t *v)
{
    vinfo_t *words[3];
    return tuple_spared(v) || instance_spared(v) ||
           PsycoRange_Words(v, words) || PsycoSeqIter_IsVirtual(v);
}

/* what a pending generator's arguments keep: what an inlined call's do,
   and iterators over them, which the generator's consumer runs it with,
   sharing the caller's vinfo_t's; made compact or real, it computes
   them */
static bool
gen_arg_spared(vinfo_t *v)
{
    return instance_spared(v) || PsycoSeqIter_IsVirtual(v);
}

/* each plain virtual tuple in 'a', at any depth, made compact: a
   pending generator's argument, or a value one holds, keeps its identity
   in the generator's frame as a block */
static bool
gen_args_tuples_compact(PsycoObject *po, vinfo_array_t *a, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL || !is_virtualtime(v->source))
            continue;
        if (PsycoTuple_IsPlain(v)) {
            if (!PsycoCompact_Settle(po, v))
                return false;
        }
        else if (!PsycoInstance_IsCompact(v) && !PsycoGenexpr_Check(v) &&
                 v->array != NullArray && depth < NESTED_WEIGHT_END &&
                 !gen_args_tuples_compact(po, v->array, depth + 1))
            return false;
    }
    return true;
}

/* compact instances, and links or None, go into a separately compiled
   callee as they are: it reads and writes the caller's block
   (pobject.c:PsycoInstance_MakeCompact) */
static bool
tuple_or_compact_spared(vinfo_t *v)
{
    return tuple_spared(v) || PsycoInstance_IsCompact(v) ||
           PsycoCompact_IsLink(v);
}

/* What the arguments 'a' of a call hold, at any depth, that can't cross
   it virtual: a value 'spared' keeps stays so, weighed as within a
   function (NWI_NORMAL), and any other past its kind's weight at calls
   (NWI_FUNCALL) goes compact where it has a compact form, else real
   (pobject.c:PsycoCompact_Ready). A pending generator is not looked into:
   its arguments were settled as it was made (gen_args_compact), and its
   argument tuple stays plain for its consumer to bind. */
static bool
args_settle(PsycoObject *po, vinfo_array_t *a, bool (*spared)(vinfo_t *),
            signed char nw_end)
{
    int i;
    for (i = a->count; i--;) {
        vinfo_t *vi = a->items[i];
        signed char nw = nw_end;
        if (vi == NULL)
            continue;
        if (is_virtualtime(vi->source)) {
            source_virtual_t *sv = VirtualTime_Get(vi->source);
            nw -= spared != NULL && spared(vi)
                      ? sv->nested_weight[NWI_NORMAL]
                      : sv->nested_weight[NWI_FUNCALL];
            if (nw <= 0) {
                /* a str made for the call goes real: a block made in this
                   instruction has a layout only read at run time, which
                   the callee would promote */
                if (PsycoStr_Keepable(vi) ? !compute_vinfo(vi, po)
                                          : !PsycoCompact_Ready(po, vi))
                    return false;
                continue;
            }
            if (PsycoGenexpr_Check(vi))
                continue;
        }
        if (vi->array != NullArray && !args_settle(po, vi->array, spared, nw))
            return false;
    }
    return true;
}

/* the code of a pending generator */
static PyCodeObject *
pending_code(vinfo_t *vgen);

/* a pending generator that compiled code can step: passed to compiled
   code it hasn't escaped (GS 11), so stays pending into an inlined body */
static bool
pending_spared(vinfo_t *v)
{
    PyCodeObject *co;
    if (!PsycoGenexpr_Check(v))
        return false;
    co = pending_code(v);
    return pending_steppable(co) || pending_async(co);
}

/* Each pending generator in 'a' that compiled code can step made compact
   (psyco_gen_make_compact): passed to compiled code it hasn't escaped
   (GS 11), and goes in as its block, as a compact instance does. -1 on an
   error. */
static int
args_gens_compact(PsycoObject *po, vinfo_array_t *a)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v != NULL && pending_spared(v) &&
            psyco_gen_make_compact(po, v) < 0)
            return -1;
    }
    return 0;
}

/***************************************************************/
/***   Pending generators passed into calls                    ***/

/* A compact generator's code, a fixed item where the code that made it
   knows it (psyco_gen_make_compact) */
#define iGENCOMPACT_CODE (iCOMPACT_LENDER + 2)

DEFINEFN vinfo_t *
psyco_gen_word(vinfo_t *v)
{
    int k = PsycoGenexpr_Check(v)     ? iGENEXPR_WORD
            : PsycoInlineGen_Check(v) ? iINLGEN_WORD
                                      : -1;
    return k >= 0 && v->array->count > k ? v->array->items[k] : NULL;
}

#define GENWORD_word FMUT(DEF_ARRAY(long, 0))
/* the second word: set once the generator has ended */
#define GENWORD_ENDED ((long)sizeof(long))

static void
cimpl_gen_word_put(le_compact_t **word, le_compact_t *block)
{
    le_compact_count((uintptr_t)block | LE_COMPACT_TAG);
    *word = block;
}

/* the generator whose identity word's address is 'vword' made compact as
   block 'vblock': the word takes the block, counted, for the caller
   (take_gen_word) */
static bool
gen_word_put(PsycoObject *po, vinfo_t *vword, vinfo_t *vblock)
{
    return psyco_generic_call(po, cimpl_gen_word_put,
                              CfNoReturnValue | CfNoPython | CfNoBlock, "vv",
                              vword, vblock) != NULL;
}

/* the generator whose identity word's address is 'vword' has ended in
   this frame's loop */
static bool
gen_word_end(PsycoObject *po, vinfo_t *vword)
{
    vinfo_t *one = vinfo_new(CompileTime_New(1));
    bool ok =
        psyco_put_field_offset(po, vword, GENWORD_word, GENWORD_ENDED, one);
    vinfo_decref(one, po);
    return ok;
}

/* the places that hold 'vgen' among 'n' 'items', at any depth, counted in
   '*found': false where one is one Python can see ('seen': a frame's
   local), or another generator, which could step it */
static bool
gen_refs_hidden(vinfo_t *vgen, vinfo_t **items, int n, bool seen, int depth,
                int *found)
{
    int i;
    for (i = 0; i < n; i++) {
        vinfo_t *vi = items[i];
        if (vi == NULL)
            continue;
        if (vi == vgen) {
            if (seen)
                return false;
            (*found)++;
            continue;
        }
        if (!is_virtualtime(vi->source) || vi->array == NullArray ||
            depth >= NESTED_WEIGHT_END)
            continue;
        if (!gen_refs_hidden(
                vgen, vi->array->items, vi->array->count,
                seen || PsycoGenexpr_Check(vi) || PsycoInlineGen_Check(vi),
                depth + 1, found))
            return false;
    }
    return true;
}

/* whether local 'i' of the frame being compiled is dead at merge point
   'mp' (mergepoints.c:_find_dead_locals) */
static bool
local_dead_at(mergepoint_t *mp, int i)
{
    int k, n;
    const int *dead;
    bool either;
    if (mp == NULL)
        return false;
    dead = mp_dead(mp, &n);
    for (k = 0; k < n; k++)
        if (psyco_dead_local(dead[k], &either) == i)
            return true;
    return false;
}

/* Whether nothing Python can see holds 'vgen' but what the frame being
   compiled steps it from: frames show their locals, not their value
   stacks, and LeJIT's standins show no frame (frames.c:le_walk_next).
   Every place holding it at every level is one of: a value stack's item;
   a standin's local; a local of the frame being compiled that is dead at
   its merge point 'mp' (NULL: none is dead). With 'exact', those must be
   all that hold it, as its count says. */
static bool
gen_holders_hidden(PsycoObject *po, vinfo_t *vgen, mergepoint_t *mp,
                   bool exact)
{
    int level, found = 0;
    for (level = 0; level <= po->pr.inline_depth; level++) {
        PyCodeObject *co = psyco_level_code(po, level);
        vinfo_t **vl = psyco_level_vlocals(po, level) + INDEX_LOC_LOCALS_PLUS;
        int n = psyco_level_vlocals_count(po, level) - INDEX_LOC_LOCALS_PLUS;
        int nlocals = le_code_nlocalsplus(co), i;
        bool standin = le_standin_code(co);
        for (i = 0; i < n; i++)
            if (vl[i] != NULL &&
                !gen_refs_hidden(vgen, &vl[i], 1,
                                 i < nlocals && !standin &&
                                     !(level == po->pr.inline_depth &&
                                       local_dead_at(mp, i)),
                                 0, &found))
                return false;
    }
    return !exact || found == vgen->refcount;
}

/* Whether pending generator 'v' can cross a call that isn't inlined as
   itself (share_gen): a generator, not shared already, that no frame
   shows */
static bool
gen_shareable(PsycoObject *po, vinfo_t *v)
{
    PyCodeObject *co;
    if (!PsycoGenexpr_Check(v) || psyco_gen_word(v) != NULL)
        return false;
    co = pending_code(v);
    return pending_steppable(co) && gen_holders_hidden(po, v, NULL, false);
}

/* What pending generator 'v' crossing a call holds goes as a callee's
   arguments do, as the callee's copy of it is the one that runs: lists and
   iterators compact or real, so the caller sees what the generator does
   to them */
static bool
gen_crossing_settle(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *args = v->array->items[iGENEXPR_ARGS];
    vinfo_t *viter = v->array->items[iGENEXPR_ITER];
    if (args != NULL && !args_settle(po, args->array, tuple_or_compact_spared,
                                     LE_TIER(po)->nested_weight))
        return false;
    if (viter != NULL && is_virtualtime(viter->source) &&
        !tuple_or_compact_spared(viter) && !PsycoCompact_Ready(po, viter))
        return false;
    return true;
}

#define MAX_SHARED_TUPLES 8
struct shared_tuple_s {
    vinfo_t *v;
    /* the identity word's stack depth; -1 for a value this frame was
       given shared and passes on, whose index for the call it had before
       is 'index_was' */
    int word;
    int index_was;
};

/* Pending generator 'v', passed into a call that isn't inlined, crosses
   it as itself where it can ('gens': the callee's entry isn't capped;
   gen_shareable), its identity word two words pushed as NULL, the block
   word above the ended word, with the block word's address above them:
   the callee compiles it into its loop, or makes it compact through the
   word (gen_word_put, gen_word_end), and the caller takes what it did
   from the word (take_gen_word). Anything else makes it compact, or real,
   as before. */
static bool
share_gen(PsycoObject *po, vinfo_t *v, bool gens,
          struct shared_tuple_s *shared, int *n)
{
    int r;
    if (gens && *n < MAX_SHARED_TUPLES && gen_shareable(po, v)) {
        if (!gen_crossing_settle(po, v))
            return false;
        BEGIN_CODE
        PUSH_I8(0);
        psyco_inc_stackdepth(po);
        PUSH_I8(0);
        psyco_inc_stackdepth(po);
        shared[*n].word = po->stack_depth;
        PUSH_R(REG_X64_RSP);
        psyco_inc_stackdepth(po);
        END_CODE
        vinfo_array_grow(v, iGENEXPR_WORD + 1);
        v->array->items[iGENEXPR_WORD] =
            vinfo_new(RunTime_NewStack(po->stack_depth, false, false));
        vinfo_incref(v);
        shared[(*n)++].v = v;
        return true;
    }
    if (!pending_spared(v))
        return true;
    r = psyco_gen_make_compact(po, v);
    return r > 0 || (r == 0 && compute_vinfo(v, po));
}

/* each plain virtual tuple in 'a', at any depth, or other value of a kind
   with a shared form (a str or bytes view), shared with a new word,
   pushed as NULL with its address above it, and one this frame was given
   shared passed on with its word; each indexed 'base' plus its place in
   'shared', so that a return can name it (pobject.h:psyco_vshare); past
   MAX_SHARED_TUPLES, forced. The binder's *args tuple 'own' is the
   callee's alone, as no frame here holds it: it goes plain, as CPython's
   is a new object too, and only its items are shared. */
static bool
share_tuples(PsycoObject *po, vinfo_array_t *a, vinfo_t *own,
             struct shared_tuple_s *shared, int *n, bool gens, int base)
{
    int i, k;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        if (vi == NULL || !is_virtualtime(vi->source))
            continue;
        if (PsycoGenexpr_Check(vi)) {
            /* a callee's parameter ('gens' at the top level); one held
               by another value goes compact */
            if (!share_gen(po, vi, gens, shared, n))
                return false;
            continue;
        }
        if (vi != own && psyco_vshareable(vi)) {
            if (*n == MAX_SHARED_TUPLES) {
                if (!compute_vinfo(vi, po))
                    return false;
                continue;
            }
            BEGIN_CODE
            PUSH_I8(0);
            psyco_inc_stackdepth(po);
            shared[*n].word = po->stack_depth;
            PUSH_R(REG_X64_RSP);
            psyco_inc_stackdepth(po);
            END_CODE
            psyco_vshare(
                vi, vinfo_new(RunTime_NewStack(po->stack_depth, false, false)),
                base + *n);
            vinfo_incref(vi);
            shared[(*n)++].v = vi;
        }
        else if (psyco_vshared(vi)) {
            for (k = 0; k < *n && shared[k].v != vi; k++);
            if (k < *n)
                continue;
            if (*n == MAX_SHARED_TUPLES) {
                if (!compute_vinfo(vi, po))
                    return false;
                continue;
            }
            shared[*n].word = -1;
            shared[*n].index_was = psyco_vshared_reindex(vi, base + *n);
            vinfo_incref(vi);
            shared[(*n)++].v = vi;
        }
        if (!share_tuples(po, vi->array, NULL, shared, n, false, base))
            return false;
    }
    return true;
}

/* virtual instances and shaped dicts that can be shared, and what
   tuple_or_compact_spared keeps, go into a separately compiled callee as
   they are: each instance or dict shared with an identity word
   (share_instances) */
static bool
tuple_compact_or_shared_spared(vinfo_t *v)
{
    return tuple_or_compact_spared(v) || PsycoInstance_IsShared(v) ||
           PsycoInstance_Shareable(v) || PsycoDict_IsShaped(v) ||
           pending_spared(v);
}

/* whether shaped dict v can be shared: not shared yet */
static bool
dict_shareable(vinfo_t *v)
{
    return PsycoDict_IsShaped(v) && !PsycoDict_IsShared(v);
}

/* whether a callee's entry has had as many blocks as its cap allows, so
   that the call gives it compact instances, a state it has a block for,
   rather than one more shape (vcompiler.c:mp_capped); a replay reads what
   the compile read */
static bool
entry_capped(PsycoObject *po, struct fncall_arg_s *fncall)
{
    bool capped =
        mp_capped(LE_TIER(po), psyco_first_merge_point(fncall->merge_points));
    LE_LOG_READ(po, capped, 0);
    return capped;
}

#define MAX_SHARED_INSTANCES 8
struct shared_instances_s {
    int n;
    vinfo_t *v[MAX_SHARED_INSTANCES];
    /* the identity word's stack depth, where this frame pushed it; -1 for
       one it passes on, shared by an outer frame */
    int word[MAX_SHARED_INSTANCES];
    /* what this frame knew of its writes into each, the callee given
       none (PsycoInstance_ShareWritten) */
    long written[MAX_SHARED_INSTANCES];
};

/* Each virtual instance and shaped dict in 'a', at any depth, given to
   the callee as its fields and an identity word (pobject.h:
   PsycoInstance_Share): a new word, pushed as NULL with its address above
   it, or, for one this frame was given shared, the word it was given. One
   that can't be shared, or past MAX_SHARED_INSTANCES, is made compact.
   The binder's **kwargs dict 'own' is the callee's alone, as no frame
   here holds it: it goes as it is, with no word. */
static bool
share_instances(PsycoObject *po, vinfo_array_t *a, vinfo_t *own,
                struct shared_instances_s *sh)
{
    int i, k;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        if (vi == NULL || !is_virtualtime(vi->source) ||
            PsycoInstance_IsCompact(vi) || PsycoGenexpr_Check(vi))
            continue;
        if (PsycoInstance_IsVirtual(vi) ||
            (PsycoDict_IsShaped(vi) && vi != own)) {
            for (k = 0; k < sh->n && sh->v[k] != vi; k++);
            if (k < sh->n)
                continue;
            if (sh->n == MAX_SHARED_INSTANCES ||
                !(PsycoInstance_IsShared(vi) || PsycoInstance_Shareable(vi) ||
                  dict_shareable(vi))) {
                if (!PsycoCompact_Ready(po, vi))
                    return false;
                continue;
            }
            sh->word[sh->n] = -1;
            if (!PsycoInstance_IsShared(vi)) {
                BEGIN_CODE
                PUSH_I8(0);
                psyco_inc_stackdepth(po);
                sh->word[sh->n] = po->stack_depth;
                PUSH_R(REG_X64_RSP);
                psyco_inc_stackdepth(po);
                END_CODE
                PsycoInstance_Share(vi, vinfo_new(RunTime_NewStack(
                                            po->stack_depth, false, false)));
            }
            sh->written[sh->n] = PsycoInstance_ShareWritten(po, vi, sh->n);
            vinfo_incref(vi);
            sh->v[sh->n++] = vi;
        }
        if (!share_instances(po, vi->array, NULL, sh))
            return false;
    }
    return true;
}

/* After the call, on its error path too: each instance it shared taken
   back from its word, with the fields the call wrote, 'writes' as
   PsycoInstance_Writes gives them (PsycoInstance_Take) */
static bool
take_instances(PsycoObject *po, struct shared_instances_s *sh, bool emit,
               vinfo_t *writes)
{
    bool ok = true;
    while (sh->n > 0) {
        vinfo_t *v = sh->v[--sh->n];
        if (emit && ok)
            ok = PsycoInstance_Take(
                po, v, sh->word[sh->n], sh->written[sh->n],
                writes != NULL && sh->n < writes->array->count
                    ? writes->array->items[sh->n]
                    : NULL);
        vinfo_decref(v, po);
    }
    return ok;
}

static void
take_gen_word(PsycoObject *po, vinfo_t *v, int word);

/* the word at stack depth 'word' made plain again if still NULL, else its
   object, with its reference, becomes 'v'; a generator's as
   take_gen_word says */
static void
take_word(PsycoObject *po, vinfo_t *v, int word)
{
    vinfo_t *vw;
    if (PsycoGenexpr_Check(v)) {
        take_gen_word(po, v, word);
        return;
    }
    vw = vinfo_new(RunTime_NewStack(word, false, false));
    condition_code_t cc = integer_non_null(po, vw);
    if (runtime_condition_f(po, cc)) {
        vw->source = add_rtref(vw->source);
        psyco_vunshare(po, v, vw);
    }
    else {
        vinfo_decref(vw, po);
        psyco_vunshare(po, v, NULL);
    }
}

/* After a call that shared pending generator 'v' (share_gen), what its
   callee did, from the word at stack depth 'word' and the ended word under
   it: made it compact, so 'v' becomes that block, with the word's count;
   ran it to its end, so 'v' has ended (PsycoInlineGen_Ended); or neither,
   so 'v' is still pending, this frame's alone again */
static void
take_gen_word(PsycoObject *po, vinfo_t *v, int word)
{
    PyCodeObject *co = pending_code(v);
    vinfo_t *vw = vinfo_new(RunTime_NewStack(word, false, false));
    condition_code_t cc = integer_non_null(po, vw);
    vinfo_setitem(po, v, iGENEXPR_WORD, NULL);
    if (runtime_condition_f(po, cc)) {
        le_layout_t *layout = le_gen_layout(co);
        vinfo_t *vcode = v->array->items[iGENEXPR_CODE];
        if (layout == NULL)
            OUT_OF_MEMORY();
        vinfo_incref(vcode);
        PsycoCompact_Become(po, v, vw, layout);
        vinfo_array_grow(v, iGENCOMPACT_CODE + 1);
        v->array->items[iGENCOMPACT_CODE] = vcode;
        return;
    }
    vinfo_decref(vw, po);
    vw = vinfo_new(RunTime_NewStack(word - (int)GENWORD_ENDED, false, false));
    cc = integer_non_null(po, vw);
    vinfo_decref(vw, po);
    if (runtime_condition_f(po, cc))
        PsycoInlineGen_Ended(po, v);
}

/* the shared value or generator in 'a', at any depth, whose identity word
   is at stack depth 'word' (its address was pushed just above it) */
static vinfo_t *
find_shared(vinfo_array_t *a, int word)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i], *found;
        if (vi == NULL || !is_virtualtime(vi->source))
            continue;
        if (PsycoGenexpr_Check(vi)) {
            vinfo_t *vaddr = psyco_gen_word(vi);
            if (vaddr != NULL &&
                getstack(vaddr->source) == word + (int)sizeof(long))
                return vi;
            continue;
        }
        if (psyco_vshared(vi)) {
            vinfo_t *vaddr = psyco_vshared_word(vi);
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
        if (shared[k].word < 0) {
            /* passed on: the frame's own index again */
            if (psyco_vshared(shared[k].v))
                psyco_vshared_reindex(shared[k].v, shared[k].index_was);
        }
        else if (po->pr.shared_pending == LE_SHARED_PENDING)
            take_word(po, shared[k].v, shared[k].word);
        else
            /* a generator's as its negative */
            po->pr.shared_words[po->pr.shared_pending++] =
                PsycoGenexpr_Check(shared[k].v) ? -shared[k].word
                                                : shared[k].word;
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
        bool gen = word < 0;
        vinfo_t *v = find_shared(&po->vlocals, gen ? -word : word);
        if (gen)
            word = -word;
        if (v != NULL)
            take_word(po, v, word);
        else {
            /* a generator's word holds a block */
            vinfo_t *vw = vinfo_new(RunTime_NewStack(word, true, false) |
                                    RunTime_MaybeNull);
            if (gen)
                PsycoCompact_Owned(po, vw);
            vinfo_decref(vw, po);
        }
    }
}

static int
coro_make(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co, vinfo_t *args,
          bool untested, vinfo_t **out);

/* the arguments in 'a' of a call that makes a generator: its virtual
   instances and tuples go compact, its frame holding them as a callee's
   does, while its lists and iterators stay virtual (gen_arg_spared) */
static bool
gen_args_compact(PsycoObject *po, vinfo_array_t *a)
{
    return args_gens_compact(po, a) >= 0 &&
           PsycoInstance_MakeCompact(po, a) >= 0 &&
           gen_args_tuples_compact(po, a, 0) &&
           args_settle(po, a, gen_arg_spared, LE_TIER(po)->nested_weight);
}

/* psyco_call_pyfunc, leaving the values a dict's keywords bound to in
   'held', for the caller to keep until the call is emitted. 'passed' is
   every value the call is given, positionally and by keyword, settled
   alike before the call. */
static vinfo_t *
call_pyfunc(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
            vinfo_t *vglobals, vinfo_t *vdefaults, vinfo_t *arg_tuple,
            vinfo_t *kw, PyObject *kwdefs, int recursion, bool allow_inline,
            vinfo_array_t *passed, vinfo_array_t **held)
{
    PyObject *kwnames = NULL;
    vinfo_t **kwargs = NULL;
    CodeBufferObject *codebuf;
    PsycoObject *mypo;
    Source *sources;
    vinfo_t *result;
    int tuple_size, argcount, defcount = -2;
    int nfrees, bound;
    bool inlining, generator, coroutine, made_here, may_inline, share;
    bool standin = le_standin_code(co);
    bool caller_standin = le_standin_code(po->pr.co);
    vinfo_t *vbuiltins;
    vinfo_t **frees = NULL;
    vinfo_t *freebuf[MAX_CALL_FREES];
    struct shared_tuple_s shared[MAX_SHARED_TUPLES];
    vinfo_t *sharing[MAX_SHARED_INSTANCES + MAX_SHARED_TUPLES];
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
    int tail = step != NULL || le_inline_call(po) ? po->pr.inline_tail : 0;
    po->pr.inline_tail = 0;
    po->pr.inline_step = NULL;
    po->pr.ex_call = 0;
    po->pr.ex_keywords = 0;
    po->pr.ex_method = 0;

    /* a generator is run only by a for loop that steps it
       (psyco_gen_inline_next): until then it is a pending generator, of a
       function known now or still virtual, whose arguments bind here; a
       coroutine too, where it is awaited at once (psyco_coro_start). Any
       other coroutine is made here (coro_make). */
    generator = (co->co_flags & LE_BODY_FLAGS) != 0;
    coroutine = generator && (co->co_flags & CO_COROUTINE);
    made_here = coroutine && !awaited_at_once(po, co);
    /* standin code isn't made the real call for the budget: that would
       make a standin's own objects it is given real, as the builtin's,
       which its code can't read. Past the budget it is compiled still,
       and its calls of other code are the real calls. */
    if (--recursion < 0 && !standin)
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

    /* What the call is given, by position or keyword, that can't cross
       it virtual is settled; defaults were settled as the function was
       made (PsycoFunction_New). A call keeps its virtual instances until
       it is known whether it is inlined, and shares them with a callee
       that isn't (share_instances); a generator's go compact
       (gen_args_compact), a generator expression's once the iterator its
       call takes is taken, as compacting, or making an iterator real, may
       run Python (a decref, a call) */
    may_inline = !generator && tail != 0 && allow_inline;
    if (!(generator ? le_gen_iter_start(co) || gen_args_compact(po, passed)
                    : args_settle(po, passed, tuple_or_instance_spared,
                                  LE_TIER(po)->nested_weight)))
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
    /* an inlined body shares the caller's vinfo_t's, its virtual tuples
       too, which a frame read of it builds anew at each read. A call that
       isn't inlined shares its arguments' instances with the callee, or,
       past the entry's cap, makes them compact, a state the entry has a
       block for. */
    share = !inlining && !generator && !entry_capped(po, &fncall);
    if (!inlining && !generator &&
        ((!share && args_gens_compact(po, passed) < 0) ||
         (!share && PsycoInstance_MakeCompact(po, passed) < 0) ||
         !args_settle(
             po, passed,
             share ? tuple_compact_or_shared_spared : tuple_or_compact_spared,
             LE_TIER(po)->nested_weight))) {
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
        vinfo_t *args = bound_params(&fncall), *viter = NULL;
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
        /* the iterator CPython's call takes before RETURN_GENERATOR, here,
           where an exception from it comes from */
        if (le_gen_iter_start(co)) {
            viter = PsycoObject_GetIter(po, PsycoTuple_GET_ITEM(args, 0));
            if (viter == NULL || !gen_args_compact(po, args->array)) {
                vinfo_xdecref(viter, po);
                vinfo_decref(args, po);
                return NULL;
            }
        }
        result = PsycoGenexpr_New(vfunc, args, vglobals, co, untested, viter);
        vinfo_xdecref(viter, po);
        vinfo_decref(args, po);
        return result;
    }
    if (inlining && frees == freebuf &&
        (is_runtime(vfunc->source) || PsycoInstance_IsCompact(vfunc))) {
        /* Cells loaded from a run-time or compact function are borrowed from
           it, which is
           enough for a call: the caller holds the function until it returns a
           real object. An inlined body's result can still be virtual and hold
           a cell (a closure it made), and the caller drops the function before
           computing it: the cell could be freed first. So each
           cell gets a reference of its own, dropped with its last vinfo_t. */
        int i;
        for (i = 0; i < nfrees; i++) need_reference(po, freebuf[i]);
    }
    /* a call of a standin from other code is a C call that ceval tests
       eval_breaker after, the standin testing none itself
       (pycompiler.c:breaker_after_call) */
    if (standin && !caller_standin)
        po->blocking_call = 1;
    /* a traced call, or one under another eval hook, goes through the
       hook (call_refused). An inlined standin stands for C, which neither
       hook sees and whose entry tests nothing: it has no test. */
    if (!inlining || !standin) {
        bool refused, entered = true;
        int checked;
        /* A frame inlined below another that isn't a standin's makes no
           compare with the threshold: the outermost such frame of the
           group made it for every level the group may hold below it
           (group_tested), and a setting
           turned on meanwhile hands the thread's frames off
           (Python/settings.c:le_settings_changed). Where no eval hook
           setter can be replaced, it still compares the hook. Nor does it
           have an eval breaker test unless a standin calls it. Each test
           reads the thread state. */
        bool nested = inlining && group_tested(po);
        int levels =
            inlining ? LE_TIER(po)->inline_depth - po->pr.inline_depth : 1;
        vinfo_t *vts = NULL;
        if ((!nested || caller_standin || !LE_HAS_EVAL_FRAME_SETTER) &&
            (vts = load_tstate(po)) == NULL) {
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            return NULL;
        }
        if (!nested)
            checked = call_checked_for(po, vts, levels);
        else
#if LE_HAS_EVAL_FRAME_SETTER
            checked = 0;
#else
            checked = le_hook_replaced(po, vts);
#endif
        if (checked < 0)
            refused = true, entered = false;
        else if (checked && vts == NULL && (vts = load_tstate(po)) == NULL)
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
           group; but those a standin calls are, as it tests nothing. A
           standin's own entry isn't, as C's isn't. */
        if (!refused && !standin && (!nested || caller_standin) &&
            !BREAKER_SKIPS(le_op(le_code(co), 0))) {
            int r = entry_breaker_refused(po, vts);
            if (r < 0)
                entered = false;
            else
                refused = r > 0;
        }
#if LE_STACK_SEGMENTS
        /* with the stack low, the real call instead, on a segment */
        if (checked > 0 && !refused && entered && !inlining)
            refused = runtime_condition_f(po, psyco_stack_low(po));
#endif
        /* a level that could pass the recursion limit is the real call
           instead, whose entry counts it and tests the limit as ceval's
           does (mechanisms/recursion.h:le_depth_t); one CPython counts
           untested isn't tested, nor a standin's, which stands for C that
           counts no level (frames.c:le_walk_next skips it) */
        if (checked > 0 && !refused && entered && !untested && !standin)
            refused = runtime_condition_f(po, psyco_depth_low(po, levels));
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
        vinfo_xdecref(vts, po);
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
        /* this level's virtual traceback entries are made while it is the
           one compiled */
        if (!PsycoException_MakeEntries(po)) {
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            return NULL;
        }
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
        struct shared_instances_s shi;
        vinfo_t *writes = NULL, *kd = NULL;
        int held = 0, k;
        shi.n = 0;
        /* the callee may read the thread's handled exception */
        if (!PsycoException_MakeHandled(po)) {
            psyco_c_level_leave(po, through_c);
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            return NULL;
        }
        /* the **kwargs dict the binding made virtual goes in virtual, with
           no word, as only the callee holds it; made real for an entry
           past its cap, which takes a state it has a block for */
        if (co->co_flags & CO_VARKEYWORDS) {
            kd = fncall.inputvinfos
                     ->items[INDEX_LOC_LOCALS_PLUS + co->co_argcount +
                             co->co_kwonlyargcount +
                             ((co->co_flags & CO_VARARGS) ? 1 : 0)];
            if (kd != NULL && PsycoDict_IsShaped(kd) && !share &&
                !compute_vinfo(kd, po))
                held = -1;
        }
        /* the virtual instances it is given are shared with the callee,
           the same object in both frames: it reads their fields, and the
           first frame that needs the object makes it compact through its
           word. The callee is compiled for the compact instances it is
           given, and this frame's own stay compact across the call: one
           block each, which both read and write. The arguments may hold
           one that no local does yet (the instance a class call makes). */
        if (held == 0 && share &&
            !share_instances(po, fncall.inputvinfos, kd, &shi))
            held = -1;
        if (held == 0)
            held =
                PsycoInstance_Crossing(po, &po->vlocals) & LE_CROSSING_COMPACT;
        if (held >= 0) {
            int in_args =
                PsycoInstance_MakeCompactBut(po, passed, shi.v, shi.n);
            held = in_args < 0 ? -1 : held | in_args;
        }
        /* before the arguments' sources are taken (psyco_build_frame): the
           callee borrows them, so what this frame borrows is owned first */
        if (held < 0 || !PsycoCompact_OwnBorrowed(po, fncall.inputvinfos)) {
            /* no frame has seen the words */
            for (k = 0; k < shi.n; k++)
                if (shi.word[k] >= 0 && PsycoInstance_IsShared(shi.v[k]))
                    PsycoInstance_Unshare(po, shi.v[k]);
            take_instances(po, &shi, false, NULL);
            psyco_c_level_leave(po, through_c);
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            return NULL;
        }
        Psyco_ForgetClasses(po);
        if (!share_tuples(po, fncall.inputvinfos, own, shared, &nshared, share,
                          shi.n)) {
            /* no frame has seen the words */
            while (nshared--) {
                if (PsycoGenexpr_Check(shared[nshared].v))
                    vinfo_setitem(po, shared[nshared].v, iGENEXPR_WORD, NULL);
                else if (shared[nshared].word < 0)
                    psyco_vshared_reindex(shared[nshared].v,
                                          shared[nshared].index_was);
                else
                    psyco_vunshare(po, shared[nshared].v, NULL);
                vinfo_decref(shared[nshared].v, po);
            }
            take_instances(po, &shi, false, NULL);
            psyco_c_level_leave(po, through_c);
            array_delete(fncall.inputvinfos, po);
            vinfo_decref(vbuiltins, po);
            return NULL;
        }
        mypo = psyco_build_frame(po, &fncall, recursion, &sources);
        if (mypo == NULL) {
            take_instances(po, &shi, false, NULL);
            psyco_c_level_leave(po, through_c);
            goto pyerr;
        }
        argcount = get_arguments_count(&mypo->vlocals);
        /* as a snapshot of the callee's state would say: its **kwargs
           dict may have come in virtual */
        if (held || shi.n > 0 || kd != NULL)
            mypo->pr.instances = 1;

        /* compile the function (this frees mypo) */
        codebuf = compile_callee(mypo, co);

        /* a frame handed to ceval in a call sharing tuples would keep the
           words' references (frames.c:le_hand_off_thread) */
        if (nshared > 0 || po->pr.shared_pending > 0)
            po->pr.main_call = 0;
        /* the words this frame pushed, in the call's record: a hand-off
           lets go of their counts */
        for (k = 0; k < shi.n; k++)
            if (shi.word[k] >= 0)
                po->call_owned[(int)po->call_nowned++] =
                    PsycoInstance_WordOwned(shi.word[k]);
        /* get the run-time argument sources and push them on the stack
           and write the actual CALL */
        /* a return names a shared value by its index in these: the
           instances, then the tuples and views */
        for (k = 0; k < shi.n; k++) sharing[k] = shi.v[k];
        for (k = 0; k < nshared; k++) sharing[shi.n + k] = shared[k].v;
        result = psyco_call_psyco(po, codebuf, le_returns_of(co), sources,
                                  argcount, through_c, vfunc, sharing,
                                  shi.n + nshared, &writes);
        while (po->call_nowned > 0) {
            vinfo_t *w = po->call_owned[(int)--po->call_nowned];
            w->source = remove_rtref(w->source);
            vinfo_decref(w, po);
        }
        PyMem_FREE(sources);
        if (result != NULL && held && !PsycoInstance_AfterCall(po, passed)) {
            vinfo_decref(result, po);
            result = NULL;
        }
        /* not on the first pass's stop: the code after the call is
           compiled for each way the callee returns (psyco_call_psyco) */
        if (!take_instances(po, &shi,
                            result != NULL || (PycException_Occurred(po) &&
                                               PycException_IsPython(po)),
                            writes)) {
            vinfo_xdecref(result, po);
            result = NULL;
        }
        vinfo_xdecref(writes, po);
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
    {
        /* the arguments' parts, then a keywords' dict's, borrowed */
        vinfo_t **kwvalues;
        int nargs = arg_tuple->array->count, nkw = 0;
        vinfo_array_t *passed;
        if (kw != NULL && !psyco_known_NULL(kw) &&
            PsycoDict_PendingNames(kw, &kwvalues) != NULL)
            nkw = kw->array->count;
        passed = array_new(nargs + nkw);
        memcpy(passed->items, arg_tuple->array->items,
               nargs * sizeof(vinfo_t *));
        if (nkw > 0)
            memcpy(passed->items + nargs, kw->array->items,
                   nkw * sizeof(vinfo_t *));
        result = call_pyfunc(po, vfunc, co, vglobals, vdefaults, arg_tuple, kw,
                             kwdefs, recursion, allow_inline, passed, &held);
        array_release(passed);
    }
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
   one: the binder, given none, fails to it (psyco_call_pyfunc). 'kw' as
   pfuncobject.c's call has it. */
DEFINEFN
vinfo_t *
psyco_call_closure(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
                   vinfo_t *arg_tuple, vinfo_t *kw)
{
    vinfo_t *vglobals, *vnodefaults, *result;
    condition_code_t cc;
    int n = PsycoTuple_Load(arg_tuple);
    if (n < 0 || (n < co->co_argcount && psyco_known_NULL(kw)))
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
                          kw, NULL, po->pr.auto_recursion, true);
    vinfo_decref(vnodefaults, po);
    return result;

fallback:
    return PsycoFunction_RealCall(po, vfunc, arg_tuple, kw, true);
}

/* A compact function (compact.h:le_layout_function) of code 'co', called
   as a nested function known only at run time is (psyco_call_closure): its
   code is its layout's and its cells are read from its block at the call.
   Its globals are this frame's (a run-time test), or else promoted: a
   function passed on, say to a builtin's standin, whose globals are its
   module's, is called compiled, not made real for the real call. Past the
   site's values, and for a call that would use its defaults, the call is
   the real one. */
DEFINEFN
vinfo_t *
psyco_call_compact_function(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
                            vinfo_t *arg_tuple, vinfo_t *kw)
{
    vinfo_t *vglobals, *vnodefaults, *result;
    condition_code_t cc;
    int n = PsycoTuple_Load(arg_tuple);
    if (n < 0 || (n < co->co_argcount && psyco_known_NULL(kw)))
        goto fallback;
    vglobals = function_slot(po, vfunc, LE_FUNC_GLOBALS);
    if (vglobals == NULL)
        return NULL;
    if (!is_compiletime(vglobals->source)) {
        if (is_megamorphic(vglobals->source))
            goto fallback;
        cc = integer_cmp(po, vglobals, LOC_GLOBALS, Py_NE);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc)) {
            PycException_Promote(po, vglobals,
                                 &psyco_nonfixed_pyobj_promotion_mega);
            return NULL;
        }
        vglobals = LOC_GLOBALS;
    }
    vnodefaults = psyco_vi_Zero();
    result = psyco_call_pyfunc(po, vfunc, co, vglobals, vnodefaults, arg_tuple,
                               kw, NULL, po->pr.auto_recursion, true);
    vinfo_decref(vnodefaults, po);
    return result;

fallback:
    return PsycoFunction_RealCall(po, vfunc, arg_tuple, kw, true);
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
    if (le_depth_move_on(ts, le_depth_caller_top(le_thread_state_get()), 1))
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
   parameters' values: 'mode' and 'acc' in the GENEXPR slots (pycheader.h).
   1, or -1 on an error. */
static int
genexpr_bind(PsycoObject *po, vinfo_t *vgen, int mode, vinfo_t *acc,
             struct fncall_arg_s *fncall)
{
    vinfo_t *vfunc = vgen->array->items[iGENEXPR_FUNC];
    vinfo_t *args = vgen->array->items[iGENEXPR_ARGS];
    vinfo_t *vglobals = vgen->array->items[iGENEXPR_GLOBALS];
    PyCodeObject *co = pending_code(vgen);
    vinfo_t *vbuiltins, *vmode;
    vinfo_t *extra[GENEXPR_SLOTS], *freebuf[MAX_CALL_FREES];
    vinfo_t **frees = NULL;
    int nfrees = PyCode_GetNumFree(co), r;

    /* each checked by the caller (pending_runnable) */
    if (nfrees != 0 && load_frees(po, vfunc, nfrees, freebuf, &frees) != 1)
        psyco_fatal_msg("generator closure");
    /* compact instances, lists and iterators go into a generator inlined
       in its loop as into an inlined call; into a coroutine's body
       compiled apart, compact instances go as into such a callee
       (psyco_call_pyfunc), virtual ones made compact */
    if (!(mode == GENEXPR_INLINED
              ? args_settle(po, args->array, gen_arg_spared,
                            LE_TIER(po)->nested_weight)
              : PsycoInstance_MakeCompact(po, args->array) >= 0 &&
                    args_settle(po, args->array, PsycoInstance_IsCompact,
                                LE_TIER(po)->nested_weight)) ||
        !fncall_init(fncall, co, nfrees))
        psyco_fatal_msg("generator call");
    /* fixed: the compiled code reads it at compile time (pycompiler.c), so
       a snapshot for another mode must not match by un-promoting it */
    vmode = vinfo_new(CompileTime_NewSk(sk_new(mode, SkFlagFixed)));
    extra[0] = vmode;
    extra[1] = acc;
    if (callee_builtins(po, vfunc, vglobals, false, &vbuiltins) != 1)
        psyco_fatal_msg("generator builtins");
    r = fncall_bind(fncall, po, vglobals, vbuiltins,
                    &PsycoTuple_GET_ITEM(args, 0), PsycoTuple_Load(args), NULL,
                    NULL, NULL, NULL, 0, NULL, frees, GENEXPR_SLOTS, extra,
                    BIND_GIVEN);
    if (r == 0)
        psyco_fatal_msg("generator arguments");
    vinfo_decref(vmode, po);
    vinfo_decref(vbuiltins, po);
    return r;
}

/* Run a pending coroutine (PsycoGenexpr_New) awaited as soon as it is
   made: its code compiled with GENEXPR_DIRECT and 'acc' in the GENEXPR
   slots (pycheader.h), called like a function of its arguments, returning
   the await's value as a new reference. */
DEFINEFN
vinfo_t *
psyco_call_genexpr(PsycoObject *po, vinfo_t *vgen, vinfo_t *acc)
{
    vinfo_t *vfunc = vgen->array->items[iGENEXPR_FUNC];
    PyCodeObject *co = pending_code(vgen);
    vinfo_t *result, *vts;
    CodeBufferObject *codebuf;
    PsycoObject *mypo;
    Source *sources;
    int argcount;
    int held;
    /* zeroed: gcc can't see that psyco_fatal_msg doesn't return */
    struct fncall_arg_s fncall = {0};

    /* the body may read the thread's handled exception */
    if (!PsycoException_MakeHandled(po))
        return NULL;
    if (genexpr_bind(po, vgen, GENEXPR_DIRECT, acc, &fncall) < 0)
        return NULL;

    /* as psyco_call_pyfunc's non-inlining call: CPython awaits a coroutine
       with no C between. Where the call that made it counted its frame
       untested, so does its await, as ceval's SEND does. */
    result = NULL;
    /* this frame's instances stay as they are across the body, as across
       a compiled call; compact ones are checked after it */
    held = PsycoInstance_Crossing(po, &po->vlocals) & LE_CROSSING_COMPACT;
    for (int k = 0; held == 0 && k < fncall.inputvinfos->count; k++)
        if (fncall.inputvinfos->items[k] != NULL &&
            PsycoInstance_HasCompact(fncall.inputvinfos->items[k]))
            held = 1;
    if (held < 0 || !PsycoCompact_OwnBorrowed(po, fncall.inputvinfos)) {
        array_delete(fncall.inputvinfos, po);
        return NULL;
    }
    vts = load_tstate(po);
    if (vts != NULL &&
        enter_maybe_untested(po, vts, LE_C_NONE, pending_untested(vgen))) {
        vinfo_decref(vts, po);
        vts = NULL;
        Psyco_ForgetClasses(po);
        mypo = psyco_build_frame(po, &fncall, po->pr.auto_recursion, &sources);
        if (mypo == NULL) {
            psyco_c_level_leave(po, LE_C_NONE);
            psyco_virtualize_exception(po);
        }
        else {
            argcount = get_arguments_count(&mypo->vlocals);
            if (held)
                mypo->pr.instances = 1;
            vinfo_t *untested = vgen->array->items[iGENEXPR_UNTESTED];
            codebuf = compile_callee(mypo, co);
            po->call_coro = 1;
            vgen->array->items[iGENEXPR_UNTESTED] = vinfo_new(
                CompileTime_NewSk(sk_new(GENEXPR_RUNS_AS_CALL, SkFlagFixed)));
            result =
                psyco_call_psyco(po, codebuf, le_returns_of(co), sources,
                                 argcount, LE_C_NONE, vfunc, NULL, 0, NULL);
            vinfo_decref(vgen->array->items[iGENEXPR_UNTESTED], po);
            vgen->array->items[iGENEXPR_UNTESTED] = untested;
            po->call_coro = 0;
            PyMem_FREE(sources);
            if (result != NULL && held &&
                !PsycoInstance_AfterCall(po, vgen->array)) {
                vinfo_decref(result, po);
                result = NULL;
            }
        }
    }
    else
        array_delete(fncall.inputvinfos, po);
    vinfo_xdecref(vts, po);
    return result;
}

#if LE_HAS_INTERPRETER_FRAME
/* A generator's code word, in its frame (mechanisms/frames.h). The code is the
   one field known once read: the frame never changes it. On 3.14 the word is a
   _PyStackRef, kept here as the object (code_of). */
#define GEN_code \
    DEF_FIELD_IN(LE_GEN_FRAME_OFS, le_frame_t, LE_FRAME_CODE_WORD, OB_type)
#define iGEN_CODE FIELD_INDEX(GEN_code)
#define GEN_code_word FMUT(GEN_code)
#else
/* A generator's code, the one
   field known once read: the generator never changes it. */
#define GEN_code DEF_FIELD(PyGenObject, gi_code, OB_type)
#define iGEN_CODE FIELD_INDEX(GEN_code)
#define GEN_code_word FMUT(GEN_code)
#endif

/* the code object in the field 'df' of the generator 'vgen': read once,
   kept in its vinfo, so that it can be promoted */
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

#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
/* stores the constant 'value' in the field 'df' of 'vi' */
static bool
gen_put_i(PsycoObject *po, vinfo_t *vi, defield_t df, long value)
{
    vinfo_t *v = vinfo_new(CompileTime_New(value));
    bool ok = psyco_put_field(po, vi, df, v);
    vinfo_decref(v, po);
    return ok;
}
#endif

/* The coroutine a call of 'vfunc' (code 'co') makes, its parameters
   bound to 'args' (bound_params), made real in the form ours have. Not
   where CPython would record its origin or give it to a wrapper, nor while
   tracing or under another eval hook. Where a generator's call runs its
   frame in ceval, which counts it, the recursion limit is tested as for a
   direct call; not where the call counts it 'untested' (an f(*a, **kw)
   call). 1 with the coroutine in '*out', 0 for the real call, -1 with an
   exception. */
static int
coro_make(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co, vinfo_t *args,
          bool untested, vinfo_t **out)
{
    int r, n = PsycoTuple_Load(args);
    vinfo_t *vts, *vgen;
    if (n != code_nparams(co))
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
    vgen = psyco_gen_new_real(po, vfunc, args, NULL);
    if (vgen == NULL)
        return -1;
    Psyco_AssertType(po, vgen, &PyCoro_Type);
    *out = vgen;
    return 1;
}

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

static int
gen_ended(PsycoObject *po, PyCodeObject *co, vinfo_t *vwords, int context);

/* After a resume of a generator of 'co' came back in context 'context'
   with 'vres': the step's outcome for gen_send: NULL with the exception
   set in 'po' */
static vinfo_t *
gen_resumed(PsycoObject *po, PyCodeObject *co, vinfo_t *vwords, vinfo_t *vres,
            int context, vinfo_array_t *out, int through_c)
{
    vinfo_t *v;
    int r;
    if (context == LE_RETURN_ERROR) {
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return NULL;
    }
    if (context == 0)
        vres->source = add_rtref(vres->source);
    r = gen_ended(po, co, vwords, context);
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
    (void)v;
    return NULL;
}

/* whether the generator of code 'co' and words 'vwords', resumed, came
   back in context 'context' from its end: told by the context (returns.h),
   but in the version a return site merged, which reads whether its call
   address is its kind's finished stub. 1, 0, -1 */
static int
gen_ended(PsycoObject *po, PyCodeObject *co, vinfo_t *vwords, int context)
{
    vinfo_t *vcall;
    condition_code_t cc;
    if (context != LE_RETURN_MERGED)
        return LE_RETURNS_IS_END(le_returns_of(co), context);
    vcall = psyco_get_field_offset(po, vwords, FMUT(DEF_ARRAY(long, 0)),
                                   offsetof(le_gen_words_t, call));
    cc = vcall == NULL
             ? CC_ERROR
             : integer_cmp_i(po, vcall,
                             (long)LE_GEN_FINISHED_STUB(le_gen_kind_of(co)),
                             Py_EQ);
    vinfo_xdecref(vcall, po);
    return gen_test(po, cc);
}

/* After an async generator's resume for an await of its __anext__() came
   back in context 'context' with 'vres' (GS 39, 40): out's item and 1
   where an await in its body paused, 'vres' then yielded on up by the
   await; 0 with what a yield of its own gave, the await's value; NULL
   with StopAsyncIteration where it ended, or with its exception. The
   context says which (gen_ended). */
static vinfo_t *
agen_resumed(PsycoObject *po, PyCodeObject *co, vinfo_t *vwords, vinfo_t *vres,
             int context, vinfo_array_t *out)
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
    r = gen_ended(po, co, vwords, context);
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
    vinfo_t *vblock, *v, *viter = NULL;
    le_layout_t *layout;
    int i, n, r;
    bool ok = true;
    if (vfunc == NULL || args == NULL ||
        (n = PsycoTuple_Load(args)) != code_nparams(co))
        return 0;
    /* a coroutine whose origin CPython would record, or that a wrapper
       would get, is made real by CPython's call (GS 31), behind the call
       threshold such settings trip */
    if (co->co_flags & CO_COROUTINE) {
        vinfo_t *vts = load_tstate(po);
        if (vts == NULL)
            return -1;
        r = call_checked(po, vts);
        if (r > 0)
            r = coro_watched(po, vts);
        vinfo_decref(vts, po);
        if (r != 0)
            return r < 0 ? -1 : 0;
    }
    r = is_compiletime(vfunc->source)
            ? le_gen_compiled_claim(
                  (PyFunctionObject *)CompileTime_Get(vfunc->source)->value)
            : le_gen_code_compiled(co);
    layout = r > 0 ? le_gen_layout(co) : NULL;
    if (layout == NULL) {
        PyErr_Clear(); /* out of memory: made real instead */
        return 0;
    }
    if (!compute_vinfo(vfunc, po))
        return -1;
    /* a parameter that is a block goes in as its word, which the body's
       start keeps (generators.c:le_gen_start_enter) */
    for (i = 0; i < n; i++)
        if (!PsycoCompact_Ready(po, PsycoTuple_GET_ITEM(args, i)))
            return -1;
    /* the iterator the call took (generators.h:le_gen_iter_start), which
       the block keeps after the parameters, as one of them */
    viter = vgen->array->items[iGENEXPR_ITER];
    if (viter != NULL) {
        if (!PsycoCompact_Ready(po, viter))
            return -1;
        vgen->array->items[iGENEXPR_ITER] = NULL;
    }
    vblock = psyco_compact_new(po, layout);
    if (runtime_condition_f(po, CC_E)) {
        vinfo_decref(vblock, po);
        vinfo_xdecref(viter, po);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return -1;
    }
    PsycoCompact_Owned(po, vblock);
    for (i = 0; ok && i < 3 + n + (viter != NULL); i++) {
        if (i < 2) {
            v = vinfo_new(CompileTime_New(i == 0 ? (long)le_gen_start_stub
                                                 : (long)le_gen_no_stack));
        }
        else if (i == 3 + n) {
            v = PsycoCompact_Word(po, viter);
            if (v == NULL) {
                ok = false;
                break;
            }
            consume_reference(po, viter);
        }
        else if (i == 2) {
            v = vfunc;
            vinfo_incref(v);
            consume_reference(po, v);
        }
        else {
            vinfo_t *a = PsycoTuple_GET_ITEM(args, i - 3);
            v = PsycoCompact_Word(po, a);
            if (v == NULL) {
                ok = false;
                break;
            }
            consume_reference(po, a);
        }
        ok = psyco_put_field_offset(po, vblock, GENBLOCK_word,
                                    GENBLOCK_SLOT(i), v);
        vinfo_decref(v, po);
    }
    vinfo_xdecref(viter, po);
    /* one its caller shares: the caller's word takes the block too */
    if (ok && psyco_gen_word(vgen) != NULL)
        ok = gen_word_put(po, psyco_gen_word(vgen), vblock);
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
        v->array->items[iGENCOMPACT_CODE] == NULL ||
        !is_compiletime(v->array->items[iGENCOMPACT_CODE]->source))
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
        vgen->array->items[iGENCOMPACT_CODE] != NULL &&
        is_compiletime(vgen->array->items[iGENCOMPACT_CODE]->source)) {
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
    /* kept in the generator, so the promotion finds it among the
       compiler's values */
    vinfo_setitem(po, vgen, iGENCOMPACT_CODE, vc);
    r = psyco_pyobj_atcompiletime_mega(po, vc, &o);
    if (r > 0)
        *pco = (PyCodeObject *)o;
    return r;
}

/* After a step, which ran Python: as after any such call, each compact
   instance the frame holds, and the stepped one 'vgen', is checked for
   having been made real (pobject.c:PsycoInstance_AfterCall). Where the
   stepped one was (a gc lister, a frame's f_generator), its words
   '*pvwords', its block's, moved into the real object, which is
   published and whose words are read from then on. false with an
   exception. */
static bool
gen_block_stepped(PsycoObject *po, vinfo_t *vgen, vinfo_t **pvwords)
{
    vinfo_array_t *also = array_new(1);
    vinfo_t *w;
    bool ok;
    also->items[0] = vgen;
    ok = PsycoInstance_AfterCall(po, also);
    also->items[0] = NULL;
    array_release(also);
    if (!ok)
        return false;
    if (PsycoInstance_IsCompact(vgen))
        return true;
    w = psyco_generic_call(po, le_gen_stepped_real_words,
                           CfReturnTypePtr | CfNoPython | CfWalks, "v", vgen);
    if (w == NULL)
        return false;
    vinfo_decref(*pvwords, po);
    *pvwords = w;
    return true;
}

/* The resume itself (GS 2, generators.h) of the generator of code 'co'
   whose words are 'vwords' (consumed): load the call address, store the
   kind's running stub, call. Nothing else, but for the real 'vreal' (or
   NULL), CPython's view of it: "executing" before (stores), the rest
   after (genreal.c:psyco_gen_publish). As gen_resume_step. */
static int
gen_resume_words(PsycoObject *po, vinfo_t *vgen, vinfo_t *vwords,
                 PyCodeObject *co, vinfo_t *vreal, vinfo_t *varg,
                 vinfo_array_t *out, int through_c, bool untested,
                 vinfo_t **result)
{
    le_code_extra_t *x;
    vinfo_t *vts, *vsent, *v;
    Source sources[2];
    int r, checked, context;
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
    r = checked = call_checked(po, NULL);
    if (r > 0) {
        vts = le_tstate_load(po);
        r = vts == NULL ? -1 : direct_call_refused(po, vts, co);
        vinfo_xdecref(vts, po);
    }
#else
    vts = le_tstate_load(po);
    r = checked = vts == NULL ? -1 : call_checked(po, vts);
    if (r > 0)
        r = direct_call_refused(po, vts, co);
    vinfo_xdecref(vts, po);
#endif
    /* past the threshold, the new level's test of the recursion limit, as
       a call with no real call to be instead makes it, unless
       'untested' */
    if (r == 0 && checked > 0 && !untested && !depth_tested(po))
        r = -1;
    /* a standin's step: the resume tests, as ceval's does, or as the real
       step does where it may raise in the generator */
    if (r == 0 && psyco_standin_steps(po, po->pr.inline_depth)) {
        vts = le_tstate_load(po);
        r = vts == NULL ? -1 : entry_breaker_refused(po, vts);
        vinfo_xdecref(vts, po);
    }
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
    /* a step CPython makes from C (next(), send()) takes ceval's entry's
       C count, as a call of a frame CPython runs from C does, given back
       after it */
    if (through_c != LE_C_NONE) {
        bool entered;
        vts = le_tstate_load(po);
        entered = vts != NULL && c_level_enter(po, vts, through_c);
        vinfo_xdecref(vts, po);
        if (!entered) {
            vinfo_decref(vsent, po);
            vinfo_decref(vwords, po);
            return -1;
        }
    }
    sources[0] = vsent->source;
    sources[1] = vwords->source;
    v = psyco_gen_resume_call(po, sources, vwords,
                              LE_GEN_RUNNING_STUB(le_gen_kind_of(co)), 0,
                              le_returns_of(co), &context);
    vinfo_decref(vsent, po);
    if (v == NULL || !psyco_c_level_leave(po, through_c)) {
        vinfo_xdecref(v, po);
        vinfo_decref(vwords, po);
        return -1;
    }
    po->pr.resumed_gen = 1;
    if (vreal != NULL) {
        psyco_gen_publish(po, vreal, 0);
        if (!PsycoInstance_AfterCall(po, NULL)) {
            vinfo_decref(v, po);
            vinfo_decref(vwords, po);
            return -1;
        }
    }
    else if (!gen_block_stepped(po, vgen, &vwords)) {
        vinfo_decref(v, po);
        vinfo_decref(vwords, po);
        return -1;
    }
    *result = le_gen_kind_of(co) == LE_GEN_ASYNC
                  ? agen_resumed(po, co, vwords, v, context, out)
                  : gen_resumed(po, co, vwords, v, context, out, through_c);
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
    if (PsycoInlineGen_Check(vgen) && !psyco_gen_inline_compact(po, vgen))
        return -1;
    /* still compact, as the checks after the calls since it was last
       known so say (pobject.c:PsycoInstance_AfterCall) */
    if (PsycoInstance_IsCompact(vgen) && Psyco_KnownType(vgen) == tp) {
        vinfo_t *vblock = vgen->array->items[iCOMPACT_BLOCK];
        /* what it holds borrowed is owned first: the step runs Python */
        if (!PsycoCompact_OwnBorrowed(po, NULL))
            return -1;
        r = gen_compact_code(po, vgen, pco);
        if (r <= 0)
            return r;
        *pwords = integer_add_i(po, vblock,
                                (long)offsetof(le_compact_t, slots), false);
        return *pwords == NULL ? -1 : 1;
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
        /* a known generator is stepped through C */
        if (!is_runtime(vgen->source))
            return 0;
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
    /* the limit is tested as CPython tests it: a new one's first step
       where the call that made it would (its frame runs to
       RETURN_GENERATOR), others but where ceval's specialised yield from
       resumes untested */
    bool untested = PsycoGenexpr_Check(vgen)
                        ? pending_untested(vgen)
                        : LE_HAS_SEND_GEN_SKIPS_RECURSION_TEST &&
                              out != NULL && through_c == LE_C_NONE;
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
    return gen_resume_words(po, vgen, vwords, co, vreal, varg, out, through_c,
                            untested, result);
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
    /* as gen_send */
    PsycoInstance_Crossing(po, &po->vlocals);
    if (!PsycoCompact_OwnBorrowed(po, NULL))
        return NULL;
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
    r = gen_resume_words(po, vgen, vwords, co, vreal, varg, out, LE_C_NONE,
                         false, &v);
    if (r < 0)
        return NULL;
    if (r == 0)
        return psyco_generic_call(po, le_iter_send,
                                  CfReturnTypeInt | CfPyErrIfNeg, "vvA",
                                  vanext, varg, out);
    return v;
}

/* Compiled code's step of the generator 'vgen' (next(), a for loop, or
   send(varg) when 'varg' isn't NULL): a resume on its tiny stack where
   one can be made (gen_resume_step); anything else is the generator
   type's tp_iternext's, or for send() the C function 'send', on the real
   generator. With 'out', for yield from's SEND, the result is an int, as
   le_iter_send's: 1 with what the body yielded in out's item, 0 with what
   it returned. 'through_c' how CPython runs the step from C (next(),
   send()), or LE_C_NONE as FOR_ITER_GEN and SEND_GEN run it. */
static vinfo_t *
gen_send(PsycoObject *po, vinfo_t *vgen, vinfo_t *varg, PyCFunction send,
         vinfo_array_t *out, int through_c)
{
    vinfo_t *v;
    int r;
    /* the body may read the thread's handled exception */
    if (!PsycoException_MakeHandled(po))
        return NULL;
    /* the frame's instances stay as they are across the step, as across
       a compiled call (psyco_call_pyfunc): a frame read finds them through
       the step's call record, and the frame checks its compact ones after
       it (gen_resume_words) */
    PsycoInstance_Crossing(po, &po->vlocals);
    if (!PsycoCompact_OwnBorrowed(po, NULL))
        return NULL;
    r = gen_resume_step(po, vgen, varg, out, through_c, &v);
    if (r != 0)
        return r < 0 ? NULL : v;
    if (!compute_vinfo(vgen, po))
        return NULL;
    if (out != NULL)
        return psyco_generic_call(po, le_iter_send,
                                  CfReturnTypeInt | CfPyErrIfNeg, "vvA", vgen,
                                  varg, out);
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
    return gen_send(po, vgen, varg, send, NULL, LE_C_SEND);
}

DEFINEFN
vinfo_t *
psyco_gen_step(PsycoObject *po, vinfo_t *vgen)
{
    return gen_send(po, vgen, NULL, NULL, NULL, LE_C_NONE);
}

DEFINEFN
vinfo_t *
psyco_gen_next(PsycoObject *po, vinfo_t *vgen)
{
    return gen_send(po, vgen, NULL, NULL, NULL, LE_C_NEXT);
}

DEFINEFN
int
le_iter_send(PyObject *iter, PyObject *v, PyObject *out[])
{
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
    return gen_send(po, vgen, varg, NULL, out, LE_C_NONE);
}

static bool
pending_bindable(PsycoObject *po, vinfo_t *v);

/* whether psyco_call_genexpr can run 'v', a pending generator or
   coroutine */
static bool
pending_runnable(PsycoObject *po, vinfo_t *v)
{
    /* only a temporary: the stack and the argument tuple hold it. A
       generator something else can still use must stay one object, which
       after a partial run (any, all, an exception) keeps its position, inner
       loops included */
    return PsycoGenexpr_Check(v) && v->refcount <= 2 &&
           pending_bindable(po, v);
}

/* whether a pending generator's frame can be bound now (genexpr_bind) */
static bool
pending_bindable(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *vfunc, *closure, *args, *vbuiltins;
    PyCodeObject *co;
    int nfrees;
    vfunc = v->array->items[iGENEXPR_FUNC];
    args = v->array->items[iGENEXPR_ARGS];
    if (args == NULL || PsycoTuple_Load(args) < 0)
        return false;
    co = pending_code(v);
    nfrees = PyCode_GetNumFree(co);
    if (psyco_get_merge_points(co) == NULL || nfrees > MAX_CALL_FREES)
        return false;
    /* a virtual function's cells: its closure tuple's (load_frees) */
    if (nfrees > 0 && PsycoFunction_IsVirtual(vfunc)) {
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

/* whether a type site in the compiled code of pending generator 'v' has
   seen too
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

/***************************************************************/
/***   Generators compiled into their consumer's loop          ***/

/* where item k of the vlocals of the frame of a generator of code 'co'
   compiled into its consumer's loop goes among its words (iINLGEN_WORDS),
   so that releasing them last first, as a virtual object's are, a
   generator dropped at its yield frees its locals and stack in CPython's
   order. The frame's other slots go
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

/* the places the generator 'v' compiled into its loop, paused, can pause
   at, with those of the generators its yield from steps */
static int
inlgen_places(const le_tier_t *t, vinfo_t *v)
{
    int places = 1;
    while (v != NULL) {
        PyCodeObject *co =
            PsycoInlineGen_Check(v) ? inlgen_code(v) : pending_code(v);
        int p = psyco_inline_places(t, psyco_get_merge_points(co));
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
    int i;
    for (i = 0; i < po->pr.stack_level; i++) {
        vinfo_t *v = po->vlocals.items[po->pr.stack_base + i];
        if (v != NULL && PsycoInlineGen_Check(v) &&
            PsycoInlineGen_Place(v) >= 0)
            return inlgen_places(LE_TIER(po), v);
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

DEFINEFN vinfo_t *
psyco_gen_inline_frame_item(vinfo_t *vgen, int k)
{
    return vgen->array->items[iINLGEN_WORDS + inlgen_slot(vgen, k)];
}

DEFINEFN int
psyco_gen_inline_depth(vinfo_t *vgen)
{
    return (int)inlgen_fixed(vgen, iINLGEN_DEPTH);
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

/* whether the frame being compiled, at a FOR_ITER or an UNPACK_SEQUENCE,
   can't pause while the loop runs: it is no body run on its own frame, it
   unpacks, or its loop has no yield
   or await in it and its code no handler, from which one could be
   reached, but PEP 479's */
static bool
loop_cannot_pause(PsycoObject *po)
{
    long mode = psyco_generator_mode(po);
    le_code_t c = le_code(po->pr.co);
    le_instr_t in = le_instr(c, po->pr.next_instr);
    int pos;
    if (mode != GENEXPR_DIRECT || in.op != FOR_ITER)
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

/* whether the loop being compiled holds pending generator 'vgen' as far
   as Python can see: nothing else holds it, or nothing Python can see
   (gen_holders_hidden), where a local the loop's merge point says is dead
   counts as unseen */
static bool
gen_loop_holds(PsycoObject *po, vinfo_t *vgen)
{
    mergepoint_t *mp = NULL;
    if (vgen->refcount == 1)
        return true;
    if (le_instr(le_code(po->pr.co), po->pr.next_instr).op == FOR_ITER)
        mp = psyco_exact_merge_point(po->pr.merge_points, po->pr.next_instr);
    return gen_holders_hidden(po, vgen, mp, true);
}

/* whether the instruction being compiled, which steps the pending
   generator 'vgen' first, can compile it into the loop one level further
   in: nothing Python can see holds it but the loop (gen_loop_holds), and
   what compiled code holds it by goes on with it as it ends or pauses
   (compute_inline_gen); the code qualifies
   (mergepoints.c:inlinable_generator) and isn't already on the chain of
   inlined frames from level 'first_level' in, which bounds recursion;
   there is room for another level. A FOR_ITER's or an UNPACK_SEQUENCE's
   frame also can't pause in the loop, which would make its stack real.
   1 or 0. */
static int
gen_inlinable(PsycoObject *po, vinfo_t *vgen, int first_level)
{
    PyCodeObject *co;
    co_report_t *mps;
    int k;
    if (po->pr.inline_depth >= LE_TIER(po)->inline_depth ||
        !PsycoGenexpr_Check(vgen) || !gen_loop_holds(po, vgen) ||
        !pending_bindable(po, vgen))
        return 0;
    co = pending_code(vgen);
    mps = psyco_get_merge_points(co);
    if (!(co->co_flags & CO_GENERATOR) || mps == NULL ||
        !psyco_gen_inlinable(LE_TIER(po), mps))
        return 0;
    for (k = first_level; k <= po->pr.inline_depth; k++)
        if (psyco_level_code(po, k) == co)
            return 0;
    return !psyco_gen_inline_by_loop(po) || loop_cannot_pause(po);
}

/* whether the frame being compiled steps the generator under its
   instruction as a loop does, by a FOR_ITER or an UNPACK_SEQUENCE, not by
   a yield from's SEND */
DEFINEFN bool
psyco_gen_inline_by_loop(PsycoObject *po)
{
    int op = le_instr(le_code(po->pr.co), po->pr.next_instr).op;
    return op == FOR_ITER || op == UNPACK_SEQUENCE;
}

/* whether the loop being compiled restarts with the value the generator
   compiled into it has just yielded (psyco_gen_inline_yield) */
DEFINEFN bool
psyco_gen_inline_yielded(PsycoObject *po)
{
    vinfo_t *vgen;
    if (!psyco_gen_inline_by_loop(po))
        return false;
    vgen = psyco_gen_inline_stepped(po);
    return PsycoInlineGen_Check(vgen) && PsycoInlineGen_Place(vgen) >= 0 &&
           vgen->array->items[iINLGEN_RESULT] != NULL;
}

/* The first step of 'vgen' (gen_inlinable): its frame bound
   (genexpr_bind) and entered as an inlined call's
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
    int r = genexpr_bind(po, vgen, GENEXPR_INLINED, acc, &fncall);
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
    if (vgen->array->items[iGENEXPR_ITER] != NULL) {
        /* entered past the GET_ITER its call ran, the iterator on its
           stack as that leaves it (pycompiler.c, GET_ITER) */
        vinfo_t **stack_a = v->array->items + TOTAL_LOC_INLINE +
                            fncall.po_size - co->co_stacksize;
        stack_a[0] = vgen->array->items[iGENEXPR_ITER];
        vgen->array->items[iGENEXPR_ITER] = NULL;
        if (LE_HAS_GET_ITER_INDEX)
            stack_a[1] = psyco_vi_Zero();
        v->array->items[LOC_INLINE_NEXT_INSTR] = vinfo_new(
            CompileTime_NewSk(sk_new(le_gen_iter_start(co), SkFlagFixed)));
    }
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
    vinfo_t *v, **words;
    if (!PsycoException_MakeEntries(po))
        return -1;
    v = vinfo_new(SOURCE_NOT_IMPORTANT);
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
    PsycoInlineGen_SetPlace(po, vgen, INLGEN_RUNNING);
    PycException_Raise(po, vinfo_new(VirtualTime_New(&EInline)), v);
    return -1;
}

/* the generator the instruction being compiled steps: a FOR_ITER's
   iterator, an UNPACK_SEQUENCE's (on top, pycompiler.c:unpack_iterated),
   or what a yield from's SEND in a generator body compiled into
   its consumer's loop sends into, under the value sent and, where GET_ITER
   leaves one, a NULL */
DEFINEFN vinfo_t *
psyco_gen_inline_stepped(PsycoObject *po)
{
    int op = le_instr(le_code(po->pr.co), po->pr.next_instr).op;
    int under = op == UNPACK_SEQUENCE ? 1
                                      : (op == FOR_ITER ? 1 : 2) +
                                            (LE_HAS_GET_ITER_INDEX ? 1 : 0);
    return po->vlocals.items[po->pr.stack_base + po->pr.stack_level - under];
}

/* 'vgen' compiled into the loop of the instruction being compiled where
   it can be (gen_inlinable, 'first_level' as there), and not refused:
   -1 with EInline raised, or with an exception; 0 where it isn't */
static int
gen_inline_try(PsycoObject *po, vinfo_t *vgen, int first_level)
{
    vinfo_t *vts;
    int r = gen_inlinable(po, vgen, first_level);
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
    if (!PsycoException_MakeEntries(po))
        return -1;
    return gen_inline_start(po, vgen);
}

/* FOR_ITER's step of the generator 'vgen', compiled into the loop where it
   can be (gen_inlinable), at any level: 1 with the value it yielded in '*out',
   as the instruction restarts after the yield (psyco_gen_inline_yield); 2 once
   it has returned; -1 with EInline raised to compile its code from where it
   is, or with an exception; 0 where it isn't, to step it as usual. Not
   while tracing or under another eval hook, which would see the
   generator's frame, nor once a type site in its code has seen too many
   types (fuse_stopped). */
DEFINEFN int
psyco_gen_inline_next(PsycoObject *po, vinfo_t *vgen, vinfo_t **out)
{
    if (PsycoInlineGen_Check(vgen)) {
        long place = PsycoInlineGen_Place(vgen);
        if (place >= 0 && vgen->array->items[iINLGEN_RESULT] != NULL) {
            *out = vgen->array->items[iINLGEN_RESULT];
            vgen->array->items[iINLGEN_RESULT] = NULL;
            return 1;
        }
        if (place == INLGEN_ENDED)
            return 2;
        psyco_assert(place >= 0);
        if (inlgen_fixed(vgen, iINLGEN_ESCAPES))
            return 0;
        return gen_inline_resume(po, vgen);
    }
    if (!PsycoGenexpr_Check(vgen))
        return 0;
    /* a generator of the machine frame's own code, a recursive one's,
       is compiled in once */
    return gen_inline_try(po, vgen, 1);
}

/* The yield of the generator compiled into its consumer's loop, whose
   frame is being compiled: the frame goes into the loop's generator,
   paused after the yield, and the consumer's frame is back, its FOR_ITER
   to restart with 'value' kept in the generator (iINLGEN_RESULT, while it
   is paused), or with none for a generator
   paused at a yield from of what isn't compiled in
   (psyco_gen_inline_escape). Returns the consumer's PsycoObject. */
DEFINEFN PsycoObject *
psyco_gen_inline_yield(PsycoObject *po, vinfo_t *value)
{
    vinfo_t *parent = LOC_INLINING, *vgen;
    int n = po->vlocals.count, k, up = po->pr.inline_depth - 1;
    long place = po->pr.inlgen_place;
    /* under the value sent, which the instruction after the yield takes */
    long depth = po->pr.stack_level - 1;
    vinfo_array_t *words;
    words = array_new(n);
    LOC_INLINING = NULL;
    for (k = 0; k < n; k++) {
        words->items[k] = po->vlocals.items[k];
        po->vlocals.items[k] = NULL;
    }
    po = psyco_restore_inline_po(po, &parent->array, up, NULL);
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
    if (value != NULL && psyco_gen_inline_by_loop(po))
        vgen->array->items[iINLGEN_RESULT] = value;
    return po;
}

/* The generator 'vgen' just paused at a yield from of something not
   compiled into the loop, or at a yield from of a generator that did, as
   at the yield after: its next step makes it real there and steps the
   real one (psyco_gen_inline_next) */
DEFINEFN void
psyco_gen_inline_escape(PsycoObject *po, vinfo_t *vgen)
{
    inlgen_set_fixed(po, vgen, iINLGEN_ESCAPES, 1);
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

/* The paused generator 'vgen' made compact where it is paused
   (generators.h:le_gen_pause_inlined); false with an exception */
static bool
inlgen_pause(PsycoObject *po, vinfo_t *vgen)
{
    PyCodeObject *co = inlgen_code(vgen);
    le_code_t c = le_code(co);
    long place = PsycoInlineGen_Place(vgen);
    int nplus = le_code_nlocalsplus(co), k, at, n, depth;
    int locals = INDEX_LOC_LOCALS_PLUS;
    int stack = locals + nplus + GENEXPR_SLOTS;
    vinfo_t *vfunc = vgen->array->items[iINLGEN_FUNC], *vblock, **words;
    PyFunctionObject *func = NULL;
    le_gen_pause_t *p;
    le_layout_t *layout;
    vinfo_array_t *args;
    psyco_assert(place >= 0);
    depth = (int)inlgen_fixed(vgen, iINLGEN_DEPTH);
    n = nplus + depth;
    /* paused at its YIELD_VALUE, or at its YIELD_FROM, where ceval runs
       that again */
    for (at = 0; le_instr(c, at).next != place;) at = le_instr(c, at).next;
    if (le_instr(c, (int)place).op == YIELD_FROM)
        at = (int)place;
    if (is_compiletime(vfunc->source))
        func = (PyFunctionObject *)CompileTime_Get(vfunc->source)->value;
    words = PyMem_Malloc((n + 1) * sizeof(vinfo_t *));
    if (words == NULL)
        OUT_OF_MEMORY();
    for (k = 0; k < n; k++) {
        vinfo_t *w =
            vgen->array
                ->items[iINLGEN_WORDS +
                        inlgen_slot(
                            vgen, k < nplus ? locals + k : stack + k - nplus)];
        /* what it sends into at a yield from, compact too where it can be */
        if (w != NULL && PsycoInlineGen_Check(w) && !inlgen_pause(po, w))
            goto error;
        if (w != NULL && PsycoGenexpr_Check(w) &&
            psyco_gen_make_compact(po, w) < 0)
            goto error;
        words[k] = w;
    }
    p = psyco_gen_pause_inlined(po, co, func, at, depth, words);
    if (p == NULL)
        goto error;
    args = array_new(n);
    for (k = 0; k < n; k++)
        if (p->kinds[k] == LE_GEN_PAUSE_GEN)
            args->items[k] = words[k]->array->items[iCOMPACT_BLOCK];
        else if (p->kinds[k] != LE_GEN_PAUSE_NULL)
            args->items[k] = words[k];
    PyMem_Free(words);
    /* releasing what its frame held before may run Python */
    vblock = psyco_generic_call(po, le_gen_pause_inlined,
                                CfReturnTypePtr | CfPyErrIfNull, "lvi",
                                (long)p, vfunc, args);
    array_release(args);
    if (vblock == NULL)
        return false;
    layout = le_gen_layout(co);
    if (layout == NULL)
        OUT_OF_MEMORY();
    /* one its caller shares: the caller's word takes the block too */
    if (psyco_gen_word(vgen) != NULL &&
        !gen_word_put(po, psyco_gen_word(vgen), vblock)) {
        vinfo_decref(vblock, po);
        return false;
    }
    /* what is known of it goes, its words with it */
    PsycoCompact_Become(po, vgen, vblock, layout);
    vinfo_array_grow(vgen, iGENCOMPACT_CODE + 1);
    vgen->array->items[iGENCOMPACT_CODE] =
        vinfo_new(CompileTime_New((long)co));
    return true;

error:
    PyMem_Free(words);
    return false;
}

DEFINEFN bool
psyco_gen_inline_compact(PsycoObject *po, vinfo_t *vgen)
{
    return inlgen_pause(po, vgen);
}

DEFINEFN bool
psyco_gen_inline_compute(PsycoObject *po, vinfo_t *vgen)
{
    /* paused: running or ended, no instruction makes it real
       (pycompiler.c:psyco_frame_by_record) */
    return inlgen_pause(po, vgen) && compute_vinfo(vgen, po);
}

/* the generator compiled into the loop of the frame being compiled, whose
   own frame has just been left by a return or an exception, has ended */
DEFINEFN void
psyco_gen_inline_ended(PsycoObject *po, vinfo_t *result)
{
    vinfo_t *vgen = psyco_gen_inline_stepped(po);
    psyco_assert(PsycoInlineGen_Check(vgen));
    PsycoInlineGen_SetPlace(po, vgen, INLGEN_ENDED);
    /* one its caller shares: the caller learns it has ended (a store to
       a word known to be there, which can't fail) */
    if (psyco_gen_word(vgen) != NULL)
        (void)gen_word_end(po, psyco_gen_word(vgen));
    /* a yield from's value; a for loop drops it at once */
    if (result != NULL && !psyco_gen_inline_by_loop(po)) {
        vinfo_incref(result);
        vinfo_xdecref(vgen->array->items[iINLGEN_RESULT], po);
        vgen->array->items[iINLGEN_RESULT] = result;
    }
}

/* A yield from's SEND, with None to send, in a generator body
   compiled into its consumer's loop: what it sends into, 'vgen', is
   compiled into that loop too where it can be (gen_inlinable),
   each step entering its frame from the yield from's, as
   psyco_gen_inline_next for a for loop; its yield pauses every frame out
   to the loop (pycompiler.c). 2 once it has returned, its value in
   '*out'; -1 with EInline raised, or with an exception; 0 where it isn't,
   to send as usual. */
DEFINEFN int
psyco_gen_inline_send(PsycoObject *po, vinfo_t *vgen, vinfo_t **out)
{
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
    return gen_inline_try(po, vgen, 0);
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
    INIT_SVIRTUAL(virtual_anext, compute_anext, direct_compute_anext,
                  1 << iANEXT_GEN, 1, NW_FORCE);
}
