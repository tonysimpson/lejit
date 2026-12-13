#ifndef _PSY_EXCOBJECT_H
#define _PSY_EXCOBJECT_H

#include "pobject.h"

/* A virtual exception instance: what calling its class with positional
   arguments makes, raised and caught without being made. The items:
   - args: the call's tuple;
   - cause: NULL where none was set, None for 'from None', else the cause;
   - context: NULL where it was never raised; LE_EXC_CONTEXT_NOW where it
     was raised with the thread's handled exception as its context, which
     is the same until this frame's handled exception changes
     (pycompiler.c:pin_contexts); else its context (None for none);
   - traceback: NULL for none, else what it had when last caught;
   - see iEXC_ATTR_NAME. */
#define EXC_args DEF_FIELD(PyBaseExceptionObject, args, OB_type)
#define iEXC_ARGS FIELD_INDEX(EXC_args)
#define EXC_cause DEF_FIELD(PyBaseExceptionObject, cause, EXC_args)
#define iEXC_CAUSE FIELD_INDEX(EXC_cause)
#define EXC_context DEF_FIELD(PyBaseExceptionObject, context, EXC_cause)
#define iEXC_CONTEXT FIELD_INDEX(EXC_context)
#define EXC_traceback DEF_FIELD(PyBaseExceptionObject, traceback, EXC_context)
#define iEXC_TRACEBACK FIELD_INDEX(EXC_traceback)
/* then, for an AttributeError a load raised with no arguments given:
   the name and the object, from which the message and (where CPython sets
   them) its name and obj are made (PsycoException_RaiseAttr) */
#define iEXC_ATTR_NAME FIELDS_TOTAL(EXC_traceback)
#define iEXC_ATTR_OBJ (iEXC_ATTR_NAME + 1)
#define EXC_TOTAL (iEXC_ATTR_OBJ + 1)

/* the context item's value for "the thread's handled exception" */
#define LE_EXC_CONTEXT_NOW 1

EXTERNVAR source_virtual_t psyco_computed_exception;

PSY_INLINE bool
PsycoException_IsVirtual(vinfo_t *v)
{
    return v != NULL &&
           v->source == VirtualTime_New(&psyco_computed_exception);
}

/* whether a call of the class tp, known now, with positional arguments
   only, may make a virtual instance: its __new__ and __init__ are
   BaseException's (or one of the builtin __init__s that only store their
   arguments), it has no finaliser and its metaclass is type, behind guards
   of a heap class's slots. 1 yes, 0 no, -1 on error. */
EXTERNFN int
PsycoException_Plain(PsycoObject *po, PyTypeObject *tp);

/* a virtual instance of the class 'vtype' (a compile-time class that
   PsycoException_Plain allows), called with the tuple 'args'. Takes no
   references. */
EXTERNFN vinfo_t *
PsycoException_New(PsycoObject *po, vinfo_t *vtype, vinfo_t *args);

/* the virtual instance's item 'i', NULL for none (borrowed) */
PSY_INLINE vinfo_t *
PsycoException_Item(vinfo_t *v, int i)
{
    return v->array->items[i];
}

/* sets the virtual instance's item 'i' to 'x' (a new reference, or NULL) */
EXTERNFN void
PsycoException_SetItem(PsycoObject *po, vinfo_t *v, int i, vinfo_t *x);

/* the virtual instance 'inst' raised (pycompiler.c), with the context
   CPython's raise would give it then. Takes the reference. */
EXTERNFN void
PsycoException_Raise(PsycoObject *po, vinfo_t *inst);

/* a virtual instance of the builtin class 'type' (one PsycoException_Plain
   allows) made with the one argument 'arg' (none if NULL) and raised */
EXTERNFN void
PsycoException_RaiseNew(PsycoObject *po, PyObject *type, vinfo_t *arg);

/* PyObject_GetAttr's AttributeError for an instance 'obj' of a type
   without the attribute 'name' (an exact str) and without __getattr__,
   virtual, raised */
EXTERNFN void
PsycoException_RaiseAttr(PsycoObject *po, vinfo_t *obj, vinfo_t *name);

/* the thread's handled exception as sys.exc_info() finds it, or None (a new
   reference) */
EXTERNFN PyObject *
cimpl_handled_now(void);

#endif /* _PSY_EXCOBJECT_H */
