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

/* typeobject.c's slot_tp_iter and slot_tp_iternext, a heap type's slots
   for an __iter__ and a __next__ defined in Python: NULL if not found */
EXTERNVAR getiterfunc psyco_slot_tp_iter;
EXTERNVAR iternextfunc psyco_slot_tp_iternext;

/* typeobject.c's slot functions of a class defining __getattr__, of one
   defining __getattribute__ alone once used, and of one defining
   __setattr__ or __delattr__; NULL if not found */
EXTERNVAR getattrofunc psyco_slot_tp_getattr_hook;
EXTERNVAR getattrofunc psyco_slot_tp_getattro;
EXTERNVAR setattrofunc psyco_slot_tp_setattro;

/* a direct call of f with self, the 'n' arguments 'arg' and the keywords
   'kw' (NULL: none) */
EXTERNFN vinfo_t *
psyco_call_special_n(PsycoObject *po, PyObject *f, vinfo_t *self,
                     vinfo_t **arg, int n, vinfo_t *kw);

#endif /* _PSY_TYPEOBJECT_H */
