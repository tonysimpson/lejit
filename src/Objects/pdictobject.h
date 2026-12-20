 /***************************************************************/
/***            Psyco equivalent of dictobject.h               ***/
 /***************************************************************/

#ifndef _PSY_DICTOBJECT_H
#define _PSY_DICTOBJECT_H


#include "pobject.h"
#include "pabstract.h"

EXTERNFN vinfo_t* PsycoDict_New(CompilerState* po);
EXTERNFN vinfo_t* PsycoDict_Copy(CompilerState* po, vinfo_t* orig);
EXTERNFN bool PsycoDict_SetItem(CompilerState* po, vinfo_t* vdict,
				vinfo_t* key, vinfo_t* vvalue);
EXTERNFN bool PsycoDict_SetItemC(CompilerState* po, vinfo_t* vdict,
                                 PyObject* key, vinfo_t* vvalue);
EXTERNFN vinfo_t* PsycoDict_NewPresized(CompilerState* po, long minused);
EXTERNFN vinfo_t* PsycoDict_FromPairs(CompilerState* po, int count,
                                      vinfo_t** pairs);


#endif /* _PSY_LISTOBJECT_H */
