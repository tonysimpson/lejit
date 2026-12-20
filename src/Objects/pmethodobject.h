/***************************************************************/
/***           Psyco equivalent of methodobject.h              ***/
/***************************************************************/

#ifndef _PSY_METHODOBJECT_H
#define _PSY_METHODOBJECT_H

#include "pobject.h"
#include "pabstract.h"

#define CFUNC_m_ml DEF_FIELD(PyCFunctionObject, PyMethodDef *, m_ml, OB_type)
#define CFUNC_m_self                                                          \
    DEF_FIELD(PyCFunctionObject, PyObject *, m_self, CFUNC_m_ml)
#define iCFUNC_M_ML FIELD_INDEX(CFUNC_m_ml)
#define iCFUNC_M_SELF FIELD_INDEX(CFUNC_m_self)
#define CFUNC_TOTAL FIELDS_TOTAL(CFUNC_m_self)

Value *PsycoCFunction_Call(CompilerState *state, Value *func, Value *tuple,
                           Value *kw);

/***************************************************************/
/***   Virtual-time object builder                           ***/

/* not-yet-computed C method objects, with a m_ml and m_self field.
   Usually not computed at all, but if it needs be, will call
   PyCFunction_New(). */
extern VirtualSource psyco_computed_cfunction;

static inline Value *
PsycoCFunction_New(CompilerState *state, PyMethodDef *ml, Value *self)
{
    Value *result = Value_New(VirtualTime_New(&psyco_computed_cfunction));
    result->array = ValueArray_New(CFUNC_TOTAL);
    result->array->items[iOB_TYPE] =
        Value_New(CompileTime_New((long)(&PyCFunction_Type)));
    result->array->items[iCFUNC_M_ML] = Value_New(CompileTime_New((long)ml));
    Value_Incref(self);
    result->array->items[iCFUNC_M_SELF] = self;
    return result;
}

#endif /* _PSY_METHODOBJECT_H */
