/***************************************************************/
/***             Psyco equivalent of abstract.h                ***/
/***************************************************************/

#ifndef _PSY_ABSTRACT_H
#define _PSY_ABSTRACT_H

#include "pobject.h"

Value *PsycoObject_Call(CompilerState *state, Value *callable_object,
                        Value *args, Value *kw);

Value *PsycoObject_Size(CompilerState *state, Value *o);
Value *PsycoObject_GetItem(CompilerState *state, Value *o, Value *key);
bool PsycoObject_SetItem(CompilerState *state, Value *o, Value *key,
                         Value *value);

Value *PsycoSequence_GetItem(CompilerState *state, Value *o, Value *i);
bool PsycoSequence_SetItem(CompilerState *state, Value *o, Value *i,
                           Value *value);
Value *PsycoSequence_Contains(CompilerState *state, Value *seq, Value *ob);
Value *PsycoSequence_Tuple(CompilerState *state, Value *seq);

/* the int or __index__ 'v' as a C ssize_t, raising 'exc' where it doesn't
   fit, as PyNumber_AsSsize_t does */
Value *PsycoNumber_AsSsize_t(CompilerState *state, Value *v, PyObject *exc);
Value *PsycoNumber_Positive(CompilerState *state, Value *o);
Value *PsycoNumber_Negative(CompilerState *state, Value *o);
Value *PsycoNumber_Invert(CompilerState *state, Value *o);
Value *PsycoNumber_Absolute(CompilerState *state, Value *o);

Value *PsycoNumber_Add(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Or(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Xor(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_And(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Lshift(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Rshift(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Subtract(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Multiply(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Divmod(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Remainder(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_Power(CompilerState *state, Value *v1, Value *v2,
                         Value *v3);
Value *PsycoNumber_PowerNoMod(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_MatrixMultiply(CompilerState *state, Value *v, Value *w);

Value *PsycoNumber_FloorDivide(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_TrueDivide(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceFloorDivide(CompilerState *state, Value *v,
                                      Value *w);
Value *PsycoNumber_InPlaceTrueDivide(CompilerState *state, Value *v, Value *w);

Value *PsycoNumber_InPlaceAdd(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceOr(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceXor(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceAnd(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceLshift(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceRshift(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceSubtract(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceMultiply(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceRemainder(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlacePower(CompilerState *state, Value *v1, Value *v2,
                                Value *v3);
Value *PsycoNumber_InPlacePowerNoMod(CompilerState *state, Value *v, Value *w);
Value *PsycoNumber_InPlaceMatrixMultiply(CompilerState *state, Value *v,
                                         Value *w);

/* Attention! This does not catch PyExc_StopIteration.
   As with all meta-functions, when it returns NULL there is
   an exception set. All iterators raise PyExc_StopIteration at
   the meta-level (because this is not time-consuming, the
   exceptions being virtualized and not really set at Python's
   eyes): */
Value *PsycoIter_Next(CompilerState *state, Value *iter);
Value *PsycoObject_GetIter(CompilerState *state, Value *o);

/* generic implementations of len() that reads the object's ob_size field
   and the tp_subscript of all sequences.
   See e.g. plistobject.c */
Value *psyco_generic_immut_ob_size(CompilerState *state, Value *o);
Value *psyco_generic_mut_ob_size(CompilerState *state, Value *o);
Value *psyco_generic_subscript(CompilerState *state, Value *o, Value *key);
Value *psyco_generic_ass_subscript(CompilerState *state, Value *o, Value *key,
                                   Value *value);

#endif /* _PSY_ABSTRACT_H */
