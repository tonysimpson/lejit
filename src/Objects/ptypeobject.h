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
/* typeobject.c's slot_tp_iter and slot_tp_iternext, a heap type's slots
   for an __iter__ and a __next__ defined in Python: NULL if not found */
EXTERNVAR getiterfunc psyco_slot_tp_iter;
EXTERNVAR iternextfunc psyco_slot_tp_iternext;

/* iter(self) for a C function that consumes an iterable (list(), sum(),
   zip(), x in y...), called here so self need not be made real: where
   self's class (heap classes only, but for object) has a Python __iter__,
   or none and a Python __getitem__, the consumer is given *it in self's
   place, a generator, pending where it can be
   (pfuncobject.h:PsycoGenexpr_New) for it to run fused: __iter__'s own
   where it is a plain generator function taking only self, whose call
   runs nothing; else one of LeJIT's over what __iter__ gives, or over
   self's items by __getitem__ (ptypeobject.c:iter_source); or __iter__'s
   result itself where that isn't an instance. Then 'sizes' times what the
   consumer does with self after iter(): PyObject_Size, its TypeError
   ignored (a length hint, where the class has no __length_hint__), and
   once more before iter() with GENITER_SIZE_FIRST in 'sizes' (list(x)
   presizing). With GENITER_AGAIN in 'sizes', iter() of the iterator too,
   as PySequence_Fast does. 1 with *it, 0 where not taken (nothing the program
   can see was done), -1 on error. */
#define GENITER_AGAIN 0x100
#define GENITER_SIZE_FIRST 0x200
EXTERNFN int
PsycoInstance_GenIter(PsycoObject *po, vinfo_t *self, int sizes, vinfo_t **it);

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

/* whether 'co' is the code of one of LeJIT's generators over an
   iterator (ptypeobject.c:iter_source), which stand for no frame */
EXTERNFN bool
PsycoIter_HelperCode(PyCodeObject *co);
/* the real iterator such a generator of code 'co' stands for: its first
   local's (the iterator, or the sequence), at 'index' (the sequence's
   next, or NULL for 0), 'started' where it has run to its yield; an
   iterator whose iter() would run Python is
   given in a stepper of it, which PsycoIter_Unstepped takes it out of */
EXTERNFN vinfo_t *
PsycoIter_HelperReal(PsycoObject *po, PyCodeObject *co, vinfo_t *first,
                     vinfo_t *index, bool started);
EXTERNFN PyObject *
PsycoIter_Unstepped(PyObject *o);

/* LeJIT's standins (lejit/_internal.py:standin), Python compiled in
   place of a builtin. Their code, all in one file, stands for C code and
   so for no frame. */
EXTERNFN bool
le_standin_code(PyCodeObject *co);
/* the builtin whose standin is the class 'cls', or NULL */
EXTERNFN PyObject *
le_standin_builtin(PyObject *cls);
/* the standin compiled code calls in place of 'callable' with keywords
   'kw', or NULL */
EXTERNFN PyObject *
le_standin_of(PsycoObject *po, vinfo_t *callable, vinfo_t *kw);
EXTERNFN PyObject *
le_standin_add(PyObject *self, PyObject *args);
EXTERNFN PyObject *
le_standin_real(PyObject *self, PyObject *o);
/* 'it', or a stepper of it where its iter() would run Python (a new
   reference) */
EXTERNFN PyObject *
PsycoIter_Stepped(PyObject *it);

#endif /* _PSY_TYPEOBJECT_H */
