#include "pboolobject.h"

Value *
PsycoBool_FromCondition(CompilerState *state, Condition condition)
{
    if (condition == CC_ALWAYS_TRUE || condition == CC_ALWAYS_FALSE) {
        PyObject *object = condition == CC_ALWAYS_TRUE ? Py_True : Py_False;
        Value *result = Value_New(CompileTime_New((long)object));
        Psyco_AssertType(state, result, &PyBool_Type);
        return result;
    }
    Value *result = Value_New(VirtualTime_New(&psyco_computed_bool));
    result->array = ValueArray_New(LONG_TOTAL);
    result->array->items[iOB_TYPE] =
        Value_New(CompileTime_New((long)&PyBool_Type));
    result->array->items[iLONG_WORD] = Value_FromCondition(state, condition);
    return result;
}

Condition
PsycoBool_IsTrue(CompilerState *state, Value *value)
{
    if (value->source == VirtualTime_New(&psyco_computed_bool)) {
        return integer_non_null(state, Value_GetItem(value, iLONG_WORD));
    }
    return integer_cmp_i(state, value, (long)Py_True, Py_EQ);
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

/* the object of a virtual bool: True where its word isn't 0 */
static bool
compute_bool(CompilerState *state, Value *v)
{
    Condition is_true = integer_non_null(state, Value_GetItem(v, iLONG_WORD));
    if (is_true == CC_ERROR) {
        return false;
    }
    Value *object =
        integer_conditional(state, is_true, (long)Py_True, (long)Py_False);
    /* 'v' keeps its word, so the int code still finds it */
    Value_Move(state, v, object);
    return true;
}

static PyObject *
direct_compute_bool(Value *v, char *data)
{
    long word = direct_read_value(Value_GetItem(v, iLONG_WORD), data);
    if (PyErr_Occurred()) {
        return NULL;
    }
    return PyBool_FromLong(word);
}

VirtualSource psyco_computed_bool;

void
psy_boolobject_init(void)
{
    INIT_SVIRTUAL(psyco_computed_bool, compute_bool, direct_compute_bool, 0, 0,
                  0);
}
