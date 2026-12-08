/***************************************************************/
/***            Psyco equivalent of typeobject.c's slots       ***/
/***************************************************************/

#ifndef _PSY_TYPEOBJECT_H
#define _PSY_TYPEOBJECT_H

#include "pobject.h"
#include "pabstract.h"

/* type_call(tp, varg, vkw) for a heap class tp known now */
EXTERNFN vinfo_t *
psyco_heap_type_call(PsycoObject *po, PyTypeObject *tp, vinfo_t *vtype,
                     vinfo_t *varg, vinfo_t *vkw);

/* object_new(tp) with no arguments, once its checks passed at compile
   time */
EXTERNFN PyObject *
psyco_object_new_checked(PyTypeObject *tp);

/* the direct call f(self) or f(self, arg) ('arg' NULL for none) of a
   special method f, a Python function, as typeobject.c's slot functions
   call one */
EXTERNFN vinfo_t *
psyco_call_special(PsycoObject *po, PyObject *f, vinfo_t *self, vinfo_t *arg);

#endif /* _PSY_TYPEOBJECT_H */
