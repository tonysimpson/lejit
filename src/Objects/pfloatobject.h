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

/* virtual float v (psyco_computed_float) made real, to be stored where
   'old' is (pobject.h:PsycoObject_ComputeOver). le_float_write_over: the
   same in C, 'value' written into float o (or NULL), which the caller is
   about to replace by a new float of it, where compiled code would write
   it; whether it was. */
EXTERNFN bool
le_float_write_over(PyObject *o, double value);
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

/* repr() and str() of exact float v as a new str, where le_double_repr
   writes it (pfloatdigits.h); VINFO_OK where CPython's is legacy */
EXTERNFN vinfo_t *
PsycoFloat_Repr(PsycoObject *po, vinfo_t *v);

/* Some C implementations made visible for Modules/pmath.c */
/*
EXTERNFN void
cimpl_fp_from_long(long value, double* result);
EXTERNFN void
cimpl_fp_from_float(float value, double* result);
*/

#endif /* _PSY_FLOATOBJECT_H */
