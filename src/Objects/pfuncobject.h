/***************************************************************/
/***            Psyco equivalent of funcobject.h               ***/
/***************************************************************/

#ifndef _PSY_FUNCOBJECT_H
#define _PSY_FUNCOBJECT_H

#include "pabstract.h"
#include "pobject.h"

#define FUNC_code DEF_FIELD(PyFunctionObject, PyObject *, func_code, OB_type)
#define FUNC_globals                                                          \
    DEF_FIELD(PyFunctionObject, PyObject *, func_globals, FUNC_code)
#define FUNC_defaults                                                         \
    DEF_FIELD(PyFunctionObject, PyObject *, func_defaults, FUNC_globals)
#define FUNC_kwdefaults                                                       \
    DEF_FIELD(PyFunctionObject, PyObject *, func_kwdefaults, FUNC_defaults)
#define FUNC_closure                                                          \
    DEF_FIELD(PyFunctionObject, PyObject *, func_closure, FUNC_kwdefaults)
#define FUNC_annotations                                                      \
    DEF_FIELD(PyFunctionObject, PyObject *, func_annotations, FUNC_closure)
#define FUNC_annotate                                                         \
    DEF_FIELD(PyFunctionObject, PyObject *, func_annotate, FUNC_annotations)

#define iFUNC_CODE FIELD_INDEX(FUNC_code)
#define iFUNC_GLOBALS FIELD_INDEX(FUNC_globals)
#define iFUNC_DEFAULTS FIELD_INDEX(FUNC_defaults)
#define iFUNC_KWDEFAULTS FIELD_INDEX(FUNC_kwdefaults)
#define iFUNC_CLOSURE FIELD_INDEX(FUNC_closure)
#define iFUNC_ANNOTATIONS FIELD_INDEX(FUNC_annotations)
#define iFUNC_ANNOTATE FIELD_INDEX(FUNC_annotate)
#define FUNC_TOTAL FIELDS_TOTAL(FUNC_annotate)

Value *pfunction_call(CompilerState *state, Value *func, Value *arg,
                      Value *kw);
Value *pfunction_simple_call(CompilerState *state, PyObject *f, Value *arg,
                             bool allow_inline);

/* A virtual function, made real when it is first used. Its attributes, set
   by SET_FUNCTION_ATTRIBUTE, start as NULL. */
Value *PsycoFunction_New(Value *code, Value *globals);

#endif /* _PSY_FUNCOBJECT_H */
