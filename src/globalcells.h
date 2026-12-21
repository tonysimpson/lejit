/***************************************************************/
/***         The current values of global names               ***/
/***************************************************************/

#ifndef _GLOBALCELLS_H
#define _GLOBALCELLS_H

#include "psyco.h"

/* What LOAD_GLOBAL finds for a name: its value in the globals, else in the
   builtins, kept current by a dict watcher on both. 'value' is borrowed
   from the dict that holds it, and is NULL if neither does, if it is a
   lazy import, or once either dict is freed: compiled code then loads the
   name as ceval does. A cell lives as long as LeJIT, as the code that reads
   it does. */
typedef struct {
    PyObject *value;
    PyObject *globals;  /* borrowed, NULL once freed */
    PyObject *builtins; /* the same */
    PyObject *name;
} GlobalCell;

/* The cell for 'name' in these globals and builtins, both exact dicts, or
   NULL if LeJIT can't watch them, with no exception set */
GlobalCell *psyco_global_cell(PyObject *globals, PyObject *builtins,
                              PyObject *name);

#endif /* _GLOBALCELLS_H */
