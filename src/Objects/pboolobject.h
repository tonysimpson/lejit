#ifndef _PSY_BOOLOBJECT_H
#define _PSY_BOOLOBJECT_H
#include "../psyco.h"
#include "pobject.h"
#include "pabstract.h"
#include "plongobject.h"

/* Bools not made yet. A bool is an int, and a virtual bool is laid out as a
   virtual int: its word is the 0 or 1 of a condition, kept in the processor
   flags for as long as nothing else needs them, so a jump on the bool tests
   the condition. Py_True or Py_False is chosen only where something needs
   the object. */
extern VirtualSource psyco_computed_bool;

/* True if the condition holds, or False. They are immortal, so there is no
   reference to count. */
Value *PsycoBool_FromCondition(CompilerState *state, Condition condition);

/* The condition under which the bool 'value' is True */
Condition PsycoBool_IsTrue(CompilerState *state, Value *value);

/* bool(object). It calls Python if the type of the object isn't known. */
Value *PsycoBool_FromObject(CompilerState *state, Value *object);

#endif /* _PSY_BOOLOBJECT_H */
