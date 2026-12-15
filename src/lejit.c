#include "returns.h"
#include "Python/frames.h"
#include "Python/pycompiler.h"
#include "Python/pyruntime.h"
#include "Objects/pmethodobject.h"
#include "Objects/pobject.h"
#include "Objects/ptypeobject.h"
#include "Objects/pstrbuild.h"
#include "Objects/pformat.h"
#include "blockmem.h"
#include "codemanager.h"
#include "dispatcher.h"
#include "mergepoints.h"
#include "Modules/pcapi.h"
#include "psyco.h"
#include "psyfunc.h"
#include "eval_hook.h"
#include "testing.h"
#include "le_features_gen.h"

#include "initialize.h"
#include "Python/settings.h"

static void
initialize_all_files(void)
{
    psyco_processor_init();
    le_signals_init();
    psyco_compiler_init();
    psyco_codegen_init();
    psyco_pycompiler_init();
    psyco_frames_init();
    le_settings_init();
    psyco_bltinmodule_init();
    psy_object_init();
    psy_bytesobject_init();
    psy_classobject_init();
    psy_descrobject_init();
    psy_dictobject_init();
    psy_floatdigits_init();
    psy_floatobject_init();
    psy_funcobject_init();
    psy_iterobject_init();
    psy_listobject_init();
    psy_longobject_init();
    psy_methodobject_init();
    psy_rangeobject_init();
    psy_setobject_init();
    psy_sliceobject_init();
    psy_excobject_init();
    psy_tupleobject_init();
    psy_typeobject_init();
    psy_convert_init();
    psy_unicodeobject_init();
    psy_format_init();
    psy_strbuild_init();
    psy_searchobject_init();
    psy_weakrefobject_init();
    psyco_initmath();
    codemanager_init();
    le_blockmem_init(); /* after codemanager_init, which tells tracemalloc */
    psycofunction_init();
}

DEFINEFN
void
psyco_out_of_memory(char *filename, int lineno)
{
    char *msg;
    if (le_compiler()->guard != NULL)
        psyco_guard_abandon();
    if (PyErr_Occurred()) {
        PyErr_Print();
        msg = "psyco cannot recover from the error above";
    }
    else
        msg = "psyco: out of memory";
    fprintf(stderr, "%s:%d: ", filename, lineno);
    Py_FatalError(msg);
}

#if LE_TRACE
/**************************************************************
 * LeJIT Debug Trace hooks
 *************************************************************/
DEFINEFN
void
le_trace_begin_simple_code(code_t *code)
{
}

DEFINEFN
void
le_trace_end_simple_code(code_t *code)
{
}

DEFINEFN
void
le_trace_begin_code(PsycoObject *po)
{
}

DEFINEFN
void
le_trace_end_code(PsycoObject *po)
{
}

DEFINEFN
void
le_trace_jump(code_t *location, code_t *target)
{
}

DEFINEFN
void
le_trace_jump_reg(code_t *location, int reg_target)
{
}

DEFINEFN
void
le_trace_jump_cond(code_t *location, code_t *not_taken, code_t *taken)
{
}

DEFINEFN
void
le_trace_patch_rel32(code_t *end, code_t *target)
{
}

DEFINEFN
void
le_trace_patch_word(void *at, long value)
{
}

DEFINEFN
void
le_trace_call(code_t *location, code_t *call_target)
{
}

DEFINEFN
void
le_trace_call_reg(code_t *location, int reg_call_target)
{
}

DEFINEFN
void
le_trace_return(code_t *location, int stack_adjust)
{
}

DEFINEFN
void
le_trace_unify(PsycoObject *po, CodeBufferObject *match)
{
}
#endif

/* A record hangs off its code object as a weak reference of LeJIT's own
   type rather than in co_extra: code_dealloc calls the co_extra free
   functions of whichever interpreter is current, and on 3.7 a
   subinterpreter's table is never initialised (PyInterpreterState_New),
   so main-interpreter garbage that a subinterpreter's collection frees
   would call junk. A weak reference's callback runs in any interpreter.
   The record lives inside the reference, which the GC doesn't track; LeJIT
   holds one reference to it while it is attached (or being freed), and
   its pieces hold the compiled code (codemanager.c). It is visible
   only to weakref.getweakrefs on the code object. */
DEFINEVAR le_code_extra_t *le_code_extras = NULL;
static long next_serial = 0;

DEFINEVAR PyTypeObject CodeRecord_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit._core.code_record",
    .tp_basicsize = sizeof(code_record_t),
    .tp_flags = Py_TPFLAGS_DEFAULT,
};
static PyObject *record_died_fn = NULL;

#define RECORD_OF(px) \
    ((code_record_t *)((char *)(px) - offsetof(code_record_t, x)))

DEFINEFN co_report_t *
le_code_extra_free(le_code_extra_t *x)
{
    co_report_t *report = x->merge_points;
    le_returns_free(x->returns);
#if LE_HAS_MONITORING
    le_own_tools_forget(x);
#endif
    le_pieces_release(x);
    Py_XDECREF(x->entry_point);
    x->entry_point = NULL;
    psyco_entry_globals_release(x->entry_globals_held, false);
    x->entry_globals_held = NULL;
    le_more_entries_drop(x, NULL, NULL);
    Py_CLEAR(x->body_entry[0]);
    Py_CLEAR(x->body_entry[1]);
    Py_CLEAR(x->body_pauses);
    le_del_entries_clear(x);
    le_records_untrack(x);
    if (x->prev != NULL)
        x->prev->next = x->next;
    else
        le_code_extras = x->next;
    if (x->next != NULL)
        x->next->prev = x->prev;
    Py_DECREF(RECORD_OF(x));
    return report;
}

DEFINEFN void
le_more_entries_drop(le_code_extra_t *x, PyObject *globals, le_piece_t *p)
{
    le_more_entry_t **at = &x->more_entries, *e;
    while ((e = *at) != NULL) {
        if (globals != NULL ? e->globals == globals
            : p != NULL     ? e->codebuf != Py_None &&
                              ((CodeBufferObject *)e->codebuf)->piece == p
                        : true) {
            psyco_entry_globals_release(e->globals_held, globals != NULL);
            *at = e->next;
            Py_DECREF(e->codebuf);
            PyMem_Free(e);
        }
        else
            at = &e->next;
    }
}

DEFINEFN void
le_code_globals_freed(PyObject *globals)
{
    le_code_extra_t *x;
    for (x = le_code_extras; x != NULL; x = x->next) {
        if (x->entry_globals == globals) {
            x->entry_globals = NULL;
            psyco_entry_globals_release(x->entry_globals_held, true);
            x->entry_globals_held = NULL;
        }
        if (x->more_entries != NULL)
            le_more_entries_drop(x, globals, NULL);
    }
    for (x = le_code_extras; x != NULL; x = x->next)
        if (x->del_globals == globals)
            le_del_entries_clear(x);
}

DEFINEFN void
le_code_extra_freed(le_code_extra_t *x, le_piece_t *p)
{
    CodeBufferObject *entry = (CodeBufferObject *)x->entry_point;
    PyObject *k, *v;
    Py_ssize_t pos = 0;
    int i;
    if (entry != NULL && (PyObject *)entry != Py_None && entry->piece == p) {
        x->entry_point = NULL;
        Py_DECREF(entry);
        x->unsupported = 0;
        x->entry_globals = x->entry_builtins = NULL;
        psyco_entry_globals_release(x->entry_globals_held, false);
        x->entry_globals_held = NULL;
        x->frameless = 0;
    }
    le_more_entries_drop(x, NULL, p);
    /* a generator body's entries in 'p', compiled again at its next start
       or pause; the pauses all go, which a new body_pauses' epoch tells the
       pauses that kept one (generators.c:pause_entry) */
    for (i = 0; i < 2; i++) {
        entry = (CodeBufferObject *)x->body_entry[i];
        if (entry != NULL && (PyObject *)entry != Py_None && entry->piece == p)
            Py_CLEAR(x->body_entry[i]);
    }
    while (x->body_pauses != NULL && PyDict_Next(x->body_pauses, &pos, &k, &v))
        if (((CodeBufferObject *)PyTuple_GET_ITEM(v, 0))->piece == p) {
            Py_CLEAR(x->body_pauses);
            break;
        }
    pos = 0;
    while (x->del_entries != NULL && PyDict_Next(x->del_entries, &pos, &k, &v))
        if (v != Py_None && ((CodeBufferObject *)v)->piece == p) {
            le_del_entries_clear(x);
            break;
        }
    /* with none left, the next start's globals have the body */
    if (x->body_entry[0] == NULL && x->body_entry[1] == NULL &&
        x->body_pauses == NULL)
        x->body_globals = x->body_builtins = NULL;
    /* the serial stays: the code object lives, and code compiled for it
       that is still reached replays with it */
}

static int
weakref_is_dead(PyObject *ref)
{
#ifdef PyWeakref_GET_OBJECT
    return PyWeakref_GET_OBJECT(ref) == Py_None;
#else
    PyObject *obj;
    if (PyWeakref_GetRef(ref, &obj) <= 0)
        return 1;
    Py_DECREF(obj);
    return 0;
#endif
}

/* Records whose code died while a compile was open on some thread: that
   compile may hold their contents, so they are freed by a pending call
   once no compile is open. LeJIT's reference keeps each meanwhile. */
static code_record_t **queued = NULL;
static int nqueued = 0, queuedcap = 0;
DEFINEVAR bool le_records_queued = false;

static void
record_free(code_record_t *r)
{
    psyco_report_free(le_code_extra_free(&r->x));
}

static int
records_free_pending(void *arg)
{
    if (le_compiles_open > 0)
        return 0; /* asked again when the last compile ends */
    le_records_queued = false;
    while (nqueued > 0) record_free(queued[--nqueued]);
    return 0;
}

DEFINEFN bool
le_records_pending_is_own(int (*func)(void *))
{
    return func == records_free_pending;
}

DEFINEFN void
le_records_free_queued(void)
{
    PyObject *t, *v, *tb;
    PyErr_Fetch(&t, &v, &tb);
    if (le_pending_call_add(records_free_pending, NULL) != 0)
        PyErr_Clear(); /* a full queue: asked again at the next end */
    PyErr_Restore(t, v, tb);
}

/* the weak reference's callback; anyone can fetch it from a live
   reference (__callback__) and call it */
static PyObject *
record_died(PyObject *self, PyObject *ref)
{
    code_record_t *r = (code_record_t *)ref;
    if (Py_TYPE(ref) == &CodeRecord_Type && r->attached &&
        weakref_is_dead(ref)) {
        r->attached = 0;
        if (le_compiles_open == 0)
            record_free(r);
        else if (le_grow_raw(&queued, &queuedcap, nqueued + 1, 16,
                             sizeof *queued) == 0) {
            queued[nqueued++] = r;
            le_records_queued = true;
        }
        else
            return PyErr_NoMemory();
    }
    Py_RETURN_NONE;
}

static PyMethodDef record_died_def = {"le_record_died", record_died, METH_O,
                                      NULL};

/* unlinked without its callback; freeing it is the caller's */
DEFINEFN
le_code_extra_t *
le_code_extra_detach(PyCodeObject *co)
{
    le_code_extra_t *x = le_code_extra_get(co);
    if (x != NULL) {
        RECORD_OF(x)->attached = 0;
        _PyWeakref_ClearRef(&RECORD_OF(x)->wr);
    }
    return x;
}

DEFINEFN
le_code_extra_t *
le_code_extra(PyCodeObject *co)
{
    le_code_extra_t *x = le_code_extra_get(co);
    PyObject *args;
    code_record_t *r;
    bool outermost = le_compiler()->depth == 0;
    if (x != NULL)
        return x;
    args = PyTuple_Pack(2, (PyObject *)co, record_died_fn);
    if (args == NULL)
        return NULL;
    /* zeroed, and tracked by the GC, which has nothing to find in it */
    if (outermost)
        le_untraced_begin();
    r = (code_record_t *)_PyWeakref_RefType.tp_new(&CodeRecord_Type, args,
                                                   NULL);
    if (outermost)
        le_untraced_end();
    Py_DECREF(args);
    if (r == NULL)
        return NULL;
    PyObject_GC_UnTrack(r);
    /* making it can let the GIL go, to another thread that gave the code
       its record meanwhile: that one stays */
    {
        PyWeakReference *w = (PyWeakReference *)co->co_weakreflist;
        for (; w != NULL; w = w->wr_next)
            if (Py_TYPE(w) == &CodeRecord_Type && w != &r->wr) {
                _PyWeakref_ClearRef(&r->wr);
                Py_DECREF(r);
                return &((code_record_t *)w)->x;
            }
    }
    r->attached = 1;
    r->x.serial = ++next_serial;
    r->x.next = le_code_extras;
    if (le_code_extras != NULL)
        le_code_extras->prev = &r->x;
    le_code_extras = &r->x;
#if LE_HAS_MONITORING
    /* tools a code was given before LeJIT saw it */
    if (le_own_tools_seen(co, &r->x) < 0)
        PyErr_Clear(); /* tried again at the next eval breaker */
#endif
    return &r->x;
}

static int
code_records_init(void)
{
    CodeRecord_Type.tp_base = &_PyWeakref_RefType;
    if (PyType_Ready(&CodeRecord_Type) < 0)
        return -1;
    record_died_fn = PyCFunction_New(&record_died_def, NULL);
    return record_died_fn == NULL ? -1 : 0;
}

DEFINEFN
int
psyco_fatal_error(char *msg, char *filename, int lineno)
{
    fprintf(stderr, "\n%s:%d: %s\n", filename, lineno, msg);
    Py_FatalError("Psyco assertion failed");
    return 0;
}

/* sys's dict, which PySys_GetObject reads: taken at import, as from 3.13
   CPython reads it only through calls that report their failures */
static PyObject *sys_dict = NULL;

DEFINEFN PyObject *
le_dict_item(PyObject *d, const char *name)
{
    PyObject *t, *v, *tb, *key, *item = NULL;
    PyErr_Fetch(&t, &v, &tb);
    key = PyUnicode_FromString(name);
    if (key != NULL) {
        item = PyDict_GetItemWithError(d, key);
        Py_DECREF(key);
    }
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return item;
}

DEFINEFN PyObject *
le_sys_dict(void)
{
    return sys_dict;
}

/* every full collection reads it: its key is made once */
DEFINEFN PyObject *
le_modules_dict(void)
{
    static PyObject *key = NULL;
    PyObject *t, *v, *tb, *m = NULL;
    if (sys_dict == NULL)
        return NULL;
    PyErr_Fetch(&t, &v, &tb);
    if (key == NULL)
        key = PyUnicode_InternFromString("modules");
    if (key != NULL)
        m = PyDict_GetItemWithError(sys_dict, key);
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return m != NULL && PyDict_Check(m) ? m : NULL;
}

static const char MODULE_NAME[] = "lejit._core";

/* Importing lejit._core sets nothing up and hooks nothing: the first _start
   sets up the compiler, and _start and _stop put in or take out the eval
   hook; each does nothing if that is done already. The API is in Python
   (lejit/__init__.py). */
DEFINEVAR int le_set_up = 0;
static int le_running = 0;

static PyObject *
le_start(PyObject *self, PyObject *unused)
{
    if (!le_set_up) {
        initialize_all_files();
        le_set_up = 1;
        PsycoCapi_Start();
    }
    if (!le_running) {
        if (le_entry_install() < 0)
            return NULL;
        le_running = 1;
    }
    Py_RETURN_NONE;
}

static PyObject *
le_stop(PyObject *self, PyObject *unused)
{
    if (le_running) {
        if (le_entry_remove() < 0) {
            PyErr_SetString(
                PyExc_RuntimeError,
                "lejit.stop(): another frame evaluator was installed"
                " over LeJIT's, so it can't be taken out");
            return NULL;
        }
        le_running = 0;
    }
    Py_RETURN_NONE;
}

/* The structs psyco.h copies from CPython's source, because no installed
   header declares them, can't be checked against the headers when LeJIT is
   built. lejit._core._build['layouts'] has the size of each copy; _layouts()
   what the running interpreter shows of it: the same size where the fields
   of one it makes read through the copy as they should, or what is wrong.
   lejit.runtime_features calls it in a subprocess. */
static int
add_layout(PyObject *d, const char *name, Py_ssize_t size, int fields_ok)
{
    PyObject *v = fields_ok ? PyLong_FromSsize_t(size)
                            : PyUnicode_FromFormat(
                                  "not as LeJIT's copy (size %zd)", size);
    int err = v == NULL || PyDict_SetItemString(d, name, v) < 0;
    Py_XDECREF(v);
    return err ? -1 : 0;
}

/* d.__sizeof__(), or -1 with an error set */
static Py_ssize_t
dict_sizeof(PyObject *d)
{
    PyObject *size = PyObject_CallMethod(d, "__sizeof__", NULL);
    Py_ssize_t result = size == NULL ? -1 : PyLong_AsSsize_t(size);
    Py_XDECREF(size);
    return result;
}

/* The size of the header of d's keys, which hold one item, key: value, read
   through psyco.h's copy: what d's size 'whole' (dict.__sizeof__) counts
   past the index bytes and the entries. -1 if they don't read as they
   should, their entries holding the hash or not as 'hashed' says. */
static Py_ssize_t
keys_header(PyObject *d, Py_ssize_t whole, PyObject *key, PyObject *value,
            bool hashed)
{
    le_dictkeys_t *k = (le_dictkeys_t *)((PyDictObject *)d)->ma_keys;
    Py_ssize_t size = le_dict_size(k), usable = size * 2 / 3;
    Py_ssize_t entry =
        hashed ? sizeof(le_dictentry_t) : 2 * sizeof(PyObject *);
    PyObject **e;
    if (k->dk_refcnt != 1 || size < 8 || (size & (size - 1)) != 0 ||
        size > 0xff || k->dk_nentries != 1 || k->dk_usable != usable - 1 ||
#if LE_HAS_DICT_KEYS_KIND
        k->dk_log2_index_bytes != k->dk_log2_size ||
#else
        k->dk_lookup == NULL ||
#endif
        le_dict_hashed(k) != hashed)
        return -1;
    e = le_dict_key_slot(k, 0);
    if (e[0] != key || e[1] != value ||
        le_dict_hash(k, 0) != PyObject_Hash(key))
        return -1;
    return whole - (Py_ssize_t)sizeof(PyDictObject) - size - entry * usable;
}

static PyObject *
le_layouts(PyObject *self, PyObject *unused)
{
    PyObject *result = PyDict_New(), *list = PyList_New(0), *d = PyDict_New();
    PyObject *it = NULL, *tuple = NULL, *r = NULL, *rit = NULL, *one = NULL,
             *cm = NULL, *sm = NULL;
    int ok;
    if (result == NULL || list == NULL || d == NULL)
        goto error;

    /* Objects/iterobject.c's seqiterobject, whose layout piterobject.c also
       uses for the list and tuple iterators of Objects/listobject.c and
       Objects/tupleobject.c */
    it = PySeqIter_New(list);
    if (it == NULL)
        goto error;
    ok = PySeqIter_Type.tp_basicsize == sizeof(seqiterobject) &&
         ((seqiterobject *)it)->it_seq == list &&
         ((seqiterobject *)it)->it_index == 0;
    Py_DECREF(it);
    it = PyObject_GetIter(list);
    if (it == NULL)
        goto error;
    ok = ok && Py_TYPE(it) == &PyListIter_Type &&
         PyListIter_Type.tp_basicsize == sizeof(seqiterobject) &&
         ((seqiterobject *)it)->it_seq == list &&
         ((seqiterobject *)it)->it_index == 0;
    Py_DECREF(it);
    /* a tuple of one */
    tuple = PyTuple_Pack(1, list);
    it = tuple ? PyObject_GetIter(tuple) : NULL;
    if (it == NULL)
        goto error;
    ok = ok && Py_TYPE(it) == &PyTupleIter_Type &&
         PyTupleIter_Type.tp_basicsize == sizeof(seqiterobject) &&
         ((seqiterobject *)it)->it_seq == tuple &&
         ((seqiterobject *)it)->it_index == 0;
    if (add_layout(result, "seqiterobject", PySeqIter_Type.tp_basicsize, ok) <
        0)
        goto error;

    /* Objects/rangeobject.c's rangeobject and rangeiterobject, of range(1, 7,
       2): 3 items */
    r = PyObject_CallFunction((PyObject *)&PyRange_Type, "iii", 1, 7, 2);
    rit = r ? PyObject_GetIter(r) : NULL;
    if (rit == NULL)
        goto error;
    ok = PyRange_Type.tp_basicsize == sizeof(rangeobject);
    if (ok) {
        rangeobject *ro = (rangeobject *)r;
        PyObject *fields[4] = {ro->start, ro->stop, ro->step, ro->length};
        long want[4] = {1, 7, 2, 3};
        int i;
        for (i = 0; ok && i < 4; i++)
            ok = PyLong_CheckExact(fields[i]) &&
                 PyLong_AsLong(fields[i]) == want[i];
    }
    if (add_layout(result, "rangeobject", PyRange_Type.tp_basicsize, ok) < 0)
        goto error;
    ok = Py_TYPE(rit) == &PyRangeIter_Type &&
         PyRangeIter_Type.tp_basicsize == sizeof(rangeiterobject) &&
#if LE_HAS_RANGE_ITER_INDEX
         ((rangeiterobject *)rit)->index == 0 &&
#endif
         ((rangeiterobject *)rit)->start == 1 &&
         ((rangeiterobject *)rit)->step == 2 &&
         ((rangeiterobject *)rit)->len == 3;
    if (add_layout(result, "rangeiterobject", PyRangeIter_Type.tp_basicsize,
                   ok) < 0)
        goto error;

    /* the reverse iterators of a tuple of one and of a list */
    Py_XDECREF(it);
    it = PyObject_CallFunctionObjArgs((PyObject *)&PyReversed_Type, tuple,
                                      NULL);
    if (it == NULL)
        goto error;
    ok = Py_TYPE(it) == &PyReversed_Type &&
         PyReversed_Type.tp_basicsize == sizeof(reverseiterobject) &&
         ((reverseiterobject *)it)->seq == tuple &&
         ((reverseiterobject *)it)->index == 0;
    Py_DECREF(it);
    it =
        PyObject_CallFunctionObjArgs((PyObject *)&PyReversed_Type, list, NULL);
    if (it == NULL)
        goto error;
    ok = ok && Py_TYPE(it) == &PyListRevIter_Type &&
         PyListRevIter_Type.tp_basicsize == sizeof(reverseiterobject) &&
         ((reverseiterobject *)it)->seq == list &&
         ((reverseiterobject *)it)->index == -1;
    if (add_layout(result, "reverseiterobject", PyReversed_Type.tp_basicsize,
                   ok) < 0)
        goto error;

    /* Objects/funcobject.c's classmethod and staticmethod, of a list */
    cm = PyClassMethod_New(list);
    sm = cm ? PyStaticMethod_New(list) : NULL;
    if (sm == NULL)
        goto error;
    ok = PyClassMethod_Type.tp_basicsize == sizeof(le_wrapped_callable) &&
         PyStaticMethod_Type.tp_basicsize == sizeof(le_wrapped_callable) &&
         ((le_wrapped_callable *)cm)->callable == list &&
         ((le_wrapped_callable *)sm)->callable == list;
    if (add_layout(result, "classmethod", PyClassMethod_Type.tp_basicsize,
                   ok) < 0)
        goto error;

    /* the dict keys and entries: a dict of one item has keys of its own,
       whose size dict.__sizeof__ counts from the real structs. Where keys
       have a kind, a str key's entries hold no hash, an int key's do. */
    one = PyLong_FromLong(1);
    if (one == NULL || PyDict_SetItem(d, one, one) < 0)
        goto error;
    {
        Py_ssize_t whole = dict_sizeof(d), header;
        if (whole == -1)
            goto error;
        header = keys_header(d, whole, one, one, true);
#if LE_HAS_DICT_KEYS_KIND
        PyObject *s = PyDict_New(), *name = PyUnicode_FromString("one");
        Py_ssize_t whole_str;
        if (s == NULL || name == NULL || PyDict_SetItem(s, name, one) < 0 ||
            (whole_str = dict_sizeof(s)) == -1) {
            Py_XDECREF(s);
            Py_XDECREF(name);
            goto error;
        }
        if (keys_header(s, whole_str, name, one, false) != header)
            header = -1;
        Py_DECREF(s);
        Py_DECREF(name);
#endif
        if (add_layout(result, "PyDictKeysObject",
                       header >= 0 ? header : whole, header >= 0) < 0)
            goto error;
    }
    Py_DECREF(sm);
    Py_DECREF(cm);
    Py_DECREF(one);
    Py_DECREF(rit);
    Py_DECREF(r);
    Py_DECREF(it);
    Py_DECREF(tuple);
    Py_DECREF(list);
    Py_DECREF(d);
    return result;
error:
    Py_XDECREF(sm);
    Py_XDECREF(cm);
    Py_XDECREF(one);
    Py_XDECREF(rit);
    Py_XDECREF(r);
    Py_XDECREF(it);
    Py_XDECREF(tuple);
    Py_XDECREF(list);
    Py_XDECREF(d);
    Py_XDECREF(result);
    return NULL;
}

static PyMethodDef module_methods[] = {
    {"_start", le_start, METH_NOARGS, "Put in the eval hook (lejit.start)."},
    {"_stop", le_stop, METH_NOARGS, "Take out the eval hook (lejit.stop)."},
    {"_standin", le_standin_add, METH_VARARGS,
     "Compile a standin in place of a builtin (lejit._internal.standin)."},
    {"_real", le_standin_real, METH_O,
     "The object as code outside compiled code sees it."},
    {"_stepped", le_standin_stepped, METH_O,
     "Whether a consumer standin steps the object in Python."},
    {"_join", le_standin_join, METH_VARARGS,
     "sep.join(x) for a str or bytes sep."},
    {"_format_check", le_format_check, METH_VARARGS,
     "LeJIT's renderer and CPython's on one value and spec."},
    {"_reverse_iter", le_standin_reverse_iter, METH_VARARGS,
     "A reverse iterator of a sequence, at an index."},
    {"_frozen", le_standin_frozen, METH_O,
     "A new set only the caller holds, made a frozenset."},
    {"_layouts", le_layouts, METH_NOARGS,
     "{struct: size} of the copied structs, as this interpreter shows them."},
    {NULL, NULL, 0, NULL}};

/* lejit._core._build, for lejit.build_features and the tests: the CPython
   source the features were detected in, the features, messages and copied
   structs' sizes compiled in, and how LeJIT was built */
static int
add_str(PyObject *d, const char *key, const char *value)
{
    PyObject *v =
        value ? PyUnicode_FromString(value) : (Py_INCREF(Py_None), Py_None);
    int err = v == NULL || PyDict_SetItemString(d, key, v) < 0;
    Py_XDECREF(v);
    return err ? -1 : 0;
}

static int
add_obj(PyObject *d, const char *key, PyObject *v)
{
    int err = v == NULL || PyDict_SetItemString(d, key, v) < 0;
    Py_XDECREF(v);
    return err ? -1 : 0;
}

static PyObject *
build_dict(void)
{
    PyObject *d = PyDict_New(), *features = PyDict_New(),
             *messages = PyDict_New(), *layouts = PyDict_New();
    if (d == NULL || features == NULL || messages == NULL || layouts == NULL)
        goto error;
#define LE_FEATURE(name)                                     \
    if (add_obj(features, #name, PyLong_FromLong(name)) < 0) \
        goto error;
    LE_FEATURES(LE_FEATURE)
#undef LE_FEATURE
#define LE_MESSAGE(name)                    \
    if (add_str(messages, #name, name) < 0) \
        goto error;
    LE_MESSAGES(LE_MESSAGE)
#undef LE_MESSAGE
    if (add_layout(layouts, "seqiterobject", sizeof(seqiterobject), 1) < 0 ||
        add_layout(layouts, "rangeobject", sizeof(rangeobject), 1) < 0 ||
        add_layout(layouts, "rangeiterobject", sizeof(rangeiterobject), 1) <
            0 ||
        add_layout(layouts, "PyDictKeysObject", sizeof(le_dictkeys_t), 1) <
            0 ||
        add_layout(layouts, "classmethod", sizeof(le_wrapped_callable), 1) <
            0 ||
        add_layout(layouts, "reverseiterobject", sizeof(reverseiterobject),
                   1) < 0)
        goto error;
    if (add_str(d, "source_version", LE_FEATURES_SOURCE_VERSION) < 0 ||
        add_str(d, "build", ALL_CHECKS ? "checked" : "release") < 0 ||
        add_obj(d, "trace", PyBool_FromLong(LE_TRACE)) < 0 ||
        add_obj(d, "codestats", PyBool_FromLong(LE_CODESTATS)) < 0 ||
        PyDict_SetItemString(d, "features", features) < 0 ||
        PyDict_SetItemString(d, "messages", messages) < 0 ||
        PyDict_SetItemString(d, "layouts", layouts) < 0)
        goto error;
    Py_DECREF(features);
    Py_DECREF(messages);
    Py_DECREF(layouts);
    return d;
error:
    Py_XDECREF(features);
    Py_XDECREF(messages);
    Py_XDECREF(layouts);
    Py_XDECREF(d);
    return NULL;
}

static struct PyModuleDef le_module = {PyModuleDef_HEAD_INIT, MODULE_NAME,
                                       NULL, -1, module_methods};

/* Importing lejit._core starts nothing: lejit.start calls _start. */
LE_EXPORTED PyMODINIT_FUNC
PyInit__core(void);
LE_EXPORTED PyMODINIT_FUNC
PyInit__core(void)
{
    PyObject *module = PyModule_Create(&le_module), *build, *sys;
    if (module == NULL)
        return NULL;
    if (code_records_init() < 0)
        goto error;
    sys = PyImport_ImportModule("sys");
    if (sys == NULL)
        goto error;
    sys_dict = PyModule_GetDict(sys);
    Py_XINCREF(sys_dict);
    Py_DECREF(sys);
    if (PyModule_AddFunctions(module, le_testing_methods) < 0)
        goto error;
    build = build_dict();
    if (build == NULL || PyModule_AddObject(module, "_build", build)) {
        Py_XDECREF(build);
        goto error;
    }
    return module;
error:
    Py_DECREF(module);
    return NULL;
}
