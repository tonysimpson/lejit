#include "pboolobject.h"

DEFINEFN
vinfo_t *PsycoBool_FromCondition(CompilerState *po, condition_code_t cc) {
  vinfo_t *result =
      integer_conditional(po, cc, (long)Py_True, (long)Py_False);
  Psyco_AssertType(po, result, &PyBool_Type);
  return result;
}

DEFINEFN
vinfo_t *PsycoBool_FromObject(CompilerState *po, vinfo_t *object) {
  PyTypeObject *type = Psyco_KnownType(object);
  vinfo_t *is_true;
  condition_code_t cc;
  if (type == &PyBool_Type) {
    vinfo_incref(object);
    return object;
  }
  if (type == NULL)
    is_true =
        psyco_generic_call(po, PyObject_IsTrue, CfCommonInquiry, "v", object);
  else
    is_true = PsycoObject_IsTrue(po, object);
  cc = integer_NON_NULL(po, is_true);
  if (cc == CC_ERROR)
    return NULL;
  return PsycoBool_FromCondition(po, cc);
}

INITIALIZATIONFN
void psy_boolobject_init(void) { }
