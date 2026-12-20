/***************************************************************/
/***            Psyco equivalent of classobject.h              ***/
/***************************************************************/

#ifndef _PSY_CLASSOBJECT_H
#define _PSY_CLASSOBJECT_H

#include "pabstract.h"
#include "pobject.h"

/* Instance methods */
#define METHOD_im_func DEF_FIELD(PyMethodObject, PyObject *, im_func, OB_type)
#define METHOD_im_self                                                         \
  DEF_FIELD(PyMethodObject, PyObject *, im_self, METHOD_im_func) 
#define iMETHOD_IM_FUNC FIELD_INDEX(METHOD_im_func)
#define iMETHOD_IM_SELF FIELD_INDEX(METHOD_im_self)
#define METHOD_TOTAL FIELDS_TOTAL(METHOD_im_self)

EXTERNFN Value *pinstancemethod_call(CompilerState *state, Value *methobj,
                                       Value *arg, Value *kw);

/***************************************************************/
/***   Virtual-time object builder                           ***/

/* not-yet-computed instance method objects. Usually not computed at all,
   but if it needs be, will call PyMethod_New(). */
EXTERNVAR source_virtual_t psyco_computed_method;

EXTERNFN
Value *PsycoMethod_New(PyObject *func, Value *self);

#endif /* _PSY_CLASSOBJECT_H */
