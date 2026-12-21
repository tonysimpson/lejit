#include "pbltinmodule.h"
#include "../Objects/plistobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/ptupleobject.h"

static Value *
pbuiltin_id(CompilerState *state, Value *vself, Value *vobj)
{
    return psyco_generic_call(state, PyLong_FromVoidPtr,
                              CfCommonNewRefPyObject, "v", vobj);
}

static Value *
pbuiltin_len(CompilerState *state, Value *vself, Value *vobj)
{
    Value *result;
    result = PsycoObject_Size(state, vobj);
    if (result != NULL) {
        result = PsycoLong_FROM_LONG(state, result);
    }
    return result;
}

static Value *
pbuiltin_abs(CompilerState *state, Value *vself, Value *vobj)
{
    return PsycoNumber_Absolute(state, vobj);
}

static Value *
pbuiltin_divmod(CompilerState *state, Value *vself, Value **args, int count)
{
    if (count != 2) {
        return NULL; /* the call as any other, which raises */
    }
    return PsycoNumber_Divmod(state, args[0], args[1]);
}

static Value *
pbuiltin_iter(CompilerState *state, Value *vself, Value **args, int count)
{
    if (count != 1) {
        return NULL; /* iter(callable, sentinel) as any other call */
    }
    return PsycoObject_GetIter(state, args[0]);
}

/* next(iterator) and next(iterator, default), as builtin_next */
static Value *
pbuiltin_next(CompilerState *state, Value *vself, Value **args, int count)
{
    PyTypeObject *type;
    Value *item;
    Value *matches;
    if (count != 1 && count != 2) {
        return NULL; /* the call as any other, which raises */
    }
    type = Psyco_NeedType(state, args[0]);
    if (type == NULL) {
        return NULL;
    }
    if (Psyco_TypeCanChange(type) || type->tp_iternext == NULL) {
        return NULL; /* the call as any other: not an iterator raises */
    }
    item = PsycoIter_Next(state, args[0]);
    if (item != NULL || count == 1) {
        /* the end raises StopIteration, made where it is caught or leaves */
        return item;
    }
    /* the end gives the default (runtime_NON_NULL_t takes 'matches') */
    matches = PsycoErr_ExceptionMatches(state, PyExc_StopIteration);
    if (runtime_NON_NULL_t(state, matches) == true) {
        Exception_Clear(state);
        Value_Incref(args[1]);
        item = args[1];
    }
    return item;
}

/***************************************************************/

void
psyco_bltinmodule_init(void)
{
    PyObject *md = Psyco_DefineMetaModule("builtins");

#define DEFMETA(name, flags)                                                  \
    Psyco_DefineModuleFn(md, #name, flags, &pbuiltin_##name)
    DEFMETA(id, METH_O);
    DEFMETA(len, METH_O);
    DEFMETA(abs, METH_O);
    DEFMETA(divmod, METH_FASTCALL);
    DEFMETA(iter, METH_FASTCALL);
    DEFMETA(next, METH_FASTCALL);
#undef DEFMETA
    Py_XDECREF(md);
}
