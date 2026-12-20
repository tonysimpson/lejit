#include "pboolobject.h"

DEFINEFN
Value *PsycoBool_FromCondition(CompilerState *state, condition_code_t cc) {
  Value *result =
      integer_conditional(state, cc, (long)Py_True, (long)Py_False);
  Psyco_AssertType(state, result, &PyBool_Type);
  return result;
}

DEFINEFN
Value *PsycoBool_FromObject(CompilerState *state, Value *object) {
  PyTypeObject *type = Psyco_KnownType(object);
  Value *is_true;
  condition_code_t cc;
  if (type == &PyBool_Type) {
    Value_Incref(object);
    return object;
  }
  if (type == NULL)
    is_true =
        psyco_generic_call(state, PyObject_IsTrue, CfCommonInquiry, "v", object);
  else
    is_true = PsycoObject_IsTrue(state, object);
  cc = integer_NON_NULL(state, is_true);
  if (cc == CC_ERROR)
    return NULL;
  return PsycoBool_FromCondition(state, cc);
}

INITIALIZATIONFN
void psy_boolobject_init(void) { }
