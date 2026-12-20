/***************************************************************/
/***               Where to enter compiled code              ***/
/***************************************************************/

#ifndef _ENTRYPOINTS_H
#define _ENTRYPOINTS_H

#include "psyco.h"

/* This is a weak reference to the code object. Python keeps it in the code
   object's own list, so we can find it quickly, and tells us when the code
   object is freed. co_extra can't do that reliably: if another interpreter
   frees the code object, that interpreter's cleanup functions are called
   instead of ours. */
typedef struct {
    PyWeakReference weakref;
    PyObject *merge_points; /* see mergepoints.h, NULL if not looked for yet */
    CodeBufferObject *entry; /* the compiled code, NULL if not compiled yet */
    PyObject *globals;       /* the globals it was compiled for, borrowed */
    PyObject *builtins;      /* and the builtins, borrowed */
} EntryPoints;

/* Returns NULL if there aren't any */
EntryPoints *find_entry_points(PyCodeObject *co);

/* Makes them if there aren't any */
EntryPoints *get_entry_points(PyCodeObject *co);

#endif /* _ENTRYPOINTS_H */
