#include "globalcells.h"
#define Py_BUILD_CORE
#include <internal/pycore_lazyimportobject.h> /* PyLazyImport_CheckExact */
#undef Py_BUILD_CORE

/* the watcher's id, once added, and whether adding it failed */
static int watcher_id = -1;
static bool cannot_watch;

/* the cells, found from each dict they read: {id(dict): {name: [cell, ...]}},
   each cell in a capsule. A cell is in the lists of both its globals and its
   builtins, and the builtins are shared by many globals. */
static PyObject *cells_of_dicts;

/* LeJIT's own containers here hold only strs, capsules and each other, so
   they can't be in a cycle: the garbage collector doesn't track them, and
   gc.get_objects() doesn't show them */
static PyObject *
untracked(PyObject *container)
{
    if (container != NULL) {
        PyObject_GC_UnTrack(container);
    }
    return container;
}

/* the value of 'name' in 'dict' as it is now, borrowed, or NULL */
static PyObject *
value_in(PyObject *dict, PyObject *name)
{
    PyObject *value = PyDict_GetItemWithError(dict, name);
    if (value == NULL) {
        PyErr_Clear(); /* the name is an exact str, so this can't happen */
    }
    return value;
}

/* what LOAD_GLOBAL finds once 'dict', one of the cell's dicts, holds
   'new_value' (NULL for nothing) for the cell's name */
static PyObject *
value_after(GlobalCell *cell, PyObject *dict, PyObject *new_value)
{
    PyObject *value;
    if (cell->globals == NULL || cell->builtins == NULL) {
        return NULL;
    }
    value = dict == cell->globals ? new_value
                                  : value_in(cell->globals, cell->name);
    if (value == NULL) {
        value = dict == cell->builtins ? new_value
                                       : value_in(cell->builtins, cell->name);
    }
    return value != NULL && PyLazyImport_CheckExact(value) ? NULL : value;
}

/* calls 'update' on each cell in 'cells' */
static void
each_in(PyObject *cells, PyObject *dict,
        void (*update)(GlobalCell *, PyObject *, PyObject *),
        PyObject *argument)
{
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(cells); i++) {
        update(PyCapsule_GetPointer(PyList_GET_ITEM(cells, i), NULL), dict,
               argument);
    }
}

/* calls 'update' on each cell of 'dict' named 'name', or on all its cells if
   'name' is NULL */
static void
each_cell(PyObject *dict, PyObject *name,
          void (*update)(GlobalCell *, PyObject *, PyObject *),
          PyObject *argument)
{
    PyObject *id = PyLong_FromVoidPtr(dict);
    PyObject *names = id == NULL ? NULL : value_in(cells_of_dicts, id);
    Py_XDECREF(id);
    if (names == NULL) {
        return;
    }
    if (name != NULL) {
        PyObject *cells = value_in(names, name);
        if (cells != NULL) {
            each_in(cells, dict, update, argument);
        }
        return;
    }
    Py_ssize_t position = 0;
    PyObject *key, *cells;
    while (PyDict_Next(names, &position, &key, &cells)) {
        each_in(cells, dict, update, argument);
    }
}

static void
set_to(GlobalCell *cell, PyObject *dict, PyObject *new_value)
{
    cell->value = value_after(cell, dict, new_value);
}

/* the dict is now a copy of 'source' */
static void
set_from(GlobalCell *cell, PyObject *dict, PyObject *source)
{
    cell->value = value_after(cell, dict, value_in(source, cell->name));
}

/* the dict is being freed, or its changes can't be followed */
static void
forget(GlobalCell *cell, PyObject *dict, PyObject *unused)
{
    cell->value = NULL;
    if (dict == cell->globals) {
        cell->globals = NULL;
    }
    if (dict == cell->builtins) {
        cell->builtins = NULL;
    }
}

static void
forget_dict(PyObject *dict)
{
    PyObject *id = PyLong_FromVoidPtr(dict);
    if (id != NULL && PyDict_DelItem(cells_of_dicts, id) < 0) {
        PyErr_Clear();
    }
    Py_XDECREF(id);
}

/* Python calls this before each change to a dict we watch. A key that
   isn't an exact str could equal a name in a way we can't see here, so a
   change to one sends every cell of the dict to the slow path. */
static int
dict_changed(PyDict_WatchEvent event, PyObject *dict, PyObject *key,
             PyObject *new_value)
{
    PyObject *raised = PyErr_GetRaisedException();
    switch (event) {
    case PyDict_EVENT_ADDED:
    case PyDict_EVENT_MODIFIED:
    case PyDict_EVENT_DELETED:
        if (PyUnicode_CheckExact(key)) {
            each_cell(dict, key, set_to, new_value);
        }
        else {
            each_cell(dict, NULL, forget, NULL);
            forget_dict(dict);
        }
        break;
    case PyDict_EVENT_CLEARED:
        each_cell(dict, NULL, set_to, NULL);
        break;
    case PyDict_EVENT_CLONED:
        each_cell(dict, NULL, set_from, key);
        break;
    case PyDict_EVENT_DEALLOCATED:
        each_cell(dict, NULL, forget, NULL);
        forget_dict(dict);
        break;
    }
    PyErr_SetRaisedException(raised);
    return 0;
}

/* the list of cells of 'dict' named 'name', made if need be, with 'dict'
   watched: borrowed, or NULL with an exception set */
static PyObject *
cells_named(PyObject *dict, PyObject *name)
{
    PyObject *names, *cells;
    PyObject *id = PyLong_FromVoidPtr(dict);
    if (id == NULL) {
        return NULL;
    }
    names = PyDict_GetItemWithError(cells_of_dicts, id);
    if (names == NULL) {
        if (PyErr_Occurred() || PyDict_Watch(watcher_id, dict) < 0 ||
            (names = untracked(PyDict_New())) == NULL) {
            Py_DECREF(id);
            return NULL;
        }
        int stored = PyDict_SetItem(cells_of_dicts, id, names);
        Py_DECREF(names);
        if (stored < 0) {
            Py_DECREF(id);
            return NULL;
        }
    }
    Py_DECREF(id);
    cells = PyDict_GetItemWithError(names, name);
    if (cells == NULL) {
        if (PyErr_Occurred() || (cells = untracked(PyList_New(0))) == NULL) {
            return NULL;
        }
        int stored = PyDict_SetItem(names, name, cells);
        Py_DECREF(cells);
        if (stored < 0) {
            return NULL;
        }
    }
    return cells;
}

static GlobalCell *
new_cell(PyObject *globals, PyObject *builtins, PyObject *name)
{
    PyObject *in_globals = cells_named(globals, name);
    PyObject *in_builtins =
        in_globals == NULL ? NULL : cells_named(builtins, name);
    GlobalCell *cell;
    PyObject *capsule;
    if (in_builtins == NULL) {
        return NULL;
    }
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(in_globals); i++) {
        cell = PyCapsule_GetPointer(PyList_GET_ITEM(in_globals, i), NULL);
        if (cell->builtins == builtins) {
            return cell;
        }
    }
    cell = PyMem_Malloc(sizeof(GlobalCell));
    capsule = cell == NULL ? NULL : PyCapsule_New(cell, NULL, NULL);
    if (capsule == NULL) {
        PyMem_Free(cell);
        return NULL;
    }
    cell->globals = globals;
    cell->builtins = builtins;
    cell->name = Py_NewRef(name);
    cell->value = value_after(cell, NULL, NULL);
    if (PyList_Append(in_globals, capsule) < 0) {
        Py_DECREF(capsule); /* the cell is kept: the name is too */
        return NULL;
    }
    if (in_builtins != in_globals && PyList_Append(in_builtins, capsule) < 0) {
        /* not updated from the builtins, so it never has a value */
        cell->globals = NULL;
        cell->value = NULL;
        Py_DECREF(capsule);
        return NULL;
    }
    Py_DECREF(capsule);
    return cell;
}

GlobalCell *
psyco_global_cell(PyObject *globals, PyObject *builtins, PyObject *name)
{
    GlobalCell *cell;
    if (cannot_watch) {
        return NULL;
    }
    if (watcher_id < 0) {
        cells_of_dicts = untracked(PyDict_New());
        if (cells_of_dicts == NULL ||
            (watcher_id = PyDict_AddWatcher(dict_changed)) < 0) {
            Py_CLEAR(cells_of_dicts);
            PyErr_Clear();
            cannot_watch = true;
            return NULL;
        }
    }
    cell = new_cell(globals, builtins, name);
    if (cell == NULL) {
        PyErr_Clear();
    }
    return cell;
}
