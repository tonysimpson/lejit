#include "entrypoints.h"

/* Python calls this when the code object is freed.
   We don't free the compiled code yet. */
static PyObject *code_freed(PyObject *self, PyObject *weakref) {
  entry_points_t *entry_points = (entry_points_t *)weakref;
  Py_CLEAR(entry_points->merge_points);
  Py_DECREF(entry_points);
  Py_RETURN_NONE;
}

static PyMethodDef code_freed_method = {"code_freed", code_freed, METH_O};
static PyObject *code_freed_callback;

INITIALIZATIONFN
void entrypoints_init(void) {
  PyType_Ready(&EntryPoints_Type);
  code_freed_callback = PyCFunction_New(&code_freed_method, NULL);
}

DEFINEVAR PyTypeObject EntryPoints_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "lejit.EntryPoints",
    .tp_base = &_PyWeakref_RefType,
    .tp_basicsize = sizeof(entry_points_t),
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

DEFINEFN
entry_points_t *new_entry_points(PyCodeObject *co) {
  /* code_freed() releases this reference */
  PyObject *entry_points =
      PyObject_CallFunction((PyObject *)&EntryPoints_Type, "OO", co,
                            code_freed_callback);
  if (entry_points == NULL)
    OUT_OF_MEMORY();
  return (entry_points_t *)entry_points;
}
