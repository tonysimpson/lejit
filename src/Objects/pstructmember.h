 /***************************************************************/
/***           Psyco equivalent of structmember.h              ***/
 /***************************************************************/

#ifndef _PSY_STRUCTMEMBER_H
#define _PSY_STRUCTMEMBER_H

#include "../Python/pycompiler.h"
#include "pobject.h"


EXTERNFN
Value* PsycoMember_GetOne(CompilerState* state, Value* addr, PyMemberDef* l);


#endif /* _PSY_STRUCTMEMBER_H */
