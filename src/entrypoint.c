#include "entrypoint.h"
#include "mergepoints.h"
#include "vcompiler.h"

static PyTypeObject CodeRecord_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "lejit.CodeRecord",
    .tp_base = &_PyWeakref_RefType,
    .tp_basicsize = sizeof(CodeRecord),
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

/* An entry point goes when its code object or either of its dicts is
   freed: a new dict can have the memory of a freed one. The watcher's id,
   once added, or -1 if it couldn't be; and the entry points of each dict it
   watches, {id(dict): {id(entry_point), ...}}. */
static int watcher_id = -1;
static PyObject *entry_points_of_dicts;

/* takes 'entry_point' out of the entry points of 'dict' */
static void
unwatch(PyObject *dict, EntryPoint *entry_point)
{
    PyObject *id = PyLong_FromVoidPtr(dict);
    PyObject *entry_points =
        id == NULL ? NULL : PyDict_GetItemWithError(entry_points_of_dicts, id);
    PyObject *entry_point_id = PyLong_FromVoidPtr(entry_point);
    if (entry_points != NULL && entry_point_id != NULL) {
        PySet_Discard(entry_points, entry_point_id);
    }
    PyErr_Clear();
    Py_XDECREF(id);
    Py_XDECREF(entry_point_id);
}

/* adds 'entry_point' to the entry points of 'dict', which is watched: -1
   with an exception set if it can't be */
static int
watch(PyObject *dict, EntryPoint *entry_point)
{
    PyObject *id, *entry_points, *entry_point_id;
    int added;
    if (watcher_id < 0) {
        PyErr_SetString(PyExc_RuntimeError, "no dict watcher");
        return -1;
    }
    id = PyLong_FromVoidPtr(dict);
    if (id == NULL) {
        return -1;
    }
    entry_points = PyDict_GetItemWithError(entry_points_of_dicts, id);
    if (entry_points == NULL) {
        int stored;
        if (PyErr_Occurred() || PyDict_Watch(watcher_id, dict) < 0 ||
            (entry_points = PySet_New(NULL)) == NULL) {
            Py_DECREF(id);
            return -1;
        }
        PyObject_GC_UnTrack(entry_points); /* it holds only ints */
        stored = PyDict_SetItem(entry_points_of_dicts, id, entry_points);
        Py_DECREF(entry_points);
        if (stored < 0) {
            Py_DECREF(id);
            return -1;
        }
    }
    Py_DECREF(id);
    entry_point_id = PyLong_FromVoidPtr(entry_point);
    added =
        entry_point_id == NULL ? -1 : PySet_Add(entry_points, entry_point_id);
    Py_XDECREF(entry_point_id);
    return added;
}

/* takes 'entry_point' out of its code record and its dicts' entry points,
   and frees it. Its compiled code isn't freed yet. */
static void
remove_entry_point(EntryPoint *entry_point)
{
    EntryPoint **link = &entry_point->code_record->entry_points;
    while (*link != entry_point) {
        link = &(*link)->next;
    }
    *link = entry_point->next;
    unwatch(entry_point->globals, entry_point);
    unwatch(entry_point->builtins, entry_point);
    PyMem_Free(entry_point);
}

/* Python calls this before each change to a dict we watch */
static int
dict_changed(PyDict_WatchEvent event, PyObject *dict, PyObject *key,
             PyObject *new_value)
{
    PyObject *raised, *id, *entry_points;
    if (event != PyDict_EVENT_DEALLOCATED) {
        return 0;
    }
    raised = PyErr_GetRaisedException();
    id = PyLong_FromVoidPtr(dict);
    entry_points =
        id == NULL ? NULL : PyDict_GetItemWithError(entry_points_of_dicts, id);
    if (entry_points != NULL) {
        /* a list, as removing them changes the set */
        PyObject *ids = PySequence_List(entry_points);
        for (Py_ssize_t i = 0; ids != NULL && i < PyList_GET_SIZE(ids); i++) {
            remove_entry_point(PyLong_AsVoidPtr(PyList_GET_ITEM(ids, i)));
        }
        Py_XDECREF(ids);
        PyDict_DelItem(entry_points_of_dicts, id);
    }
    Py_XDECREF(id);
    PyErr_Clear();
    PyErr_SetRaisedException(raised);
    return 0;
}

/* Python calls this when the code object is freed */
static PyObject *
code_freed(PyObject *self, PyObject *weakref)
{
    CodeRecord *code_record = (CodeRecord *)weakref;
    while (code_record->entry_points != NULL) {
        remove_entry_point(code_record->entry_points);
    }
    Py_CLEAR(code_record->merge_points);
    Py_DECREF(code_record);
    Py_RETURN_NONE;
}

static PyMethodDef code_freed_method = {"code_freed", code_freed, METH_O};
static PyObject *code_freed_callback;

void
entrypoint_init(void)
{
    PyType_Ready(&CodeRecord_Type);
    code_freed_callback = PyCFunction_New(&code_freed_method, NULL);
    entry_points_of_dicts = PyDict_New();
    if (entry_points_of_dicts != NULL) {
        /* it holds only ints and sets of them */
        PyObject_GC_UnTrack(entry_points_of_dicts);
        watcher_id = PyDict_AddWatcher(dict_changed);
    }
    PyErr_Clear();
}

static CodeRecord *
new_code_record(PyCodeObject *co)
{
    /* code_freed() releases this reference */
    PyObject *code_record = PyObject_CallFunction(
        (PyObject *)&CodeRecord_Type, "OO", co, code_freed_callback);
    if (code_record == NULL) {
        OUT_OF_MEMORY();
    }
    return (CodeRecord *)code_record;
}

CodeRecord *
find_code_record(PyCodeObject *co)
{
    PyWeakReference *weakref = (PyWeakReference *)co->co_weakreflist;
    while (weakref != NULL && !Py_IS_TYPE(weakref, &CodeRecord_Type)) {
        weakref = weakref->wr_next;
    }
    return (CodeRecord *)weakref;
}

CodeRecord *
get_code_record(PyCodeObject *co)
{
    CodeRecord *code_record = find_code_record(co);
    if (code_record == NULL) {
        code_record = new_code_record(co);
    }
    return code_record;
}

EntryPoint *
find_entry_point(PyCodeObject *co, PyObject *globals, PyObject *builtins)
{
    CodeRecord *code_record = find_code_record(co);
    EntryPoint *entry_point =
        code_record == NULL ? NULL : code_record->entry_points;
    while (entry_point != NULL && (entry_point->globals != globals ||
                                   entry_point->builtins != builtins)) {
        entry_point = entry_point->next;
    }
    return entry_point;
}

EntryPoint *
get_entry_point(PyCodeObject *co, PyObject *globals, PyObject *builtins)
{
    EntryPoint *entry_point;
    if (psyco_get_merge_points(co, 0) == Py_None) {
        return NULL;
    }
    entry_point = find_entry_point(co, globals, builtins);
    if (entry_point == NULL) {
        CodeRecord *code_record = find_code_record(co);
        entry_point = PyMem_Calloc(1, sizeof(EntryPoint));
        if (entry_point == NULL) {
            OUT_OF_MEMORY();
        }
        entry_point->code_record = code_record;
        entry_point->globals = globals;
        entry_point->builtins = builtins;
        entry_point->next = code_record->entry_points;
        code_record->entry_points = entry_point;
        if (watch(globals, entry_point) < 0 ||
            watch(builtins, entry_point) < 0) {
            PyErr_Clear();
            remove_entry_point(entry_point);
            return NULL;
        }
    }
    return entry_point;
}

#define DEFAULT_RECURSION 10

CodeBufferObject *
compile_entry_point(PyCodeObject *co, EntryPoint *entry_point)
{
    if (entry_point->codebuf == NULL && !entry_point->compiling) {
        CompilerState *state;
        CodeBufferObject *codebuf;
        entry_point->compiling = true;
        state = CompilerState_FromCode(
            co, entry_point->globals, entry_point->builtins,
            psyco_get_merge_points(co, 0), DEFAULT_RECURSION);
        codebuf = psyco_compile_code(state, CompilerState_Ready(state));
        entry_point->compiling = false;
        entry_point->codebuf = codebuf;
    }
    return entry_point->codebuf;
}
