 /***************************************************************/
/***            Psyco equivalent of dictobject.h               ***/
 /***************************************************************/

#ifndef _PSY_DICTOBJECT_H
#define _PSY_DICTOBJECT_H


#include "pobject.h"
#include "pabstract.h"

EXTERNFN vinfo_t* PsycoDict_New(CompilerState* state);
EXTERNFN vinfo_t* PsycoDict_Copy(CompilerState* state, vinfo_t* orig);
EXTERNFN bool PsycoDict_SetItem(CompilerState* state, vinfo_t* vdict,
				vinfo_t* key, vinfo_t* vvalue);
EXTERNFN bool PsycoDict_SetItemC(CompilerState* state, vinfo_t* vdict,
                                 PyObject* key, vinfo_t* vvalue);
EXTERNFN vinfo_t* PsycoDict_NewPresized(CompilerState* state, long minused);
EXTERNFN vinfo_t* PsycoDict_FromPairs(CompilerState* state, int count,
                                      vinfo_t** pairs);


#endif /* _PSY_LISTOBJECT_H */
