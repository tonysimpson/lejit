#include "pboolobject.h"

Value *
PsycoBool_FromCondition(CompilerState *state, Condition condition)
{
    Value *result =
        integer_conditional(state, condition, (long)Py_True, (long)Py_False);
    Psyco_AssertType(state, result, &PyBool_Type);
    return result;
}

Value *
PsycoBool_FromObject(CompilerState *state, Value *object)
{
    PyTypeObject *type = Psyco_KnownType(object);
    Value *is_true;
    Condition condition;
    if (type == &PyBool_Type) {
        Value_Incref(object);
        return object;
    }
    if (type == NULL) {
        is_true = psyco_generic_call(state, PyObject_IsTrue, CfCommonInquiry,
                                     "v", object);
    }
    else {
        is_true = PsycoObject_IsTrue(state, object);
    }
    condition = integer_NON_NULL(state, is_true);
    if (condition == CC_ERROR) {
        return NULL;
    }
    return PsycoBool_FromCondition(state, condition);
}

void
psy_boolobject_init(void)
{
}
