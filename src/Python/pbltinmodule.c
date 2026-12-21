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
#undef DEFMETA
    Py_XDECREF(md);
}
