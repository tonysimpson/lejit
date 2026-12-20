/***************************************************************/
/***            Psyco equivalent of longobject.h               ***/
/***************************************************************/

#ifndef _PSY_LONGOBJECT_H
#define _PSY_LONGOBJECT_H

#include "pabstract.h"
#include "pobject.h"

/* XXX tony: We should implement a virtual-time computed version of
PyLong */

#define PsycoLong_Check(tp) PyType_TypeCheck(tp, &PyLong_Type)

EXTERNFN Value *PsycoLong_AsLong(CompilerState *state, Value *v);
EXTERNFN bool PsycoLong_AsDouble(CompilerState *state, Value *v, Value **vd);
EXTERNFN Value *PsycoLong_FromUnsignedLong(CompilerState *state, Value *v);
EXTERNFN Value *PsycoLong_FromLong(CompilerState *state, Value *v);
EXTERNFN Value *PsycoLong_FROM_LONG(CompilerState *state, Value *v); /* consumes v */

#endif /* _PSY_LONGOBJECT_H */
