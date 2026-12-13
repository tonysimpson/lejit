#ifndef _PSY_WEAKREFOBJECT_H
#define _PSY_WEAKREFOBJECT_H

#include "pobject.h"

/* weakref.ref(target) or weakref.ref(target, callback) (callback NULL for
   none) where target is, or can be made, a compact instance whose type
   takes weak references: a compact weakref (compact.h:LE_WEAKREF_CELL), a
   new reference; VINFO_OK where it isn't one, for CPython's call; NULL on
   an error */
EXTERNFN vinfo_t *
PsycoWeakref_New(PsycoObject *po, vinfo_t *target, vinfo_t *callback);

#endif /* _PSY_WEAKREFOBJECT_H */
