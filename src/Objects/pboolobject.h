#ifndef _PSY_BOOLOBJECT_H
#define _PSY_BOOLOBJECT_H
#include "../psyco.h"
#include "pobject.h"
#include "pabstract.h"

/* Py_True if the condition holds, or Py_False. They are immortal, so there is
   no reference to count. */
EXTERNFN vinfo_t *PsycoBool_FromCondition(CompilerState *state, condition_code_t cc);

/* bool(object). It calls Python if the type of the object isn't known. */
EXTERNFN vinfo_t *PsycoBool_FromObject(CompilerState *state, vinfo_t *object);

#endif /* _PSY_BOOLOBJECT_H */
