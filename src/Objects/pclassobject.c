#include "pclassobject.h"
#include "ptupleobject.h"

Value *
PsycoMethod_New(PyObject *func, Value *self)
{
    Value *result = Value_New(VirtualTime_New(&psyco_computed_method));

    result->array = ValueArray_New(METHOD_TOTAL);
    result->array->items[iOB_TYPE] =
        Value_New(CompileTime_New((long)(&PyMethod_Type)));

    Py_INCREF(func);
    result->array->items[iMETHOD_IM_FUNC] =
        Value_New(CompileTime_NewSk(sk_new((long)func, SkFlagPyObj)));

    Value_Incref(self);
    result->array->items[iMETHOD_IM_SELF] = self;

    return result;
}

static bool
compute_method(CompilerState *state, Value *methobj)
{
    Value *newobj;
    Value *im_func;
    Value *im_self;

    /* get the fields from the Python object 'methobj' */
    im_func = Value_GetItem(methobj, iMETHOD_IM_FUNC);
    if (im_func == NULL) {
        return false;
    }
    im_self = Value_GetItem(methobj, iMETHOD_IM_SELF);
    if (im_self == NULL) {
        return false;
    }

    /* call PyMethod_New() */
    newobj = psyco_generic_call(state, PyMethod_New,
                                CfPure | CfCommonNewRefPyObject, "vv", im_func,
                                im_self);
    if (newobj == NULL) {
        return false;
    }

    /* move the resulting non-virtual Python object back into 'methobj' */
    Value_Move(state, methobj, newobj);
    return true;
}

static PyObject *
direct_compute_method(Value *methobj, char *data)
{
    PyObject *im_func;
    PyObject *im_self;
    PyObject *result = NULL;

    im_func = direct_xobj_value(Value_GetItem(methobj, iMETHOD_IM_FUNC), data);
    im_self = direct_xobj_value(Value_GetItem(methobj, iMETHOD_IM_SELF), data);

    if (!PyErr_Occurred() && im_func != NULL) {
        result = PyMethod_New(im_func, im_self);
    }

    Py_XDECREF(im_self);
    Py_XDECREF(im_func);
    return result;
}

VirtualSource psyco_computed_method;

/***************************************************************/
/*** instance method objects meta-implementation             ***/

Value *
pinstancemethod_call(CompilerState *state, Value *methobj, Value *arg,
                     Value *kw)
{
    Value *im_func;
    Value *im_self;
    Value *result;
    Condition condition;

    /* get the 'im_self' field from the Python object 'methobj' */
    im_self = psyco_get_const(state, methobj, METHOD_im_self);
    if (im_self == NULL) {
        return NULL;
    }

    condition = object_non_null(state, im_self);
    if (condition == CC_ERROR) { /* error or more likely promotion */
        return NULL;
    }

    if (!runtime_condition_t(state, condition)) {
        /* Unbound methods, XXX implement me */
        goto fallback;
    }
    else {
        int i, argcount;
        Value *newarg;
        if (PycException_Occurred(state)) {
            return NULL;
        }

        argcount = PsycoTuple_Load(arg);
        if (argcount < 0) {
            goto fallback;
        }

        newarg = PsycoTuple_New(argcount + 1, NULL);
        Value_Incref(im_self);
        PsycoTuple_GET_ITEM(newarg, 0) = im_self;
        for (i = 0; i < argcount; i++) {
            Value *v = PsycoTuple_GET_ITEM(arg, i);
            Value_Incref(v);
            PsycoTuple_GET_ITEM(newarg, i + 1) = v;
        }
        arg = newarg;
    }

    im_func = psyco_get_const(state, methobj, METHOD_im_func);
    if (im_func == NULL) {
        result = NULL;
    }
    else {
        result = PsycoObject_Call(state, im_func, arg, kw);
    }
    Value_Decref(arg, state);
    return result;

fallback:
    return psyco_generic_call(state, PyMethod_Type.tp_call,
                              CfCommonNewRefPyObject, "vvv", methobj, arg, kw);
}

void
psy_classobject_init(void)
{
    Psyco_DefineMeta(PyMethod_Type.tp_call, pinstancemethod_call);

    INIT_SVIRTUAL(psyco_computed_method, compute_method, direct_compute_method,
                  (1 << iMETHOD_IM_FUNC) | (1 << iMETHOD_IM_SELF), 0, 0);
}
