#include "entrypoint.h"
#include "mergepoints.h"
#include "vcompiler.h"

static PyTypeObject EntryPoint_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "lejit.EntryPoint",
    .tp_base = &_PyWeakref_RefType,
    .tp_basicsize = sizeof(EntryPoint),
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

/* An entry goes when its code object or either of its dicts is freed: a
   new dict can have the memory of a freed one. The watcher's id, once
   added, or -1 if it couldn't be; and the entries of each dict it watches,
   {id(dict): {id(entry), ...}}. */
static int watcher_id = -1;
static PyObject *entries_of_dicts;

/* takes 'entry' out of the entries of 'dict' */
static void
unwatch(PyObject *dict, Entry *entry)
{
    PyObject *id = PyLong_FromVoidPtr(dict);
    PyObject *entries =
        id == NULL ? NULL : PyDict_GetItemWithError(entries_of_dicts, id);
    PyObject *entry_id = PyLong_FromVoidPtr(entry);
    if (entries != NULL && entry_id != NULL) {
        PySet_Discard(entries, entry_id);
    }
    PyErr_Clear();
    Py_XDECREF(id);
    Py_XDECREF(entry_id);
}

/* adds 'entry' to the entries of 'dict', which is watched: -1 with an
   exception set if it can't be */
static int
watch(PyObject *dict, Entry *entry)
{
    PyObject *id, *entries, *entry_id;
    int added;
    if (watcher_id < 0) {
        PyErr_SetString(PyExc_RuntimeError, "no dict watcher");
        return -1;
    }
    id = PyLong_FromVoidPtr(dict);
    if (id == NULL) {
        return -1;
    }
    entries = PyDict_GetItemWithError(entries_of_dicts, id);
    if (entries == NULL) {
        int stored;
        if (PyErr_Occurred() || PyDict_Watch(watcher_id, dict) < 0 ||
            (entries = PySet_New(NULL)) == NULL) {
            Py_DECREF(id);
            return -1;
        }
        PyObject_GC_UnTrack(entries); /* it holds only ints */
        stored = PyDict_SetItem(entries_of_dicts, id, entries);
        Py_DECREF(entries);
        if (stored < 0) {
            Py_DECREF(id);
            return -1;
        }
    }
    Py_DECREF(id);
    entry_id = PyLong_FromVoidPtr(entry);
    added = entry_id == NULL ? -1 : PySet_Add(entries, entry_id);
    Py_XDECREF(entry_id);
    return added;
}

/* takes 'entry' out of its entry point and its dicts' entries, and frees
   it. Its compiled code isn't freed yet. */
static void
remove_entry(Entry *entry)
{
    Entry **link = &entry->entry_point->entries;
    while (*link != entry) {
        link = &(*link)->next;
    }
    *link = entry->next;
    unwatch(entry->globals, entry);
    unwatch(entry->builtins, entry);
    PyMem_Free(entry);
}

/* Python calls this before each change to a dict we watch */
static int
dict_changed(PyDict_WatchEvent event, PyObject *dict, PyObject *key,
             PyObject *new_value)
{
    PyObject *raised, *id, *entries;
    if (event != PyDict_EVENT_DEALLOCATED) {
        return 0;
    }
    raised = PyErr_GetRaisedException();
    id = PyLong_FromVoidPtr(dict);
    entries =
        id == NULL ? NULL : PyDict_GetItemWithError(entries_of_dicts, id);
    if (entries != NULL) {
        /* a list, as removing them changes the set */
        PyObject *ids = PySequence_List(entries);
        for (Py_ssize_t i = 0; ids != NULL && i < PyList_GET_SIZE(ids); i++) {
            remove_entry(PyLong_AsVoidPtr(PyList_GET_ITEM(ids, i)));
        }
        Py_XDECREF(ids);
        PyDict_DelItem(entries_of_dicts, id);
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
    EntryPoint *entry_point = (EntryPoint *)weakref;
    while (entry_point->entries != NULL) {
        remove_entry(entry_point->entries);
    }
    Py_CLEAR(entry_point->merge_points);
    Py_DECREF(entry_point);
    Py_RETURN_NONE;
}

static PyMethodDef code_freed_method = {"code_freed", code_freed, METH_O};
static PyObject *code_freed_callback;

void
entrypoint_init(void)
{
    PyType_Ready(&EntryPoint_Type);
    code_freed_callback = PyCFunction_New(&code_freed_method, NULL);
    entries_of_dicts = PyDict_New();
    if (entries_of_dicts != NULL) {
        PyObject_GC_UnTrack(
            entries_of_dicts); /* it holds only ints and sets of them */
        watcher_id = PyDict_AddWatcher(dict_changed);
    }
    PyErr_Clear();
}

static EntryPoint *
new_entry_point(PyCodeObject *co)
{
    /* code_freed() releases this reference */
    PyObject *entry_point = PyObject_CallFunction(
        (PyObject *)&EntryPoint_Type, "OO", co, code_freed_callback);
    if (entry_point == NULL) {
        OUT_OF_MEMORY();
    }
    return (EntryPoint *)entry_point;
}

EntryPoint *
find_entry_point(PyCodeObject *co)
{
    PyWeakReference *weakref = (PyWeakReference *)co->co_weakreflist;
    while (weakref != NULL && !Py_IS_TYPE(weakref, &EntryPoint_Type)) {
        weakref = weakref->wr_next;
    }
    return (EntryPoint *)weakref;
}

EntryPoint *
get_entry_point(PyCodeObject *co)
{
    EntryPoint *entry_point = find_entry_point(co);
    if (entry_point == NULL) {
        entry_point = new_entry_point(co);
    }
    return entry_point;
}

Entry *
find_entry(PyCodeObject *co, PyObject *globals, PyObject *builtins)
{
    EntryPoint *entry_point = find_entry_point(co);
    Entry *entry = entry_point == NULL ? NULL : entry_point->entries;
    while (entry != NULL &&
           (entry->globals != globals || entry->builtins != builtins)) {
        entry = entry->next;
    }
    return entry;
}

Entry *
get_entry(PyCodeObject *co, PyObject *globals, PyObject *builtins)
{
    Entry *entry;
    if (psyco_get_merge_points(co, 0) == Py_None) {
        return NULL;
    }
    entry = find_entry(co, globals, builtins);
    if (entry == NULL) {
        EntryPoint *entry_point = find_entry_point(co);
        entry = PyMem_Calloc(1, sizeof(Entry));
        if (entry == NULL) {
            OUT_OF_MEMORY();
        }
        entry->entry_point = entry_point;
        entry->globals = globals;
        entry->builtins = builtins;
        entry->next = entry_point->entries;
        entry_point->entries = entry;
        if (watch(globals, entry) < 0 || watch(builtins, entry) < 0) {
            PyErr_Clear();
            remove_entry(entry);
            return NULL;
        }
    }
    return entry;
}

#define DEFAULT_RECURSION 10

CodeBufferObject *
compile_entry(PyCodeObject *co, Entry *entry)
{
    if (entry->codebuf == NULL && !entry->compiling) {
        CompilerState *state;
        CodeBufferObject *codebuf;
        entry->compiling = true;
        state = CompilerState_FromCode(co, entry->globals, entry->builtins,
                                       psyco_get_merge_points(co, 0),
                                       DEFAULT_RECURSION);
        codebuf = psyco_compile_code(state, CompilerState_Ready(state));
        entry->compiling = false;
        entry->codebuf = codebuf;
    }
    return entry->codebuf;
}
