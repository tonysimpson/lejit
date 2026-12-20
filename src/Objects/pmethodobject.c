#include "pmethodobject.h"
#include "ptupleobject.h"

static bool
compute_cfunction(CompilerState *state, Value *methobj)
{
    Value *newobj;
    Value *m_self;
    Value *m_ml;

    /* get the fields from the Python object 'methobj' */
    m_self = Value_GetItem(methobj, iCFUNC_M_SELF);
    if (m_self == NULL) {
        return false;
    }
    m_ml = Value_GetItem(methobj, iCFUNC_M_ML);
    if (m_ml == NULL) {
        return false;
    }

    newobj = psyco_generic_call(state, PyCFunction_NewEx,
                                CfPure | CfCommonNewRefPyObject, "vvl", m_ml,
                                m_self, NULL);
    if (newobj == NULL) {
        return false;
    }

    /* move the resulting non-virtual Python object back into 'methobj' */
    Value_Move(state, methobj, newobj);
    return true;
}

static PyObject *
direct_compute_cfunction(Value *methobj, char *data)
{
    PyObject *m_self;
    long m_ml;
    PyObject *result = NULL;

    m_self = direct_xobj_value(Value_GetItem(methobj, iCFUNC_M_SELF), data);
    m_ml = direct_read_value(Value_GetItem(methobj, iCFUNC_M_ML), data);

    if (!PyErr_Occurred()) {
        result = PyCFunction_New((PyMethodDef *)m_ml, m_self);
    }

    Py_XDECREF(m_self);
    return result;
}

VirtualSource psyco_computed_cfunction;

/***************************************************************/
/*** C method objects meta-implementation                    ***/

Value *
PsycoCFunction_Call(CompilerState *state, Value *func, Value *args,
                    Value *kwargs)
{
    long mllong;
    Value *vml = psyco_get_const(state, func, CFUNC_m_ml);
    if (vml == NULL) {
        return NULL;
    }

    /* promote to compile-time the function if we do not know which one
       it is yet */
    mllong = psyco_atcompiletime(state, vml);
    if (mllong == -1) {
        /* -1 is not a valid pointer */
        extra_assert(PycException_Occurred(state));
        return NULL;
    }
    else {
        PyMethodDef *ml = (PyMethodDef *)CompileTime_Get(vml->source)->value;
        int flags = ml->ml_flags & ~(METH_CLASS | METH_STATIC | METH_COEXIST);
        int tuplesize;

        Value *vself = psyco_get_const(state, func, CFUNC_m_self);
        if (vself == NULL) {
            return NULL;
        }

        if (!psyco_knowntobe(kwargs, (long)NULL)) {
            goto use_proxy;
        }

        switch (flags) {
        case METH_O:
            tuplesize = PsycoTuple_Load(args);
            if (tuplesize != 1) {
                goto use_proxy;
            }
            return Psyco_META2(state, ml->ml_meth, CfCommonNewRefPyObject,
                               "vv", vself, PsycoTuple_GET_ITEM(args, 0));
        case METH_VARARGS:
            return Psyco_META2(state, ml->ml_meth, CfCommonNewRefPyObject,
                               "vv", vself, args);
        case METH_VARARGS | METH_KEYWORDS:
            return Psyco_META3(state, ml->ml_meth, CfCommonNewRefPyObject,
                               "vvv", vself, args, kwargs);
        case METH_NOARGS:
            tuplesize = PsycoTuple_Load(args);
            if (tuplesize != 0) {
                goto use_proxy;
            }
            return Psyco_META2(state, ml->ml_meth, CfCommonNewRefPyObject,
                               "vl", vself, NULL);
        }
    }

    /* default, slow version */
use_proxy:
    return psyco_generic_call(state, PyObject_Call, CfCommonNewRefPyObject,
                              "vvv", func, args, kwargs);
}

void
psy_methodobject_init(void)
{
    Psyco_DefineMeta(PyCFunction_Type.tp_call, PsycoCFunction_Call);
    INIT_SVIRTUAL(psyco_computed_cfunction, compute_cfunction,
                  direct_compute_cfunction, (1 << iCFUNC_M_SELF), 1, 1);
}
