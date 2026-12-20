 /***************************************************************/
/***             Psyco equivalent of abstract.h                ***/
 /***************************************************************/

#ifndef _PSY_ABSTRACT_H
#define _PSY_ABSTRACT_H


#include "pobject.h"


EXTERNFN vinfo_t* PsycoObject_Call(CompilerState* state, vinfo_t* callable_object,
                                   vinfo_t* args, vinfo_t* kw);

EXTERNFN vinfo_t* PsycoObject_Size(CompilerState* state, vinfo_t* vi);
EXTERNFN vinfo_t* PsycoObject_GetItem(CompilerState* state, vinfo_t* o, vinfo_t* key);
EXTERNFN bool PsycoObject_SetItem(CompilerState* state, vinfo_t* o, vinfo_t* key,
                                  vinfo_t* value);

EXTERNFN vinfo_t* PsycoSequence_GetItem(CompilerState* state, vinfo_t* o, vinfo_t* i);
EXTERNFN bool     PsycoSequence_SetItem(CompilerState* state, vinfo_t* o, vinfo_t* i,
                                        vinfo_t* value);
EXTERNFN vinfo_t* PsycoSequence_Contains(CompilerState* state, vinfo_t* seq,
                                         vinfo_t* ob);
EXTERNFN vinfo_t* PsycoSequence_Tuple(CompilerState* state, vinfo_t* seq);

EXTERNFN vinfo_t* PsycoNumber_Positive(CompilerState* state, vinfo_t* vi);
EXTERNFN vinfo_t* PsycoNumber_Negative(CompilerState* state, vinfo_t* vi);
EXTERNFN vinfo_t* PsycoNumber_Invert(CompilerState* state, vinfo_t* vi);
EXTERNFN vinfo_t* PsycoNumber_Absolute(CompilerState* state, vinfo_t* vi);

EXTERNFN vinfo_t* PsycoNumber_Add(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Or(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Xor(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_And(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Lshift(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Rshift(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Subtract(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Multiply(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Divmod(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Remainder(CompilerState* state, vinfo_t* v,vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Power(CompilerState* state, vinfo_t* v1, vinfo_t* v2,
                                    vinfo_t* v3);
EXTERNFN
vinfo_t* PsycoNumber_PowerNoMod(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_MatrixMultiply(CompilerState* state, vinfo_t* v, vinfo_t* w);

EXTERNFN
vinfo_t* PsycoNumber_FloorDivide(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_TrueDivide(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceFloorDivide(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceTrueDivide(CompilerState* state, vinfo_t* v, vinfo_t* w);

EXTERNFN
vinfo_t* PsycoNumber_InPlaceAdd(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceOr(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceXor(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceAnd(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceLshift(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceRshift(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceSubtract(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceMultiply(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceRemainder(CompilerState* state, vinfo_t* v,vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlacePower(CompilerState* state, vinfo_t* v1, vinfo_t* v2,
                                  vinfo_t* v3);
EXTERNFN
vinfo_t* PsycoNumber_InPlacePowerNoMod(CompilerState* state, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceMatrixMultiply(CompilerState* state, vinfo_t* v,
                                           vinfo_t* w);

   /* Attention! This does not catch PyExc_StopIteration.
      As with all meta-functions, when it returns NULL there is
      an exception set. All iterators raise PyExc_StopIteration at
      the meta-level (because this is not time-consuming, the
      exceptions being virtualized and not really set at Python's
      eyes): */
EXTERNFN vinfo_t* PsycoIter_Next(CompilerState* state, vinfo_t* iter);
EXTERNFN vinfo_t* PsycoObject_GetIter(CompilerState* state, vinfo_t* vi);


/* generic implementations of len() that reads the object's ob_size field
   and the tp_subscript of all sequences.
   See e.g. plistobject.c */
EXTERNFN vinfo_t* psyco_generic_immut_ob_size(CompilerState* state, vinfo_t* vi);
EXTERNFN vinfo_t* psyco_generic_mut_ob_size(CompilerState* state, vinfo_t* vi);
EXTERNFN vinfo_t* psyco_generic_subscript(CompilerState* state, vinfo_t* o,
					  vinfo_t* key);
EXTERNFN vinfo_t* psyco_generic_ass_subscript(CompilerState* state, vinfo_t* o,
					  vinfo_t* key, vinfo_t* value);


#endif /* _PSY_ABSTRACT_H */
