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

/* Python calls this when the code object is freed.
   We don't free the compiled code yet. */
static PyObject *
code_freed(PyObject *self, PyObject *weakref)
{
    EntryPoint *entry_point = (EntryPoint *)weakref;
    Entry *entry = entry_point->entries;
    while (entry != NULL) {
        Entry *next = entry->next;
        PyMem_Free(entry);
        entry = next;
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
        entry->globals = globals;
        entry->builtins = builtins;
        entry->next = entry_point->entries;
        entry_point->entries = entry;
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
