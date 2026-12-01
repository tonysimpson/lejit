/***************************************************************/
/***           Psyco equivalent of methodobject.h              ***/
/***************************************************************/

#ifndef _PSY_METHODOBJECT_H
#define _PSY_METHODOBJECT_H

#include "pobject.h"
#include "pabstract.h"

#define CFUNC_m_ml DEF_FIELD(PyCFunctionObject, m_ml, OB_type)
#define CFUNC_m_self DEF_FIELD(PyCFunctionObject, m_self, CFUNC_m_ml)
#define iCFUNC_M_ML FIELD_INDEX(CFUNC_m_ml)
#define iCFUNC_M_SELF FIELD_INDEX(CFUNC_m_self)
#define CFUNC_TOTAL FIELDS_TOTAL(CFUNC_m_self)

/* A meta for a METH_FASTCALL function takes its positional arguments as a
   tuple, like a METH_VARARGS one (vself, vargs). Its residual fallback is
   PsycoCFunction_CallFast: the C function itself takes an array. */
EXTERNFN vinfo_t *
PsycoCFunction_CallFast(PsycoObject *po, PyCFunction meth, int flags,
                        vinfo_t *vself, vinfo_t *vargs);

/* A meta for a call with keywords of the METH_KEYWORDS function 'meth',
   which no other meta is given: (vself, vargs, kwargs), kwargs pending
   (pdictobject.h:PsycoDict_PendingNames). It returns NULL with no
   exception for the call as it would be made without it. */
typedef vinfo_t *(*keywords_meta_fn)(PsycoObject *po, vinfo_t *vself,
                                     vinfo_t *vargs, vinfo_t *kwargs);
EXTERNFN void
Psyco_DefineKeywordsMeta(PyCFunction meth, keywords_meta_fn meta);

#if ALL_CHECKS
/* compiled METH_FASTCALL calls with an argument array, and residual
   PyCFunction_Call sites (lejit._core._stats(), for tests) */
EXTERNVAR long psyco_stat_cfunc_fast;
EXTERNVAR long psyco_stat_cfunc_proxy;
#endif

/***************************************************************/
/***   Virtual-time object builder                           ***/

/* not-yet-computed C method objects, with a m_ml and m_self field.
   Usually not computed at all, but if it needs be, will call
   PyCFunction_New(). */
EXTERNVAR source_virtual_t psyco_computed_cfunction;

PSY_INLINE vinfo_t *
PsycoCFunction_New(PsycoObject *po, PyMethodDef *ml, vinfo_t *self)
{
    vinfo_t *result = vinfo_new(VirtualTime_New(&psyco_computed_cfunction));
    result->array = array_new(CFUNC_TOTAL);
    result->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)(&PyCFunction_Type)));
    result->array->items[iCFUNC_M_ML] = vinfo_new(CompileTime_New((long)ml));
    vinfo_incref(self);
    result->array->items[iCFUNC_M_SELF] = self;
    return result;
}

#endif /* _PSY_METHODOBJECT_H */
