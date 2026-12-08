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

/* An attribute of a virtual or compact instance's class, looked up on the
   class as ceval's special lookups do, behind a guard of the class: 1 with
   *f what the class has, borrowed (NULL for none); 0 where it isn't known
   now (the class changed, or not a block): CPython's code is to look it
   up; -1 on an error */
enum {
    LE_SPECIAL_ENTER,
    LE_SPECIAL_EXIT,
    LE_SPECIAL_DIR,
    LE_SPECIAL_CLASS,
    LE_SPECIAL_DICT,
    LE_SPECIAL_COUNT
};
EXTERNFN int
PsycoInstance_ClassAttr(PsycoObject *po, vinfo_t *self, int which,
                        PyObject **f);
/* the getter of a class's __dict__ attribute that type_new makes, its
   instances' dict, read from a class made at start-up; NULL if not found */
EXTERNVAR getter psyco_instance_dict_get;
/* f(self, *arg[:n]), a direct call of the plain function f */
EXTERNFN vinfo_t *
psyco_call_special(PsycoObject *po, PyObject *f, vinfo_t *self, vinfo_t **arg,
                   int n);
#endif /* _PSY_TYPEOBJECT_H */
