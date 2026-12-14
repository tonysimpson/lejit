/***************************************************************/
/***             Psyco equivalent of floatobject.h               ***/
/***************************************************************/

#ifndef _PSY_FLOATOBJECT_H
#define _PSY_FLOATOBJECT_H

#include <iencoding.h>
#include "pobject.h"
#include "pabstract.h"

#define FLOAT_ob_fval DEF_FIELD(PyFloatObject, ob_fval, OB_type)
#define iFLOAT_OB_FVAL FIELD_INDEX(FLOAT_ob_fval)
#define FLOAT_TOTAL FIELDS_TOTAL(FLOAT_ob_fval)

/***************************************************************/
/***   Virtual-time object builder                           ***/

/* not-yet-computed integers; it will call PyFloat_FromDouble */
EXTERNVAR source_virtual_t psyco_computed_float;

/* a + b and a * b giving a's NaN when both are NaNs, as CPython's
   specialised float instructions do; in C the compiler may swap a
   commutative operation's operands */
PSY_INLINE double
psyco_addsd(double a, double b)
{
    __asm__("addsd %1, %0" : "+x"(a) : "x"(b));
    return a;
}
PSY_INLINE double
psyco_mulsd(double a, double b)
{
    __asm__("mulsd %1, %0" : "+x"(a) : "x"(b));
    return a;
}

/* !! consumes a references to vdouble. PsycoFloat_FromLong() does not. */
PSY_INLINE vinfo_t *
PsycoFloat_FROM_DOUBLE(vinfo_t *vdouble)
{
    vinfo_t *result = vinfo_new(VirtualTime_New(&psyco_computed_float));
    result->array = array_new(FLOAT_TOTAL);
    result->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)(&PyFloat_Type)));
    result->array->items[iFLOAT_OB_FVAL] = vdouble;
    return result;
}

PSY_INLINE vinfo_t *
PsycoFloat_FromDouble(vinfo_t *vdouble)
{
    vinfo_incref(vdouble);
    return PsycoFloat_FROM_DOUBLE(vdouble);
}

PSY_INLINE vinfo_t *
PsycoFloat_AS_DOUBLE(PsycoObject *po, vinfo_t *v)
{ /* no type check; does not return a new reference. */
    if (is_runtime(v->source))
        return psyco_float_fval(po, v);
    return psyco_get_const(po, v, FLOAT_ob_fval);
}

/* whether v is a virtual float PsycoFloat_ComputeOver may write over an
   old one */
PSY_INLINE bool
PsycoFloat_Reusable(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_float) &&
           is_runtime(v->array->items[iFLOAT_OB_FVAL]->source);
}

/* v made real, as compute_vinfo does, to be stored where run-time 'old'
   is, whose reference the caller lets go of straight after: a virtual
   float is written into old in place where old is an exact float nothing
   else holds (x64/ipyencoding.c:psyco_float_from_double). Everything the
   frame borrows that old could be must be owned first. */
EXTERNFN bool
PsycoFloat_ComputeOver(PsycoObject *po, vinfo_t *v, vinfo_t *old);

/* Run-time float x (consumed), a new reference a C function made for
   this result alone (as PyFloat_FromDouble does), as a virtual float of
   its double; the object is freed at once. x itself where the frame
   doesn't own it alone. */
EXTERNFN vinfo_t *
PsycoFloat_TakeFresh(PsycoObject *po, vinfo_t *x);
/* the condition that word 'w' is within 2**53 of zero, where its double
   is exact */
EXTERNFN condition_code_t
word_exact_as_double(PsycoObject *po, vinfo_t *w);

/* PyFloat_AsDouble's meta (pfloatobject.c): a new reference
   to the double, NULL on error */
EXTERNFN vinfo_t *
PsycoFloat_AsDouble(PsycoObject *po, vinfo_t *op);

EXTERNFN double
cimpl_fp_from_long(long value);

/* A double holding a whole number (truncated or rounded) as an int:
   float___trunc___impl's fast case, LONG_MIN < whole < LONG_MAX, as a
   run-time condition. Returns 1 with a new virtual int in *result, 0 if it
   doesn't fit (NaN, infinities, huge values: the caller asks CPython), -1
   on error. */
EXTERNFN int
PsycoFloat_WholeToLong(PsycoObject *po, vinfo_t *vwhole, vinfo_t **result);
/* the whole part of x, as float___trunc___impl and float___round___impl
   (no ndigits) compute it */
EXTERNFN vinfo_t *
PsycoFloat_Trunc(PsycoObject *po, vinfo_t *vd);
EXTERNFN vinfo_t *
PsycoFloat_RoundEven(PsycoObject *po, vinfo_t *vd);

/* Some C implementations made visible for Modules/pmath.c */
/*
EXTERNFN void
cimpl_fp_from_long(long value, double* result);
EXTERNFN void
cimpl_fp_from_float(float value, double* result);
*/

#endif /* _PSY_FLOATOBJECT_H */
