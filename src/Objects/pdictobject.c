#include "pdictobject.h"


#define DICT_ma_used   FMUT(DEF_FIELD(PyDictObject, int, ma_used, OB_type))
#define iDICT_MA_USED  FIELD_INDEX(DICT_ma_used)

DEFINEFN
vinfo_t* PsycoDict_New(CompilerState* state)
{
	/* XXX no virtual dicts yet */
	vinfo_t* v = psyco_generic_call(state, PyDict_New,
					CfCommonNewRefPyObject, "");
	if (v == NULL)
		return NULL;

	/* the result is a dict */
	Psyco_AssertType(state, v, &PyDict_Type);
	return v;
}

DEFINEFN
vinfo_t* PsycoDict_NewPresized(CompilerState* state, long minused)
{
	if (minused > 5) {
		vinfo_t* v = psyco_generic_call(state, _PyDict_NewPresized,
						CfCommonNewRefPyObject,
						"l", minused);
		if (v == NULL)
			return NULL;
		/* the result is a dict */
		Psyco_AssertType(state, v, &PyDict_Type);
		return v;
	}
	else
		return PsycoDict_New(state);
}

DEFINEFN
vinfo_t* PsycoDict_Copy(CompilerState* state, vinfo_t* orig)
{
	vinfo_t* v = psyco_generic_call(state, PyDict_Copy,
					CfCommonNewRefPyObject,
					"v", orig);
	if (v == NULL)
		return NULL;

	/* the result is a dict */
	Psyco_AssertType(state, v, &PyDict_Type);
	return v;
}

DEFINEFN
bool PsycoDict_SetItem(CompilerState* state, vinfo_t* vdict,
		       vinfo_t* key, vinfo_t* vvalue)
{
	return psyco_generic_call(state, PyDict_SetItem,
				  CfCommonIntZeroOk,
				  "vvv", vdict, key, vvalue) != NULL;
}

DEFINEFN
bool PsycoDict_SetItemC(CompilerState* state, vinfo_t* vdict,
			PyObject* key, vinfo_t* vvalue)
{
	return psyco_generic_call(state, PyDict_SetItem,
				  CfCommonIntZeroOk,
				  "vlv", vdict, (long) key, vvalue) != NULL;
}

/* 'pairs' is a key, its value, the next key, its value... */
DEFINEFN
vinfo_t* PsycoDict_FromPairs(CompilerState* state, int count, vinfo_t** pairs)
{
	int i;
	vinfo_t* dict = PsycoDict_NewPresized(state, count);
	if (dict == NULL)
		return NULL;

	for (i = 0; i < count; i++) {
		vinfo_t* key = pairs[2 * i];
		vinfo_t* value = pairs[2 * i + 1];
		if (!PsycoDict_SetItem(state, dict, key, value)) {
			vinfo_decref(dict, state);
			return NULL;
		}
	}
	return dict;
}

static vinfo_t* psyco_dict_length(CompilerState* state, vinfo_t* vi)
{
	return psyco_get_field(state, vi, DICT_ma_used);
}


INITIALIZATIONFN
void psy_dictobject_init(void)
{
	PyMappingMethods *m = PyDict_Type.tp_as_mapping;
	Psyco_DefineMeta(m->mp_length, psyco_dict_length);
}
