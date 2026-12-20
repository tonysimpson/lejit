 /***************************************************************/
/***            Psyco equivalent of dictobject.h               ***/
 /***************************************************************/

#ifndef _PSY_DICTOBJECT_H
#define _PSY_DICTOBJECT_H


#include "pobject.h"
#include "pabstract.h"

Value* PsycoDict_New(CompilerState* state);
Value* PsycoDict_Copy(CompilerState* state, Value* orig);
bool PsycoDict_SetItem(CompilerState* state, Value* vdict,
				Value* key, Value* vvalue);
bool PsycoDict_SetItemC(CompilerState* state, Value* vdict,
                                 PyObject* key, Value* vvalue);
Value* PsycoDict_NewPresized(CompilerState* state, long minused);
Value* PsycoDict_FromPairs(CompilerState* state, int count,
                                      Value** pairs);


#endif /* _PSY_LISTOBJECT_H */
