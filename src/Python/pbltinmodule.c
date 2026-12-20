#include "pbltinmodule.h"
#include "../Objects/plistobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/ptupleobject.h"

static PyCFunction cimpl_id;
static PyCFunction cimpl_len;
static PyCFunction cimpl_abs;
static PyCFunction cimpl_divmod;

static vinfo_t *pbuiltin_id(CompilerState *state, vinfo_t *vself, vinfo_t *vobj) {
  return psyco_generic_call(state, PyLong_FromVoidPtr, CfCommonNewRefPyObject, "v",
                            vobj);
}

static vinfo_t *pbuiltin_len(CompilerState *state, vinfo_t *vself, vinfo_t *vobj) {
  vinfo_t *result;
  result = PsycoObject_Size(state, vobj);
  if (result != NULL)
    result = PsycoLong_FROM_LONG(state, result);
  return result;
}

static vinfo_t *pbuiltin_abs(CompilerState *state, vinfo_t *vself, vinfo_t *vobj) {
  return PsycoNumber_Absolute(state, vobj);
}

static vinfo_t *pbuiltin_divmod(CompilerState *state, vinfo_t *vself,
                                vinfo_t *vargs) {
  int tuplesize = PsycoTuple_Load(vargs); /* -1 if unknown */

  if (tuplesize == 2) {
    return PsycoNumber_Divmod(state, PsycoTuple_GET_ITEM(vargs, 0),
                              PsycoTuple_GET_ITEM(vargs, 1));
  }
  return psyco_generic_call(state, cimpl_divmod, CfCommonNewRefPyObject, "lv",
                            NULL, vargs);
}

/***************************************************************/

INITIALIZATIONFN
void psyco_bltinmodule_init(void) {
  PyObject *md = Psyco_DefineMetaModule("__builtin__");

#define DEFMETA(name, flags)                                                   \
  cimpl_##name = Psyco_DefineModuleFn(md, #name, flags, &pbuiltin_##name)
  DEFMETA(id, METH_O);
  DEFMETA(len, METH_O);
  DEFMETA(abs, METH_O);
  DEFMETA(divmod, METH_VARARGS);
#undef DEFMETA
  Py_XDECREF(md);
}
