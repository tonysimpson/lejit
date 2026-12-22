/***************************************************************/
/***               Where to enter compiled code              ***/
/***************************************************************/

#ifndef _ENTRYPOINT_H
#define _ENTRYPOINT_H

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
} EntryPoint;

/* Returns NULL if there isn't one */
EntryPoint *find_entry_point(PyCodeObject *co);

/* Makes one if there isn't one */
EntryPoint *get_entry_point(PyCodeObject *co);

#endif /* _ENTRYPOINT_H */
