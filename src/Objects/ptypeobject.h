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

/* An attribute of a virtual or compact instance's class (for __enter__
   and __exit__, of any object of a heap type, its type promoted), looked
   up on the class as ceval's special lookups do, behind a guard of the
   class: 1 with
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

/* the direct call f(self) or f(self, arg) ('arg' NULL for none) of a
   special method f, a Python function, as typeobject.c's slot functions
   call one */
EXTERNFN vinfo_t *
psyco_call_special(PsycoObject *po, PyObject *f, vinfo_t *self, vinfo_t *arg);

/* LeJIT's standins (lejit/_internal.py:standin), Python compiled in
   place of a builtin. Their code, all in one file, stands for C code and
   so for no frame. */
EXTERNFN bool
le_standin_code(PyCodeObject *co);
/* the builtin whose standin is the class 'cls', or NULL */
EXTERNFN PyObject *
le_standin_builtin(PyObject *cls);
/* the standin compiled code calls in place of 'callable' with keywords
   'kw' (as PsycoObject_Call has them), or NULL */
EXTERNFN PyObject *
le_standin_of(PsycoObject *po, vinfo_t *callable, vinfo_t *kw);
/* the standin of method 'ml' of 'self', whose type compiled code knows */
EXTERNFN PyObject *
le_standin_method(PsycoObject *po, PyMethodDef *ml, vinfo_t *self);
/* the helper standin registered by name (standin('contains')), or NULL */
EXTERNFN PyObject *
le_standin_named(PsycoObject *po, const char *name);
EXTERNFN PyObject *
le_standin_add(PyObject *self, PyObject *args);
EXTERNFN PyObject *
le_standin_real(PyObject *self, PyObject *o);
EXTERNFN PyObject *
le_standin_frozen(PyObject *self, PyObject *s);
EXTERNFN PyObject *
le_standin_stepped(PyObject *self, PyObject *x);
EXTERNFN PyObject *
le_standin_reverse_iter(PyObject *self, PyObject *args);

#endif /* _PSY_TYPEOBJECT_H */
