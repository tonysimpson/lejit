#include "pdictobject.h"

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

void
psy_dictobject_init(void)
{
    PyMappingMethods *m = PyDict_Type.tp_as_mapping;
    Psyco_DefineMeta(m->mp_length, psyco_dict_length);
}
