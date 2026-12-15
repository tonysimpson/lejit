/*
 * Virtual function objects created by MAKE_FUNCTION, and the function tp_call
 * meta. The callee is promoted to a constant (with a megamorphic cut-off) and
 * the call goes to psyfunc.c:psyco_call_pyfunc, which may inline it. A call to
 * a function that is still virtual reads its code, globals and defaults
 * directly and never materialises it. A generator called from here may stay
 * a pending generator (PsycoGenexpr_New) until a consumer fuses it or it
 * escapes. A promoted function's code and defaults are checked at run
 * time (compiled_code, compiled_defaults).
 * A nested function (a closure, a lambda, a def inside a function) only
 * known at run time is not promoted, only its code
 * (psyfunc.c:psyco_call_closure).
 */
#include "pfuncobject.h"
#include "ptypeobject.h"
#include "../generators.h"
#include "../psyfunc.h"
#include "pclassobject.h"
#include "pabstract.h"
#include "pdictobject.h"
#include "ptupleobject.h"
#include "../segments.h"
#include "../Python/frames.h"
#include "../initialize.h"

/***************************************************************/
/***   Virtual functions                                     ***/

static source_virtual_t psyco_computed_function;

/* a field of a function MAKE_FUNCTION has just made, stored as ceval
   stores it, without the setters' checks and function watcher events:
   0 the closure, 1 the annotations, 2 the keyword defaults, 3 the defaults */
static void
cimpl_func_set(PyObject *f, long which, PyObject *value)
{
    PyFunctionObject *func = (PyFunctionObject *)f;
    Py_INCREF(value);
    switch (which) {
        case 0:
            Py_XSETREF(func->func_closure, value);
            break;
        case 1:
            Py_XSETREF(func->func_annotations, value);
            break;
        case 2:
            Py_XSETREF(func->func_kwdefaults, value);
            break;
        default:
            Py_XSETREF(func->func_defaults, value);
            break;
    }
}

#if LE_HAS_FUNCTION_ANNOTATE
/* f.__annotate__ set as ceval sets it: the annotate function's qualified
   name is then f's with ".__annotate__" */
static int
cimpl_func_set_annotate(PyObject *f, PyObject *annotate)
{
    PyFunctionObject *func = (PyFunctionObject *)f;
    PyObject *qualname;
    Py_INCREF(annotate);
    Py_XSETREF(func->func_annotate, annotate);
    if (!PyFunction_Check(annotate))
        return 0;
    qualname = PyUnicode_FromFormat("%U.__annotate__", func->func_qualname);
    if (qualname == NULL)
        return -1;
    Py_SETREF(((PyFunctionObject *)annotate)->func_qualname, qualname);
    return 0;
}
#endif

static bool
compute_function(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *newobj;
    vinfo_t *code;
    vinfo_t *globals;
    vinfo_t *qualname;
    vinfo_t *other;

    code = vinfo_getitem(v, iFUNC_CODE);
    if (code == NULL)
        return false;

    globals = vinfo_getitem(v, iFUNC_GLOBALS);
    if (globals == NULL)
        return false;

    qualname = vinfo_getitem(v, iFUNC_QUALNAME);
    if (qualname == NULL)
        return false;

    newobj = psyco_generic_call(po, PyFunction_NewWithQualName,
                                CfCommonNewRefPyObject, "vvv", code, globals,
                                qualname);
    if (newobj == NULL)
        return false;

    /* the optional fields, each a new reference cimpl_func_set takes */
#define SET_FIELD(def, which)                                             \
    do {                                                                  \
        other = vinfo_getitem(v, FIELD_INDEX(def));                       \
        if (other != NULL && !psyco_known_NULL(other)) {                  \
            if (psyco_generic_call(po, cimpl_func_set,                    \
                                   CfNoReturnValue | CfNoPython, "vlv",   \
                                   newobj, (long)(which), other) == NULL) \
                return false;                                             \
        }                                                                 \
    } while (0)

    SET_FIELD(FUNC_closure, 0);
    SET_FIELD(FUNC_annotations, 1);
    SET_FIELD(FUNC_kwdefaults, 2);
    SET_FIELD(FUNC_defaults, 3);
#undef SET_FIELD

    /* move the resulting non-virtual Python object back into 'v'. Its
       code, globals and qualified name stay known; the other fields are
       forgotten, as SET_FUNCTION_ATTRIBUTE run by ceval after a hand-off
       made here, or a setter, can still change them. */
    vinfo_move(po, v, newobj);
    {
        const int changing[4] = {iFUNC_CLOSURE, iFUNC_ANNOTATIONS,
                                 iFUNC_KWDEFAULTS, iFUNC_DEFAULTS};
        int i;
        for (i = 0; i < 4; i++)
            if (changing[i] < v->array->count) {
                vinfo_xdecref(v->array->items[changing[i]], po);
                v->array->items[changing[i]] = NULL;
            }
    }
    return true;
}

DEFINEFN
bool
PsycoFunction_IsVirtual(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_function);
}

DEFINEFN
vinfo_t *
PsycoFunction_NewWithQualName(PsycoObject *po, vinfo_t *codeobj,
                              vinfo_t *globals, vinfo_t *qualname)
{
    vinfo_t *r = vinfo_new(VirtualTime_New(&psyco_computed_function));
    r->array = array_new(FUNC_TOTAL);
    r->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)(&PyFunction_Type)));

    vinfo_incref(codeobj);
    r->array->items[iFUNC_CODE] = codeobj;

    vinfo_incref(globals);
    r->array->items[iFUNC_GLOBALS] = globals;

    vinfo_incref(qualname);
    r->array->items[iFUNC_QUALNAME] = qualname;

    r->array->items[iFUNC_CLOSURE] = psyco_vi_Zero();
    r->array->items[iFUNC_ANNOTATIONS] = psyco_vi_Zero();
    r->array->items[iFUNC_KWDEFAULTS] = psyco_vi_Zero();
    r->array->items[iFUNC_DEFAULTS] = psyco_vi_Zero();
    return r;
}

DEFINEFN
bool
PsycoFunction_SetField(PsycoObject *po, vinfo_t *func, int which,
                       vinfo_t *value)
{
    vinfo_t **field;
#if LE_HAS_FUNCTION_ANNOTATE
    if (which == 4)
        return psyco_generic_call(po, cimpl_func_set_annotate,
                                  CfCommonIntZeroOk | CfNoPython, "vv", func,
                                  value) != NULL;
#endif
    if (!is_virtualtime(func->source) ||
        VirtualTime_Get(func->source) != &psyco_computed_function)
        return psyco_generic_call(po, cimpl_func_set,
                                  CfNoReturnValue | CfNoPython, "vlv", func,
                                  (long)which, value) != NULL;
    /* fit to cross calls, as the function's other fields are */
    if (!psyco_forking(po, value->array))
        return false;
    field = &func->array->items[which == 0   ? iFUNC_CLOSURE
                                : which == 1 ? iFUNC_ANNOTATIONS
                                : which == 2 ? iFUNC_KWDEFAULTS
                                             : iFUNC_DEFAULTS];
    vinfo_incref(value);
    vinfo_decref(*field, po);
    *field = value;
    return true;
}

static source_virtual_t psyco_pending_genexpr;

DEFINEFN PyObject *
le_call_with_params(PyObject *func, PyObject *params)
{
    PyCodeObject *co = (PyCodeObject *)((PyFunctionObject *)func)->func_code;
    Py_ssize_t i, n = co->co_argcount, total = n + co->co_kwonlyargcount;
    PyObject *extra =
        (co->co_flags & CO_VARARGS) ? PyTuple_GET_ITEM(params, total) : NULL;
    Py_ssize_t nextra = extra == NULL ? 0 : PyTuple_GET_SIZE(extra);
    PyObject *args = PyTuple_New(n + nextra), *kw = NULL, *result = NULL;
    if (args == NULL)
        return NULL;
    for (i = 0; i < n + nextra; i++) {
        PyObject *x = i < n ? PyTuple_GET_ITEM(params, i)
                            : PyTuple_GET_ITEM(extra, i - n);
        Py_INCREF(x);
        PyTuple_SET_ITEM(args, i, x);
    }
    if (total > n || (co->co_flags & CO_VARKEYWORDS)) {
        kw = PyDict_New();
        if (kw == NULL)
            goto done;
        for (i = n; i < total; i++)
            if (PyDict_SetItem(kw, le_code_local_name(co, (int)i),
                               PyTuple_GET_ITEM(params, i)) < 0)
                goto done;
        if ((co->co_flags & CO_VARKEYWORDS) &&
            PyDict_Update(
                kw, PyTuple_GET_ITEM(params, total + (extra != NULL))) < 0)
            goto done;
    }
    result = le_function_tp_call()(func, args, kw);
done:
    Py_DECREF(args);
    Py_XDECREF(kw);
    return result;
}

DEFINEFN vinfo_t *
psyco_gen_new_real(PsycoObject *po, vinfo_t *vfunc, vinfo_t *vparams,
                   vinfo_t *viter)
{
    int i, n = PsycoTuple_Load(vparams);
    vinfo_array_t *array;
    vinfo_t *g;
    if (n < 0) {
        /* a tuple known only at run time */
        if (!compute_vinfo(vparams, po))
            return NULL;
        return viter != NULL ? psyco_generic_call(po, le_gen_new_real_tuple,
                                                  CfCommonNewRefPyObject,
                                                  "vvv", vfunc, vparams, viter)
                             : psyco_generic_call(po, le_gen_new_real_tuple,
                                                  CfCommonNewRefPyObject,
                                                  "vvl", vfunc, vparams, 0L);
    }
    array = array_new(n);
    for (i = 0; i < n; i++) {
        array->items[i] = PsycoTuple_GET_ITEM(vparams, i);
        vinfo_incref(array->items[i]);
    }
    g = viter != NULL
            ? psyco_generic_call(po, le_gen_new_real, CfCommonNewRefPyObject,
                                 "vilv", vfunc, array, (long)n, viter)
            : psyco_generic_call(po, le_gen_new_real, CfCommonNewRefPyObject,
                                 "vill", vfunc, array, (long)n, 0L);
    array_delete(array, po);
    return g;
}

static bool
compute_genexpr(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *f, *a, *g;
    int i;
    /* one its caller shares goes compact through its word first, then
       real from the block, the object both frames hold */
    if (psyco_gen_word(v) != NULL) {
        int r = psyco_gen_make_compact(po, v);
        if (r < 0)
            return false;
        if (r > 0)
            return compute_vinfo(v, po);
    }
    f = vinfo_getitem(v, iGENEXPR_FUNC);
    a = vinfo_getitem(v, iGENEXPR_ARGS);
    if (f == NULL || a == NULL)
        return false;
    /* LeJIT makes the generator, the call only where it can't */
    g = psyco_gen_new_real(po, f, a, v->array->items[iGENEXPR_ITER]);
    if (g == NULL)
        return false;
    /* the call's function and arguments, which the generator's frame now
       holds, go as CPython's call drops them: kept, they would outlive a
       generator closed or cleared before its end */
    for (i = iGENEXPR_FUNC; i <= iGENEXPR_ITER; i++) {
        if (i == iGENEXPR_CODE || i == iGENEXPR_UNTESTED)
            continue;
        vinfo_xdecref(v->array->items[i], po);
        v->array->items[i] = NULL;
    }
    vinfo_move(po, v, g);
    return true;
}

DEFINEFN
vinfo_t *
PsycoGenexpr_New(vinfo_t *vfunc, vinfo_t *params, vinfo_t *vglobals,
                 PyCodeObject *co, bool untested, vinfo_t *viter)
{
    vinfo_t *r = vinfo_new(VirtualTime_New(&psyco_pending_genexpr));
    r->array = array_new(iGENEXPR_WORD + 1);
    r->array->items[iOB_TYPE] = vinfo_new(CompileTime_New(
        (long)((co->co_flags & CO_ASYNC_GENERATOR) ? &PyAsyncGen_Type
               : (co->co_flags & CO_COROUTINE)     ? &PyCoro_Type
                                                   : &PyGen_Type)));
    vinfo_incref(vfunc);
    r->array->items[iGENEXPR_FUNC] = vfunc;
    vinfo_incref(params);
    r->array->items[iGENEXPR_ARGS] = params;
    vinfo_incref(vglobals);
    r->array->items[iGENEXPR_GLOBALS] = vglobals;
    Py_INCREF(co);
    r->array->items[iGENEXPR_CODE] = vinfo_new(
        CompileTime_NewSk(sk_new((long)co, SkFlagPyObj | SkFlagFixed)));
    r->array->items[iGENEXPR_UNTESTED] =
        vinfo_new(CompileTime_NewSk(sk_new(untested, SkFlagFixed)));
    if (viter != NULL)
        vinfo_incref(viter);
    r->array->items[iGENEXPR_ITER] = viter;
    return r;
}

DEFINEFN
bool
PsycoGenexpr_Check(vinfo_t *v)
{
    return is_virtualtime(v->source) &&
           VirtualTime_Get(v->source) == &psyco_pending_genexpr;
}

DEFINEFN bool
PsycoGenexpr_RunsAsCall(vinfo_t *v)
{
    vinfo_t *u = v->array->items[iGENEXPR_UNTESTED];
    return is_compiletime(u->source) &&
           CompileTime_Get(u->source)->value == GENEXPR_RUNS_AS_CALL;
}

static source_virtual_t psyco_inline_gen;

static bool
compute_inline_gen(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *f, *g;
    if (PsycoInlineGen_Place(v) != INLGEN_ENDED)
        return psyco_gen_inline_compute(po, v);
    /* ended: a generator of its function that has finished, as nothing
       of it is left to run */
    f = v->array->items[iINLGEN_FUNC];
    if (!compute_vinfo(f, po))
        return false;
    g = psyco_generic_call(po, le_gen_new_finished, CfCommonNewRefPyObject,
                           "v", f);
    if (g == NULL)
        return false;
    vinfo_move(po, v, g);
    return true;
}

/* The run-time forms of a generator compiled into its loop, read from a
   record (Python/frames.c:le_handoff_returned): ended, a finished
   generator of its function; paused, a real generator paused at its yield,
   its frame built from its words and in ceval's hands from then on
   (Python/frames.c:le_gen_paused_new). Running, its frame is a level of
   the record, from which the hand-off makes it. None is built for a frame
   read's view (le_direct_reader): a read that needs it hands the frame
   over. */
static PyObject *
direct_compute_inline_gen(vinfo_t *v, char *data)
{
    long place = PsycoInlineGen_Place(v);
    PyCodeObject *co;
    PyObject *func, *g, **values;
    vinfo_t *x;
    int nplus, depth, k, n, item;
    if (le_direct_reader != NULL || place == INLGEN_RUNNING ||
        (psyco_gen_word(v) != NULL && !le_gen_words_giving))
        return NULL;
    func = direct_xobj_vinfo(v->array->items[iINLGEN_FUNC], data);
    if (func == NULL)
        return NULL;
    if (place == INLGEN_ENDED) {
        g = le_gen_new_finished(func);
        Py_DECREF(func);
        return g;
    }
    co = (PyCodeObject *)CompileTime_Get(v->array->items[iINLGEN_CODE]->source)
             ->value;
    nplus = le_code_nlocalsplus(co);
    depth = psyco_gen_inline_depth(v);
    n = nplus + depth;
    values = PyMem_Malloc((n + 1) * sizeof(PyObject *));
    if (values == NULL) {
        Py_DECREF(func);
        return PyErr_NoMemory();
    }
    for (k = 0; k < n; k++) {
        item = INDEX_LOC_LOCALS_PLUS +
               (k < nplus ? k : nplus + GENEXPR_SLOTS + k - nplus);
        values[k] = NULL;
        /* an unbound local is NULL; a value that can't be built leaves
           the generator compiled */
        if ((x = psyco_gen_inline_frame_item(v, item)) != NULL &&
            (values[k] = direct_xobj_vinfo(x, data)) == NULL &&
            (PyErr_Occurred() || is_virtualtime(x->source))) {
            while (k--) Py_XDECREF(values[k]);
            PyMem_Free(values);
            Py_DECREF(func);
            return NULL;
        }
    }
    g = le_gen_paused_new((PyFunctionObject *)func, (int)place, values, depth);
    PyMem_Free(values);
    Py_DECREF(func);
    return g;
}

/* a pending generator's run-time form: the generator its call makes */
static PyObject *
direct_compute_genexpr(vinfo_t *v, char *data)
{
    PyObject *f, *a, *it = NULL, *g = NULL;
    if (le_direct_reader != NULL || PsycoGenexpr_RunsAsCall(v) ||
        (psyco_gen_word(v) != NULL && !le_gen_words_giving))
        return NULL;
    f = direct_xobj_vinfo(v->array->items[iGENEXPR_FUNC], data);
    if (f == NULL)
        return NULL;
    a = direct_xobj_vinfo(v->array->items[iGENEXPR_ARGS], data);
    if (a != NULL && v->array->items[iGENEXPR_ITER] != NULL)
        it = direct_xobj_vinfo(v->array->items[iGENEXPR_ITER], data);
    if (a != NULL && (it != NULL || v->array->items[iGENEXPR_ITER] == NULL))
        g = le_gen_new_real_tuple(f, a, it);
    Py_DECREF(f);
    Py_XDECREF(a);
    Py_XDECREF(it);
    return g;
}

DEFINEFN void
PsycoInlineGen_Ended(PsycoObject *po, vinfo_t *v)
{
    PsycoInlineGen_FromPending(po, v, 0);
    PsycoInlineGen_SetPlace(po, v, INLGEN_ENDED);
}

DEFINEFN void
PsycoInlineGen_FromPending(PsycoObject *po, vinfo_t *v, int nwords)
{
    vinfo_array_t *old = v->array;
    /* and one more (psyfunc.c:inlgen_slot) */
    v->array = array_new(iINLGEN_WORDS + nwords + 1);
    v->array->items[iOB_TYPE] = old->items[iOB_TYPE];
    v->array->items[iINLGEN_CODE] = old->items[iGENEXPR_CODE];
    v->array->items[iINLGEN_PLACE] =
        vinfo_new(CompileTime_NewSk(sk_new(INLGEN_RUNNING, SkFlagFixed)));
    v->array->items[iINLGEN_FUNC] = old->items[iGENEXPR_FUNC];
    v->array->items[iINLGEN_DEPTH] = psyco_vi_Zero();
    v->array->items[iINLGEN_ESCAPES] =
        vinfo_new(CompileTime_NewSk(sk_new(0, SkFlagFixed)));
    if (old->count > iGENEXPR_WORD) {
        v->array->items[iINLGEN_WORD] = old->items[iGENEXPR_WORD];
        old->items[iGENEXPR_WORD] = NULL;
    }
    vinfo_xdecref(old->items[iGENEXPR_ARGS], po);
    vinfo_xdecref(old->items[iGENEXPR_GLOBALS], po);
    vinfo_xdecref(old->items[iGENEXPR_ITER], po);
    array_release(old);
    v->source = VirtualTime_New(&psyco_inline_gen);
}

DEFINEFN bool
PsycoInlineGen_Check(vinfo_t *v)
{
    return is_virtualtime(v->source) &&
           VirtualTime_Get(v->source) == &psyco_inline_gen;
}

DEFINEFN long
PsycoInlineGen_Place(vinfo_t *v)
{
    return CompileTime_Get(v->array->items[iINLGEN_PLACE]->source)->value;
}

DEFINEFN void
PsycoInlineGen_SetPlace(PsycoObject *po, vinfo_t *v, long place)
{
    vinfo_decref(v->array->items[iINLGEN_PLACE], po);
    v->array->items[iINLGEN_PLACE] =
        vinfo_new(CompileTime_NewSk(sk_new(place, SkFlagFixed)));
}

/***************************************************************/
/*** function objects meta-implementation                    ***/

/* The defaults a call to 'f' is compiled with: those LeJIT first saw on f,
   recorded while code relies on them (psyco_record), never changed, so a
   respawn's replay decides as the original compile did and a guard
   comparing f's func_defaults with them can't be fooled by a new tuple at
   a reused address. Py_None stands for NULL. f is held by the code that
   promoted it, so its address isn't reused under the record either. */
static PyObject *
compiled_defaults(PyObject *f)
{
    static le_addrmap_t seen; /* function address -> defaults */
    PyObject **d = psyco_record(&seen, f);
    if (*d == NULL) {
        *d = PyFunction_GET_DEFAULTS(f);
        if (*d == NULL)
            *d = Py_None;
        Py_INCREF(*d);
    }
    return *d == Py_None ? NULL : *d;
}

/* The same for f's code: a call compiled for one code
   object checks that f still has it. */
static PyCodeObject *
compiled_code(PyObject *f)
{
    static le_addrmap_t seen; /* function address -> code */
    PyObject **c = psyco_record(&seen, f);
    if (*c == NULL) {
        *c = PyFunction_GET_CODE(f);
        Py_INCREF(*c);
    }
    return (PyCodeObject *)*c;
}

/* The keyword-only defaults a call to 'f' is compiled with, recorded as
   compiled_defaults records the defaults: Py_None where f had none, or
   where they can't be kept known (a key that isn't an exact str, or no
   tag to watch them by); else (dict, tag address, tag, copy). The dict is
   f's own, which can change in place, so a guard compares f's
   func_kwdefaults with it and the tag at the address with the one
   recorded; the copy, whose values the call binds, never changes. Where
   dicts have no tag, LeJIT's watcher counts the dict's changes. */
static PyObject *
compiled_kwdefaults(PyObject *f)
{
    static le_addrmap_t seen; /* function address -> record */
    PyObject **r = psyco_record(&seen, f);
    if (*r == NULL) {
        PyObject *d = PyFunction_GET_KW_DEFAULTS(f), *key, *value, *copy;
        Py_ssize_t pos = 0;
        uint64_t *tag;
        *r = Py_None;
        Py_INCREF(Py_None);
        if (d == NULL || !PyDict_CheckExact(d))
            return NULL;
        while (PyDict_Next(d, &pos, &key, &value))
            if (!PyUnicode_CheckExact(key))
                return NULL;
#if LE_HAS_DICT_VERSION_TAG
        tag = (uint64_t *)&((PyDictObject *)d)->ma_version_tag;
#else
        tag = le_dict_counter((PyDictObject *)d);
        if (tag == NULL)
            return NULL;
#endif
        copy = PyDict_Copy(d);
        if (copy == NULL) {
            PyErr_Clear();
            return NULL;
        }
        Py_SETREF(*r, Py_BuildValue("(ONKN)", d, PyLong_FromVoidPtr(tag),
                                    (unsigned long long)*tag, copy));
        if (*r == NULL) {
            PyErr_Clear();
            *r = Py_None;
            Py_INCREF(Py_None);
        }
    }
    return *r == Py_None ? NULL : *r;
}

/* the call names every keyword-only parameter, so their defaults aren't
   read */
static bool
names_every_kwonly(PyCodeObject *co, PyObject *kwnames)
{
    int i, j;
    for (i = co->co_argcount; i < co->co_argcount + co->co_kwonlyargcount;
         i++) {
        PyObject *name = le_code_local_name(co, i);
        bool found = false;
        for (j = 0; kwnames != NULL && j < PyTuple_GET_SIZE(kwnames) && !found;
             j++) {
            PyObject *k = PyTuple_GET_ITEM(kwnames, j);
            found = k == name || PyUnicode_Compare(k, name) == 0;
        }
        if (!found)
            return false;
    }
    return true;
}

/* emits 'the word at 'address' != expected' and says if it is true at run
   time */
static int
word_changed(PsycoObject *po, void *address, uint64_t expected)
{
    vinfo_t *va = vinfo_new(CompileTime_New((long)address));
    vinfo_t *vnow =
        psyco_get_field_offset(po, va, FMUT(DEF_ARRAY(long, 0)), 0);
    vinfo_t *vexp;
    condition_code_t cc;
    vinfo_decref(va, po);
    if (vnow == NULL)
        return -1;
    vexp = vinfo_new(CompileTime_New((long)expected));
    cc = integer_cmp(po, vnow, vexp, Py_NE);
    vinfo_decref(vexp, po);
    vinfo_decref(vnow, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}

/* emits 'f's field != expected' and says if it is true at run time */
static int
field_changed(PsycoObject *po, PyObject *f, defield_t df, PyObject *expected)
{
    vinfo_t *vf = vinfo_new(CompileTime_New((long)f));
    vinfo_t *vnow = psyco_get_field(po, vf, df);
    vinfo_t *vexp;
    condition_code_t cc;
    vinfo_decref(vf, po);
    if (vnow == NULL)
        return -1;
    vexp = vinfo_new(CompileTime_New((long)expected));
    cc = integer_cmp(po, vnow, vexp, Py_NE);
    vinfo_decref(vexp, po);
    vinfo_decref(vnow, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}

#define FUNC_code_now FMUT(FUNC_code)
#define FUNC_defaults_now FMUT(FUNC_defaults)
#define FUNC_kwdefaults_now FMUT(FUNC_kwdefaults)
/* a code object's flags, which never change */
#define CODE_flags DEF_FIELD(PyCodeObject, co_flags, OB_type)

#ifdef Py_TPFLAGS_HAVE_VECTORCALL
DEFINEVAR vectorcallfunc le_usual_vectorcall;
/* CPython calls a function through its vectorcall function, which C code
   may have replaced: emits 'func's is not the usual one' and says if it
   is true at run time */
#define FUNC_vectorcall_now \
    FMUT(DEF_FIELD(PyFunctionObject, vectorcall, NO_PREV_FIELD))
static int
vectorcall_replaced(PsycoObject *po, vinfo_t *func)
{
    vinfo_t *vnow = psyco_get_field(po, func, FUNC_vectorcall_now);
    vinfo_t *vusual;
    condition_code_t cc;
    if (vnow == NULL)
        return -1;
    vusual = vinfo_new(CompileTime_New((long)le_usual_vectorcall));
    cc = integer_cmp(po, vnow, vusual, Py_NE);
    vinfo_decref(vusual, po);
    vinfo_decref(vnow, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}
#endif

/* The real call of the Python function 'vfunc' with the arguments 'arg'
   and 'kw' (NULL, a known NULL, pending keywords or a dict), through
   vectorcall as ceval makes it where the arguments are known one by one,
   else through its tp_call. The function runs Python code, which tests
   eval_breaker itself: the call leaves no test after it to do
   (pycompiler.c:breaker_after_call), as tp_call doesn't. With
   'as_direct', it stands for a call CPython makes with no C stack, and is
   made by segments.c:le_call_as_direct. */
DEFINEFN
vinfo_t *
PsycoFunction_RealCall(PsycoObject *po, vinfo_t *vfunc, vinfo_t *arg,
                       vinfo_t *kw, bool as_direct)
{
    PyObject *kwnames = NULL;
    vinfo_t **kwvalues = NULL;
    vinfo_t *r = NULL;
    char blocking = po->blocking_call;
    int n = is_virtualtime(arg->source) ? PsycoTuple_Load(arg) : -1;
    bool keywords = kw != NULL && !psyco_known_NULL(kw);
#if !LE_STACK_SEGMENTS
    as_direct = false; /* CPython's calls take C stack too */
#endif
    if (keywords)
        kwnames = PsycoDict_PendingNames(kw, &kwvalues);
    if (n >= 0 && (!keywords || kwnames != NULL)) {
#if LE_STACK_SEGMENTS
        if (as_direct)
            r = psyco_vectorcall_as_direct(
                po, vfunc, &PsycoTuple_GET_ITEM(arg, 0), n, kwnames, kwvalues);
        else
#endif
            r = psyco_vectorcall(po, vfunc, NULL, &PsycoTuple_GET_ITEM(arg, 0),
                                 n, kwnames, kwvalues);
        if (r == NULL && PycException_Occurred(po))
            return NULL;
    }
#if LE_STACK_SEGMENTS
    if (r == NULL && as_direct && keywords)
        r = psyco_generic_call(po, le_call_as_direct, CfCommonNewRefPyObject,
                               "lvvv", (long)le_function_tp_call(), vfunc, arg,
                               kw);
    else if (r == NULL && as_direct)
        r = psyco_generic_call(po, le_call_as_direct, CfCommonNewRefPyObject,
                               "lvvl", (long)le_function_tp_call(), vfunc, arg,
                               (long)0);
#endif
    if (r == NULL && !as_direct && keywords)
        r = psyco_generic_call(po, le_function_tp_call(),
                               CfCommonNewRefPyObject, "vvv", vfunc, arg, kw);
    else if (r == NULL && !as_direct)
        r = psyco_generic_call(po, le_function_tp_call(),
                               CfCommonNewRefPyObject, "vvl", vfunc, arg,
                               (long)0);
    po->blocking_call = blocking;
    return r;
}

DEFINEFN
vinfo_t *
pfunction_simple_call(PsycoObject *po, vinfo_t *func, PyObject *f,
                      vinfo_t *arg, vinfo_t *kw, bool allow_inline)
{
    PyObject *glob;
    PyObject *defl;
    PyCodeObject *co;
    vinfo_t *fglobals;
    vinfo_t *fdefaults;
    vinfo_t *result, *vf;
    PyObject *kwdefs = NULL;
    int tuple_size;
    bool as_direct = true;
    bool fixed;

    /* the code and the defaults are those compiled while f still has
       them; a standin's are LeJIT's own, never changed, so unguarded */
    co = compiled_code(f);
    fixed = le_standin_code(co);
#ifdef Py_TPFLAGS_HAVE_VECTORCALL
    /* as vectorcall_replaced, read when compiling the call */
    if (*(vectorcallfunc *)((char *)f + Py_TYPE(f)->tp_vectorcall_offset) !=
        le_usual_vectorcall) {
        /* CPython calls it from C too */
        as_direct = false;
        goto fallback;
    }
#endif
    switch (fixed ? 0 : field_changed(po, f, FUNC_code_now, (PyObject *)co)) {
        case 0:
            break;
        case 1:
            goto fallback;
        default:
            return NULL;
    }

    /* keyword-only defaults, unless the call names them all or reads them
       at run time (a dict's keywords): those
       recorded, while f has that dict and it is unchanged */
    if (co->co_kwonlyargcount > 0 && !psyco_dict_keywords(po, kw)) {
        vinfo_t **kwvalues;
        PyObject *kwnames =
            kw == NULL ? NULL : PsycoDict_PendingNames(kw, &kwvalues);
        PyObject *rec;
        if (!names_every_kwonly(co, kwnames) &&
            (rec = compiled_kwdefaults(f)) != NULL) {
            switch (fixed ? 0
                          : field_changed(po, f, FUNC_kwdefaults_now,
                                          PyTuple_GET_ITEM(rec, 0))) {
                case 0:
                    break;
                case 1:
                    goto fallback;
                default:
                    return NULL;
            }
            switch (fixed ? 0
                          : word_changed(
                                po, PyLong_AsVoidPtr(PyTuple_GET_ITEM(rec, 1)),
                                PyLong_AsUnsignedLongLong(
                                    PyTuple_GET_ITEM(rec, 2)))) {
                case 0:
                    break;
                case 1:
                    goto fallback;
                default:
                    return NULL;
            }
            kwdefs = PyTuple_GET_ITEM(rec, 3);
        }
    }

    /* a call that gives every positional argument by position doesn't
       use the defaults */
    defl = compiled_defaults(f);
    tuple_size = PsycoTuple_Load(arg);
    if (!fixed && (tuple_size < 0 || tuple_size < co->co_argcount))
        switch (field_changed(po, f, FUNC_defaults_now, defl)) {
            case 0:
                break;
            case 1:
                goto fallback;
            default:
                return NULL;
        }

    /* the caller's own globals are its constant, fixed in an entry's code
       (vcompiler.c:psyco_entry_globals_fix): its callees' code is for those
       globals alone */
    glob = PyFunction_GET_GLOBALS(f);
    if (is_compiletime(LOC_GLOBALS->source) &&
        CompileTime_Get(LOC_GLOBALS->source)->value == (long)glob) {
        fglobals = LOC_GLOBALS;
        vinfo_incref(fglobals);
    }
    else {
        Py_INCREF(glob);
        fglobals =
            vinfo_new(CompileTime_NewSk(sk_new((long)glob, SkFlagPyObj)));
    }
    if (defl == NULL)
        fdefaults = psyco_vi_Zero();
    else {
        Py_INCREF(defl);
        fdefaults =
            vinfo_new(CompileTime_NewSk(sk_new((long)defl, SkFlagPyObj)));
    }

    result = psyco_call_pyfunc(po, func, co, fglobals, fdefaults, arg, kw,
                               kwdefs, po->pr.auto_recursion, allow_inline);
    vinfo_decref(fdefaults, po);
    vinfo_decref(fglobals, po);
    return result;

fallback:
    Py_INCREF(f);
    vf = vinfo_new(CompileTime_NewSk(sk_new((long)f, SkFlagPyObj)));
    result = PsycoFunction_RealCall(po, vf, arg, kw, as_direct);
    vinfo_decref(vf, po);
    return result;
}

static vinfo_t *
pfunction_call(PsycoObject *po, vinfo_t *func, vinfo_t *arg, vinfo_t *kw)
{
    /* keyword arguments: pending ones (pdictobject.c) or an f(*a, **d)
       call's dict, which the binder takes; a call with them always has
       them */
    vinfo_t **kwvalues;
    bool keywords = !psyco_known_NULL(kw);
    if (keywords && PsycoDict_PendingNames(kw, &kwvalues) == NULL &&
        !psyco_dict_keywords(po, kw))
        goto fallback;

    /* a compact function, still compact: its code is its layout's */
    if (PsycoInstance_IsCompact(func)) {
        le_layout_t *l;
        switch (PsycoCompact_Check(po, func, &l)) {
            case 1:
                if (l->tp != &PyFunction_Type || l->keys == NULL)
                    goto fallback;
                return psyco_call_compact_function(
                    po, func, (PyCodeObject *)l->keys, arg, kw);
            case 0:
                break; /* made real by C code: a run-time function now */
            default:
                return NULL;
        }
    }
    if (!is_virtualtime(func->source)) {
        /* run-time or compile-time values: promote the
           function object as a whole into compile-time */
        PyObject *f;
        /* made run-time at a capped merge point: never promoted again */
        if (is_megamorphic(func->source))
            goto fallback;
        if (!is_compiletime(func->source)) {
            /* nested functions (CO_NESTED: closures, lambdas, defs inside a
               function) are new function objects on every run of the code
               that makes them, but their code is not: promoting one would
               add a specialisation per object, each keeping it alive,
               until the site went megamorphic, so it is called with its
               code promoted and its cells read at run time. Any other
               function is promoted as a whole. The flag is read at run
               time, not by promoting the code: this code would then keep
               the code alive, and through the globals its compiled code
               holds, the function. */
            PyObject *c;
            int r;
            condition_code_t cc;
            vinfo_t *now;
            vinfo_t *fcode = psyco_get_const(po, func, FUNC_code);
            if (fcode == NULL)
                return NULL;
            if (is_compiletime(fcode->source))
                cc = ((PyCodeObject *)CompileTime_Get(fcode->source)->value)
                                 ->co_flags &
                             CO_NESTED
                         ? CC_ALWAYS_TRUE
                         : CC_ALWAYS_FALSE;
            else {
                vinfo_t *flags, *nested, *mask;
                flags = psyco_get_const(po, fcode, CODE_flags);
                if (flags == NULL)
                    return NULL;
                mask = vinfo_new(CompileTime_New(CO_NESTED));
                nested = integer_and(po, flags, mask);
                vinfo_decref(mask, po);
                if (nested == NULL)
                    return NULL;
                cc = integer_non_null(po, nested);
                vinfo_decref(nested, po);
                if (cc == CC_ERROR)
                    return NULL;
            }
            if (runtime_condition_f(po, cc)) {
                r = psyco_pyobj_atcompiletime_mega(po, fcode, &c);
                if (r < 0)
                    return NULL;
                if (r == 0)
                    goto fallback;
                now = psyco_get_field(po, func, FUNC_code_now);
                if (now == NULL)
                    return NULL;
                cc = integer_cmp(po, now, fcode, Py_NE);
                vinfo_decref(now, po);
                if (cc == CC_ERROR)
                    return NULL;
                if (runtime_condition_f(po, cc))
                    goto fallback;
#ifdef Py_TPFLAGS_HAVE_VECTORCALL
                switch (vectorcall_replaced(po, func)) {
                    case 0:
                        break;
                    case 1:
                        goto fallback;
                    default:
                        return NULL;
                }
#endif
                return psyco_call_closure(po, func, (PyCodeObject *)c, arg,
                                          kw);
            }
        }
        switch (psyco_pyobj_atcompiletime_mega(po, func, &f)) {
            case 1: /* promotion ok */
                return pfunction_simple_call(po, func, f, arg, kw, true);

            case 0:            /* megamorphic site */
                goto fallback; /* XXX could do better */

            default:
                return NULL;
        }
    }
    else { /* virtual-time function objects: read the
          individual components */
        PyCodeObject *co;
        vinfo_t *fcode;
        vinfo_t *fglobals;
        vinfo_t *fdefaults;

        fcode = vinfo_getitem(func, iFUNC_CODE);
        if (fcode == NULL)
            return NULL;
        co = (PyCodeObject *)psyco_pyobj_atcompiletime(po, fcode);
        if (co == NULL)
            return NULL;

        fglobals = vinfo_getitem(func, iFUNC_GLOBALS);
        if (fglobals == NULL)
            return NULL;

        fdefaults = vinfo_getitem(func, iFUNC_DEFAULTS);
        if (fdefaults == NULL)
            return NULL;

        /* its keyword-only defaults aren't known: a call that needs them
           is the real one */
        return psyco_call_pyfunc(po, func, co, fglobals, fdefaults, arg, kw,
                                 NULL, po->pr.auto_recursion, true);
    }

fallback:
    return PsycoFunction_RealCall(po, func, arg, kw, true);
}

static vinfo_t *
pfunc_descr_get(PsycoObject *po, PyObject *func, vinfo_t *obj, PyObject *type)
{
    /* see comments of pmember_get() in pdescrobject.c. */

    /* XXX obj is never Py_None here in the current implementation,
       but could be if called by other routines than
       PsycoObject_GenericGetAttr(). */
    vinfo_t *vfunc, *result;
    Py_INCREF(func);
    vfunc = vinfo_new(CompileTime_NewSk(sk_new((long)func, SkFlagPyObj)));
    result = PsycoMethod_New(vfunc, obj);
    vinfo_decref(vfunc, po);
    return result;
}

/* a classmethod's or staticmethod's callable (lejit.c:le_layouts checks
   the layout) */
#define WRAPPED_callable \
    FMUT(DEF_FIELD(le_wrapped_callable, callable, OB_type))

/* the function a classmethod or staticmethod 'descr' holds now, a
   constant behind a run-time test that it still holds it (__init__ can
   replace it); NULL with no exception if it isn't a function, or if the
   test fails at run time */
static vinfo_t *
wrapped_function(PsycoObject *po, PyObject *descr)
{
    PyObject *func = ((le_wrapped_callable *)descr)->callable;
    vinfo_t *vd, *now, *vfunc;
    condition_code_t cc;
    if (func == NULL || !PyFunction_Check(func))
        return NULL;
    vd = vinfo_new(CompileTime_New((long)descr));
    now = psyco_get_field(po, vd, WRAPPED_callable);
    vinfo_decref(vd, po);
    if (now == NULL)
        return NULL;
    Py_INCREF(func);
    vfunc = vinfo_new(CompileTime_NewSk(sk_new((long)func, SkFlagPyObj)));
    cc = integer_cmp(po, now, vfunc, Py_NE);
    vinfo_decref(now, po);
    if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
        vinfo_decref(vfunc, po);
        return NULL;
    }
    return vfunc;
}

/* cm_descr_get with a type: a virtual bound method of the function and
   the type, which a call unpacks (3.14's method load makes none) */
static vinfo_t *
pclassmethod_descr_get(PsycoObject *po, PyObject *descr, long obj,
                       PyObject *type)
{
    vinfo_t *vfunc, *vtype, *result;
    (void)obj;
    if (type != NULL && Py_TYPE(descr) == &PyClassMethod_Type &&
        (vfunc = wrapped_function(po, descr)) != NULL) {
        Py_INCREF(type);
        vtype = vinfo_new(CompileTime_NewSk(sk_new((long)type, SkFlagPyObj)));
        result = PsycoMethod_New(vfunc, vtype);
        vinfo_decref(vtype, po);
        vinfo_decref(vfunc, po);
        return result;
    }
    if (PycException_Occurred(po))
        return NULL;
    return psyco_generic_call(po, PyClassMethod_Type.tp_descr_get,
                              CfCommonNewRefPyObject, "lll", descr, 0L, type);
}

/* sm_descr_get: the function itself */
static vinfo_t *
pstaticmethod_descr_get(PsycoObject *po, PyObject *descr, long obj,
                        PyObject *type)
{
    vinfo_t *vfunc;
    (void)obj;
    if (Py_TYPE(descr) == &PyStaticMethod_Type &&
        (vfunc = wrapped_function(po, descr)) != NULL)
        return vfunc;
    if (PycException_Occurred(po))
        return NULL;
    return psyco_generic_call(po, PyStaticMethod_Type.tp_descr_get,
                              CfCommonNewRefPyObject, "lll", descr, 0L, type);
}

static PyObject *
function_call_unshared(PyObject *f, PyObject *a, PyObject *k)
{
    return PyFunction_Type.tp_call(f, a, k);
}

/* the slot itself, or a function of its own where other types share it
   (from 3.9 a method's and a method descriptor's tp_call is the
   function's PyVectorcall_Call): psyfunc.c says a function's call cannot
   block, which a method descriptor's can */
DEFINEFN
ternaryfunc
le_function_tp_call(void)
{
    if (PyFunction_Type.tp_call == PyMethod_Type.tp_call ||
        PyFunction_Type.tp_call == PyMethodDescr_Type.tp_call)
        return function_call_unshared;
    return PyFunction_Type.tp_call;
}

INITIALIZATIONFN
void
psy_funcobject_init(void)
{
#ifdef Py_TPFLAGS_HAVE_VECTORCALL
    {
        /* not every CPython exports it by name */
        PyObject *glob = PyDict_New();
        PyCodeObject *co = PyCode_NewEmpty("", "", 0);
        PyObject *f = glob && co ? PyFunction_New((PyObject *)co, glob) : NULL;
        if (f == NULL)
            OUT_OF_MEMORY();
        le_usual_vectorcall = ((PyFunctionObject *)f)->vectorcall;
        Py_DECREF(f);
        Py_DECREF(co);
        Py_DECREF(glob);
    }
#endif
    Psyco_DefineCallMeta(&PyFunction_Type, pfunction_call);
    Psyco_DefineMeta(PyFunction_Type.tp_descr_get, pfunc_descr_get);
    Psyco_DefineMeta(PyClassMethod_Type.tp_descr_get, pclassmethod_descr_get);
    Psyco_DefineMeta(PyStaticMethod_Type.tp_descr_get,
                     pstaticmethod_descr_get);

    /* function object are mutable;
       they must be forced out of virtual-time across function calls */
    INIT_SVIRTUAL_NOCALL(psyco_computed_function, compute_function, 1);
    /* a generator has an identity: made real before any call */
    INIT_SVIRTUAL(psyco_pending_genexpr, compute_genexpr,
                  direct_compute_genexpr, 0, 1, NW_FORCE);
    psyco_pending_genexpr.direct_hands_off = true;
    /* a weight of nothing: at a merge point the nested weight's limit would
       make it real */
    INIT_SVIRTUAL(psyco_inline_gen, compute_inline_gen,
                  direct_compute_inline_gen, 0, 0, NW_FORCE);
    psyco_inline_gen.direct_hands_off = true;
}
