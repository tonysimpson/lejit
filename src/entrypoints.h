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
  PyObject *merge_points;  /* see mergepoints.h, NULL if not looked for yet */
  CodeBufferObject *entry; /* the compiled code, NULL if not compiled yet */
  PyObject *globals;       /* the globals it was compiled for, borrowed */
} entry_points_t;

EXTERNVAR PyTypeObject EntryPoints_Type;

EXTERNFN entry_points_t *new_entry_points(PyCodeObject *co);

/* Returns NULL if there isn't one */
PSY_INLINE entry_points_t *find_entry_points(PyCodeObject *co) {
  PyWeakReference *weakref = (PyWeakReference *)co->co_weakreflist;
  while (weakref != NULL && !Py_IS_TYPE(weakref, &EntryPoints_Type))
    weakref = weakref->wr_next;
  return (entry_points_t *)weakref;
}

PSY_INLINE entry_points_t *get_entry_points(PyCodeObject *co) {
  entry_points_t *entry_points = find_entry_points(co);
  if (entry_points == NULL)
    entry_points = new_entry_points(co);
  return entry_points;
}

#endif /* _ENTRYPOINTS_H */
