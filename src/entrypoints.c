#include "entrypoints.h"

static PyTypeObject EntryPoints_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "lejit.EntryPoints",
    .tp_base = &_PyWeakref_RefType,
    .tp_basicsize = sizeof(entry_points_t),
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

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

static entry_points_t *new_entry_points(PyCodeObject *co) {
  /* code_freed() releases this reference */
  PyObject *entry_points =
      PyObject_CallFunction((PyObject *)&EntryPoints_Type, "OO", co,
                            code_freed_callback);
  if (entry_points == NULL)
    OUT_OF_MEMORY();
  return (entry_points_t *)entry_points;
}

DEFINEFN
entry_points_t *find_entry_points(PyCodeObject *co) {
  PyWeakReference *weakref = (PyWeakReference *)co->co_weakreflist;
  while (weakref != NULL && !Py_IS_TYPE(weakref, &EntryPoints_Type))
    weakref = weakref->wr_next;
  return (entry_points_t *)weakref;
}

DEFINEFN
entry_points_t *get_entry_points(PyCodeObject *co) {
  entry_points_t *entry_points = find_entry_points(co);
  if (entry_points == NULL)
    entry_points = new_entry_points(co);
  return entry_points;
}
