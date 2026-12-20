 /***************************************************************/
/***             Psyco equivalent of abstract.h                ***/
 /***************************************************************/

#ifndef _PSY_ABSTRACT_H
#define _PSY_ABSTRACT_H


#include "pobject.h"


EXTERNFN vinfo_t* PsycoObject_Call(CompilerState* po, vinfo_t* callable_object,
                                   vinfo_t* args, vinfo_t* kw);

EXTERNFN vinfo_t* PsycoObject_Size(CompilerState* po, vinfo_t* vi);
EXTERNFN vinfo_t* PsycoObject_GetItem(CompilerState* po, vinfo_t* o, vinfo_t* key);
EXTERNFN bool PsycoObject_SetItem(CompilerState* po, vinfo_t* o, vinfo_t* key,
                                  vinfo_t* value);

EXTERNFN vinfo_t* PsycoSequence_GetItem(CompilerState* po, vinfo_t* o, vinfo_t* i);
EXTERNFN bool     PsycoSequence_SetItem(CompilerState* po, vinfo_t* o, vinfo_t* i,
                                        vinfo_t* value);
EXTERNFN vinfo_t* PsycoSequence_Contains(CompilerState* po, vinfo_t* seq,
                                         vinfo_t* ob);
EXTERNFN vinfo_t* PsycoSequence_Tuple(CompilerState* po, vinfo_t* seq);

EXTERNFN vinfo_t* PsycoNumber_Positive(CompilerState* po, vinfo_t* vi);
EXTERNFN vinfo_t* PsycoNumber_Negative(CompilerState* po, vinfo_t* vi);
EXTERNFN vinfo_t* PsycoNumber_Invert(CompilerState* po, vinfo_t* vi);
EXTERNFN vinfo_t* PsycoNumber_Absolute(CompilerState* po, vinfo_t* vi);

EXTERNFN vinfo_t* PsycoNumber_Add(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Or(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Xor(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_And(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Lshift(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Rshift(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Subtract(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Multiply(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Divmod(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Remainder(CompilerState* po, vinfo_t* v,vinfo_t* w);
EXTERNFN vinfo_t* PsycoNumber_Power(CompilerState* po, vinfo_t* v1, vinfo_t* v2,
                                    vinfo_t* v3);
EXTERNFN
vinfo_t* PsycoNumber_PowerNoMod(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_MatrixMultiply(CompilerState* po, vinfo_t* v, vinfo_t* w);

EXTERNFN
vinfo_t* PsycoNumber_FloorDivide(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_TrueDivide(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceFloorDivide(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceTrueDivide(CompilerState* po, vinfo_t* v, vinfo_t* w);

EXTERNFN
vinfo_t* PsycoNumber_InPlaceAdd(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceOr(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceXor(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceAnd(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceLshift(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceRshift(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceSubtract(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceMultiply(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceRemainder(CompilerState* po, vinfo_t* v,vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlacePower(CompilerState* po, vinfo_t* v1, vinfo_t* v2,
                                  vinfo_t* v3);
EXTERNFN
vinfo_t* PsycoNumber_InPlacePowerNoMod(CompilerState* po, vinfo_t* v, vinfo_t* w);
EXTERNFN
vinfo_t* PsycoNumber_InPlaceMatrixMultiply(CompilerState* po, vinfo_t* v,
                                           vinfo_t* w);

   /* Attention! This does not catch PyExc_StopIteration.
      As with all meta-functions, when it returns NULL there is
      an exception set. All iterators raise PyExc_StopIteration at
      the meta-level (because this is not time-consuming, the
      exceptions being virtualized and not really set at Python's
      eyes): */
EXTERNFN vinfo_t* PsycoIter_Next(CompilerState* po, vinfo_t* iter);
EXTERNFN vinfo_t* PsycoObject_GetIter(CompilerState* po, vinfo_t* vi);


/* generic implementations of len() that reads the object's ob_size field
   and the tp_subscript of all sequences.
   See e.g. plistobject.c */
EXTERNFN vinfo_t* psyco_generic_immut_ob_size(CompilerState* po, vinfo_t* vi);
EXTERNFN vinfo_t* psyco_generic_mut_ob_size(CompilerState* po, vinfo_t* vi);
EXTERNFN vinfo_t* psyco_generic_subscript(CompilerState* po, vinfo_t* o,
					  vinfo_t* key);
EXTERNFN vinfo_t* psyco_generic_ass_subscript(CompilerState* po, vinfo_t* o,
					  vinfo_t* key, vinfo_t* value);


#endif /* _PSY_ABSTRACT_H */
