#include "entrypoint.h"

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
