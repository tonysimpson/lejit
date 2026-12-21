#include "pdictobject.h"
#include "../Python/pycompiler.h"
#include "ptupleobject.h"
#include <ipyencoding.h>

#define DICT_ma_used FMUT(DEF_FIELD(PyDictObject, int, ma_used, OB_type))
#define iDICT_MA_USED FIELD_INDEX(DICT_ma_used)

Value *
PsycoDict_New(CompilerState *state)
{
    /* XXX no virtual dicts yet */
    Value *v =
        psyco_generic_call(state, PyDict_New, CfCommonNewRefPyObject, "");
    if (v == NULL) {
        return NULL;
    }

    /* the result is a dict */
    Psyco_AssertType(state, v, &PyDict_Type);
    return v;
}

Value *
PsycoDict_NewPresized(CompilerState *state, long minused)
{
    if (minused > 5) {
        Value *v = psyco_generic_call(state, _PyDict_NewPresized,
                                      CfCommonNewRefPyObject, "l", minused);
        if (v == NULL) {
            return NULL;
        }
        /* the result is a dict */
        Psyco_AssertType(state, v, &PyDict_Type);
        return v;
    }
    else {
        return PsycoDict_New(state);
    }
}

Value *
PsycoDict_Copy(CompilerState *state, Value *orig)
{
    Value *v = psyco_generic_call(state, PyDict_Copy, CfCommonNewRefPyObject,
                                  "v", orig);
    if (v == NULL) {
        return NULL;
    }

    /* the result is a dict */
    Psyco_AssertType(state, v, &PyDict_Type);
    return v;
}

bool
PsycoDict_SetItem(CompilerState *state, Value *vdict, Value *key,
                  Value *vvalue)
{
    return psyco_generic_call(state, PyDict_SetItem, CfCommonIntZeroOk, "vvv",
                              vdict, key, vvalue) != NULL;
}

bool
PsycoDict_SetItemC(CompilerState *state, Value *vdict, PyObject *key,
                   Value *vvalue)
{
    return psyco_generic_call(state, PyDict_SetItem, CfCommonIntZeroOk, "vlv",
                              vdict, (long)key, vvalue) != NULL;
}

/* 'pairs' is a key, its value, the next key, its value... */
Value *
PsycoDict_FromPairs(CompilerState *state, int count, Value **pairs)
{
    int i;
    Value *dict = PsycoDict_NewPresized(state, count);
    if (dict == NULL) {
        return NULL;
    }

    for (i = 0; i < count; i++) {
        Value *key = pairs[2 * i];
        Value *value = pairs[2 * i + 1];
        if (!PsycoDict_SetItem(state, dict, key, value)) {
            Value_Decref(dict, state);
            return NULL;
        }
    }
    return dict;
}

static Value *
psyco_dict_length(CompilerState *state, Value *o)
{
    return psyco_get_field(state, o, DICT_ma_used);
}

/* the value at 'key', or NULL: with no exception if 'key' is missing, else
   with the one comparing the keys raised */
static PyObject *
cimpl_dict_lookup(PyObject *dict, PyObject *key)
{
    PyObject *value;
    PyDict_GetItemRef(dict, key, &value);
    return value;
}

/* d[key]. Only an exact dict is looked up here, as a subclass can have
   __missing__. */
static Value *
psyco_dict_subscript(CompilerState *state, Value *dict, Value *key)
{
    PyTypeObject *type = Psyco_NeedType(state, dict);
    Value *value;
    Condition found;
    if (type == NULL) {
        return NULL;
    }
    if (type != &PyDict_Type) {
        return psyco_generic_call(state,
                                  PyDict_Type.tp_as_mapping->mp_subscript,
                                  CfCommonNewRefPyObject, "vv", dict, key);
    }
    value = psyco_generic_call(state, cimpl_dict_lookup,
                               CfCommonNewRefPyObjectNoError, "vv", dict, key);
    if (value == NULL) {
        return NULL;
    }
    found = integer_non_null(state, value);
    if (found == CC_ERROR) {
        Value_Decref(value, state);
        return NULL;
    }
    if (runtime_condition_t(state, found)) {
        return value;
    }
    value->source = remove_rtref(value->source); /* NULL holds none */
    Value_Decref(value, state);
    if (runtime_condition_f(state, PsycoErr_Occurred(state))) {
        PycException_Raise(state, Value_New(VirtualTime_New(&ERtPython)),
                           NULL);
        return NULL;
    }
    /* KeyError(key), raised at compile time: it is made where it is caught
       or leaves the function. The key goes in a tuple, as
       _PyErr_SetKeyError does, so that a tuple key isn't taken for the
       arguments. */
    PycException_SetValue(state, PyExc_KeyError, PsycoTuple_New(1, &key));
    return NULL;
}

void
psy_dictobject_init(void)
{
    PyMappingMethods *m = PyDict_Type.tp_as_mapping;
    Psyco_DefineMeta(m->mp_length, psyco_dict_length);
    Psyco_DefineMeta(m->mp_subscript, psyco_dict_subscript);
}
