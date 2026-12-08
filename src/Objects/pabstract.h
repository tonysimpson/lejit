/***************************************************************/
/***             Psyco equivalent of abstract.h                ***/
/***************************************************************/

#ifndef _PSY_ABSTRACT_H
#define _PSY_ABSTRACT_H

#include "pobject.h"
#include "../Python/pycinternal.h"

EXTERNFN vinfo_t *
PsycoObject_Call(PsycoObject *po, vinfo_t *callable_object, vinfo_t *args,
                 vinfo_t *kw);
/* callable([self,] *args[:nargs], **dict(zip(kwnames, kwvalues))) as
   ceval calls it, through PyObject_Vectorcall: self may be NULL, kwnames
   is NULL or a tuple of exact str. NULL with no exception set where there
   is no vectorcall; the caller then calls with a tuple. */
EXTERNFN vinfo_t *
psyco_vectorcall(PsycoObject *po, vinfo_t *callable, vinfo_t *self,
                 vinfo_t **args, int nargs, PyObject *kwnames,
                 vinfo_t **kwvalues);
#if LE_STACK_SEGMENTS
/* the same with no self, made on a stack segment (segments.c) */
EXTERNFN vinfo_t *
psyco_vectorcall_as_direct(PsycoObject *po, vinfo_t *callable, vinfo_t **args,
                           int nargs, PyObject *kwnames, vinfo_t **kwvalues);
#endif
/* call(callable, args, kw), a residual call with PyObject_Call's
   arguments, through psyco_vectorcall_tuple where it can be */
EXTERNFN vinfo_t *
psyco_residual_call(PsycoObject *po, void *call, vinfo_t *callable,
                    vinfo_t *args, vinfo_t *kw);
/* the meta of calling an object of exactly type 'tp' while its tp_call is
   the one it has now; several types may share one tp_call */
typedef vinfo_t *(*call_meta_fn)(PsycoObject *, vinfo_t *, vinfo_t *,
                                 vinfo_t *);
EXTERNFN void
Psyco_DefineCallMeta(PyTypeObject *tp, call_meta_fn meta);

EXTERNFN vinfo_t *
PsycoObject_Size(PsycoObject *po, vinfo_t *vi);
/* len(o): its size as an int, the result of the call of len being
   compiled, which a Python __len__'s body may be inlined into
   (ptypeobject.c:pslot_sq_length) */
EXTERNFN vinfo_t *
PsycoObject_Length(PsycoObject *po, vinfo_t *o);
EXTERNFN vinfo_t *
PsycoObject_GetItem(PsycoObject *po, vinfo_t *o, vinfo_t *key);
EXTERNFN bool
PsycoObject_SetItem(PsycoObject *po, vinfo_t *o, vinfo_t *key, vinfo_t *value);
EXTERNFN bool
PsycoObject_DelItem(PsycoObject *po, vinfo_t *o, vinfo_t *key);

EXTERNFN vinfo_t *
PsycoSequence_GetItem(PsycoObject *po, vinfo_t *o, vinfo_t *i);
EXTERNFN vinfo_t *
PsycoSequence_Contains(PsycoObject *po, vinfo_t *seq, vinfo_t *ob);
EXTERNFN vinfo_t *
PsycoSequence_Fast(PsycoObject *po, vinfo_t *v, const char *m);

EXTERNFN vinfo_t *
PsycoNumber_Positive(PsycoObject *po, vinfo_t *vi);
EXTERNFN vinfo_t *
PsycoNumber_Negative(PsycoObject *po, vinfo_t *vi);
EXTERNFN vinfo_t *
PsycoNumber_Invert(PsycoObject *po, vinfo_t *vi);
EXTERNFN vinfo_t *
PsycoNumber_Absolute(PsycoObject *po, vinfo_t *vi);

/* Where binary_op1 or binary_iop1 is while it calls a slot's meta
   (pr.number_at): NUMBER_AT_BINARY, binary_op1's call of a slot, with
   pr.number_next the slot it calls next if this one declines;
   NUMBER_AT_INPLACE, binary_iop1's call of the in-place slot. */
#define NUMBER_AT_BINARY 1
#define NUMBER_AT_INPLACE 2
/* Whether the call of slot 'slot' (an offset in PyNumberMethods, an
   in-place one if 'inplace') on v and w, from binary_op1 or binary_iop1,
   is for the operator whose instruction's tail is set (pr.inline_op): what
   the operator does if the call declines, for PsycoNumber_Declined, with
   *next, or -1 */
EXTERNFN long
PsycoNumber_InlineRest(PsycoObject *po, vinfo_t *v, vinfo_t *w, size_t slot,
                       bool inplace, void **next);
/* the operator's result once that call declined, emitted as its run-time
   rest */
EXTERNFN vinfo_t *
PsycoNumber_Declined(PsycoObject *po, vinfo_t *v, vinfo_t *w, long rest,
                     void *next);
EXTERNFN vinfo_t *
PsycoNumber_Add(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Or(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Xor(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_And(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Lshift(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Rshift(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Subtract(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Multiply(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Divide(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Divmod(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Remainder(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoNumber_Power(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, vinfo_t *v3);

EXTERNFN
vinfo_t *
PsycoNumber_FloorDivide(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_TrueDivide(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceFloorDivide(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceTrueDivide(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_MatrixMultiply(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceMatrixMultiply(PsycoObject *po, vinfo_t *v, vinfo_t *w);

EXTERNFN
vinfo_t *
PsycoNumber_InPlaceAdd(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceOr(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceXor(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceAnd(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceLshift(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceRshift(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceSubtract(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceMultiply(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceDivide(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlaceRemainder(PsycoObject *po, vinfo_t *v, vinfo_t *w);
EXTERNFN
vinfo_t *
PsycoNumber_InPlacePower(PsycoObject *po, vinfo_t *v1, vinfo_t *v2,
                         vinfo_t *v3);

/* Attention! This does not catch PyExc_StopIteration.
   As with all meta-functions, when it returns NULL there is
   an exception set. All iterators raise PyExc_StopIteration at
   the meta-level (because this is not time-consuming, the
   exceptions being virtualized and not really set at Python's
   eyes): */
EXTERNFN vinfo_t *
PsycoIter_Next(PsycoObject *po, vinfo_t *iter);
EXTERNFN vinfo_t *
PsycoObject_GetIter(PsycoObject *po, vinfo_t *vi);
/* PyObject_GetIter(vi) for a heap type 't' whose tp_iter is 'f', a slot
   function with a meta */
EXTERNFN vinfo_t *
PsycoObject_CallIterSlot(PsycoObject *po, vinfo_t *vi, PyTypeObject *t,
                         getiterfunc f);
/* PyObject_GetIter's check of r, what the __iter__ of a heap type tp
   returned, that it is an iterator: r, or NULL with TypeError (r taken) */
EXTERNFN vinfo_t *
PsycoObject_IterResult(PsycoObject *po, PyTypeObject *tp, vinfo_t *r);

/* generic implementations of len() that reads the object's ob_size field
   and the tp_subscript of all sequences.
   See e.g. plistobject.c */
EXTERNFN vinfo_t *
psyco_generic_subscript(PsycoObject *po, vinfo_t *o, vinfo_t *key);
EXTERNFN bool
psyco_generic_ass_subscript(PsycoObject *po, vinfo_t *o, vinfo_t *key,
                            vinfo_t *value);

#endif /* _PSY_ABSTRACT_H */
