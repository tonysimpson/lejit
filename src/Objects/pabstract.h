 /***************************************************************/
/***             Psyco equivalent of abstract.h                ***/
 /***************************************************************/

#ifndef _PSY_ABSTRACT_H
#define _PSY_ABSTRACT_H


#include "pobject.h"


EXTERNFN Value* PsycoObject_Call(CompilerState* state, Value* callable_object,
                                   Value* args, Value* kw);

EXTERNFN Value* PsycoObject_Size(CompilerState* state, Value* vi);
EXTERNFN Value* PsycoObject_GetItem(CompilerState* state, Value* o, Value* key);
EXTERNFN bool PsycoObject_SetItem(CompilerState* state, Value* o, Value* key,
                                  Value* value);

EXTERNFN Value* PsycoSequence_GetItem(CompilerState* state, Value* o, Value* i);
EXTERNFN bool     PsycoSequence_SetItem(CompilerState* state, Value* o, Value* i,
                                        Value* value);
EXTERNFN Value* PsycoSequence_Contains(CompilerState* state, Value* seq,
                                         Value* ob);
EXTERNFN Value* PsycoSequence_Tuple(CompilerState* state, Value* seq);

EXTERNFN Value* PsycoNumber_Positive(CompilerState* state, Value* vi);
EXTERNFN Value* PsycoNumber_Negative(CompilerState* state, Value* vi);
EXTERNFN Value* PsycoNumber_Invert(CompilerState* state, Value* vi);
EXTERNFN Value* PsycoNumber_Absolute(CompilerState* state, Value* vi);

EXTERNFN Value* PsycoNumber_Add(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_Or(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_Xor(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_And(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_Lshift(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_Rshift(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_Subtract(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_Multiply(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_Divmod(CompilerState* state, Value* v, Value* w);
EXTERNFN Value* PsycoNumber_Remainder(CompilerState* state, Value* v,Value* w);
EXTERNFN Value* PsycoNumber_Power(CompilerState* state, Value* v1, Value* v2,
                                    Value* v3);
EXTERNFN
Value* PsycoNumber_PowerNoMod(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_MatrixMultiply(CompilerState* state, Value* v, Value* w);

EXTERNFN
Value* PsycoNumber_FloorDivide(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_TrueDivide(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceFloorDivide(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceTrueDivide(CompilerState* state, Value* v, Value* w);

EXTERNFN
Value* PsycoNumber_InPlaceAdd(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceOr(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceXor(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceAnd(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceLshift(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceRshift(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceSubtract(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceMultiply(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceRemainder(CompilerState* state, Value* v,Value* w);
EXTERNFN
Value* PsycoNumber_InPlacePower(CompilerState* state, Value* v1, Value* v2,
                                  Value* v3);
EXTERNFN
Value* PsycoNumber_InPlacePowerNoMod(CompilerState* state, Value* v, Value* w);
EXTERNFN
Value* PsycoNumber_InPlaceMatrixMultiply(CompilerState* state, Value* v,
                                           Value* w);

   /* Attention! This does not catch PyExc_StopIteration.
      As with all meta-functions, when it returns NULL there is
      an exception set. All iterators raise PyExc_StopIteration at
      the meta-level (because this is not time-consuming, the
      exceptions being virtualized and not really set at Python's
      eyes): */
EXTERNFN Value* PsycoIter_Next(CompilerState* state, Value* iter);
EXTERNFN Value* PsycoObject_GetIter(CompilerState* state, Value* vi);


/* generic implementations of len() that reads the object's ob_size field
   and the tp_subscript of all sequences.
   See e.g. plistobject.c */
EXTERNFN Value* psyco_generic_immut_ob_size(CompilerState* state, Value* vi);
EXTERNFN Value* psyco_generic_mut_ob_size(CompilerState* state, Value* vi);
EXTERNFN Value* psyco_generic_subscript(CompilerState* state, Value* o,
					  Value* key);
EXTERNFN Value* psyco_generic_ass_subscript(CompilerState* state, Value* o,
					  Value* key, Value* value);


#endif /* _PSY_ABSTRACT_H */
