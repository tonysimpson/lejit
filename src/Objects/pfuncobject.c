#include "pfuncobject.h"
#include "../psyfunc.h"
#include "pclassobject.h"

/***************************************************************/
/***   Virtual functions                                     ***/

static VirtualSource psyco_computed_function;

static bool
compute_function(CompilerState *state, Value *v)
{
    Value *newobj;
    Value *code;
    Value *globals;
    Value *qualname;
    Value *other;

    code = Value_GetItem(v, iFUNC_CODE);
    if (code == NULL) {
        return false;
    }

    globals = Value_GetItem(v, iFUNC_GLOBALS);
    if (globals == NULL) {
        return false;
    }

    qualname = Value_GetItem(v, iFUNC_QUALNAME);
    if (qualname == NULL) {
        return false;
    }

    newobj = psyco_generic_call(state, PyFunction_NewWithQualName,
                                CfCommonNewRefPyObject, "vvv", code, globals,
                                qualname);
    if (newobj == NULL) {
        return false;
    }

#define SET_FIELD(def)                                                        \
    do {                                                                      \
        other = Value_GetItem(v, FIELD_INDEX(def));                           \
        if (other != NULL && !psyco_known_NULL(other) &&                      \
            !psyco_put_field(state, newobj, FMUT(FPYREF(def)), other)) {      \
            return false;                                                     \
        }                                                                     \
    } while (0)

    SET_FIELD(FUNC_closure);
    SET_FIELD(FUNC_annotations);
    SET_FIELD(FUNC_kwdefaults);
    SET_FIELD(FUNC_defaults);
#undef SET_FIELD

    /* move the resulting non-virtual Python object back into 'v' */
    Value_Move(state, v, newobj);
    return true;
}

Value *
PsycoFunction_NewWithQualName(CompilerState *state, Value *codeobj,
                              Value *globals, Value *qualname)
{
    Value *r = Value_New(VirtualTime_New(&psyco_computed_function));
    r->array = ValueArray_New(FUNC_TOTAL);
    r->array->items[iOB_TYPE] =
        Value_New(CompileTime_New((long)(&PyFunction_Type)));

    Value_Incref(codeobj);
    r->array->items[iFUNC_CODE] = codeobj;

    Value_Incref(globals);
    r->array->items[iFUNC_GLOBALS] = globals;

    Value_Incref(qualname);
    r->array->items[iFUNC_QUALNAME] = qualname;

    r->array->items[iFUNC_CLOSURE] = Value_Zero();
    r->array->items[iFUNC_ANNOTATIONS] = Value_Zero();
    r->array->items[iFUNC_KWDEFAULTS] = Value_Zero();
    r->array->items[iFUNC_DEFAULTS] = Value_Zero();
    return r;
}

/***************************************************************/
/*** function objects meta-implementation                    ***/

Value *
pfunction_simple_call(CompilerState *state, PyObject *f, Value *arg,
                      bool allow_inline)
{
    PyObject *glob;
    PyObject *defl;
    PyCodeObject *co;
    Value *fglobals;
    Value *fdefaults;
    Value *result;
    int saved_inlining;

    /* XXX we capture the code object, so this breaks if someone
       changes the .func_code attribute of the function later */
    co = (PyCodeObject *)PyFunction_GET_CODE(f);
    if (PyCode_GetNumFree(co) > 0) {
        goto fallback;
    }

    glob = PyFunction_GET_GLOBALS(f);
    defl = PyFunction_GET_DEFAULTS(f);
    Py_INCREF(glob);
    fglobals = Value_New(CompileTime_NewSk(sk_new((long)glob, SkFlagPyObj)));
    if (defl == NULL) {
        fdefaults = Value_Zero();
    }
    else {
        Py_INCREF(defl);
        fdefaults =
            Value_New(CompileTime_NewSk(sk_new((long)defl, SkFlagPyObj)));
    }

    saved_inlining = state->frame.is_inlining;
    if (!allow_inline) {
        state->frame.is_inlining = true;
    }
    result = psyco_call_pyfunc(state, co, fglobals, fdefaults, arg,
                               state->frame.auto_recursion);
    state->frame.is_inlining = saved_inlining;
    Value_Decref(fdefaults, state);
    Value_Decref(fglobals, state);
    return result;

fallback:
    return psyco_generic_call(state, PyFunction_Type.tp_call,
                              CfCommonNewRefPyObject, "lvl", (long)f, arg, 0);
}

Value *
pfunction_call(CompilerState *state, Value *func, Value *arg, Value *kw)
{
    if (!psyco_known_NULL(kw)) {
        goto fallback;
    }

    if (!is_virtualtime(func->source)) {
        /* run-time or compile-time values: promote the
           function object as a whole into compile-time */
        PyObject *f;
        switch (psyco_pyobj_atcompiletime_mega(state, func, &f)) {
        case 1: /* promotion ok */
            return pfunction_simple_call(state, f, arg, true);

        case 0:            /* megamorphic site */
            goto fallback; /* XXX could do better */

        default:
            return NULL;
        }
    }
    else { /* virtual-time function objects: read the
          individual components */
        PyCodeObject *co;
        Value *fcode;
        Value *fglobals;
        Value *fdefaults;

        fcode = Value_GetItem(func, iFUNC_CODE);
        if (fcode == NULL) {
            return NULL;
        }
        co = (PyCodeObject *)psyco_pyobj_atcompiletime(state, fcode);
        if (co == NULL) {
            return NULL;
        }

        fglobals = Value_GetItem(func, iFUNC_GLOBALS);
        if (fglobals == NULL) {
            return NULL;
        }

        fdefaults = Value_GetItem(func, iFUNC_DEFAULTS);
        if (fdefaults == NULL) {
            return NULL;
        }

        return psyco_call_pyfunc(state, co, fglobals, fdefaults, arg,
                                 state->frame.auto_recursion);
    }

fallback:

    return psyco_generic_call(state, PyFunction_Type.tp_call,
                              CfCommonNewRefPyObject, "vvv", func, arg, kw);
}

static Value *
pfunc_descr_get(CompilerState *state, PyObject *func, Value *obj,
                PyObject *type)
{
    /* see comments of pmember_get() in pdescrobject.c. */

    /* XXX obj is never Py_None here in the current implementation,
       but could be if called by other routines than
       PsycoObject_GenericGetAttr(). */
    return PsycoMethod_New(func, obj);
}

void
psy_funcobject_init(void)
{
    Psyco_DefineMeta(PyFunction_Type.tp_call, pfunction_call);
    Psyco_DefineMeta(PyFunction_Type.tp_descr_get, pfunc_descr_get);

    /* function object are mutable;
       they must be forced out of virtual-time across function calls */
    INIT_SVIRTUAL_NOCALL(psyco_computed_function, compute_function, 1);
}
