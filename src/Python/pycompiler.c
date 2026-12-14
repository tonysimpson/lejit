/*
 * The bytecode compiler: a compile-time copy of ceval.c's main loop. Each
 * opcode case works on a stack of vinfo_t and calls the compile-time object
 * protocol (Objects/p*.c). What differs from ceval, and where cases come from:
 *  - Restart. If an opcode needs a run-time value as a constant it raises the
 *    promotion pseudo-exception: compilation stops, a run-time switch is
 *    emitted, and the *same opcode is re-run from the start* once the value is
 *    known. So an opcode must do nothing irreversible before the last point
 *    where it can fail or promote (use TOP(), and POP() only at the end).
 *  - LOAD_GLOBAL is a constant behind a dict-version guard whose failure
 *    respawns (load_global_cached); a respawn replay takes what the site
 *    read from the log (LE_LOG_READ), so it never re-decides one.
 *  - The opcode cases are in families, in ceval.c's order
 *    (compile_opcode). Most are translated from CPython's ceval.c (the
 *    stack, locals, cells, jumps, operators, attributes and the BUILD_
 *    cases); the others are written for LeJIT. In front of the
 *    translated BINARY_ADD and INPLACE_ADD, unicode_concatenate does
 *    ceval's in-place append of a str stored back into its variable.
 *  - After an opcode's case come the merge-point checks, then the handling of
 *    pseudo-exceptions (promotion, EInline, EReturn/EBreak/EContinue, Python
 *    exceptions) with ceval-style unwinding of the block stack.
 *  - After a call that may have started tracing, a frame can leave compiled
 *    code for ceval (resume_if_tracing), with its state at that instruction.
 * The block opcodes are those of the source's opcode.h; the others are
 * values no instruction has (pycinternal.h), so both models are here:
 * 3.7's SETUP_LOOP/EXCEPT/FINALLY with BREAK_LOOP and CONTINUE_LOOP as
 * pseudo-exceptions, and 3.8's SETUP_FINALLY with BEGIN_FINALLY,
 * CALL_FINALLY and POP_FINALLY, where return, break and continue never
 * unwind a block.
 * Exceptions: catching one follows ceval (an EXCEPT_HANDLER block over six
 * stack items, cimpl_push_exc_info), and a finally block entered by an
 * exception gets the same. On 3.7 a finally block entered by a
 * pseudo-exception (EReturn, EBreak, EContinue) differs from ceval: it
 * gets a single 3-tuple, which END_FINALLY tells apart from an exception
 * type. A frame's frame object is a snapshot, made at its code's first
 * request and held after (frame_held_set); a traceback entry's has no
 * locals of its own, which are read from the frame's record while it
 * runs.
 */
#include "pycompiler.h"
#include "../codemanager.h"
#include "../dispatcher.h"
#include "../mergepoints.h"
#include "../processor.h"
#include "../psyfunc.h"
#include "pbltinmodule.h"
#include "../bytecode.h"
#include "frames.h"
#include "genreal.h"
#include "pyruntime.h"
/* le_frame_current, le_frame_set_current */
#include "../mechanisms/frames.h"
/* le_recursion_suspend and le_recursion_resume */
#include "../mechanisms/recursion.h"
#include "../pycodegen.h"
#include "../returns.h"
#include "../generators.h"

#include "../Objects/pabstract.h"
#include "../Objects/pdictobject.h"
#include "../Objects/pfuncobject.h"
#include "../Objects/plistobject.h"
#include "../Objects/psetobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/pboolobject.h"
#include "../Objects/pclassobject.h"
#include "../Objects/ptupleobject.h"
#include "../Objects/ptypeobject.h"
#include "../Objects/psliceobject.h"
#include "../Objects/pexcobject.h"
#include "../Objects/punicodeobject.h"
#include "../Objects/pstrbuild.h"
#include "../Objects/pconvert.h"
#include "../Objects/pmethodobject.h"
#include "../segments.h"

#include "pycinternal.h"
#include <ipyencoding.h>
#include "../initialize.h"

/* C API calls that some CPython versions don't export: the function where
   libpython exports it, else a copy of CPython's or a public call that
   does the same */
#if LE_HAS_DICT_MERGE_EX_LINKABLE
/* some versions declare it only in an internal header */
PyAPI_FUNC(int) _PyDict_MergeEx(PyObject *mp, PyObject *other, int override);
/* a key of b already in a raises KeyError(key), and so may b itself */
#define le_dict_merge_unique(a, b, dup) _PyDict_MergeEx(a, b, 2)
#define LE_DUP_IS_KEYERROR 1
#else
#define LE_DUP_IS_KEYERROR 0
PyAPI_FUNC(int)
    _PyDict_MergeUniq(PyObject *mp, PyObject *other, PyObject **dupkey);
/* _PyDict_MergeEx(a, b, 2): a key of b already in a raises KeyError(key),
   and sets '*dup'; a KeyError b raises is b's own */
static int
le_dict_merge_unique(PyObject *a, PyObject *b, int *dup)
{
    PyObject *dupkey = NULL, *args;
    int r = _PyDict_MergeUniq(a, b, &dupkey);
    if (r == -2) {
        *dup = 1;
        args = PyTuple_Pack(1, dupkey);
        if (args != NULL) {
            PyErr_SetObject(PyExc_KeyError, args);
            Py_DECREF(args);
        }
        Py_DECREF(dupkey);
        r = -1;
    }
    return r;
}
#endif

#if LE_HAS_LOOKUP_SPECIAL_ID
#define le_lookup_special_id _PyObject_LookupSpecial
#else
/* typeobject.c:_PyObject_LookupSpecialId and _PyObject_LookupSpecial */
static PyObject *
le_lookup_special_id(PyObject *self, _Py_Identifier *attrid)
{
    PyObject *attr = _PyUnicode_FromId(attrid), *res; /* borrowed */
    descrgetfunc f;
    if (attr == NULL)
        return NULL;
    res = _PyType_Lookup(Py_TYPE(self), attr);
    if (res != NULL) {
        if ((f = Py_TYPE(res)->tp_descr_get) == NULL)
            Py_INCREF(res);
        else
            res = f(res, self, (PyObject *)(Py_TYPE(self)));
    }
    return res;
}
#endif

/* names looked up by the run-time helpers, interned at start-up
   (psyco_pycompiler_init) */
static PyObject *s_import, *s_initializing, *s_name, *s_spec, *s_match_args,
    *s_get, *s_build_class, *s_keys, *s_all, *s_dict, *s_annotations,
    *s_displayhook;

#if LE_HAS_IMPORT_FROM_SPEC
/* moduleobject.c:_PyModuleSpec_IsInitializing: spec._initializing is
   true; an error is cleared and counts as false */
static int
le_module_spec_is_initializing(PyObject *spec)
{
    PyObject *value;
    int rc = spec == NULL ? 0 : le_lookup_attr(spec, s_initializing, &value);
    if (rc > 0) {
        rc = PyObject_IsTrue(value);
        Py_DECREF(value);
    }
    if (rc < 0) {
        PyErr_Clear();
        rc = 0;
    }
    return rc;
}
#endif

#if LE_CODESTATS
#include <dlfcn.h>
#include <execinfo.h>

/* Promotion sites (pycompiler.h). Each site is a list
   [code, instr, opcode, pflags, stub bytes, (backtrace offsets in
   lejit._core), entry kind, [values], parent, parent's value] and each value
   [description, ns, bytes, counter]; the parent is the site whose value was
   being compiled when this site was emitted, or -1, and the parent's value
   the index of that value in its [values], or -1,
   the counter being a long the promoted block increments each time it runs.
   Never reset: a site's id indexes this list for as long as its code lives. */
#define CS_PROMO_BT 8
static void *cs_promo_bt[CS_PROMO_BT];
static int cs_promo_nbt = 0;
static PyObject *cs_promo_sites = NULL;
static long *cs_promo_misses = NULL;
static PyObject *cs_promo_pending = NULL; /* the value being compiled */
static long cs_promo_t0, cs_promo_b0;
static long *cs_promo_last_counter = NULL;
DEFINEVAR int psyco_cs_promo_cur = -1;
static int cs_promo_vidx = -1; /* index of the value being compiled in its
                                  site's [values], for the copies */

DEFINEFN int
psyco_cs_promo_site(PsycoObject *po, int pflags, long stub_bytes)
{
    PyObject *bt, *rec;
    Py_ssize_t n;
    int i;
    Dl_info info;
    if (cs_promo_sites == NULL && (cs_promo_sites = PyList_New(0)) == NULL)
        OUT_OF_MEMORY();
    bt = PyTuple_New(cs_promo_nbt);
    for (i = 0; i < cs_promo_nbt; i++) {
        long off = -1;
        if (dladdr(cs_promo_bt[i], &info) && info.dli_fbase != NULL)
            off = (char *)cs_promo_bt[i] - (char *)info.dli_fbase;
        PyTuple_SET_ITEM(bt, i, PyLong_FromLong(off));
    }
    rec = Py_BuildValue("[OiiilNi[]ii]", po->pr.co, po->pr.next_instr,
                        le_op(le_code(po->pr.co), po->pr.next_instr), pflags,
                        stub_bytes, bt, psyco_stat_compile_kind,
                        psyco_cs_promo_cur, cs_promo_vidx);
    if (rec == NULL || PyList_Append(cs_promo_sites, rec) < 0)
        OUT_OF_MEMORY();
    Py_DECREF(rec);
    n = PyList_GET_SIZE(cs_promo_sites);
    cs_promo_misses = PyMem_Realloc(cs_promo_misses, n * sizeof(long));
    cs_promo_misses[n - 1] = 0;
    cs_promo_nbt = 0;
    return (int)(n - 1);
}

/* kind: 1 a PyObject*, 0 a raw word, -1 the megamorphic version */
DEFINEFN void
psyco_cs_promo_begin(int site, long key, int kind)
{
    PyObject *et, *ev, *tb, *d;
    PyErr_Fetch(&et, &ev, &tb);
    if (kind < 0)
        d = Py_BuildValue("(ss)", "MEGA", "");
    else if (kind == 0)
        d = Py_BuildValue("(sl)", "word", key);
    else {
        PyObject *o = (PyObject *)key;
        const char *detail = "";
        char buf[64];
        if (LE_TYPE_CHECK(o))
            detail = ((PyTypeObject *)o)->tp_name;
        else if (PyFunction_Check(o)) {
            PyObject *q = ((PyFunctionObject *)o)->func_qualname;
            detail = q && PyUnicode_Check(q) ? PyUnicode_AsUTF8(q) : "?";
        }
        else if (PyCode_Check(o))
            detail = PyUnicode_AsUTF8(((PyCodeObject *)o)->co_name);
        else if (PyCFunction_Check(o))
            detail = ((PyCFunctionObject *)o)->m_ml->ml_name;
        else if (PyBool_Check(o))
            detail = o == Py_True ? "True" : "False";
        else if (PyLong_CheckExact(o)) {
            snprintf(buf, sizeof(buf), "%ld", PyLong_AsLong(o));
            detail = buf;
        }
        else if (PyUnicode_CheckExact(o) && PyUnicode_GET_LENGTH(o) < 30)
            detail = PyUnicode_AsUTF8(o);
        else if (PyModule_Check(o))
            detail = PyModule_GetName(o);
        if (detail == NULL)
            detail = "?";
        d = Py_BuildValue("(ss)", Py_TYPE(o)->tp_name, detail);
    }
    PyErr_Clear();
    PyErr_Restore(et, ev, tb);
    Py_XDECREF(cs_promo_pending);
    cs_promo_pending = Py_BuildValue("[Nll]", d, (long)site, 0L);
    cs_promo_last_counter = NULL;
    cs_promo_t0 = le_now_ns();
    cs_promo_b0 = psyco_stat_code_bytes;
    psyco_cs_promo_cur = site;
    cs_promo_vidx = (int)PyList_GET_SIZE(
        PyList_GET_ITEM(PyList_GET_ITEM(cs_promo_sites, site), 7));
}

DEFINEFN void
psyco_cs_promo_end(void)
{
    long site;
    PyObject *v = cs_promo_pending, *rec;
    psyco_cs_promo_cur = -1;
    cs_promo_vidx = -1;
    if (v == NULL)
        return;
    cs_promo_pending = NULL;
    site = PyLong_AsLong(PyList_GET_ITEM(v, 1));
    PyList_SetItem(v, 1, PyLong_FromLong(le_now_ns() - cs_promo_t0));
    PyList_SetItem(v, 2, PyLong_FromLong(psyco_stat_code_bytes - cs_promo_b0));
    PyList_Append(v, PyLong_FromVoidPtr(cs_promo_last_counter));
    Py_DECREF(PyList_GET_ITEM(v, 3)); /* PyList_Append took its own */
    rec = PyList_GET_ITEM(cs_promo_sites, site);
    PyList_Append(PyList_GET_ITEM(rec, 7), v);
    Py_DECREF(v);
}

/* 'mov r11, &counter; inc qword [r11]' (13 bytes). Flags are dead here:
   ipromotion_finish spilled them before its compare, and R11 is never
   allocated. */
DEFINEFN code_t *
psyco_cs_promo_counter(code_t *code)
{
    long *c = PyMem_Malloc(sizeof(long));
    *c = 0;
    cs_promo_last_counter = c;
    code[0] = 0x49;
    code[1] = 0xBB;
    *(long *)(code + 2) = (long)c;
    code[10] = 0x49;
    code[11] = 0xFF;
    code[12] = 0x03;
    return code + 13;
}

DEFINEFN void
psyco_cs_promo_miss(int site)
{
    cs_promo_misses[site]++;
}

/* lejit._core._promostats(): the sites, each with its misses and its values'
   run counts filled in (copies; the counters keep counting) */
DEFINEFN PyObject *
psyco_cs_promo_stats(void)
{
    Py_ssize_t i, j;
    PyObject *r = PyList_New(0);
    if (cs_promo_sites == NULL)
        return r;
    for (i = 0; i < PyList_GET_SIZE(cs_promo_sites); i++) {
        PyObject *s = PyList_GET_ITEM(cs_promo_sites, i);
        PyObject *vals = PyList_GET_ITEM(s, 7);
        PyObject *nv = PyList_New(0);
        PyObject *ns;
        for (j = 0; j < PyList_GET_SIZE(vals); j++) {
            PyObject *v = PyList_GET_ITEM(vals, j);
            long *c = PyLong_AsVoidPtr(PyList_GET_ITEM(v, 3));
            PyObject *t = Py_BuildValue("(OOOl)", PyList_GET_ITEM(v, 0),
                                        PyList_GET_ITEM(v, 1),
                                        PyList_GET_ITEM(v, 2), c ? *c : -1L);
            PyList_Append(nv, t);
            Py_DECREF(t);
        }
        ns = Py_BuildValue("(OOOOOOONlOO)", PyList_GET_ITEM(s, 0),
                           PyList_GET_ITEM(s, 1), PyList_GET_ITEM(s, 2),
                           PyList_GET_ITEM(s, 3), PyList_GET_ITEM(s, 4),
                           PyList_GET_ITEM(s, 5), PyList_GET_ITEM(s, 6), nv,
                           cs_promo_misses[i], PyList_GET_ITEM(s, 8),
                           PyList_GET_ITEM(s, 9));
        PyList_Append(r, ns);
        Py_DECREF(ns);
    }
    return r;
}
#endif

/*****************************************************************/
/***   Meta functions                                          ***/

static psyco_meta_t no_metas[1];
DEFINEVAR psyco_meta_t *Psyco_Metas = no_metas;
DEFINEVAR size_t Psyco_Metas_Mask = 0;
static size_t nmetas = 0;

static void
meta_insert(void *c_function, void *psyco_function)
{
    size_t i = ((size_t)c_function >> 4) & Psyco_Metas_Mask;
    while (Psyco_Metas[i].c_function != NULL &&
           Psyco_Metas[i].c_function != c_function)
        i = (i + 1) & Psyco_Metas_Mask;
    if (Psyco_Metas[i].c_function == NULL)
        nmetas++;
    /* one meta per C function: a second would silently replace the first */
    extra_assert(Psyco_Metas[i].c_function == NULL ||
                 Psyco_Metas[i].meta == psyco_function);
    Psyco_Metas[i].c_function = c_function;
    Psyco_Metas[i].meta = psyco_function;
}

DEFINEFN
void
Psyco_DefineMeta(void *c_function, void *psyco_function)
{
    if (c_function == NULL)
        return;
    if (2 * (nmetas + 1) > Psyco_Metas_Mask + 1) {
        psyco_meta_t *old = Psyco_Metas;
        size_t old_size = old == no_metas ? 0 : Psyco_Metas_Mask + 1, i;
        size_t size = old_size == 0 ? 512 : 2 * old_size;
        Psyco_Metas = calloc(size, sizeof(psyco_meta_t));
        if (Psyco_Metas == NULL) {
            Psyco_Metas = old;
            return;
        }
        nmetas = 0;
        Psyco_Metas_Mask = size - 1;
        for (i = 0; i < old_size; i++)
            if (old[i].c_function != NULL)
                meta_insert(old[i].c_function, old[i].meta);
        if (old != no_metas)
            free(old);
    }
    meta_insert(c_function, psyco_function);
}

DEFINEFN
PyObject *
Psyco_DefineMetaModule(char *modulename)
{
    PyObject *module = PyImport_ImportModule(modulename);
    if (module == NULL) {
        PyErr_Clear();
    }
    return module;
}

DEFINEFN
PyObject *
Psyco_GetModuleObject(PyObject *module, char *name,
                      PyTypeObject *expected_type)
{
    PyObject *fobj;
    if (module == NULL)
        return NULL;

    fobj = PyObject_GetAttrString(module, name);
    if (fobj == NULL) {
        PyErr_Clear();
        return NULL;
    }
    if (expected_type != NULL && !PyObject_TypeCheck(fobj, expected_type)) {
        Py_DECREF(fobj);
        fobj = NULL;
    }
    return fobj;
}

DEFINEVAR PyObject *Psyco_Unregistered_Metas = NULL;

static void
meta_not_registered_as(const char *owner, char *meth_name, const char *why)
{
    PyObject *s = PyUnicode_FromFormat("%s.%s: %s", owner, meth_name, why);
    if (s == NULL) {
        PyErr_Clear();
        return;
    }
    if (Psyco_Unregistered_Metas == NULL)
        Psyco_Unregistered_Metas = PyList_New(0);
    if (Psyco_Unregistered_Metas == NULL ||
        PyList_Append(Psyco_Unregistered_Metas, s) < 0)
        PyErr_Clear();
#if ALL_CHECKS
    fprintf(stderr, "lejit: no meta for %s\n", PyUnicode_AsUTF8(s));
#endif
    Py_DECREF(s);
}

static void
meta_not_registered(PyObject *module, char *meth_name, const char *why)
{
    const char *name = module ? PyModule_GetName(module) : "?";
    if (name == NULL) {
        PyErr_Clear();
        name = "?";
    }
    meta_not_registered_as(name, meth_name, why);
}

DEFINEFN
PyCFunction
Psyco_DefineMethodFn(PyTypeObject *tp, char *meth_name, int meth_flags,
                     void *meta_fn)
{
    PyMethodDef *ml;
    PyObject *dict = le_type_dict(tp);
    PyObject *d = dict ? PyDict_GetItemString(dict, meth_name) : NULL;
    if (d == NULL || Py_TYPE(d) != &PyMethodDescr_Type) {
        meta_not_registered_as(tp->tp_name, meth_name,
                               "not a method descriptor");
        return NULL;
    }
    ml = ((PyMethodDescrObject *)d)->d_method;
    if (ml->ml_flags != meth_flags) {
        char why[64];
        snprintf(why, sizeof(why), "ml_flags are 0x%x, the meta's are 0x%x",
                 ml->ml_flags, meth_flags);
        meta_not_registered_as(tp->tp_name, meth_name, why);
        return NULL;
    }
    Psyco_DefineMeta(ml->ml_meth, meta_fn);
    return ml->ml_meth;
}

DEFINEFN
PyCFunction
Psyco_DefineModuleFn(PyObject *module, char *meth_name, int meth_flags,
                     void *meta_fn)
{
    PyCFunction f;
    PyObject *fobj =
        Psyco_GetModuleObject(module, meth_name, &PyCFunction_Type);
    if (fobj == NULL) {
        meta_not_registered(module, meth_name, "not a builtin function");
        return NULL;
    }

    if (PyCFunction_GET_FLAGS(fobj) != meth_flags) {
        /* the meta's arguments and its fallback follow meth_flags' convention,
           so it can't stand in for a function with another one */
        char why[64];
        snprintf(why, sizeof(why), "ml_flags are 0x%x, the meta's are 0x%x",
                 PyCFunction_GET_FLAGS(fobj), meth_flags);
        meta_not_registered(module, meth_name, why);
        f = NULL;
    }
    else {
        f = PyCFunction_GET_FUNCTION(fobj);
        Psyco_DefineMeta(f, meta_fn);
    }
    Py_DECREF(fobj);
    return f;
}

DEFINEFN
PyCFunction
Psyco_DefineModuleFast(PyObject *module, char *meth_name, int *meth_flags,
                       void *meta_fn)
{
    PyObject *fobj =
        Psyco_GetModuleObject(module, meth_name, &PyCFunction_Type);
    if (fobj != NULL &&
        PyCFunction_GET_FLAGS(fobj) == (METH_FASTCALL | METH_KEYWORDS))
        *meth_flags = METH_FASTCALL | METH_KEYWORDS;
    else
        *meth_flags = METH_FASTCALL;
    Py_XDECREF(fobj);
    return Psyco_DefineModuleFn(module, meth_name, *meth_flags, meta_fn);
}

DEFINEFN
vinfo_t *
Psyco_Meta1x(PsycoObject *po, void *c_function, int flags,
             const char *arguments, long a1)
{
    void *psyco_fn = Psyco_Lookup(c_function);
    if (psyco_fn == NULL) {
        return psyco_generic_call(po, c_function, flags, arguments, a1);
    }
    else
        return ((vinfo_t * (*)(PsycoObject *, long))(psyco_fn))(po, a1);
}

DEFINEFN
vinfo_t *
Psyco_Meta2x(PsycoObject *po, void *c_function, int flags,
             const char *arguments, long a1, long a2)
{
    void *psyco_fn = Psyco_Lookup(c_function);
    if (psyco_fn == NULL)
        return psyco_generic_call(po, c_function, flags, arguments, a1, a2);
    else
        return ((vinfo_t * (*)(PsycoObject *, long, long))(psyco_fn))(po, a1,
                                                                      a2);
}

DEFINEFN
vinfo_t *
Psyco_Meta3x(PsycoObject *po, void *c_function, int flags,
             const char *arguments, long a1, long a2, long a3)
{
    void *psyco_fn = Psyco_Lookup(c_function);
    if (psyco_fn == NULL)
        return psyco_generic_call(po, c_function, flags, arguments, a1, a2,
                                  a3);
    else
        return ((vinfo_t * (*)(PsycoObject *, long, long, long))(psyco_fn))(
            po, a1, a2, a3);
}

DEFINEFN
int
psyco_pyobj_atcompiletime_mega(PsycoObject *po, vinfo_t *vi, PyObject **out)
{
    if (!compute_vinfo(vi, po))
        return -1;
    if (is_runtime(vi->source)) {
        if (vi->source & RunTime_Megamorphic)
            return 0;
        PycException_Promote(po, vi, &psyco_nonfixed_pyobj_promotion_mega);
        return -1;
    }
    else {
        source_known_t *sk = CompileTime_Get(vi->source);
        sk_mark_used(po, sk);
        *out = (PyObject *)sk->value;
        return 1;
    }
}

DEFINEFN
int
psyco_atcompiletime_static_type(PsycoObject *po, vinfo_t *vi, PyObject **out)
{
    if (!compute_vinfo(vi, po))
        return -1;
    if (is_runtime(vi->source)) {
        if (vi->source & RunTime_Megamorphic)
            return 0;
        PycException_Promote(po, vi, &psyco_static_type_promotion);
        return -1;
    }
    else {
        source_known_t *sk = CompileTime_Get(vi->source);
        sk_mark_used(po, sk);
        *out = (PyObject *)sk->value;
        return 1;
    }
}

/***************************************************************/
/***   pyc_data_t                                            ***/

/* The state's 'pr' at a merge point, which psyco_compatible doesn't
   compare, made the same for every state that reaches it. A hand-off still
   to come is compared, as this level's, unless it waits for this level to
   return. At a merge point of an inlined level
   (mergepoints.c:psyco_site_merge_points) the blocks are those of its call
   sites and its own place, so nothing else varies. */
DEFINEFN
void
pyc_merge_state(PsycoObject *po)
{
    int k;
    if (po->pr.handing_off > po->pr.inline_depth + 1)
        po->pr.handing_off = po->pr.inline_depth + 1;
    /* each level's frame object is one value that may be NULL, which a
       state holding none (the constant NULL) joins: no more blocks for
       whether a frame object was asked for. One a local holds too stays
       known, as a shared value can't change for one holder only. */
    for (k = 0; k <= po->pr.inline_depth; k++) {
        vinfo_t **slot = &psyco_level_vlocals(po, k)[INDEX_LOC_FRAME];
        vinfo_t *f = *slot;
        if (f == NULL)
            *slot = psyco_vi_Zero();
        else if (is_runtime(f->source) && !is_maybe_null(f->source) &&
                 f->refcount == 1)
            f->source |= RunTime_MaybeNull;
    }
}

DEFINEFN
void
pyc_data_build(PsycoObject *po, co_report_t *merge_points)
{
    /* rebuild the data in the pyc_data_t */
    int i;
    PyCodeObject *co = po->pr.co;
    int stack_base = po->vlocals.count - co->co_stacksize;
    for (i = stack_base; i < po->vlocals.count; i++)
        if (po->vlocals.items[i] == NULL)
            break;
    po->pr.stack_base = stack_base;
    po->pr.stack_level = i - stack_base;
    /* an inlined frame with no loop or handler has no merge points: each
       path through it is compiled on its own, out to its parent's next
       merge point. One with a loop or handler has the copy of its call
       site, found from the outermost code through each level's call
       (psyco_site_merge_points), so a replay finds the same. */
    if (po->pr.inline_depth > 0) {
        if (!(psyco_mp_flags(merge_points) &
              (MP_FLAGS_LOOPS | MP_FLAGS_HAS_EXCEPT | MP_FLAGS_HAS_FINALLY)))
            merge_points = psyco_inline_merge_points(merge_points);
        else {
            int k;
            merge_points = psyco_get_merge_points(psyco_level_code(po, 0));
            for (k = 1; k <= po->pr.inline_depth; k++) {
                vinfo_t *at = psyco_level_record(po, k)[LOC_INLINE_NEXT_INSTR];
                merge_points = psyco_site_merge_points(
                    merge_points,
                    at != NULL ? (int)CompileTime_Get(at->source)->value : 0,
                    psyco_level_code(po, k));
            }
        }
    }
    po->pr.merge_points = merge_points;
}

static void
block_setup(PsycoObject *po, int type, int handler, int level)
{
    le_block_t *b;
    if (po->pr.iblock >= LE_MAXBLOCKS)
        Py_FatalError("block stack overflow");
    b = &po->pr.blockstack[(int)(po->pr.iblock++)];
    b->b_type = type;
    b->b_level = level;
    b->b_handler = handler;
}

static le_block_t *
block_pop(PsycoObject *po)
{
    if (po->pr.iblock <= 0)
        Py_FatalError("block stack underflow");
    return &po->pr.blockstack[(int)(--po->pr.iblock)];
}

/*****************************************************************/
/***   Compile-time Pseudo exceptions                          ***/

DEFINEVAR source_virtual_t ERtPython; /* Exception raised by Python */
DEFINEVAR source_virtual_t EReturn;   /* 'return' statement */
DEFINEVAR source_virtual_t EBreak;    /* 'break' statement */
DEFINEVAR source_virtual_t EContinue; /* 'continue' statement */
DEFINEVAR source_virtual_t EInline;   /* request to inline a function */
DEFINEVAR source_virtual_t EYield;    /* yield of a generator compiled
                                         into its consumer's loop */
DEFINEVAR source_virtual_t EStop;     /* pycompiler.h */

/* consumes a reference on 'v': */
static void
PycException_SetObject(PsycoObject *po, PyObject *e, PyObject *v);

DEFINEFN
void
PycException_SetString(PsycoObject *po, PyObject *e, const char *text)
{
    PyObject *s = PyUnicode_FromString(text);
    if (s == NULL)
        OUT_OF_MEMORY();
    PycException_SetObject(po, e, s);
}

static void
PycException_SetObject(PsycoObject *po, PyObject *e, PyObject *v)
{
    PycException_Raise(
        po, vinfo_new(CompileTime_New((long)e)),
        vinfo_new(CompileTime_NewSk(sk_new((long)v, SkFlagPyObj))));
}

DEFINEFN
void
PycException_SetVInfo(PsycoObject *po, PyObject *e, vinfo_t *v)
{
    PycException_Raise(po, vinfo_new(CompileTime_New((long)e)), v);
}

DEFINEFN
void
PycException_Promote(PsycoObject *po, vinfo_t *vi, c_promotion_t *promotion)
{
#if LE_CODESTATS
    cs_promo_nbt = backtrace(cs_promo_bt, CS_PROMO_BT);
#endif
    /* it would compile the instruction again, calling its method twice */
    extra_assert(!po->pr.in_step);
    vinfo_incref(vi);
    PycException_Raise(po, vinfo_new(VirtualTime_New(&promotion->header)), vi);
}

static void
PycException_SetFormat(PsycoObject *po, PyObject *e, const char *fmt, ...)
{
    PyObject *s;
    va_list vargs;

    va_start(vargs, fmt);
    s = PyUnicode_FromFormatV(fmt, vargs);
    va_end(vargs);

    if (s == NULL)
        OUT_OF_MEMORY();
    PycException_SetObject(po, e, s);
}

/* PycException_SetTypeFormat's message, from the names the types have now */
static PyObject *
cimpl_type_message(const char *fmt, const char *s, PyTypeObject *t1,
                   PyTypeObject *t2)
{
    const char *n2 = t2 != NULL ? t2->tp_name : NULL;
    if (s != NULL)
        return PyUnicode_FromFormat(fmt, s, t1->tp_name, n2);
    return PyUnicode_FromFormat(fmt, t1->tp_name, n2);
}

/* A message naming a class that can be renamed (a mutable type) is made
   now, as for any other error, behind a guard on each such class
   (pobject.c:Psyco_TypeNameChanged): CPython makes it at each raise, so a
   class renamed after compiling must not keep its old name. The exception
   stays virtual either way, so an except clause still matches at compile
   time; only on the path where a class changed is its message made at run
   time. Raising it there instead would set the thread state, match,
   normalise and build a traceback entry on every raise. */
DEFINEFN
void
PycException_SetTypeFormat(PsycoObject *po, PyObject *e, const char *fmt,
                           const char *s, PyTypeObject *t1, PyTypeObject *t2)
{
    PyTypeObject *t[2] = {t1, t2};
    const char *n2 = t2 != NULL ? t2->tp_name : NULL;
    vinfo_t *v;
    int i;
    for (i = 0; i < 2; i++) {
        if (t[i] == NULL || !Psyco_TypeMutable(t[i]))
            continue;
        if (runtime_condition_f(po, Psyco_TypeNameChanged(po, t[i]))) {
            v = psyco_generic_call(po, cimpl_type_message,
                                   CfCommonNewRefPyObject | CfNoPython, "llll",
                                   (long)fmt, (long)s, (long)t1, (long)t2);
            if (v != NULL)
                PycException_SetVInfo(po, e, v);
            return;
        }
    }
    if (s != NULL)
        PycException_SetFormat(po, e, fmt, s, t1->tp_name, n2);
    else
        PycException_SetFormat(po, e, fmt, t1->tp_name, n2);
}

DEFINEFN
vinfo_t *
PycException_Matches(PsycoObject *po, PyObject *e)
{
    vinfo_t *result;
    if (PycException_Is(po, &ERtPython)) {
        /* Exception raised by Python, emit a call to
           PyErr_ExceptionMatches() */
        result = psyco_generic_call(po, PyErr_ExceptionMatches,
                                    CfReturnTypeInt, "l", (long)e);
    }
    else if (PycException_IsPython(po)) {
        /* Exception virtually set, that is, present in the PsycoObject
           but not actually set at run-time by Python's PyErr_SetXxx */
        result = psyco_generic_call(po, PyErr_GivenExceptionMatches,
                                    CfPure | CfReturnTypeInt, "vl", po->pr.exc,
                                    (long)e);
    }
    else { /* pseudo exceptions don't match real Python ones */
        result = psyco_vi_Zero();
    }
    return result;
}

PSY_INLINE void
clear_pseudo_exception(PsycoObject *po)
{
    extra_assert(PycException_Occurred(po));
    if (po->pr.tb != NULL) {
        vinfo_decref(po->pr.tb, po);
        po->pr.tb = NULL;
    }
    if (po->pr.val != NULL) {
        vinfo_decref(po->pr.val, po);
        po->pr.val = NULL;
    }
    vinfo_decref(po->pr.exc, po);
    po->pr.exc = NULL;
}

DEFINEFN
void
PycException_Clear(PsycoObject *po)
{
    if (PycException_Is(po, &ERtPython)) {
        /* Clear the Python exception set at run-time */
        psyco_generic_call(po, PyErr_Clear, CfNoReturnValue, "");
    }
    clear_pseudo_exception(po);
}

DEFINEFN
void
psyco_virtualize_exception(PsycoObject *po)
{
    /* fetch a Python exception set at compile-time (that is, now)
       and turn into a pseudo-exception (typically to be re-raised
       at run-time). */
    PyObject *exc, *val, *tb;
    vinfo_t *vexc, *vval, *vtb;
    PyErr_Fetch(&exc, &val, &tb);
    extra_assert(exc != NULL);

    vexc = vinfo_new(CompileTime_NewSk(sk_new((long)exc, SkFlagPyObj)));
    /* val is NULL for PyErr_SetNone, e.g. MemoryError */
    vval = val == NULL
               ? NULL
               : vinfo_new(CompileTime_NewSk(sk_new((long)val, SkFlagPyObj)));
    vtb = tb == NULL
              ? NULL
              : vinfo_new(CompileTime_NewSk(sk_new((long)tb, SkFlagPyObj)));
    PycException_Restore(po, vexc, vval, vtb);
}

static void
cimpl_pyerr_fetch(PyObject *target[])
{
    extra_assert(PyErr_Occurred());
    PyErr_Fetch(target + 0, target + 1, target + 2);
    if (target[0] == NULL) {
        target[0] = Py_None;
        Py_INCREF(Py_None);
    }
    if (target[1] == NULL) {
        target[1] = Py_None;
        Py_INCREF(Py_None);
    }
    if (target[2] == NULL) {
        target[2] = Py_None;
        Py_INCREF(Py_None);
    }
}

/* Catching an exception, as 3.7 ceval.c's exception_unwind does for
   SETUP_EXCEPT: the handled exception that was current (tstate->exc_info) is
   saved, then the pending error is fetched, normalised and made current.
   target[] gets the six objects ceval pushes, bottom first: old tb, value,
   type, then new tb, value, type (new references). ceval may push NULL for
   the old tb/value; LeJIT's stack can't hold NULL, and None means the same
   to exc_info readers. */
static void
cimpl_push_exc_info(PyObject *target[])
{
    PyThreadState *tstate = PyThreadState_GET();
    PyObject *otype, *ovalue, *otb;
    PyObject *exc, *val, *tb;
    extra_assert(PyErr_Occurred());
    le_exc_info_get(tstate, &otype, &ovalue, &otb);
    target[0] = otb ? otb : Py_None;
    target[1] = ovalue ? ovalue : Py_None;
    target[2] = otype ? otype : Py_None;
    /* the old references move to target[]; borrowed Nones need one */
    if (otb == NULL)
        Py_INCREF(Py_None);
    if (ovalue == NULL)
        Py_INCREF(Py_None);
    if (otype == NULL)
        Py_INCREF(Py_None);
    PyErr_Fetch(&exc, &val, &tb);
    PyErr_NormalizeException(&exc, &val, &tb);
    PyException_SetTraceback(val, tb != NULL ? tb : Py_None);
    Py_INCREF(exc);
    Py_INCREF(val);
    le_exc_info_put(tstate, exc, val, tb);
    if (tb == NULL)
        tb = Py_None;
    Py_INCREF(tb);
    target[3] = tb;
    target[4] = val;
    target[5] = exc;
}

/* The restoring half (ceval's UNWIND_EXCEPT_HANDLER), for POP_EXCEPT and for
   unwinding through an EXCEPT_HANDLER block. Doesn't consume its arguments
   (psyco_generic_call can't express that); the caller decrefs them. The
   frame's object stays until the call ends, as CPython's does, for the
   call's next traceback entries. */
static void
cimpl_pop_exc_info(PyObject *type, PyObject *value, PyObject *tb)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyObject *otype, *ovalue, *otb;
    le_exc_info_get(tstate, &otype, &ovalue, &otb);
    Py_INCREF(type);
    Py_INCREF(value);
    Py_INCREF(tb);
    le_exc_info_put(tstate, type, value, tb);
    Py_XDECREF(otype);
    Py_XDECREF(ovalue);
    Py_XDECREF(otb);
}

#if LE_HAS_EXCEPTION_TABLE
/* Catching an exception at a handler from the exception table, as
   ceval.c's exception_unwind: the exception being raised is taken
   (exc.h:le_exc_take), and its value returned for the handler's stack (a
   new reference). The handled exception changes only at the handler's
   PUSH_EXC_INFO. The thread's state
   is given, as compiled code loads it (tstate.h:le_tstate_load), here and
   for PUSH_EXC_INFO and POP_EXCEPT. */
static PyObject *
cimpl_catch(PyThreadState *tstate)
{
    extra_assert(PyErr_Occurred());
    return le_exc_take(tstate);
}

/* PUSH_EXC_INFO: 'value' becomes the handled exception, and the one it
   replaces is returned (a new reference; None for none) */
static PyObject *
cimpl_push_exc_value(PyThreadState *tstate, PyObject *value)
{
    PyObject *old = le_exc_info_value(tstate);
    Py_INCREF(value);
    le_exc_info_put_value(tstate, value);
    if (old == NULL) {
        old = Py_None;
        Py_INCREF(old);
    }
    return old;
}

/* POP_EXCEPT: 'value', which PUSH_EXC_INFO saved, is the handled exception
   again (not consumed: the caller decrefs it); None, for none, is stored as
   NULL, as from 3.13 ceval does: a generator's exception state then gives
   way to its caller's, which _PyErr_GetTopmostException finds past a NULL
   but from 3.13 not past None. */
static void
cimpl_pop_exc_value(PyThreadState *tstate, PyObject *value)
{
    PyObject *old = le_exc_info_value(tstate);
    if (value == Py_None)
        value = NULL;
    Py_XINCREF(value);
    le_exc_info_put_value(tstate, value);
    Py_XDECREF(old);
}

/* RERAISE: the exception value is raised again, with the traceback it has */
static void
cimpl_reraise_value(PyObject *value)
{
    PyObject *type = (PyObject *)Py_TYPE(value);
    Py_INCREF(type);
    Py_INCREF(value);
    PyErr_Restore(type, value, PyException_GetTraceback(value));
}

#if !LE_HAS_OPCODE_LOAD_SPECIAL
/* WITH_EXCEPT_START's call: exit_func(type, value, traceback) of the
   exception value */
static PyObject *
cimpl_with_exit_exc(PyObject *exit_func, PyObject *value)
{
    PyObject *tb = PyException_GetTraceback(value);
    PyObject *stack[3] = {(PyObject *)Py_TYPE(value), value, tb};
    Py_XDECREF(tb);
    return PyObject_Vectorcall(exit_func, stack, 3, NULL);
}
#endif
#endif

#if LE_HAS_OPCODE_LOAD_SPECIAL

/* LOAD_SPECIAL: the special method (__enter__, __exit__ and the async
   ones) on the type of 'owner', in out[0], as ceval's
   _PyObject_LookupSpecialMethod finds it: 1 for a method descriptor,
   which is called with 'owner' as its self; else 0, for the attribute
   bound to 'owner'. -1 with ceval's error where the type has none. */
static int
cimpl_load_special(PyObject *owner, long which, PyObject *out[])
{
    PyObject *found =
        _PyType_Lookup(Py_TYPE(owner), _Py_SpecialMethods[which].name);
    descrgetfunc get;
    if (found == NULL) {
        PyErr_Format(PyExc_TypeError,
                     _PyEval_SpecialMethodCanSuggest(owner, (int)which)
                         ? _Py_SpecialMethods[which].error_suggestion
                         : _Py_SpecialMethods[which].error,
                     owner);
        return -1;
    }
    Py_INCREF(found);
    if (PyType_HasFeature(Py_TYPE(found), Py_TPFLAGS_METHOD_DESCRIPTOR)) {
        out[0] = found;
        return 1;
    }
    get = Py_TYPE(found)->tp_descr_get;
    if (get != NULL) {
        out[0] = get(found, owner, (PyObject *)Py_TYPE(owner));
        Py_DECREF(found);
        if (out[0] == NULL)
            return -1;
    }
    else
        out[0] = found;
    return 0;
}

/* WITH_EXCEPT_START's call where LOAD_SPECIAL may have left __exit__
   beside its self: exit_func([self,] type, value, traceback) */
static PyObject *
cimpl_with_exit_exc_self(PyObject *exit_func, PyObject *self, PyObject *value)
{
    PyObject *tb = PyException_GetTraceback(value);
    PyObject *stack[4] = {self, (PyObject *)Py_TYPE(value), value, tb};
    PyObject *res;
    Py_XDECREF(tb);
    if (self != NULL)
        res = PyObject_Vectorcall(exit_func, stack, 4, NULL);
    else
        res = PyObject_Vectorcall(exit_func, stack + 1, 3, NULL);
    return res;
}
#endif

/*****************************************************************/
/***   Handled exceptions kept virtual                         ***/

/* A handler that catches a virtual exception (pexcobject.h) leaves the
   thread's handled exception as it was. Where ceval's handler saves the
   handled exception it replaces, the stack holds a marker of the virtual
   one instead, and whatever may read the thread's handled exception first
   makes it real and handled there (PsycoException_MakeHandled), the marker
   becoming the saved one: a call that may run Python, an exception raised
   for real, a yield, a merge point, a handler of a real exception. A
   marker popped while virtual changed nothing. Before 3.11, where ceval
   saves three items, the marker is the saved value, and the saved type
   and traceback either side of it are None until then. */
static source_virtual_t psyco_handled;

static bool
handled_is(vinfo_t *v)
{
    return v != NULL && v->source == VirtualTime_New(&psyco_handled);
}

/* the marker of the virtual exception 'inst', caught with the traceback
   'tb' (NULL for none) */
static vinfo_t *
handled_marker(PsycoObject *po, vinfo_t *inst, vinfo_t *tb)
{
    vinfo_t *m = vinfo_new(VirtualTime_New(&psyco_handled));
    m->array = array_new(2);
    vinfo_incref(inst);
    m->array->items[0] = inst;
    if (tb != NULL)
        vinfo_incref(tb);
    m->array->items[1] = tb;
    po->pr.handled = 1;
    return m;
}

#if !LE_HAS_EXCEPTION_TABLE
/* the made exception 'value' becomes the handled one, with the traceback
   'tb' (NULL for none), and the one it replaces is returned in target[]
   as cimpl_push_exc_info's first three */
static void
cimpl_push_exc_made(PyObject *value, PyObject *tb, PyObject *target[])
{
    PyThreadState *tstate = PyThreadState_GET();
    PyObject *otype, *ovalue, *otb;
    PyObject *type = (PyObject *)Py_TYPE(value);
    le_exc_info_get(tstate, &otype, &ovalue, &otb);
    target[0] = otb ? otb : Py_None;
    target[1] = ovalue ? ovalue : Py_None;
    target[2] = otype ? otype : Py_None;
    if (otb == NULL)
        Py_INCREF(Py_None);
    if (ovalue == NULL)
        Py_INCREF(Py_None);
    if (otype == NULL)
        Py_INCREF(Py_None);
    Py_INCREF(type);
    Py_INCREF(value);
    Py_XINCREF(tb);
    le_exc_info_put(tstate, type, value, tb);
}
#endif

/* the marker at a->items[i] made real and handled */
static bool
handled_resolve(PsycoObject *po, vinfo_array_t *a, int i)
{
    vinfo_t *m = a->items[i];
    vinfo_t *inst = m->array->items[0];
    vinfo_t *old;
    if (!compute_vinfo(inst, po))
        return false;
#if LE_HAS_EXCEPTION_TABLE
    {
        vinfo_t *vts = le_tstate_load(po);
        if (vts == NULL)
            return false;
        old = psyco_generic_call(po, cimpl_push_exc_value,
                                 CfCommonNewRefPyObject | CfNoPython, "vv",
                                 vts, inst);
        vinfo_decref(vts, po);
        if (old == NULL)
            return false;
    }
#else
    {
        vinfo_t *tb = m->array->items[1];
        vinfo_t *zero = psyco_vi_Zero();
        vinfo_array_t *saved = array_new(3);
        bool ok = psyco_generic_call(po, cimpl_push_exc_made,
                                     CfNoReturnValue | CfNoPython, "vvA", inst,
                                     tb != NULL ? tb : zero, saved) != NULL;
        vinfo_decref(zero, po);
        if (!ok) {
            array_release(saved);
            return false;
        }
        /* the saved type and traceback, either side */
        psyco_assert(i > 0 && i + 1 < a->count &&
                     psyco_knowntobe(a->items[i - 1], (long)Py_None) &&
                     psyco_knowntobe(a->items[i + 1], (long)Py_None));
        vinfo_decref(a->items[i - 1], po);
        a->items[i - 1] = saved->items[0];
        vinfo_decref(a->items[i + 1], po);
        a->items[i + 1] = saved->items[2];
        old = saved->items[1];
        array_release(saved);
    }
#endif
    vinfo_array_shrink(po, m, 0);
    vinfo_move(po, m, old);
    return true;
}

/* the markers of a level's locals from 'base' (its parents' first, which
   are outer): made real, or the innermost one in *innermost */
static bool
handled_walk(PsycoObject *po, vinfo_array_t *a, int base, vinfo_t **innermost)
{
    vinfo_t *up = a->count > base + INDEX_LOC_INLINING
                      ? a->items[base + INDEX_LOC_INLINING]
                      : NULL;
    int i;
    if (up != NULL && up->source == VirtualTime_New(&EInline) &&
        !handled_walk(po, up->array, TOTAL_LOC_INLINE, innermost))
        return false;
    for (i = base + INDEX_LOC_LOCALS_PLUS; i < a->count; i++)
        if (handled_is(a->items[i])) {
            if (innermost != NULL)
                *innermost = a->items[i];
            else if (!handled_resolve(po, a, i))
                return false;
        }
    return true;
}

DEFINEFN
bool
PsycoException_MakeHandled(PsycoObject *po)
{
    if (!po->pr.handled)
        return true;
    po->pr.handled = 0;
    return handled_walk(po, &po->vlocals, 0, NULL);
}

/* whether releasing 'v' may free an object whose finaliser runs Python:
   its last holder, a run-time reference of a type whose dealloc may run
   Python, or a virtual one holding such */
static bool
frees_finaliser(vinfo_t *v, int depth)
{
    int i;
    if (v == NULL || v->refcount != 1 || depth > 4)
        return false;
    if (is_runtime(v->source))
        return has_rtref(v->source) &&
               psyco_dealloc_may_run_python(Psyco_KnownType(v));
    for (i = 0; i < v->array->count; i++)
        if (frees_finaliser(v->array->items[i], depth + 1))
            return true;
    return false;
}

/* whether the instruction 'in' may free an object with a finaliser, which
   may read the thread's handled exception: an item the handler pushed,
   or a local it stores over or deletes */
static bool
drops_finaliser(PsycoObject *po, le_instr_t in)
{
    vinfo_t **stack = po->vlocals.items + po->pr.stack_base;
    int i;
    for (i = po->pr.stack_level - 1; i >= 0 && !handled_is(stack[i]); i--)
        if (frees_finaliser(stack[i], 0))
            return true;
    switch (in.op) {
        case STORE_FAST:
        case DELETE_FAST:
            return frees_finaliser(LOC_LOCALS_PLUS[in.arg], 0);
        case STORE_FAST_LOAD_FAST:
            return frees_finaliser(LOC_LOCALS_PLUS[in.arg >> 4], 0);
        case STORE_FAST_STORE_FAST:
            return frees_finaliser(LOC_LOCALS_PLUS[in.arg >> 4], 0) ||
                   frees_finaliser(LOC_LOCALS_PLUS[in.arg & 15], 0);
        default:
            return false;
    }
}

/* the exception of the innermost marker, or NULL for none (borrowed) */
static vinfo_t *
handled_innermost(PsycoObject *po)
{
    vinfo_t *m = NULL;
    if (!po->pr.handled)
        return NULL;
    handled_walk(po, &po->vlocals, 0, &m);
    if (m == NULL) {
        po->pr.handled = 0;
        return NULL;
    }
    return m->array->items[0];
}

/* a marker made real by anything that computes it */
static bool
compute_handled(PsycoObject *po, vinfo_t *v)
{
    po->pr.handled = 1;
    if (!PsycoException_MakeHandled(po))
        return false;
    /* only stacks hold markers */
    psyco_assert(!handled_is(v));
    return true;
}

/* This frame's handled exception is about to change: the virtual
   exceptions raised with the thread's handled exception as their context,
   on its stack or 'also', take it now */
static bool
pin_contexts(PsycoObject *po, vinfo_t *also)
{
    vinfo_t **stack = po->vlocals.items + po->pr.stack_base;
    vinfo_t *now = NULL;
    int i;
    for (i = -1; i < po->pr.stack_level; i++) {
        vinfo_t *v = i < 0 ? also : stack[i];
        vinfo_t *c;
        if (!PsycoException_IsVirtual(v))
            continue;
        c = PsycoException_Item(v, iEXC_CONTEXT);
        if (c == NULL || !psyco_knowntobe(c, LE_EXC_CONTEXT_NOW))
            continue;
        if (now == NULL) {
            now = psyco_generic_call(
                po, cimpl_handled_now,
                CfCommonNewRefPyObjectNoError | CfNoPython | CfNoBlock, "");
            if (now == NULL)
                return false;
        }
        vinfo_incref(now);
        PsycoException_SetItem(po, v, iEXC_CONTEXT, now);
    }
    vinfo_xdecref(now, po);
    return true;
}

/* RAISE_VARARGS of 'w', from 'cause' (NULL for none), where w is a virtual
   exception or a class whose instance may be: raised as a pseudo-exception
   holding the instance, whose context is the innermost handled exception
   if virtual, else the thread's. 1 if so; 0 to raise it at run time; -1
   on error. */
static int
raise_virtual(PsycoObject *po, vinfo_t *w, vinfo_t *cause)
{
    vinfo_t *inst;
    if (cause != NULL && !psyco_knowntobe(cause, (long)Py_None) &&
        !PsycoException_IsVirtual(cause))
        return 0;
    if (PsycoException_IsVirtual(w)) {
        inst = w;
        vinfo_incref(inst);
    }
    else if (is_compiletime(w->source) &&
             PyExceptionClass_Check(
                 (PyObject *)CompileTime_Get(w->source)->value)) {
        vinfo_t *args;
        int plain = PsycoException_Plain(
            po, (PyTypeObject *)CompileTime_Get(w->source)->value);
        if (plain <= 0)
            return plain;
        args = PsycoTuple_New(0, NULL);
        inst = PsycoException_New(po, w, args);
        vinfo_decref(args, po);
    }
    else
        return 0;
    if (cause != NULL) {
        vinfo_incref(cause);
        PsycoException_SetItem(po, inst, iEXC_CAUSE, cause);
    }
    PsycoException_Raise(po, inst);
    return 1;
}

DEFINEFN
void
PsycoException_Raise(PsycoObject *po, vinfo_t *inst)
{
    vinfo_t *context, *tb;
    context = handled_innermost(po);
    if (context != NULL)
        vinfo_incref(context);
    else
        context = vinfo_new(CompileTime_New(LE_EXC_CONTEXT_NOW));
    PsycoException_SetItem(po, inst, iEXC_CONTEXT, context);
    tb = PsycoException_Item(inst, iEXC_TRACEBACK);
    if (tb != NULL)
        vinfo_incref(tb);
    vinfo_incref(PsycoException_Item(inst, iOB_TYPE));
    PycException_Restore(po, PsycoException_Item(inst, iOB_TYPE), inst, tb);
}

DEFINEFN
void
PsycoException_RaiseNew(PsycoObject *po, PyObject *type, vinfo_t *arg)
{
    vinfo_t *vtype = vinfo_new(CompileTime_New((long)type));
    vinfo_t *args = PsycoTuple_New(arg != NULL ? 1 : 0, &arg);
    vinfo_t *inst = PsycoException_New(po, vtype, args);
    vinfo_decref(args, po);
    vinfo_decref(vtype, po);
    PsycoException_Raise(po, inst);
}

/* a virtual exception of a builtin class not yet an instance, as
   PyErr_SetObject leaves it (a value of None, a tuple of the arguments
   or the one argument), made a virtual instance where the class allows;
   the exception made then is the one normalising would make */
static void
pseudo_instance(PsycoObject *po)
{
    PyTypeObject *tp;
    vinfo_t *val = po->pr.val, *args, *inst;
    if (!PycException_IsPython(po) || PycException_Is(po, &ERtPython) ||
        PsycoException_IsVirtual(val) || po->pr.tb != NULL ||
        !is_compiletime(po->pr.exc->source))
        return;
    tp = (PyTypeObject *)CompileTime_Get(po->pr.exc->source)->value;
    if (!PyExceptionClass_Check((PyObject *)tp) ||
        (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        PsycoException_Plain(po, tp) <= 0)
        return;
    if (val == NULL || psyco_knowntobe(val, (long)Py_None))
        args = PsycoTuple_New(0, NULL);
    else if (Psyco_KnownType(val) == &PyTuple_Type) {
        args = val;
        vinfo_incref(args);
    }
    else if (Psyco_KnownType(val) != NULL &&
             !PyType_IsSubtype(Psyco_KnownType(val),
                               (PyTypeObject *)PyExc_BaseException))
        args = PsycoTuple_New(1, &val);
    else
        return;
    inst = PsycoException_New(po, po->pr.exc, args);
    vinfo_decref(args, po);
    /* raised where the pseudo-exception was */
    clear_pseudo_exception(po);
    PsycoException_Raise(po, inst);
}

/* a virtual exception made, raised with no context chaining: its
   context is set as it is made */
static void
cimpl_raise_made(PyObject *value, PyObject *tb)
{
    PyObject *type = (PyObject *)Py_TYPE(value);
    if (tb == NULL)
        tb = PyException_GetTraceback(value);
    else
        Py_INCREF(tb);
    Py_INCREF(type);
    Py_INCREF(value);
    PyErr_Restore(type, value, tb);
}

/* fetch a Python exception set at run-time (that is, a ERtPython) and turn
   into a pseudo-exception. This is a no-op if !PycException_Is(po,
   &ERtPython). */
static void
PycException_Fetch(PsycoObject *po)
{
    if (PycException_Is(po, &ERtPython)) {
        vinfo_array_t *array = array_new(3);
        psyco_generic_call(po, cimpl_pyerr_fetch, CfNoReturnValue, "A", array);
        clear_pseudo_exception(po);
        po->pr.exc = array->items[0];
        po->pr.val = array->items[1]; /* po->pr.val!=NULL after this */
        po->pr.tb = array->items[2];  /* po->pr.tb!=NULL after this */
        array_release(array);
    }
}

/* A frame's place for a traceback entry: where f_lineno is the line
   whenever it isn't 0, it is left 0, so that the line comes from f_lasti
   and doesn't stay stale while compiled code goes on in the frame */
static void
set_frame_place(PyFrameObject *f, int lasti, int lineno)
{
    le_frame_set_lasti(le_frame_of(f), le_lasti_of(lasti));
    f->f_lineno = LE_HAS_LINENO_WHEN_SET ? 0 : lineno;
}

/* where the return address of the call into this C function is: the call
   compiled code made, at a traceback entry, whose frame the entry is for */
#define LE_CALL_SLOT() ((char **)__builtin_frame_address(0) + 1)

/* A traceback entry's frame: a generator's or coroutine's body's own
   (frames.c:body_frame_kept), else a snapshot made now, holding the
   frame's function where LeJIT knows it, with no locals of its own, whose
   f_back is the entry's over it (psyco_frame_link_callee). */
static PyFrameObject *
cimpl_new_frame(char **slot, PyCodeObject *code, PyObject *globals, int lasti,
                int lineno)
{
    PyFrameObject *result = psyco_traceback_frame(slot, code, globals);
    if (result != NULL)
        set_frame_place(result, lasti, lineno);
    return result;
}

/* The frame object of a request of the compiled frame's own whose call
   into C returns at 'slot': 'held', the one the frame holds
   (pycheader.h:INDEX_LOC_FRAME), else one made now, whose reference
   compiled code takes (frame_held_set); its place is set either way. NULL
   if out of memory. */
static PyFrameObject *
frame_handed(char **slot, PyFrameObject *held, PyCodeObject *code,
             PyObject *globals, int lasti, int lineno)
{
    if (held == NULL)
        return cimpl_new_frame(slot, code, globals, lasti, lineno);
    set_frame_place(held, lasti, lineno);
    return held;
}

/* frame 'f''s entry on the exception being raised */
static void
rt_traceback_here(PyThreadState *tstate, PyFrameObject *f)
{
    /* the exception came out of the frame of the last entry: if that is an
       emulated one (a compiled callee), this frame is its f_back; an
       entry is recorded in every frame the exception passes through */
    PyObject *last = le_exc_traceback(tstate);
    if (last != NULL && PyTraceBack_Check(last))
        psyco_frame_link_callee(((PyTracebackObject *)last)->tb_frame, f);
    PyTraceBack_Here(f);
}

/* an entry for a frame that holds no frame object */
static void
cimpl_rt_traceback(PyCodeObject *code, PyObject *globals, int lasti,
                   int lineno)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyFrameObject *f =
        cimpl_new_frame(LE_CALL_SLOT(), code, globals, lasti, lineno);
    /* an out-of-memory error just replaces the current exception */
    if (f != NULL) {
        rt_traceback_here(tstate, f);
        Py_DECREF(f);
    }
}

/* an entry for a frame that holds its frame object, or will from now on:
   the frame object (frame_handed), or NULL if out of memory, the error
   replacing the exception */
static PyFrameObject *
cimpl_rt_traceback_held(PyFrameObject *held, PyCodeObject *code,
                        PyObject *globals, int lasti, int lineno)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyFrameObject *f =
        frame_handed(LE_CALL_SLOT(), held, code, globals, lasti, lineno);
    if (f != NULL)
        rt_traceback_here(tstate, f);
    return f;
}

/* the entry for frame object 'f' made for a virtual exception, not set
   on the current one, on 'sofar', the entries it has (else the current
   exception's): a new reference, or NULL */
static PyObject *
vt_traceback_of(PyThreadState *tstate, PyFrameObject *f, PyObject *sofar)
{
    /* PyTraceBack_Here() is the only API that makes a traceback object, so
       the entry is made on the current exception's and taken off it */
    PyObject *oldtb;
    PyObject *newtb;
    if (LE_FAIL(LE_FAIL_TRACEBACK))
        return PyErr_NoMemory();
    oldtb = sofar != NULL && sofar != Py_None
                ? sofar
                : le_exc_traceback(tstate); /* might be NULL */
    Py_XINCREF(oldtb);
    if (oldtb != NULL && PyTraceBack_Check(oldtb))
        psyco_frame_link_callee(((PyTracebackObject *)oldtb)->tb_frame, f);
#if LE_HAS_CURRENT_EXCEPTION
    /* PyTraceBack_Here needs an exception being raised, which there may not
       be yet: the entry is made directly */
    newtb = le_traceback_entry(oldtb, f);
    Py_XDECREF(oldtb);
    return newtb;
#endif
    {
        /* the entry is made on oldtb as the current exception's, which
           then gets its own back */
        PyObject *current = le_exc_traceback(tstate); /* its reference */
        le_exc_put_traceback(tstate, oldtb); /* consumes the reference */
        if (PyTraceBack_Here(f)) {
            Py_XDECREF(le_exc_traceback(tstate));
            le_exc_put_traceback(tstate, current);
            return NULL;
        }
        newtb = le_exc_traceback(tstate); /* extracts the reference */
        le_exc_put_traceback(tstate, current);
    }
    return newtb;
}

static PyObject *
cimpl_vt_traceback(PyObject *sofar, PyCodeObject *code, PyObject *globals,
                   int lasti, int lineno)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyObject *tb;
    PyFrameObject *f =
        cimpl_new_frame(LE_CALL_SLOT(), code, globals, lasti, lineno);
    if (f == NULL)
        return NULL;
    tb = vt_traceback_of(tstate, f, sofar);
    Py_DECREF(f);
    return tb;
}

/* the same for a frame that holds its frame object, or will from now on:
   the entry's frame is it, with a reference for compiled code where it
   was made now (frame_held_set) */
static PyObject *
cimpl_vt_traceback_held(PyObject *sofar, PyFrameObject *held,
                        PyCodeObject *code, PyObject *globals, int lasti,
                        int lineno)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyObject *tb;
    PyFrameObject *f =
        frame_handed(LE_CALL_SLOT(), held, code, globals, lasti, lineno);
    if (f == NULL)
        return NULL;
    tb = vt_traceback_of(tstate, f, sofar);
    if (tb == NULL && held == NULL)
        Py_DECREF(f);
    return tb;
}

#if LE_HAS_INTERPRETER_FRAME
#define FRAME_localsplus FMUT(DEF_ITEMS(le_frame_t, localsplus))
/* the frame's object, or NULL: Python can see the frame's words only
   through it */
#define FRAME_frame_obj FMUT(DEF_FIELD(le_frame_t, frame_obj, NO_PREV_FIELD))
#define FRAME_owner FMUT(DEF_FIELD(le_frame_t, owner, NO_PREV_FIELD))
/* what a pause writes (mechanisms/frames.h:le_gen_frame_pause); the
   state is a byte LE_GEN_STATE_GAP before the frame, a generator's or a
   record's */
#define FRAME_place \
    FMUT(DEF_FIELD(le_frame_t, LE_FRAME_PLACE_FIELD, NO_PREV_FIELD))
#if LE_HAS_FRAME_STACKREFS
#define FRAME_stack FMUT(DEF_FIELD(le_frame_t, stackpointer, NO_PREV_FIELD))
#else
#define FRAME_stack FMUT(DEF_FIELD(le_frame_t, stacktop, NO_PREV_FIELD))
#endif
#define FRAME_bytes FMUT(DEF_ARRAY(int8_t, 0))
#else
#define FRAME_localsplus FMUT(DEF_ITEMS(PyFrameObject, f_localsplus))
#define FRAME_gen FMUT(DEF_FIELD(PyFrameObject, f_gen, NO_PREV_FIELD))
#define FRAME_refcnt FMUT(DEF_FIELD(PyObject, ob_refcnt, NO_PREV_FIELD))
/* what a pause writes (mechanisms/frames.h:le_gen_frame_pause) */
#define FRAME_lasti FMUT(DEF_FIELD(PyFrameObject, f_lasti, NO_PREV_FIELD))
#define FRAME_iblock FMUT(DEF_FIELD(PyFrameObject, f_iblock, NO_PREV_FIELD))
#define FRAME_block_ints \
    FMUT(DEF_ARRAY(int, offsetof(PyFrameObject, f_blockstack)))
#if LE_HAS_FRAME_STATE
#define FRAME_stackdepth \
    FMUT(DEF_FIELD(PyFrameObject, f_stackdepth, NO_PREV_FIELD))
#define FRAME_state FMUT(DEF_FIELD(PyFrameObject, f_state, NO_PREV_FIELD))
#else
#define FRAME_stacktop \
    FMUT(DEF_FIELD(PyFrameObject, f_stacktop, NO_PREV_FIELD))
#endif
_Static_assert(sizeof(PyTryBlock) == 3 * sizeof(int),
               "LeJIT: a frame's block is not three ints");
#endif

/* A resumed generator's word i (a local, cell, free variable or stack
   item, in the frame's order) that its frame still holds: a virtual
   value, one source per word, read only where the code uses it. A local
   or stack item is then taken from the frame, which is left NULL there,
   as a value that may be NULL (RunTime_MaybeNull) and owns its reference:
   a read tests it (local_bound, stack_words_taken), and a store over it
   drops it there, as ceval's does (set_local). A cell or free variable is
   only read, and stays the frame's. Nothing makes these now. */
static source_virtual_t frame_words[LE_FRAME_WORDS_MAX];

DEFINEFN int
psyco_frame_word_index(vinfo_t *v)
{
    source_virtual_t *sv;
    if (v == NULL || !is_virtualtime(v->source))
        return -1;
    sv = VirtualTime_Get(v->source);
    if (sv < frame_words || sv >= frame_words + LE_FRAME_WORDS_MAX)
        return -1;
    return (int)(sv - frame_words);
}

/* the resumed generator's frame, whose words these are: in an inlined
   frame, the machine frame's (psyfunc.c:psyco_save_inline_po) */
DEFINEFN vinfo_t *
psyco_frame_words_frame(PsycoObject *po)
{
    return psyco_level_vlocals(po,
                               0)[GENEXPR_SLOT_ACC(psyco_level_code(po, 0))];
}

/* whether word i is a cell or free variable, which the frame keeps */
static bool
frame_word_kept(PyCodeObject *co, int i)
{
    if (i >= le_code_nlocals(co))
        return i < le_code_nlocalsplus(co);
    return le_code_local_is_cell(co, i);
}

/* word i as the frame holds it now, borrowed, NULL for none */
static vinfo_t *
frame_word_read(PsycoObject *po, int i)
{
#if LE_HAS_FRAME_STACKREFS
    /* PyStackRef_AsPyObjectBorrow: the word less its tag bit */
    vinfo_t *w = psyco_get_nth_field(po, psyco_frame_words_frame(po),
                                     FRAME_localsplus, i);
    vinfo_t *mask, *o;
    if (w == NULL)
        return NULL;
    mask = vinfo_new(CompileTime_New(~(long)Py_TAG_REFCNT));
    o = integer_and(po, w, mask);
    vinfo_decref(mask, po);
    vinfo_decref(w, po);
    return o;
#else
    return psyco_get_nth_field(po, psyco_frame_words_frame(po),
                               FRAME_localsplus, i);
#endif
}

/* the word that leaves word i of the frame empty: NULL, or PyStackRef_NULL
   where the words are _PyStackRefs */
static vinfo_t *
frame_word_empty(void)
{
#if LE_HAS_FRAME_STACKREFS
    return vinfo_new(CompileTime_New((long)PyStackRef_NULL.bits));
#else
    return psyco_vi_Zero();
#endif
}

/* word i taken from the frame, which is left NULL there: a reference,
   NULL for none */
static vinfo_t *
frame_word_take(PsycoObject *po, int i)
{
    vinfo_t *frame = psyco_frame_words_frame(po), *w, *empty;
    bool ok;
    w = psyco_get_nth_field(po, frame, FRAME_localsplus, i);
    if (w == NULL)
        return NULL;
    empty = frame_word_empty();
    ok = psyco_put_nth_field(po, frame, FRAME_localsplus, i, empty);
    vinfo_decref(empty, po);
    if (!ok) {
        vinfo_decref(w, po);
        return NULL;
    }
#if LE_HAS_FRAME_STACKREFS
    {
        vinfo_t *o = psyco_stackref_steal(po, w);
        vinfo_decref(w, po);
        w = o;
    }
#endif
    w->source = add_rtref(w->source) | RunTime_MaybeNull;
    return w;
}

static bool
compute_frame_word(PsycoObject *po, vinfo_t *v)
{
    int i = psyco_frame_word_index(v);
    vinfo_t *w = frame_word_kept(po->pr.co, i) ? frame_word_read(po, i)
                                               : frame_word_take(po, i);
    if (w == NULL)
        return false;
    vinfo_move(po, v, w);
    return true;
}

/* from a call's record (codegen.c:record_gives), whose only item is the
   frame */
static PyObject *
direct_compute_frame_word(vinfo_t *v, char *data)
{
    vinfo_t *f = v->array->items[0];
    le_frame_t *frame;
    PyObject *o;
    if (is_compiletime(f->source))
        frame = (le_frame_t *)CompileTime_Get(f->source)->value;
    else
        frame = *(le_frame_t **)(data + getstack(f->source));
    o = LE_FRAME_WORD(frame, psyco_frame_word_index(v));
    Py_XINCREF(o);
    return o;
}

/* a word still the frame's, for a call that reads it (locals_calls,
   resume_in_ceval): read, not taken. Any other value as it is. The result
   is a new vinfo reference. */
static vinfo_t *
frame_word_peek(PsycoObject *po, vinfo_t *v)
{
    int i = psyco_frame_word_index(v);
    if (i < 0) {
        vinfo_incref(v);
        return v;
    }
    return frame_word_read(po, i);
}

/* a value that may be NULL (RunTime_MaybeNull), tested: 1 on the path
   where it isn't, from then on known not to be; 0 on the path where it
   is, where it owns nothing (and its holder replaces it with the NULL
   constant); -1 on an error */
static int
null_tested(PsycoObject *po, vinfo_t *v)
{
    condition_code_t cc = integer_non_null(po, v);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_f(po, INVERT_CC(cc))) {
        v->source &= ~RunTime_MaybeNull;
        return 1;
    }
    v->source = remove_rtref(v->source);
    return 0;
}

#if LE_HAS_GET_ITER_INDEX
static int
cimpl_frame_iterators_real(le_frame_t *f, long nstack)
{
    if (le_frame_iterators_real(f, (int)nstack))
        return 0;
    PyErr_NoMemory();
    return -1;
}

/* Where ceval made or paused the resumed frame, an index (a tagged int)
   may be above an exact list, tuple, str or bytes on its stack. Compiled
   code that steps the generator directly (psyfunc.c:gen_send) passes no
   eval hook to make each such pair an iterator and NULL
   (le_frame_iterators_real), so the entry does, before any item is taken.
   Resumed at a yield from's yield, the top word is the one between the
   iterator and the value, which a pause leaves PyStackRef_NULL: tested for
   that first, it is the NULL constant from then on, with nothing to take. */
static bool
stack_iterators_real(PsycoObject *po)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *frame = psyco_frame_words_frame(po);
    int nplus = le_code_nlocalsplus(po->pr.co), nstack = 0, k, at, top_null;
    le_instr_t yield;
    while (nstack < po->pr.stack_level &&
           psyco_frame_word_index(stack_a[nstack]) == nplus + nstack)
        nstack++;
    if (nstack < 2)
        return true;
    at = po->pr.next_instr;
    yield = le_prev(le_code(po->pr.co), &at);
    top_null = yield.op == YIELD_VALUE && yield.arg != 0 ? nstack - 1 : -1;
    for (k = nstack - 1; k >= 1; k--) {
        vinfo_t *w = psyco_get_nth_field(po, frame, FRAME_localsplus,
                                         nplus + k),
                *mask, *tag;
        condition_code_t cc;
        if (w == NULL)
            return false;
        cc = k != top_null ? CC_ALWAYS_FALSE
                           : integer_cmp_i(po, w, PyStackRef_NULL.bits, Py_EQ);
        if (cc == CC_ERROR) {
            vinfo_decref(w, po);
            return false;
        }
        if (runtime_condition_t(po, cc)) {
            vinfo_decref(w, po);
            vinfo_decref(stack_a[k], po);
            stack_a[k] = psyco_vi_Zero();
            continue;
        }
        mask = vinfo_new(CompileTime_New(Py_TAG_BITS));
        tag = integer_and(po, w, mask);
        vinfo_decref(mask, po);
        vinfo_decref(w, po);
        if (tag == NULL)
            return false;
        cc = integer_cmp_i(po, tag, Py_INT_TAG, Py_EQ);
        vinfo_decref(tag, po);
        if (cc == CC_ERROR)
            return false;
        if (runtime_condition_f(po, cc))
            return psyco_generic_call(po, cimpl_frame_iterators_real,
                                      CfCommonIntZeroOk | CfNoPython, "vl",
                                      frame, (long)nstack) != NULL;
    }
    return true;
}
#else
#define stack_iterators_real(po) true
#endif

#if LE_HAS_TAGGED_LASTI
/* stack item 'v', still the frame's word, where the entry may be inside an
   exception handler: a handler's lasti there is a tagged int, no object,
   which is taken and promoted to the constant compiled code pushes for it
   (offset_int). True when it isn't one; false when the promotion or an
   error is pending */
static bool
stack_word_not_lasti(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *frame = psyco_frame_words_frame(po), *w, *mask, *tag, *empty;
    int i = psyco_frame_word_index(v);
    condition_code_t cc;
    bool ok;
    w = psyco_get_nth_field(po, frame, FRAME_localsplus, i);
    if (w == NULL)
        return false;
    mask = vinfo_new(CompileTime_New(Py_INT_TAG));
    tag = integer_and(po, w, mask);
    vinfo_decref(mask, po);
    cc = tag == NULL ? CC_ERROR : integer_cmp_i(po, tag, Py_INT_TAG, Py_EQ);
    vinfo_xdecref(tag, po);
    if (cc == CC_ERROR || !runtime_condition_f(po, cc)) {
        vinfo_decref(w, po);
        return cc != CC_ERROR;
    }
    empty = frame_word_empty();
    ok = psyco_put_nth_field(po, frame, FRAME_localsplus, i, empty);
    vinfo_decref(empty, po);
    if (!ok) {
        vinfo_decref(w, po);
        return false;
    }
    vinfo_move(po, v, w);
    psyco_atcompiletime(po, v);
    return false;
}
#endif

/* the stack items a resumed entry starts with, taken from the frame and
   tested before any instruction reads them: a NULL one (PUSH_NULL's) must
   be the NULL constant */
static bool
stack_words_taken(PsycoObject *po)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int k, bound;
#if LE_HAS_TAGGED_LASTI
    int in_handler = -1;
#endif
    if (!stack_iterators_real(po))
        return false;
    for (k = 0; k < po->pr.stack_level; k++) {
        vinfo_t *v = stack_a[k];
        if (psyco_frame_word_index(v) < 0)
            continue;
#if LE_HAS_TAGGED_LASTI
        if (in_handler < 0)
            in_handler = psyco_in_handler(po->pr.co, po->pr.next_instr);
        if (in_handler && !stack_word_not_lasti(po, v))
            return false;
#endif
        if (!compute_vinfo(v, po) || (bound = null_tested(po, v)) < 0)
            return false;
        if (!bound) {
            stack_a[k] = psyco_vi_Zero();
            vinfo_decref(v, po);
        }
    }
    return true;
}

/* word *pw of a body's entry, a real object or a block's word, read as
   what it holds, its reference the frame's */
static bool
entry_word_read(PsycoObject *po, vinfo_t **pw)
{
    vinfo_t *w = *pw, *v;
    w->source = remove_rtref(w->source);
    v = PsycoCompact_ValueTaken(po, w);
    if (v == NULL)
        return false;
    *pw = v;
    vinfo_decref(w, po);
    return true;
}

/* a body's parameters at its entry (generators.c:le_gen_start_enter),
   and the iterator a generator expression's call took, on its stack */
static bool
params_words_read(PsycoObject *po)
{
    PyCodeObject *co = po->pr.co;
    int i;
    po->pr.params_words = 0;
    for (i = 0; i < le_code_nlocalsplus(co); i++)
        if (le_gen_body_slot(co, i) == LE_GEN_SLOT_PARAM &&
            !entry_word_read(po, &LOC_LOCALS_PLUS[i]))
            return false;
    if (le_gen_iter_start(co) &&
        !entry_word_read(po, &po->vlocals.items[po->pr.stack_base]))
        return false;
    return true;
}

#if !LE_HAS_INTERPRETER_FRAME
/* stores the constant 'value' in the field 'df' (item 'index' of it) of
   'vi' */
static bool
put_nth_i(PsycoObject *po, vinfo_t *vi, defield_t df, int index, long value)
{
    vinfo_t *v = vinfo_new(CompileTime_New(value));
    bool ok = psyco_put_nth_field(po, vi, df, index, v);
    vinfo_decref(v, po);
    return ok;
}
#endif

/* the frame's place becomes 'place', as an index into its code's units
   (a pointer to that unit, where the frame keeps one) */
static bool
gen_frame_place(PsycoObject *po, int place)
{
    vinfo_t *frame = psyco_frame_words_frame(po);
    /* a body on its tiny stack has no CPython frame (vcompiler.c:
       PsycoObject_FromBody) */
    extra_assert(psyco_generator_mode(po) != GENEXPR_BODY);
#if LE_HAS_INTERPRETER_FRAME
    vinfo_t *v =
        vinfo_new(CompileTime_New((long)(_PyCode_CODE(po->pr.co) + place)));
    bool ok = psyco_put_field(po, frame, FRAME_place, v);
    vinfo_decref(v, po);
    return ok;
#else
    return put_nth_i(po, frame, FRAME_lasti, 0, place);
#endif
}

/* the frame left as ceval's YIELD_VALUE at 'at' leaves it, with
   'nstack' items under the value and, where frames have them, the
   compile's blocks (mechanisms/frames.h:le_gen_frame_pause), its words
   stored after; its place left unwritten unless 'placed' */
#if LE_HAS_INTERPRETER_FRAME
#else
#endif

/* A frame with handlers that catch: not one whose handlers only pass the
   exception on (mergepoints.c:psyco_handlers_only_implicit). */
static bool
frame_catches(PsycoObject *po)
{
    return (psyco_mp_flags(po->pr.merge_points) &
            (MP_FLAGS_HAS_EXCEPT | MP_FLAGS_HAS_FINALLY)) != 0 &&
           !psyco_handlers_only_implicit(po->pr.co);
}

/* A frame with handlers gives its locals to the traceback's frame of an
   exception it catches, and they are read from its maps while it runs
   (frames.c:view_sync). A virtual value no map can give (a list,
   which is mutable) is made real as it becomes a local, so that a read
   finds it, as CPython's frame holds the object; a virtual instance goes
   compact instead, a block that a read makes real where it is, and so
   does a pending generator passed into a call, as it would have before
   the call. */
static bool
end_local_readable(PsycoObject *po, vinfo_t *v)
{
    vinfo_array_t *a;
    int r;
    if (!frame_catches(po) || psyco_record_reads(v, 0))
        return true;
    if (PsycoGenexpr_Check(v) && psyco_gen_word(v) != NULL) {
        r = psyco_gen_make_compact(po, v);
        if (r != 0)
            return r > 0;
    }
    a = array_new(1);
    a->items[0] = v;
    r = PsycoInstance_MakeCompact(po, a);
    array_release(a);
    if (r < 0)
        return false;
    return psyco_record_reads(v, 0) || compute_vinfo(v, po);
}

#define WORD_AT FMUT(DEF_ARRAY(long, 0))

/* a coroutine's body run as a call (GENEXPR_DIRECT) ends: its record, if
   something made one (frames.c:coro_realise), goes; tested by whether
   any record is listed */
static bool
direct_body_ended(PsycoObject *po)
{
    vinfo_t *at = vinfo_new(CompileTime_New((long)&le_frame_records));
    vinfo_t *any = psyco_get_nth_field(po, at, WORD_AT, 0);
    int on;
    vinfo_decref(at, po);
    if (any == NULL)
        return false;
    on = runtime_NON_NULL_f(po, any); /* takes 'any' */
    if (on <= 0)
        return on == 0;
    return psyco_generic_call(po, le_frame_body_ended, CfNoReturnValue, "r",
                              LOC_CONTINUATION) != NULL;
}

/* a generator's body on its tiny stack, of frame base 'vtop', ends
   (genreal.c:le_gen_ended), which is called only where the body keeps a
   frame object, a frame record is listed or the generator is real */
static bool
gen_body_ended(PsycoObject *po, vinfo_t *vtop)
{
    vinfo_t *at, *any, *owner, *word, *tag, *tagged;
    vinfo_t *kept = psyco_get_field_offset(po, vtop, WORD_AT,
                                           offsetof(le_gen_top_t, frame));
    condition_code_t cc;
    int on;
    if (kept == NULL)
        return false;
    /* a frame object it keeps */
    on = runtime_NON_NULL_f(po, kept); /* takes 'kept' */
    if (on < 0)
        return false;
    if (!on) {
        at = vinfo_new(CompileTime_New((long)&le_frame_records));
        any = psyco_get_nth_field(po, at, WORD_AT, 0);
        vinfo_decref(at, po);
        if (any == NULL)
            return false;
        on = runtime_NON_NULL_f(po, any); /* takes 'any' */
        if (on < 0)
            return false;
    }
    if (!on) {
        owner = psyco_get_field_offset(po, vtop, WORD_AT,
                                       offsetof(le_gen_top_t, owner));
        if (owner == NULL)
            return false;
        word = psyco_get_field_offset(po, owner, WORD_AT, LE_GEN_REAL_WORD_AT);
        vinfo_decref(owner, po);
        if (word == NULL)
            return false;
        tag = vinfo_new(CompileTime_New(LE_COMPACT_TAG));
        tagged = integer_and(po, word, tag);
        vinfo_decref(tag, po);
        vinfo_decref(word, po);
        if (tagged == NULL)
            return false;
        cc = integer_cmp_i(po, tagged, 0, Py_NE);
        vinfo_decref(tagged, po);
        if (cc == CC_ERROR)
            return false;
        if (!runtime_condition_f(po, cc))
            return true;
    }
    return psyco_generic_call(po, le_gen_ended, CfNoReturnValue, "v", vtop) !=
           NULL;
}

/* whether the inlined frame's continuation's tail has 'flag' */
static bool
level_tail_has(PsycoObject *po, long flag)
{
    vinfo_t *cont;
    if (!po->pr.inline_depth)
        return false;
    cont = LOC_INLINING->array->items[LOC_INLINE_CONT];
    return cont != NULL &&
           (CompileTime_Get(cont->array->items[LE_CONT_TAIL]->source)->value &
            flag) != 0;
}

/* an inlined frame called by FOR_ITER for the next item, whose
   StopIteration ends the loop (LE_INLINE_CONT_ITER) */
static bool
level_ends_loop(PsycoObject *po)
{
    return level_tail_has(po, LE_INLINE_CONT_ITER);
}

/* an inlined frame called by UNPACK_SEQUENCE for the next item, whose
   StopIteration ends the iterator (LE_INLINE_CONT_AGAIN) */
static bool
level_ends_unpack(PsycoObject *po)
{
    return level_tail_has(po, LE_INLINE_CONT_AGAIN);
}

/* an inlined frame called by next(it, default), whose StopIteration gives
   the default (LE_INLINE_CONT_STOP) */
static bool
level_stop_gives(PsycoObject *po)
{
    return level_tail_has(po, LE_INLINE_CONT_STOP);
}

/* whether the parent of the level being left drops the exception being
   raised, known now: a StopIteration where 'stop' (FOR_ITER's, next()'s
   with a default, UNPACK_SEQUENCE's), an AttributeError where 'absent'
   (hasattr's, getattr's with a default) */
static bool
level_drops(PsycoObject *po, bool stop, bool absent)
{
    PyObject *t;
    if ((!stop && !absent) || !PycException_IsPython(po) ||
        PycException_Is(po, &ERtPython) || !is_compiletime(po->pr.exc->source))
        return false;
    t = (PyObject *)CompileTime_Get(po->pr.exc->source)->value;
    return PyExceptionClass_Check(t) &&
           PyErr_GivenExceptionMatches(
               t, stop ? PyExc_StopIteration : PyExc_AttributeError);
}

/* ceval's _PyErr_Restore of three stack items: they become the
   exception, raised again with no traceback entry (exception_unwind), its
   locals put in the traceback's frame as END_FINALLY's are */
static void
PycException_Reraise(PsycoObject *po, vinfo_t *exc, vinfo_t *val, vinfo_t *tb)
{
    extra_assert(!PycException_Occurred(po));
    vinfo_incref(exc);
    vinfo_incref(val);
    vinfo_incref(tb);
    po->pr.exc = exc;
    po->pr.val = val;
    po->pr.tb = tb;
}

/* a re-raise's place in a body's own frame object, where it has one: the
   exception leaves the frame from there, with no new traceback entry */
static void
cimpl_reraise_place(PyCodeObject *code, int pos, int lineno)
{
    PyFrameObject *f = psyco_innermost_frame(code);
    if (f != NULL) {
        set_frame_place(f, pos, lineno);
        Py_DECREF(f);
    }
}

/* the frame's place set to pos at run time, for an exception raised again
   (cimpl_reraise_place), in a generator's or coroutine's body's own frame
   object */
static void
reraise_place(PsycoObject *po, int pos)
{
    if (po->pr.inline_depth ||
        !(po->pr.co->co_flags &
          (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)))
        return;
    psyco_generic_call(po, cimpl_reraise_place, CfNoReturnValue, "lll",
                       (long)po->pr.co, (long)pos,
                       (long)PyCode_Addr2Line(po->pr.co, pos));
}

static bool
level_catches(PsycoObject *po, bool resumed, int handler_at);

static void
traceback_at(PsycoObject *po, int lasti);

#if LE_HAS_INTERPRETER_FRAME
/* the newest traceback entry's place, in bytes */
static void
cimpl_tb_lasti_set(long lasti)
{
    PyObject *tb = le_exc_traceback(PyThreadState_GET());
    if (tb != NULL && PyTraceBack_Check(tb))
        ((PyTracebackObject *)tb)->tb_lasti = (int)lasti;
}
#endif

/* An entry's frame, read after the call that made the entry: mutable, as
   the field is read only once */
#define TRACEBACK_frame \
    FMUT(DEF_FIELD(PyTracebackObject, tb_frame, NO_PREV_FIELD))

/* whether the level being compiled holds its frame object once asked for
   (pycheader.h:INDEX_LOC_FRAME): not a generator's or coroutine's, whose
   body keeps it in its generator */
static bool
frame_holds(PsycoObject *po)
{
    return !(po->pr.co->co_flags & LE_BODY_FLAGS);
}

/* the frame object the level holds, as an argument to a request: a new
   reference to the vinfo, 0 where it holds none */
static vinfo_t *
frame_held(PsycoObject *po)
{
    vinfo_t *held = LOC_FRAME;
    if (held == NULL)
        return psyco_vi_Zero();
    vinfo_incref(held);
    return held;
}

/* whether the level holds a frame object, known not NULL */
static bool
frame_held_known(PsycoObject *po)
{
    vinfo_t *held = LOC_FRAME;
    return held != NULL && is_runtime(held->source) &&
           !is_maybe_null(held->source);
}

/* 'f', the frame object a request returned given the one the level held
   (or none), is held from now on: it takes over the reference the old one
   owned, which was to the same object, and 'f''s reference is taken. NULL
   at run time only where 'maybe_null'. */
static void
frame_held_set(PsycoObject *po, vinfo_t *f, bool maybe_null)
{
    vinfo_t *old = LOC_FRAME;
    if (old != NULL && is_runtime(old->source)) {
        extra_assert(has_rtref(old->source));
        old->source = remove_rtref(old->source);
    }
    if (maybe_null)
        f->source |= RunTime_MaybeNull;
    else
        f->source &= ~RunTime_MaybeNull;
    LOC_FRAME = f;
    vinfo_xdecref(old, po);
}

/* sys._getframe() asks for the frame's own frame object: the one it
   holds, held from then on (frame_held_set) */
static vinfo_t *
pbuiltin_getframe(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    vinfo_t *held, *f;
    long lasti;
    if (PsycoTuple_Load(vargs) != 0 || !frame_holds(po) ||
        le_standin_code(po->pr.co))
        return PsycoCFunction_CallFast(
            po, (PyCFunction)(void (*)(void))le_getframe,
            METH_FASTCALL | METH_KEYWORDS, vself, vargs);
    /* the place the call's record gives */
    lasti = po->pr.call_site ? po->pr.call_site - 1
                             : po->pr.next_instr & ~NEXT_INSTR_POP;
    /* the request may run Python, so the handled exception is made real
       first: its traceback entry may make the frame object held */
    if (!PsycoException_MakeHandled(po))
        return NULL;
    held = frame_held(po);
    if (frame_held_known(po)) {
        bool ok = psyco_generic_call(
                      po, psyco_getframe_own,
                      CfNoReturnValue | CfReturnTypePtr | CfPyErrIfNull, "vl",
                      held, lasti) != NULL;
        vinfo_decref(held, po);
        if (!ok)
            return NULL;
        f = LOC_FRAME;
    }
    else {
        f = psyco_generic_call(po, psyco_getframe_own, CfCommonNewRefPyObject,
                               "vl", held, lasti);
        vinfo_decref(held, po);
        if (f == NULL)
            return NULL;
        frame_held_set(po, f, false);
    }
    vinfo_incref(f);
    return f;
}

/* record a traceback entry for the current virtual Python exception */
PSY_INLINE void
PsycoTraceBack_Here(PsycoObject *po, int pos)
{
    traceback_at(po, le_place(le_code(po->pr.co), pos));
}

/* The entry of a virtual exception at 'lasti' on 'sofar', its entries so
   far (NULL for none), made now: a new reference to the run-time
   traceback, or NULL out of memory, the MemoryError replacing it. The
   level whose entry it is must be the one being compiled: its frame
   object is the one it holds, or held from now on. */
static vinfo_t *
vt_entry_make(PsycoObject *po, vinfo_t *sofar, int lasti, int lineno)
{
    vinfo_t *zero = psyco_vi_Zero(), *held = NULL, *tb;
    /* making the entry reads no handled exception */
    char handled = po->pr.handled;
    if (sofar == NULL)
        sofar = zero;
    po->pr.handled = 0;
    if (!frame_holds(po))
        tb = psyco_generic_call(po, cimpl_vt_traceback, CfCommonNewRefPyObject,
                                "vlvll", sofar, (long)po->pr.co, LOC_GLOBALS,
                                (long)lasti, (long)lineno);
    else {
        held = frame_held(po);
        tb = psyco_generic_call(po, cimpl_vt_traceback_held,
                                CfCommonNewRefPyObject, "vvlvll", sofar, held,
                                (long)po->pr.co, LOC_GLOBALS, (long)lasti,
                                (long)lineno);
        /* the entry's frame, whose reference compiled code has */
        if (tb != NULL && !frame_held_known(po)) {
            vinfo_t *f = psyco_get_field(po, tb, TRACEBACK_frame);
            if (f != NULL) {
                f->source = add_rtref(f->source);
                frame_held_set(po, f, false);
            }
        }
        vinfo_decref(held, po);
    }
    po->pr.handled = handled;
    vinfo_decref(zero, po);
    return tb;
}

/* A virtual exception's traceback entry, made only when the exception is
   (vt_entry_make): the entries so far, NULL for none, the code and the
   place, fixed, as making it reads them. The level it is the entry of is
   the one being compiled whenever one is computed: the entries of a level
   are made as an exception leaves it (unwind_inlined) and before a call
   is inlined into it (PsycoException_MakeEntries). */
#define iTBE_NEXT 1
#define iTBE_CODE 2
#define iTBE_LASTI 3
#define iTBE_LINENO 4
#define TBE_TOTAL 5

static source_virtual_t psyco_computed_tbentry;

static bool
compute_tbentry(PsycoObject *po, vinfo_t *v)
{
    vinfo_t **items = v->array->items, *tb;
    psyco_assert(CompileTime_Get(items[iTBE_CODE]->source)->value ==
                 (long)po->pr.co);
    tb =
        vt_entry_make(po, items[iTBE_NEXT],
                      (int)CompileTime_Get(items[iTBE_LASTI]->source)->value,
                      (int)CompileTime_Get(items[iTBE_LINENO]->source)->value);
    if (tb == NULL)
        return false;
    /* the fields read from it go with it */
    vinfo_array_shrink(po, v, 0);
    v->array = tb->array;
    tb->array = NullArray;
    vinfo_move(po, v, tb);
    return true;
}

static bool
tbentry_is(vinfo_t *v)
{
    return v != NULL && v->source == VirtualTime_New(&psyco_computed_tbentry);
}

static vinfo_t *
fixed_const(long value)
{
    return vinfo_new(CompileTime_NewSk(sk_new(value, SkFlagFixed)));
}

/* the entries of virtual exception 'x' and of its context and cause made */
static bool
chain_entries_made(PsycoObject *po, vinfo_t *x, int depth)
{
    vinfo_t *t;
    if (!PsycoException_IsVirtual(x) || depth > 100)
        return true;
    t = PsycoException_Item(x, iEXC_TRACEBACK);
    if (tbentry_is(t) && !compute_vinfo(t, po))
        return false;
    return chain_entries_made(po, PsycoException_Item(x, iEXC_CONTEXT),
                              depth + 1) &&
           chain_entries_made(po, PsycoException_Item(x, iEXC_CAUSE),
                              depth + 1);
}

/* the entries of the virtual exceptions this level holds made, as the
   level is left or a call inlined into it: those on its stack, handled or
   not, and 'val' with 'tb', an exception being raised (NULL for none) */
static bool
entries_made(PsycoObject *po, vinfo_t *val, vinfo_t *tb)
{
    vinfo_t **stack = po->vlocals.items + po->pr.stack_base;
    int i;
    if (tbentry_is(tb) && !compute_vinfo(tb, po))
        return false;
    if (!chain_entries_made(po, val, 0))
        return false;
    for (i = 0; i < po->pr.stack_level; i++) {
        vinfo_t *x = stack[i];
        if (tbentry_is(x) && !compute_vinfo(x, po))
            return false;
        if (handled_is(x))
            x = x->array->items[0];
        if (!chain_entries_made(po, x, 0))
            return false;
    }
    return true;
}

DEFINEFN
bool
PsycoException_MakeEntries(PsycoObject *po)
{
    return entries_made(po, NULL, NULL);
}

/* record a traceback entry for the current virtual Python exception, at
   'lasti' */
static void
traceback_at(PsycoObject *po, int lasti)
{
    vinfo_t *held;
    int lineno;
    /* LeJIT's own code stands for no frame */
    if (le_standin_code(po->pr.co))
        return;
    lineno = PyCode_Addr2Line(po->pr.co, lasti);

    if (!PycException_Is(po, &ERtPython)) {
        /* We only have a virtual-time exception (not set in Python), so
           its entry is virtual too, made when the exception is */
        vinfo_t *e = vinfo_new(VirtualTime_New(&psyco_computed_tbentry));
        e->array = array_new(TBE_TOTAL);
        e->array->items[iOB_TYPE] = fixed_const((long)&PyTraceBack_Type);
        e->array->items[iTBE_NEXT] = po->pr.tb;
        e->array->items[iTBE_CODE] = fixed_const((long)po->pr.co);
        e->array->items[iTBE_LASTI] = fixed_const(lasti);
        e->array->items[iTBE_LINENO] = fixed_const(lineno);
        po->pr.tb = e;
        return;
    }
    if (!frame_holds(po)) {
        /* Python exception is actually set at run-time */
        psyco_generic_call(po, cimpl_rt_traceback, CfNoReturnValue, "lvll",
                           (long)po->pr.co, LOC_GLOBALS, (long)lasti,
                           (long)lineno);
        return;
    }
    /* as in pbuiltin_getframe, before the frame object held is read */
    if (!PsycoException_MakeHandled(po))
        return;
    held = frame_held(po);
    if (frame_held_known(po))
        psyco_generic_call(po, cimpl_rt_traceback_held, CfNoReturnValue,
                           "vlvll", held, (long)po->pr.co, LOC_GLOBALS,
                           (long)lasti, (long)lineno);
    else {
        /* NULL only out of memory, with none held before */
        vinfo_t *f = psyco_generic_call(
            po, cimpl_rt_traceback_held, CfReturnTypePtr | CfNewRef, "vlvll",
            held, (long)po->pr.co, LOC_GLOBALS, (long)lasti, (long)lineno);
        if (f != NULL)
            frame_held_set(po, f, true);
    }
    vinfo_decref(held, po);
}

/* the traceback entry of an exception thrown into the generator's frame
   'f' (thrown_traceback) */
static void
cimpl_thrown_traceback(PyThreadState *ts, le_frame_t *f)
{
    PyFrameObject *o = le_frame_object_of(ts, f);
    if (o != NULL)
        PyTraceBack_Here(o);
}

/* As PsycoTraceBack_Here, for the exception a throw() raises as a
   resumable generator's frame is entered: its entry is the frame's own,
   at its place, and no frame it came out of is a callee of this one */
static void
thrown_traceback(PsycoObject *po, int pos)
{
    int lasti = le_place(le_code(po->pr.co), pos);
    vinfo_t *vts;
    if (!gen_frame_place(po, le_lasti_of(lasti)) ||
        (vts = le_tstate_load(po)) == NULL)
        return;
    psyco_generic_call(po, cimpl_thrown_traceback, CfNoReturnValue, "vv", vts,
                       psyco_frame_words_frame(po));
    vinfo_decref(vts, po);
}

/***************************************************************/
/***                      Initialization                       ***/
/***************************************************************/

DEFINEVAR source_known_t psyco_skZero;     /* known value 0 */
DEFINEVAR source_known_t psyco_skOne;      /* known value 1 */
DEFINEVAR source_known_t psyco_skNone;     /* known value 'Py_None' */
DEFINEVAR source_known_t psyco_skPy_False; /* known value 'Py_False' */
DEFINEVAR source_known_t psyco_skPy_True;  /* known value 'Py_True' */
DEFINEVAR source_known_t psyco_skNotImplemented;

static PyObject *s_builtin_object; /* intern string '__builtins__' */
struct varying_global_s;
static PyObject *
cimpl_load_global_miss(struct varying_global_s *vg);
static code_t *load_global_miss_glue;
static PyObject *
cimpl_module_attr_miss(struct varying_global_s *vg);
static code_t *module_attr_miss_glue;

/* the builtin super, called with no arguments before an attribute load
   (super_call_known), holding the class and first argument
   typeobject.c:super_init finds in the frame: they are read before the
   class is promoted, and the call compiled again after the promotion
   finds them here. Forced, it is the builtin super. */
static source_virtual_t pending_super;
#define iSUPER_CLASS (iOB_TYPE + 1)
#define iSUPER_SELF (iOB_TYPE + 2)

static bool
compute_pending_super(PsycoObject *po, vinfo_t *v);

INITIALIZATIONFN
void
psyco_pycompiler_init(void)
{
    Psyco_DefineMeta((void *)le_getframe, (void *)pbuiltin_getframe);
    s_builtin_object = PyUnicode_InternFromString("__builtins__");
    s_import = PyUnicode_InternFromString("__import__");
    s_initializing = PyUnicode_InternFromString("_initializing");
    s_name = PyUnicode_InternFromString("__name__");
    s_spec = PyUnicode_InternFromString("__spec__");
    s_match_args = PyUnicode_InternFromString("__match_args__");
    s_get = PyUnicode_InternFromString("get");
    s_build_class = PyUnicode_InternFromString("__build_class__");
    s_keys = PyUnicode_InternFromString("keys");
    s_all = PyUnicode_InternFromString("__all__");
    s_dict = PyUnicode_InternFromString("__dict__");
    s_annotations = PyUnicode_InternFromString("__annotations__");
    s_displayhook = PyUnicode_InternFromString("displayhook");
    if (s_builtin_object == NULL || s_initializing == NULL || s_name == NULL ||
        s_spec == NULL || s_match_args == NULL || s_get == NULL ||
        s_build_class == NULL || s_keys == NULL || s_all == NULL ||
        s_dict == NULL || s_annotations == NULL || s_displayhook == NULL)
        Py_FatalError("lejit: no names for the compiler");
    load_global_miss_glue = psyco_aligned_call_glue(cimpl_load_global_miss);
    module_attr_miss_glue = psyco_aligned_call_glue(cimpl_module_attr_miss);

    INIT_SVIRTUAL_NOCALL(psyco_handled, compute_handled, 0);
    INIT_SVIRTUAL_NOCALL(psyco_computed_tbentry, compute_tbentry, 0);

    psyco_skZero.refcount1_flags = SkFlagFixed;
    psyco_skZero.value = (long)0;
    psyco_skOne.refcount1_flags = SkFlagFixed;
    psyco_skOne.value = (long)1;
    psyco_skNone.refcount1_flags = SkFlagFixed;
    psyco_skNone.value = (long)Py_None;
    psyco_skPy_False.refcount1_flags = SkFlagFixed;
    psyco_skPy_False.value = (long)Py_False;
    psyco_skPy_True.refcount1_flags = SkFlagFixed;
    psyco_skPy_True.value = (long)Py_True;
    psyco_skNotImplemented.refcount1_flags = SkFlagFixed;
    psyco_skNotImplemented.value = (long)Py_NotImplemented;

    {
        int i;
        for (i = 0; i < LE_FRAME_WORDS_MAX; i++)
            INIT_SVIRTUAL(frame_words[i], compute_frame_word,
                          direct_compute_frame_word, 0, 0, 0);
    }
    ERtPython = psyco_vsource_not_important;
    EReturn = psyco_vsource_not_important;
    EContinue = psyco_vsource_not_important;
    EBreak = psyco_vsource_not_important;
    EInline = psyco_vsource_not_important;
    EYield = psyco_vsource_not_important;
    EStop = psyco_vsource_not_important;
    INIT_SVIRTUAL_NOCALL(pending_super, compute_pending_super, 1);
}

/***************************************************************/
/***                          Compiler                         ***/
/***************************************************************/

#define CHKSTACK(n)                                             \
    extra_assert(0 <= po->pr.stack_level + (n) &&               \
                 po->pr.stack_base + po->pr.stack_level + (n) < \
                     po->vlocals.count)

#define PUSH(v) (CHKSTACK(0), stack_a[po->pr.stack_level++] = v)
#define POP(targ)                             \
    do {                                      \
        CHKSTACK(-1);                         \
        targ = stack_a[--po->pr.stack_level]; \
        stack_a[po->pr.stack_level] = NULL;   \
    } while (0)
#define NTOP(n) (CHKSTACK(-(n)), stack_a[po->pr.stack_level - (n)])
#define TOP() NTOP(1)
#define POP_DECREF()          \
    do {                      \
        vinfo_t *v1;          \
        POP(v1);              \
        vinfo_decref(v1, po); \
    } while (0)
#define POP_DECREF_N(n)              \
    do {                             \
        int pops = (n);              \
        while (pops--) POP_DECREF(); \
    } while (0)

/* the cases that replace the top items with what psycofn makes of them */
#define UNARY_OPCODE(opcode, psycofn) \
    case opcode:                      \
        x = psycofn(po, TOP());       \
        if (x == NULL)                \
            break;                    \
        POP_DECREF();                 \
        PUSH(x);                      \
        goto fine
/* a special method the operator calls may be inlined, its body
   returning into the instruction's end (pr.inline_tail) */
#define BINARY_OPCODE(opcode, psycofn)              \
    case opcode:                                    \
        po->pr.inline_tail = LE_INLINE_CONT_OP | 2; \
        po->pr.inline_op = (const void *)psycofn;   \
        po->pr.inline_a = NTOP(2);                  \
        po->pr.inline_b = NTOP(1);                  \
        x = psycofn(po, NTOP(2), NTOP(1));          \
        po->pr.inline_tail = 0;                     \
        po->pr.inline_op = NULL;                    \
        if (x == NULL)                              \
            break;                                  \
        POP_DECREF();                               \
        POP_DECREF();                               \
        PUSH(x);                                    \
        goto fine
/* ** and **=, whose third argument is None */
#define POWER_OPCODE(opcode, psycofn)         \
    case opcode:                              \
        u = psyco_vi_None();                  \
        x = psycofn(po, NTOP(2), NTOP(1), u); \
        vinfo_decref(u, po);                  \
        if (x == NULL)                        \
            break;                            \
        POP_DECREF();                         \
        POP_DECREF();                         \
        PUSH(x);                              \
        goto fine

#define GETCONST(i) (PyTuple_GET_ITEM(co->co_consts, i))
#define GETNAMEV(i) (PyTuple_GET_ITEM(co->co_names, i))

#define GETLOCAL(i) (LOC_LOCALS_PLUS[i])
#define SETLOCAL(i, v) set_local(po, i, v)

/* how many run-time words holding a reference letting go of 'vi' drops,
   'vi' and the virtual values in it held only here; 2 for more, or any
   held elsewhere */
static int
words_dropped(vinfo_t *vi, int depth)
{
    int i, n = 0;
    if (vi == NULL || is_compiletime(vi->source))
        return 0;
    if (vi->refcount != 1 || depth > 3)
        return 2;
    if (is_runtime(vi->source))
        return has_rtref(vi->source) ? 1 : 0;
    for (i = 0; i < vi->array->count && n < 2; i++)
        n += words_dropped(vi->array->items[i], depth + 1);
    return n;
}

/* whether letting go of 'old', which 'v' replaces (NULL: nothing does),
   frees it in one call, if it is freed, and runs nothing after: it drops
   one word, a compact instance's block for one; a virtual value replaced
   by one of its kind has its parts moved to the new one's places after
   its release (psyco_rebind_local) */
static inline char
free_ends_here(vinfo_t *old, vinfo_t *v)
{
    return old != NULL && words_dropped(old, 0) == 1 &&
           (is_runtime(old->source) || v == NULL || old->source != v->source);
}

/* local i becomes 'v', and what it was goes: where that is a word its
   frame still holds, it is taken from the frame first, to be dropped here
   as ceval drops it */
static inline void
set_local(PsycoObject *po, int i, vinfo_t *v)
{
    vinfo_t *old = LOC_LOCALS_PLUS[i];
    if (psyco_frame_word_index(old) >= 0 && !compute_vinfo(old, po)) {
        /* out of memory: the frame keeps it */
        vinfo_decref(old, po);
        LOC_LOCALS_PLUS[i] = NULL;
    }
    psyco_rebind_local(po, &LOC_LOCALS_PLUS[i], v);
}

/* local i becomes 'v' as the last thing the instruction does, the stack
   already as after it: the free of the old value, where it is a run-time
   one freed in one call, can hand the frame to ceval after the
   instruction (codegen.c:resume_innermost) */
static void
set_local_last(PsycoObject *po, int i, vinfo_t *v)
{
    po->pr.free_ends = free_ends_here(LOC_LOCALS_PLUS[i], v);
    set_local(po, i, v);
    po->pr.free_ends = 0;
}

#define STACK_POINTER() (stack_a + po->pr.stack_level)
/* a callable and the NULL beside it, for a call */
#if LE_HAS_CALLABLE_UNDER_NULL
#define PUSH_WITH_NULL(v) (PUSH(v), PUSH(psyco_vi_Zero()))
#else
#define PUSH_WITH_NULL(v) (PUSH(psyco_vi_Zero()), PUSH(v))
#endif
#define INSTR_OFFSET() (next_instr)
#define STACK_LEVEL() (po->pr.stack_level)
#define JUMPBY(offset) (next_instr += (offset))
#define JUMPTO(target) (next_instr = (target))

/* a place ceval keeps on the value stack: CALL_FINALLY's return offset, or
   the lasti a handler is given. ceval's int object for it, or, where the
   frame holds a handler's lasti as a tagged int, that word, which is no
   object. One constant per value, so that two states pushing it compare
   equal (a fixed constant must match exactly) */
static vinfo_t *
offset_int(int offset)
{
#if LE_HAS_TAGGED_LASTI
    return vinfo_new(CompileTime_NewSk(
        sk_new((long)PyStackRef_TagInt(offset).bits, SkFlagFixed)));
#else
    static PyObject *ints = NULL;
    PyObject *o, *x;
    if (ints == NULL && (ints = PyDict_New()) == NULL)
        OUT_OF_MEMORY();
    x = PyLong_FromLong(offset);
    if (x == NULL || (o = PyDict_SetDefault(ints, x, x)) == NULL)
        OUT_OF_MEMORY();
    Py_INCREF(o);
    Py_DECREF(x);
    return vinfo_new(
        CompileTime_NewSk(sk_new((long)o, SkFlagFixed | SkFlagPyObj)));
#endif
}

DEFINEFN bool
psyco_is_offset_int(vinfo_t *v)
{
    source_known_t *sk;
    if (!is_compiletime(v->source))
        return false;
    sk = CompileTime_Get(v->source);
#if LE_HAS_TAGGED_LASTI
    return !(sk->refcount1_flags & SkFlagPyObj) &&
           (sk->value & Py_INT_TAG) == Py_INT_TAG;
#else
    return (sk->refcount1_flags & SkFlagPyObj) &&
           PyLong_CheckExact((PyObject *)sk->value);
#endif
}

static int
offset_int_value(vinfo_t *v)
{
    long w = CompileTime_Get(v->source)->value;
#if LE_HAS_TAGGED_LASTI
    return (int)PyStackRef_UntagInt((_PyStackRef){.bits = (uintptr_t)w});
#else
    return (int)PyLong_AsLong((PyObject *)w);
#endif
}

/* ceval's UNWIND_EXCEPT_HANDLER: drop what the handler left above its six
   items, then restore the saved exc_info from the bottom three */
static void
unwind_except_handler(PsycoObject *po, le_block_t *b, bool unwind)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *type, *value, *tb;
    extra_assert(STACK_LEVEL() >= b->b_level + 3);
    while (unwind && STACK_LEVEL() > b->b_level + 3) POP_DECREF();
    POP(type);
    POP(value);
    POP(tb);
    /* a marker still virtual: the thread's never changed */
    if (!handled_is(value) &&
        pin_contexts(po, PycException_Occurred(po) && PycException_IsPython(po)
                             ? po->pr.val
                             : NULL))
        psyco_generic_call(po, cimpl_pop_exc_info, CfNoReturnValue, "vvv",
                           type, value, tb);
    vinfo_decref(tb, po);
    vinfo_decref(value, po);
    vinfo_decref(type, po);
}

/* the innermost block, which must be an except handler, popped and
   unwound; false with ceval's SystemError if it is another */
static bool
pop_except_handler(PsycoObject *po, bool unwind)
{
    le_block_t *b = block_pop(po);
    if (b->b_type != EXCEPT_HANDLER) {
        PycException_SetString(po, PyExc_SystemError,
                               "popped block is not an except handler");
        return false;
    }
    unwind_except_handler(po, b, unwind);
    return true;
}

#define SAVE_NEXT_INSTR(nextinstr1) (po->pr.next_instr = (nextinstr1))

/* Jumps, for the cases translated from ceval.c. A case that
   jumped ends with JUMPED(): the next merge point is the target's.
   JUMP_IF_CC(cc, JUMP, npop, forget) jumps where cc holds. A run-time cc
   is a branch to the target's merge point, compiled later from there
   (psyco_compile_cond); the top npop (0 or 1) values are popped on that
   path at the target (NEXT_INSTR_POP), because they must still be on the
   stack when the branch saves its state. forget is the policy's
   ('forget', 'before_branch'). A cc known now jumps or falls through
   without code. Where cc doesn't hold, the case goes on. */
#define JUMPED()                                                      \
    do {                                                              \
        mp = psyco_next_merge_point(po->pr.merge_points, next_instr); \
        goto fine;                                                    \
    } while (0)
#define JUMP_IF_CC(cc, JUMP, npop, forget)                                    \
    do {                                                                      \
        extra_assert((npop) == 0 || (npop) == 1);                             \
        if ((int)(cc) < CC_TOTAL) {                                           \
            int current_instr = next_instr;                                   \
            JUMP;                                                             \
            if (npop)                                                         \
                next_instr |= NEXT_INSTR_POP;                                 \
            SAVE_NEXT_INSTR(next_instr);                                      \
            if (forget)                                                       \
                Psyco_ForgetClasses(po);                                      \
            psyco_compile_cond(                                               \
                po, psyco_exact_merge_point(po->pr.merge_points, next_instr), \
                (cc));                                                        \
            next_instr = current_instr;                                       \
        }                                                                     \
        else if ((cc) == CC_ALWAYS_TRUE) {                                    \
            JUMP;                                                             \
            if (npop)                                                         \
                POP_DECREF();                                                 \
            JUMPED();                                                         \
        }                                                                     \
    } while (0)

/***************************************************************/
/***   LOAD_GLOBAL tricks                                    ***/

/* copy-on-write: snapshots and forked branches share the dict */
static void
mark_in(PyObject **marks, PyObject *key)
{
    PyObject *old = *marks;
    PyObject *d;
    if (old != NULL && PyDict_GetItem(old, key) != NULL)
        return;
    d = old == NULL ? PyDict_New() : PyDict_Copy(old);
    if (d == NULL || PyDict_SetItem(d, key, Py_True))
        OUT_OF_MEMORY();
    Py_XDECREF(old);
    *marks = d;
}

static void
mark_varying(PsycoObject *po, PyObject *key)
{
    mark_in(&po->pr.changing_globals, key);
}

/* a name the code stores or deletes is loaded at run time by that code
   only; in a function inlined here, a guard sees whether it changed */
static void
mark_stored(PsycoObject *po, PyObject *name)
{
    if (po->pr.inline_depth == 0)
        mark_in(&po->pr.stored_globals, name);
}

static bool
is_marked(PyObject *marks, PyObject *key)
{
    return marks != NULL && PyDict_GetItem(marks, key) != NULL;
}

DEFINEFN
PyObject *
psy_get_builtins(PyObject *globals)
{
    static PyObject *minimal_builtins = NULL;
    PyObject *builtins;
    /* code copied from frameobject.c */
    builtins = PyDict_GetItem((PyObject *)globals, s_builtin_object);
    if (builtins) {
        if (PyDict_Check(builtins))
            goto done;
        if (PyModule_Check(builtins)) {
            builtins = PyModule_GetDict(builtins);
            if (builtins) {
                psyco_assert(PyDict_Check(builtins));
                goto done;
            }
        }
    }
    /* No builtins!  Make up a minimal one
       Give them 'None', at least. */
    if (minimal_builtins == NULL) {
        minimal_builtins = PyDict_New();
        if (minimal_builtins == NULL ||
            PyDict_SetItemString(minimal_builtins, "None", Py_None) < 0)
            OUT_OF_MEMORY();
    }
    builtins = minimal_builtins;
done:
    return builtins;
}

/* Cached LOAD_GLOBAL. The name is looked up now, as
   cimpl_load_global does at run time, and the value becomes a
   compile-time constant behind a guard (x64/ipyencoding.c:
   psyco_global_guard). A name found in globals is guarded as Psyco did:
   the keys of globals still have the shape, and hold the same name and
   value at the entry, written into the code, so writes to other names
   don't fail it. A name found in builtins relies on its absence from
   globals too: the guard walks the probe of globals as it was, slot by
   slot (psyco_global_absent), then compares the version tag of builtins
   (PEP 509: every change to a dict gives it a new tag, unique in the
   process) with one written into the code. Where the probe can't be
   shown so (a long one, a hash too like the name's), and for a name not
   found, which is loaded at run time behind the guard, it is the version
   tags of both dicts, kept in a per-site record.
   A failed guard jumps to do_changed_global, which redoes the lookup: the
   same object re-arms the guard (the entry moved, another name of the
   module was written, or the probe an absent guard walks changed, which
   is shown again for the keys now: psyco_global_absent_rearm) and
   resumes; anything else respawns into a version
   where the name is varying, read from its entry with C only on a miss
   (load_global_varying), and the guard's jump goes straight there. An
   entry guard also fails when only its entry moved (the keys resized), so
   its varying version starts with a check of the name's entry, where the
   guard was moved to at the respawn: a mismatch calls do_stale_global,
   which moves guard, check and load to where the name is now, then resumes
   after the guard if the name holds its value again, as do_changed_global
   does, or goes on in the varying version. The code's owner holds name
   and value, so the entry compared can't hold another object at the same
   address, and holds builtins, whose tag the guard reads; globals stays
   borrowed: a new dict at its address is looked up again. The records
   live as long as the owner.
   Where dicts have watchers the load has no guard but a spot (pobject.h,
   le_global_spot_t), which LeJIT's watcher makes a jump to
   do_changed_global when the name changes in globals, or in builtins for
   a name globals lack, or the dict is cleared, refilled or freed. The
   same object arms the spot again; anything else respawns into the
   varying version, as does a name whose spots tripped
   LE_GLOBAL_SPOT_TRIPS times (a counter), whose later loads have the
   guard. */
typedef union {
    global_patch_t entry;
    uint64_t tags[2]; /* of globals and builtins */
    global_absent_patch_t absent;
} global_guard_t;

/* all borrowed; the owner holds name, value and builtins */
typedef struct changed_global_s {
    PyObject *name;
    PyObject *value; /* the value compiled in, or NULL */
    PyObject *globals;
    PyObject *builtins; /* the frame's (LOC_BUILTINS), which a new
                           globals['__builtins__'] doesn't change; NULL
                           for a module's attribute */
    PyObject *module;   /* the module whose dict 'globals' is, or NULL */
    global_guard_t *guard;
    struct le_global_spot_s *spot; /* the spot form's */
    code_t *resume;                /* after the guard's jump */
    char form;
} changed_global_t;
/* the guard's forms; the spot, where dicts have watchers, is no guard:
   the watcher makes it a jump here when the name changes */
enum { GLOBAL_TAGS, GLOBAL_ENTRY, GLOBAL_ABSENT, GLOBAL_SPOT };

/* The shape of the keys of a dict and where in them the entry holding
   name and value has its key, its value in the next word: false if there
   is none (a key equal to the name but another object, values kept apart
   from the keys, or keys too large for the code's 32-bit fields). */
static bool
global_entry_find(PyObject *globals, PyObject *name, PyObject *value,
                  long *shape, long *offset)
{
    PyDictObject *mp = (PyDictObject *)globals;
    le_dictkeys_t *keys = (le_dictkeys_t *)mp->ma_keys;
    Py_ssize_t i;
    if (mp->ma_values != NULL)
        return false;
    for (i = 0; i < keys->dk_nentries; i++) {
        PyObject **key = le_dict_key_slot(keys, i);
        if (key[0] == name && key[1] == value) {
            *shape = le_dict_shape(keys);
            *offset = (char *)key - (char *)keys;
            return *offset + 2 * sizeof(PyObject *) <= INT32_MAX;
        }
    }
    return false;
}

static void
global_tags_set(global_guard_t *guard, PyObject *globals, PyObject *builtins)
{
#if LE_HAS_DICT_VERSION_TAG
    guard->tags[0] = ((PyDictObject *)globals)->ma_version_tag;
    guard->tags[1] = ((PyDictObject *)builtins)->ma_version_tag;
#else
    /* the entry form, which reads none, has them where there are none */
    uint64_t *g = le_dict_counter((PyDictObject *)globals);
    uint64_t *b = le_dict_counter((PyDictObject *)builtins);
    guard->tags[0] = g != NULL ? *g : 0;
    guard->tags[1] = b != NULL ? *b : 0;
#endif
}

/* the entry guard being respawned, whose version load_global_cached
   compiles, is the compile's respawning_global (codemanager.h) */

#if ALL_CHECKS
DEFINEVAR long psyco_stat_global_fails = 0;
#endif

#if LE_HAS_DICT_WATCHERS
/* the name's spots tripped often, in globals or builtins */
static bool
global_churns(PyObject *globals, PyObject *builtins, PyObject *name)
{
    return le_global_spot_trips(globals, name) >= LE_GLOBAL_SPOT_TRIPS ||
           (builtins != NULL &&
            le_global_spot_trips(builtins, name) >= LE_GLOBAL_SPOT_TRIPS);
}
#endif

static code_t *
do_changed_global(changed_global_t *cg)
{
    long shape, offset;
    code_t *code;
    changed_global_t *prev = le_compiler()->respawning_global;
    PyObject *x = PyDict_GetItem(cg->globals, cg->name);
    LE_STAT(psyco_stat_global_fails++);
    if (x == NULL && cg->form != GLOBAL_ENTRY && cg->builtins != NULL)
        x = PyDict_GetItem(cg->builtins, cg->name);
#if LE_HAS_DICT_WATCHERS
    if (cg->form == GLOBAL_SPOT) {
        /* a name that keeps changing is loaded at run time from here on */
        if (x == cg->value &&
            !global_churns(cg->globals, cg->builtins, cg->name) &&
            le_global_spot_rearm(cg->spot))
            return psyco_dont_respawn(cg, sizeof(*cg));
        le_compiler()->respawning_global = NULL;
        code = psyco_do_respawn(cg, sizeof(*cg));
        le_compiler()->respawning_global = prev;
        return code;
    }
#endif
    if (x != cg->value) {
        /* the respawn compiles a version that never comes back here */
        if (cg->form == GLOBAL_ENTRY && x != NULL &&
            global_entry_find(cg->globals, cg->name, x, &shape, &offset))
            psyco_global_guard_move(&cg->guard->entry, shape, offset);
        le_compiler()->respawning_global =
            cg->form == GLOBAL_ENTRY ? cg : NULL;
        code = psyco_do_respawn(cg, sizeof(*cg));
        le_compiler()->respawning_global = prev;
        return code;
    }
    if (cg->form == GLOBAL_TAGS)
        global_tags_set(cg->guard, cg->globals, cg->builtins);
    else if (cg->form == GLOBAL_ABSENT)
        psyco_global_absent_rearm(&cg->guard->absent, cg->globals,
                                  cg->builtins, cg->name);
    else if (global_entry_find(cg->globals, cg->name, x, &shape, &offset))
        psyco_global_guard_move(&cg->guard->entry, shape, offset);
    else
        return psyco_do_respawn(cg, sizeof(*cg));
    return psyco_dont_respawn(cg, sizeof(*cg));
}

/* o is a lazy import's proxy (PEP 810), which only a load at run time
   may replace with its module */
static inline bool
le_lazy_import(PyObject *o)
{
#if LE_HAS_LAZY_IMPORT_REIFY_LINKABLE
    return PyLazyImport_CheckExact(o);
#else
    (void)o;
    return false;
#endif
}

/* A varying global's load (psyco_global_load) and its miss, which moves
   the code's entry to where globals now hold the name. All borrowed; the
   owner holds name and builtins. */
typedef struct varying_global_s {
    global_patch_t entry;
    PyObject *globals, *builtins, *name;
    PyObject *module; /* as changed_global_t's */
} varying_global_t;

static PyObject *
cimpl_load_global(PyObject *globals, PyObject *builtins, PyObject *w);

static PyObject *
cimpl_load_global_miss(varying_global_t *vg)
{
    long shape, offset;
    PyObject *x = cimpl_load_global(vg->globals, vg->builtins, vg->name);
    if (x != NULL &&
        global_entry_find(vg->globals, vg->name, x, &shape, &offset))
        psyco_global_guard_move(&vg->entry, shape, offset);
    return x;
}

/* A module attribute's miss: the value with a new reference, its entry
   moved to where the dict now holds it, or NULL with no exception, for
   which the compiled code calls PyObject_GetAttr (the name gone, or a lazy
   import's proxy) */
static PyObject *
cimpl_module_attr_miss(varying_global_t *vg)
{
    long shape, offset;
    PyObject *x = PyDict_GetItem(vg->globals, vg->name);
    if (x == NULL || le_lazy_import(x) ||
        !global_entry_find(vg->globals, vg->name, x, &shape, &offset))
        return NULL;
    psyco_global_guard_move(&vg->entry, shape, offset);
    Py_INCREF(x);
    return x;
}

/* Emitted whether or not globals hold the name now (a shape of -1 never
   matches), so that a replay changes the compiler's state the same way.
   For a module's attribute ('module' set, 'builtins' NULL) a miss the
   dict doesn't answer is PyObject_GetAttr. */
static bool
load_global_varying(PsycoObject *po, PyObject *globals, PyObject *builtins,
                    PyObject *module, PyObject *name, varying_global_t **vgp,
                    vinfo_t **result)
{
    static varying_global_t respawn_vg; /* written for trashed code only */
    varying_global_t *vg;
    PyObject *x = PyDict_GetItem(globals, name);
    long shape = -1, offset = 0;
    vinfo_t *v;
    if (x != NULL && !global_entry_find(globals, name, x, &shape, &offset))
        shape = -1;
    if (is_respawning(po))
        vg = &respawn_vg;
    else {
        vg = le_piece_alloc(sizeof(varying_global_t));
        vg->globals = globals;
        vg->builtins = builtins;
        vg->module = module;
        le_piece_pin(module != NULL ? module : builtins);
        vg->name = name;
        le_piece_pin(name);
        if (vgp != NULL)
            *vgp = vg;
    }
    v = psyco_global_load(
        po, globals, name, &vg->entry, shape, offset,
        module != NULL ? module_attr_miss_glue : load_global_miss_glue, vg);
    if (runtime_condition_f(po, CC_E)) {
        vinfo_decref(v, po);
        if (module != NULL) {
            vinfo_t *vm = vinfo_new(CompileTime_New((long)module));
            vinfo_t *vn = vinfo_new(CompileTime_New((long)name));
            v = psyco_generic_call(po, PyObject_GetAttr,
                                   CfCommonNewRefPyObject, "vv", vm, vn);
            vinfo_decref(vn, po);
            vinfo_decref(vm, po);
            *result = v;
            return v != NULL;
        }
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return false;
    }
    v->source = add_rtref(v->source);
    *result = v;
    return true;
}

/* The check at the start of an entry guard's varying version
   (psyco_global_stale) and its mismatch. All borrowed: the owner holds
   name, value and the guard. */
typedef struct {
    global_patch_t check;
    global_patch_t *guard;
    varying_global_t *vg;
    PyObject *globals, *name, *value;
    code_t *resume;  /* after the guard's jump, or NULL */
    code_t *varying; /* after the check */
} stale_global_t;

static code_t *
do_stale_global(stale_global_t *sg)
{
    long shape, offset;
    PyObject *x = PyDict_GetItem(sg->globals, sg->name);
    if (x == NULL ||
        !global_entry_find(sg->globals, sg->name, x, &shape, &offset))
        return sg->varying; /* its load calls C */
    psyco_global_guard_move(sg->guard, shape, offset);
    psyco_global_guard_move(&sg->check, shape, offset);
    psyco_global_guard_move(&sg->vg->entry, shape, offset);
    return x == sg->value && sg->resume != NULL ? sg->resume : sg->varying;
}

/* the varying version of cg's guard, just respawned: the code is entered
   from the guard's jump, with the state the guard left */
static bool
load_global_rearmed(PsycoObject *po, changed_global_t *cg, vinfo_t **result)
{
    long shape = -1, offset = 0;
    code_t *stub;
    stale_global_t *sg;
    PyObject *x = PyDict_GetItem(cg->globals, cg->name);
    if (x != NULL &&
        !global_entry_find(cg->globals, cg->name, x, &shape, &offset))
        shape = -1;
    sg = psyco_new_stub(po, &do_stale_global, sizeof(stale_global_t), &stub);
    sg->guard = &cg->guard->entry;
    sg->globals = cg->globals;
    sg->name = cg->name;
    sg->value = cg->value;
    sg->resume = cg->resume;
    LE_RELOC_SLOT(&sg->resume);
    psyco_global_stale(po, cg->globals, cg->name, &sg->check, shape, offset,
                       stub);
    sg->varying = po->code;
    LE_RELOC_SLOT(&sg->varying);
    return load_global_varying(po, cg->globals, cg->builtins, cg->module,
                               cg->name, &sg->vg, result);
}

#if ALL_CHECKS
/* what a cached site's read depends on, for LE_LOG_READ: 0 if unknown */
static unsigned long
globals_witness(PyObject *globals, PyObject *builtins)
{
    global_guard_t tags;
    global_tags_set(&tags, globals, builtins != NULL ? builtins : globals);
    if (tags.tags[0] == 0 || tags.tags[1] == 0)
        return 0;
    return (unsigned long)(tags.tags[0] * 1000003u ^ tags.tags[1]);
}
#endif

/* The value at 'name' in 'globals', then 'builtins', cached; or, with
   'module' set and 'builtins' NULL, a module's attribute from its dict
   'globals', whose guard is always the entry form, which reads no tags:
   for a name the dict holds in no entry, one that never matches, so the
   first run makes it varying. A name varying in one is marked by itself,
   in the other by (module, name). A value that may die while the code
   lives (codemanager.h:le_looks_short_lived) is loaded at run time from
   the start: the code would hold it as a constant after the program
   rebinds the name and lets it go.
   Returns true with *result a new vinfo, or with *result NULL if it isn't
   cached here (the caller loads it at run time); false on error. */
static bool
load_cached(PsycoObject *po, PyObject *globals, PyObject *builtins,
            PyObject *module, PyObject *name, vinfo_t **result)
{
    static global_guard_t respawn_guard; /* written for trashed code only */
    PyObject *value, *key = name;
    global_guard_t *guard, tags;
    condition_code_t cc;
    changed_global_t *cg;
    global_absent_t absent;
    long shape = 0, offset = 0;
    char form = GLOBAL_TAGS;
    bool varying, uncounted = false, spot = false;
    PyObject *seen, *in_globals;

    *result = NULL;
    if (module != NULL && (key = PyTuple_Pack(2, module, name)) == NULL)
        OUT_OF_MEMORY();
    varying = is_marked(po->pr.changing_globals, key) ||
              (module == NULL && po->pr.inline_depth == 0 &&
               is_marked(po->pr.stored_globals, name));
    if (module != NULL)
        Py_DECREF(key);
    if (varying)
        return load_global_varying(po, globals, builtins, module, name, NULL,
                                   result);

    value = in_globals = PyDict_GetItem(globals, name);
    if (value != NULL) {
        if (global_entry_find(globals, name, value, &shape, &offset))
            form = GLOBAL_ENTRY;
    }
    else if (module == NULL) {
        value = PyDict_GetItem(builtins, name);
        if (value != NULL && psyco_global_absent(globals, name, &absent))
            form = GLOBAL_ABSENT;
    }
    if (module != NULL && form != GLOBAL_ENTRY) {
        form = GLOBAL_ENTRY;
        shape = -1; /* never matches: the first run respawns */
    }
#if !LE_HAS_DICT_VERSION_TAG
    /* the other forms compare the counts of LeJIT's dict watcher */
    uncounted = form != GLOBAL_ENTRY &&
                (le_dict_counter((PyDictObject *)globals) == NULL ||
                 le_dict_counter((PyDictObject *)builtins) == NULL);
#endif
    seen = value;
    varying = uncounted || (value != NULL && le_looks_short_lived(value));
#if LE_HAS_DICT_WATCHERS
    /* a spot needs no guard: the watcher tells of the name's changes,
       until it changes too often */
    spot = !varying && (module == NULL || value != NULL) &&
           !global_churns(globals, builtins, name) &&
           le_dict_watch((PyDictObject *)globals) &&
           (builtins == NULL || le_dict_watch((PyDictObject *)builtins));
#endif

    /* A respawn replays compilation from the block's snapshot with the
       dicts as they are then, so the site decides from the log. Every
       form of the guard changes the compiler's state in the same way, and
       a replay's guard is trashed, so a replay that now finds another
       value only needs a form that shows any value: the entry form.
       Whether a value looks short-lived changes with its qualified name
       or its module, which the dicts' tags don't see. */
    LE_LOG_READ(po, seen, globals_witness(globals, builtins));
    LE_LOG_READ(po, varying, 0);
#if LE_HAS_DICT_WATCHERS
    LE_LOG_READ(po, spot, 0);
#endif
    if (varying)
        return load_global_varying(po, globals, builtins, module, name, NULL,
                                   result);
    if (spot) {
        value = seen;
        form = GLOBAL_SPOT;
    }
    else if (seen != value || uncounted) {
        value = seen;
        form = GLOBAL_ENTRY;
        shape = -1;
        offset = 0;
    }
    if (form == GLOBAL_SPOT) {
        guard = NULL;
        cc = psyco_global_spot(po);
    }
    else {
        if (is_respawning(po))
            guard = &respawn_guard;
        else
            guard = le_piece_alloc(sizeof(global_guard_t));
        if (module != NULL)
            memset(&tags, 0, sizeof(tags));
        else
            global_tags_set(&tags, globals, builtins);
        if (form == GLOBAL_TAGS)
            *guard = tags;
        cc = psyco_global_guard(
            po, globals, builtins, name, value,
            form == GLOBAL_ENTRY ? &guard->entry : NULL, shape, offset,
            form == GLOBAL_ABSENT ? &absent : NULL, &guard->absent,
            form == GLOBAL_TAGS ? guard->tags : tags.tags);
    }
    if (cc == CC_ERROR)
        return false;

    if (detect_respawn(po)) {
        /* the guard failed and the value really changed: from here on this
           name is loaded at run time */
        changed_global_t *rg = le_compiler()->respawning_global;
        if (module != NULL) {
            key = PyTuple_Pack(2, module, name);
            if (key == NULL)
                OUT_OF_MEMORY();
            mark_varying(po, key);
            Py_DECREF(key);
        }
        else
            mark_varying(po, name);
        if (rg != NULL && !is_respawning(po) && rg->name == name &&
            rg->globals == globals && rg->builtins == builtins &&
            rg->module == module)
            return load_global_rearmed(po, rg, result);
        return load_global_varying(po, globals, builtins, module, name, NULL,
                                   result);
    }
    cg = (changed_global_t *)psyco_prepare_respawn_ex(
        po, cc, &do_changed_global, sizeof(changed_global_t));
    if (cg != NULL) {
        cg->resume = po->code;
        LE_RELOC_SLOT(&cg->resume);
        cg->name = name;
        le_piece_pin(name);
        cg->value = value;
        le_piece_pin(value);
        cg->globals = globals;
        cg->builtins = builtins;
        cg->module = module;
        le_piece_pin(module != NULL ? module : builtins);
        cg->guard = guard;
        cg->form = form;
#if LE_HAS_DICT_WATCHERS
        if (form == GLOBAL_SPOT) {
            code_t *end = psyco_respawn_jump_end(cg, sizeof(*cg));
            /* a name globals hold changes only there */
            cg->spot = le_global_spot_new(
                end - SIZE_OF_FAR_JUMP, le_jump_target(end), name, globals,
                in_globals != NULL ? NULL : builtins);
        }
#endif
    }
    /* not found: a run-time load raises NameError; the guard catches a
       later definition. A lazy import's proxy is replaced by the run-time
       load, which imports then, as ceval does; the guard then fails. */
    if (value != NULL && !le_lazy_import(value)) {
        Py_INCREF(value);
        *result =
            vinfo_new(CompileTime_NewSk(sk_new((long)value, SkFlagPyObj)));
    }
    return true;
}

/* LOAD_GLOBAL's (load_cached) */
static bool
load_global_cached(PsycoObject *po, PyObject *name, vinfo_t **result)
{
    PyObject *globals, *builtins;
    *result = NULL;
    if (!is_compiletime(LOC_GLOBALS->source) ||
        !is_compiletime(LOC_BUILTINS->source))
        return true;
    globals = (PyObject *)CompileTime_Get(LOC_GLOBALS->source)->value;
    builtins = (PyObject *)CompileTime_Get(LOC_BUILTINS->source)->value;
    if (!PyDict_CheckExact(globals) || !PyDict_CheckExact(builtins))
        return true;
    /* a standin's globals and builtins are its module's own, set as LeJIT
       starts and never changed: their values are constants, unguarded */
    if (le_standin_code(po->pr.co)) {
        PyObject *value = PyDict_GetItem(globals, name);
        if (value == NULL)
            value = PyDict_GetItem(builtins, name);
        if (value != NULL) {
            le_piece_pin(value);
            Py_INCREF(value);
            *result =
                vinfo_new(CompileTime_NewSk(sk_new((long)value, SkFlagPyObj)));
            return true;
        }
    }
    return load_cached(po, globals, builtins, NULL, name, result);
}

DEFINEFN
bool
psyco_module_attr_cached(PsycoObject *po, PyObject *module, PyObject *name,
                         vinfo_t **result)
{
    PyObject *dict = PyModule_GetDict(module); /* borrowed */
    *result = NULL;
    if (dict == NULL || !PyDict_CheckExact(dict))
        return true;
    le_piece_pin(module); /* the run-time load names it */
    return load_cached(po, dict, NULL, module, name, result);
}

/* CALL_FUNCTION (oparg positional arguments), CALL_FUNCTION_KW (oparg
   arguments, the last ones named by the constant tuple on top) and CALL
   (oparg arguments, the last ones named by 'kwnames', its KW_NAMES
   constant, or none), as 3.7's call_function(). The stack, top down:
   [names tuple], arguments, and the callable under them or under the NULL
   beside them. *stack_to_pop counts everything including the callable
   (not the NULL). Keyword arguments are pending keywords
   (pdictobject.c), which a Python function's call binds, a vectorcall
   passes with their names tuple, and anything else makes into the dict
   CPython makes: duplicates are impossible here (the
   bytecode compiler rejects them) and the callee checks the rest. */
#if LE_HAS_OPCODE_CALL
/* where the KW_NAMES naming the keyword arguments of the CALL at 'pos'
   (its first unit) starts, with its EXTENDED_ARGs, or -1 for none. A
   PRECALL comes between where CPython has one (mergepoints.c refuses code
   without it). */
static int
call_kwnames_start(le_code_t c, int pos)
{
    if (LE_HAS_OPCODE_PRECALL)
        le_prev(c, &pos);
    if (le_prev(c, &pos).op != KW_NAMES)
        return -1;
    return pos;
}

/* the keyword names of the CALL at 'pos': the constant of its KW_NAMES,
   or NULL for none */
static PyObject *
call_kwnames(PyCodeObject *co, int pos)
{
    le_code_t c = le_code(co);
    int p = call_kwnames_start(c, pos);
    return p < 0 ? NULL : PyTuple_GET_ITEM(co->co_consts, le_instr(c, p).arg);
}
#endif

static void
end_call_site(PsycoObject *po)
{
    po->pr.call_site = 0;
    po->pr.inline_tail = 0;
    po->pr.main_call = 0;
}

static vinfo_t *
psyco_ext_do_calls(PsycoObject *po, int oparg, bool kw_on_stack,
                   PyObject *kwnames, vinfo_t *callable, vinfo_t **stack_top,
                   int *stack_to_pop)
{
    int na = oparg, nk = 0;
    vinfo_t **args;
    vinfo_t *vargs = NULL;
    vinfo_t *wdict = NULL;
    vinfo_t *result = NULL;

    if (kw_on_stack) {
        vinfo_t *names = stack_top[-1];
        if (!is_compiletime(names->source) ||
            !PyTuple_CheckExact(
                kwnames = (PyObject *)CompileTime_Get(names->source)->value) ||
            PyTuple_GET_SIZE(kwnames) > oparg) {
            PycException_SetString(po, PyExc_SystemError,
                                   "bad CALL_FUNCTION_KW keyword names");
            return NULL;
        }
        stack_top--;
    }
    if (kwnames != NULL) {
        nk = PyTuple_GET_SIZE(kwnames);
        na = oparg - nk;
    }
    args = stack_top - oparg;
    *stack_to_pop = oparg + 1 + kw_on_stack;

    if (nk == 0)
        wdict = psyco_vi_Zero(); /* no keyword arguments */
    else
        wdict = PsycoDict_PendingKeywords(kwnames, args + na);
    vargs = PsycoTuple_New(na, args); /* virtual tuple */
    result = PsycoObject_Call(po, callable, vargs, wdict);
    vinfo_xdecref(vargs, po);
    vinfo_xdecref(wdict, po);
    return result;
}

/***************************************************************/
/***   Run-time implementation of various opcodes            ***/

/* the code of the following functions is "copy-pasted" from ceval.c */

/* a frame's own cells, which CPython made before the frame reached LeJIT
   (PsycoObject_FromCode maps them as borrowed words) or the caller's
   binder made (psyfunc.c:bind_cells); a cell can change under any call
   (nonlocal in a callee), so its content is read each time.
   The translated *_DEREF cases read and store it through this. */
#define CELL_ob_ref FMUT(DEF_FIELD(PyCellObject, ob_ref, OB_type))
#define OB_refcnt FMUT(DEF_FIELD(PyObject, ob_refcnt, NO_PREV_FIELD))

static PyObject *
cimpl_unicode_append(PyObject *v, PyObject *w)
{
    PyUnicode_Append(&v, w);
    return v;
}

/* a run-time test that 'v' holds 'n' references */
static condition_code_t
refcnt_is(PsycoObject *po, vinfo_t *v, long n)
{
    vinfo_t *rc = psyco_get_field_offset(po, v, OB_refcnt, 0);
    condition_code_t cc;
    if (rc == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, rc, n, Py_EQ);
    vinfo_decref(rc, po);
    return cc;
}

/* run-time words 'a' and 'b' are the same object */
static condition_code_t
same_object(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    return integer_cmp(po, a, b, Py_EQ);
}

/* ceval.c:unicode_concatenate, for BINARY_ADD and INPLACE_ADD of two
   exact str followed by STORE_FAST or STORE_DEREF. CPython clears the
   variable when it holds the stack's object and the two are its only
   references, so that PyUnicode_Append, given the last reference, resizes
   the string in place. LeJIT's references are not CPython's: one vinfo_t
   shared by the variable and the stack owns one reference where CPython's
   frame holds two, and a borrowed word (an argument) or a constant is no
   reference at all. So the test is made only where LeJIT's owned references
   stand for exactly the frame's: the shared vinfo_t alone (CPython's 2 is
   1), or the stack's and the variable's each alone (2 is 2, and the two
   words must be equal). Elsewhere CPython's count is more than 2 or LeJIT
   cannot tell, and the translated case concatenates as PyUnicode_Append
   does then. On the in-place path the variable is unbound before the call,
   as CPython's is, so an error leaves it unbound. A sum stored back into
   the local its left operand came from grows in a buffer
   (pstrbuild.c:PsycoUnicode_Append), which takes the left string itself
   where the frame's reference is its only one, as PyUnicode_Append
   resizes it then. Returns 1 with the sum pushed, 0 for the translated
   case, -1 on an error. */
static int
unicode_concatenate(PsycoObject *po, int next_instr)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    PyCodeObject *co = po->pr.co;
    le_code_t c = le_code(co);
    /* the next code unit alone, as ceval's unicode_concatenate reads it */
    int opcode = le_op(c, next_instr), oparg = le_arg(c, next_instr);
    vinfo_t *left = NTOP(2), *right = NTOP(1), *var = NULL, *sum;
    condition_code_t cc;

    if (Psyco_KnownType(left) != &PyUnicode_Type ||
        Psyco_KnownType(right) != &PyUnicode_Type)
        return 0;
    if (opcode == STORE_FAST && GETLOCAL(oparg) == left) {
        bool steal = left->refcount == 2 && has_rtref(left->source);
        if (steal)
            SETLOCAL(oparg, psyco_vi_Zero());
        sum = PsycoUnicode_Append(po, left, right, steal);
        if (sum == NULL)
            return -1;
        goto done;
    }
    if (!has_rtref(left->source))
        return 0;
    if (opcode == STORE_FAST) {
        var = GETLOCAL(oparg);
        if (var == NULL || left->refcount != 1 || var->refcount != 1 ||
            !has_rtref(var->source))
            return 0;
        cc = refcnt_is(po, left, 2);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_t(po, cc))
            return 0;
        cc = same_object(po, var, left);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_t(po, cc))
            return 0;
        SETLOCAL(oparg, psyco_vi_Zero());
    }
    else if (opcode == STORE_DEREF) {
        vinfo_t *cell = GETLOCAL(le_code_deref_slot(co, oparg)), *zero;
        bool ok;
        if (left->refcount != 1)
            return 0;
        cc = refcnt_is(po, left, 2);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_t(po, cc))
            return 0;
        var = psyco_get_field(po, cell, CELL_ob_ref);
        if (var == NULL)
            return -1;
        cc = same_object(po, var, left);
        vinfo_decref(var, po);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_t(po, cc))
            return 0;
        zero = psyco_vi_Zero();
        ok = psyco_put_field(po, cell, CELL_ob_ref, zero);
        vinfo_decref(zero, po);
        if (!ok)
            return -1;
        psyco_decref_v(po, left); /* the cell's */
    }
    else
        return 0;
    /* the stack's reference is the call's */
    left->source = remove_rtref(left->source);
    sum = psyco_generic_call(po, cimpl_unicode_append,
                             CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                             "vv", left, right);
    if (sum == NULL)
        return -1;
done:
    POP(right);
    POP(left);
    vinfo_decref(right, po);
    vinfo_decref(left, po);
    PUSH(sum);
    return 1;
}

/* f-strings: FORMAT_VALUE of an exact int with no conversion and no spec
   is its str() not made yet, and BUILD_STRING a str of its parts, made
   once (pstrbuild.c). Returns 1 with the result on the stack, 0 for the
   translated case, -1 on an error. */
static int
fstring_part(PsycoObject *po, int opcode, int oparg)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *r, *v;
    int done;
    if (opcode == FORMAT_VALUE) {
        v = TOP();
        if (oparg != 0 || Psyco_KnownType(v) != &PyLong_Type)
            return 0;
        done = PsycoUnicode_DecimalPart(po, v, &r);
        if (done <= 0)
            return done;
        POP_DECREF();
        PUSH(r);
        return 1;
    }
    done = PsycoUnicode_BuildString(po, STACK_POINTER() - oparg, oparg, &r);
    if (done <= 0)
        return done;
    while (oparg--) POP_DECREF();
    PUSH(r);
    return 1;
}
/* ceval.c's code, copied for the cases to call at run time: its helpers
   (do_call_core, format_kwargs_error...) and the parts of cases that the
   compiled cases leave to CPython */
#if LE_HAS_FASTCALL_DICT_TSTATE
extern PyObject *
_PyObject_FastCallDictTstate(PyThreadState *tstate, PyObject *callable,
                             PyObject *const *args, size_t nargsf,
                             PyObject *kwargs);
#define le_fastcall_dict_tstate _PyObject_FastCallDictTstate
#else
#define le_fastcall_dict_tstate(tstate, callable, args, nargsf, kwargs) \
    _PyObject_FastCallDict(callable, args, nargsf, kwargs)
#endif
#if LE_HAS_CEVAL_TRACE_INFO
typedef struct {
    PyCodeObject *code;
    PyCodeAddressRange bounds;
    CFrame cframe;
} PyTraceInfo;

static void
LeLineTable_InitAddressRange(const char *linetable, Py_ssize_t length,
                             int firstlineno, PyCodeAddressRange *range)
{
    range->opaque.lo_next = linetable;
    range->opaque.limit = range->opaque.lo_next + length;
    range->ar_start = -1;
    range->ar_end = 0;
    range->opaque.computed_line = firstlineno;
    range->ar_line = -1;
}

static int
_LeCode_InitAddressRange(PyCodeObject *co, PyCodeAddressRange *bounds)
{
    const char *linetable = PyBytes_AS_STRING(co->co_linetable);
    Py_ssize_t length = PyBytes_GET_SIZE(co->co_linetable);
    LeLineTable_InitAddressRange(linetable, length, co->co_firstlineno,
                                 bounds);
    return bounds->ar_line;
}

static void
cimpl_initialize_trace_info(PyTraceInfo *trace_info, PyFrameObject *frame)
{
    if (trace_info->code != frame->f_code) {
        trace_info->code = frame->f_code;
        _LeCode_InitAddressRange(frame->f_code, &trace_info->bounds);
    }
}

/* the trace info that 3.10's ceval hands to the functions that trace */
#define TRACE_INFO_PARAM PyTraceInfo *trace_info,
#define TRACE_INFO_ARG trace_info,
#define CALL_USE_TRACING (trace_info->cframe.use_tracing)
#define TSTATE_USE_TRACING(tstate) ((tstate)->cframe->use_tracing)
#else
#define TRACE_INFO_PARAM
#define TRACE_INFO_ARG
#define CALL_USE_TRACING (tstate->use_tracing)
#define TSTATE_USE_TRACING(tstate) ((tstate)->use_tracing)
#endif

/* where ceval's do_call_core sends the profiler's c_call events itself */
#define TRACES_C_CALLS \
    ((!LE_HAS_CFRAME && !LE_HAS_MONITORING) || LE_HAS_CEVAL_TRACE_INFO)

#if TRACES_C_CALLS
static int
cimpl_call_trace(Py_tracefunc func, PyObject *obj, PyFrameObject *frame,
                 TRACE_INFO_PARAM int what, PyObject *arg)
{
    PyThreadState *tstate = PyThreadState_GET();
    int result;
    if (tstate->tracing)
        return 0;
    tstate->tracing++;
    TSTATE_USE_TRACING(tstate) = 0;
#if LE_HAS_CEVAL_TRACE_INFO
    if (frame->f_lasti < 0) {
        frame->f_lineno = frame->f_code->co_firstlineno;
    }
    else {
        cimpl_initialize_trace_info(trace_info, frame);
        frame->f_lineno = _PyCode_CheckLineNumber(
            frame->f_lasti * sizeof(_Py_CODEUNIT), &trace_info->bounds);
    }
#endif
    result = func(obj, frame, what, arg);
#if LE_HAS_CEVAL_TRACE_INFO
    frame->f_lineno = 0;
#endif
    TSTATE_USE_TRACING(tstate) =
        ((tstate->c_tracefunc != NULL) || (tstate->c_profilefunc != NULL));
    tstate->tracing--;
    return result;
}

static int
cimpl_call_trace_protected(Py_tracefunc func, PyObject *obj,
                           PyFrameObject *frame, TRACE_INFO_PARAM int what,
                           PyObject *arg)
{
    PyObject *type, *value, *traceback;
    int err;
    PyErr_Fetch(&type, &value, &traceback);
    err = cimpl_call_trace(func, obj, frame, TRACE_INFO_ARG what, arg);
    if (err == 0) {
        PyErr_Restore(type, value, traceback);
        return 0;
    }
    else {
        Py_XDECREF(type);
        Py_XDECREF(value);
        Py_XDECREF(traceback);
        return -1;
    }
}

#if LE_HAS_OPCODE_YIELD_FROM
/* ceval's 'return' events of the frame calling this, of code 'co' in
   'globals', as its YIELD_FROM at 'lasti' yields 'value', which its inner
   yielded: a tool turned on while the inner ran, and ceval can't take the
   frame over at its YIELD_FROM without sending into the inner again. The
   frame is a generator's body ('body'), or a coroutine's body run as a
   call, whose frame object is the one asked for already or a new one.
   -1 with an exception, as ceval's yield then raises. */
static int
cimpl_trace_yield(PyCodeObject *co, PyObject *globals, long lasti,
                  PyObject *value, long body)
{
    PyThreadState *tstate = PyThreadState_GET();
#if LE_HAS_CEVAL_TRACE_INFO
    PyTraceInfo trace_info_here = {.code = NULL, .cframe = *tstate->cframe};
    PyTraceInfo *trace_info = &trace_info_here;
#endif
    PyFrameObject *frame;
    int r = 0;
    if (!TSTATE_USE_TRACING(tstate))
        return 0;
    if (body)
        frame = le_gen_calling_body_frame();
    else if ((frame = psyco_innermost_frame(co)) == NULL &&
             (frame = psyco_build_pyframe(
                  co, globals, psyco_innermost_function(co))) != NULL)
        set_frame_place(frame, (int)lasti, PyCode_Addr2Line(co, (int)lasti));
    if (frame == NULL)
        return PyErr_Occurred() ? -1 : 0;
    if (tstate->c_tracefunc != NULL &&
        cimpl_call_trace_protected(tstate->c_tracefunc, tstate->c_traceobj,
                                   frame, TRACE_INFO_ARG PyTrace_RETURN,
                                   value) < 0)
        r = -1;
    else if (tstate->c_profilefunc != NULL &&
             cimpl_call_trace_protected(
                 tstate->c_profilefunc, tstate->c_profileobj, frame,
                 TRACE_INFO_ARG PyTrace_RETURN, value) < 0)
        r = -1;
    Py_DECREF(frame);
    return r;
}
#endif

#define C_TRACE(x, call)                                                      \
    if (CALL_USE_TRACING && tstate->c_profilefunc) {                          \
        if (cimpl_call_trace(tstate->c_profilefunc, tstate->c_profileobj,     \
                             tstate->frame, TRACE_INFO_ARG PyTrace_C_CALL,    \
                             func)) {                                         \
            x = NULL;                                                         \
        }                                                                     \
        else {                                                                \
            x = call;                                                         \
            if (tstate->c_profilefunc != NULL) {                              \
                if (x == NULL) {                                              \
                    cimpl_call_trace_protected(                               \
                        tstate->c_profilefunc, tstate->c_profileobj,          \
                        tstate->frame, TRACE_INFO_ARG PyTrace_C_EXCEPTION,    \
                        func);                                                \
                }                                                             \
                else {                                                        \
                    if (cimpl_call_trace(tstate->c_profilefunc,               \
                                         tstate->c_profileobj, tstate->frame, \
                                         TRACE_INFO_ARG PyTrace_C_RETURN,     \
                                         func)) {                             \
                        Py_DECREF(x);                                         \
                        x = NULL;                                             \
                    }                                                         \
                }                                                             \
            }                                                                 \
        }                                                                     \
    }                                                                         \
    else {                                                                    \
        x = call;                                                             \
    }

static PyObject *
cimpl_do_call_core(TRACE_INFO_PARAM PyObject *func, PyObject *callargs,
                   PyObject *kwdict)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyObject *result;

#if LE_HAS_FASTCALL_DICT_TSTATE
    if (PyCFunction_CheckExact(func) || PyCMethod_CheckExact(func)) {
        C_TRACE(result, PyObject_Call(func, callargs, kwdict));
        return result;
    }
#else
    if (PyCFunction_Check(func)) {
        C_TRACE(result, PyCFunction_Call(func, callargs, kwdict));
        return result;
    }
#endif
#if LE_HAS_CALL_TRACE_METHOD_DESCR
    else if (Py_TYPE(func) == &PyMethodDescr_Type) {
        Py_ssize_t nargs = PyTuple_GET_SIZE(callargs);
        if (nargs > 0 && CALL_USE_TRACING) {
            /* We need to create a temporary bound method as argument
               for profiling.

               If nargs == 0, then this cannot work because we have no
               "self". In any case, the call itself would raise
               TypeError (foo needs an argument), so we just skip
               profiling. */
            PyObject *self = PyTuple_GET_ITEM(callargs, 0);
            func = Py_TYPE(func)->tp_descr_get(func, self,
                                               (PyObject *)Py_TYPE(self));
            if (func == NULL) {
                return NULL;
            }

            C_TRACE(result,
                    le_fastcall_dict_tstate(
                        tstate, func, &(_PyTuple_CAST(callargs)->ob_item)[1],
                        nargs - 1, kwdict));
            Py_DECREF(func);
            return result;
        }
    }
#endif
    return PyObject_Call(func, callargs, kwdict);
}
#else
/* ceval's do_call_core where it keeps its trace info in the thread state,
   or sys.monitoring traces calls, without the profiler's c_call events
   around a C function: compiled code makes no such call on these CPythons
   yet (mergepoints.c refuses every code object) */
static PyObject *
cimpl_do_call_core(PyObject *func, PyObject *callargs, PyObject *kwdict)
{
    return PyObject_Call(func, callargs, kwdict);
}
#endif

/* IMPORT_FROM of name from v, at place 'lasti' of code co */
static PyObject *
cimpl_import_from(PyObject *v, PyObject *name, PyCodeObject *co, long lasti)
{
    PyObject *x;
    PyObject *fullmodname, *pkgname, *pkgpath, *pkgname_or_unknown, *errmsg;

#if LE_HAS_LAZY_IMPORT_REIFY_LINKABLE
    if (PyLazyImport_CheckExact(v)) {
        /* another proxy, for the attribute, which keeps where it was made:
           the code and place are all it reads of the frame */
        le_frame_t f;
        f.f_executable = PyStackRef_FromPyObjectBorrow((PyObject *)co);
        LE_FRAME_PLACE(&f) = _PyCode_CODE(co) + lasti;
        return _PyEval_LazyImportFrom(PyThreadState_GET(), &f, v, name);
    }
#else
    (void)co;
    (void)lasti;
#endif

    if (le_lookup_attr(v, name, &x) != 0) {
        return x;
    }
    /* Issue #17636: in case this failed because of a circular relative
       import, try to fallback on reading the module directly from
       sys.modules. */
    pkgname = PyObject_GetAttr(v, s_name);
    if (pkgname == NULL) {
        goto error;
    }
    if (!PyUnicode_Check(pkgname)) {
        Py_CLEAR(pkgname);
        goto error;
    }
    fullmodname = PyUnicode_FromFormat("%U.%U", pkgname, name);
    if (fullmodname == NULL) {
        Py_DECREF(pkgname);
        return NULL;
    }
    x = PyImport_GetModule(fullmodname);
    Py_DECREF(fullmodname);
    if (x == NULL && !PyErr_Occurred()) {
        goto error;
    }
    Py_DECREF(pkgname);
    return x;
error:
    pkgpath = PyModule_GetFilenameObject(v);
    if (pkgname == NULL) {
        pkgname_or_unknown = PyUnicode_FromString(LE_MSG_UNKNOWN_MODULE_NAME);
        if (pkgname_or_unknown == NULL) {
            Py_XDECREF(pkgpath);
            return NULL;
        }
    }
    else {
        pkgname_or_unknown = pkgname;
    }

    if (pkgpath == NULL || !PyUnicode_Check(pkgpath)) {
        PyErr_Clear();
        errmsg = PyUnicode_FromFormat(LE_MSG_IMPORT_NAME_UNKNOWN_LOCATION,
                                      name, pkgname_or_unknown);
        /* NULL checks for errmsg and pkgname done by PyErr_SetImportError. */
        PyErr_SetImportError(errmsg, pkgname, NULL);
    }
    else {
#if LE_HAS_IMPORT_FROM_SPEC
        PyObject *spec = PyObject_GetAttr(v, s_spec);
        const char *fmt = le_module_spec_is_initializing(spec)
                              ? LE_MSG_IMPORT_NAME_CIRCULAR
                              : LE_MSG_IMPORT_NAME_FROM_FILE;
        Py_XDECREF(spec);
        errmsg = PyUnicode_FromFormat(fmt, name, pkgname_or_unknown, pkgpath);
#else
        errmsg = PyUnicode_FromFormat(LE_MSG_IMPORT_NAME_FROM_FILE, name,
                                      pkgname_or_unknown, pkgpath);
#endif
        /* NULL checks for errmsg and pkgname done by PyErr_SetImportError. */
        PyErr_SetImportError(errmsg, pkgname, pkgpath);
    }

    Py_XDECREF(errmsg);
    Py_XDECREF(pkgname_or_unknown);
    Py_XDECREF(pkgpath);
    return NULL;
}

#if LE_HAS_OPCODE_MATCH_CLASS
static PyObject *
cimpl_match_class_attr(PyObject *subject, PyObject *type, PyObject *name,
                       PyObject *seen)
{
    assert(PyUnicode_CheckExact(name));
    assert(PySet_CheckExact(seen));
    if (PySet_Contains(seen, name) || PySet_Add(seen, name)) {
        if (!PyErr_Occurred()) {
            PyErr_Format(PyExc_TypeError, LE_MSG_MATCH_DUPLICATE_ATTRIBUTE,
                         ((PyTypeObject *)type)->tp_name, name);
        }
        return NULL;
    }
    PyObject *attr = PyObject_GetAttr(subject, name);
    if (attr == NULL && PyErr_ExceptionMatches(PyExc_AttributeError)) {
        PyErr_Clear();
    }
    return attr;
}
#endif

#if LE_HAS_OPCODE_MATCH_CLASS
static PyObject *
cimpl_match_class(PyObject *subject, PyObject *type, Py_ssize_t nargs,
                  PyObject *kwargs)
{
    if (!PyType_Check(type)) {
        const char *e = LE_MSG_MATCH_NOT_A_TYPE;
        PyErr_Format(PyExc_TypeError, e);
        return NULL;
    }
    assert(PyTuple_CheckExact(kwargs));
    if (PyObject_IsInstance(subject, type) <= 0) {
        return NULL;
    }
    PyObject *seen = PySet_New(NULL);
    if (seen == NULL) {
        return NULL;
    }
    PyObject *attrs = PyList_New(0);
    if (attrs == NULL) {
        Py_DECREF(seen);
        return NULL;
    }
    PyObject *match_args = NULL;
    if (nargs) {
        int match_self = 0;
        /* An interned name, not PyObject_GetAttrString's new string each
           time: 3.10's type attribute cache is keyed by the name's address
           and keeps the name alive, so each new string could take another
           slot and hold on to its memory until the cache is full. */
        match_args = PyObject_GetAttr(type, s_match_args);
        if (match_args) {
            if (!PyTuple_CheckExact(match_args)) {
                const char *e = LE_MSG_MATCH_ARGS_NOT_TUPLE;
                PyErr_Format(PyExc_TypeError, e,
                             ((PyTypeObject *)type)->tp_name,
                             Py_TYPE(match_args)->tp_name);
                goto fail;
            }
        }
        else if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
            PyErr_Clear();
            match_args = PyTuple_New(0);
            match_self = PyType_HasFeature((PyTypeObject *)type,
                                           _Py_TPFLAGS_MATCH_SELF);
        }
        else {
            goto fail;
        }
        assert(PyTuple_CheckExact(match_args));
        Py_ssize_t allowed = match_self ? 1 : PyTuple_GET_SIZE(match_args);
        if (allowed < nargs) {
            const char *plural = (allowed == 1) ? "" : "s";
            PyErr_Format(PyExc_TypeError, LE_MSG_MATCH_TOO_MANY_POSITIONAL,
                         ((PyTypeObject *)type)->tp_name, allowed, plural,
                         nargs);
            goto fail;
        }
        if (match_self) {
            PyList_Append(attrs, subject);
        }
        else {
            for (Py_ssize_t i = 0; i < nargs; i++) {
                PyObject *name = PyTuple_GET_ITEM(match_args, i);
                if (!PyUnicode_CheckExact(name)) {
                    PyErr_Format(PyExc_TypeError, LE_MSG_MATCH_ARGS_NOT_STR,
                                 Py_TYPE(name)->tp_name);
                    goto fail;
                }
                PyObject *attr =
                    cimpl_match_class_attr(subject, type, name, seen);
                if (attr == NULL) {
                    goto fail;
                }
                PyList_Append(attrs, attr);
                Py_DECREF(attr);
            }
        }
        Py_CLEAR(match_args);
    }
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(kwargs); i++) {
        PyObject *name = PyTuple_GET_ITEM(kwargs, i);
        PyObject *attr = cimpl_match_class_attr(subject, type, name, seen);
        if (attr == NULL) {
            goto fail;
        }
        PyList_Append(attrs, attr);
        Py_DECREF(attr);
    }
    Py_SETREF(attrs, PyList_AsTuple(attrs));
    Py_DECREF(seen);
    return attrs;
fail:
    Py_XDECREF(match_args);
    Py_DECREF(seen);
    Py_DECREF(attrs);
    return NULL;
}
#endif

#if LE_HAS_OPCODE_MATCH_KEYS
static PyObject *
cimpl_match_keys(PyObject *map, PyObject *keys)
{
    assert(PyTuple_CheckExact(keys));
    Py_ssize_t nkeys = PyTuple_GET_SIZE(keys);
    if (!nkeys) {
        return PyTuple_New(0);
    }
    PyObject *seen = NULL;
    PyObject *dummy = NULL;
    PyObject *values = NULL;
    PyObject *get = PyObject_GetAttr(map, s_get);
    if (get == NULL) {
        goto fail;
    }
    seen = PySet_New(NULL);
    if (seen == NULL) {
        goto fail;
    }
    dummy = PyObject_CallObject((PyObject *)&PyBaseObject_Type, NULL);
    if (dummy == NULL) {
        goto fail;
    }
    values = PyList_New(0);
    if (values == NULL) {
        goto fail;
    }
    for (Py_ssize_t i = 0; i < nkeys; i++) {
        PyObject *key = PyTuple_GET_ITEM(keys, i);
        if (PySet_Contains(seen, key) || PySet_Add(seen, key)) {
            if (!PyErr_Occurred()) {
                PyErr_Format(PyExc_ValueError, LE_MSG_MATCH_DUPLICATE_KEY,
                             key);
            }
            goto fail;
        }
        PyObject *value = PyObject_CallFunctionObjArgs(get, key, dummy, NULL);
        if (value == NULL) {
            goto fail;
        }
        if (value == dummy) {
            Py_DECREF(value);
            Py_DECREF(values);
            Py_INCREF(Py_None);
            values = Py_None;
            goto done;
        }
        PyList_Append(values, value);
        Py_DECREF(value);
    }
    Py_SETREF(values, PyList_AsTuple(values));
done:
    Py_DECREF(get);
    Py_DECREF(seen);
    Py_DECREF(dummy);
    return values;
fail:
    Py_XDECREF(get);
    Py_XDECREF(seen);
    Py_XDECREF(dummy);
    Py_XDECREF(values);
    return NULL;
}
#endif

/* ceval.c PRINT_EXPR: sys.displayhook looked up by an interned name, as
   ceval does, so no key is made on each call */
static int
cimpl_print_expr(PyObject *value)
{
    PyObject *sys = le_sys_dict();
    PyObject *hook =
        sys != NULL ? PyDict_GetItemWithError(sys, s_displayhook) : NULL;
    PyObject *res;
    if (hook == NULL) {
        PyErr_SetString(PyExc_RuntimeError, LE_MSG_NO_DISPLAYHOOK);
        return -1;
    }
#if LE_HAS_CALL_ONE_ARG
    res = PyObject_CallOneArg(hook, value);
#else
    res = PyObject_CallFunctionObjArgs(hook, value, NULL);
#endif
    if (res == NULL)
        return -1;
    Py_DECREF(res);
    return 0;
}

#if LE_HAS_OPCODE_LOAD_SUPER_ATTR
#if LE_HAS_SUPER_LOOKUP_LINKABLE
/* declared only in an internal header */
PyAPI_FUNC(PyObject *) _PySuper_Lookup(PyTypeObject *su_type, PyObject *su_obj,
                                       PyObject *name, int *meth_found);
#endif
/* ceval.c LOAD_SUPER_ATTR: out[0] the attribute 'name' of super(class,
   self), or of the global super called with no arguments if oparg's bit 1
   is clear. For the builtin super and a class, where libpython exports
   it, CPython's specialised forms' lookup, which makes no super object,
   and for a method load (oparg's bit 0) no bound method either: then 1
   says out[0] is the function, to call with self. */
static int
cimpl_load_super_attr(PyObject *global_super, PyObject *class, PyObject *self,
                      PyObject *name, long oparg, PyObject *out[])
{
    PyObject *stack[] = {class, self};
    PyObject *super;
    long n = oparg & 2;
#if LE_HAS_SUPER_LOOKUP_LINKABLE
    if (global_super == (PyObject *)&PySuper_Type && PyType_Check(class)) {
        int found = 0;
        bool method = (oparg & 1) &&
                      Py_TYPE(self)->tp_getattro == PyObject_GenericGetAttr;
        out[0] = _PySuper_Lookup((PyTypeObject *)class, self, name,
                                 method ? &found : NULL);
        return out[0] == NULL ? -1 : found;
    }
#endif
    /* the builtin super is given both, as the zero-argument form finds
       them */
    if (global_super == (PyObject *)&PySuper_Type)
        n = 2;
    super = PyObject_Vectorcall(global_super, stack, n, NULL);
    if (super == NULL)
        return -1;
    out[0] = PyObject_GetAttr(super, name);
    Py_DECREF(super);
    return out[0] == NULL ? -1 : 0;
}
#endif

/* super(class, self).name resolved while compiling
   (PsycoObject_SuperMethod), for the site whose next instruction is at
   'site': 1 with *res the function, to call with self, for a method load,
   else the bound method its __get__ makes; 2 with *res the attribute,
   which binds to nothing (a method load pushes it with its NULL); 0 to
   load as CPython does; -1 */
static int
super_attr_known(PsycoObject *po, vinfo_t *vclass, vinfo_t *self,
                 PyObject *name, bool method, int site, vinfo_t **res)
{
    PyObject *f;
    vinfo_t *v;
    int found = PsycoObject_SuperMethod(
        po, vclass, self, name, (void *)(le_code(po->pr.co).bytes + site), &f);
    if (found <= 0)
        return found;
    /* bound to self, object's methods are method-wrappers */
    if (found == 1 && !method && !PyFunction_Check(f))
        return 0;
    Py_INCREF(f);
    v = vinfo_new(CompileTime_NewSk(sk_new((long)f, SkFlagPyObj)));
    if (method || found == 2) {
        *res = v;
        return found;
    }
    *res = PsycoMethod_New(v, self);
    vinfo_decref(v, po);
    return 1;
}

/* the object in 'cell', a new reference: 1, or 0 on the path where the
   cell is empty; -1 */
static int
cell_value(PsycoObject *po, vinfo_t *cell, vinfo_t **value)
{
    condition_code_t cc;
    *value = psyco_get_field(po, cell, CELL_ob_ref);
    if (*value == NULL)
        return -1;
    cc = integer_non_null(po, *value);
    if (cc != CC_ERROR && !runtime_condition_f(po, INVERT_CC(cc))) {
        need_reference(po, *value);
        return 1;
    }
    vinfo_decref(*value, po);
    return cc == CC_ERROR ? -1 : 0;
}

static bool
compute_pending_super(PsycoObject *po, vinfo_t *v)
{
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_move(po, v, vinfo_new(CompileTime_New((long)&PySuper_Type)));
    return true;
}

/* the pending super for a call of the builtin super in *callable_at, in
   code with a __class__ cell and a first argument: 1 with it there, 0 on
   the paths where super_init would raise; -1 */
static int
pending_super_new(PsycoObject *po, vinfo_t **callable_at)
{
    PyCodeObject *co = po->pr.co;
    int fv = psyco_class_cell(co), i, r;
    vinfo_t *v, *vclass, *obj = NULL;
    if (!psyco_knowntobe(*callable_at, (long)&PySuper_Type) || fv < 0 ||
        co->co_argcount == 0)
        return 0;
    /* the first argument, or the cell it went into */
    for (i = 0; i < le_code_ncells(co); i++)
        if (le_code_cell_arg(co, i) == 0) {
            r = cell_value(po, LOC_LOCALS_PLUS[le_code_cell_slot(co, i)],
                           &obj);
            if (r <= 0)
                return r;
        }
    if (obj == NULL) {
        obj = LOC_LOCALS_PLUS[0];
        if (obj != NULL && psyco_frame_word_index(obj) >= 0 &&
            !compute_vinfo(obj, po))
            return -1;
        if (obj == NULL || is_maybe_null(obj->source) ||
            psyco_knowntobe(obj, 0))
            return 0;
        vinfo_incref(obj);
    }
    r = cell_value(po, LOC_LOCALS_PLUS[le_code_free_slot(co, fv)], &vclass);
    if (r <= 0) {
        vinfo_decref(obj, po);
        return r;
    }
    v = vinfo_new(VirtualTime_New(&pending_super));
    v->array = array_new(iSUPER_SELF + 1);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyType_Type));
    v->array->items[iSUPER_CLASS] = vclass;
    v->array->items[iSUPER_SELF] = obj;
    vinfo_decref(*callable_at, po);
    *callable_at = v;
    return 1;
}

/* super().name or super(class, self).name where CPython's bytecode calls
   super with no arguments or with two ('args', the two on the stack), the
   callable in *callable_at, and then loads the attribute (LOAD_ATTR) or
   method (LOAD_METHOD) at next_instr: super_attr_known with the pending
   super's class and first argument, or with the two. 1 with *res, *self
   the self to push after it for a method load (else NULL), *with_null
   whether a method load pushes *res with its NULL instead, and *after the
   instruction after the load; 0 to call super as CPython does; -1. */
static int
super_call_known(PsycoObject *po, vinfo_t **callable_at, vinfo_t **args,
                 int nargs, int next_instr, vinfo_t **res, vinfo_t **self,
                 bool *with_null, int *after)
{
    le_code_t c = le_code(po->pr.co);
    le_instr_t in;
    vinfo_t *v, *vclass, *vself;
    int r;
    if (next_instr >= c.size)
        return 0;
    in = le_instr(c, next_instr);
    if (in.op != LOAD_ATTR && in.op != LOAD_METHOD)
        return 0;
    v = *callable_at;
    if (nargs == 2) {
        if (!psyco_knowntobe(v, (long)&PySuper_Type))
            return 0;
        vclass = args[0];
        vself = args[1];
    }
    else {
        if (!is_virtualtime(v->source) ||
            VirtualTime_Get(v->source) != &pending_super) {
            r = pending_super_new(po, callable_at);
            if (r <= 0)
                return r;
            v = *callable_at;
        }
        vclass = v->array->items[iSUPER_CLASS];
        vself = v->array->items[iSUPER_SELF];
    }
    r = super_attr_known(po, vclass, vself,
                         PyTuple_GET_ITEM(po->pr.co->co_names, in.arg),
                         in.op == LOAD_METHOD, in.next, res);
    if (r < 0 || (r == 0 && nargs == 0 && !compute_vinfo(v, po)))
        return -1;
    *self = NULL;
    *with_null = r == 2 && in.op == LOAD_METHOD;
    if (r == 1 && in.op == LOAD_METHOD) {
        *self = vself;
        vinfo_incref(*self);
    }
    *after = in.next;
    return r > 0;
}

/* the end of ceval.c GET_AITER: iter must have __anext__ */
static int
cimpl_check_aiter(PyObject *iter)
{
    if ((Py_TYPE(iter)->tp_as_async == NULL) ||
        (Py_TYPE(iter)->tp_as_async->am_anext == NULL)) {
        PyErr_Format(PyExc_TypeError, LE_MSG_ASYNC_FOR_AITER_NO_ANEXT,
                     Py_TYPE(iter)->tp_name);
        return -1;
    }
    return 0;
}

/* ceval.c GET_AITER */
static PyObject *
cimpl_get_aiter(PyObject *obj)
{
    unaryfunc getter = NULL;
    PyObject *iter;
    PyTypeObject *type = Py_TYPE(obj);

    if (type->tp_as_async != NULL) {
        getter = type->tp_as_async->am_aiter;
    }
    if (getter == NULL) {
        PyErr_Format(PyExc_TypeError, LE_MSG_ASYNC_FOR_NO_AITER,
                     type->tp_name);
        return NULL;
    }
    iter = (*getter)(obj);
    if (iter == NULL)
        return NULL;
    if (cimpl_check_aiter(iter) < 0) {
        Py_DECREF(iter);
        return NULL;
    }
    return iter;
}

/* ceval.c LOAD_BUILD_CLASS */
static PyObject *
cimpl_load_build_class(PyObject *builtins)
{
    PyObject *bc = PyObject_GetItem(builtins, s_build_class);
    if (bc == NULL && PyErr_ExceptionMatches(PyExc_KeyError))
        PyErr_SetString(PyExc_NameError, LE_MSG_NO_BUILD_CLASS);
    return bc;
}

static void
cimpl_format_exc_check_arg(PyObject *exc, const char *format_str,
                           PyObject *obj)
{
    const char *obj_str;
    if (!obj)
        return;
    obj_str = PyUnicode_AsUTF8(obj);
    if (!obj_str)
        return;
    PyErr_Format(exc, format_str, obj_str);
#if LE_HAS_NAME_ERROR_NAME
    if (exc == PyExc_NameError) {
        PyObject *type, *value, *traceback;
        PyErr_Fetch(&type, &value, &traceback);
        PyErr_NormalizeException(&type, &value, &traceback);
        if (PyErr_GivenExceptionMatches(value, PyExc_NameError)) {
            PyNameErrorObject *exc = (PyNameErrorObject *)value;
            if (exc->name == NULL) {
                (void)PyObject_SetAttrString(value, "name", obj);
            }
        }
        PyErr_Restore(type, value, traceback);
    }
#endif
}

/* raised when it runs, by CPython's code, which sets a NameError's name */
static void
ct_format_exc_check_arg(PsycoObject *po, PyObject *exc, const char *format_str,
                        PyObject *obj)
{
    psyco_generic_call(po, cimpl_format_exc_check_arg, CfPyErrAlways, "lll",
                       (long)exc, (long)format_str, (long)obj);
}

/* whether local i is bound, raising UnboundLocalError if not. A local
   that may be unbound (RunTime_MaybeNull, or a word its frame still holds,
   which is taken first) is tested: on the path where it is NULL it becomes
   the unbound constant, and on the other it is known bound from then
   on. */
static bool
local_bound(PsycoObject *po, int i)
{
    PyCodeObject *co = po->pr.co;
    vinfo_t *v = GETLOCAL(i);
    if (psyco_frame_word_index(v) >= 0 && !compute_vinfo(v, po))
        return false;
    if (v != NULL && is_maybe_null(v->source)) {
        condition_code_t cc = integer_non_null(po, v);
        if (cc == CC_ERROR)
            return false;
        if (!runtime_condition_f(po, INVERT_CC(cc))) {
            v->source &= ~RunTime_MaybeNull;
            return true;
        }
        /* NULL owns nothing */
        v->source = remove_rtref(v->source);
        SETLOCAL(i, psyco_vi_Zero());
        v = GETLOCAL(i);
    }
    if (psyco_knowntobe(v, 0)) {
        ct_format_exc_check_arg(po, PyExc_UnboundLocalError,
                                LE_MSG_LOCAL_UNBOUND,
                                le_code_local_name(co, i));
        return false;
    }
    return true;
}

/* ceval.c DELETE_GLOBAL */
static int
cimpl_delete_global(PyObject *name, PyObject *globals)
{
    int err = PyDict_DelItem(globals, name);
    if (err != 0) {
#if LE_HAS_DELETE_GLOBAL_KEYERROR_ONLY
        if (PyErr_ExceptionMatches(PyExc_KeyError))
#endif
            cimpl_format_exc_check_arg(PyExc_NameError,
                                       LE_MSG_NAME_NOT_DEFINED, name);
    }
    return err;
}

static void
ct_format_exc_unbound(PsycoObject *po, PyCodeObject *co, int oparg)
{
    PyObject *name;
    if (PycException_Occurred(po))
        return;
    name = le_code_deref_name(co, oparg);
    if (le_code_deref_slot(co, oparg) < le_code_free_slot(co, 0))
        ct_format_exc_check_arg(po, PyExc_UnboundLocalError,
                                LE_MSG_LOCAL_UNBOUND, name);
    else
        ct_format_exc_check_arg(po, PyExc_NameError, LE_MSG_FREE_UNBOUND,
                                name);
}

/* ceval.c BUILD_STRING */
static PyObject *
cimpl_build_string_array(PyObject **items, long count)
{
    PyObject *empty = PyUnicode_New(0, 0), *str;
    if (empty == NULL)
        return NULL;
    str = _PyUnicode_JoinArray(empty, items, count);
    Py_DECREF(empty);
    return str;
}

#if LE_HAS_OPCODE_LIST_EXTEND
/* ceval.c LIST_EXTEND */
static PyObject *
cimpl_list_extend(PyObject *list, PyObject *iterable)
{
    PyObject *none_val = _PyList_Extend((PyListObject *)list, iterable);
    if (none_val == NULL) {
        if (PyErr_ExceptionMatches(PyExc_TypeError) &&
            (Py_TYPE(iterable)->tp_iter == NULL &&
             !PySequence_Check(iterable))) {
            PyErr_Clear();
            PyErr_Format(PyExc_TypeError, LE_MSG_LIST_STAR_NOT_ITERABLE,
                         Py_TYPE(iterable)->tp_name);
        }
    }
    return none_val;
}
#endif

#if LE_HAS_UNPACK_KEEPS_ATTRIBUTE_ERROR
/* the AttributeError {**o} or f(**o) raised says o is not a mapping only
   where o has no keys: then it is cleared and 1; else 0, with it, or the
   error looking for keys raised with it as its context */
static int
le_not_a_mapping(PyObject *o)
{
    PyObject *exc = PyErr_GetRaisedException();
    int has_keys = PyObject_HasAttrWithError(o, s_keys);
    if (has_keys == 0) {
        Py_DECREF(exc);
        return 1;
    }
    _PyErr_ChainExceptions1(exc);
    return 0;
}
#else
#define le_not_a_mapping(o) 1
#endif

#if LE_HAS_OPCODE_DICT_UPDATE
/* ceval.c DICT_UPDATE */
static int
cimpl_dict_update(PyObject *dict, PyObject *update)
{
    int err = PyDict_Update(dict, update);
    if (err < 0) {
        if (PyErr_ExceptionMatches(PyExc_AttributeError) &&
            le_not_a_mapping(update)) {
#ifdef LE_MSG_DICT_STAR_NOT_MAPPING_QUALIFIED
            PyErr_Format(PyExc_TypeError,
                         LE_MSG_DICT_STAR_NOT_MAPPING_QUALIFIED,
                         Py_TYPE(update));
#else
            PyErr_Format(PyExc_TypeError, LE_MSG_DICT_STAR_NOT_MAPPING,
                         Py_TYPE(update)->tp_name);
#endif
        }
    }
    return err;
}
#endif

/* ceval.c:format_kwargs_error, and what came before it inline; 'dup': the
   merge found a key twice */
static void
cimpl_format_kwargs_error(PyObject *func, PyObject *kwargs, int dup)
{
    if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
        if (!le_not_a_mapping(kwargs))
            return;
#ifdef LE_MSG_KWARGS_NOT_MAPPING_NO_FUNCTION
        PyErr_Clear();
        PyErr_Format(PyExc_TypeError, LE_MSG_KWARGS_NOT_MAPPING_NO_FUNCTION,
                     Py_TYPE(kwargs));
#elif LE_HAS_FUNCTION_STR
        PyErr_Clear();
        PyObject *funcstr = _PyObject_FunctionStr(func);
        if (funcstr != NULL) {
            PyErr_Format(PyExc_TypeError,
                         LE_MSG_KWARGS_NOT_MAPPING_FUNCTION_STR, funcstr,
                         Py_TYPE(kwargs)->tp_name);
            Py_DECREF(funcstr);
        }
#else
        PyErr_Format(PyExc_TypeError, LE_MSG_KWARGS_NOT_MAPPING_FUNC_NAME,
                     PyEval_GetFuncName(func), PyEval_GetFuncDesc(func),
                     kwargs->ob_type->tp_name);
#endif
    }
#if LE_DUP_IS_KEYERROR
    else if (PyErr_ExceptionMatches(PyExc_KeyError)) {
#else
    else if (dup) {
#endif
#if LE_HAS_CURRENT_EXCEPTION
        /* the KeyError is an instance: the key is in its args */
        PyObject *exc = PyErr_GetRaisedException();
        PyObject *args = ((PyBaseExceptionObject *)exc)->args;
        if (PyTuple_Check(args) && PyTuple_GET_SIZE(args) == 1) {
#else
        PyObject *exc, *val, *tb;
        PyErr_Fetch(&exc, &val, &tb);
        PyObject *args = val;
        if (val && PyTuple_Check(val) && PyTuple_GET_SIZE(val) == 1) {
#endif
#ifdef LE_MSG_KWARGS_DUPLICATE_OR_FUNCTION
            /* a function whose name can't be made is shown as "function" */
            PyObject *funcstr = _PyObject_FunctionStr(func);
            PyErr_Format(PyExc_TypeError, LE_MSG_KWARGS_DUPLICATE_OR_FUNCTION,
                         funcstr, "function", PyTuple_GET_ITEM(args, 0));
            Py_XDECREF(funcstr);
#elif LE_HAS_FUNCTION_STR
            PyErr_Clear();
            PyObject *funcstr = _PyObject_FunctionStr(func);
            if (funcstr != NULL) {
                PyObject *key = PyTuple_GET_ITEM(args, 0);
                PyErr_Format(PyExc_TypeError,
                             LE_MSG_KWARGS_DUPLICATE_FUNCTION_STR, funcstr,
                             key);
                Py_DECREF(funcstr);
            }
#else
    PyObject *key = PyTuple_GET_ITEM(args, 0);
    if (!PyUnicode_Check(key)) {
        PyErr_Format(PyExc_TypeError, LE_MSG_KWARGS_NOT_STRINGS_FUNC_NAME,
                     PyEval_GetFuncName(func), PyEval_GetFuncDesc(func));
    }
    else {
        PyErr_Format(PyExc_TypeError, LE_MSG_KWARGS_DUPLICATE_FUNC_NAME,
                     PyEval_GetFuncName(func), PyEval_GetFuncDesc(func), key);
    }
#endif
#if LE_HAS_CURRENT_EXCEPTION
            Py_DECREF(exc);
        }
        else {
            PyErr_SetRaisedException(exc);
        }
#else
            Py_XDECREF(exc);
            Py_XDECREF(val);
            Py_XDECREF(tb);
        }
        else {
            PyErr_Restore(exc, val, tb);
        }
#endif
    }
}

#if LE_HAS_OPCODE_DICT_MERGE || LE_HAS_OPCODE_BUILD_MAP_UNPACK_WITH_CALL
/* the callable a ** error names: for a bound method not made yet, its
   function, whose name, qualified name and module the method's are */
static vinfo_t *
named_callable(vinfo_t *f)
{
    if (f->source == VirtualTime_New(&psyco_computed_method))
        return vinfo_getitem(f, iMETHOD_IM_FUNC);
    return f;
}

/* ceval.c DICT_MERGE, and each mapping of BUILD_MAP_UNPACK_WITH_CALL */
static int
cimpl_dict_merge(PyObject *dict, PyObject *update, PyObject *func)
{
    int dup = 0;
    int err = le_dict_merge_unique(dict, update, &dup);
    if (err < 0) {
        cimpl_format_kwargs_error(func, update, dup);
    }
    return err;
}
#endif

#if LE_HAS_CMP_OUTCOME || LE_HAS_OPCODE_JUMP_IF_NOT_EXC_MATCH || \
    LE_HAS_EXCEPTION_TABLE
static int
cimpl_check_except_type_valid(PyObject *right)
{
    if (PyTuple_Check(right)) {
        Py_ssize_t i;
        Py_ssize_t length;
        length = PyTuple_GET_SIZE(right);
        for (i = 0; i < length; i++) {
            PyObject *exc = PyTuple_GET_ITEM(right, i);
            if (!PyExceptionClass_Check(exc)) {
                PyErr_SetString(PyExc_TypeError,
                                LE_MSG_CATCHING_NON_EXCEPTION);
                return -1;
            }
        }
    }
    else {
        if (!PyExceptionClass_Check(right)) {
            PyErr_SetString(PyExc_TypeError, LE_MSG_CATCHING_NON_EXCEPTION);
            return -1;
        }
    }
    return 0;
}

/* ceval.c:check_except_type_valid, at compile time for a known class or a
   tuple of known classes */
static bool
except_type_valid(PsycoObject *po, vinfo_t *right)
{
    PyTypeObject *tp = Psyco_KnownType(right);
    bool tuple = tp != NULL && (tp->tp_flags & Py_TPFLAGS_TUPLE_SUBCLASS) != 0;
    int i, n = tuple ? PsycoTuple_Load(right) : 1;
    if (n < 0 || n > 16)
        goto at_run_time;
    for (i = 0; i < n; i++) {
        vinfo_t *e = tuple ? PsycoTuple_GET_ITEM(right, i) : right;
        if (!is_compiletime(e->source))
            goto at_run_time;
        if (!PyExceptionClass_Check(
                (PyObject *)CompileTime_Get(e->source)->value)) {
            PycException_SetString(po, PyExc_TypeError,
                                   LE_MSG_CATCHING_NON_EXCEPTION);
            return false;
        }
    }
    return true;
at_run_time:
    return psyco_generic_call(po, cimpl_check_except_type_valid,
                              CfNoReturnValue | CfReturnTypeInt | CfPyErrIfNeg,
                              "v", right) != NULL;
}

/* the condition under which the exception 'exc' matches 'cls', a class
   or a tuple of them (PyErr_GivenExceptionMatches, which can't fail) */
static condition_code_t
exc_matches(PsycoObject *po, vinfo_t *exc, vinfo_t *cls)
{
    condition_code_t cc;
    vinfo_t *x;
    /* a virtual exception's class matches as it would, known now where
       the classes are */
    if (PsycoException_IsVirtual(exc))
        exc = PsycoException_Item(exc, iOB_TYPE);
    x = psyco_generic_call(po, PyErr_GivenExceptionMatches,
                           CfReturnTypeInt | CfNotNegative | CfNoPython |
                               CfNoBlock |
                               (is_compiletime(exc->source) ? CfPure : 0),
                           "vv", exc, cls);
    if (x == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, x);
    vinfo_decref(x, po);
    return cc;
}

/* exc_matches for the class 'cls' known now */
static condition_code_t
exc_matches_class(PsycoObject *po, vinfo_t *exc, PyObject *cls)
{
    vinfo_t *vcls = vinfo_new(CompileTime_New((long)cls));
    condition_code_t cc = exc_matches(po, exc, vcls);
    vinfo_decref(vcls, po);
    return cc;
}
#endif

#if LE_HAS_OPCODE_MATCH_MAPPING
/* ceval.c MATCH_MAPPING */
static PyObject *
cimpl_match_mapping(PyObject *subject)
{
    int match = Py_TYPE(subject)->tp_flags & Py_TPFLAGS_MAPPING;
    PyObject *res = match ? Py_True : Py_False;
    Py_INCREF(res);
    return res;
}
#endif

#if LE_HAS_OPCODE_MATCH_SEQUENCE
/* ceval.c MATCH_SEQUENCE */
static PyObject *
cimpl_match_sequence(PyObject *subject)
{
    int match = Py_TYPE(subject)->tp_flags & Py_TPFLAGS_SEQUENCE;
    PyObject *res = match ? Py_True : Py_False;
    Py_INCREF(res);
    return res;
}
#endif

#if LE_HAS_OPCODE_COPY_DICT_WITHOUT_KEYS
/* ceval.c COPY_DICT_WITHOUT_KEYS: rest, which takes the place of keys */
static PyObject *
cimpl_copy_dict_without_keys(PyObject *subject, PyObject *keys)
{
    PyObject *rest = PyDict_New();
    if (rest == NULL || PyDict_Update(rest, subject)) {
        Py_XDECREF(rest);
        return NULL;
    }
    for (Py_ssize_t i = 0; i < PyTuple_GET_SIZE(keys); i++) {
        if (PyDict_DelItem(rest, PyTuple_GET_ITEM(keys, i))) {
            Py_DECREF(rest);
            return NULL;
        }
    }
    return rest;
}
#endif

static int
cimpl_check_args_iterable(PyObject *func, PyObject *args)
{
#ifdef LE_MSG_STAR_NOT_ITERABLE_NO_FUNCTION
    if (Py_TYPE(args)->tp_iter == NULL && !PySequence_Check(args)) {
        PyErr_Format(PyExc_TypeError, LE_MSG_STAR_NOT_ITERABLE_NO_FUNCTION,
                     Py_TYPE(args)->tp_name);
        return -1;
    }
#elif LE_HAS_FUNCTION_STR
    if (Py_TYPE(args)->tp_iter == NULL && !PySequence_Check(args)) {
        PyErr_Clear();
        PyObject *funcstr = _PyObject_FunctionStr(func);
        if (funcstr != NULL) {
            PyErr_Format(PyExc_TypeError,
                         LE_MSG_STAR_NOT_ITERABLE_FUNCTION_STR, funcstr,
                         Py_TYPE(args)->tp_name);
            Py_DECREF(funcstr);
        }
        return -1;
    }
#else
    if (args->ob_type->tp_iter == NULL && !PySequence_Check(args)) {
        PyErr_Format(PyExc_TypeError, LE_MSG_STAR_NOT_ITERABLE_FUNC_NAME,
                     PyEval_GetFuncName(func), PyEval_GetFuncDesc(func),
                     args->ob_type->tp_name);
        return -1;
    }
#endif
    return 0;
}

#if LE_HAS_OPCODE_BUILD_TUPLE_UNPACK_WITH_CALL
/* each iterable of ceval.c BUILD_TUPLE_UNPACK_WITH_CALL */
static PyObject *
cimpl_build_tuple_unpack_with_call(PyObject *sum, PyObject *iterable,
                                   PyObject *func)
{
    PyObject *none_val = _PyList_Extend((PyListObject *)sum, iterable);
    if (none_val == NULL) {
        if (PyErr_ExceptionMatches(PyExc_TypeError)) {
            cimpl_check_args_iterable(func, iterable);
        }
    }
    return none_val;
}
#endif

#if LE_HAS_OPCODE_BUILD_MAP_UNPACK
/* each mapping of ceval.c BUILD_MAP_UNPACK */
static int
cimpl_build_map_unpack(PyObject *sum, PyObject *arg)
{
    int err = PyDict_Update(sum, arg);
    if (err < 0) {
        if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
            PyErr_Format(PyExc_TypeError, LE_MSG_DICT_STAR_NOT_MAPPING,
                         arg->ob_type->tp_name);
        }
    }
    return err;
}
#endif

/* ceval.c CALL_FUNCTION_EX, for kwargs that are not a dict or callargs that
   are not a tuple; kwargs may be NULL */
static PyObject *
cimpl_call_function_ex(PyObject *func, PyObject *callargs, PyObject *kwargs)
{
#if LE_HAS_CEVAL_TRACE_INFO
    PyThreadState *tstate = PyThreadState_GET();
    PyTraceInfo trace_info_here = {.code = NULL, .cframe = *tstate->cframe};
    PyTraceInfo *trace_info = &trace_info_here;
#endif
    PyObject *result;

    Py_INCREF(callargs);
    Py_XINCREF(kwargs);
    if (kwargs != NULL && !PyDict_CheckExact(kwargs)) {
        PyObject *d = PyDict_New();
        if (d == NULL)
            goto error;
#if LE_HAS_KWARGS_MERGE_EX
        int dup = 0;
        if (le_dict_merge_unique(d, kwargs, &dup) < 0) {
            Py_DECREF(d);
            cimpl_format_kwargs_error(func, kwargs, dup);
            goto error;
        }
#else
        if (PyDict_Update(d, kwargs) != 0) {
            Py_DECREF(d);
            if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
                cimpl_format_kwargs_error(func, kwargs, 0);
            }
            goto error;
        }
#endif
        Py_SETREF(kwargs, d);
    }
    if (!PyTuple_CheckExact(callargs)) {
        if (cimpl_check_args_iterable(func, callargs) < 0) {
            goto error;
        }
        Py_SETREF(callargs, PySequence_Tuple(callargs));
        if (callargs == NULL) {
            goto error;
        }
    }
    result = cimpl_do_call_core(TRACE_INFO_ARG func, callargs, kwargs);
    Py_DECREF(callargs);
    Py_XDECREF(kwargs);
    return result;
error:
    Py_XDECREF(callargs);
    Py_XDECREF(kwargs);
    return NULL;
}

#if LE_STACK_SEGMENTS
/* cimpl_call_function_ex, as a direct call where CPython pushes the
   function's frame itself (segments.c:le_call_as_direct) */
static PyObject *
cimpl_call_function_ex_maybe_direct(PyObject *func, PyObject *callargs,
                                    PyObject *kwargs)
{
    if (Py_TYPE(func) == &PyFunction_Type &&
        ((PyFunctionObject *)func)->vectorcall == le_usual_vectorcall)
        return (PyObject *)le_call_as_direct(cimpl_call_function_ex,
                                             (long)func, (long)callargs,
                                             (long)kwargs, 0);
    return cimpl_call_function_ex(func, callargs, kwargs);
}
#else
#define cimpl_call_function_ex_maybe_direct cimpl_call_function_ex
#endif

#if LE_HAS_CMP_OUTCOME
/* COMPARE_OP's rich comparisons and exception match: its is and in are
   IS_OP's and CONTAINS_OP's (bytecode.h:le_instr) */
static vinfo_t *
cmp_outcome(PsycoObject *po, int op, vinfo_t *v, vinfo_t *w)
{
    condition_code_t cc;
    if (op != PyCmp_EXC_MATCH)
        return PsycoObject_RichCompare(po, v, w, op);
    if (!except_type_valid(po, w))
        return NULL;
    cc = exc_matches(po, v, w);
    if (cc == CC_ERROR)
        return NULL;
    return PsycoBool_FromCondition(po, cc);
}
#endif

#if LE_HAS_OPCODE_MATCH_CLASS
static vinfo_t *
match_class(PsycoObject *po, vinfo_t *subject, vinfo_t *type, Py_ssize_t nargs,
            vinfo_t *kwargs)
{
    const char *e;
    PyTypeObject *tp_type;
    tp_type = Psyco_NeedType(po, type);
    if (tp_type == NULL) {
        return NULL;
    }
    if ((tp_type->tp_flags & Py_TPFLAGS_TYPE_SUBCLASS) == 0) {
        e = LE_MSG_MATCH_NOT_A_TYPE;
        PycException_SetFormat(po, PyExc_TypeError, e);
        return NULL;
    }
    return psyco_generic_call(po, cimpl_match_class,
                              CfReturnTypePtr | CfNewRef | CfPyErrCheckNull,
                              "vvlv", subject, type, (long)(nargs), kwargs);
}
#endif

#if LE_HAS_OPCODE_MATCH_KEYS
static vinfo_t *
match_keys(PsycoObject *po, vinfo_t *map, vinfo_t *keys)
{
    if (PsycoTuple_Load(keys) == 0) {
        return PsycoTuple_New(0, NULL);
    }
    return psyco_generic_call(po, cimpl_match_keys, CfCommonNewRefPyObject,
                              "vv", map, keys);
}
#endif

/* a global's NameError: ceval's NAME_ERROR_MSG through its own function */
static void
cimpl_name_error(PyObject *w)
{
    cimpl_format_exc_check_arg(PyExc_NameError, LE_MSG_NAME_NOT_DEFINED, w);
}

static vinfo_t *
ex_call(PsycoObject *po, vinfo_t *func, vinfo_t *callargs, vinfo_t *kwargs,
        PyTypeObject *t);

/* the stack items CALL_FUNCTION_EX pops: [kwargs], args, the callable,
   and the NULL under it, where PUSH_NULL puts one there */
static int
call_ex_pops(int oparg)
{
    return 2 + (LE_HAS_CALL_EX_KWARGS_SLOT || (oparg & 1)) +
           LE_HAS_OPCODE_PUSH_NULL;
}

/* CALL_FUNCTION_EX: f(*args) or f(*args, **kwargs). The stack, top down:
   [kwargs], args, and the callable beside its NULL. The kwargs slot is
   there whenever argument bit 0 is set, or always where CALL_EX_KWARGS_SLOT
   (a NULL there for a call with none). f(*tuple), f(*tuple, **k) while k
   is empty, and f(*tuple, **d) of a Python function or method with d an
   exact dict, go straight to PsycoObject_Call, which can specialise the
   call; anything else runs CPython's whole case at run time (its copy
   cimpl_call_function_ex). */
static vinfo_t *
psyco_ext_do_call_ex(PsycoObject *po, int oparg, vinfo_t **stack_top,
                     int *stack_to_pop)
{
    int slot = LE_HAS_CALL_EX_KWARGS_SLOT || (oparg & 1);
    vinfo_t *kwargs = slot ? stack_top[-1] : NULL;
    vinfo_t *callargs = stack_top[-1 - slot];
    vinfo_t *func = stack_top[-2 - slot - LE_HAS_CALLABLE_UNDER_NULL];
    vinfo_t **kwvalues;
    PyTypeObject *t;
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
    vinfo_t *result;
#endif
    *stack_to_pop = call_ex_pops(oparg);
    if (kwargs != NULL && psyco_knowntobe(kwargs, 0))
        kwargs = NULL;

    t = Psyco_NeedType(po, callargs);
    if (t == NULL)
        return NULL;
    /* what ex_call tests for a dict's keywords, promoted before anything is
       emitted */
    if (kwargs != NULL && t == &PyTuple_Type &&
        PsycoDict_PendingNames(kwargs, &kwvalues) == NULL &&
        (Psyco_NeedType(po, kwargs) == NULL ||
         Psyco_NeedType(po, func) == NULL))
        return NULL;
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
    /* ceval's specialised call of a Python function counts its frame
       without testing the recursion limit: so does a direct call
       (psyfunc.c:psyco_call_pyfunc), and the entry of the real call's
       frame (le_ex_callee), which is cleared after */
    {
        PyTypeObject *ft = Psyco_NeedType(po, func);
        if (ft == NULL)
            return NULL;
        if (ft == &PyFunction_Type) {
            vinfo_t *none = psyco_vi_Zero();
            if (!ex_callee_store(po, func)) {
                vinfo_decref(none, po);
                return NULL;
            }
            po->pr.ex_call = 1;
            result = ex_call(po, func, callargs, kwargs, t);
            po->pr.ex_call = 0;
            if (result != NULL && !ex_callee_store(po, none)) {
                vinfo_decref(result, po);
                result = NULL;
            }
            vinfo_decref(none, po);
            return result;
        }
    }
#endif
    return ex_call(po, func, callargs, kwargs, t);
}

/* PsycoObject_Call for ex_call: CPython runs a bound method's frame from
   C (PyObject_Call), as the direct call then counts it */
static vinfo_t *
ex_direct_call(PsycoObject *po, vinfo_t *func, vinfo_t *callargs,
               vinfo_t *kwargs)
{
    vinfo_t *result;
    po->pr.ex_method = Psyco_KnownType(func) == &PyMethod_Type;
    po->pr.main_call = po->pr.inline_depth + 1;
    result = PsycoObject_Call(po, func, callargs, kwargs);
    po->pr.main_call = 0;
    po->pr.ex_method = 0;
    return result;
}

/* whether the dict of the f(*a, **d) being compiled is one its own
   instructions made, which nothing else holds: f(*a, **k) passes the local
   k itself where no instruction merges it into a new dict */
static bool
ex_call_owns_dict(PsycoObject *po)
{
    le_code_t c = le_code(po->pr.co);
    int pos = po->pr.next_instr;
    int op = le_prev(c, &pos).op;
    return op == BUILD_MAP || op == BUILD_CONST_KEY_MAP
#if LE_HAS_OPCODE_DICT_MERGE
           || op == DICT_MERGE
#endif
#if LE_HAS_OPCODE_BUILD_MAP_UNPACK_WITH_CALL
           || op == BUILD_MAP_UNPACK_WITH_CALL
#endif
        ;
}

/* whether dict 'd' is known while compiling to be empty: pending keywords
   with no names, or a shaped dict with no keys */
static bool
dict_known_empty(vinfo_t *d)
{
    vinfo_t **values;
    PyObject *keys = PsycoDict_PendingNames(d, &values);
    long made;
    if (keys == NULL && PsycoDict_IsShaped(d))
        PsycoDict_ShapedParts(d, &keys, &made);
    return keys != NULL && PyTuple_GET_SIZE(keys) == 0;
}

/* the keywords shaped dict 'd' gives a call, its keys all exact str: the
   names, with *values set; NULL for anything else, and for a shared one,
   which a callee may change */
static PyObject *
shaped_keywords(vinfo_t *d, vinfo_t ***values)
{
    PyObject *keys;
    long made;
    int i, k;
    if (d == NULL || !PsycoDict_IsShaped(d) || PsycoDict_IsShared(d))
        return NULL;
    k = PsycoDict_ShapedParts(d, &keys, &made);
    for (i = 0; i < PyTuple_GET_SIZE(keys); i++)
        if (!PyUnicode_CheckExact(PyTuple_GET_ITEM(keys, i)) ||
            d->array->items[k + i] == NULL)
            return NULL;
    *values = d->array->items + k;
    return keys;
}

/* psyco_ext_do_call_ex's call, once callargs' type 't' is known. A
   compact list's items are made a tuple from its block, as
   PySequence_Tuple would make it from the list, which stays compact. */
static vinfo_t *
ex_call(PsycoObject *po, vinfo_t *func, vinfo_t *callargs, vinfo_t *kwargs,
        PyTypeObject *t)
{
    vinfo_t *zero = NULL, *result, **kwvalues, *items;
    if (t == &PyList_Type)
        switch (PsycoList_Block(po, callargs, NULL)) {
            case 1:
                items = PsycoList_AsTuple(po, callargs);
                if (items == NULL)
                    return NULL;
                result = ex_call(po, func, items, kwargs, &PyTuple_Type);
                vinfo_decref(items, po);
                return result;
            case -1:
                return NULL;
        }
    if (kwargs == NULL)
        kwargs = zero = psyco_vi_Zero();
    else if (t == &PyTuple_Type && dict_known_empty(kwargs)) {
        /* f(*args, **k) with k empty: a class's call takes an empty dict
           as none, as its __new__ and __init__ do, Python or C */
        PyTypeObject *ft = Psyco_NeedType(po, func);
        if (ft == NULL)
            return NULL;
        if (ft == &PyType_Type)
            kwargs = zero = psyco_vi_Zero();
    }
    if (t == &PyTuple_Type && zero == NULL) {
        /* f(*args, **k) of a shaped k a function or a method binds as it
           binds its keywords: the callee's own dict is new */
        PyObject *names = shaped_keywords(kwargs, &kwvalues);
        if (names != NULL) {
            PyTypeObject *ft = Psyco_NeedType(po, func);
            if (ft == NULL)
                return NULL;
            if (ft == &PyFunction_Type || ft == &PyMethod_Type) {
                kwargs = zero = PsycoDict_PendingKeywords(names, kwvalues);
                result = ex_direct_call(po, func, callargs, kwargs);
                goto done;
            }
        }
    }
    if (t == &PyTuple_Type && zero == NULL &&
        PsycoDict_PendingNames(kwargs, &kwvalues) != NULL) {
        /* f(*args, **k) with k pending keywords (DICT_MERGE): a function's
           or a method's vectorcall takes an empty dict as none */
        PyTypeObject *ft = Psyco_NeedType(po, func);
        if (ft == NULL)
            return NULL;
        if ((ft == &PyFunction_Type || ft == &PyMethod_Type) &&
            PyTuple_GET_SIZE(PsycoDict_PendingNames(kwargs, &kwvalues)) == 0)
            kwargs = zero = psyco_vi_Zero();
        result = ex_direct_call(po, func, callargs, kwargs);
        goto done;
    }
    if (t == &PyTuple_Type && zero != NULL) {
        /* f(*args): the call can be specialised. With **kwargs it goes to the
           run-time helper, which holds a reference to the dict as ceval does
         */
        result = ex_direct_call(po, func, callargs, kwargs);
        goto done;
    }
    if (t == &PyTuple_Type && PsycoTuple_Load(callargs) >= 0 &&
        Psyco_KnownType(kwargs) == &PyDict_Type &&
        (Psyco_KnownType(func) == &PyFunction_Type ||
         Psyco_KnownType(func) == &PyMethod_Type)) {
        /* f(*args, **d) of a Python function, d an exact dict: its keywords
           bind at run time (psyfunc.c:psyco_dict_keywords) */
        po->pr.ex_keywords = ex_call_owns_dict(po) ? EX_KEYWORDS_OWN : 1;
        result = ex_direct_call(po, func, callargs, kwargs);
        po->pr.ex_keywords = 0;
        goto done;
    }
    result = psyco_generic_call(po, cimpl_call_function_ex_maybe_direct,
                                CfCommonNewRefPyObject, "vvv", func, callargs,
                                kwargs);
done:
    vinfo_xdecref(zero, po);
    return result;
}

/* ceval.c:special_lookup */
static PyObject *
special_lookup(PyObject *o, _Py_Identifier *id)
{
    PyObject *res = le_lookup_special_id(o, id);
    if (res == NULL && !PyErr_Occurred()) {
        PyErr_SetObject(PyExc_AttributeError, _PyUnicode_FromId(id));
        return NULL;
    }
    return res;
}

/* ceval.c SETUP_WITH up to the block setup: out[0] gets the bound
   __exit__, out[1] __enter__'s result, the exit method looked up first
   where 'exit_first' says. Unlike ceval, mgr stays on the stack (one
   reference more) while __enter__ runs. */
static int
with_enter(PyObject *mgr, _Py_Identifier *enter_id, _Py_Identifier *exit_id,
           bool exit_first, PyObject *out[])
{
    PyObject *enter = NULL, *exit = NULL, *res;
    if (exit_first && (exit = special_lookup(mgr, exit_id)) == NULL)
        return -1;
    enter = special_lookup(mgr, enter_id);
    if (enter == NULL) {
        Py_XDECREF(exit);
        return -1;
    }
    if (!exit_first && (exit = special_lookup(mgr, exit_id)) == NULL) {
        Py_DECREF(enter);
        return -1;
    }
    res = PyObject_CallObject(enter, NULL);
    Py_DECREF(enter);
    if (res == NULL) {
        Py_DECREF(exit);
        return -1;
    }
    out[0] = exit;
    out[1] = res;
    return 0;
}

static int
cimpl_setup_with(PyObject *mgr, PyObject *out[])
{
    _Py_IDENTIFIER(__exit__);
    _Py_IDENTIFIER(__enter__);
    return with_enter(mgr, &PyId___enter__, &PyId___exit__, false, out);
}

/* ceval.c BEFORE_ASYNC_WITH, as cimpl_setup_with: out[1] is what
   __aenter__ returns, to be awaited */
static int
cimpl_before_async_with(PyObject *mgr, PyObject *out[])
{
    _Py_IDENTIFIER(__aexit__);
    _Py_IDENTIFIER(__aenter__);
    return with_enter(mgr, &PyId___aenter__, &PyId___aexit__,
                      LE_HAS_AWITH_EXIT_FIRST, out);
}

#if LE_HAS_EXCEPTION_TABLE && LE_HAS_OPCODE_BEFORE_WITH
/* ceval.c BEFORE_WITH and BEFORE_ASYNC_WITH: out[0] gets the bound exit
   method, out[1] what the enter method returns ('no_enter' and 'no_exit'
   the messages for a missing one). Unlike ceval, mgr stays on the stack
   (one reference more) while the enter method runs. */
static int
before_with(PyObject *mgr, _Py_Identifier *enter_id, _Py_Identifier *exit_id,
            const char *no_enter, const char *no_exit, PyObject *out[])
{
    PyObject *enter = le_lookup_special_id(mgr, enter_id), *exit, *res;
    if (enter == NULL) {
        if (!PyErr_Occurred())
            PyErr_Format(PyExc_TypeError, no_enter, Py_TYPE(mgr)->tp_name);
        return -1;
    }
    exit = le_lookup_special_id(mgr, exit_id);
    if (exit == NULL) {
        if (!PyErr_Occurred())
            PyErr_Format(PyExc_TypeError, no_exit, Py_TYPE(mgr)->tp_name);
        Py_DECREF(enter);
        return -1;
    }
    res = PyObject_CallObject(enter, NULL);
    Py_DECREF(enter);
    if (res == NULL) {
        Py_DECREF(exit);
        return -1;
    }
    out[0] = exit;
    out[1] = res;
    return 0;
}

static int
cimpl_before_with(PyObject *mgr, PyObject *out[])
{
    _Py_IDENTIFIER(__exit__);
    _Py_IDENTIFIER(__enter__);
    return before_with(mgr, &PyId___enter__, &PyId___exit__,
                       LE_MSG_WITH_NO_ENTER, LE_MSG_WITH_NO_EXIT, out);
}

static int
cimpl_before_awith(PyObject *mgr, PyObject *out[])
{
    _Py_IDENTIFIER(__aexit__);
    _Py_IDENTIFIER(__aenter__);
    return before_with(mgr, &PyId___aenter__, &PyId___aexit__,
                       LE_MSG_AWITH_NO_AENTER, LE_MSG_AWITH_NO_AEXIT, out);
}
#else
#define cimpl_before_awith cimpl_before_async_with
#endif

#if LE_HAS_OPCODE_LOAD_SPECIAL
/* LOAD_SPECIAL of __enter__ or __exit__ on a virtual or compact instance
   whose class has a plain function: true with *f the function, the
   instance its self, so that it stays one; false where CPython's load is
   to do it, or with an exception */
static bool
load_special_known(PsycoObject *po, int which, vinfo_t *owner, vinfo_t **f)
{
    PyObject *name = _Py_SpecialMethods[which].name, *func;
    int k;
    if (PyUnicode_CompareWithASCIIString(name, "__enter__") == 0)
        k = LE_SPECIAL_ENTER;
    else if (PyUnicode_CompareWithASCIIString(name, "__exit__") == 0)
        k = LE_SPECIAL_EXIT;
    else
        return false;
    if (PsycoInstance_ClassAttr(po, owner, k, &func) <= 0 || func == NULL ||
        !PyFunction_Check(func))
        return false;
    Py_INCREF(func);
    *f = vinfo_new(CompileTime_NewSk(sk_new((long)func, SkFlagPyObj)));
    return true;
}
#endif

/* WITH_CLEANUP_START's call */
static PyObject *
cimpl_call_exit(PyObject *exit_func, PyObject *exc, PyObject *val,
                PyObject *tb)
{
    return PyObject_CallFunctionObjArgs(exit_func, exc, val, tb, NULL);
}

/* with on a virtual or compact instance: __enter__ and __exit__ of its
   class, plain functions, so that it stays one. 1 with *exit __exit__
   bound to mgr (a virtual method) and *enter the __enter__ function
   (borrowed); 0 where CPython's code is to do it all; -1. */
static int
with_methods_known(PsycoObject *po, vinfo_t *mgr, vinfo_t **exit,
                   PyObject **enter)
{
    PyObject *exit_func;
    vinfo_t *vf;
    int r = PsycoInstance_ClassAttr(po, mgr, LE_SPECIAL_ENTER, enter);
    if (r <= 0 || *enter == NULL || !PyFunction_Check(*enter))
        return r < 0 ? -1 : 0;
    r = PsycoInstance_ClassAttr(po, mgr, LE_SPECIAL_EXIT, &exit_func);
    if (r <= 0 || exit_func == NULL || !PyFunction_Check(exit_func))
        return r < 0 ? -1 : 0;
    Py_INCREF(exit_func);
    vf = vinfo_new(CompileTime_NewSk(sk_new((long)exit_func, SkFlagPyObj)));
    *exit = PsycoMethod_New(vf, mgr);
    vinfo_decref(vf, po);
    return 1;
}

/* the step on __enter__'s result: the with's block, where the version has
   one, goes under it with its handler at 'handler' (-1: none) */
static vinfo_t *
with_entered(PsycoObject *po, vinfo_t *r, long handler, vinfo_t **saved,
             bool inlined)
{
    (void)saved;
    (void)inlined;
    if (handler >= 0)
        block_setup(po, SETUP_FINALLY, (int)handler, po->pr.stack_level);
    return r;
}

/* mgr.__enter__(), the with's exit having replaced mgr on the stack, as
   ceval's has while it runs. Its body may be inlined, returning into the
   instruction's end (NULL with EInline), which pushes its result; the
   with's block goes under the result (with_entered). */
static vinfo_t *
with_enter_call(PsycoObject *po, PyObject *enter, vinfo_t *mgr, int handler)
{
    struct inline_step_s step;
    vinfo_t *r;
    step.fn = with_entered;
    step.no = handler;
    step.nsaved = 0;
    po->pr.inline_tail = LE_INLINE_CONT_OP; /* pops nothing */
    r = psyco_call_with_step(po, enter, mgr, NULL, 0, &step, true);
    po->pr.inline_tail = 0;
    return r;
}

/* whether the with's __exit__ is a plain function known now, with its
   self (with_methods_known's virtual method, or LOAD_SPECIAL's function
   under its self, *self, NULL for none): *f the function, *self its self */
static bool
with_exit_known(vinfo_t *exit, vinfo_t **self, PyObject **f)
{
    if (*self == NULL &&
        exit->source == VirtualTime_New(&psyco_computed_method)) {
        *self = exit->array->items[iMETHOD_IM_SELF];
        exit = exit->array->items[iMETHOD_IM_FUNC];
    }
    if (*self == NULL || !is_compiletime(exit->source))
        return false;
    *f = (PyObject *)CompileTime_Get(exit->source)->value;
    return PyFunction_Check(*f);
}

/* f(self, *args[:3]), the with's __exit__ that with_exit_known found */
static vinfo_t *
with_exit_call(PsycoObject *po, PyObject *f, vinfo_t *self, vinfo_t *exc,
               vinfo_t *val, vinfo_t *tb)
{
    vinfo_t *args[3] = {exc, val, tb};
    return psyco_call_special_n(po, f, self, args, 3, NULL);
}

#if LE_HAS_EXCEPTION_TABLE
/* WITH_EXCEPT_START's arguments from the exception value: its type, and
   its traceback, None for none */
static PyObject *
cimpl_exc_type(PyObject *value)
{
    Py_INCREF(Py_TYPE(value));
    return (PyObject *)Py_TYPE(value);
}

static PyObject *
cimpl_exc_traceback(PyObject *value)
{
    PyObject *tb = PyException_GetTraceback(value);
    if (tb == NULL) {
        tb = Py_None;
        Py_INCREF(tb);
    }
    return tb;
}

/* with_exit_call with the exception value's type, value and traceback */
static vinfo_t *
with_exit_exc(PsycoObject *po, PyObject *f, vinfo_t *self, vinfo_t *value)
{
    vinfo_t *exc, *tb, *r = NULL;
    if (PsycoException_IsVirtual(value)) {
        /* its class, and the traceback it was caught with */
        exc = PsycoException_Item(value, iOB_TYPE);
        tb = PsycoException_Item(value, iEXC_TRACEBACK);
        if (tb == NULL)
            tb = psyco_vi_None();
        else
            vinfo_incref(tb);
        r = with_exit_call(po, f, self, exc, value, tb);
        vinfo_decref(tb, po);
        return r;
    }
    exc = psyco_generic_call(
        po, cimpl_exc_type,
        CfCommonNewRefPyObjectNoError | CfNoPython | CfNoBlock, "v", value);
    if (exc == NULL)
        return NULL;
    tb = psyco_generic_call(
        po, cimpl_exc_traceback,
        CfCommonNewRefPyObjectNoError | CfNoPython | CfNoBlock, "v", value);
    if (tb != NULL) {
        r = with_exit_call(po, f, self, exc, value, tb);
        vinfo_decref(tb, po);
    }
    vinfo_decref(exc, po);
    return r;
}
#endif

/* x, a new reference, as the global w found in 'namespace': where x is a
   lazy import's proxy, the module it imports, which also replaces it there
   (ceval.c:_PyEval_LoadGlobalStackRef). Takes the reference. */
static PyObject *
loaded_global(PyObject *x, PyObject *w, PyObject *namespace)
{
#if LE_HAS_LAZY_IMPORT_REIFY_LINKABLE
    if (x != NULL && PyLazyImport_CheckExact(x)) {
        PyObject *module =
            _PyLazyImport_Reify(PyThreadState_GET(), x, w, namespace);
        Py_DECREF(x);
        return module;
    }
#else
    (void)w;
    (void)namespace;
#endif
    return x;
}

static PyObject *
cimpl_load_global(PyObject *globals, PyObject *builtins, PyObject *w)
{
    PyObject *x, *namespace = globals;
    le_recursion_suspend();
    if (!PyDict_CheckExact(globals) || !PyDict_CheckExact(builtins)) {
        /* as ceval does: their __getitem__ and __missing__ run */
        x = PyObject_GetItem(globals, w);
        if (x == NULL && PyErr_ExceptionMatches(PyExc_KeyError)) {
            PyErr_Clear();
            namespace = builtins;
            x = PyObject_GetItem(builtins, w);
            if (x == NULL && PyErr_ExceptionMatches(PyExc_KeyError))
                cimpl_name_error(w);
        }
        x = loaded_global(x, w, namespace);
        le_recursion_resume();
        return x;
    }
    x = PyDict_GetItem(globals, w);
    if (x == NULL) {
        namespace = builtins;
        x = PyDict_GetItem(builtins, w);
        if (x == NULL) {
            cimpl_name_error(w);
            le_recursion_resume();
            return NULL;
        }
    }
    Py_INCREF(x);
    x = loaded_global(x, w, namespace);
    le_recursion_resume();
    return x;
}

/* ceval.c:unpack_iterable (argcntafter -1: no starred target), returning
   0 or -1 and filling sp[] upwards: the first item in sp[0], which the
   caller pushes last, so that it is on top as in ceval */
static int
unpack_iterable(PyObject *v, int argcnt, int argcntafter, PyObject **sp)
{
    int i = 0, j = 0;
    Py_ssize_t ll = 0;
    PyObject *it; /* iter(v) */
    PyObject *w;
    PyObject *l = NULL; /* variable list */

    extra_assert(v != NULL);

    it = PyObject_GetIter(v);
    if (it == NULL) {
        if (PyErr_ExceptionMatches(PyExc_TypeError) &&
            v->ob_type->tp_iter == NULL && !PySequence_Check(v))
            PyErr_Format(PyExc_TypeError, LE_MSG_UNPACK_NON_ITERABLE,
                         v->ob_type->tp_name);
        return -1;
    }

    for (; i < argcnt; i++) {
        w = PyIter_Next(it);
        if (w == NULL) {
            /* Iterator done, via error or exhaustion. */
            if (!PyErr_Occurred()) {
                if (argcntafter == -1)
                    PyErr_Format(PyExc_ValueError, LE_MSG_UNPACK_NOT_ENOUGH,
                                 argcnt, i);
                else
                    PyErr_Format(PyExc_ValueError,
                                 LE_MSG_UNPACK_NOT_ENOUGH_STAR,
                                 argcnt + argcntafter, i);
            }
            goto Error;
        }
        *sp++ = w;
    }

    if (argcntafter == -1) {
        /* We better have exhausted the iterator now. */
        w = PyIter_Next(it);
        if (w == NULL) {
            if (PyErr_Occurred())
                goto Error;
            Py_DECREF(it);
            return 0;
        }
        Py_DECREF(w);
#ifdef LE_MSG_UNPACK_TOO_MANY_SIZED
        if (PyList_CheckExact(v) || PyTuple_CheckExact(v) ||
            PyDict_CheckExact(v)) {
            ll = PyDict_CheckExact(v) ? PyDict_Size(v) : Py_SIZE(v);
            if (ll > argcnt) {
                PyErr_Format(PyExc_ValueError, LE_MSG_UNPACK_TOO_MANY_SIZED,
                             argcnt, ll);
                goto Error;
            }
        }
#endif
        PyErr_Format(PyExc_ValueError, LE_MSG_UNPACK_TOO_MANY, argcnt);
        goto Error;
    }

    l = PySequence_List(it);
    if (l == NULL)
        goto Error;
    *sp++ = l;
    i++;

    ll = PyList_GET_SIZE(l);
    if (ll < argcntafter) {
        PyErr_Format(PyExc_ValueError, LE_MSG_UNPACK_NOT_ENOUGH_AFTER_STAR,
                     argcnt + argcntafter, argcnt + ll);
        goto Error;
    }

    /* Pop the "after-variable" args off the list. */
    for (j = argcntafter; j > 0; j--, i++) *sp++ = PyList_GET_ITEM(l, ll - j);
    /* Resize the list. */
    ((PyVarObject *)l)->ob_size = ll - argcntafter;
    Py_DECREF(it);
    return 0;

Error:
    for (; i > 0; i--) Py_DECREF(*--sp);
    Py_XDECREF(it);
    return -1;
}

static int
cimpl_unpack_iterable(PyObject *v, long argcnt, PyObject **sp)
{
    return unpack_iterable(v, (int)argcnt, -1, sp);
}

/* UNPACK_EX's oparg: the targets before the star, and after it << 8 */
static int
cimpl_unpack_ex(PyObject *v, long oparg, PyObject **sp)
{
    return unpack_iterable(v, (int)(oparg & 0xFF), (int)(oparg >> 8), sp);
}

static int
cimpl_unpack_list(PyObject *listobject, long argcnt, PyObject **sp)
{
    int i;
    extra_assert(PyList_CheckExact(listobject));

    if (PyList_GET_SIZE(listobject) != argcnt)
        return cimpl_unpack_iterable(listobject, argcnt, sp); /* the error */
    for (i = argcnt; i--;) {
        PyObject *v = sp[i] = PyList_GET_ITEM(listobject, i);
        Py_INCREF(v);
    }
    return 0;
}

/* Logic for the raise statement. */
/* 3.7 ceval.c do_raise's reraise, with ceval's traceback rule: a reraised
   exception gets no entry for this frame (ceval goes to exception_unwind),
   so the unwind loop records none, and the RuntimeError
   for no active exception gets its entry here instead (ceval's error:). */
static void
cimpl_reraise(PyCodeObject *code, PyObject *globals, int lasti, int lineno)
{
    PyObject *type, *value, *tb;
    PyThreadState *tstate = PyThreadState_GET();
    le_exc_info_topmost(tstate, &type, &value, &tb);
    if (type == Py_None || type == NULL) {
        PyErr_SetString(PyExc_RuntimeError, LE_MSG_NO_ACTIVE_EXCEPTION);
        cimpl_rt_traceback(code, globals, lasti, lineno);
        return;
    }
    Py_XINCREF(type);
    Py_XINCREF(value);
    Py_XINCREF(tb);
    PyErr_Restore(type, value, tb);
}

/* 3.7 ceval.c do_raise with an exception (the reraise is cimpl_reraise),
   except that it doesn't consume references to its arguments
   (psyco_generic_call can't express that), so it takes its own first */
static void
cimpl_do_raise(PyObject *exc, PyObject *cause)
{
    PyObject *type = NULL, *value = NULL;

    Py_INCREF(exc);
    Py_XINCREF(cause);

    if (PyExceptionClass_Check(exc)) {
        type = exc;
        value = PyObject_CallObject(exc, NULL);
        if (value == NULL)
            goto raise_error;
        if (!PyExceptionInstance_Check(value)) {
            PyErr_Format(PyExc_TypeError, LE_MSG_RAISE_NOT_INSTANCE, type,
                         Py_TYPE(value));
            goto raise_error;
        }
    }
    else if (PyExceptionInstance_Check(exc)) {
        value = exc;
        type = PyExceptionInstance_Class(exc);
        Py_INCREF(type);
    }
    else {
        Py_DECREF(exc);
        PyErr_SetString(PyExc_TypeError, LE_MSG_RAISE_NOT_EXCEPTION);
        goto raise_error;
    }

    if (cause) {
        PyObject *fixed_cause;
        if (PyExceptionClass_Check(cause)) {
            fixed_cause = PyObject_CallObject(cause, NULL);
            if (fixed_cause == NULL)
                goto raise_error;
            if (LE_HAS_RAISE_CAUSE_CHECKED &&
                !PyExceptionInstance_Check(fixed_cause)) {
                PyErr_Format(PyExc_TypeError, LE_MSG_RAISE_NOT_INSTANCE, cause,
                             Py_TYPE(fixed_cause));
                Py_DECREF(fixed_cause);
                goto raise_error;
            }
            Py_DECREF(cause);
        }
        else if (PyExceptionInstance_Check(cause)) {
            fixed_cause = cause;
        }
        else if (cause == Py_None) {
            Py_DECREF(cause);
            fixed_cause = NULL;
        }
        else {
            PyErr_SetString(PyExc_TypeError, LE_MSG_RAISE_CAUSE_NOT_EXCEPTION);
            goto raise_error;
        }
        PyException_SetCause(value, fixed_cause);
    }

    PyErr_SetObject(type, value);
    Py_DECREF(value);
    Py_DECREF(type);
    return;

raise_error:
    Py_XDECREF(value);
    Py_XDECREF(type);
    Py_XDECREF(cause);
}

static PyObject *
cimpl_import_name(PyObject *globals, PyObject *builtins, PyObject *locals,
                  PyObject *name, PyObject *fromlist, PyObject *fitharg)
{
    PyObject *w;
    PyObject *x = PyDict_GetItem(builtins, s_import);
    if (x == NULL) {
        PyErr_SetString(PyExc_ImportError, LE_MSG_NO_IMPORT);
        return NULL;
    }
    if (PyLong_AsLong(fitharg) != -1 || PyErr_Occurred())
        w = PyTuple_Pack(5, name, globals, locals, fromlist, fitharg);
    else
        w = Py_BuildValue("(OOOO)", name, globals, locals, fromlist);
    if (w == NULL)
        return NULL;
    x = PyObject_CallObject(x, w);
    Py_DECREF(w);
    return x;
}

#if LE_HAS_LAZY_IMPORT_NAME_LINKABLE
/* module code's import that the lazy imports mode or __lazy_modules__ may
   make lazy (PEP 810), at place 'lasti' of code co: the proxy keeps where
   the running frame is */
typedef struct {
    PyObject *name;
    PyCodeObject *co;
    long lasti;
} lazy_import_t;
/* its constants in one block the code's owner holds, so that the call
   takes no stack arguments, which would sit where the caller's frame base
   goes (x64/iencoding.h:FRAME_BASE_OFFSET) */
static PyObject *
cimpl_lazy_import_name(PyObject *globals, PyObject *builtins,
                       const lazy_import_t *k, PyObject *fromlist,
                       PyObject *level)
{
    PyObject *name = k->name;
    PyCodeObject *co = k->co;
    long lasti = k->lasti;
    PyThreadState *ts = PyThreadState_GET();
    le_frame_t *f = le_frame_current(ts);
    if (f != NULL && LE_FRAME_CODE(f) == co)
        LE_FRAME_PLACE(f) = _PyCode_CODE(co) + lasti;
    return _PyEval_LazyImportName(ts, builtins, globals, globals, name,
                                  fromlist, level, 0);
}
#endif

/* ceval's import_all_from, for module code's `from m import *` into its
   globals: the names of m.__all__, else those of m.__dict__ not starting
   with an underscore */
static int
cimpl_import_star(PyObject *globals, PyObject *v)
{
    PyObject *all, *dict, *name, *value;
    int skip_leading_underscores = 0;
    Py_ssize_t pos;
    int err;

    if (le_lookup_attr(v, s_all, &all) < 0)
        return -1;
    if (all == NULL) {
        if (le_lookup_attr(v, s_dict, &dict) < 0)
            return -1;
        if (dict == NULL) {
            PyErr_SetString(PyExc_ImportError, LE_MSG_IMPORT_STAR_NO_ALL);
            return -1;
        }
        all = PyMapping_Keys(dict);
        Py_DECREF(dict);
        if (all == NULL)
            return -1;
        skip_leading_underscores = 1;
    }
    for (pos = 0, err = 0;; pos++) {
        name = PySequence_GetItem(all, pos);
        if (name == NULL) {
            if (!PyErr_ExceptionMatches(PyExc_IndexError))
                err = -1;
            else
                PyErr_Clear();
            break;
        }
#ifdef LE_MSG_IMPORT_STAR_NOT_STR
        if (!PyUnicode_Check(name)) {
            PyObject *modname = PyObject_GetAttr(v, s_name);
            if (modname == NULL) {
                Py_DECREF(name);
                err = -1;
                break;
            }
            if (!PyUnicode_Check(modname))
                PyErr_Format(PyExc_TypeError,
                             LE_MSG_IMPORT_STAR_MODULE_NAME_NOT_STR,
                             Py_TYPE(modname)->tp_name);
            else
                PyErr_Format(PyExc_TypeError, LE_MSG_IMPORT_STAR_NOT_STR,
                             skip_leading_underscores ? "Key" : "Item",
                             modname,
                             skip_leading_underscores ? "__dict__" : "__all__",
                             Py_TYPE(name)->tp_name);
            Py_DECREF(modname);
            Py_DECREF(name);
            err = -1;
            break;
        }
#endif
        /* a name that isn't a str (where that isn't an error here) fails
           in the lookup */
        if (skip_leading_underscores && PyUnicode_Check(name)) {
            if (PyUnicode_READY(name) == -1) {
                Py_DECREF(name);
                err = -1;
                break;
            }
            if (PyUnicode_READ_CHAR(name, 0) == '_') {
                Py_DECREF(name);
                continue;
            }
        }
        value = PyObject_GetAttr(v, name);
        if (value == NULL)
            err = -1;
        else
            err = PyDict_SetItem(globals, name, value);
        Py_DECREF(name);
        Py_XDECREF(value);
        if (err != 0)
            break;
    }
    Py_DECREF(all);
    return err;
}

#ifdef LE_MSG_SET_ADD_NOT_SET
static int
cimpl_set_add(PyObject *set, PyObject *v)
{
    if (!PySet_CheckExact(set)) {
        PyErr_Format(PyExc_TypeError, LE_MSG_SET_ADD_NOT_SET, Py_TYPE(set));
        return -1;
    }
    return PySet_Add(set, v);
}
#endif

/* ceval's SETUP_ANNOTATIONS, for module code: an __annotations__ dict in
   its globals, unless there is one */
static int
cimpl_setup_annotations(PyObject *globals)
{
    int err;
    PyObject *ann = PyDict_GetItemWithError(globals, s_annotations);
    if (ann != NULL)
        return 0;
    if (PyErr_Occurred())
        return -1;
    ann = PyDict_New();
    if (ann == NULL)
        return -1;
    err = PyDict_SetItem(globals, s_annotations, ann);
    Py_DECREF(ann);
    return err;
}

/***************************************************************/
/***                         Main loop                         ***/
/***************************************************************/

/* PyErr_Restore of a virtual exception, raised as the interpreter would
   have raised it: with the exception being handled as its context (as
   PyErr_SetObject chains it). The traceback it has so far goes with it.
   Takes the references, as PyErr_Restore. */
static void
cimpl_raise_virtual(PyObject *type, PyObject *value, PyObject *tb)
{
    PyObject *t, *v, *none;
    PyErr_SetObject(type, value);
    Py_DECREF(type);
    Py_XDECREF(value);
    if (tb != NULL) {
        PyErr_Fetch(&t, &v, &none);
        Py_XDECREF(none);
        PyErr_Restore(t, v, tb);
    }
}

static bool
compute_and_raise_exception(PsycoObject *po)
{
    /* &ERtPython is the case where the code that raised
       the Python exception is already written, e.g. when
       we called a function in the Python interpreter which
       raised an exception. */
    if (!PycException_Is(po, &ERtPython)) {
        /* In the other cases (virtual exception),
           compute and raise the exception now. */
        char args[4];
        args[3] = 0;
        /* the thread's handled exception first, which the exception's
           context may be */
        if (!PsycoException_MakeHandled(po))
            return false;
        if (PsycoException_IsVirtual(po->pr.val)) {
            /* made with its context: raised as it is */
            if ((po->pr.tb != NULL && !compute_vinfo(po->pr.tb, po)) ||
                !compute_vinfo(po->pr.val, po))
                return false;
            return psyco_generic_call(
                       po, cimpl_raise_made, CfNoReturnValue | CfNoPython,
                       po->pr.tb != NULL ? "vv" : "vl", po->pr.val,
                       po->pr.tb != NULL ? (long)po->pr.tb : 0L) != NULL;
        }
        /* given to C: real first, so each reference given is an object's */
        if ((po->pr.tb != NULL && !compute_vinfo(po->pr.tb, po)) ||
            (po->pr.val != NULL && !compute_vinfo(po->pr.val, po)) ||
            !compute_vinfo(po->pr.exc, po))
            return false;
        if (po->pr.tb == NULL)
            args[2] = 'l';
        else {
            args[2] = 'v';
            consume_reference(po, po->pr.tb);
        }
        if (po->pr.val == NULL)
            args[1] = 'l';
        else {
            args[1] = 'v';
            consume_reference(po, po->pr.val);
        }
        args[0] = 'v';
        consume_reference(po, po->pr.exc);
        return (psyco_generic_call(po, cimpl_raise_virtual, CfNoReturnValue,
                                   args, po->pr.exc, po->pr.val,
                                   po->pr.tb) != NULL);
    }
    else
        return true;
}

DEFINEFN
bool
PycException_AtRunTime(PsycoObject *po)
{
    if (!compute_and_raise_exception(po))
        return false;
    clear_pseudo_exception(po);
    return true;
}

/* 'kind' a generators.h le_gen_kind_t */
static void
cimpl_generator_stop(long kind)
{
    PyObject *exc, *val, *tb;
    const char *msg;
    if (PyErr_ExceptionMatches(PyExc_StopIteration))
        msg = kind == LE_GEN_ASYNC       ? LE_MSG_ASYNC_GEN_STOP_ITERATION
              : kind == LE_GEN_COROUTINE ? LE_MSG_CORO_STOP_ITERATION
                                         : LE_MSG_GENERATOR_STOP_ITERATION;
    else if (kind == LE_GEN_ASYNC &&
             PyErr_ExceptionMatches(PyExc_StopAsyncIteration))
        msg = LE_MSG_ASYNC_GEN_STOP_ASYNC_ITERATION;
    else
        return;
    PyErr_Fetch(&exc, &val, &tb);
    PyErr_NormalizeException(&exc, &val, &tb);
    if (tb != NULL)
        PyException_SetTraceback(val, tb);
    Py_DECREF(exc);
    Py_XDECREF(tb);
    PyErr_SetString(PyExc_RuntimeError, msg);
    /* as _PyErr_ChainExceptions: the new exception's cause and context */
    {
        PyObject *e2, *v2, *t2;
        PyErr_Fetch(&e2, &v2, &t2);
        PyErr_NormalizeException(&e2, &v2, &t2);
        Py_INCREF(val);
        PyException_SetCause(v2, val);
        PyException_SetContext(v2, val);
        PyErr_Restore(e2, v2, t2);
    }
}

#ifdef INTRINSIC_BUILD_FROZENSET
/* frozenset() of a set display or comprehension: the new set becomes the
   frozenset, through CPython's own intrinsic, which _PySet_Freeze (not
   exported) does */
static PyObject *
cimpl_build_frozenset(PyObject *set)
{
    return _PyIntrinsics_UnaryFunctions[INTRINSIC_BUILD_FROZENSET].func(
        PyThreadState_GET(), set);
}
#endif

#ifdef INTRINSIC_ADD_CONDITIONAL_ANNOTATION
/* the record of an annotation module code reaches, through CPython's own
   intrinsic */
static PyObject *
cimpl_add_conditional_annotation(PyObject *annotations, PyObject *index)
{
    return _PyIntrinsics_BinaryFunctions[INTRINSIC_ADD_CONDITIONAL_ANNOTATION]
        .func(PyThreadState_GET(), annotations, index);
}
#endif

#if LE_HAS_OPCODE_CALL_INTRINSIC_1
/* intrinsics.c:stopiteration_error, for a fused generator's code, the
   only generator code compiled (mergepoints.c:_build_merge_points):
   StopIteration leaving it becomes RuntimeError */
static PyObject *
cimpl_stopiteration_error(PyObject *exc, const char *msg,
                          const char *async_msg)
{
    PyObject *error;
    if (async_msg != NULL &&
        PyErr_GivenExceptionMatches(exc, PyExc_StopAsyncIteration))
        msg = async_msg;
    else if (!PyErr_GivenExceptionMatches(exc, PyExc_StopIteration)) {
        Py_INCREF(exc);
        return exc;
    }
    error = PyObject_CallFunction(PyExc_RuntimeError, "s", msg);
    if (error == NULL)
        return NULL;
    Py_INCREF(exc);
    PyException_SetCause(error, exc);
    Py_INCREF(exc);
    PyException_SetContext(error, exc);
    return error;
}
#endif

#if LE_HAS_INTERPRETER_FRAME
/* The cell in slot k of the frame ceval made for 'co' (eval_hook.c:
   LeCode_Run), which the compiled code borrows, goes as the frame's end
   would drop it (le_frame_finish): there unless a frame object outlives
   the frame and keeps its words. */
static void
cimpl_frame_cell_drop(PyCodeObject *co, long k, PyObject *cell)
{
    le_frame_t *f = le_frame_current(PyThreadState_GET());
    if (f == NULL || le_frame_code(f) != co || LE_FRAME_WORD(f, k) != cell ||
        f->owner != FRAME_OWNED_BY_THREAD ||
        (f->frame_obj != NULL && Py_REFCNT(f->frame_obj) > 1))
        return;
    Py_DECREF(le_frame_word_take(f, (int)k));
}

/* whether *pp, a slot of the frame's words, holds a cell the frame
   holds, borrowed by the compiled code */
static bool
frame_cell_at(PsycoObject *po, vinfo_t **pp)
{
    long k = pp - LOC_LOCALS_PLUS;
    return *pp != NULL && k < le_code_nlocalsplus(po->pr.co) &&
           le_code_local_is_cell(po->pr.co, (int)k) &&
           is_runtime((*pp)->source) && !has_rtref((*pp)->source);
}

/* whether releasing v runs code: it is not a constant or a borrowed
   run-time value */
static bool
released_at_run_time(vinfo_t *v)
{
    return v != NULL && !is_compiletime(v->source) &&
           (!is_runtime(v->source) || has_rtref(v->source));
}
#endif

static code_t *
exit_function(PsycoObject *po)
{
    vinfo_t **locals_plus;
    vinfo_t **pp;
    long i, n, last = -1;
    int context = 0;
    Source retsource;
    bool own_retsource = false;
    long mode = psyco_generator_mode(po); /* before the locals go */
    bool returning = PycException_Is(po, &EReturn);
    /* a generator's own body on its tiny stack ends: finished before its
       locals go, as CPython's frame is cleared after the generator says
       so, and its stack given back last (generators.h) */
    bool body = mode == GENEXPR_BODY;
    extra_assert(!po->pr.inline_depth);
    (void)last;

    /* a virtual exception's entries made while the frame holds its frame
       object */
    if (!returning && PycException_Occurred(po) && PycException_IsPython(po) &&
        !PycException_Is(po, &ERtPython) &&
        !entries_made(po, po->pr.val, po->pr.tb))
        return NULL;
    if (mode == GENEXPR_DIRECT && !direct_body_ended(po))
        return NULL;
    if (body) {
        vinfo_t *vtop;
        psyco_gen_finished_store(
            po, LE_GEN_FINISHED_STUB(le_gen_kind_of(po->pr.co)));
        vtop = psyco_gen_frame_base(po);
        if (!gen_body_ended(po, vtop)) {
            vinfo_decref(vtop, po);
            return NULL;
        }
        vinfo_decref(vtop, po);
    }
    /* a block read from another goes when its own last holder does, not
       its holder's */
    if (po->pr.instances && !PsycoCompact_OwnBorrowed(po, NULL))
        return NULL;
    /* clear the locals, first to last as frame_dealloc does (finalisers run
       in that order), then the stack; where FRAME_CLEARED_LAST_FIRST, the
       stack top down, then the locals last to first. On a return CPython
       has popped the frame first, and a generator's at its end, a raise
       as well. RELEASED(i) is the i-th to go. A raise pops the stack top
       down first, as ceval's unwinding does before the frame is cleared. */
    locals_plus = LOC_LOCALS_PLUS;
#define RELEASED(i)                                        \
    (LE_HAS_FRAME_CLEARED_LAST_FIRST                       \
         ? po->vlocals.items + po->vlocals.count - 1 - (i) \
         : locals_plus + (i))
    for (pp = locals_plus;
         (returning || body) && pp < po->vlocals.items + po->vlocals.count;
         pp++)
        if (*pp != NULL && !is_compiletime((*pp)->source)) {
            po->pr.return_tagged = 1;
            break;
        }
    if (returning && LOC_FRAME != NULL && !is_compiletime(LOC_FRAME->source))
        po->pr.return_tagged = 1;
    n = po->vlocals.items + po->vlocals.count - locals_plus;
    for (i = po->vlocals.count - 1; !returning && i >= po->pr.stack_base;
         i--) {
        vinfo_t *v = po->vlocals.items[i];
        po->vlocals.items[i] = NULL;
        vinfo_xdecref(v, po);
    }
#if LE_HAS_INTERPRETER_FRAME
    /* A cell the frame ceval made holds (a borrowed run-time value) would
       go when the frame ends, after the locals here: one that CPython
       releases before some of them goes in its place, once the return
       value, which may be a closure over it, is made. The frame keeps its
       cells while an exception leaves it, for the traceback. */
    if (PycException_Is(po, &EReturn)) {
        bool dropping = false;
        for (last = n - 1; last >= 0; last--)
            if (released_at_run_time(*RELEASED(last)))
                break;
        for (i = 0; i < last && !dropping; i++)
            dropping = frame_cell_at(po, RELEASED(i));
        if (dropping && !compute_vinfo(po->pr.val, po))
            return NULL;
    }
#endif
    for (i = 0; i < n; i++) {
        pp = RELEASED(i);
#if LE_HAS_INTERPRETER_FRAME
        if (i < last && frame_cell_at(po, pp) &&
            psyco_generic_call(po, cimpl_frame_cell_drop, CfNoReturnValue,
                               "llv", (long)po->pr.co,
                               (long)(pp - locals_plus), *pp) == NULL)
            return NULL;
#endif
        if (*pp != NULL) {
            /* gone from the frame before it is dropped, as a free that
               runs Python reads the frame (psyco_note_free) */
            vinfo_t *v = *pp;
            *pp = NULL;
            vinfo_decref(v, po);
        }
    }
    /* the frame object it held, last, as CPython's frame lets go of its
       object once cleared */
    if (LOC_FRAME != NULL) {
        vinfo_t *v = LOC_FRAME;
        LOC_FRAME = NULL;
        vinfo_decref(v, po);
    }

    /* a virtual instance a generator returns goes back compact, for a
       compiled caller to hold; a function's goes in its parts where its
       context can carry them (psyco_return_context) */
    if (PycException_Is(po, &EReturn) && body &&
        is_virtualtime(po->pr.val->source) &&
        PsycoInstance_ReturnCompact(po, po->pr.val) < 0)
        return NULL;
    if (PycException_Is(po, &EReturn)) {
        /* in its return context (returns.h): a virtual value is made only
           where something needs the object, and a constant's caller
           knows it */
        context = psyco_return_context(po, po->pr.val, &retsource, mode == 0);
        if (context < 0)
            return NULL;
        /* a shape's word in RAX, made here */
        own_retsource =
            retsource != SOURCE_DUMMY && retsource != po->pr.val->source;
    }
    else {
        /* what the frame wrote into the instances its caller shares with
           it goes compact through their words, as its error's context
           carries nothing */
        if (!PsycoInstance_WritesCompact(po, LOC_SHARED))
            return NULL;
        if (LOC_SHARED != NULL) {
            vinfo_t *holder = LOC_SHARED;
            LOC_SHARED = NULL;
            vinfo_decref(holder, po);
        }
        if (!compute_and_raise_exception(po))
            return NULL;
        /* PEP 479, as gen_send_ex: StopIteration leaving a fused generator
           or a direct-started coroutine becomes RuntimeError */
        if (mode != 0 && (!body || LE_HAS_GEN_SEND_CONVERTS_STOPITERATION) &&
            !psyco_generic_call(
                po, cimpl_generator_stop, CfNoReturnValue, "l",
                (long)(mode == GENEXPR_DIRECT ? LE_GEN_COROUTINE
                       : body                 ? le_gen_kind_of(po->pr.co)
                                              : LE_GEN_GENERATOR)))
            return NULL;
        clear_pseudo_exception(po);
        /* in its own context, which the caller's exception path takes:
           a generator's step's, its end */
        context = LE_RETURN_ERROR;
        retsource = SOURCE_DUMMY;
    }

    if (!own_retsource)
        return body ? psyco_gen_body_return(po, retsource, context)
                    : psyco_finish_return(po, retsource, context);
    {
        code_t *end = body ? psyco_gen_body_return(po, retsource, context)
                           : psyco_finish_return(po, retsource, context);
        sk_decref(CompileTime_Get(retsource));
        return end;
    }
#undef RELEASED
}

/***************************************************************/
/***   the main loop of the interpreter/compiler.            ***/

#if LE_CODESTATS
/* Code size per instruction (lejit._core._codestats()): for each
   (code object, instruction offset), [opcode, times compiled, bytes, the
   copies as (address, bytes, how the compiler
   was entered: codemanager.h LE_ENTER_*, the promotion site or -1, the
   index of that site's value or -1)]. The
   bytes are those emitted from the start of one instruction to the start of
   the next, so an instruction's error paths and the end of a block count
   with it; replays and code written into other buffers in between
   (respawn and promotion stubs) don't. */
DEFINEVAR PyObject *psyco_codestats = NULL;
DEFINEVAR long psyco_codestats_lost = 0; /* bytes in a jump to a new buffer */

/* The counters run while compiling, where the compiler and the metas read
   the thread's error indicator (a compile-time call that failed): they
   leave it as they found it, and a counter that fails is lost. */
static void
codestats_flush(PsycoObject *po)
{
    if (po->cs_mark != NULL) {
        long n = (char *)po->code - (char *)po->cs_mark;
        PyObject *et, *ev, *etb, *key, *e;
        PyErr_Fetch(&et, &ev, &etb);
        key = Py_BuildValue("(Oi)", po->cs_co, po->cs_instr);
        e = key ? PyDict_GetItem(psyco_codestats, key) : NULL;
        Py_XDECREF(key);
        if (e != NULL && n >= 0 && n < 65536) {
            PyObject *b =
                PyLong_FromLong(PyLong_AsLong(PyList_GET_ITEM(e, 2)) + n);
            PyObject *copy = Py_BuildValue(
                "(kNiii)", (unsigned long)po->cs_mark,
                PyBytes_FromStringAndSize((char *)po->cs_mark, n),
                psyco_stat_compile_kind, psyco_cs_promo_cur, cs_promo_vidx);
            if (b != NULL)
                PyList_SetItem(e, 2, b);
            if (copy != NULL) {
                PyList_Append(PyList_GET_ITEM(e, 3),
                              copy); /* (address, bytes) */
                Py_DECREF(copy);
            }
            else
                psyco_codestats_lost++;
        }
        else
            psyco_codestats_lost++;
        PyErr_Clear();
        PyErr_Restore(et, ev, etb);
        po->cs_mark = NULL;
    }
}

/* the PsycoObject the innermost main loop compiles: every way out of the
   loop frees it (psyco_finish_return, psyco_compile...), so its last
   instruction is flushed as it is freed, not read after */
static PsycoObject *cs_owner = NULL;

DEFINEFN void
psyco_codestats_delete(PsycoObject *po)
{
    if (po == cs_owner) {
        codestats_flush(po);
        cs_owner = NULL;
    }
}

static void
codestats_begin(PsycoObject *po, int instr, int opcode)
{
    PyObject *key, *e, *et, *ev, *etb;
    codestats_flush(po);
    if (is_respawning(po))
        return;
    PyErr_Fetch(&et, &ev, &etb);
    if (psyco_codestats == NULL && (psyco_codestats = PyDict_New()) == NULL)
        OUT_OF_MEMORY();
    key = Py_BuildValue("(Oi)", po->pr.co, instr);
    if (key == NULL)
        OUT_OF_MEMORY();
    e = PyDict_GetItem(psyco_codestats, key);
    if (e == NULL) {
        e = Py_BuildValue("[iii[]]", opcode, 0, 0);
        if (e == NULL || PyDict_SetItem(psyco_codestats, key, e) < 0)
            OUT_OF_MEMORY();
        Py_DECREF(e);
    }
    Py_DECREF(key);
    PyList_SetItem(e, 1,
                   PyLong_FromLong(PyLong_AsLong(PyList_GET_ITEM(e, 1)) + 1));
    PyErr_Clear();
    PyErr_Restore(et, ev, etb);
    po->cs_mark = po->code;
    po->cs_co = po->pr.co;
    po->cs_instr = instr;
}
#endif

/* The eval_breaker test after a call, once its
   result is pushed: only if the call emitted a C call that isn't known to
   be brief and non-blocking (po->blocking_call, set by psyco_generic_call
   unless psyfunc.c:psyco_cannot_block accepts the function). A call that
   was inlined, folded, made virtual or made directly into compiled code
   emits none: that code tests at its own loop heads and after its own
   calls, and a direct call before it (psyfunc.c:psyco_call_pyfunc). The test
   is part of the CALL_*, not of the next instruction: a merge point there is
   matched before the next instruction is compiled, and code compiled after a
   call that needed no test would then serve one that did. None when the next
   instruction tests anyway (a loop head), or is one ceval skips, after which
   mergepoints.c marks a test that is always made. False with an exception set.
 */
static bool
breaker_after_call(PsycoObject *po, int next_instr)
{
    le_code_t c;
    if (!po->blocking_call)
        return true;
    c = le_code(po->pr.co);
    if (next_instr >= c.size || BREAKER_SKIPS(le_op(c, next_instr)) ||
        psyco_breaker_check_at(po->pr.merge_points, next_instr))
        return true;
    return psyco_check_eval_breaker(po, next_instr);
}

/* A subscript by a slice whose bounds are all constants is a constant
   slice object where the compiler folds them; for a container whose
   slicing compiled code does itself, the subscript becomes a virtual slice
   of those constants, as BINARY_SLICE and STORE_SLICE make it, which is the
   constant again wherever it is forced. 'sub' is borrowed; returns a new
   reference. */
static vinfo_t *
unfolded_slice(vinfo_t *container, vinfo_t *sub)
{
    PyTypeObject *tp = Psyco_KnownType(container);
    if (!is_compiletime(sub->source) ||
        Py_TYPE((PyObject *)CompileTime_Get(sub->source)->value) !=
            &PySlice_Type ||
        (tp != &PyList_Type && tp != &PyTuple_Type && tp != &PyUnicode_Type &&
         tp != &PyBytes_Type)) {
        vinfo_incref(sub);
        return sub;
    }
    return PsycoSlice_FromConstant(
        (PyObject *)CompileTime_Get(sub->source)->value);
}

/* The STORE_SUBSCR fused with the get at byte offset 'i', or -1, as LeJIT
   instructions (bytecode.h). The forms, d and k local variables, x and y
   loads (bytecode.h:LE_OPF_LOAD):
     d[k] = d.get(k[, x]) OP y   LOAD_FAST d, LOAD_METHOD get, LOAD_FAST k,
                                 [LOAD x,] [PRECALL,]
                                 CALL_METHOD or CALL (i), LOAD y, OP,
                                 LOAD_FAST d, LOAD_FAST k, STORE_SUBSCR
     d[k] = d[k] OP y            LOAD_FAST d, LOAD_FAST k, BINARY_SUBSCR (i),
                                 LOAD y, OP, LOAD_FAST d, LOAD_FAST k,
                                 STORE_SUBSCR
     d[k] OP= y                  DUP_TOP_TWO (or COPY 2, COPY 2),
                                 BINARY_SUBSCR (i), LOAD y, OP, ROT_THREE (or
                                 SWAP 3, SWAP 2), STORE_SUBSCR
   with no merge point from the instruction after the first to the store,
   so the store is reached only through the get. Only loads stand between
   the two besides OP, so d and k are the get's objects. A LOAD_FAST d,
   LOAD_FAST k pair may be one LOAD_FAST_LOAD_FAST.
   '*dlocal' is set to d's local for the get form. */
static int
fused_store(PsycoObject *po, int i, int *dlocal)
{
    PyCodeObject *co = po->pr.co;
    le_code_t c = le_code(co);
    le_instr_t get, load, op, in;
    int first, s, p = i;
    mergepoint_t *mp;
#define FUSION_LOAD(in) (le_op_flags((in).op) & LE_OPF_LOAD)
    get = le_next(c, &p);
    load = le_next(c, &p);
    op = le_next(c, &p);
    if (!FUSION_LOAD(load) || !(le_op_flags(op.op) & LE_OPF_OPERATOR))
        return -1;
    p = i;
    in = le_prev(c, &p);
    if (get.op == BINARY_SUBSCR &&
        (in.op == DUP_TOP_TWO || (in.op == COPY && in.arg == 2))) {
        if (in.op == COPY) {
            in = le_prev(c, &p);
            if (in.op != COPY || in.arg != 2)
                return -1;
        }
        p = op.next;
        in = le_next(c, &p);
        if (in.op == SWAP && in.arg == 3) {
            in = le_next(c, &p);
            if (in.op != SWAP || in.arg != 2)
                return -1;
        }
        else if (in.op != ROT_THREE)
            return -1;
        s = p;
        if (le_next(c, &p).op != STORE_SUBSCR)
            return -1;
        first = i;
    }
    else {
        le_instr_t kload, dload, method;
        if (get.op == BINARY_SUBSCR && in.op == LOAD_FAST_LOAD_FAST) {
            first = p;
            dload = kload = in;
            dload.op = kload.op = LOAD_FAST;
            dload.arg = in.arg >> 4;
            kload.arg = in.arg & 15;
            goto loaded;
        }
        if (get.op == BINARY_SUBSCR)
            kload = in;
        else if ((get.op == CALL_METHOD || get.op == CALL) &&
                 (get.arg == 1 || get.arg == 2)) {
            if (in.op == PRECALL)
                in = le_prev(c, &p);
            if (get.arg == 2) {
                if (!FUSION_LOAD(in))
                    return -1;
                in = le_prev(c, &p);
            }
            kload = in;
            method = le_prev(c, &p);
            if (method.op != LOAD_METHOD ||
                PyUnicode_CompareWithASCIIString(
                    PyTuple_GET_ITEM(co->co_names, method.arg), "get") != 0)
                return -1;
        }
        else
            return -1;
        first = p;
        dload = le_prev(c, &p);
    loaded:
        if (dload.op != LOAD_FAST || kload.op != LOAD_FAST)
            return -1;
        p = op.next;
        in = le_next(c, &p);
        if (in.op == LOAD_FAST_LOAD_FAST) {
            if (in.arg >> 4 != dload.arg || (in.arg & 15) != kload.arg)
                return -1;
        }
        else {
            if (in.op != LOAD_FAST || in.arg != dload.arg)
                return -1;
            in = le_next(c, &p);
            if (in.op != LOAD_FAST || in.arg != kload.arg)
                return -1;
        }
        s = p;
        if (le_next(c, &p).op != STORE_SUBSCR)
            return -1;
        if (dlocal != NULL)
            *dlocal = dload.arg;
    }
#undef FUSION_LOAD
    mp = psyco_next_merge_point(po->pr.merge_points, first);
    if (mp->bytecode_position >= 0 && mp->bytecode_position <= s)
        return -1;
    return s;
}

/* The get then store of one str key in one dict (pdictobject.c's probe):
   the get records the slot it finds and the store reuses it if the dict
   is unchanged (its keys and version tag, or where dicts have none, the
   key the entry holds), checked at run time, else
   probes again. Called for BINARY_SUBSCR, CALL_METHOD, CALL and
   STORE_SUBSCR, before their caches; 1 when done, 0 for the translated
   case, -1 on an error. A get of the forms above that is not this probe
   clears the record, so that the store never meets an older one. */
static int
dict_str_fusion(PsycoObject *po, int next_instr)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int i = po->pr.next_instr, p, j, dlocal = -1;
    le_code_t c = le_code(po->pr.co);
    le_instr_t in = le_instr(c, i);
    int op = in.op, argc = in.arg;
    vinfo_t *d, *k, *res;
    if (!PsycoDict_TableFusing(po, NULL, 0))
        return -1;
    if (op == STORE_SUBSCR) {
        /* the get, four or five instructions back */
        for (p = i, j = 0; j < 4; j++)
            if (le_prev(c, &p).op < 0)
                return 0;
        if (fused_store(po, p, NULL) != i &&
            (le_prev(c, &p).op < 0 || fused_store(po, p, NULL) != i))
            return 0;
        d = NTOP(2);
        k = NTOP(1);
        if (!PsycoDict_TableFusing(po, d, 2))
            return -1;
        if (!PsycoDict_StrKey(d, k))
            return 0;
        if (!PsycoDict_StrSetItem(po, d, k, NTOP(3), true))
            return -1;
        for (j = 3; j--;) POP_DECREF();
        return 1;
    }
    if (fused_store(po, i, &dlocal) < 0)
        return 0;
    if (op == BINARY_SUBSCR) {
        d = NTOP(2);
        k = NTOP(1);
        if (Psyco_NeedType(po, d) == NULL)
            return -1;
    }
    else {
        d = GETLOCAL(dlocal);
        k = NTOP(argc);
    }
    if (!PsycoDict_TableFusing(po, d, 1))
        return -1;
    if (!PsycoDict_StrKey(d, k))
        return PsycoDict_StrForget(po) ? 0 : -1;
    if (op == BINARY_SUBSCR) {
        res = PsycoDict_StrGetItem(po, d, k, true);
        if (res == NULL)
            return -1;
        POP_DECREF();
        POP_DECREF();
        PUSH(res);
        return 1;
    }
    po->pr.call_site = i + 1;
    res = PsycoDict_StrGet(po, d, k, argc == 2 ? NTOP(1) : NULL);
    end_call_site(po);
    if (res == NULL)
        return -1;
    for (j = argc + 2; j--;) /* args, the method and the NULL */
        POP_DECREF();
    PUSH(res);
    return breaker_after_call(po, next_instr) ? 1 : -1;
}

DEFINEFN bool
is_pseudo_exception_tuple(vinfo_t *v)
{
    vinfo_t *e;
    if (v == NULL || !is_virtualtime(v->source) ||
        Psyco_KnownType(v) != &PyTuple_Type || PsycoTuple_Load(v) != 3)
        return false;
    e = PsycoTuple_GET_ITEM(v, 0);
    return e != NULL && is_virtualtime(e->source) &&
           (VirtualTime_Get(e->source) == &EReturn ||
            VirtualTime_Get(e->source) == &EBreak ||
            VirtualTime_Get(e->source) == &EContinue);
}

/* After an instruction that made a call that may run Python code: if that
   started tracing or profiling, the frame goes on interpreted from the
   next instruction, as a frame ceval was running would get its events
   from there. The rare path, compiled when first taken,
   copies the frame's state into a frame object for ceval
   (frames.c:psyco_resume_run), then ends this frame with ceval's result:
   ceval has run its handlers and recorded its traceback entry, so the
   blocks are dropped and '*unwound' is set. Not inside a
   fused generator, nor while a finally block entered by a
   pseudo-exception holds its 3-tuple. 1 to go on, 0 with a
   pseudo-exception set. */
static int
resume_in_ceval(PsycoObject *po, int next_instr, int *unwound);

/* An item stored or deleted by a call may be a frame-locals proxy's,
   which writes the locals of a frame (frames.c:expose): not where the
   container's type is known and isn't the proxy's */
static inline char
may_write_locals_proxy(vinfo_t *container)
{
#ifdef PyFrameLocalsProxy_Check
    PyTypeObject *tp = Psyco_KnownType(container);
    return tp == NULL || PyType_IsSubtype(tp, &PyFrameLocalsProxy_Type);
#else
    (void)container;
    return 0;
#endif
}

static bool
frame_hands_off(PsycoObject *po, int at);
static bool
handoff_values_built(PsycoObject *po);
static bool
value_goes_interpreted(vinfo_t *v);

/* whether ceval can take the frame being compiled over from its call's
   record, or a replay from it, at an instruction boundary: every level,
   and the values on their stacks, which a generator compiled into a
   loop or a coroutine's body run as a call (GENEXPR_DIRECT) is not */
static bool
frame_by_record(PsycoObject *po)
{
    int k, i;
    for (k = 0; k <= po->pr.inline_depth; k++) {
        vinfo_t **vl = psyco_level_vlocals(po, k);
        int n = psyco_level_vlocals_count(po, k);
        if (!psyco_level_resumable(po, k))
            return false;
        for (i = INDEX_LOC_LOCALS_PLUS; i < n; i++)
            if (vl[i] != NULL && !value_goes_interpreted(vl[i]))
                return false;
    }
    return true;
}

static int
resume_if_tracing(PsycoObject *po, int next_instr, int *unwound)
{
    int on;
    /* a tool turned on, or a locals write, hands the frame to ceval from
       the call it waits in (frames.c:handoff_add), which every call that
       can run Python can do, at the instruction boundary its record or a
       replay from it reaches: only a frame that can't be handed over so
       tests */
    if (!psyco_can_go_interpreted(po) || frame_by_record(po))
        return 1;
    on = psyco_tracing_on(po);
    if (on <= 0)
        return on == 0;
#ifdef PyFrameLocalsProxy_Check
    {
        /* the test above is also on while any frame's locals are
           exposed: this frame goes on interpreted if they are its own */
        condition_code_t cc;
        vinfo_t *v = psyco_generic_call(
            po, psyco_frame_goes_interpreted,
            CfReturnTypeInt | CfNoBlock | CfNoPython | CfWalks, "l",
            (long)po->pr.co);
        if (v == NULL)
            return 0;
        cc = integer_non_null(po, v);
        vinfo_decref(v, po);
        if (cc == CC_ERROR)
            return 0;
        if (!runtime_condition_f(po, cc))
            return 1;
    }
#endif
    return resume_in_ceval(po, next_instr, unwound);
}

/* A body resumed in the error context 'k' (generators.h) at a yield from's
   or await's yield, of the inner 'iter' (GS 24): the exception set thrown
   into the inner as le_gen_throw_inner does it. What the inner yields is
   pushed, for the same yield to yield again (2 returned); what it returns
   is the yield from's value, pushed where the body has no handler that
   takes it from StopIteration, the loop's end next at 'end_at' (1); an
   exception is raised where the body resumes, a word pushed for the
   value (0). The iterator is popped where the value replaces it
   ('pops_iter'). -1 on an error. */
static int
yield_from_thrown(PsycoObject *po, int k, vinfo_t *iter, int end_at,
                  bool pops_iter, int *jump)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_array_t *array = array_new(1);
    vinfo_t *x = psyco_generic_call(po, le_gen_throw_inner, CfReturnTypeInt,
                                    "vlA", iter, (long)k, array);
    condition_code_t cc;
    vinfo_t *v;
    if (x == NULL) {
        array_release(array);
        return -1;
    }
    v = array->items[0];
    array_release(array);
    cc = integer_cmp_i(po, x, 0, Py_GT);
    if (cc != CC_ERROR && runtime_condition_f(po, cc)) {
        vinfo_decref(x, po);
        PUSH(v);
        return 2;
    }
#if !LE_HAS_OPCODE_CLEANUP_THROW
    cc = cc == CC_ERROR ? cc : integer_cmp_i(po, x, 0, Py_EQ);
    if (cc != CC_ERROR && runtime_condition_f(po, cc)) {
        vinfo_decref(x, po);
        if (pops_iter)
            POP_DECREF();
        PUSH(v);
        *jump = end_at;
        return 1;
    }
#else
    (void)end_at;
    (void)pops_iter;
#endif
    vinfo_decref(x, po);
    /* raised: the word holds NULL, nothing owned */
    v->source = remove_rtref(v->source);
    vinfo_decref(v, po);
    if (cc == CC_ERROR)
        return -1;
    po->pr.thrown = 1;
    PUSH(psyco_vi_None());
    return 0;
}

/* Before a body pauses: an async generator's __anext__() its stack holds
   still virtual (psyfunc.c:psyco_get_anext), which the await pausing
   there awaits, made real, as cr_await and ag_await show it. False on an
   error. */
static bool
anext_made_real(PsycoObject *po)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int i;
    for (i = 0; i < STACK_LEVEL(); i++)
        if (stack_a[i] != NULL && psyco_anext_check(stack_a[i]) &&
            !compute_vinfo(stack_a[i], po))
            return false;
    return true;
}

static long
handled_level(PsycoObject *po, int at);

#if LE_HAS_EXCEPTION_TABLE
/* whether 'h' is an async for's END_ASYNC_FOR and the exception it is
   given a StopAsyncIteration not yet made, such as the await of an async
   generator's __anext__() raises where it ended (psyfunc.c:agen_resumed):
   one that ends the loop */
static bool
async_for_ended(PsycoObject *po, le_handler_t *h)
{
    vinfo_t *exc = po->pr.exc;
    return !h->lasti && is_compiletime(exc->source) &&
           CompileTime_Get(exc->source)->value ==
               (long)PyExc_StopAsyncIteration &&
           le_instr(le_code(po->pr.co), h->handler).op == END_ASYNC_FOR;
}
#endif

/* A pause at 'at' inside an exception handler (generators.h:
   le_gen_exc_take): before it, the exception handled moved to the
   generator, the resumer's own back from the stack item the outermost
   handler saved it in, None there; after it ('back'), the two swapped
   back. False on an error. */
static bool
pause_exc_swap(PsycoObject *po, int at, bool back)
{
#if LE_HAS_EXC_INFO_VALUE_ONLY
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    long level = handled_level(po, at);
    vinfo_t *base, *x;
    if (level < 0)
        return true;
    base = psyco_gen_frame_base(po);
    if (back)
        x = psyco_generic_call(po, le_gen_exc_give,
                               CfCommonNewRefPyObject | CfNoPython | CfWalks,
                               "v", base);
    else
        x = psyco_generic_call(po, le_gen_exc_take,
                               CfReturnTypeInt | CfPyErrIfNeg, "vv", base,
                               stack_a[level]);
    vinfo_decref(base, po);
    if (x == NULL)
        return false;
    if (!back) {
        vinfo_decref(x, po);
        x = psyco_vi_None();
    }
    vinfo_decref(stack_a[level], po);
    stack_a[level] = x;
#else
    /* no body pauses in a handler compiled (mergepoints.c:body_compilable,
       psyco_handler_awaits) */
    (void)po;
    (void)at;
    (void)back;
#endif
    return true;
}

/* every level's locals and stack that the record of the call that hands
   the frame over couldn't give built, for ceval to take over; the others
   are built from the record there; false on an error */
static bool
handoff_values_built(PsycoObject *po)
{
    int k, i;
    for (k = 0; k <= po->pr.inline_depth; k++) {
        vinfo_t **vl = psyco_level_vlocals(po, k);
        int n = psyco_level_vlocals_count(po, k);
        for (i = INDEX_LOC_LOCALS_PLUS; i < n; i++)
            if (vl[i] != NULL && is_virtualtime(vl[i]->source) &&
                value_goes_interpreted(vl[i]) && !psyco_record_gives(vl[i]) &&
                !compute_vinfo(vl[i], po))
                return false;
    }
    return true;
}

/* a frame goes on in ceval at 'at' (frames.c:le_hand_off_caller), as
   an eval_breaker test's call does (psyfunc.c:psyco_check_eval_breaker),
   a generator's body in its generator; false on an error */
static bool
frame_hands_off(PsycoObject *po, int at)
{
    bool ok;
    po->pr.breaker_at = at + 1;
    ok = psyco_generic_call(po, le_hand_off_caller, CfCommonIntZeroOk, "") !=
         NULL;
    po->pr.breaker_at = 0;
    return ok;
}

#if LE_HAS_OPCODE_YIELD_FROM
/* A YIELD_FROM at 'at' about to yield what its inner yielded, in a
   generator's body or a coroutine's body run as a call: ceval's events
   for the yield, where a tool was turned on while the inner ran
   (cimpl_trace_yield); false on an error */
static bool
yield_from_traced(PsycoObject *po, int at)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *ok;
    int on = psyco_tracing_on(po);
    if (on <= 0)
        return on == 0;
    ok = psyco_generic_call(po, cimpl_trace_yield,
                            CfReturnTypeInt | CfPyErrIfNeg, "lvlvl",
                            (long)po->pr.co, LOC_GLOBALS, (long)at, TOP(),
                            (long)(psyco_generator_mode(po) == GENEXPR_BODY));
    if (ok == NULL)
        return false;
    vinfo_decref(ok, po);
    return true;
}
#endif

/* Around a body's pause: the frame's instances stay compact across it,
   as across a call (psyfunc.c:gen_send), a read of the paused body's
   frame finding them through the yield's record; after the resume
   ('resumed', which may have run Python), each is checked for having
   been made real (pobject.c:PsycoInstance_AfterCall). False on an
   error. */
static bool
pause_blocks(PsycoObject *po, bool resumed)
{
    if (resumed)
        return PsycoInstance_AfterPause(po);
    return PsycoInstance_MakeCompact(po, &po->vlocals) >= 0 &&
           PsycoCompact_OwnBorrowed(po, NULL);
}

/* A yield from a generator's body on its tiny stack (generators.h): the
   value on top returned to the resumer, the resumer owning it, and, when
   a resume calls the code after it, what was sent in its place, or the
   exception thrown in, raised at the next instruction, the YIELD_VALUE
   being before 'next_instr'. A yield from's or await's yield thrown into
   throws into its inner (yield_from_thrown), yielding again what that
   yields; 1 with the instruction to go on at in '*jump' where the inner
   returned. -1 on an error, else 0. */
static int
yield_body(PsycoObject *po, int next_instr, int *jump)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *sent;
    int r;
    bool at_await = false, await_pause;
#if LE_HAS_OPCODE_SEND
    /* a yield from's or await's pause is the yield of its SEND's loop,
       which RESUME after it says; an async generator's is an await's (it
       has no yield from) */
    {
        le_instr_t in = le_instr(le_code(po->pr.co), next_instr);
        at_await = in.op == RESUME && (in.arg & 3) >= 2;
    }
#endif
    await_pause = at_await && (po->pr.co->co_flags & CO_ASYNC_GENERATOR);
    if (at_await && !anext_made_real(po))
        return -1;
    do {
        if (!po->pr.resume_only &&
            (!pause_exc_swap(po, next_instr - LE_UNIT, false) ||
             !pause_blocks(po, false)))
            return -1;
        r = psyco_gen_yield(po, TOP(), &sent, await_pause);
        po->pr.resume_only = 0;
        if (r < 0)
            return -1;
        if (!pause_blocks(po, true) ||
            !pause_exc_swap(po, next_instr - LE_UNIT, true)) {
            if (r == 1)
                vinfo_decref(sent, po);
            return -1;
        }
        po->pr.from_yield = 1;
        POP_DECREF();
        if (r >= 2) {
#if LE_HAS_OPCODE_SEND
            le_code_t c = le_code(po->pr.co);
            le_instr_t in = le_instr(c, next_instr);
            if (in.op == RESUME && (in.arg & 3) >= 2) {
                /* the RESUME's jump back goes to the loop's SEND */
                int send_at = le_instr(c, in.next).target;
                r = yield_from_thrown(
                    po, r == 3 ? LE_GEN_THROW_IN : LE_RETURN_ERROR,
                    NTOP(LE_HAS_GET_ITER_INDEX ? 2 : 1),
                    le_instr(c, send_at).target, true, jump);
                if (r == 2)
                    continue;
                return r;
            }
#endif
            /* raised where it resumes, as ceval's throw raises it: a word
               there for the value, which the unwinding drops */
            po->pr.thrown = 1;
            sent = psyco_vi_None();
        }
        PUSH(sent);
        return 0;
    } while (1);
}

DEFINEFN
long
psyco_generator_mode(PsycoObject *po)
{
    PyCodeObject *co = po->pr.co;
    if (!(co->co_flags & LE_BODY_FLAGS))
        return 0;
    return CompileTime_Get(po->vlocals.items[GENEXPR_SLOT_MODE(co)]->source)
        ->value;
}

/* whether ceval can be given 'v', which compiled code holds: not a
   pseudo exception, nor an iterator or a generator compiled into its loop
   that only compiled code can go on with, nor a virtual value holding one
   (to 'depth' levels in, as far as any is looked for) */
static bool
value_parts_go_interpreted(vinfo_t *v, int depth)
{
    int i;
    if (is_pseudo_exception_tuple(v) ||
        (PsycoInlineGen_Check(v) && PsycoInlineGen_Place(v) < 0))
        return false;
    if (!is_virtualtime(v->source) || depth == 0)
        return true;
    for (i = 0; i < v->array->count; i++)
        if (v->array->items[i] != NULL &&
            !value_parts_go_interpreted(v->array->items[i], depth - 1))
            return false;
    return true;
}

static bool
value_goes_interpreted(vinfo_t *v)
{
    return value_parts_go_interpreted(v, 8);
}

DEFINEFN
bool
psyco_can_go_interpreted(PsycoObject *po)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int i, nstack = STACK_LEVEL();
    long mode = psyco_generator_mode(po);
    if ((po->pr.co->co_flags & LE_BODY_FLAGS) && mode != GENEXPR_DIRECT)
        return false;
    /* nor with a generator compiled into its loop that has ended, still on
       the stack until the loop's end pops it: one paused at a yield is made
       real as CPython's generator paused there
       (psyfunc.c:psyco_gen_inline_compute) */
    for (i = 0; i < nstack; i++)
        if (!value_goes_interpreted(stack_a[i]))
            return false;
    return true;
}

/* What ceval needs to go on with the frame (frames.c:psyco_resume_begin):
   its locals, the first 'nstack' items of the stack and its blocks. NULL
   with an exception. */
static vinfo_t *
resume_state(PsycoObject *po, int nstack, long frame)
{
    PyCodeObject *co = po->pr.co;
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int nlocals = le_code_nlocalsplus(co);
    /* an inlined frame's own blocks are those above its callers' (an
       inlined generator can't go on in ceval, psyco_can_go_interpreted):
       the callers go on compiled once the call returns */
    int base =
        po->pr.inline_depth ? po->pr.block_bases[po->pr.inline_depth - 1] : 0;
    int nblocks = po->pr.iblock - base;
    int i;
    vinfo_t *st;
    defield_t values = FMUT(DEF_ARRAY(PyObject *, psyco_resume_values_offset));

    st = psyco_generic_call(
        po, psyco_resume_begin, CfReturnTypePtr | CfPyErrIfNull, "lvvll", co,
        LOC_GLOBALS, LOC_BUILTINS, (long)(nlocals + nstack), frame);
    if (st == NULL)
        return 0;
    /* each value is written where ceval will find it, borrowed; the call
       after the last takes their references */
    for (i = 0; i < nlocals + nstack; i++) {
        vinfo_t *v = i < nlocals ? LOC_LOCALS_PLUS[i] : stack_a[i - nlocals];
        vinfo_t *vi = vinfo_new(CompileTime_New(i));
        bool ok;
        /* a word the frame still holds is given as it is */
        v = v == NULL ? vinfo_new(CompileTime_New(0)) : frame_word_peek(po, v);
        ok = v != NULL && psyco_put_field_array(po, st, values, vi, v);
        vinfo_xdecref(v, po);
        vinfo_decref(vi, po);
        if (!ok) {
            vinfo_decref(st, po);
            return NULL;
        }
    }
    if (psyco_generic_call(po, psyco_resume_values, CfNoReturnValue, "vl", st,
                           (long)(nlocals + nstack)) == NULL) {
        vinfo_decref(st, po);
        return NULL;
    }
#if LE_HAS_EXCEPTION_TABLE
    (void)nblocks; /* ceval has no block stack */
    (void)base;
#else
    for (i = 0; i < nblocks; i++) {
        le_block_t *b = &po->pr.blockstack[base + i];
        if (psyco_generic_call(po, psyco_resume_block, CfNoReturnValue, "vlll",
                               st, (long)b->b_type, (long)b->b_handler,
                               (long)b->b_level) == NULL) {
            vinfo_decref(st, po);
            return NULL;
        }
    }
#endif
    return st;
}

/* where the outermost handler running at 'at', in a generator's or
   coroutine's body, saved the exception handled before it, as a stack
   position: its EXCEPT_HANDLER block's level, or PUSH_EXC_INFO's place; -1
   if no handler runs there (frames.c:coro_exc_take, pause_exc_swap) */
static long
handled_level(PsycoObject *po, int at)
{
#if LE_HAS_EXCEPTION_TABLE
    return psyco_handled_saved(po->pr.co, at);
#else
    int i, nblocks = po->pr.inline_depth ? 0 : po->pr.iblock;
    (void)at;
    for (i = 0; i < nblocks; i++)
        if (po->pr.blockstack[i].b_type == EXCEPT_HANDLER)
            return po->pr.blockstack[i].b_level;
    return -1;
#endif
}

/* The rare path itself: ceval runs the frame from 'next_instr' and this
   frame ends with its result. 0, with EReturn or an exception set. */
static int
resume_in_ceval(PsycoObject *po, int next_instr, int *unwound)
{
    PyCodeObject *co = po->pr.co;
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int nstack = STACK_LEVEL();
    vinfo_t *st, *result;

    /* ceval goes on with the thread's handled exception */
    if (!PsycoException_MakeHandled(po))
        return 0;
    st = resume_state(po, nstack,
                      psyco_generator_mode(po) == GENEXPR_DIRECT
                          ? RESUME_FRAME_OBJECT
                          : RESUME_THREAD_FRAME);
    if (st == NULL)
        return 0;
#if LE_HAS_OPCODE_CALL
    /* ceval keeps KW_NAMES's names outside the frame, for the CALL after
       it: a CALL that has them is run from its KW_NAMES */
    if (le_instr(le_code(co), next_instr).op == CALL) {
        int kw = call_kwnames_start(le_code(co), next_instr);
        if (kw >= 0)
            next_instr = kw;
    }
#endif
    /* a coroutine's body started by its await goes on as its coroutine */
    po->call_in_ceval = 1;
    if (psyco_generator_mode(po) == GENEXPR_DIRECT)
        result = psyco_generic_call(
            po, psyco_resume_run_coro, CfCommonNewRefPyObject, "vlllv", st,
            (long)(next_instr - sizeof(_Py_CODEUNIT)), (long)nstack,
            handled_level(po, next_instr),
            po->vlocals.items[GENEXPR_SLOT_ACC(co)]);
    else
        result = psyco_generic_call(
            po, psyco_resume_run, CfCommonNewRefPyObject, "vll", st,
            (long)(next_instr - sizeof(_Py_CODEUNIT)), (long)nstack);
    po->call_in_ceval = 0;
    vinfo_decref(st, po);
    if (result == NULL && !PycException_Is(po, &ERtPython))
        return 0;
    while (STACK_LEVEL() > 0) POP_DECREF();
    po->pr.iblock =
        po->pr.inline_depth ? po->pr.block_bases[po->pr.inline_depth - 1] : 0;
    *unwound = 1;
    if (result != NULL)
        PycException_Raise(po, vinfo_new(VirtualTime_New(&EReturn)), result);
    return 0;
}

#if LE_HAS_OPCODE_BUILD_TUPLE_UNPACK || \
    LE_HAS_OPCODE_BUILD_TUPLE_UNPACK_WITH_CALL
/* BUILD_TUPLE_UNPACK of the top n items where they are all tuples with
   known items: 1 when the tuple of their items has replaced them, 0 when
   they are not, -1 on error */
static int
unpack_known_tuples(PsycoObject *po, int n)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *tuple, **items;
    int i, j, k, count = 0, m = 0;
    for (i = n; i > 0; i--) {
        k = PsycoTuple_Load(NTOP(i));
        if (k < 0)
            return 0;
        count += k;
    }
    items = (vinfo_t **)PyMem_Malloc((count + 1) * sizeof(*items));
    if (items == NULL) {
        Py_INCREF(Py_None); /* MemoryError(), as PyErr_NoMemory */
        PycException_SetObject(po, PyExc_MemoryError, Py_None);
        return -1;
    }
    for (i = n; i > 0; i--) {
        k = PsycoTuple_Load(NTOP(i));
        for (j = 0; j < k; j++) items[m++] = PsycoTuple_GET_ITEM(NTOP(i), j);
    }
    tuple = PsycoTuple_New(count, items);
    PyMem_Free(items);
    POP_DECREF_N(n);
    PUSH(tuple);
    return 1;
}
#endif

/* the tuple of n items, then the items of the exact tuple 'tail' */
static PyObject *
cimpl_tuple_after(PyObject **items, long n, PyObject *tail)
{
    Py_ssize_t i, m = PyTuple_GET_SIZE(tail);
    PyObject *t = PyTuple_New(n + m);
    if (t == NULL)
        return NULL;
    for (i = 0; i < n; i++) {
        Py_INCREF(items[i]);
        PyTuple_SET_ITEM(t, i, items[i]);
    }
    for (i = 0; i < m; i++) {
        PyObject *o = PyTuple_GET_ITEM(tail, i);
        Py_INCREF(o);
        PyTuple_SET_ITEM(t, n + i, o);
    }
    return t;
}

/* f(a, *t) and (a, *t), t an exact tuple: the tuple CPython makes through
   a list (LIST_EXTEND then LIST_TO_TUPLE, or BUILD_TUPLE_UNPACK), made at
   once from the items 'known' holds (taken here), then t's. Nothing it
   reads can change, and it runs no code. */
static vinfo_t *
tuple_after_items(PsycoObject *po, vinfo_array_t *known, vinfo_t *tail)
{
    vinfo_t *t = psyco_generic_call(
        po, cimpl_tuple_after, CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
        "ilv", known, (long)known->count, tail);
    array_delete(known, po);
    if (t != NULL)
        Psyco_AssertType(po, t, &PyTuple_Type);
    return t;
}

#if LE_HAS_OPCODE_BUILD_TUPLE_UNPACK || \
    LE_HAS_OPCODE_BUILD_TUPLE_UNPACK_WITH_CALL
/* BUILD_TUPLE_UNPACK of the top n items where the last is an exact tuple
   and the others tuples with known items: 1 when the tuple of their items
   has replaced them, 0 when they are not, -1 on error */
static int
unpack_onto_tuple(PsycoObject *po, int n)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_array_t *known;
    vinfo_t *tuple;
    PyTypeObject *t;
    int i, j, k, count = 0;
    for (i = n; i > 1; i--) {
        k = PsycoTuple_Load(NTOP(i));
        if (k < 0)
            return 0;
        count += k;
    }
    t = Psyco_NeedType(po, NTOP(1));
    if (t == NULL)
        return -1;
    if (t != &PyTuple_Type)
        return 0;
    known = array_new(count);
    count = 0;
    for (i = n; i > 1; i--)
        for (j = 0; j < PsycoTuple_Load(NTOP(i)); j++) {
            vinfo_t *item = PsycoTuple_GET_ITEM(NTOP(i), j);
            vinfo_incref(item);
            known->items[count++] = item;
        }
    tuple = tuple_after_items(po, known, NTOP(1));
    if (tuple == NULL)
        return -1;
    POP_DECREF_N(n);
    PUSH(tuple);
    return 1;
}
#endif

/* what a family's cases leave the main loop to do */
enum {
    OPCODE_ELSEWHERE, /* not one of the family's opcodes */
    OPCODE_ENDED,     /* the case ended: done, or an exception is set */
    OPCODE_FINE,      /* the case succeeded */
    OPCODE_RERAISED,  /* an exception is raised again (ceval's
                         exception_unwind) */
};

/* locals, constants, cells and the value stack */
static int
compile_locals_and_stack(PsycoObject *po, int opcode, int oparg, int target,
                         int *next_instr_io, mergepoint_t **mp_io,
                         int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    PyCodeObject *co = po->pr.co;
    vinfo_t *v, *x;
    condition_code_t cc;
    int next_instr = *next_instr_io;
    int ended;
    /* some versions have no case that uses these */
    (void)x;

    switch (opcode) {
        case NOP: {
            goto fine;
        }

        case LOAD_FAST:
        case LOAD_FAST_CHECK: {
            vinfo_t *value;
            if (!local_bound(po, oparg))
                break;
            value = GETLOCAL(oparg);
            vinfo_incref(value);
            PUSH(value);
            goto fine;
        }

        case LOAD_CONST: {
            vinfo_t *value;
            value = vinfo_new(CompileTime_New((long)GETCONST(oparg)));
            PUSH(value);
            goto fine;
        }

#if LE_HAS_OPCODE_LOAD_SMALL_INT
        case LOAD_SMALL_INT: {
            /* CPython's small ints are immortal */
            PyObject *small = PyLong_FromLong(oparg);
            Py_DECREF(small);
            PUSH(vinfo_new(CompileTime_New((long)small)));
            goto fine;
        }

        case LOAD_COMMON_CONSTANT:
            PUSH(vinfo_new(CompileTime_New((long)le_common_constant(oparg))));
            goto fine;
#endif

        /* an inlined comprehension keeps its outer variable's
           value, or NULL, on the stack and restores it with
           STORE_FAST */
        case LOAD_FAST_AND_CLEAR: {
            vinfo_t *value;
            value = GETLOCAL(oparg);
            vinfo_incref(value);
            PUSH(value);
            SETLOCAL(oparg, psyco_vi_Zero());
            goto fine;
        }

        case STORE_FAST: {
            vinfo_t *value;
            value = NTOP(1);
            if (!end_local_readable(po, value))
                break;
            /* a pending generator a local holds is never fused (more
               than a temporary holds it), and the frame's records can't
               give it or a virtual one: it is made compact as it becomes
               a local, or real where it can't be. A standin's locals are
               no frame's that Python sees (frames.c:le_walk_next): they
               keep it pending. */
            if (PsycoGenexpr_Check(value) && !le_standin_code(po->pr.co)) {
                int r = psyco_gen_make_compact(po, value);
                if (r < 0 || (r == 0 && !compute_vinfo(value, po)))
                    break;
            }
            POP(value);
            set_local_last(po, oparg, value);
            goto fine;
        }

        case POP_TOP: {
            vinfo_t *value;
            value = NTOP(1);
            POP(value);
            po->pr.free_ends = free_ends_here(value, NULL);
            vinfo_decref(value, po);
            po->pr.free_ends = 0;
            goto fine;
        }

        /* two locals in one instruction, the first in the high four
           bits */
        case LOAD_FAST_LOAD_FAST: {
            int first = oparg >> 4, second = oparg & 15;
            if (!local_bound(po, first) || !local_bound(po, second))
                break;
            vinfo_incref(GETLOCAL(first));
            PUSH(GETLOCAL(first));
            vinfo_incref(GETLOCAL(second));
            PUSH(GETLOCAL(second));
            goto fine;
        }

        case STORE_FAST_LOAD_FAST: {
            vinfo_t *value = NTOP(1);
            if (!end_local_readable(po, value))
                break;
            SETLOCAL(oparg >> 4, value);
            POP(value);
            if (!local_bound(po, oparg & 15))
                break;
            value = GETLOCAL(oparg & 15);
            vinfo_incref(value);
            PUSH(value);
            goto fine;
        }

        case STORE_FAST_STORE_FAST: {
            vinfo_t *top = NTOP(1), *second = NTOP(2);
            if (!end_local_readable(po, top) ||
                !end_local_readable(po, second))
                break;
            SETLOCAL(oparg >> 4, top);
            POP(top);
            SETLOCAL(oparg & 15, second);
            POP(second);
            goto fine;
        }

        case ROT_TWO: {
            vinfo_t *second;
            vinfo_t *top;
            top = NTOP(1);
            second = NTOP(2);
            POP(top);
            POP(second);
            PUSH(top);
            PUSH(second);
            goto fine;
        }

        case ROT_THREE: {
            vinfo_t *second;
            vinfo_t *third;
            vinfo_t *top;
            top = NTOP(1);
            second = NTOP(2);
            third = NTOP(3);
            POP(top);
            POP(second);
            POP(third);
            PUSH(top);
            PUSH(third);
            PUSH(second);
            goto fine;
        }

#if LE_HAS_OPCODE_ROT_FOUR
        case ROT_FOUR: {
            vinfo_t *fourth;
            vinfo_t *second;
            vinfo_t *third;
            vinfo_t *top;
            top = NTOP(1);
            second = NTOP(2);
            third = NTOP(3);
            fourth = NTOP(4);
            POP(top);
            POP(second);
            POP(third);
            POP(fourth);
            PUSH(top);
            PUSH(fourth);
            PUSH(third);
            PUSH(second);
            goto fine;
        }
#endif

        case DUP_TOP: {
            vinfo_t *top;
            top = NTOP(1);
            vinfo_incref(top);
            PUSH(top);
            goto fine;
        }

        case DUP_TOP_TWO: {
            vinfo_t *second;
            vinfo_t *top;
            top = NTOP(1);
            second = NTOP(2);
            vinfo_incref(top);
            vinfo_incref(second);
            PUSH(second);
            PUSH(top);
            goto fine;
        }

        /* the frame's start (LeCode_Run, or a direct caller, tested
           eval_breaker), or a generator's resumption, which isn't compiled */
        case RESUME:
            goto fine;

        case COPY: {
            vinfo_t *bottom = NTOP(oparg);
            vinfo_incref(bottom);
            PUSH(bottom);
            goto fine;
        }

        case SWAP: {
            vinfo_t *top = NTOP(1);
            stack_a[po->pr.stack_level - 1] = NTOP(oparg);
            stack_a[po->pr.stack_level - oparg] = top;
            goto fine;
        }

        case PUSH_NULL:
            PUSH(psyco_vi_Zero());
            goto fine;

        case DELETE_FAST: {
            if (!local_bound(po, oparg))
                break;
            set_local_last(po, oparg, psyco_vi_Zero());
            goto fine;
        }

        case DELETE_DEREF: {
            vinfo_t *cell;
            vinfo_t *oldobj;
            bool ok;
            cell = GETLOCAL(le_code_deref_slot(co, oparg));
            oldobj = psyco_get_field(po, cell, CELL_ob_ref);
            if (oldobj == NULL) {
                break;
            }
            cc = integer_non_null(po, oldobj);
            if (cc == CC_ERROR) {
                vinfo_decref(oldobj, po);
                break;
            }
            if (runtime_condition_t(po, cc)) {
                v = psyco_vi_Zero();
                ok = psyco_put_field(po, cell, CELL_ob_ref, v);
                vinfo_decref(v, po);
                if (!ok) {
                    vinfo_decref(oldobj, po);
                    break;
                }
                psyco_decref_v(po, oldobj);
                vinfo_decref(oldobj, po);
                goto fine;
            }
            vinfo_decref(oldobj, po);
            ct_format_exc_unbound(po, co, oparg);
            break;
        }

        case LOAD_CLOSURE: {
            vinfo_t *cell;
            cell = GETLOCAL(le_code_deref_slot(co, oparg));
            /* read here, not where the closure is made */
            if (!compute_vinfo(cell, po))
                break;
            vinfo_incref(cell);
            PUSH(cell);
            goto fine;
        }

        case LOAD_DEREF: {
            vinfo_t *cell;
            vinfo_t *value;
            cell = GETLOCAL(le_code_deref_slot(co, oparg));
            value = psyco_get_field(po, cell, CELL_ob_ref);
            if (value == NULL) {
                break;
            }
            cc = integer_non_null(po, value);
            if (cc == CC_ERROR) {
                vinfo_decref(value, po);
                break;
            }
            if (runtime_condition_f(po, INVERT_CC(cc))) {
                vinfo_decref(value, po);
                ct_format_exc_unbound(po, co, oparg);
                break;
            }
            need_reference(po, value);
            PUSH(value);
            goto fine;
        }

        case STORE_DEREF: {
            vinfo_t *cell;
            vinfo_t *oldobj;
            vinfo_t *v;
            v = NTOP(1);
            cell = GETLOCAL(le_code_deref_slot(co, oparg));
            /* a cell is a real object: what it holds is real */
            if (!compute_vinfo(v, po))
                break;
            oldobj = psyco_get_field(po, cell, CELL_ob_ref);
            if (oldobj == NULL) {
                break;
            }
            if (!psyco_put_field(po, cell, CELL_ob_ref, v)) {
                vinfo_decref(oldobj, po);
                break;
            }
            consume_reference(po, v);
            psyco_xdecref_v(po, oldobj);
            vinfo_decref(oldobj, po);
            POP(v);
            vinfo_decref(v, po);
            goto fine;
        }

#if LE_HAS_OPCODE_ROT_N
        case ROT_N:
            x = TOP();
            CHKSTACK(-oparg);
            memmove(STACK_POINTER() - (oparg - 1), STACK_POINTER() - oparg,
                    sizeof(vinfo_t *) * (oparg - 1));
            STACK_POINTER()[-oparg] = x;
            goto fine;
#endif

        /* after the start, an inlined comprehension's own cell, in
           the place LOAD_FAST_AND_CLEAR emptied */
        case MAKE_CELL:
#if LE_HAS_INTERPRETER_FRAME
            if (next_instr > co->_co_firsttraceable * LE_UNIT) {
                x = psyco_generic_call(po, PyCell_New,
                                       CfCommonNewRefPyObject | CfNoPython,
                                       "v", GETLOCAL(oparg));
                if (x == NULL)
                    break;
                SETLOCAL(oparg, x);
            }
#endif
            goto fine;

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    return ended;
}

/* the truth of the value on top of the stack (1 or 0) for a truth test
   that pops it or replaces it with a bool: a Python __bool__ may be
   inlined, the instruction then compiled again with its bool */
static vinfo_t *
truth_of_top(PsycoObject *po)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *x;
    po->pr.inline_tail = LE_INLINE_CONT_OP | LE_INLINE_CONT_TRUTH | 1;
    po->pr.inline_op = (const void *)PsycoObject_IsTrue;
    po->pr.inline_a = TOP();
    x = PsycoObject_IsTrue(po, TOP());
    po->pr.inline_tail = 0;
    po->pr.inline_op = NULL;
    return x;
}

/* bool(v), a new reference: v itself where it is known to be a bool, as
   ceval's TO_BOOL leaves it ('in_frame': v is on top of the stack). Only a
   value in the frame can be promoted: the truth of a temporary of unknown type
   is a run-time call. */
static vinfo_t *
to_bool(PsycoObject *po, vinfo_t *v, bool in_frame)
{
    vinfo_t *x;
    condition_code_t cc;
    PyTypeObject *t = Psyco_KnownType(v);
    if (t == &PyBool_Type) {
        vinfo_incref(v);
        return v;
    }
    if (in_frame)
        x = truth_of_top(po);
    else if (t != NULL)
        x = PsycoObject_IsTrue(po, v);
    else
        x = psyco_generic_call(po, PyObject_IsTrue, CfCommonInquiry, "v", v);
    if (x == NULL)
        return NULL;
    cc = integer_non_null(po, x);
    vinfo_decref(x, po);
    if (cc == CC_ERROR)
        return NULL;
    return PsycoBool_FromCondition(po, cc);
}

/* unary, binary and in-place operators, subscripts and slices */
static int
compile_operators(PsycoObject *po, int opcode, int oparg, int target,
                  int *next_instr_io, mergepoint_t **mp_io,
                  int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *u, *x;
    condition_code_t cc;
    int next_instr = *next_instr_io;
    int ended;

    switch (opcode) {
        UNARY_OPCODE(UNARY_POSITIVE, PsycoNumber_Positive);

        UNARY_OPCODE(UNARY_NEGATIVE, PsycoNumber_Negative);

        case UNARY_NOT:
            x = truth_of_top(po);
            if (x == NULL)
                break;
            cc = integer_non_null(po, x);
            vinfo_decref(x, po);
            if (cc == CC_ERROR)
                break;
            x = PsycoBool_FromCondition(po, INVERT_CC(cc));
            POP_DECREF();
            PUSH(x);
            goto fine;

        case TO_BOOL:
            x = to_bool(po, TOP(), true);
            if (x == NULL)
                break;
            POP_DECREF();
            PUSH(x);
            goto fine;

            UNARY_OPCODE(UNARY_INVERT, PsycoNumber_Invert);

            POWER_OPCODE(BINARY_POWER, PsycoNumber_Power);

            BINARY_OPCODE(BINARY_MULTIPLY, PsycoNumber_Multiply);

            BINARY_OPCODE(BINARY_MATRIX_MULTIPLY, PsycoNumber_MatrixMultiply);

            BINARY_OPCODE(BINARY_TRUE_DIVIDE, PsycoNumber_TrueDivide);

            BINARY_OPCODE(BINARY_FLOOR_DIVIDE, PsycoNumber_FloorDivide);

            BINARY_OPCODE(BINARY_MODULO, PsycoNumber_Remainder);

            BINARY_OPCODE(BINARY_ADD, PsycoNumber_Add);

            BINARY_OPCODE(BINARY_SUBTRACT, PsycoNumber_Subtract);

        case BINARY_SUBSCR: {
            vinfo_t *sub = unfolded_slice(NTOP(2), NTOP(1));
            /* a Python __getitem__ may be inlined, its body returning
               into the instruction's end */
            po->pr.inline_tail = LE_INLINE_CONT_OP | 2;
            po->pr.inline_op = (const void *)PsycoObject_GetItem;
            po->pr.inline_a = NTOP(2);
            x = PsycoObject_GetItem(po, NTOP(2), sub);
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            vinfo_decref(sub, po);
            if (x == NULL)
                break;
            POP_DECREF();
            POP_DECREF();
            PUSH(x);
            goto fine;
        }

            BINARY_OPCODE(BINARY_LSHIFT, PsycoNumber_Lshift);

            BINARY_OPCODE(BINARY_RSHIFT, PsycoNumber_Rshift);

            BINARY_OPCODE(BINARY_AND, PsycoNumber_And);

            BINARY_OPCODE(BINARY_XOR, PsycoNumber_Xor);

            BINARY_OPCODE(BINARY_OR, PsycoNumber_Or);

            POWER_OPCODE(INPLACE_POWER, PsycoNumber_InPlacePower);

            BINARY_OPCODE(INPLACE_MULTIPLY, PsycoNumber_InPlaceMultiply);

            BINARY_OPCODE(INPLACE_MATRIX_MULTIPLY,
                          PsycoNumber_InPlaceMatrixMultiply);

            BINARY_OPCODE(INPLACE_TRUE_DIVIDE, PsycoNumber_InPlaceTrueDivide);

            BINARY_OPCODE(INPLACE_FLOOR_DIVIDE,
                          PsycoNumber_InPlaceFloorDivide);

            BINARY_OPCODE(INPLACE_MODULO, PsycoNumber_InPlaceRemainder);

            BINARY_OPCODE(INPLACE_ADD, PsycoNumber_InPlaceAdd);

            BINARY_OPCODE(INPLACE_SUBTRACT, PsycoNumber_InPlaceSubtract);

            BINARY_OPCODE(INPLACE_LSHIFT, PsycoNumber_InPlaceLshift);

            BINARY_OPCODE(INPLACE_RSHIFT, PsycoNumber_InPlaceRshift);

            BINARY_OPCODE(INPLACE_AND, PsycoNumber_InPlaceAnd);

            BINARY_OPCODE(INPLACE_XOR, PsycoNumber_InPlaceXor);

            BINARY_OPCODE(INPLACE_OR, PsycoNumber_InPlaceOr);

        case STORE_SUBSCR: {
            vinfo_t *container;
            bool err;
            vinfo_t *sub;
            vinfo_t *v;
            container = NTOP(2);
            v = NTOP(3);
            sub = unfolded_slice(container, NTOP(1));
            /* a Python __setitem__ may be inlined, its body returning into
               the instruction's end */
            po->pr.inline_tail = LE_INLINE_CONT_OP | LE_INLINE_CONT_DROP | 3;
            po->pr.inline_op = (const void *)PsycoObject_SetItem;
            po->pr.inline_a = container;
            err = PsycoObject_SetItem(po, container, sub, v);
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            po->pr.proxy_write = may_write_locals_proxy(container);
            vinfo_decref(sub, po);
            if (!err) {
                break;
            }
            POP_DECREF();
            POP_DECREF();
            POP_DECREF();
            goto fine;
        }

        case DELETE_SUBSCR: {
            vinfo_t *container;
            bool err;
            vinfo_t *sub;
            container = NTOP(2);
            sub = unfolded_slice(container, NTOP(1));
            po->pr.inline_tail = LE_INLINE_CONT_OP | LE_INLINE_CONT_DROP | 2;
            po->pr.inline_op = (const void *)PsycoObject_SetItem;
            po->pr.inline_a = container;
            err = PsycoObject_DelItem(po, container, sub);
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            po->pr.proxy_write = may_write_locals_proxy(container);
            vinfo_decref(sub, po);
            if (!err) {
                break;
            }
            POP_DECREF();
            POP_DECREF();
            goto fine;
        }

        case BINARY_SLICE: {
            vinfo_t *slice = PsycoSlice_New(NTOP(2), NTOP(1), NULL);
            x = PsycoObject_GetItem(po, NTOP(3), slice);
            vinfo_decref(slice, po);
            if (x == NULL)
                break;
            POP_DECREF();
            POP_DECREF();
            POP_DECREF();
            PUSH(x);
            goto fine;
        }

        case STORE_SLICE: {
            vinfo_t *slice = PsycoSlice_New(NTOP(2), NTOP(1), NULL);
            bool ok = PsycoObject_SetItem(po, NTOP(3), slice, NTOP(4));
            vinfo_decref(slice, po);
            if (!ok)
                break;
            POP_DECREF();
            POP_DECREF();
            POP_DECREF();
            POP_DECREF();
            goto fine;
        }

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    return ended;
}

/* comparisons and pattern matching */
static int
compile_compares(PsycoObject *po, int opcode, int oparg, int target,
                 int *next_instr_io, mergepoint_t **mp_io, int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *v, *x;
    condition_code_t cc;
    int next_instr = *next_instr_io;
    int ended;
    /* some versions have no case that uses these */
    (void)v;
    (void)x;
    (void)cc;

    switch (opcode) {
#if LE_HAS_CMP_OUTCOME
        case COMPARE_OP:
            /* a Python rich comparison method may be inlined, its body
               returning into the instruction's end */
            if (oparg != PyCmp_EXC_MATCH) {
                po->pr.inline_tail = LE_INLINE_CONT_OP | 2;
                po->pr.inline_op = (const void *)PsycoObject_RichCompare;
                po->pr.inline_a = NTOP(2);
                po->pr.inline_b = NTOP(1);
            }
            x = cmp_outcome(po, oparg, NTOP(2), NTOP(1));
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            if (x == NULL)
                break;
            POP_DECREF();
            POP_DECREF();
            PUSH(x);
            goto fine;
#else
        case COMPARE_OP:
            /* a Python rich comparison method may be inlined, its body
               returning into the instruction's end */
            po->pr.inline_tail = LE_INLINE_CONT_OP | 2 |
                                 (LE_HAS_COMPARE_OP_SHIFT_5 && (oparg & 16)
                                      ? LE_INLINE_CONT_TO_BOOL
                                      : 0);
            po->pr.inline_op = (const void *)PsycoObject_RichCompare;
            po->pr.inline_a = NTOP(2);
            po->pr.inline_b = NTOP(1);
            x = PsycoObject_RichCompare(po, NTOP(2), NTOP(1),
                                        LE_COMPARE_OP(oparg));
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            if (x == NULL)
                break;
            /* the bit that asks for bool() of the result */
            if (LE_HAS_COMPARE_OP_SHIFT_5 && (oparg & 16)) {
                v = to_bool(po, x, false);
                vinfo_decref(x, po);
                if (v == NULL)
                    break;
                x = v;
            }
            POP_DECREF();
            POP_DECREF();
            PUSH(x);
            goto fine;
#endif

        case IS_OP:
            cc = PsycoObject_Is(po, NTOP(2), NTOP(1));
            if (cc == CC_ERROR)
                break;
            x = PsycoBool_FromCondition(po, oparg ? INVERT_CC(cc) : cc);
            POP_DECREF();
            POP_DECREF();
            PUSH(x);
            goto fine;

        case CONTAINS_OP:
            /* a Python __contains__ may be inlined, its body returning
               into the instruction's end */
            po->pr.inline_tail =
                LE_INLINE_CONT_OP | 2 | (oparg ? LE_INLINE_CONT_NOT_IN : 0);
            po->pr.inline_op = (const void *)PsycoSequence_Contains;
            po->pr.inline_a = NTOP(1);
            x = PsycoSequence_Contains(po, NTOP(1), NTOP(2));
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            if (x == NULL)
                break;
            cc = integer_non_null(po, x);
            if (cc == CC_ERROR) {
                vinfo_decref(x, po);
                break;
            }
            v = PsycoBool_FromCondition(po, oparg ? INVERT_CC(cc) : cc);
            vinfo_decref(x, po);
            POP_DECREF();
            POP_DECREF();
            PUSH(v);
            goto fine;

#if LE_HAS_OPCODE_GET_LEN
        case GET_LEN:
            v = PsycoObject_Size(po, TOP());
            if (v == NULL)
                break;
            x = PsycoLong_FromSsize_t(po, v);
            vinfo_decref(v, po);
            if (x == NULL)
                break;
            PUSH(x);
            goto fine;
#endif

#if LE_HAS_OPCODE_MATCH_CLASS
        case MATCH_CLASS: {
            vinfo_t *attrs;
            if (Psyco_NeedType(po, NTOP(2)) == NULL) {
                break;
            }
            attrs = match_class(po, NTOP(3), NTOP(2), oparg, TOP());
            if (attrs == NULL) {
                break;
            }
#if !LE_HAS_MATCH_CLASS_PUSHES_BOOL
            /* the attributes in the subject's place, or None */
            if (psyco_known_NULL(attrs)) {
                vinfo_decref(attrs, po);
                attrs = psyco_vi_None();
            }
            POP_DECREF_N(3);
            PUSH(attrs);
#else
            if (!psyco_known_NULL(attrs)) {
                POP_DECREF_N(3);
                PUSH(attrs);
                PUSH(PsycoBool_FROM_WORD(psyco_vi_One()));
            }
            else {
                vinfo_decref(attrs, po);
                POP_DECREF_N(2);
                PUSH(PsycoBool_FROM_WORD(psyco_vi_Zero()));
            }
#endif
            goto fine;
        }
#endif

#if LE_HAS_OPCODE_MATCH_MAPPING
        case MATCH_MAPPING:
            x = psyco_generic_call(po, cimpl_match_mapping,
                                   CfCommonNewRefPyObject, "v", TOP());
            if (x == NULL)
                break;
            PUSH(x);
            goto fine;
#endif

#if LE_HAS_OPCODE_MATCH_SEQUENCE
        case MATCH_SEQUENCE:
            x = psyco_generic_call(po, cimpl_match_sequence,
                                   CfCommonNewRefPyObject, "v", TOP());
            if (x == NULL)
                break;
            PUSH(x);
            goto fine;
#endif

#if LE_HAS_OPCODE_MATCH_KEYS
        case MATCH_KEYS:
            x = match_keys(po, NTOP(2), TOP());
            if (x == NULL)
                break;
#if LE_HAS_MATCH_KEYS_PUSHES_BOOL
            cc = integer_cmp_i(po, x, (long)Py_None, Py_NE);
            if (cc == CC_ERROR) {
                vinfo_decref(x, po);
                break;
            }
            PUSH(x);
            PUSH(PsycoBool_FromCondition(po, cc));
#else
            PUSH(x);
#endif
            goto fine;
#endif

#if LE_HAS_OPCODE_COPY_DICT_WITHOUT_KEYS
        case COPY_DICT_WITHOUT_KEYS:
            x = psyco_generic_call(po, cimpl_copy_dict_without_keys,
                                   CfCommonNewRefPyObject, "vv", NTOP(2),
                                   TOP());
            if (x == NULL)
                break;
            Psyco_AssertType(po, x, &PyDict_Type);
            POP_DECREF();
            PUSH(x);
            goto fine;
#endif

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    return ended;
}

/* attributes, globals and builtins */
static int
compile_attributes_and_globals(PsycoObject *po, int opcode, int oparg,
                               int target, int *next_instr_io,
                               mergepoint_t **mp_io, int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    PyCodeObject *co = po->pr.co;
    vinfo_t *v, *x;
    int next_instr = *next_instr_io;
    int ended;

    switch (opcode) {
#if LE_HAS_OPCODE_LOAD_ASSERTION_ERROR
        case LOAD_ASSERTION_ERROR:
            PUSH(vinfo_new(CompileTime_New((long)PyExc_AssertionError)));
            goto fine;
#endif

        case LOAD_BUILD_CLASS:
            x = psyco_generic_call(po, cimpl_load_build_class,
                                   CfCommonNewRefPyObject, "v", LOC_BUILTINS);
            if (x == NULL)
                break;
            PUSH(x);
            goto fine;

        case STORE_ATTR: {
            bool err;
            vinfo_t *name;
            vinfo_t *owner;
            vinfo_t *v;
            owner = NTOP(1);
            v = NTOP(2);
            name = vinfo_new(CompileTime_New((long)GETNAMEV(oparg)));
            /* a Python __setattr__ may be inlined, its body returning into
               the instruction's end */
            po->pr.inline_tail = LE_INLINE_CONT_OP | LE_INLINE_CONT_DROP | 2;
            po->pr.inline_op = (const void *)PsycoObject_SetAttr;
            po->pr.inline_a = owner;
            /* a NULL value (`del o.a` where DELETE_ATTR is gone) deletes */
            err = PsycoObject_SetAttr(po, owner, name,
                                      psyco_knowntobe(v, 0) ? NULL : v);
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            vinfo_decref(name, po);
            if (!err) {
                break;
            }
            POP(owner);
            POP(v);
            vinfo_decref(owner, po);
            vinfo_decref(v, po);
            goto fine;
        }

        case DELETE_ATTR: {
            bool err;
            vinfo_t *name;
            vinfo_t *owner;
            owner = NTOP(1);
            name = vinfo_new(CompileTime_New((long)GETNAMEV(oparg)));
            /* a Python __delattr__ may be inlined, as for STORE_ATTR */
            po->pr.inline_tail = LE_INLINE_CONT_OP | LE_INLINE_CONT_DROP | 1;
            po->pr.inline_op = (const void *)PsycoObject_SetAttr;
            po->pr.inline_a = owner;
            err = PsycoObject_SetAttr(po, owner, name, NULL);
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            vinfo_decref(name, po);
            if (!err) {
                break;
            }
            POP(owner);
            vinfo_decref(owner, po);
            goto fine;
        }

        /* module code's names, whose locals mapping is its globals
           (eval_hook.c:le_code_to_run): the same as the global forms */
        case STORE_NAME:
        case STORE_GLOBAL: {
            vinfo_t *err;
            vinfo_t *name;
            vinfo_t *v;
            v = NTOP(1);
            name = vinfo_new(CompileTime_New((long)GETNAMEV(oparg)));
            mark_stored(po, GETNAMEV(oparg));
            /* a NULL value (`del g` where DELETE_GLOBAL is gone) deletes */
            if (psyco_knowntobe(v, 0))
                err = psyco_generic_call(po, cimpl_delete_global,
                                         CfCommonIntZeroOk, "vv", name,
                                         LOC_GLOBALS);
            else
                err = psyco_generic_call(po, PyDict_SetItem, CfCommonIntZeroOk,
                                         "vvv", LOC_GLOBALS, name, v);
            vinfo_decref(name, po);
            if (err == NULL) {
                break;
            }
            POP(v);
            vinfo_decref(v, po);
            goto fine;
        }

        case DELETE_NAME:
        case DELETE_GLOBAL: {
            vinfo_t *err;
            vinfo_t *name;
            name = vinfo_new(CompileTime_New((long)GETNAMEV(oparg)));
            mark_stored(po, GETNAMEV(oparg));
            err =
                psyco_generic_call(po, cimpl_delete_global, CfCommonIntZeroOk,
                                   "vv", name, LOC_GLOBALS);
            vinfo_decref(name, po);
            if (err == NULL) {
                break;
            }
            goto fine;
        }

        case LOAD_ATTR: {
            vinfo_t *name;
            vinfo_t *owner;
            vinfo_t *res;
            owner = NTOP(1);
            name = vinfo_new(CompileTime_New((long)GETNAMEV(oparg)));
            /* a Python __getattr__ or __getattribute__ may be inlined, its
               body returning into the instruction's end */
            po->pr.inline_tail = LE_INLINE_CONT_OP | 1;
            po->pr.inline_op = (const void *)PsycoObject_GetAttr;
            po->pr.inline_a = owner;
            po->pr.inline_b = name;
            res = PsycoObject_GetAttr(po, owner, name);
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            vinfo_decref(name, po);
            if (res == NULL) {
                break;
            }
            POP(owner);
            vinfo_decref(owner, po);
            PUSH(res);
            goto fine;
        }

        /* ceval's two forms: the function and self, or the attribute
           and the NULL */
        case LOAD_METHOD: {
            vinfo_t *meth;
            vinfo_t *name;
            vinfo_t *obj;
            int unbound;
            obj = NTOP(1);
            name = vinfo_new(CompileTime_New((long)GETNAMEV(oparg)));
            /* as LOAD_ATTR's, the attribute pushed with its NULL */
            po->pr.inline_tail =
                LE_INLINE_CONT_OP | LE_INLINE_CONT_WITH_NULL | 1;
            po->pr.inline_op = (const void *)PsycoObject_GetAttr;
            po->pr.inline_a = obj;
            po->pr.inline_b = name;
            unbound = PsycoObject_GetMethod(po, obj, name, &meth);
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            vinfo_decref(name, po);
            if (unbound < 0) {
                break;
            }
            POP(obj);
            if (unbound) {
                PUSH(meth);
                PUSH(obj);
            }
            else {
                vinfo_decref(obj, po);
                PUSH_WITH_NULL(meth);
            }
            goto fine;
        }

        /* super().name, or super(class, self).name: the attribute, or
           for a method call the function and self as LOAD_METHOD
           leaves them */
        case LOAD_SUPER_ATTR: {
#if LE_HAS_OPCODE_LOAD_SUPER_ATTR
            vinfo_array_t *out;
            vinfo_t *self;
            int found = 0;
            if (psyco_knowntobe(NTOP(3), (long)&PySuper_Type))
                found =
                    super_attr_known(po, NTOP(2), TOP(), GETNAMEV(oparg >> 2),
                                     oparg & 1, next_instr, &v);
            if (found < 0)
                break;
            if (found) {
                POP(self);
                POP_DECREF();
                POP_DECREF();
                if (found == 2 && (oparg & 1)) {
                    vinfo_decref(self, po);
                    PUSH_WITH_NULL(v);
                    goto fine;
                }
                PUSH(v);
                if (oparg & 1)
                    PUSH(self);
                else
                    vinfo_decref(self, po);
                goto fine;
            }
            out = array_new(1);
            x = psyco_generic_call(po, cimpl_load_super_attr,
                                   CfCommonIntBoolOrError, "vvvllA", NTOP(3),
                                   NTOP(2), TOP(), (long)GETNAMEV(oparg >> 2),
                                   (long)oparg, out);
            if (x == NULL) {
                array_release(out);
                break;
            }
            v = out->items[0];
            array_release(out);
            found = (oparg & 1) ? runtime_NON_NULL_t(po, x) : 0;
            if (!(oparg & 1))
                vinfo_decref(x, po);
            if (found < 0) {
                vinfo_decref(v, po);
                break;
            }
            POP(self);
            POP_DECREF();
            POP_DECREF();
            if (found) {
                PUSH(v);
                PUSH(self);
            }
            else {
                vinfo_decref(self, po);
                if (oparg & 1)
                    PUSH_WITH_NULL(v);
                else
                    PUSH(v);
            }
#endif
            goto fine;
        }

        case LOAD_NAME:
        case LOAD_GLOBAL: {
            bool push_null =
                opcode == LOAD_GLOBAL && LE_GLOBAL_PUSHES_NULL(oparg);
            PyObject *namev = GETNAMEV(
                opcode == LOAD_GLOBAL ? LE_GLOBAL_NAME(oparg) : oparg);
            if (!load_global_cached(po, namev, &v))
                break;
            /* not cached: globals unknown, the name varying, not found or
             * a lazy import */
            if (v == NULL) {
                v = psyco_generic_call(po, cimpl_load_global,
                                       CfCommonNewRefPyObject, "vvl",
                                       LOC_GLOBALS, LOC_BUILTINS, namev);
                if (v == NULL)
                    break;
            }
            if (push_null)
                PUSH_WITH_NULL(v);
            else
                PUSH(v);
            goto fine;
        }

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    return ended;
}

#if LE_HAS_OPCODE_DICT_MERGE
/* whether a BUILD_MAP 0 ending at next_instr makes the dict of a call
   f(*a, **k) with k a local: a load of k, DICT_MERGE, CALL_FUNCTION_EX */
static bool
forwards_local_dict(PyCodeObject *co, int next_instr)
{
    le_code_t c = le_code(co);
    le_instr_t in;
    if (le_next(c, &next_instr).op != LOAD_FAST)
        return false;
    in = le_next(c, &next_instr);
    return in.op == DICT_MERGE && in.arg == 1 &&
           le_next(c, &next_instr).op == CALL_FUNCTION_EX;
}
#endif

/* the items an unpack_iterated has taken so far, under its iterator, or
   NULL where the instruction hasn't started on them */
static vinfo_t *
unpacked_so_far(PsycoObject *po)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *got;
    if (STACK_LEVEL() < 2)
        return NULL;
    got = NTOP(2);
    return got->source == VirtualTime_New(&psyco_unpacked_so_far) ||
                   got->source == VirtualTime_New(&psyco_unpacked_all)
               ? got
               : NULL;
}

/* the result 'v' of an unpack_iterated's step (its reference taken) put
   after the items so far */
static void
unpack_took(PsycoObject *po, vinfo_t *v)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *got = unpacked_so_far(po), *r;
    int k = got->array->count - iTUPLE_OB_ITEM, i;
    r = PsycoTuple_New(k + 1, NULL);
    for (i = 0; i < k; i++) {
        vinfo_t *w = got->array->items[iTUPLE_OB_ITEM + i];
        vinfo_incref(w);
        PsycoTuple_SET_ITEM(r, i, w);
    }
    PsycoTuple_SET_ITEM(r, k, v);
    r->source = VirtualTime_New(&psyco_unpacked_so_far);
    stack_a[po->pr.stack_level - 2] = r;
    vinfo_decref(got, po);
}

/* the items so far and the iterator of an unpack_iterated that failed
   dropped as ceval's unpack_iterable drops them, the last item first and
   the iterator last, before 'msg' (with 'n' and how many it got, or NULL
   for an exception already set) is raised */
static void
unpack_failed(PsycoObject *po, int n, const char *msg)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *got, *it, **items;
    int k, i;
    char text[128];
    POP(it);
    POP(got);
    items = got->array->items + iTUPLE_OB_ITEM;
    k = got->array->count - iTUPLE_OB_ITEM;
    for (i = 0; i < k; i++) vinfo_incref(items[i]);
    for (i = k; i--;) vinfo_decref(items[i], po);
    vinfo_decref(got, po);
    vinfo_decref(it, po);
    if (msg != NULL) {
        PyOS_snprintf(text, sizeof(text), msg, n, k);
        PycException_SetString(po, PyExc_ValueError, text);
    }
}

/* UNPACK_SEQUENCE of 'n' (at least 2) from an iterable on top: iter(),
   then n steps and one that must find the iterator ended, as ceval's
   unpack_iterable, each step a FOR_ITER's (a generator compiled in where
   it can be, psyfunc.c:psyco_gen_inline_next, else __next__ inlined where
   it can be). Once it has the iterator, the stack holds in the iterable's
   place the items so far (a tuple told apart by its source) under the
   iterator, so that the instruction compiled again from there (after a
   generator's yield, an inlined __next__'s return or StopIteration
   (LE_INLINE_CONT_AGAIN), or a promotion) goes on where it was. False
   with an exception set. */
static bool
unpack_iterated(PsycoObject *po, int n)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *it, *got, *v;
    int k, i, r;
    if (unpacked_so_far(po) == NULL) {
        it = PsycoObject_GetIter(po, TOP());
        if (it == NULL)
            return false;
        POP_DECREF();
        got = PsycoTuple_New(0, NULL);
        got->source = VirtualTime_New(&psyco_unpacked_so_far);
        PUSH(got);
        PUSH(it);
    }
    for (;;) {
        got = NTOP(2);
        k = got->array->count - iTUPLE_OB_ITEM;
        if (got->source == VirtualTime_New(&psyco_unpacked_all))
            break;
        /* the step that should have ended it took one more, the first
           dropped (unpack_failed) */
        if (k > n) {
            unpack_failed(po, n, LE_MSG_UNPACK_TOO_MANY);
            return false;
        }
        /* each step as a FOR_ITER after the call before it */
        Psyco_ForgetClasses(po);
        r = psyco_gen_inline_next(po, TOP(), &v);
        if (r < 0)
            return false;
        if (r == 2)
            break;
        if (r == 0) {
            it = TOP();
            po->pr.inline_tail = LE_INLINE_CONT_AGAIN;
            po->pr.inline_op = (const void *)PsycoIter_Next;
            po->pr.inline_a = it;
            v = PsycoIter_Next(po, it);
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            if (v == NULL) {
                if (PycException_Is(po, &EInline))
                    return false;
                if (runtime_NON_NULL_t(
                        po, PycException_Matches(po, PyExc_StopIteration)) !=
                    true) {
                    if (PycException_IsPython(po))
                        unpack_failed(po, n, NULL);
                    return false;
                }
                PycException_Clear(po);
                break;
            }
        }
        unpack_took(po, v);
    }
    if (k < n) {
        unpack_failed(po, n, LE_MSG_UNPACK_NOT_ENOUGH);
        return false;
    }
    POP_DECREF();
    POP(got);
    for (i = n; i--;) {
        v = got->array->items[iTUPLE_OB_ITEM + i];
        vinfo_incref(v);
        PUSH(v);
    }
    vinfo_decref(got, po);
    return true;
}

/* building and unpacking tuples, lists, sets, dicts, slices and strings */
static int
compile_build_and_unpack(PsycoObject *po, int opcode, int oparg, int target,
                         int *next_instr_io, mergepoint_t **mp_io,
                         int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *v, *w, *x;
    condition_code_t cc;
    int next_instr = *next_instr_io;
    int ended;
    /* some versions have no case that uses these */
    (void)x;

    switch (opcode) {
        case LIST_APPEND: {
            bool err;
            vinfo_t *list;
            vinfo_t *v;
            v = NTOP(1);
            list = NTOP(oparg + 1);
            err = PsycoList_Append(po, list, v);
            if (!err) {
                break;
            }
            POP(v);
            vinfo_decref(v, po);
            goto fine;
        }

        case SET_ADD: {
            vinfo_t *err;
            vinfo_t *set;
            vinfo_t *v;
            v = NTOP(1);
            set = NTOP(oparg + 1);
#ifdef LE_MSG_SET_ADD_NOT_SET
            /* module code's __conditional_annotations__ may be rebound */
            if (Psyco_KnownType(set) != &PySet_Type)
                err = psyco_generic_call(po, cimpl_set_add, CfCommonIntZeroOk,
                                         "vv", set, v);
            else
#endif
                err = PsycoSet_Add(po, set, v) ? VINFO_OK : NULL;
            if (err == NULL) {
                break;
            }
            POP(v);
            vinfo_decref(v, po);
            goto fine;
        }

        case BUILD_STRING: {
            vinfo_array_t *items = array_new(oparg);
            vinfo_t *str;
            int i;
            for (i = 0; i < oparg; i++) items->items[i] = NTOP(oparg - i);
            str = psyco_generic_call(po, cimpl_build_string_array,
                                     CfCommonNewRefPyObject, "il", items,
                                     (long)oparg);
            array_release(items);
            if (str == NULL) {
                break;
            }
            POP_DECREF_N(oparg);
            Psyco_AssertType(po, str, &PyUnicode_Type);
            PUSH(str);
            goto fine;
        }

        case BUILD_TUPLE: {
            vinfo_t *tup = PsycoTuple_New(oparg, NULL);
            int i;
            for (i = 0; i < oparg; i++) {
                PsycoTuple_GET_ITEM(tup, i) = NTOP(oparg - i);
                vinfo_incref(PsycoTuple_GET_ITEM(tup, i));
            }
            POP_DECREF_N(oparg);
            PUSH(tup);
            goto fine;
        }

        case BUILD_LIST: {
            vinfo_t *list;
            list = PsycoList_New(po, oparg, STACK_POINTER() - (oparg));
            if (list == NULL) {
                break;
            }
            POP_DECREF_N(oparg);
            PUSH(list);
            goto fine;
        }

#if LE_HAS_OPCODE_BUILD_TUPLE_UNPACK_WITH_CALL
        case BUILD_TUPLE_UNPACK_WITH_CALL: {
            vinfo_t *none_val;
            vinfo_t *return_value;
            vinfo_t *sum;
            int i, known;
            known = unpack_known_tuples(po, oparg);
            if (known == 0)
                known = unpack_onto_tuple(po, oparg);
            if (known < 0)
                break;
            if (known > 0)
                goto fine;
            sum = psyco_generic_call(po, PyList_New, CfCommonNewRefPyObject,
                                     "l", 0L);
            if (sum == NULL) {
                break;
            }
            for (i = oparg; i > 0; i--) {
                none_val =
                    psyco_generic_call(po, cimpl_build_tuple_unpack_with_call,
                                       CfCommonNewRefPyObject, "vvv", sum,
                                       NTOP(i), NTOP(1 + oparg));
                if (none_val == NULL) {
                    break;
                }
                vinfo_decref(none_val, po);
            }
            if (i > 0) {
                vinfo_decref(sum, po);
                break;
            }
            return_value = psyco_generic_call(
                po, PyList_AsTuple,
                CfCommonNewRefPyObject | CfNoPython | CfNoBlock, "v", sum);
            vinfo_decref(sum, po);
            if (return_value == NULL) {
                break;
            }
            POP_DECREF_N(oparg);
            Psyco_AssertType(po, return_value, &PyTuple_Type);
            PUSH(return_value);
            goto fine;
        }
#endif

#if LE_HAS_OPCODE_BUILD_TUPLE_UNPACK
        case BUILD_TUPLE_UNPACK:
#if LE_HAS_OPCODE_BUILD_LIST_UNPACK
        case BUILD_LIST_UNPACK:
#endif
        {
            vinfo_t *none_val;
            vinfo_t *return_value;
            vinfo_t *sum;
            int i, known;
            if (opcode == BUILD_TUPLE_UNPACK) {
                known = unpack_known_tuples(po, oparg);
                if (known == 0)
                    known = unpack_onto_tuple(po, oparg);
                if (known < 0)
                    break;
                if (known > 0)
                    goto fine;
            }
            sum = psyco_generic_call(po, PyList_New, CfCommonNewRefPyObject,
                                     "l", 0L);
            if (sum == NULL) {
                break;
            }
            for (i = oparg; i > 0; i--) {
                none_val = psyco_generic_call(po, _PyList_Extend,
                                              CfCommonNewRefPyObject, "vv",
                                              sum, NTOP(i));
                if (none_val == NULL) {
                    break;
                }
                vinfo_decref(none_val, po);
            }
            if (i > 0) {
                vinfo_decref(sum, po);
                break;
            }
            if (opcode == BUILD_TUPLE_UNPACK) {
                return_value = psyco_generic_call(
                    po, PyList_AsTuple,
                    CfCommonNewRefPyObject | CfNoPython | CfNoBlock, "v", sum);
                vinfo_decref(sum, po);
                if (return_value == NULL) {
                    break;
                }
                Psyco_AssertType(po, return_value, &PyTuple_Type);
            }
            else {
                return_value = sum;
                Psyco_AssertType(po, return_value, &PyList_Type);
            }
            POP_DECREF_N(oparg);
            PUSH(return_value);
            goto fine;
        }
#endif

        case LIST_TO_TUPLE: {
            vinfo_t *list;
            vinfo_t *tuple;
            list = NTOP(1);
            tuple = PsycoList_AsTuple(po, list);
            if (tuple == NULL) {
                break;
            }
            POP(list);
            vinfo_decref(list, po);
            PUSH(tuple);
            goto fine;
        }

#if LE_HAS_OPCODE_LIST_EXTEND
        case LIST_EXTEND: {
            vinfo_t *iterable;
            vinfo_t *list;
            vinfo_t *none_val;
            int known;
            iterable = NTOP(1);
            list = NTOP(oparg + 1);
            known = oparg == 1 ? PsycoList_Load(list) : -1;
            if (known >= 0 && next_instr < le_code(po->pr.co).size &&
                le_instr(le_code(po->pr.co), next_instr).op == LIST_TO_TUPLE &&
                psyco_next_merge_point(po->pr.merge_points, next_instr)
                        ->bytecode_position != next_instr) {
                /* with the LIST_TO_TUPLE after it */
                PyTypeObject *t = Psyco_NeedType(po, iterable);
                if (t == NULL)
                    break;
                if (t == &PyTuple_Type) {
                    vinfo_array_t *items = array_new(known);
                    vinfo_t *tuple;
                    int i;
                    for (i = 0; i < known; i++) {
                        items->items[i] = list->array->items[VLIST_ITEMS + i];
                        vinfo_incref(items->items[i]);
                    }
                    tuple = tuple_after_items(po, items, iterable);
                    if (tuple == NULL)
                        break;
                    POP_DECREF();
                    POP_DECREF();
                    PUSH(tuple);
                    next_instr = le_instr(le_code(po->pr.co), next_instr).next;
                    goto fine;
                }
            }
            none_val = psyco_generic_call(po, cimpl_list_extend,
                                          CfCommonNewRefPyObject, "vv", list,
                                          iterable);
            if (none_val == NULL) {
                break;
            }
            vinfo_decref(none_val, po);
            POP(iterable);
            vinfo_decref(iterable, po);
            goto fine;
        }
#endif

#if LE_HAS_OPCODE_SET_UPDATE
        case SET_UPDATE: {
            vinfo_t *err;
            vinfo_t *iterable;
            vinfo_t *set;
            iterable = NTOP(1);
            set = NTOP(oparg + 1);
            err = psyco_generic_call(po, _PySet_Update, CfCommonIntBoolOrError,
                                     "vv", set, iterable);
            if (err == NULL) {
                break;
            }
            else {
                vinfo_decref(err, po);
            }
            POP(iterable);
            vinfo_decref(iterable, po);
            goto fine;
        }
#endif

        case BUILD_SET: {
            vinfo_t *err;
            vinfo_t *set;
            int i;
            set = PsycoSet_New(po);
            if (set == NULL) {
                break;
            }
            for (i = oparg; i > 0; i--) {
                err = PsycoSet_Add(po, set, NTOP(i)) ? VINFO_OK : NULL;
                if (err == NULL) {
                    break;
                }
            }
            if (i > 0) {
                vinfo_decref(set, po);
                break;
            }
            POP_DECREF_N(oparg);
            Psyco_AssertType(po, set, &PySet_Type);
            PUSH(set);
            goto fine;
        }

#if LE_HAS_OPCODE_BUILD_SET_UNPACK
        case BUILD_SET_UNPACK: {
            vinfo_t *err;
            vinfo_t *sum;
            int i;
            sum = psyco_generic_call(po, PySet_New, CfCommonNewRefPyObject,
                                     "l", 0L);
            if (sum == NULL) {
                break;
            }
            for (i = oparg; i > 0; i--) {
                err = psyco_generic_call(po, _PySet_Update,
                                         CfCommonIntBoolOrError, "vv", sum,
                                         NTOP(i));
                if (err == NULL) {
                    break;
                }
                vinfo_decref(err, po);
            }
            if (i > 0) {
                vinfo_decref(sum, po);
                break;
            }
            POP_DECREF_N(oparg);
            Psyco_AssertType(po, sum, &PySet_Type);
            PUSH(sum);
            goto fine;
        }
#endif

        case BUILD_MAP: {
            vinfo_t *err;
            vinfo_t *map;
            int i;
#if LE_HAS_OPCODE_DICT_MERGE
            if (oparg == 0 && forwards_local_dict(po->pr.co, next_instr)) {
                PUSH(PsycoDict_PendingEmpty());
                goto fine;
            }
#endif
            {
                vinfo_t *keys[PsycoDict_SHAPED_MAX];
                vinfo_t *values[PsycoDict_SHAPED_MAX];
                for (i = 0; i < oparg && i < PsycoDict_SHAPED_MAX; i++) {
                    keys[i] = NTOP(2 * (oparg - i));
                    values[i] = NTOP(2 * (oparg - i) - 1);
                }
                map = oparg <= PsycoDict_SHAPED_MAX
                          ? PsycoDict_ShapedDisplay(po, keys, values, oparg)
                          : NULL;
                if (map != NULL) {
                    POP_DECREF_N(2 * oparg);
                    PUSH(map);
                    goto fine;
                }
            }
            for (i = oparg; i > 0; i--)
                if (!PsycoDict_KeyTypesKnown(po, NTOP(2 * i)))
                    break;
            if (i > 0)
                break;
            map = PsycoDict_NewTable(po, oparg);
            if (map != NULL) {
                for (i = oparg; i > 0; i--)
                    if (!PsycoDict_TableStore(po, map, NTOP(2 * i),
                                              NTOP(2 * i - 1)))
                        break;
                if (i > 0) {
                    vinfo_decref(map, po);
                    break;
                }
                POP_DECREF_N(2 * oparg);
                PUSH(map);
                goto fine;
            }
            if (PycException_Occurred(po))
                break;
            map = _PsycoDict_NewPresized(po, (Py_ssize_t)oparg);
            if (map == NULL) {
                break;
            }
            for (i = oparg; i > 0; i--) {
                err = psyco_generic_call(po, PyDict_SetItem, CfCommonIntZeroOk,
                                         "vvv", map, NTOP(2 * i),
                                         NTOP(2 * i - 1));
                if (err == NULL) {
                    break;
                }
            }
            if (i > 0) {
                vinfo_decref(map, po);
                break;
            }
            POP_DECREF_N(2 * oparg);
            PUSH(map);
            goto fine;
        }

#if LE_HAS_OPCODE_BUILD_MAP_UNPACK
        case BUILD_MAP_UNPACK: {
            vinfo_t *err;
            vinfo_t *sum;
            int i;
            sum = PsycoDict_New(po);
            if (sum == NULL) {
                break;
            }
            for (i = oparg; i > 0; i--) {
                err = psyco_generic_call(po, cimpl_build_map_unpack,
                                         CfCommonIntBoolOrError, "vv", sum,
                                         NTOP(i));
                if (err == NULL) {
                    break;
                }
                vinfo_decref(err, po);
            }
            if (i > 0) {
                vinfo_decref(sum, po);
                break;
            }
            POP_DECREF_N(oparg);
            Psyco_AssertType(po, sum, &PyDict_Type);
            PUSH(sum);
            goto fine;
        }
#endif

#if LE_HAS_OPCODE_BUILD_MAP_UNPACK_WITH_CALL
        case BUILD_MAP_UNPACK_WITH_CALL: {
            vinfo_t *err;
            vinfo_t *sum;
            int i;
            /* the types PsycoDict_MergeEmpty reads, promoted first */
            for (i = oparg; i > 0; i--)
                if (Psyco_NeedType(po, NTOP(i)) == NULL)
                    break;
            if (i > 0)
                break;
            sum = PsycoDict_New(po);
            if (sum == NULL) {
                break;
            }
            for (i = oparg; i > 0; i--) {
                int empty = PsycoDict_MergeEmpty(po, sum, NTOP(i));
                if (empty < 0)
                    break;
                if (empty > 0)
                    continue;
                err = psyco_generic_call(
                    po, cimpl_dict_merge, CfCommonIntBoolOrError, "vvv", sum,
                    NTOP(i), named_callable(NTOP(2 + oparg)));
                if (err == NULL) {
                    break;
                }
                vinfo_decref(err, po);
            }
            if (i > 0) {
                vinfo_decref(sum, po);
                break;
            }
            POP_DECREF_N(oparg);
            Psyco_AssertType(po, sum, &PyDict_Type);
            PUSH(sum);
            goto fine;
        }
#endif

#if LE_HAS_OPCODE_DICT_UPDATE
        case DICT_UPDATE:
            x = psyco_generic_call(po, cimpl_dict_update,
                                   CfCommonIntBoolOrError, "vv",
                                   NTOP(oparg + 1), TOP());
            if (x == NULL)
                break;
            vinfo_decref(x, po);
            POP_DECREF();
            goto fine;
#endif

#if LE_HAS_OPCODE_DICT_MERGE
        /* an error names the callable: under the arguments, and under
           its NULL too where CALLABLE_UNDER_NULL */
        case DICT_MERGE: {
            int empty;
            vinfo_t **kwvalues;
            PyObject *names = shaped_keywords(TOP(), &kwvalues);
            /* a shaped dict's str keys merged into none: the call's
               pending keywords */
            if (names != NULL &&
                (x = NTOP(oparg + 1),
                 PsycoDict_PendingNames(x, &kwvalues) != NULL) &&
                PyTuple_GET_SIZE(PsycoDict_PendingNames(x, &kwvalues)) == 0) {
                shaped_keywords(TOP(), &kwvalues);
                x = PsycoDict_PendingKeywords(names, kwvalues);
                vinfo_decref(NTOP(oparg + 1), po);
                stack_a[po->pr.stack_level - (oparg + 1)] = x;
                POP_DECREF();
                goto fine;
            }
            empty = PsycoDict_MergeEmpty(po, NTOP(oparg + 1), TOP());
            if (empty < 0)
                break;
            if (empty == 0) {
                x = psyco_generic_call(
                    po, cimpl_dict_merge, CfCommonIntBoolOrError, "vvv",
                    NTOP(oparg + 1), TOP(),
                    named_callable(
                        NTOP(oparg + 3 + LE_HAS_CALLABLE_UNDER_NULL)));
                if (x == NULL)
                    break;
                vinfo_decref(x, po);
            }
            POP_DECREF();
            goto fine;
        }
#endif

        case MAP_ADD: {
            vinfo_t *err;
            vinfo_t *key;
            vinfo_t *map;
            vinfo_t *value;
#if LE_HAS_MAP_ADD_VALUE_ON_TOP
            value = NTOP(1);
            key = NTOP(2);
#else
            key = NTOP(1);
            value = NTOP(2);
#endif
            map = NTOP(oparg + 2);
            err = psyco_generic_call(po, PyDict_SetItem, CfCommonIntZeroOk,
                                     "vvv", map, key, value);
            if (err == NULL) {
                break;
            }
#if LE_HAS_MAP_ADD_VALUE_ON_TOP
            POP(value);
#endif
            POP(key);
#if LE_HAS_MAP_ADD_VALUE_ON_TOP
            vinfo_decref(value, po);
#else
            POP(value);
#endif
            vinfo_decref(key, po);
#if !LE_HAS_MAP_ADD_VALUE_ON_TOP
            vinfo_decref(value, po);
#endif
            goto fine;
        }

        case BUILD_SLICE: {
            vinfo_t *slice;
            vinfo_t *start;
            vinfo_t *step;
            vinfo_t *stop;
            if (oparg == 3) {
                step = NTOP(1);
                stop = NTOP(2);
                start = NTOP(3);
                slice = PsycoSlice_New(start, stop, step);
                POP(step);
                POP(stop);
                POP(start);
                vinfo_decref(step, po);
                vinfo_decref(stop, po);
                vinfo_decref(start, po);
                PUSH(slice);
                goto fine;
            }
            else {
                stop = NTOP(1);
                start = NTOP(2);
                slice = PsycoSlice_New(start, stop, NULL);
                POP(stop);
                POP(start);
                vinfo_decref(stop, po);
                vinfo_decref(start, po);
                PUSH(slice);
                goto fine;
            }
        }

        case FORMAT_VALUE: {
            PyObject *(*conv_fn)(PyObject *) = NULL;
            int which_conversion = oparg & 0x3; /* FVC_MASK */
            int have_fmt_spec = (oparg & 0x4) != 0;
            vinfo_t *fmt_spec = have_fmt_spec ? TOP() : NULL;
            vinfo_t *value = NTOP(1 + have_fmt_spec);
            vinfo_t *result;
            /* a class's own method is called directly */
            if (Psyco_NeedType(po, value) == NULL)
                break;
            switch (which_conversion) {
                case 0x0: /* FVC_NONE */
                    break;
                case 0x1: /* FVC_STR */
                    conv_fn = PyObject_Str;
                    break;
                case 0x2: /* FVC_REPR */
                    conv_fn = PyObject_Repr;
                    break;
                case 0x3: /* FVC_ASCII */
                    conv_fn = PyObject_ASCII;
                    break;
            }
            if (conv_fn == PyObject_Str)
                value = PsycoObject_Str(po, value);
            else if (conv_fn == PyObject_Repr)
                value = PsycoObject_Repr(po, value);
            else if (conv_fn != NULL)
                value = psyco_generic_call(po, conv_fn, CfCommonNewRefPyObject,
                                           "v", value);
            else
                vinfo_incref(value);
            if (value == NULL)
                break;
            if (fmt_spec == NULL &&
                Psyco_KnownType(value) == &PyUnicode_Type) {
                result = value;
            }
            else {
                result = PsycoObject_Format(po, value, fmt_spec);
                vinfo_decref(value, po);
                if (result == NULL)
                    break;
            }
            POP_DECREF_N(1 + have_fmt_spec);
            PUSH(result);
            goto fine;
        }

        /* the conversion FORMAT_VALUE's argument has, on its own */
        case CONVERT_VALUE: {
            PyObject *(*conv_fn)(PyObject *) = oparg == 1   ? PyObject_Str
                                               : oparg == 2 ? PyObject_Repr
                                                            : PyObject_ASCII;
            if (Psyco_NeedType(po, TOP()) == NULL)
                break;
            if (conv_fn == PyObject_Str)
                x = PsycoObject_Str(po, TOP());
            else if (conv_fn == PyObject_Repr)
                x = PsycoObject_Repr(po, TOP());
            else
                x = psyco_generic_call(po, conv_fn, CfCommonNewRefPyObject,
                                       "v", TOP());
            if (x == NULL)
                break;
            POP_DECREF();
            PUSH(x);
            goto fine;
        }

        case UNPACK_SEQUENCE: {
            int i;
            void *cimpl_unpack;
            PyTypeObject *vtp;

            v = TOP();
            /* started on an iterator (unpack_iterated) */
            if (unpacked_so_far(po) != NULL) {
                if (!unpack_iterated(po, oparg))
                    break;
                goto fine;
            }
            vtp = Psyco_NeedType(po, v);
            if (vtp == NULL)
                break;

            if (vtp == &PyTuple_Type) {
                vinfo_t *view;
                int known;
                /* a compact tuple dropped here, taken back where the
                   frame alone holds it */
                if (PsycoInstance_IsCompact(v)) {
                    x = psyco_take_back(po, v);
                    if (x == NULL)
                        break;
                    POP_DECREF();
                    PUSH(x);
                    v = x;
                }
                known = PsycoTuple_CompactItems(po, v, &view);
                if (known < 0)
                    break;
                if (known > 0) {
                    PsycoTuple_CompactDone(po, v);
                    if (PsycoTuple_Load(view) != oparg) {
                        vinfo_decref(view, po);
                        goto unpack_generic;
                    }
                    POP_DECREF();
                    for (i = oparg; i--;) {
                        w = PsycoTuple_GET_ITEM(view, i);
                        vinfo_incref(w);
                        PUSH(w);
                    }
                    vinfo_decref(view, po);
                    goto fine;
                }
                /* shortcut: is this a virtual tuple?
                             of the correct length? */
                if (PsycoTuple_Load(v) != oparg) {
                    /* No, fall back to the default path:
                       load the size, compare it with oparg,
                       and if they match proceed by loading the
                       tuple item by item into the stack. */
                    vinfo_t *vsize;
                    vsize = psyco_get_const(po, v, FIX_size);
                    if (vsize == NULL)
                        break;

                    /* check the size */
                    cc = integer_cmp_i(po, vsize, oparg, Py_NE);
                    if (cc == CC_ERROR)
                        break;
                    if (runtime_condition_f(po, cc))
                        goto unpack_generic; /* which raises ceval's
                                                error */

                    /* make sure the tuple data is loaded */
                    for (i = oparg; i--;) {
                        w = psyco_get_nth_const(po, v, TUPLE_ob_item, i);
                        if (w == NULL)
                            break;
                    }
                    if (i >= 0)
                        break;
                }
                /* a tuple made by C code and dropped here, taken back
                   where the frame alone holds it */
                if (is_runtime(v->source)) {
                    vinfo_setitem(po, v, iFIX_SIZE,
                                  vinfo_new(CompileTime_New(oparg)));
                    x = psyco_take_back(po, v);
                    if (x == NULL)
                        break;
                    POP_DECREF();
                    PUSH(x);
                    v = x;
                }
                /* copy the tuple items into the stack */
                POP(v);
                for (i = oparg; i--;) {
                    w = PsycoTuple_GET_ITEM(v, i);
                    vinfo_incref(w);
                    PUSH(w);
                    /* in case the tuple is freed while its items
                       are still in use: */
                    need_reference(po, w);
                }
                vinfo_decref(v, po);
                goto fine;
            }

            if (vtp == &PyList_Type) {
                /* a virtual or compact list's items, as they are */
                vinfo_array_t *array = array_new(oparg);
                int known = PsycoList_Unpack(po, v, oparg, array);
                if (known != 0) {
                    if (known < 0) {
                        array_delete(array, po);
                        break;
                    }
                    POP_DECREF();
                    for (i = oparg; i--;) PUSH(array->items[i]);
                    array_release(array);
                    goto fine;
                }
                array_delete(array, po);
                cimpl_unpack = cimpl_unpack_list;
            }
            else {
                /* any other iterable (a dict's message differs: ceval's) */
                getiterfunc iter = NULL;
                int known = 0;
                if (oparg >= 2 && vtp != &PyDict_Type) {
                    known =
                        Psyco_TypeSlot(po, vtp, &vtp->tp_iter, (void **)&iter);
                    if (known < 0)
                        break;
                }
                if (known > 0 && iter != NULL) {
                    if (!unpack_iterated(po, oparg))
                        break;
                    goto fine;
                }
            unpack_generic:
                cimpl_unpack = cimpl_unpack_iterable;
            }

            {
                vinfo_array_t *array = array_new(oparg);
                if (!psyco_generic_call(po, cimpl_unpack, CfCommonIntZeroOk,
                                        "vlA", v, (long)oparg, array)) {
                    array_release(array);
                    break;
                }
                POP_DECREF();
                for (i = oparg; i--;) PUSH(array->items[i]);
                array_release(array);
                goto fine;
            }
        }

        case UNPACK_EX: {
            int i, before = oparg & 0xFF,
                   total = 1 + (oparg & 0xFF) + (oparg >> 8);
            vinfo_array_t *array = array_new(total);
            if (!psyco_generic_call(po, cimpl_unpack_ex, CfCommonIntZeroOk,
                                    "vlA", TOP(), (long)oparg, array)) {
                array_release(array);
                break;
            }
            Psyco_AssertType(po, array->items[before], &PyList_Type);
            POP_DECREF();
            for (i = total; i--;) PUSH(array->items[i]);
            array_release(array);
            goto fine;
        }

        case BUILD_CONST_KEY_MAP: {
            /* oparg values, then a constant tuple of keys on top */
            int i;
            PyObject *keys;
            if (!is_compiletime(TOP()->source) ||
                !PyTuple_CheckExact(
                    keys =
                        (PyObject *)CompileTime_Get(TOP()->source)->value) ||
                PyTuple_GET_SIZE(keys) != oparg) {
                PycException_SetString(
                    po, PyExc_SystemError,
                    "bad BUILD_CONST_KEY_MAP keys argument");
                break;
            }
            if (oparg <= PsycoDict_SHAPED_MAX) {
                vinfo_t *kv[PsycoDict_SHAPED_MAX];
                vinfo_t *values[PsycoDict_SHAPED_MAX];
                for (i = 0; i < oparg; i++) {
                    kv[i] = vinfo_new(
                        CompileTime_New((long)PyTuple_GET_ITEM(keys, i)));
                    values[i] = NTOP(oparg + 1 - i);
                }
                v = PsycoDict_ShapedDisplay(po, kv, values, oparg);
                for (i = 0; i < oparg; i++) vinfo_decref(kv[i], po);
                if (v != NULL) {
                    for (i = oparg + 1; i--;) POP_DECREF();
                    PUSH(v);
                    goto fine;
                }
            }
            v = _PsycoDict_NewPresized(po, oparg);
            if (v == NULL)
                break;
            for (i = oparg; i > 0; i--)
                if (!PsycoDict_SetItemC(
                        po, v, PyTuple_GET_ITEM(keys, oparg - i), NTOP(i + 1)))
                    break;
            if (i > 0) {
                vinfo_decref(v, po);
                break;
            }
            for (i = oparg + 1; i--;) POP_DECREF();
            PUSH(v);
            goto fine;
        }

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    return ended;
}

/* jumps */
static int
compile_jumps(PsycoObject *po, int opcode, int oparg, int target,
              int *next_instr_io, mergepoint_t **mp_io, int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *x;
    condition_code_t cc;
    int next_instr = *next_instr_io;
    mergepoint_t *mp = *mp_io;
    int ended;

    switch (opcode) {
        case JUMP_FORWARD:
        case JUMP_ABSOLUTE:
        case JUMP_BACKWARD:
        case JUMP_BACKWARD_NO_INTERRUPT: {
            JUMPTO(target);
            JUMPED();
        }

        case POP_JUMP_IF_FALSE:
            x = truth_of_top(po);
            if (x == NULL)
                break;
            cc = integer_non_null(po, x);
            vinfo_decref(x, po);
            if (cc == CC_ERROR)
                break;
            JUMP_IF_CC(INVERT_CC(cc), JUMPTO(target), 1, 1);
            POP_DECREF();
            goto fine;

        case POP_JUMP_IF_TRUE:
            x = truth_of_top(po);
            if (x == NULL)
                break;
            cc = integer_non_null(po, x);
            vinfo_decref(x, po);
            if (cc == CC_ERROR)
                break;
            JUMP_IF_CC(cc, JUMPTO(target), 1, 1);
            POP_DECREF();
            goto fine;

        case POP_JUMP_IF_NONE:
        case POP_JUMP_IF_NOT_NONE: {
            vinfo_t *cond = NTOP(1);
            vinfo_t *none = psyco_vi_None();
            condition_code_t cc = PsycoObject_Is(po, cond, none);
            vinfo_decref(none, po);
            if (cc == CC_ERROR)
                break;
            if (opcode == POP_JUMP_IF_NOT_NONE)
                cc = INVERT_CC(cc);
            JUMP_IF_CC(cc, JUMPTO(target), 1, 1);
            POP(cond);
            vinfo_decref(cond, po);
            goto fine;
        }

        case JUMP_IF_FALSE_OR_POP:
            x = PsycoObject_IsTrue(po, TOP());
            if (x == NULL)
                break;
            cc = integer_non_null(po, x);
            vinfo_decref(x, po);
            if (cc == CC_ERROR)
                break;
            JUMP_IF_CC(INVERT_CC(cc), JUMPTO(target), 0, 1);
            POP_DECREF();
            goto fine;

        case JUMP_IF_TRUE_OR_POP:
            x = PsycoObject_IsTrue(po, TOP());
            if (x == NULL)
                break;
            cc = integer_non_null(po, x);
            vinfo_decref(x, po);
            if (cc == CC_ERROR)
                break;
            JUMP_IF_CC(cc, JUMPTO(target), 0, 1);
            POP_DECREF();
            goto fine;

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    *mp_io = mp;
    return ended;
}

/* GET_YIELD_FROM_ITER in a plain generator: what yield from iterates, a
   new reference, 'o' itself if it is a generator, or a coroutine where
   'iterable_coro' (a types.coroutine generator's body) */
static PyObject *
cimpl_yield_from_iter(PyObject *o, long iterable_coro)
{
    if (PyCoro_CheckExact(o) && !iterable_coro) {
        PyErr_SetString(PyExc_TypeError, LE_MSG_YIELD_FROM_COROUTINE);
        return NULL;
    }
    if (PyGen_CheckExact(o) || PyCoro_CheckExact(o)) {
        Py_INCREF(o);
        return o;
    }
    return PyObject_GetIter(o);
}

#if LE_HAS_OPCODE_CLEANUP_THROW
/* CLEANUP_THROW: the value of 'exc', a StopIteration, a new reference */
static PyObject *
cimpl_stop_iteration_value(PyObject *exc)
{
    PyObject *v = ((PyStopIterationObject *)exc)->value;
    Py_INCREF(v);
    return v;
}
#endif

static int
start_directly(PsycoObject *po, int depth, bool drop);
#if LE_HAS_OPCODE_YIELD_FROM
static void
pause_virtual(PsycoObject *po, int place);
#endif

/* iterators and for loops */
static int
compile_iteration(PsycoObject *po, int opcode, int oparg, int target,
                  int *next_instr_io, mergepoint_t **mp_io,
                  int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *v, *x;
    int next_instr = *next_instr_io;
    mergepoint_t *mp = *mp_io;
    int ended;

    switch (opcode) {
        case GET_AITER: {
            unaryfunc getter = NULL, anext = NULL;
            vinfo_t *obj = TOP(), *iter;
            PyTypeObject *type, *tp_iter;
            int known;
            type = Psyco_NeedType(po, obj);
            if (type == NULL)
                break;
            if (type->tp_as_async != NULL) {
                known = Psyco_TypeSlot(po, type, &type->tp_as_async->am_aiter,
                                       (void **)&getter);
                if (known < 0)
                    break;
                if (known == 0) {
                    iter = psyco_generic_call(
                        po, cimpl_get_aiter, CfCommonNewRefPyObject, "v", obj);
                    if (iter == NULL)
                        break;
                    POP_DECREF();
                    PUSH(iter);
                    goto fine;
                }
            }
            if (getter == NULL) {
                PycException_SetTypeFormat(po, PyExc_TypeError,
                                           LE_MSG_ASYNC_FOR_NO_AITER, NULL,
                                           type, NULL);
                break;
            }
            iter = Psyco_META1(po, getter, CfCommonNewRefPyObject, "v", obj);
            if (iter == NULL)
                break;
            tp_iter = Psyco_KnownType(iter);
            known = tp_iter != NULL;
            if (known && tp_iter->tp_as_async != NULL) {
                known = Psyco_TypeSlot(po, tp_iter,
                                       &tp_iter->tp_as_async->am_anext,
                                       (void **)&anext);
                if (known < 0) {
                    vinfo_decref(iter, po);
                    break;
                }
            }
            if (!known) {
                if (!psyco_generic_call(po, cimpl_check_aiter,
                                        CfCommonIntZeroOk, "v", iter)) {
                    vinfo_decref(iter, po);
                    break;
                }
            }
            else if (anext == NULL) {
                PycException_SetTypeFormat(po, PyExc_TypeError,
                                           LE_MSG_ASYNC_FOR_AITER_NO_ANEXT,
                                           NULL, tp_iter, NULL);
                vinfo_decref(iter, po);
                break;
            }
            POP_DECREF();
            PUSH(iter);
            goto fine;
        }

        /* where GET_ITER leaves an index or NULL above the iterator, the
           iterator is always a real one, so the index is NULL */
        case GET_ITER:
            /* a Python __iter__ may be inlined, its body returning into
               the instruction's end */
            po->pr.inline_tail =
                LE_INLINE_CONT_OP | LE_INLINE_CONT_GET_ITER | 1;
            po->pr.inline_op = (const void *)PsycoObject_GetIter;
            po->pr.inline_a = TOP();
            x = PsycoObject_GetIter(po, TOP());
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            if (x == NULL)
                break;
            POP_DECREF();
            PUSH(x);
            if (LE_HAS_GET_ITER_INDEX)
                PUSH(psyco_vi_Zero());
            goto fine;

        /* the index or NULL, then the iterator */
        case POP_ITER:
            POP_DECREF();
            POP_DECREF();
            goto fine;

        /* yield from, in a resumable plain generator
           (mergepoints.c:body_compilable): what it iterates. Of a type
           other than a coroutine's, PyObject_GetIter's, so that a class's
           __iter__ that is a generator function gives a pending one. */
        case GET_YIELD_FROM_ITER: {
            PyTypeObject *tp = Psyco_KnownType(TOP());
            if (tp != &PyGen_Type && (tp = Psyco_NeedType(po, TOP())) == NULL)
                break;
            if (tp != &PyGen_Type && tp != &PyCoro_Type) {
                x = PsycoObject_GetIter(po, TOP());
                if (x == NULL)
                    break;
                POP_DECREF();
                PUSH(x);
            }
            else if (tp == &PyCoro_Type) {
                x = psyco_generic_call(
                    po, cimpl_yield_from_iter, CfCommonNewRefPyObject, "vl",
                    TOP(),
                    (long)(po->pr.co->co_flags & CO_ITERABLE_COROUTINE));
                if (x == NULL)
                    break;
                POP_DECREF();
                PUSH(x);
            }
            if (LE_HAS_GET_ITER_INDEX)
                PUSH(psyco_vi_Zero());
            goto fine;
        }

#if LE_HAS_OPCODE_SEND
        /* its loop: the value on top is sent into the iterator under it,
           which yields, for the YIELD_VALUE after, which pauses the frame
           with the iterator under what it yielded, as ceval leaves it; or
           returns, going to the loop's end, where the iterator is popped
           (by END_SEND where there is one). Where GET_ITER leaves an index
           or NULL, a NULL is between the iterator and the value, as an
           await leaves it too. */
        case SEND: {
            vinfo_array_t *array = array_new(1);
            condition_code_t cc;
            bool yielded;
            int depth = LE_HAS_GET_ITER_INDEX ? 3 : 2;
            vinfo_t *iter = NTOP(depth);
            PyTypeObject *tp;
            if (psyco_generator_mode(po) == GENEXPR_INLINED) {
                /* in a generator compiled into its consumer's loop */
                int sent = psyco_knowntobe(TOP(), (long)Py_None)
                               ? psyco_gen_inline_send(po, iter, &v)
                               : 0;
                array_release(array);
                if (sent < 0)
                    break;
                if (sent == 2) {
                    POP_DECREF(); /* the value sent */
                    if (!LE_HAS_OPCODE_END_SEND)
                        POP_DECREF(); /* the iterator */
                    PUSH(v);
                    JUMPTO(target);
                    mp = psyco_next_merge_point(po->pr.merge_points,
                                                next_instr);
                    goto fine;
                }
                /* what it sends into isn't compiled in: it pauses as at
                   the yield after, which comes back here with the value
                   sent, and is made real there (psyfunc.c:
                   psyco_gen_inline_next) */
                po->pr.inlgen_place = psyco_gen_inline_yield_from_place(po);
                po->pr.inlgen_escape = 1;
                PycException_Raise(po, vinfo_new(VirtualTime_New(&EYield)),
                                   psyco_vi_None());
                break;
            }
            if (PsycoGenexpr_Check(iter)) {
                int start = psyco_coro_start(po, iter);
                if (start > 0) {
                    array_release(array);
                    start = start_directly(po, depth, !LE_HAS_OPCODE_END_SEND);
                    if (start < 0)
                        break;
                    if (start > 0)
                        goto fine; /* to the yield */
                    JUMPTO(target);
                    mp = psyco_next_merge_point(po->pr.merge_points,
                                                next_instr);
                    goto fine;
                }
                if (start < 0) {
                    array_release(array);
                    break;
                }
            }
            tp = Psyco_NeedType(po, iter);
            if (tp == NULL) {
                array_release(array);
                break;
            }
            if (tp == &PyGen_Type || tp == &PyCoro_Type)
                x = psyco_gen_send_status(po, iter, TOP(), array);
            else if (psyco_anext_check(iter))
                x = psyco_anext_send_status(po, iter, TOP(), array);
            else
                x = psyco_generic_call(po, le_iter_send,
                                       CfReturnTypeInt | CfPyErrIfNeg, "vvA",
                                       iter, TOP(), array);
            if (x == NULL) {
                array_release(array);
                break;
            }
            cc = integer_non_null(po, x);
            vinfo_decref(x, po);
            if (cc == CC_ERROR) {
                vinfo_decref(array->items[0], po);
                array_release(array);
                break;
            }
            yielded = runtime_condition_t(po, cc);
            POP_DECREF(); /* the value sent */
            if (!yielded && !LE_HAS_OPCODE_END_SEND)
                POP_DECREF(); /* the iterator */
            PUSH(array->items[0]);
            array_release(array);
            if (yielded)
                goto fine;
            JUMPTO(target);
            mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
            goto fine;
        }

        case END_SEND:
            POP(v);
            if (LE_HAS_GET_ITER_INDEX)
                POP_DECREF(); /* the NULL */
            POP_DECREF();     /* the iterator */
            PUSH(v);
            goto fine;
#endif

#if LE_HAS_OPCODE_YIELD_FROM
        /* yield from and await, in a resumable body: the value on top is
           sent into the iterator under it. What it yields pauses the frame
           as ceval's YIELD_FROM leaves it, at the instruction before, so
           that the resume is at the YIELD_FROM with the iterator on the
           stack; what it returns replaces the iterator. */
        case YIELD_FROM: {
            vinfo_array_t *array;
            vinfo_t *iter = NTOP(2);
            condition_code_t cc;
            PyTypeObject *tp;
            bool yielded;
            /* a paused body's entry (generators.h:le_gen_pause_t) */
            if (po->pr.resume_only)
                goto pause_at_yield_from;
            if (psyco_generator_mode(po) == GENEXPR_INLINED) {
                /* in a generator compiled into its consumer's loop, as
                   SEND: the send compiles what it sends into into the
                   loop too, whose yield pauses this one here, where
                   ceval runs YIELD_FROM again with the value sent */
                int sent = psyco_knowntobe(TOP(), (long)Py_None)
                               ? psyco_gen_inline_send(po, iter, &v)
                               : 0;
                if (sent < 0)
                    break;
                if (sent == 2) {
                    POP_DECREF(); /* the value sent */
                    POP_DECREF(); /* the iterator */
                    PUSH(v);
                    goto fine;
                }
                /* not compiled in: paused here, and made real at its next
                   step (psyfunc.c:psyco_gen_inline_next) */
                po->pr.inlgen_place = psyco_gen_inline_yield_from_place(po);
                po->pr.inlgen_escape = 1;
                PycException_Raise(po, vinfo_new(VirtualTime_New(&EYield)),
                                   psyco_vi_None());
                break;
            }
            if (PsycoGenexpr_Check(iter)) {
                int start = psyco_coro_start(po, iter);
                if (start > 0) {
                    start = start_directly(po, 2, true);
                    if (start < 0)
                        break;
                    if (start == 0)
                        goto fine;
                    goto pause_at_yield_from;
                }
                if (start < 0)
                    break;
            }
            tp = Psyco_NeedType(po, iter);
            if (tp == NULL)
                break;
            array = array_new(1);
            if (tp == &PyGen_Type || tp == &PyCoro_Type)
                x = psyco_gen_send_status(po, iter, TOP(), array);
            else if (psyco_anext_check(iter))
                x = psyco_anext_send_status(po, iter, TOP(), array);
            else
                x = psyco_generic_call(po, le_iter_send,
                                       CfReturnTypeInt | CfPyErrIfNeg, "vvA",
                                       iter, TOP(), array);
            if (x == NULL) {
                array_release(array);
                break;
            }
            cc = integer_non_null(po, x);
            vinfo_decref(x, po);
            if (cc == CC_ERROR) {
                vinfo_decref(array->items[0], po);
                array_release(array);
                break;
            }
            yielded = runtime_condition_t(po, cc);
            POP_DECREF(); /* the value sent */
            if (yielded) {
                PUSH(array->items[0]);
                array_release(array);
                goto pause_at_yield_from;
            }
            POP_DECREF(); /* the iterator */
            PUSH(array->items[0]);
            array_release(array);
            goto fine;

        pause_at_yield_from:
            if (psyco_generator_mode(po) == GENEXPR_BODY) {
                /* the value on top yielded; the value sent comes back to
                   the YIELD_FROM, as ceval runs it again; thrown into, the
                   inner is (yield_from_thrown) */
                int at = next_instr - LE_UNIT, jump, r, thrown;
                vinfo_t *sent;
                bool await_pause =
                    (po->pr.co->co_flags & CO_ASYNC_GENERATOR) != 0;
                if (!anext_made_real(po))
                    break;
                do {
                    if (!po->pr.resume_only && !pause_blocks(po, false)) {
                        r = -1;
                        break;
                    }
                    r = psyco_gen_yield(po, TOP(), &sent, await_pause);
                    po->pr.resume_only = 0;
                    if (r < 0)
                        break;
                    if (!pause_blocks(po, true)) {
                        if (r == 1)
                            vinfo_decref(sent, po);
                        r = -1;
                        break;
                    }
                    POP_DECREF();
                    if (r == 1) {
                        /* sent: the YIELD_FROM again */
                        PUSH(sent);
                        jump = at;
                        break;
                    }
                    thrown = yield_from_thrown(
                        po, r == 3 ? LE_GEN_THROW_IN : LE_RETURN_ERROR, TOP(),
                        next_instr, true, &jump);
                    r = thrown < 0 ? -1 : thrown == 1 ? 1 : 0;
                } while (thrown == 2);
                if (r < 0)
                    break;
                if (r > 0) {
                    JUMPTO(jump);
                    mp = psyco_next_merge_point(po->pr.merge_points,
                                                next_instr);
                }
                goto fine;
            }
            /* a coroutine's body run as a call */
            extra_assert(psyco_generator_mode(po) == GENEXPR_DIRECT);
            if (!yield_from_traced(po, next_instr - 2 * LE_UNIT))
                break;
            pause_virtual(po, next_instr - LE_UNIT);
            break;
        }
#endif

        case END_FOR:
            POP_DECREF();
            if (!LE_HAS_FOR_ITER_EXIT_PAST_POP_TOP &&
                !LE_HAS_FOR_ITER_EXIT_KEEPS_ITER)
                POP_DECREF();
            goto fine;

        case FOR_ITER: {
            /* a generator compiled into the loop */
            vinfo_t *iter = LE_HAS_GET_ITER_INDEX ? NTOP(2) : TOP();
            int inlined = psyco_gen_inline_next(po, iter, &v);
            if (inlined < 0)
                break;
            if (inlined == 0) {
                /* a Python __next__ may be inlined, its body returning
                   into the instruction's end */
                po->pr.inline_tail = LE_INLINE_CONT_ITER;
                po->pr.inline_op = (const void *)PsycoIter_Next;
                po->pr.inline_a = iter;
                v = PsycoIter_Next(po, iter);
                po->pr.inline_tail = 0;
                po->pr.inline_op = NULL;
            }
            if (inlined == 1 || (inlined == 0 && v != NULL)) {
                /* iterator not exhausted */
                PUSH(v);
            }
            else {
                if (inlined == 0) {
                    extra_assert(PycException_Occurred(po));
                    /* __next__'s body inlined: its end is the loop's */
                    if (PycException_Is(po, &EInline))
                        break;
                    /* catch PyExc_StopIteration */
                    v = PycException_Matches(po, PyExc_StopIteration);
                    if (runtime_NON_NULL_t(po, v) != true)
                        break; /* any other exception, or error in
                                  runtime_NON_NULL_t() */
                    PycException_Clear(po);
                }
                /* iterator ended normally */
                if (!LE_HAS_FOR_ITER_EXIT_KEEPS_ITER)
                    POP_DECREF();
                JUMPTO(target);
                mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
            }
            goto fine;
        }

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    *mp_io = mp;
    return ended;
}

/* calls */
/* The end of the CALL_* being compiled, with its result 'x': its 'pops'
   stack items go, 'x' is pushed and the eval_breaker test after a call is
   made. From the opcode, or from the main loop where an inlined body
   returns into its call (LOC_INLINE_CONT). False with an exception set. */
static bool
call_ended(PsycoObject *po, vinfo_t *x, int pops, int next_instr)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    while (pops--) /* args, callable, NULL */
        POP_DECREF();
    PUSH(x);
#if LE_HAS_BREAKER_SKIPPED_AFTER_LOAD_SPECIAL
    /* ceval doesn't test eval_breaker after the call that follows
       LOAD_SPECIAL (__enter__'s, __aenter__'s), so an interrupt
       landing there is raised inside the with block, whose
       __exit__ runs */
    {
        int call = po->pr.next_instr;
        if (le_prev(le_code(po->pr.co), &call).op == LOAD_SPECIAL)
            return true;
    }
#endif
    return breaker_after_call(po, next_instr);
}

static int
compile_calls(PsycoObject *po, int opcode, int oparg, int target,
              int *next_instr_io, mergepoint_t **mp_io, int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    PyCodeObject *co = po->pr.co;
    vinfo_t *x, *super_self;
    int next_instr = *next_instr_io;
    int ended, found, super_after, super_pop;
    bool super_null;
    /* some versions have no case that uses these */
    (void)co;

    switch (opcode) {
        /* the REPL's print: no value is left where it is
           CALL_INTRINSIC_1's, None */
        case PRINT_EXPR:
            if (!psyco_generic_call(po, cimpl_print_expr, CfCommonIntZeroOk,
                                    "v", TOP()))
                break;
            POP_DECREF();
#if !LE_HAS_OPCODE_PRINT_EXPR
            PUSH(psyco_vi_None());
#endif
            goto fine;

        /* an async generator's yield: its value left as it is, the
           yield returning it in its own context (generators.h:
           LE_GEN_AWAIT_PAUSE); only a body runs an async generator's
           code */
        case ASYNC_GEN_WRAP:
            extra_assert(psyco_generator_mode(po) == GENEXPR_BODY);
            goto fine;

#ifdef INTRINSIC_BUILD_FROZENSET
        /* frozenset() of a new set */
        case BUILD_FROZENSET:
            x = psyco_generic_call(
                po, cimpl_build_frozenset,
                CfCommonNewRefPyObject | CfNoPython | CfNoBlock, "v", TOP());
            if (x == NULL)
                break;
            POP_DECREF();
            Psyco_AssertType(po, x, &PyFrozenSet_Type);
            PUSH(x);
            goto fine;
#endif

#if LE_HAS_OPCODE_CALL_INTRINSIC_1
        /* a generator's PEP 479 handler */
        case STOPITERATION_ERROR: {
            int flags = po->pr.co->co_flags;
            extra_assert(flags & LE_BODY_FLAGS);
            x = psyco_generic_call(
                po, cimpl_stopiteration_error,
                CfCommonNewRefPyObject | CfNoPython, "vll", TOP(),
                (long)(flags & CO_ASYNC_GENERATOR
                           ? LE_MSG_ASYNC_GEN_STOP_ITERATION
                       : flags & CO_COROUTINE
                           ? LE_MSG_CORO_STOP_ITERATION
                           : LE_MSG_GENERATOR_STOP_ITERATION),
                (long)(flags & CO_ASYNC_GENERATOR
                           ? LE_MSG_ASYNC_GEN_STOP_ASYNC_ITERATION
                           : NULL));
            if (x == NULL)
                break;
            POP_DECREF();
            PUSH(x);
            goto fine;
        }
#endif

#ifdef INTRINSIC_ADD_CONDITIONAL_ANNOTATION
        /* module code's record of an annotation, which CPython's own
           intrinsic makes */
        case ADD_CONDITIONAL_ANNOTATION:
            x = psyco_generic_call(po, cimpl_add_conditional_annotation,
                                   CfCommonNewRefPyObject, "vv", NTOP(2),
                                   TOP());
            if (x == NULL)
                break;
            POP_DECREF_N(2);
            PUSH(x);
            goto fine;
#endif

#ifdef INTRINSIC_MATCH_CLASS_ISINSTANCE
        /* a class pattern with no arguments: isinstance, with
           _PyEval_MatchClass's error for a pattern that is not a class */
        case MATCH_CLASS_ISINSTANCE: {
            vinfo_t *is;
            PyTypeObject *tp_type = Psyco_NeedType(po, TOP());
            if (tp_type == NULL)
                break;
            if ((tp_type->tp_flags & Py_TPFLAGS_TYPE_SUBCLASS) == 0) {
                PycException_SetFormat(po, PyExc_TypeError,
                                       LE_MSG_MATCH_NOT_A_TYPE);
                break;
            }
            is = PsycoObject_IsInstance(po, NTOP(2), TOP());
            if (is == NULL)
                break;
            x = PsycoBool_FromZeroOrOne(po, is);
            vinfo_decref(is, po);
            POP_DECREF_N(2);
            PUSH(x);
            goto fine;
        }
#endif

        /* the bound method PRECALL would split is called as it
           is; KW_NAMES's names are read by its CALL. The frame's
           cells and free variables are in place before the code
           runs (frames.h:le_frame_start). */
        case PRECALL:
        case KW_NAMES:
        case COPY_FREE_VARS:
            goto fine;

        case CALL_METHOD:
        case CALL:
        case CALL_KW:
        case CALL_FUNCTION:
        case CALL_FUNCTION_KW:
        case CALL_FUNCTION_EX: {
            /* LOAD_METHOD pushes a function and its self, or the
               attribute and NULL beside it, as PUSH_NULL does beside
               other callables: the (NULL, callable) form, or
               (callable, NULL) where the callable is under its NULL.
               The function-and-self form also comes from elsewhere (a
               decorator, a with statement's exit). CALL_KW's and
               CALL_FUNCTION_KW's keyword names are on top; CALL's are its
               KW_NAMES's. CALL_FUNCTION_EX finds its own. */
            le_code_t c = le_code(co);
            int stack_to_pop, pops, null = 0;
            bool kw = opcode == CALL_KW || opcode == CALL_FUNCTION_KW;
            bool ex = opcode == CALL_FUNCTION_EX;
            PyObject *kwnames = NULL;
            vinfo_t **callable_at = NULL;
            if (opcode == CALL_METHOD || opcode == CALL || opcode == CALL_KW) {
                null = psyco_knowntobe(
                    NTOP(oparg + 1 + kw + !LE_HAS_CALLABLE_UNDER_NULL), 0);
                /* else a self, counted as the first argument */
                oparg += !null;
            }
            if (!ex)
                callable_at =
                    STACK_POINTER() -
                    (oparg + 1 + kw + (null && LE_HAS_CALLABLE_UNDER_NULL));
            if (!ex && !kw && (oparg == 0 || oparg == 2)) {
                /* super, its NULL if it has one, and its arguments */
                found = super_call_known(
                    po, callable_at, STACK_POINTER() - oparg, oparg,
                    next_instr, &x, &super_self, &super_null, &super_after);
                if (found < 0)
                    break;
                super_pop = 1 + null + oparg;
                if (found)
                    goto super_known;
            }
#if LE_HAS_OPCODE_CALL
            if (opcode == CALL)
                kwnames = call_kwnames(co, po->pr.next_instr);
#endif
            po->pr.call_site = le_place(c, po->pr.next_instr) + 1;
            /* a Python function called here may be inlined, its body
               returning into this instruction's end (call_ended) */
            pops = null + (ex ? call_ex_pops(oparg) : oparg + 1 + kw);
            po->pr.inline_tail = LE_INLINE_CONT_CALL | pops;
            po->pr.main_call_kept = STACK_LEVEL() - pops;
            po->pr.main_call_pops = pops;
            /* f(*a, **d) makes its arguments first (ex_direct_call) */
            if (!ex)
                po->pr.main_call = po->pr.inline_depth + 1;
            if (ex)
                x = psyco_ext_do_call_ex(po, oparg, STACK_POINTER(),
                                         &stack_to_pop);
            else
                x = psyco_ext_do_calls(po, oparg, kw, kwnames, *callable_at,
                                       STACK_POINTER(), &stack_to_pop);
            end_call_site(po);
            if (x == NULL)
                break;
            extra_assert(stack_to_pop + null == pops);
            if (!call_ended(po, x, pops, next_instr))
                break;
            goto fine;
        }

        /* super().name, the call and the load in one step, as
           LOAD_SUPER_ATTR: the load's place may have been a merge point */
        super_known:
            while (super_pop--) POP_DECREF();
            if (super_null)
                PUSH_WITH_NULL(x);
            else
                PUSH(x);
            if (super_self != NULL)
                PUSH(super_self);
            next_instr = super_after;
            *mp_io = psyco_next_merge_point(po->pr.merge_points, next_instr);
            goto fine;

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    return ended;
}

/* whether coroutine 'coro' is awaiting something, as _PyGen_yf (not
   exported) tells: paused just before a YIELD_FROM, or where the frame
   is on the coroutine, at a yield whose resume is after an await */
static int
coro_awaits(PyGenObject *coro)
{
    le_gen_words_t *w = le_gen_words_of((PyObject *)coro);
    /* ours: by its yield's record, or ceval's frame where it was handed
       off, whatever CPython's view says */
    if (w != NULL) {
        int state = le_gen_state(w->call);
        return (state == LE_GEN_SUSPENDED || state == LE_GEN_HANDED_OFF) &&
               le_gen_awaits(w);
    }
#if LE_HAS_INTERPRETER_FRAME
#ifdef FRAME_STATE_SUSPENDED
    return coro->gi_frame_state == FRAME_SUSPENDED_YIELD_FROM;
#else
    le_frame_t *f =
        (le_frame_t *)((char *)coro + offsetof(PyGenObject, gi_iframe));
    PyCodeObject *co = LE_FRAME_CODE(f);
    int at;
    le_instr_t in;
    if (coro->gi_frame_state >= FRAME_CLEARED ||
        coro->gi_frame_state == FRAME_CREATED)
        return 0;
    at = (int)((char *)LE_FRAME_PLACE(f) - (char *)_PyCode_CODE(co)) + LE_UNIT;
    if (at < 0 || at >= le_code(co).size)
        return 0;
    in = le_instr(le_code(co), at);
    return in.op == RESUME && in.arg >= 2;
#endif
#else
    PyFrameObject *f = coro->gi_frame;
    const unsigned char *code;
    if (f == NULL || f->f_lasti < 0)
        return 0;
#if !LE_HAS_FRAME_STATE
    if (f->f_stacktop == NULL)
        return 0;
#endif
    code = (const unsigned char *)PyBytes_AS_STRING(f->f_code->co_code);
    return code[(LE_HAS_LASTI_IN_INSTRUCTIONS ? f->f_lasti * LE_UNIT
                                              : f->f_lasti) +
                LE_UNIT] == YIELD_FROM;
#endif
}

/* a generator made by a types.coroutine function */
static inline int
is_iterable_coroutine(PyObject *o)
{
#if LE_HAS_INTERPRETER_FRAME
    return PyGen_CheckExact(o) &&
           (LE_FRAME_CODE(
                (le_frame_t *)((char *)o + offsetof(PyGenObject, gi_iframe)))
                ->co_flags &
            CO_ITERABLE_COROUTINE);
#else
    return PyGen_CheckExact(o) &&
           (((PyCodeObject *)((PyGenObject *)o)->gi_code)->co_flags &
            CO_ITERABLE_COROUTINE);
#endif
}

/* which await GET_AWAITABLE at 'at' (with argument 'oparg') is, for its
   error, as ceval's format_awaitable_error tells: 1 that of __aenter__'s
   result, 2 that of __aexit__'s, 0 another */
static int
awaitable_kind(le_code_t c, int at, int oparg)
{
#if LE_HAS_AWAIT_ERROR_BY_ARG
    (void)c;
    (void)at;
    return oparg;
#else
    int prev = le_prev(c, &at).op;
    (void)oparg;
    if (prev == BEFORE_ASYNC_WITH)
        return 1;
#if LE_HAS_OPCODE_WITH_CLEANUP_START
    return prev == WITH_CLEANUP_START ? 2 : 0;
#else
    if (prev == WITH_EXCEPT_START ||
        (prev == CALL_FUNCTION && le_prev(c, &at).op == DUP_TOP))
        return 2;
    return 0;
#endif
#endif
}

/* GET_ANEXT's kind of await: _PyCoro_GetAwaitableIter's alone, without
   GET_AWAITABLE's test of a coroutine awaiting already */
#define AWAITABLE_ITER 3

/* GET_AWAITABLE: what awaiting 'o' iterates, a new reference, as
   _PyCoro_GetAwaitableIter (not exported) makes it and ceval checks it;
   'kind' as awaitable_kind gives it, or AWAITABLE_ITER */
static PyObject *
cimpl_get_awaitable(PyObject *o, long kind)
{
    PyTypeObject *t = Py_TYPE(o);
    unaryfunc getter;
    PyObject *res;
    if (PyCoro_CheckExact(o) || is_iterable_coroutine(o)) {
        if (kind != AWAITABLE_ITER && PyCoro_CheckExact(o) &&
            coro_awaits((PyGenObject *)o)) {
            PyErr_SetString(PyExc_RuntimeError, LE_MSG_CORO_AWAITED_ALREADY);
            return NULL;
        }
        Py_INCREF(o);
        return o;
    }
    getter = t->tp_as_async != NULL ? t->tp_as_async->am_await : NULL;
    if (getter == NULL) {
        PyErr_Format(PyExc_TypeError,
                     kind == 1   ? LE_MSG_AWITH_ENTER_NOT_AWAITABLE
                     : kind == 2 ? LE_MSG_AWITH_EXIT_NOT_AWAITABLE
                                 : LE_MSG_AWAIT_NOT_AWAITABLE,
                     t->tp_name);
        return NULL;
    }
    res = getter(o);
    if (res == NULL)
        return NULL;
    if (PyCoro_CheckExact(res) || is_iterable_coroutine(res)) {
#ifdef LE_MSG_AWAIT_RETURNED_COROUTINE_QUALIFIED
        PyErr_Format(PyExc_TypeError,
                     LE_MSG_AWAIT_RETURNED_COROUTINE_QUALIFIED, t);
#else
        PyErr_SetString(PyExc_TypeError, LE_MSG_AWAIT_RETURNED_COROUTINE);
#endif
        Py_DECREF(res);
        return NULL;
    }
    if (!PyIter_Check(res)) {
#ifdef LE_MSG_AWAIT_NON_ITERATOR_QUALIFIED
        PyErr_Format(PyExc_TypeError, LE_MSG_AWAIT_NON_ITERATOR_QUALIFIED, t,
                     Py_TYPE(res));
#else
        PyErr_Format(PyExc_TypeError, LE_MSG_AWAIT_NON_ITERATOR,
                     Py_TYPE(res)->tp_name);
#endif
        Py_DECREF(res);
        return NULL;
    }
    return res;
}

/* GET_ANEXT, as ceval's (_PyEval_GetANext): what awaiting the async
   iterator's __anext__() iterates, a new reference */
static PyObject *
cimpl_get_anext(PyObject *aiter)
{
    PyTypeObject *type = Py_TYPE(aiter);
    unaryfunc getter =
        type->tp_as_async != NULL ? type->tp_as_async->am_anext : NULL;
    PyObject *next_iter, *awaitable, *exc, *val, *tb;
    if (PyAsyncGen_CheckExact(aiter))
        return getter(aiter);
    if (getter == NULL) {
        PyErr_Format(PyExc_TypeError, LE_MSG_ASYNC_FOR_NO_ANEXT,
                     type->tp_name);
        return NULL;
    }
    next_iter = getter(aiter);
    if (next_iter == NULL)
        return NULL;
    awaitable = cimpl_get_awaitable(next_iter, AWAITABLE_ITER);
    if (awaitable == NULL) {
        /* as _PyErr_FormatFromCause: the error is the new one's cause and
           context */
        PyErr_Fetch(&exc, &val, &tb);
        PyErr_NormalizeException(&exc, &val, &tb);
        if (tb != NULL)
            PyException_SetTraceback(val, tb);
        Py_DECREF(exc);
        Py_XDECREF(tb);
        PyErr_Format(PyExc_TypeError, LE_MSG_ASYNC_FOR_BAD_ANEXT,
                     Py_TYPE(next_iter)->tp_name);
        {
            PyObject *e2, *v2, *t2;
            PyErr_Fetch(&e2, &v2, &t2);
            PyErr_NormalizeException(&e2, &v2, &t2);
            Py_INCREF(val);
            PyException_SetCause(v2, val);
            PyException_SetContext(v2, val);
            PyErr_Restore(e2, v2, t2);
        }
    }
    Py_DECREF(next_iter);
    return awaitable;
}

/* The description (generators.h:le_gen_pause_t) of a body of code 'co'
   paused at the yield 'place', of the function 'func', NULL where it is
   known only at run time: 'words' its locals then its 'nstack' stack
   items under the value yielded, each computed but those a compact
   generator stands for, the 'nblocks' blocks in 'blocks', and 'handled'.
   NULL with an error. */
static le_gen_pause_t *
pause_describe(PsycoObject *po, PyCodeObject *co, PyFunctionObject *func,
               int place, int nstack, vinfo_t **words, const int *blocks,
               int nblocks, int handled)
{
    int n = le_code_nlocalsplus(co) + nstack, i;
    le_gen_pause_t *p;
    PyObject *globals = NULL, *builtins = NULL, *key;
    p = le_piece_alloc(sizeof *p);
    memset(p, 0, sizeof *p);
    p->func = func;
    p->entry = NULL;
    p->epoch = 0;
    p->layout = NULL;
    if (func != NULL)
        le_piece_pin((PyObject *)func);
    p->place = place;
    p->nstack = nstack;
    p->nwords = n;
    p->handled = handled;
    p->kinds = le_piece_alloc(n + 1);
    p->codes = le_piece_alloc((n + 1) * sizeof(PyCodeObject *));
    p->nblocks = nblocks;
    memcpy(p->blocks, blocks, 3 * nblocks * sizeof(int));
    /* the others computed first: one made real can make real a compact
       generator it holds (pobject.c:compact_real) */
    for (i = 0; i < n; i++)
        if (words[i] != NULL && psyco_gen_compact_code(words[i]) == NULL &&
            !compute_vinfo(words[i], po))
            return NULL;
    for (i = 0; i < n; i++) {
        vinfo_t *v = words[i];
        p->codes[i] = NULL;
        if (v == NULL || (is_compiletime(v->source) &&
                          CompileTime_Get(v->source)->value == 0))
            p->kinds[i] = LE_GEN_PAUSE_NULL;
        else if ((p->codes[i] = psyco_gen_compact_code(v)) != NULL)
            p->kinds[i] = LE_GEN_PAUSE_GEN;
        else {
            if (!compute_vinfo(v, po))
                return NULL;
            p->kinds[i] = is_maybe_null(v->source) ? LE_GEN_PAUSE_MAYBE_NULL
                                                   : LE_GEN_PAUSE_OBJECT;
        }
    }
    /* entries are shared by the functions of the code with these globals
       and builtins */
    if (func != NULL) {
        globals = func->func_globals;
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
        builtins = func->func_builtins;
#else
        builtins = psy_get_builtins(globals);
#endif
    }
    key =
        PyBytes_FromStringAndSize(NULL, 4 * sizeof(long) + sizeof(p->blocks) +
                                            n * (1 + sizeof(PyCodeObject *)));
    if (key == NULL)
        OUT_OF_MEMORY();
    {
        char *k = PyBytes_AS_STRING(key);
        long head[4] = {(long)globals, (long)builtins, place, nstack};
        memcpy(k, head, sizeof head);
        k += sizeof head;
        memcpy(k, p->blocks, sizeof p->blocks);
        k += sizeof p->blocks;
        memcpy(k, p->kinds, n);
        k += n;
        memcpy(k, p->codes, n * sizeof(PyCodeObject *));
    }
    le_piece_keep(key);
    p->key = key;
    return p;
}

/* An await that suspends in a coroutine's body run as a call
   (GENEXPR_DIRECT), at the yield 'place' with the value yielded on top:
   the coroutine becomes compact there (generators.h:le_gen_pause_t), the
   values its frame holds written to its tiny stack, and the call returns
   the marker that says so, its await taking the coroutine and the
   value. */
static void
pause_virtual(PsycoObject *po, int place)
{
    PyCodeObject *co = po->pr.co;
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int nplus = le_code_nlocalsplus(co), nstack = STACK_LEVEL() - 1;
    int n = nplus + nstack, i, handled = -1, nblocks = 0;
    int blocks[3 * LE_MAXBLOCKS] = {0};
    vinfo_t *vfunc = po->vlocals.items[GENEXPR_SLOT_ACC(co)];
    vinfo_t **words;
    le_gen_pause_t *p;
    vinfo_t *vbase, *v;
    defield_t field = FMUT(DEF_ARRAY(long, 0));
    psyco_assert(is_compiletime(vfunc->source) && !po->pr.inline_depth);
#if LE_HAS_EXC_INFO_VALUE_ONLY
    i = (int)handled_level(po, place);
    handled = i >= 0 ? nplus + i : -1;
#endif
#if !LE_HAS_EXCEPTION_TABLE
    nblocks = po->pr.iblock;
    for (i = 0; i < nblocks; i++) {
        blocks[3 * i] = po->pr.blockstack[i].b_type;
        blocks[3 * i + 1] = po->pr.blockstack[i].b_handler;
        blocks[3 * i + 2] = po->pr.blockstack[i].b_level;
    }
#endif
    words = PyMem_Malloc((n + 1) * sizeof(vinfo_t *));
    if (words == NULL)
        OUT_OF_MEMORY();
    for (i = 0; i < n; i++)
        words[i] = i < nplus ? LOC_LOCALS_PLUS[i] : stack_a[i - nplus];
    p = pause_describe(
        po, co, (PyFunctionObject *)CompileTime_Get(vfunc->source)->value,
        place, nstack, words, blocks, nblocks, handled);
    PyMem_Free(words);
    if (p == NULL)
        return;
    v = psyco_gen_frame_base(po);
    /* Python runs there only where it fails, out of memory: the kinds
       described stay true until the words are stored */
    vbase = psyco_generic_call(
        po, le_gen_pause_new,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfWalks, "lv", (long)p,
        v);
    vinfo_decref(v, po);
    if (vbase == NULL)
        return;
    /* the first listed is the highest */
    for (i = 0; i < n; i++) {
        vinfo_t *vi;
        bool ok;
        if (p->kinds[i] == LE_GEN_PAUSE_NULL)
            continue;
        v = i < nplus ? LOC_LOCALS_PLUS[i] : stack_a[i - nplus];
        if (p->kinds[i] == LE_GEN_PAUSE_GEN)
            v = v->array->items[iCOMPACT_BLOCK];
        vi = vinfo_new(CompileTime_New(n - 1 - i));
        ok = psyco_put_field_array(po, vbase, field, vi, v);
        vinfo_decref(vi, po);
        if (!ok) {
            vinfo_decref(vbase, po);
            return;
        }
    }
    vinfo_decref(vbase, po);
    v = psyco_generic_call(po, le_gen_pause_end, CfCommonNewRefPyObject, "lv",
                           (long)p, stack_a[nstack]);
    if (v == NULL)
        return;
    while (STACK_LEVEL() > 0) POP_DECREF();
    po->pr.iblock = 0;
    PycException_Raise(po, vinfo_new(VirtualTime_New(&EReturn)), v);
}

DEFINEFN le_gen_pause_t *
psyco_gen_pause_inlined(PsycoObject *po, PyCodeObject *co,
                        PyFunctionObject *func, int place, int nstack,
                        vinfo_t **words)
{
    int blocks[3 * LE_MAXBLOCKS] = {0}, nblocks = 0;
#if !LE_HAS_EXCEPTION_TABLE
    nblocks = psyco_code_blocks(co, place, blocks);
#endif
    /* no handler is around a yield of such a body
       (mergepoints.c:inlinable_generator) */
    return pause_describe(po, co, func, place, nstack, words, blocks, nblocks,
                          -1);
}

/* The await of the coroutine pending 'depth' deep on the stack, made by
   the call just before and awaited at once, runs its body as a call
   (psyfunc.c:psyco_coro_start), the value sent popped first. 1 if the
   body suspended: the coroutine, compact (pause_virtual), is in the
   pending one's place and the value it yielded is pushed. 0 if it returned:
   its value is pushed, the pending coroutine popped first if 'drop'. -1 with
   an exception. */
static int
start_directly(PsycoObject *po, int depth, bool drop)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    vinfo_t *pending = NTOP(depth), *x;
    PyCodeObject *pco = (PyCodeObject *)CompileTime_Get(
                            pending->array->items[iGENEXPR_CODE]->source)
                            ->value;
    vinfo_array_t *array;
    condition_code_t cc;
    /* the body returns the await's value, or the marker that it
       suspended, having made its coroutine */
    x = psyco_call_genexpr(po, pending, pending->array->items[iGENEXPR_FUNC]);
    if (x == NULL)
        return -1;
    cc = integer_cmp_i(po, x, (long)psyco_coro_suspended, Py_EQ);
    if (cc == CC_ERROR) {
        vinfo_decref(x, po);
        return -1;
    }
    POP_DECREF(); /* the value sent */
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(x, po);
        array = array_new(3);
        if (psyco_generic_call(po, psyco_coro_taken,
                               CfNoReturnValue | CfNoPython, "A",
                               array) == NULL) {
            array_release(array);
            return -1;
        }
        /* its real object, where something asked for one as it ran */
        cc = integer_cmp_i(po, array->items[2], (long)Py_True, Py_EQ);
        if (cc == CC_ERROR) {
            array_release(array);
            return -1;
        }
        if (runtime_condition_f(po, cc)) {
            x = array->items[0];
            Psyco_AssertType(po, x, &PyCoro_Type);
        }
        else
            x = psyco_gen_compact_of_block(po, array->items[0], pco);
        vinfo_decref(array->items[2], po);
        vinfo_decref(NTOP(depth - 1), po);
        stack_a[po->pr.stack_level - (depth - 1)] = x;
        PUSH(array->items[1]);
        array_release(array);
        return 1;
    }
    if (drop)
        POP_DECREF();
    PUSH(x);
    return 0;
}

/* returning, yielding and making functions */
static int
compile_functions_and_returns(PsycoObject *po, int opcode, int oparg,
                              int target, int *next_instr_io,
                              mergepoint_t **mp_io, int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    PyCodeObject *co = po->pr.co;
    vinfo_t *v, *x;
    int next_instr = *next_instr_io;
    int ended;

    switch (opcode) {
        case RETURN_CONST:
            v = vinfo_new(CompileTime_New((long)GETCONST(oparg)));
            goto return_value;

        case RETURN_VALUE:
            POP(v);
        return_value:
            PycException_Raise(po, vinfo_new(VirtualTime_New(&EReturn)), v);
            break;

        case GEN_START:
            /* a generator compiled into its consumer is entered with
               nothing pushed */
            goto fine;

        case RETURN_GENERATOR:
            /* only in a generator compiled into its consumer: push the
               None its first send() would have, for the POP_TOP that
               follows */
            PUSH(psyco_vi_None());
            goto fine;

        case YIELD_VALUE: {
            /* in a generator compiled into its consumer (GENEXPR_*) */
            int slot = GENEXPR_SLOT_MODE(co);
            long mode =
                CompileTime_Get(po->vlocals.items[slot]->source)->value;
            /* compiled into its consumer's loop: the frame is left, with
               the value send() would have pushed for the POP_TOP after,
               for FOR_ITER (psyfunc.c:psyco_gen_inline_yield) */
            if (mode == GENEXPR_INLINED) {
                POP(v);
                PUSH(psyco_vi_None());
                po->pr.inlgen_place = next_instr;
                PycException_Raise(po, vinfo_new(VirtualTime_New(&EYield)), v);
                break;
            }
            if (mode == GENEXPR_BODY) {
                int jump, r = yield_body(po, next_instr, &jump);
                if (r < 0)
                    break;
                if (r > 0) {
                    JUMPTO(jump);
                    *mp_io = psyco_next_merge_point(po->pr.merge_points,
                                                    next_instr);
                }
                goto fine;
            }
            psyco_assert(mode == GENEXPR_DIRECT);
            pause_virtual(po, next_instr - LE_UNIT);
            break;
        }

        /* async for's next value: what awaiting __anext__() iterates,
           above the async iterator; the await follows */
        case GET_ANEXT: {
            int r = psyco_get_anext(po, TOP(), &x);
            if (r < 0)
                break;
            if (r == 0)
                x = psyco_generic_call(po, cimpl_get_anext,
                                       CfCommonNewRefPyObject, "v", TOP());
            if (x == NULL)
                break;
            PUSH(x);
            if (LE_HAS_ANEXT_PUSHES_SEND_ARGS) {
                PUSH(psyco_vi_Zero());
                PUSH(psyco_vi_None());
            }
            goto fine;
        }

        /* a resumable coroutine's await (psyco_is_resumable_generator):
           GET_AWAITABLE, then SEND's or YIELD_FROM's loop; where
           GET_AWAITABLE doesn't push SEND's NULL and None, PUSH_NULL and
           LOAD_CONST do */
        case GET_AWAITABLE:
            /* a coroutine awaited as soon as it is made stays pending: the
               SEND may run its body as a call */
            if (!PsycoGenexpr_Check(TOP())) {
                x = psyco_generic_call(
                    po, cimpl_get_awaitable, CfCommonNewRefPyObject, "vl",
                    TOP(),
                    (long)awaitable_kind(le_code(po->pr.co), po->pr.next_instr,
                                         oparg));
                if (x == NULL)
                    break;
                POP_DECREF();
                PUSH(x);
            }
            if (LE_HAS_AWAITABLE_PUSHES_SEND_ARGS) {
                PUSH(psyco_vi_Zero());
                PUSH(psyco_vi_None());
            }
            goto fine;
        case MAKE_FUNCTION: {
            /* the optional fields in the order ceval pops them; each
               is made fit to cross calls before anything is popped, as
               that can fail (Restart, above), and replaces the 0 the
               new function holds */
            const int fields[4] = {iFUNC_CLOSURE, iFUNC_ANNOTATIONS,
                                   iFUNC_KWDEFAULTS, iFUNC_DEFAULTS};
            /* the code object, and its qualified name where the code
               object hasn't one */
            const int named = !LE_HAS_CODE_QUALNAME;
            int i, n = 1 + named;
            for (i = 0; i < 4; i++)
                if (oparg & (0x08 >> i)) {
                    n++;
                    if (!psyco_forking(po, NTOP(n)->array))
                        break;
                }
            if (i < 4)
                break;
            if (named) {
                x = PsycoFunction_NewWithQualName(po, NTOP(2), LOC_GLOBALS,
                                                  NTOP(1));
                POP_DECREF();
            }
            else {
                /* NULL: PyFunction_NewWithQualName takes the code's */
                vinfo_t *none = psyco_vi_Zero();
                x = PsycoFunction_NewWithQualName(po, NTOP(1), LOC_GLOBALS,
                                                  none);
                vinfo_decref(none, po);
            }
            POP_DECREF();
            for (i = 0; i < 4; i++)
                if (oparg & (0x08 >> i)) {
                    vinfo_t **field = &x->array->items[fields[i]];
                    vinfo_decref(*field, po);
                    POP(*field);
                }
            PUSH(x);
            goto fine;
        }

        /* one of the fields MAKE_FUNCTION's flags name, set on the
           function it made */
        case SET_FUNCTION_ATTRIBUTE: {
            int which = oparg == 0x10   ? 4  /* __annotate__ */
                        : oparg == 0x08 ? 0  /* the closure */
                        : oparg == 0x04 ? 1  /* the annotations */
                        : oparg == 0x02 ? 2  /* the keyword defaults */
                                        : 3; /* the defaults */
            if (!PsycoFunction_SetField(po, TOP(), which, NTOP(2)))
                break;
            POP(x);
            POP_DECREF();
            PUSH(x);
            goto fine;
        }

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    return ended;
}

#if LE_HAS_EXCEPTION_TABLE
/* the exception value on top raised again, from the place 'pos' */
static void
reraise_top(PsycoObject *po, int pos)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    if (PsycoException_IsVirtual(TOP())) {
        /* virtual, it stays so, with the traceback it was caught with */
        vinfo_t *inst = TOP();
        vinfo_t *tb = PsycoException_Item(inst, iEXC_TRACEBACK);
        vinfo_incref(inst);
        if (tb != NULL)
            vinfo_incref(tb);
        vinfo_incref(PsycoException_Item(inst, iOB_TYPE));
        PycException_Restore(po, PsycoException_Item(inst, iOB_TYPE), inst,
                             tb);
    }
    else
        psyco_generic_call(po, cimpl_reraise_value, CfPyErrAlways | CfNoPython,
                           "v", TOP());
    reraise_place(po, pos);
}
#endif

/* blocks, with statements and exceptions */
static int
compile_blocks_and_exceptions(PsycoObject *po, int opcode, int oparg,
                              int target, int *next_instr_io,
                              mergepoint_t **mp_io, int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    PyCodeObject *co = po->pr.co;
    vinfo_t *u, *v, *w, *x;
    condition_code_t cc;
    int next_instr = *next_instr_io;
    mergepoint_t *mp = *mp_io;
    int raise_lasti = *raise_lasti_io;
    int ended;

    switch (opcode) {
#if LE_HAS_EXCEPTION_TABLE
        /* the exception value on top raised again; with an
           argument, from the place under it, which a handler that
           wants one is given (raise_lasti) */
        case RERAISE:
            if (oparg) {
                v = NTOP(oparg + 1);
                if (psyco_is_offset_int(v))
                    raise_lasti = offset_int_value(v);
                else {
                    /* a frame resumed inside the handler holds the int
                       ceval or a pause left there (a tagged one is read as
                       the constant, stack_words_taken): its value is
                       promoted, one continuation per place raised from */
                    PyTypeObject *t = Psyco_NeedType(po, v);
                    long lasti;
                    if (t == NULL)
                        break;
                    if (!PyType_IsSubtype(t, &PyLong_Type)) {
                        PycException_SetString(po, PyExc_SystemError,
                                               "lasti is not an int");
                        break;
                    }
                    x = psyco_get_field(po, v, LONG_ob_digit0);
                    if (x == NULL)
                        break;
                    lasti = psyco_atcompiletime(po, x);
                    vinfo_decref(x, po);
                    if (lasti == -1 && PycException_Occurred(po))
                        break;
                    raise_lasti = (int)lasti;
                }
            }
            /* the place of the instruction that first raised, or
               this one's */
            reraise_top(po, raise_lasti < 0 ? po->pr.next_instr
                            : LE_HAS_LASTI_IN_INSTRUCTIONS
                                ? raise_lasti * LE_UNIT
                                : raise_lasti);
            goto exception_unwind;

        /* async for's handler, for its await of __anext__(), with the
           exception above the async iterator: StopAsyncIteration ends the
           loop, any other is raised again */
        case END_ASYNC_FOR:
            cc = exc_matches_class(po, TOP(), PyExc_StopAsyncIteration);
            if (cc == CC_ERROR)
                break;
            if (runtime_condition_f(po, cc)) {
                POP_DECREF(); /* the exception */
                POP_DECREF(); /* the async iterator */
                goto fine;
            }
            reraise_top(po, po->pr.next_instr);
            goto exception_unwind;

#if LE_HAS_OPCODE_CLEANUP_THROW
        /* where a throw into yield from goes, under the iterator and the
           value last sent: the StopIteration it ended with gives the
           loop's value (with a None under it), any other exception is
           raised again */
        case CLEANUP_THROW:
            cc = exc_matches_class(po, TOP(), PyExc_StopIteration);
            if (cc == CC_ERROR)
                break;
            if (runtime_condition_f(po, cc)) {
                v = psyco_generic_call(po, cimpl_stop_iteration_value,
                                       CfCommonNewRefPyObject | CfNoPython,
                                       "v", TOP());
                if (v == NULL)
                    break;
                POP_DECREF(); /* the exception */
                POP_DECREF(); /* the value last sent */
                if (LE_HAS_GET_ITER_INDEX)
                    POP_DECREF(); /* the NULL, pushed again */
                POP_DECREF();     /* the iterator */
                PUSH(psyco_vi_None());
                if (LE_HAS_GET_ITER_INDEX)
                    PUSH(psyco_vi_Zero());
                PUSH(v);
                goto fine;
            }
            reraise_top(po, po->pr.next_instr);
            goto exception_unwind;
#endif
#elif LE_HAS_OPCODE_RERAISE
        case RERAISE: {
            vinfo_t *exc;
            vinfo_t *tb;
            vinfo_t *val;
            exc = NTOP(1);
            val = NTOP(2);
            tb = NTOP(3);
            /* with oparg the place stays the first raise's, which its
               traceback entry set */
            if (!oparg)
                reraise_place(po, po->pr.next_instr);
            PycException_Reraise(po, exc, val, tb);
            goto exception_unwind;
        }
#endif

#if LE_HAS_OPCODE_JUMP_IF_NOT_EXC_MATCH
        case JUMP_IF_NOT_EXC_MATCH:
            if (!except_type_valid(po, TOP()))
                break;
            cc = exc_matches(po, NTOP(2), TOP());
            if (cc == CC_ERROR)
                break;
            x = psyco_vinfo_condition(po, cc);
            POP_DECREF();
            POP_DECREF();
            cc = integer_non_null(po, x);
            vinfo_decref(x, po);
            JUMP_IF_CC(INVERT_CC(cc), JUMPTO(target), 0, 0);
            goto fine;
#endif

#if LE_HAS_OPCODE_LOAD_SPECIAL
        /* __exit__ and its self or NULL (LOAD_SPECIAL) are fifth and
           fourth, under the lasti and the exception saved by
           PUSH_EXC_INFO */
        case WITH_EXCEPT_START: {
            vinfo_t *self = psyco_knowntobe(NTOP(4), 0) ? NULL : NTOP(4);
            PyObject *f;
            if (with_exit_known(NTOP(5), &self, &f))
                x = with_exit_exc(po, f, self, TOP());
            else
                x = psyco_generic_call(po, cimpl_with_exit_exc_self,
                                       CfCommonNewRefPyObject, "vvv", NTOP(5),
                                       NTOP(4), TOP());
            if (x == NULL)
                break;
            PUSH(x);
            goto fine;
        }
#elif LE_HAS_EXCEPTION_TABLE
        /* __exit__ is fourth, under the lasti and the exception
           saved by PUSH_EXC_INFO */
        case WITH_EXCEPT_START: {
            vinfo_t *self = NULL;
            PyObject *f;
            if (with_exit_known(NTOP(4), &self, &f))
                x = with_exit_exc(po, f, self, TOP());
            else
                x = psyco_generic_call(po, cimpl_with_exit_exc,
                                       CfCommonNewRefPyObject, "vv", NTOP(4),
                                       TOP());
            if (x == NULL)
                break;
            PUSH(x);
            goto fine;
        }
#elif LE_HAS_OPCODE_WITH_EXCEPT_START
        case WITH_EXCEPT_START: {
            vinfo_t *self = NULL;
            PyObject *f;
            if (with_exit_known(NTOP(7), &self, &f))
                x = with_exit_call(po, f, self, TOP(), NTOP(2), NTOP(3));
            else
                x = psyco_generic_call(po, cimpl_call_exit,
                                       CfCommonNewRefPyObject, "vvvv", NTOP(7),
                                       TOP(), NTOP(2), NTOP(3));
            if (x == NULL)
                break;
            PUSH(x);
            goto fine;
        }
#endif

        case BREAK_LOOP:
            PycException_Raise(po, vinfo_new(VirtualTime_New(&EBreak)), NULL);
            break;

        case CONTINUE_LOOP:
            PycException_Raise(po, vinfo_new(VirtualTime_New(&EContinue)),
                               vinfo_new(CompileTime_New(oparg)));
            break;

        case RAISE_VARARGS:
            /* 3.x: 0 reraise, 1 raise exc, 2 raise exc from cause */
            if (oparg == 1 || oparg == 2) {
                /* an exception that may stay virtual */
                if (raise_virtual(po, NTOP(oparg),
                                  oparg == 2 ? NTOP(1) : NULL) != 0)
                    break;
            }
            v = w = x = psyco_vi_Zero(); /* NULL; one reference, shared */
            switch (oparg) {
                case 2:
                    v = NTOP(1); /* cause */
                    w = NTOP(2); /* exc */
                    psyco_generic_call(po, cimpl_do_raise, CfPyErrAlways, "vv",
                                       w, v);
                    break;
                case 1:
                    w = NTOP(1); /* exc */
                    /* a standin's raise StopIteration is the C's end of
                       an iterator: nothing is made unless it is seen */
                    if (le_standin_code(co) && is_compiletime(w->source) &&
                        CompileTime_Get(w->source)->value ==
                            (long)PyExc_StopIteration) {
                        PycException_SetVInfo(po, PyExc_StopIteration,
                                              psyco_vi_None());
                        break;
                    }
                    psyco_generic_call(po, cimpl_do_raise, CfPyErrAlways, "vv",
                                       w, v);
                    break;
                case 0:
                    psyco_generic_call(
                        po, cimpl_reraise, CfPyErrAlways, "lvll", (long)co,
                        LOC_GLOBALS, (long)po->pr.next_instr,
                        (long)PyCode_Addr2Line(co, po->pr.next_instr));
                    break;
                default:
                    PycException_SetString(po, PyExc_SystemError,
                                           "bad RAISE_VARARGS oparg");
            }
            vinfo_decref(x, po);
            if (oparg == 0) /* cimpl_reraise recorded the traceback entry */
                goto exception_unwind;
            break;

        case POP_BLOCK: {
            le_block_t *b = block_pop(po);
            if (LE_HAS_POP_BLOCK_UNWINDS) {
                while (STACK_LEVEL() > b->b_level) {
                    POP(v);
                    vinfo_decref(v, po);
                }
            }
            goto fine;
        }

#if LE_HAS_EXCEPTION_TABLE
        /* the handled exception PUSH_EXC_INFO saved is put back */
        case POP_EXCEPT: {
            vinfo_t *vts;
            if (handled_is(TOP())) {
                /* still virtual: the thread's never changed */
                POP_DECREF();
                goto fine;
            }
            if (!pin_contexts(po, NULL))
                break;
            vts = le_tstate_load(po);
            if (vts == NULL)
                break;
            x = psyco_generic_call(po, cimpl_pop_exc_value, CfNoReturnValue,
                                   "vv", vts, TOP());
            vinfo_decref(vts, po);
            if (x == NULL)
                break;
            POP_DECREF();
            goto fine;
        }

        /* the exception caught becomes the handled one; the one it
           replaces goes under it */
        case PUSH_EXC_INFO:
            if (PsycoException_IsVirtual(TOP())) {
                /* the thread's handled exception left as it is */
                x = handled_marker(po, TOP(), NULL);
                POP(v);
                PUSH(x);
                PUSH(v);
                goto fine;
            }
            /* under it, those still virtual are handled first */
            if (!PsycoException_MakeHandled(po))
                break;
            v = le_tstate_load(po);
            if (v == NULL)
                break;
            x = psyco_generic_call(po, cimpl_push_exc_value,
                                   CfCommonNewRefPyObject | CfNoPython, "vv",
                                   v, TOP());
            vinfo_decref(v, po);
            if (x == NULL)
                break;
            POP(v);
            PUSH(x);
            PUSH(v);
            goto fine;

        /* whether the exception under the class (or tuple) on top
           is one of them */
        case CHECK_EXC_MATCH:
            if (!except_type_valid(po, TOP()))
                break;
            cc = exc_matches(po, NTOP(2), TOP());
            if (cc == CC_ERROR)
                break;
            x = PsycoBool_FromCondition(po, cc);
            if (x == NULL)
                break;
            POP_DECREF();
            PUSH(x);
            goto fine;

#if LE_HAS_OPCODE_LOAD_SPECIAL
        /* with: the special method and its self over it, or the bound
           attribute and a NULL */
        case LOAD_SPECIAL: {
            vinfo_array_t *array;
            int unbound;
            if (load_special_known(po, oparg, TOP(), &x)) {
                POP(v);
                PUSH(x);
                PUSH(v);
                goto fine;
            }
            if (PycException_Occurred(po))
                break;
            array = array_new(1);
            u = psyco_generic_call(po, cimpl_load_special,
                                   CfCommonIntBoolOrError, "vlA", TOP(),
                                   (long)oparg, array);
            if (u == NULL) {
                array_release(array);
                break;
            }
            x = array->items[0];
            array_release(array);
            unbound = runtime_NON_NULL_t(po, u); /* consumes u */
            if (unbound < 0) {
                vinfo_decref(x, po);
                break;
            }
            POP(v);
            PUSH(x);
            if (unbound)
                PUSH(v);
            else {
                vinfo_decref(v, po);
                PUSH(psyco_vi_Zero());
            }
            goto fine;
        }
#endif
#if LE_HAS_OPCODE_BEFORE_WITH
        /* with: the bound __exit__ replaces the manager, and
           __enter__'s result goes over it */
        case BEFORE_WITH: {
            vinfo_array_t *array;
            PyObject *enter;
            int known = with_methods_known(po, TOP(), &v, &enter);
            if (known < 0)
                break;
            if (known > 0) {
                POP_DECREF();
                PUSH(v);
                x = with_enter_call(po, enter,
                                    v->array->items[iMETHOD_IM_SELF], -1);
                if (x == NULL)
                    break;
                PUSH(x);
                goto fine;
            }
            array = array_new(2);
            if (!psyco_generic_call(po, cimpl_before_with, CfCommonIntZeroOk,
                                    "vA", TOP(), array)) {
                array_release(array);
                break;
            }
            POP_DECREF();
            PUSH(array->items[0]);
            PUSH(array->items[1]);
            array_release(array);
            goto fine;
        }
#endif
#else
        case POP_EXCEPT:
            /* from 3.8 the items above the handler's three stay (a
               return value under them, by ROT_FOUR) */
            if (!pop_except_handler(po, LE_HAS_POP_EXCEPT_UNWINDS))
                break;
            goto fine;
#endif

        /* Where the bytecode has them (3.8), a finally block is
           entered by BEGIN_FINALLY's NULL (LeJIT's 0), CALL_FINALLY's
           offset to return to, or an exception's six items;
           END_FINALLY and POP_FINALLY tell them apart. The offset is
           ceval's int object, a fixed constant (offset_int), so
           END_FINALLY's jump is made at compile time and a frame going
           on in ceval finds what ceval pushes. */
        case BEGIN_FINALLY:
            PUSH(psyco_vi_Zero());
            goto fine;

        case CALL_FINALLY:
            PUSH(offset_int(INSTR_OFFSET()));
            JUMPBY(LE_JUMP_BYTES(oparg));
            JUMPED();

        case POP_FINALLY: {
            vinfo_t *res = NULL;
            bool ok = true;
            if (oparg)
                POP(res);
            if (psyco_knowntobe(TOP(), 0) || psyco_is_offset_int(TOP()))
                POP_DECREF();
            else
                ok = pop_except_handler(po, true);
            if (oparg)
                PUSH(res);
            if (!ok)
                break;
            goto fine;
        }

#if !LE_HAS_EXCEPTION_TABLE
        /* async for's handler, for its await of __anext__(), entered
           with an exception's six items above the async iterator:
           StopAsyncIteration ends the loop, any other is raised again */
        case END_ASYNC_FOR:
            cc = exc_matches_class(po, TOP(), PyExc_StopAsyncIteration);
            if (cc == CC_ERROR)
                break;
            if (runtime_condition_f(po, cc)) {
                POP_DECREF(); /* the exception */
                if (!pop_except_handler(po, true))
                    break;
                POP_DECREF(); /* the async iterator */
                goto fine;
            }
            POP(v);
            POP(w);
            POP(x);
            reraise_place(po, po->pr.next_instr);
            PycException_Reraise(po, v, w, x);
            vinfo_decref(v, po);
            vinfo_decref(w, po);
            vinfo_decref(x, po);
            goto exception_unwind;
#endif

        case END_FINALLY:
            /* First make extra sure no exception is pending */
            if (PycException_Occurred(po))
                Py_FatalError(
                    "psyco: undetected exception "
                    "in END_FINALLY");
            POP(v);
            if (psyco_knowntobe(v, (long)Py_None) || psyco_knowntobe(v, 0)) {
                /* None (3.7) or NULL (3.8) on the stack: the end of a
                   finally block with no exception raised */
                vinfo_decref(v, po);
                goto fine;
            }
            if (psyco_is_offset_int(v)) {
                /* back to just after the CALL_FINALLY */
                JUMPTO(offset_int_value(v));
                vinfo_decref(v, po);
                JUMPED();
            }
            if (Psyco_KnownType(v) == &PyTuple_Type &&
                PsycoTuple_Load(v) == 3) {
                /* 'v' is a 3- tuple. As no real Python exception is
                   a tuple object we are sure it comes from a
                   finally block (see the SETUP_FINALLY stack unwind
                   code at the end of pycompiler.c) */
                /* Re-raise the pseudo exception. This will re-raise
                   exceptions like EReturn as well. */
                po->pr.exc = PsycoTuple_GET_ITEM(v, 0);
                PsycoTuple_GET_ITEM(v, 0) = NULL;
                po->pr.val = PsycoTuple_GET_ITEM(v, 1);
                PsycoTuple_GET_ITEM(v, 1) = NULL;
                po->pr.tb = PsycoTuple_GET_ITEM(v, 2);
                PsycoTuple_GET_ITEM(v, 2) = NULL;
                vinfo_decref(v, po);
                goto exception_unwind;
            }
            else {
                /* end of an EXCEPT block: the exception stored in the
                   stack, raised again as RERAISE does */
                POP(w);
                POP(x);
                reraise_place(po, po->pr.next_instr);
                PycException_Reraise(po, v, w, x);
                vinfo_decref(v, po);
                vinfo_decref(w, po);
                vinfo_decref(x, po);
                goto exception_unwind;
            }

        case SETUP_LOOP:
        case SETUP_EXCEPT:
        case SETUP_FINALLY:
            block_setup(po, opcode, INSTR_OFFSET() + LE_JUMP_BYTES(oparg),
                        STACK_LEVEL());
            goto fine;

        /* with: as 3.7 ceval, a SETUP_FINALLY block over the bound
           __exit__. Its handler starts with WITH_CLEANUP_START,
           entered in one of LeJIT's three finally states (see the
           unwind loop): None on top (the body ended), a 3-tuple
           (EReturn, EBreak, EContinue), or an exception's six items
           under an EXCEPT_HANDLER block. */
        case SETUP_WITH: {
            vinfo_array_t *array;
            PyObject *enter;
            int known = with_methods_known(po, TOP(), &v, &enter);
            if (known < 0)
                break;
            if (known > 0) {
                POP_DECREF();
                PUSH(v);
                x = with_enter_call(po, enter,
                                    v->array->items[iMETHOD_IM_SELF],
                                    INSTR_OFFSET() + LE_JUMP_BYTES(oparg));
                if (x == NULL)
                    break;
                PUSH(x);
                goto fine;
            }
            array = array_new(2);
            if (!psyco_generic_call(po, cimpl_setup_with, CfCommonIntZeroOk,
                                    "vA", TOP(), array)) {
                array_release(array);
                break;
            }
            POP_DECREF();
            PUSH(array->items[0]);
            block_setup(po, SETUP_FINALLY,
                        INSTR_OFFSET() + LE_JUMP_BYTES(oparg), STACK_LEVEL());
            PUSH(array->items[1]);
            array_release(array);
            goto fine;
        }

        /* async with: as SETUP_WITH, in two steps around the await of
           __aenter__'s result, whose result the block goes under */
        case BEFORE_ASYNC_WITH: {
            vinfo_array_t *array = array_new(2);
            if (!psyco_generic_call(po,
                                    LE_HAS_EXCEPTION_TABLE
                                        ? cimpl_before_awith
                                        : cimpl_before_async_with,
                                    CfCommonIntZeroOk, "vA", TOP(), array)) {
                array_release(array);
                break;
            }
            POP_DECREF();
            PUSH(array->items[0]);
            PUSH(array->items[1]);
            array_release(array);
            goto fine;
        }

        case SETUP_ASYNC_WITH:
            POP(v);
            block_setup(po, SETUP_FINALLY,
                        INSTR_OFFSET() + LE_JUMP_BYTES(oparg), STACK_LEVEL());
            PUSH(v);
            goto fine;

        case WITH_CLEANUP_START: {
            le_block_t *b = po->pr.iblock > 0
                                ? &po->pr.blockstack[(int)po->pr.iblock - 1]
                                : NULL;
            vinfo_t **sp = STACK_POINTER();
            if (b != NULL && b->b_type == EXCEPT_HANDLER &&
                STACK_LEVEL() == b->b_level + 6) {
                /* an exception: exit(type, value, tb), then ceval's
                   shift of the saved exception down over __exit__'s
                   slot, with NULL where the type was */
                vinfo_t *self = NULL;
                PyObject *f;
                if (with_exit_known(sp[-7], &self, &f))
                    x = with_exit_call(po, f, self, sp[-1], sp[-2], sp[-3]);
                else
                    x = psyco_generic_call(po, cimpl_call_exit,
                                           CfCommonNewRefPyObject, "vvvv",
                                           sp[-7], sp[-1], sp[-2], sp[-3]);
                if (x == NULL)
                    break;
                vinfo_decref(sp[-7], po);
                sp[-7] = sp[-6];
                sp[-6] = sp[-5];
                sp[-5] = sp[-4];
                sp[-4] = psyco_vi_Zero();
                b->b_level--;
                u = sp[-1];
                vinfo_incref(u);
                PUSH(u);
                PUSH(x);
                goto fine;
            }
            /* None or a pseudo-exception's 3-tuple: exit(None, None,
               None), and __exit__'s slot is dropped */
            extra_assert(psyco_knowntobe(TOP(), (long)Py_None) ||
                         psyco_knowntobe(TOP(), 0) ||
                         Psyco_KnownType(TOP()) == &PyTuple_Type);
            {
                vinfo_t *self = NULL, *none = psyco_vi_None();
                PyObject *f;
                if (with_exit_known(NTOP(2), &self, &f))
                    x = with_exit_call(po, f, self, none, none, none);
                else
                    x = psyco_generic_call(
                        po, cimpl_call_exit, CfCommonNewRefPyObject, "vlll",
                        NTOP(2), (long)Py_None, (long)Py_None, (long)Py_None);
                vinfo_decref(none, po);
            }
            if (x == NULL)
                break;
            POP(v);
            POP_DECREF();
            PUSH(v);
            PUSH(psyco_vi_None());
            PUSH(x);
            goto fine;
        }

        case WITH_CLEANUP_FINISH:
            /* TOP is __exit__'s result, SECOND the exception type or
             * None */
            if (!psyco_knowntobe(NTOP(2), (long)Py_None)) {
                cc = integer_NON_NULL(po, PsycoObject_IsTrue(po, TOP()));
                if (cc == CC_ERROR)
                    break;
                if (runtime_condition_f(po, cc)) {
                    /* a true result silences the exception: what
                       END_FINALLY does in ceval for WHY_SILENCED,
                       after which it sees None */
                    POP_DECREF();
                    POP_DECREF();
                    if (!pop_except_handler(po, true))
                        break;
                    /* for END_FINALLY: None, or NULL where
                     * BEGIN_FINALLY is */
                    PUSH(LE_HAS_OPCODE_BEGIN_FINALLY ? psyco_vi_Zero()
                                                     : psyco_vi_None());
                    goto fine;
                }
            }
            POP_DECREF();
            POP_DECREF();
            goto fine;

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
    goto out;
exception_unwind:
    ended = OPCODE_RERAISED;
out:
    *next_instr_io = next_instr;
    *mp_io = mp;
    *raise_lasti_io = raise_lasti;
    return ended;
}

/* imports */
static int
compile_imports(PsycoObject *po, int opcode, int oparg, int target,
                int *next_instr_io, mergepoint_t **mp_io, int *raise_lasti_io)
{
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    PyCodeObject *co = po->pr.co;
    vinfo_t *u, *v, *x;
    int next_instr = *next_instr_io;
    int ended;

    switch (opcode) {
        case IMPORT_FROM:
            v = vinfo_new(CompileTime_New((long)GETNAMEV(oparg)));
            x = psyco_generic_call(
                po, cimpl_import_from, CfCommonNewRefPyObject, "vvll", TOP(),
                v, (long)po->pr.co,
                (long)le_lasti_of(
                    le_place(le_code(po->pr.co), po->pr.next_instr)));
            vinfo_decref(v, po);
            if (x == NULL)
                break;
            PUSH(x);
            goto fine;

        case IMPORT_NAME: {
            PyObject *w = GETNAMEV(LE_IMPORT_NAME(oparg));
            v = TOP();
            u = NTOP(2);
#if LE_HAS_LAZY_IMPORT_NAME_LINKABLE
            if (!(co->co_flags & CO_OPTIMIZED) && !LE_IMPORT_EAGER(oparg)) {
                lazy_import_t *k = le_piece_alloc(sizeof *k);
                k->name = w;
                k->co = co;
                k->lasti =
                    le_lasti_of(le_place(le_code(co), po->pr.next_instr));
                x = psyco_generic_call(
                    po, cimpl_lazy_import_name, CfCommonNewRefPyObject,
                    "vvlvv", LOC_GLOBALS, LOC_BUILTINS, (long)k, v, u);
                if (x == NULL)
                    break;
                POP_DECREF();
                POP_DECREF();
                PUSH(x);
                goto fine;
            }
#endif
            /* __import__ is given the frame's locals mapping: module
               code's is its globals */
            vinfo_t *none = psyco_vi_None();
            x = psyco_generic_call(
                po, cimpl_import_name, CfCommonNewRefPyObject, "vvvlvv",
                LOC_GLOBALS, LOC_BUILTINS,
                co->co_flags & CO_OPTIMIZED ? none : LOC_GLOBALS, w, v, u);
            vinfo_decref(none, po);
            if (x == NULL)
                break;
            POP_DECREF();
            POP_DECREF();
            PUSH(x);
            goto fine;
        }

        /* from m import *, into module code's globals: no value is left
           where it is CALL_INTRINSIC_1's, None */
        case IMPORT_STAR:
            if (!psyco_generic_call(po, cimpl_import_star, CfCommonIntZeroOk,
                                    "vv", LOC_GLOBALS, TOP()))
                break;
            POP_DECREF();
#if !LE_HAS_OPCODE_IMPORT_STAR
            PUSH(psyco_vi_None());
#endif
            goto fine;

        case SETUP_ANNOTATIONS:
            if (!psyco_generic_call(po, cimpl_setup_annotations,
                                    CfCommonIntZeroOk, "v", LOC_GLOBALS))
                break;
            mark_stored(po, s_annotations);
            goto fine;

        default:
            return OPCODE_ELSEWHERE;
    } /* switch (opcode) */
    ended = OPCODE_ENDED;
    goto out;
fine:
    ended = OPCODE_FINE;
out:
    *next_instr_io = next_instr;
    return ended;
}

/* whether a pieces list (plistobject.c) may live on into an instruction:
   one that runs no Python code and changes no list itself, or that forces
   it where it would (codegen.c:psyco_generic_call, plist_ass_item) */
static int
keeps_pieces(int opcode)
{
    if (le_op_flags(opcode) & LE_OPF_LOAD)
        return 1;
    switch (opcode) {
        case LOAD_FAST_LOAD_FAST:
        case DUP_TOP:
        case DUP_TOP_TWO:
        case ROT_TWO:
        case ROT_THREE:
        case ROT_FOUR:
        case COPY:
        case SWAP:
        case NOP:
        case BUILD_SLICE:
        case BINARY_SLICE:
        case BINARY_SUBSCR:
        case BINARY_ADD:
        case BINARY_SUBTRACT:
        case UNARY_NEGATIVE:
        case STORE_SUBSCR:
        case STORE_SLICE:
            return 1;
    }
    return 0;
}

/* the families, in the order ceval.c has their cases */
static int (*const compile_families[])(PsycoObject *po, int opcode, int oparg,
                                       int target, int *next_instr_io,
                                       mergepoint_t **mp_io,
                                       int *raise_lasti_io) = {
    compile_locals_and_stack,
    compile_operators,
    compile_compares,
    compile_attributes_and_globals,
    compile_build_and_unpack,
    compile_jumps,
    compile_iteration,
    compile_calls,
    compile_functions_and_returns,
    compile_blocks_and_exceptions,
    compile_imports,
};
#define COMPILE_FAMILIES \
    ((int)(sizeof(compile_families) / sizeof(compile_families[0])))

/* the case for opcode, from the family that has it */
static int
compile_opcode(PsycoObject *po, int opcode, int oparg, int target,
               int *next_instr_io, mergepoint_t **mp_io, int *raise_lasti_io)
{
    /* each opcode's family, plus one, once a family has compiled it */
    static unsigned char family_of[LE_MAX_OPCODE + 1];
    int i, ended;
    if (opcode >= 0 && opcode < (int)sizeof(family_of) && family_of[opcode])
        return compile_families[family_of[opcode] - 1](
            po, opcode, oparg, target, next_instr_io, mp_io, raise_lasti_io);
    for (i = 0; i < COMPILE_FAMILIES; i++) {
        ended = compile_families[i](po, opcode, oparg, target, next_instr_io,
                                    mp_io, raise_lasti_io);
        if (ended != OPCODE_ELSEWHERE) {
            if (opcode >= 0 && opcode < (int)sizeof(family_of))
                family_of[opcode] = (unsigned char)(i + 1);
            return ended;
        }
    }
    return OPCODE_ELSEWHERE;
}

#if !LE_HAS_EXCEPTION_TABLE
/* The blocks of a generator compiled into its consumer's loop at 'pos',
   the start or a yield's resumption: the loops, trys and
   withs around it, as its code fixes them, each a type, handler and level
   in 'blocks'; their count. No handler runs there
   (mergepoints.c:handlers_away_from_yields), so what the stack holds under
   each is the iterators of the for loops around it and the __exit__ of
   the withs. */
DEFINEFN int
psyco_code_blocks(PyCodeObject *co, int pos, int *blocks)
{
    le_code_t c = le_code(co);
    int at, level = 0, n = 0;
    for (at = 0; at < pos;) {
        le_instr_t in = le_instr(c, at);
        int type = -1;
        if (in.target > pos)
            switch (in.op) {
                case SETUP_LOOP:
                case SETUP_EXCEPT:
                case SETUP_FINALLY:
                    type = in.op;
                    break;
                case SETUP_WITH:
                    level++; /* its __exit__ */
                    type = SETUP_FINALLY;
                    break;
                case FOR_ITER:
                    level++;
                    break;
            }
        if (type >= 0) {
            if (n >= LE_MAXBLOCKS)
                Py_FatalError("block stack overflow");
            blocks[3 * n] = type;
            blocks[3 * n + 1] = in.target;
            blocks[3 * n + 2] = level;
            n++;
        }
        at = in.next;
    }
    return n;
}

/* those of the one whose frame is being entered at 'pos', put above
   those of the levels out from it */
static void
level_blocks(PsycoObject *po, int pos)
{
    int blocks[3 * LE_MAXBLOCKS], i,
        n = psyco_code_blocks(po->pr.co, pos, blocks);
    for (i = 0; i < n; i++)
        block_setup(po, blocks[3 * i], blocks[3 * i + 1], blocks[3 * i + 2]);
}
#endif

/* whether the (pseudo) exception being raised in an inlined level is
   caught there, before it leaves for the caller: a break or continue by
   its loop's block, an exception by a handler of its code (in a generator
   compiled into its consumer's loop, one away from its yields,
   mergepoints.c:handlers_away_from_yields); PEP 479's runs as it leaves.
   'handler_at' as in psyco_pycompiler_mainloop, or -1. Not once 'resumed':
   ceval went on with the level and ran its handlers. */
static bool
level_catches(PsycoObject *po, bool resumed, int handler_at)
{
#if !LE_HAS_EXCEPTION_TABLE
    /* a break or continue goes to its own loop's block, in any level */
    if (PycException_Is(po, &EBreak) || PycException_Is(po, &EContinue))
        return true;
#endif
#if LE_HAS_EXCEPTION_TABLE
    {
        le_handler_t h;
        int op;
        if (resumed || !PycException_IsPython(po) ||
            !le_handler_find(po->pr.co,
                             handler_at >= 0 ? handler_at : po->pr.next_instr,
                             &h))
            return false;
        op = le_instr(le_code(po->pr.co), h.handler).op;
#if LE_HAS_OPCODE_CLEANUP_THROW
        if (op == CLEANUP_THROW)
            return false;
#endif
        return op != STOPITERATION_ERROR;
    }
#else
    (void)handler_at;
    (void)resumed; /* ceval took the level's blocks with it */
    /* a yield inside a loop leaves its block, running nothing */
    return po->pr.iblock > po->pr.block_bases[po->pr.inline_depth - 1] &&
           !PycException_Is(po, &EYield);
#endif
}

/* psyco_pycompiler_mainloop() compiles the function,
   writing function entry and exit points if needed, and destroys 'po' when
   it is done */
DEFINEFN
code_t *
psyco_pycompiler_mainloop(PsycoObject *po)
{
    /* 'stack_a' is the Python stack base pointer */
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int opcode = 0; /* Current opcode */
    int oparg = 0;  /* Current opcode argument, if any */
    le_instr_t in;  /* the instruction, as bytecode.h:le_instr reads it */
    code_t *code1;
    int unwound = 0;  /* the frame went on interpreted (resume_if_tracing) */
    int reraised = 0; /* exception_unwind: an exception raised again */
    /* the place, as ceval's lasti, of an exception RERAISE raises again
       from the place under it; else -1 */
    int raise_lasti = -1;
#if LE_HAS_EXCEPTION_TABLE
    /* where the exception table is read for an exception the
       eval_breaker test at a backward jump raised, or a throw() where the
       place is the instruction to go on with; else -1 */
    int handler_at = -1;
#endif
    int resumed = 0;
    /* the exception is the one a throw() raised at the start */
    int thrown_in = 0;
    int ended; /* what the instruction's case left to do */
    /* an inlined body's result, returning into the call it was inlined
       for, and that call's LOC_INLINE_CONT */
    vinfo_t *inline_result = NULL, *inline_cont = NULL;
    /* an inlined level returned in this instruction */
    bool left_level = false;
#if LE_CODESTATS
    PsycoObject *cs_saved_owner = cs_owner;
    cs_owner = po;
#endif

    /* save and restore the current Python exception throughout compilation */
    PyObject *old_py_exc, *old_py_val, *old_py_tb;
    PyErr_Fetch(&old_py_exc, &old_py_val, &old_py_tb);

    le_compile_headroom_give();

    int at_jump_target = 0;
    if (po->pr.next_instr < -1) {
        /* there is a pending POP operation to be done: this is the target of a
           POP_JUMP_IF_xxx. With the pop done the state is the target's, so its
           merge point (often a loop head, for a jump back) is checked before
           the first instruction; otherwise the path would be compiled afresh
           up to the next merge point, every back-edge a new copy of the loop.
           A replay checks it too, as its original compile did: making dead
           virtual locals real there can emit a respawn point */
        POP_DECREF();
        po->pr.next_instr &= ~NEXT_INSTR_POP;
        at_jump_target = 1;
    }

    while (1) {
        /* 'co' is the code object we are interpreting/compiling */
        PyCodeObject *co = po->pr.co;
        le_code_t bytecode = le_code(co);
        /* 'next_instr' is the position in the byte-code of the next instr */
        int next_instr = po->pr.next_instr;
        /* the instruction last compiled at this level, or -1 */
        int instr_at = -1;
        mergepoint_t *mp =
            psyco_next_merge_point(po->pr.merge_points, next_instr + 1);

        if (at_jump_target) {
            at_jump_target = 0;
            mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
            goto fine; /* the merge point check, before any instruction */
        }

        /* main loop */
        while (1) {
            if (inline_result != NULL) {
                /* the instruction ends with the inlined body's result,
                   through the continuation's step, as it would after any
                   call: nothing before the call is compiled again */
                vinfo_t *x = inline_result, *cont = inline_cont;
                long tail =
                    CompileTime_Get(cont->array->items[LE_CONT_TAIL]->source)
                        ->value;
                int popped = (int)(tail & LE_INLINE_CONT_POPS);
                int instr_start = next_instr;
                inline_result = inline_cont = NULL;
                in = le_instr(bytecode, next_instr);
                opcode = in.op;
                next_instr = in.next;
                mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
                po->pr.python_call = (tail & LE_INLINE_CONT_PYTHON) != 0;
                po->pr.proxy_write = (tail & LE_INLINE_CONT_PROXY) != 0;
                po->blocking_call = (tail & LE_INLINE_CONT_BLOCKING) != 0;
                x = psyco_inline_continue(po, cont, x);
                vinfo_decref(cont, po);
                if (x == NULL)
                    break; /* an exception, or EInline for another call */
                if (tail & LE_INLINE_CONT_TRUTH) {
                    /* compiled again, testing the bool */
                    POP_DECREF_N(popped);
                    PUSH(x);
                    next_instr = instr_start;
                    mp = psyco_next_merge_point(po->pr.merge_points,
                                                next_instr + 1);
                    continue;
                }
                if (tail & LE_INLINE_CONT_AGAIN) {
                    /* compiled again, with the item taken */
                    unpack_took(po, x);
                    next_instr = po->pr.next_instr;
                    mp = psyco_next_merge_point(po->pr.merge_points,
                                                next_instr + 1);
                    continue;
                }
                if (tail & LE_INLINE_CONT_CALL) {
                    if (!call_ended(po, x, popped, next_instr))
                        break;
                }
                else if (tail & LE_INLINE_CONT_DROP) {
                    vinfo_decref(x, po);
                    POP_DECREF_N(popped);
                }
                else {
                    POP_DECREF_N(popped);
                    if (tail & LE_INLINE_CONT_WITH_NULL)
                        PUSH_WITH_NULL(x);
                    else
                        PUSH(x);
                    if ((tail & LE_INLINE_CONT_GET_ITER) &&
                        LE_HAS_GET_ITER_INDEX)
                        PUSH(psyco_vi_Zero());
                }
                goto fine;
            }
            extra_assert(!PycException_Occurred(po));
            psyco_assert_coherent(po); /* this test is expensive */

            po->insn_serial++;
            /* save 'next_instr' and 'respawn_cnt' */
            SAVE_NEXT_INSTR(next_instr);

            /* a type-promotion site's megamorphic version: ceval runs the
               frame from this instruction, which the promotion restarted
               (Psyco_NeedType), a generator's body in its generator. A
               replay from a snapshot taken here does the
               same, as the flag is part of the snapshot. */
            if (!stack_words_taken(po))
                break;
            if (po->pr.params_words && !params_words_read(po))
                break;
            /* the instruction a hand-off waited in has ended: ceval takes
               the frame over from here, as at an eval_breaker test's
               call; not inside a callee the instruction inlined, which
               runs to its return first, and not where it can't, which
               goes on compiled to the first instruction where it can */
            if (po->pr.handing_off &&
                po->pr.inline_depth < po->pr.handing_off &&
                /* nor a FOR_ITER restarting with the value its generator
                   compiled into the loop yielded, half-way through it
                   (psyfunc.c:psyco_gen_inline_yield) */
                !psyco_gen_inline_yielded(po)) {
                /* what the frame borrows is owned, as for the call that
                   hands it over */
                if (!handoff_values_built(po) ||
                    (po->pr.instances && !PsycoCompact_OwnBorrowed(po, NULL)))
                    break;
                if (psyco_takes_over_at(po, next_instr)) {
                    po->pr.handing_off = 0;
                    if (!frame_hands_off(po, next_instr))
                        break;
                }
            }
            if (po->pr.go_interpreted) {
                po->pr.go_interpreted = 0;
                if (psyco_can_go_interpreted(po) && !frame_by_record(po)
                        ? !resume_in_ceval(po, next_instr, &unwound)
                        : !frame_hands_off(po, next_instr))
                    break;
            }
            if (po->pr.thrown) {
                /* thrown into at its place: raised there, as ceval's
                   resume with throwflag raises it, with this place's
                   traceback entry and handler */
                thrown_in = po->pr.thrown;
                po->pr.thrown = 0;
                PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)),
                                   NULL);
#if LE_HAS_EXCEPTION_TABLE
                /* the place is past the yield: ceval reads the table at
                   the unit before it */
                handler_at = po->pr.next_instr - LE_UNIT;
#endif
                break;
            }

#if LE_CODESTATS
            codestats_begin(po, next_instr, le_op(bytecode, next_instr));
#endif
            psyco_block_code_count(po);
            po->block_mark = po->code;
            /* no Python error is pending between instructions: a meta that
               tests for one would decide otherwise in a respawn's replay */
            extra_assert(!PyErr_Occurred());
            instr_at = next_instr;
            in = le_instr(bytecode, next_instr);
            opcode = in.op;
            oparg = in.arg;
            next_instr = in.next;
            /* at loop heads and after calls */
#if LE_HAS_BREAKER_AFTER_BACK_JUMP
            handler_at = -1;
#endif
            /* none on a loop's back edge or head a yield's resume leads
               straight to (its merge point clears the bit): the
               consumer's own test runs once an item */
            if (psyco_breaker_check_at(po->pr.merge_points,
                                       po->pr.next_instr) &&
                !po->pr.from_yield &&
                !psyco_check_eval_breaker(po, po->pr.next_instr)) {
#if LE_HAS_BREAKER_AFTER_BACK_JUMP
                /* ceval has jumped when it tests, and reads the table at
                   the unit before the loop head: the jump itself may be in
                   no handler's range */
                if (LE_IS_JBACK(in.raw))
                    handler_at = in.target - LE_UNIT;
#endif
                break;
            }
            po->blocking_call = 0;
            po->pr.python_call = 0;
            po->pr.resumed_gen = 0;
            po->pr.proxy_write = 0;
            po->pr.inline_tail = 0;
            po->pr.inline_op = NULL;
            po->pr.number_at = 0;

            /* a yield leaves the frame: its handled exception made real */
            if (po->pr.handled &&
                (opcode == YIELD_VALUE || opcode == YIELD_FROM ||
                 opcode == SEND) &&
                !PsycoException_MakeHandled(po))
                break;

            /* Main switch on opcode */

            /* !!IMPORTANT!!
               No operation with side-effects must be performed before we are
               sure the compilation of the current instruction succeeded!
               Indeed, if the compilation is interrupted by a promotion, it
               will be restarted by re-running psyco_pycompiler_mainloop()
               and this will restart the compilation of the instruction from
               the beginning. In particular, use POP() with care. Better use
               TOP() to get the arguments off the stack and call POP() at the
               end when you are sure everything when fine. */

            /* Every opcode compiled here is LE_OPF_COMPILED in
               bytecode.h:le_op_flags; code with any other runs in ceval. */

            if (opcode == BINARY_SUBSCR || opcode == CALL_METHOD ||
                opcode == CALL || opcode == STORE_SUBSCR) {
                int done = dict_str_fusion(po, next_instr);
                if (done < 0)
                    break;
                if (done > 0)
                    goto fine;
            }

            /* the translated BINARY_ADD and INPLACE_ADD keep ceval's generic
               arm only */
            if (opcode == BINARY_ADD || opcode == INPLACE_ADD) {
                int done = unicode_concatenate(po, next_instr);
                if (done < 0)
                    break; /* as a case's error */
                if (done > 0)
                    goto fine;
            }

            if (opcode == FORMAT_VALUE || opcode == BUILD_STRING) {
                int done = fstring_part(po, opcode, oparg);
                if (done < 0)
                    break;
                if (done > 0)
                    goto fine;
            }

            ended = compile_opcode(po, opcode, oparg, in.target, &next_instr,
                                   &mp, &raise_lasti);
            if (ended == OPCODE_ELSEWHERE) {
                fprintf(stderr, "XXX opcode: %d\n", opcode);
                Py_FatalError("unknown opcode");
            }
            if (ended == OPCODE_FINE)
                goto fine;
            if (ended == OPCODE_RERAISED)
                /* an exception raised again (ceval's label): this
                   instruction adds no traceback entry */
                reraised = 1;
            /* Exit if an error occurred */
            if (PycException_Occurred(po))
                break;

        fine:
            extra_assert(!PycException_Occurred(po));
            psyco_take_shared_tuples(po);
            PsycoInstance_TakenSettle(po);
            if ((po->pr.python_call && ((le_op_flags(opcode) & LE_OPF_CALL) ||
                                        po->pr.proxy_write)) ||
                po->pr.resume_pending) {
                po->pr.resume_pending = 0;
                if (!resume_if_tracing(po, next_instr, &unwound))
                    break;
            }
            /* no handled exception stays virtual into a merge point, nor
               into a free that may run a finaliser */
            if (po->pr.handled &&
                (mp->bytecode_position == next_instr ||
                 drops_finaliser(po, le_instr(bytecode, next_instr))) &&
                !PsycoException_MakeHandled(po))
                break;
            /* no pieces list lives on where code could change its sources,
               nor into a snapshot */
            if (po->pr.pieces &&
                (next_instr >= bytecode.size ||
                 !keeps_pieces(le_instr(bytecode, next_instr).op) ||
                 mp->bytecode_position == next_instr) &&
                !PsycoList_ForcePieces(po, NULL))
                break;
            /* before the next merge point compares known types */
            Psyco_ForgetClasses(po);
            extra_assert(
                mp == psyco_next_merge_point(po->pr.merge_points, next_instr));
            po->loop_entry = next_instr > instr_at;

            /* are we running out of space in the current code buffer? The
               room left decides only where code goes, as a replay has
               other room: a compile pauses here, unless a pieces list may
               be live, which no snapshot holds, when it goes on in a new
               extent instead */
            if ((po->codelimit - po->code) < BUFFER_MARGIN) {
                if (is_respawning(po) || po->pr.pieces) {
                    /* a replay writes from the beginning again */
                    PsycoObject_EmergencyCodeRoom(po);
                }
                else {
                    /* normal case: save the current position, and
                       stop compilation. When this point is reached
                       at run-time, compilation will go on in a
                       new buffer. */
                    SAVE_NEXT_INSTR(next_instr);
                    if (mp->bytecode_position != next_instr)
                        mp = NULL;
                    code1 = psyco_compile(po, mp, false);
                    goto finished;
                }
            }
            /* code compiled for promoted values may go on in a shared
               piece once an inlined level's own values are gone: a caller
               with no merge point after the call would otherwise keep the
               values' code alive. A block begins here, as at a merge
               point, though none is registered (psyco_compile). */
            if (left_level) {
                left_level = false;
                if (!is_respawning(po) && le_piece_may_share(&po->vlocals)) {
                    SAVE_NEXT_INSTR(next_instr);
                    po->pr.no_replay = 1;
                    code1 = psyco_compile(po, NULL, true);
                    if (code1 != NULL)
                        goto finished;
                    po->pr.no_replay = 0;
                }
            }

            /* mark merge points via a call to psyco_compile() */
            if (mp->bytecode_position == next_instr) {
                SAVE_NEXT_INSTR(next_instr);
                po->pr.from_yield = 0;
                if (!psyco_make_dead_virtuals_real(po, mp))
                    break;
                /* what grows each pass goes compact (the loop-head
                   rule; a tuple nested too deep), then simplify the
                   po->vlocals array: the last place a replay can stop
                   in this block, as both decide from the state alone */
                if (!PsycoInstance_LoopHead(po) ||
                    !psyco_limit_nested_weight_settle(
                        po, &po->vlocals, NWI_NORMAL,
                        LE_TIER(po)->nested_weight, PsycoCompact_SettleAtHead))
                    break;
                extra_assert(!is_respawning(po));
                po->pr.no_replay = 1;
                psyco_forget_dead_vars(po, mp, true);
                code1 = psyco_compile(po, mp, true);
                /* po is gone where it compiled */
                if (code1 != NULL)
                    goto finished;
                po->pr.no_replay = 0;
                mp++;
            }
        } /* end of the main loop, exit if pseudo-exception */
        psyco_take_shared_tuples(po);
        PsycoInstance_TakenSettle(po);

        psyco_assert_coherent(po);

        /* check for the 'promotion' pseudo-exception.
           This is the only case in which the instruction
           causing the exception is restarted. */
        if (is_virtualtime(po->pr.exc->source) &&
            psyco_vsource_is_promotion(po->pr.exc->source)) {
            c_promotion_t *promotion =
                (c_promotion_t *)VirtualTime_Get(po->pr.exc->source);
            vinfo_t *promote_me = po->pr.val;
            /* NOTE: we assume that 'promote_me' is a member of the
               'po->vlocals' arrays, so that we can safely DECREF it
               now without actually releasing it. If this assumption
               is false, the psyco_finish_xxx() calls below will give
               unexpected results. */
            assert_array_contains_nonct(&po->vlocals, promote_me);
            clear_pseudo_exception(po);
            code1 = psyco_finish_promotion(po, promote_me, promotion->pflags);
            goto finished;
        }

        /* the code jumps to a stub that compiles the rest */
        if (PycException_Is(po, &EStop)) {
            clear_pseudo_exception(po);
            code1 = po->code;
            PsycoObject_Delete(po);
            goto finished;
        }

        /* check for the 'inline' pseudo-exception. */
        if (PycException_Is(po, &EInline)) {
            vinfo_t *v;

            /* po->pr.val->array contains the new sub-frame that we
               should now start to compile, inlined into the parent frame,
               which may itself be inlined (psyfunc.c:inline_room) */
            int depth = po->pr.inline_depth;
            extra_assert(depth < LE_INLINE_DEPTH);
            /* store po->vlocals away, with the inlined frame's function */
            v = psyco_save_inline_po(
                po, po->pr.val->array->items[LOC_INLINE_FUNC],
                po->pr.val->array->items[LOC_INLINE_CONT]);
            po->pr.val->array->items[LOC_INLINE_FUNC] = NULL;
            po->pr.val->array->items[LOC_INLINE_CONT] = NULL;
            /* copy po->pr.val->array to po->vlocals, and the copy of the
               previous po->vlocals to LOC_INLINING */
            po = psyco_restore_inline_po(po, &po->pr.val->array, depth + 1, v);
            stack_a = po->vlocals.items + po->pr.stack_base;
            po->pr.block_bases[depth] = po->pr.iblock;
#if !LE_HAS_EXCEPTION_TABLE
            if (psyco_generator_mode(po) == GENEXPR_INLINED)
                level_blocks(po, po->pr.next_instr);
#endif
            /* a generator compiled into its consumer's loop, resumed after
               a yield: the consumer tests eval_breaker once an item, as
               where the generator's own code resumes */
            if (psyco_generator_mode(po) == GENEXPR_INLINED) {
                int at = po->pr.next_instr;
                po->pr.from_yield =
                    le_prev(le_code(po->pr.co), &at).op == YIELD_VALUE;
            }
            /* the parent's flag waits while the frame runs */
            Psyco_ForgetClasses(po); /* the arguments' types */
            /* go on with compilation */
            clear_pseudo_exception(po);
            continue;
        }

        /* At this point, we got a real pseudo-exception. */

        /* a builtin exception set virtually becomes a virtual instance */
        pseudo_instance(po);

        /* one raised for real while a handled exception is still virtual:
           fetched, so that it is raised again with that one as its
           context once that is the thread's */
        if (PycException_Is(po, &ERtPython) && handled_innermost(po) != NULL) {
            PycException_Fetch(po);
            if (!PsycoException_MakeHandled(po))
                break;
        }

        /* a body's frame is its own, whose entry is made as any other */
        if (thrown_in == LE_THROWN_UNSTARTED) {
            int lasti = le_code_unstarted_lasti(po->pr.co);
            traceback_at(po, lasti);
#if LE_HAS_INTERPRETER_FRAME
            /* before the first traceable instruction, where a frame's
               place is never set (le_frame_set_lasti) */
            psyco_generic_call(po, cimpl_tb_lasti_set,
                               CfNoReturnValue | CfNoPython, "l", (long)lasti);
#endif
        }
        else if (thrown_in && psyco_generator_mode(po) != GENEXPR_BODY)
            thrown_traceback(po, po->pr.next_instr);
#if !LE_HAS_FRAME_INSTR_PTR
        else if (thrown_in) {
            /* ceval's throw raises with the frame's place at the yield,
               the instruction it ran last */
            int at = po->pr.next_instr;
            le_prev(le_code(po->pr.co), &at);
            PsycoTraceBack_Here(po, at);
        }
#endif
        else if (PycException_IsPython(po) &&
                 (thrown_in || (!reraised && !unwound))) {
            /* log traceback info for real Python exceptions */
            PsycoTraceBack_Here(po, po->pr.next_instr);
        }
        thrown_in = 0;
        resumed = unwound;
        unwound = 0;
        reraised = 0;

        /* An exception raised inside an inlined frame is passed to the
           parent, level by level out to the machine frame's, unless the
           level's own handlers catch it, or it is a break or continue,
           which its level's loop block takes. */
    unwind_inlined:
        if (po->pr.inline_depth && !level_catches(po, resumed,
#if LE_HAS_BREAKER_AFTER_BACK_JUMP
                                                  handler_at
#else
                                                  -1
#endif
                                                  )) {
            /* unwind the inlined frame by restoring the parent one */
            vinfo_t *v = LOC_INLINING;
            int depth = po->pr.inline_depth - 1; /* the parent's */
            bool returned = PycException_Is(po, &EReturn);
            vinfo_t *cont = v->array->items[LOC_INLINE_CONT];
            /* a generator compiled into its consumer's loop */
            bool gen = psyco_generator_mode(po) == GENEXPR_INLINED;
            bool ends_loop = level_ends_loop(po);
            bool ends_unpack = level_ends_unpack(po);
            bool stop_gives = level_stop_gives(po);
            bool absent_gives = level_tail_has(po, LE_INLINE_CONT_ABSENT);
            bool attr_error = level_tail_has(po, LE_INLINE_CONT_ATTR_ERROR);
            if (PycException_Is(po, &EYield)) {
                /* it yielded: its frame is kept in the loop's generator,
                   and FOR_ITER is compiled again, finding the value
                   (psyfunc.c:psyco_gen_inline_next) */
                vinfo_t *value = po->pr.val;
                /* made real at its next step, with every level out */
                bool escape = po->pr.inlgen_escape;
                po->pr.inlgen_escape = 0;
                po->pr.val = NULL;
                clear_pseudo_exception(po);
                if (escape) {
                    vinfo_decref(value, po);
                    value = NULL;
                }
                for (;;) {
                    po = psyco_gen_inline_yield(po, value);
                    stack_a = po->vlocals.items + po->pr.stack_base;
                    depth = po->pr.inline_depth;
                    po->pr.iblock = po->pr.block_bases[depth];
                    po->pr.block_bases[depth] = 0;
                    if (escape)
                        psyco_gen_inline_escape(po,
                                                psyco_gen_inline_stepped(po));
                    if (psyco_gen_inline_by_loop(po))
                        break;
                    /* a generator compiled in too, at a yield from of the
                       one that yielded: it pauses there, the value sent
                       in place of what it sends, as ceval leaves it */
                    POP_DECREF();
                    PUSH(psyco_vi_None());
                    po->pr.inlgen_place =
                        psyco_gen_inline_yield_from_place(po);
                }
                if (escape) {
                    /* FOR_ITER again, from its merge point */
                    po->pr.python_call = 0;
                    po->pr.proxy_write = 0;
                    at_jump_target = 1;
                    continue;
                }
                need_reference(po, value);
                continue;
            }
            /* a virtual exception's entries in the level made while it is
               the one compiled, unless the parent drops it unseen */
            if (!returned &&
                !level_drops(po, ends_loop || ends_unpack || stop_gives,
                             absent_gives) &&
                !entries_made(po, po->pr.val, po->pr.tb))
                break;
            /* its locals go in order, each block with its own last holder
               (exit_function) */
            if (po->pr.instances && !PsycoCompact_OwnBorrowed(po, NULL))
                break;
            LOC_INLINING = NULL;
            /* the continuation's values go after the frame's locals, as
               type_call drops its instance after __init__'s frame */
            v->array->items[LOC_INLINE_CONT] = NULL;
            po = psyco_restore_inline_po(po, &v->array, depth, NULL);
            stack_a = po->vlocals.items + po->pr.stack_base;
            vinfo_decref(v, po);
            po->pr.iblock = po->pr.block_bases[depth];
            po->pr.block_bases[depth] = 0;
            /* the level's RERAISE place is no handler's of the parent */
            raise_lasti = -1;
#if LE_HAS_BREAKER_AFTER_BACK_JUMP
            handler_at = -1;
#endif
            if ((!returned && !stop_gives && !absent_gives && !attr_error) ||
                gen) {
                vinfo_decref(cont, po);
                cont = NULL;
            }
            if (gen)
                psyco_gen_inline_ended(po, returned ? po->pr.val : NULL);
            /* the inlined frame went on interpreted: so may the caller,
               after the instruction that called it */
            if (resumed)
                po->pr.resume_pending = 1;
            resumed = 0; /* the caller's handlers are still to run */

            if (gen && returned) {
                /* the generator's return value, which FOR_ITER drops with
                   StopIteration's, goes after its frame, and FOR_ITER
                   restarts to end the loop; a yield from restarts to take
                   it (psyfunc.c:psyco_gen_inline_ended) */
                vinfo_decref(po->pr.val, po);
                po->pr.val = NULL;
                clear_pseudo_exception(po);
                continue;
            }
            if (PycException_Is(po, &EReturn)) {
                /* 'po' is the parent frame again, at the call the body was
                   inlined for: the result returns into it, which ends as
                   its continuation says (the top of the main loop). The
                   result may be borrowed from the body's locals, now
                   gone. */
                inline_result = po->pr.val;
                inline_cont = cont;
                left_level = true;
                po->pr.val = NULL;
                clear_pseudo_exception(po);
                need_reference(po, inline_result);
                continue;
            }

            /* a StopIteration from FOR_ITER's __next__ ends the loop, as
               FOR_ITER's own test does, adding no traceback entry */
            if (ends_loop && PycException_IsPython(po)) {
                int stop = runtime_NON_NULL_t(
                    po, PycException_Matches(po, PyExc_StopIteration));
                if (stop < 0)
                    break;
                if (stop) {
                    PycException_Clear(po);
                    if (!LE_HAS_FOR_ITER_EXIT_KEEPS_ITER)
                        POP_DECREF();
                    po->pr.next_instr =
                        le_instr(le_code(po->pr.co), po->pr.next_instr).target;
                    opcode = FOR_ITER;
                    at_jump_target = 1;
                    continue;
                }
            }

            /* a StopIteration from UNPACK_SEQUENCE's __next__ ends its
               iterator, the instruction compiled again to see it */
            if (ends_unpack && PycException_IsPython(po)) {
                int stop = runtime_NON_NULL_t(
                    po, PycException_Matches(po, PyExc_StopIteration));
                if (stop < 0)
                    break;
                if (stop) {
                    PycException_Clear(po);
                    unpacked_so_far(po)->source =
                        VirtualTime_New(&psyco_unpacked_all);
                    continue;
                }
            }

            /* a StopIteration from next()'s __next__ gives the default
               as the call's result, adding no traceback entry */
            /* the same for an AttributeError from hasattr's or getattr's
               __getattr__, which gives False or the default */
            if ((stop_gives || absent_gives) && !returned) {
                int stop =
                    PycException_IsPython(po)
                        ? runtime_NON_NULL_t(
                              po, PycException_Matches(
                                      po, stop_gives ? PyExc_StopIteration
                                                     : PyExc_AttributeError))
                        : 0;
                if (stop < 0) {
                    vinfo_decref(cont, po);
                    break;
                }
                if (stop) {
                    PycException_Clear(po);
                    inline_result = cont->array->items[LE_CONT_SAVED];
                    vinfo_incref(inline_result);
                    inline_cont = cont;
                    continue;
                }
                vinfo_decref(cont, po);
                cont = NULL;
            }

            /* an unpack's items and iterator dropped in ceval's order */
            if (PycException_IsPython(po) && unpacked_so_far(po) != NULL)
                unpack_failed(po, 0, NULL);

            /* stack unwind goes on in the parent frame: a virtual
               exception stays so, with its entry for the parent */
            if (PsycoException_IsVirtual(po->pr.val) && !gen && cont == NULL)
                PsycoTraceBack_Here(po, po->pr.next_instr);
            else if (PycException_IsPython(po) &&
                     compute_and_raise_exception(po)) {
                /* force the exception to be recorded on inner frame
                   before we can record its traceback on the parent frame */
                clear_pseudo_exception(po);
                PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)),
                                   NULL);
                /* PEP 479, as gen_send_ex, for a generator */
                if (gen && !psyco_generic_call(po, cimpl_generator_stop,
                                               CfNoReturnValue, "l", 0L))
                    break;
                /* a load's __getattr__ or __getattribute__, as
                   PyObject_GetAttr after it */
                if (cont != NULL &&
                    !PsycoObject_AttributeErrorContext(
                        po, cont->array->items[LE_CONT_SAVED],
                        cont->array->items[LE_CONT_SAVED + 1])) {
                    vinfo_decref(cont, po);
                    break;
                }
                PsycoTraceBack_Here(po, po->pr.next_instr);
            }
            if (cont != NULL) {
                vinfo_decref(cont, po);
                cont = NULL;
            }
            /* an inlined parent, at a call or a yield from, catches
               nothing there: on to its own parent */
            if (depth)
                goto unwind_inlined;
        }

#if LE_HAS_EXCEPTION_TABLE
        /* the handler the exception table gives for the instruction that
           raised, as ceval's exception_unwind: the stack cut to the
           handler's depth, the place of the instruction pushed if the
           handler wants it, then the exception caught (cimpl_catch). A
           virtual exception is raised for real first, so that the run-time
           code can fetch it. Pseudo-exceptions have no handler, and an
           exception from a frame ceval went on with has been through its
           handlers there. */
        if (PycException_IsPython(po) && !resumed) {
            le_handler_t h;
            int lasti = raise_lasti >= 0
                            ? raise_lasti
                            : le_lasti_of(le_place(le_code(po->pr.co),
                                                   po->pr.next_instr));
            int handler_pos = po->pr.next_instr;
            bool found;
            raise_lasti = -1;
#if LE_HAS_EXCEPTION_TABLE
            if (handler_at >= 0)
                handler_pos = handler_at;
            handler_at = -1;
#endif
            found = le_handler_find(po->pr.co, handler_pos, &h);
            if (found && async_for_ended(po, &h)) {
                /* on past the END_ASYNC_FOR, which pops the item under
                   the exception, the exception never made */
                int next_instr;
                clear_pseudo_exception(po);
                while (STACK_LEVEL() > h.depth - 1) POP_DECREF();
                JUMPTO(le_instr(le_code(po->pr.co), h.handler).next);
                SAVE_NEXT_INSTR(next_instr);
                po->pr.resume_pending = 1;
            }
            else if (found && PsycoException_IsVirtual(po->pr.val)) {
                /* a virtual exception is caught as it is, with its
                   traceback so far */
                int next_instr;
                vinfo_t *inst = po->pr.val;
                po->pr.val = NULL;
                if (po->pr.tb != NULL) {
                    PsycoException_SetItem(po, inst, iEXC_TRACEBACK,
                                           po->pr.tb);
                    po->pr.tb = NULL;
                }
                clear_pseudo_exception(po);
                while (STACK_LEVEL() > h.depth) POP_DECREF();
                if (h.lasti)
                    PUSH(offset_int(lasti));
                PUSH(inst);
                JUMPTO(h.handler);
                SAVE_NEXT_INSTR(next_instr);
            }
            else if (found) {
                int next_instr;
                vinfo_t *v, *vts;
                if (!compute_and_raise_exception(po))
                    break;
                clear_pseudo_exception(po);
                while (STACK_LEVEL() > h.depth) POP_DECREF();
                if (h.lasti)
                    PUSH(offset_int(lasti));
                vts = le_tstate_load(po);
                if (vts == NULL)
                    break;
                v = psyco_generic_call(po, cimpl_catch, CfCommonNewRefPyObject,
                                       "v", vts);
                vinfo_decref(vts, po);
                if (v == NULL)
                    break;
                PUSH(v);
                JUMPTO(h.handler);
                SAVE_NEXT_INSTR(next_instr);
                /* a callee that raised may have started tracing */
                po->pr.resume_pending = 1;
            }
        }
#endif

        /* Unwind the Python stack until we find a handler for
           the (pseudo) exception. You will recognize here
           ceval.c's stack unwinding code. */

        while (po->pr.iblock >
               (po->pr.inline_depth
                    ? po->pr.block_bases[po->pr.inline_depth - 1]
                    : 0)) {
            le_block_t *b = block_pop(po);

            if (b->b_type == SETUP_LOOP && PycException_Is(po, &EContinue)) {
                /* For a continue inside a try block,
                   don't pop the block for the loop. */
                int next_instr;
                block_setup(po, b->b_type, b->b_handler, b->b_level);
                JUMPTO(CompileTime_Get(po->pr.val->source)->value);
                clear_pseudo_exception(po);
                SAVE_NEXT_INSTR(next_instr);
                break;
            }

            if (b->b_type == EXCEPT_HANDLER) {
                /* leaving an except clause by any (pseudo) exception; a
                   virtual one is raised first, while the exception handled
                   here is still its context, or a virtual instance takes
                   it as its context (unwind_except_handler) */
                if (PycException_IsPython(po) &&
                    !PycException_Is(po, &ERtPython) &&
                    !PsycoException_IsVirtual(po->pr.val)) {
                    if (!compute_and_raise_exception(po))
                        break;
                    clear_pseudo_exception(po);
                    PycException_Raise(
                        po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
                }
                unwind_except_handler(po, b, true);
                continue;
            }

            /* clear the stack up to b->b_level */
            while (STACK_LEVEL() > b->b_level) {
                POP_DECREF(); /* no NULLs here */
            }
            if (b->b_type == SETUP_LOOP && PycException_Is(po, &EBreak)) {
                int next_instr;
                clear_pseudo_exception(po);
                JUMPTO(b->b_handler);
                SAVE_NEXT_INSTR(next_instr);
                break;
            }
            if ((b->b_type == SETUP_EXCEPT || b->b_type == SETUP_FINALLY) &&
                PycException_IsPython(po)) {
                /* as 3.7 ceval: an EXCEPT_HANDLER block over six stack items
                   (see cimpl_push_exc_info), for a finally block too, so that
                   the exception is the handled one inside it; END_FINALLY
                   re-raises it from the top three. A virtual exception is
                   raised for real first, so that the run-time code can fetch
                   it. */
                int next_instr, i, handler = b->b_handler;
                vinfo_array_t *array;
                vinfo_t *ok;
                if (PsycoException_IsVirtual(po->pr.val) &&
                    !psyco_handler_awaits(po->pr.co, handler)) {
                    /* a virtual exception is caught as it is, the thread's
                       handled exception unchanged: its six items with a
                       marker for the saved ones */
                    vinfo_t *inst = po->pr.val;
                    vinfo_t *tb = po->pr.tb;
                    vinfo_t *type = PsycoException_Item(inst, iOB_TYPE);
                    po->pr.val = NULL;
                    po->pr.tb = NULL;
                    vinfo_incref(type);
                    if (tb != NULL) {
                        vinfo_incref(tb);
                        PsycoException_SetItem(po, inst, iEXC_TRACEBACK, tb);
                    }
                    clear_pseudo_exception(po);
                    block_setup(po, EXCEPT_HANDLER, -1,
                                STACK_LEVEL()); /* reuses *b */
                    PUSH(psyco_vi_None());
                    PUSH(handled_marker(po, inst, tb));
                    PUSH(psyco_vi_None());
                    PUSH(tb != NULL ? tb : psyco_vi_None());
                    PUSH(inst);
                    PUSH(type);
                    JUMPTO(handler);
                    SAVE_NEXT_INSTR(next_instr);
                    break;
                }
                if (!compute_and_raise_exception(po))
                    break;
                clear_pseudo_exception(po);
                block_setup(po, EXCEPT_HANDLER, -1,
                            STACK_LEVEL()); /* reuses *b */
                array = array_new(6);
                ok = psyco_generic_call(po, cimpl_push_exc_info,
                                        CfNoReturnValue, "A", array);
                if (ok == NULL) {
                    array_release(array);
                    break;
                }
                for (i = 0; i < 6; i++) PUSH(array->items[i]);
                array_release(array);
                JUMPTO(handler);
                SAVE_NEXT_INSTR(next_instr);
                /* a coroutine's handler that can await runs in ceval,
                   which suspends the coroutine in it with its handled
                   exception (mergepoints.c:handler_yields_kept) */
                if (psyco_handler_awaits(po->pr.co, handler)) {
                    if (psyco_can_go_interpreted(po) && !frame_by_record(po))
                        po->pr.go_interpreted = 1;
                    else if (!frame_hands_off(po, handler))
                        break;
                }
                else
                    /* a callee that raised may have started tracing */
                    po->pr.resume_pending = 1;
                break;
            }
            if (b->b_type == SETUP_FINALLY) {
                /* a pseudo-exception (EReturn, EBreak, EContinue) entering a
                   finally block: unlike Python, it is pushed as a single
                   3-tuple, which END_FINALLY tells apart from an exception
                   type and re-raises */
                int next_instr;
                vinfo_t *exc_info = PsycoTuple_New(3, NULL);
                PycException_Fetch(po);
                PsycoTuple_SET_ITEM(exc_info, 0, po->pr.exc);
                PsycoTuple_SET_ITEM(exc_info, 1, po->pr.val);
                PsycoTuple_SET_ITEM(exc_info, 2, po->pr.tb);
                po->pr.exc = NULL;
                po->pr.val = NULL;
                po->pr.tb = NULL;
                PUSH(exc_info);
                JUMPTO(b->b_handler);
                SAVE_NEXT_INSTR(next_instr);
                break;
            }
        } /* end of unwind stack */

        /* End the function if we still have a (pseudo) exception, or
           leave the inlined generator whose blocks didn't catch it */
        if (PycException_Occurred(po)) {
            if (po->pr.inline_depth)
                goto unwind_inlined;
            break;
        }
        /* a handler is reached without passing 'fine'. Not at the top
           of the main loop: an instruction restarted after a promotion would
           forget the promoted type again, for ever */
        Psyco_ForgetClasses(po);
    }

    /* function return (either by RETURN or by exception). */
    while ((code1 = exit_function(po)) == NULL) {
        /* If LOC_EXCEPTION is still set after exit_function(), it
           means an exception was raised while handling the function
           return... In this case, we do a function return again,
           this time with the newly raised exception. */
    }

finished:
#if ALL_CHECKS
    if (PyErr_Occurred()) {
        fprintf(stderr,
                "psyco: unexpected Python exception during compilation:\n");
        PyErr_WriteUnraisable(Py_None);
    }
#endif

#if LE_CODESTATS
    if (cs_owner == po)
        codestats_flush(po);
    cs_owner = cs_saved_owner;
#endif
    le_compile_headroom_take();

    PyErr_Restore(old_py_exc, old_py_val, old_py_tb);
    return code1;
}
