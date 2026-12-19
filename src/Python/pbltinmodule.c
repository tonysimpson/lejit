#include "pbltinmodule.h"
#include "../Objects/plistobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/ptupleobject.h"

static PyCFunction cimpl_id;
static PyCFunction cimpl_len;
static PyCFunction cimpl_abs;
static PyCFunction cimpl_apply;
static PyCFunction cimpl_divmod;

static vinfo_t *pbuiltin_id(PsycoObject *po, vinfo_t *vself, vinfo_t *vobj) {
  return psyco_generic_call(po, PyLong_FromVoidPtr, CfCommonNewRefPyObject, "v",
                            vobj);
}

static vinfo_t *pbuiltin_len(PsycoObject *po, vinfo_t *vself, vinfo_t *vobj) {
  vinfo_t *result;
  result = PsycoObject_Size(po, vobj);
  if (result != NULL)
    result = PsycoLong_FROM_LONG(po, result);
  return result;
}

static vinfo_t *pbuiltin_abs(PsycoObject *po, vinfo_t *vself, vinfo_t *vobj) {
  return PsycoNumber_Absolute(po, vobj);
}

static vinfo_t *pbuiltin_apply(PsycoObject *po, vinfo_t *vself,
                               vinfo_t *vargs) {
  vinfo_t *alist = NULL;
  vinfo_t *kwdict = NULL;
  vinfo_t *retval;
  int tuplesize = PsycoTuple_Load(vargs); /* -1 if unknown */
  PyTypeObject *argt;
  vinfo_t *t = NULL;

  switch (tuplesize) {
  case 3:
    kwdict = PsycoTuple_GET_ITEM(vargs, 2);
    if (Psyco_VerifyType(po, kwdict, &PyDict_Type) != true) {
      /* 'kwdict' is not a dictionary */
      break;
    }
    /* fall through */
  case 2:
    alist = PsycoTuple_GET_ITEM(vargs, 1);
    argt = Psyco_NeedType(po, alist);
    if (argt == NULL)
      return NULL;
    if (!PyType_TypeCheck(argt, &PyTuple_Type)) {
      /* 'alist' is not a tuple */
      if (!PsycoSequence_Check(argt))
        break; /* give up */
      t = PsycoSequence_Tuple(po, alist);
      if (t == NULL)
        break; /* give up */
      alist = t;
    }
    /* fall through */
  case 1:
    retval = PsycoEval_CallObjectWithKeywords(po, PsycoTuple_GET_ITEM(vargs, 0),
                                              alist, kwdict);
    vinfo_xdecref(t, po);
    return retval;
  }

  if (PycException_Occurred(po))
    return NULL;
  return psyco_generic_call(po, cimpl_apply, CfCommonNewRefPyObject, "lv", NULL,
                            vargs);
}

static vinfo_t *pbuiltin_divmod(PsycoObject *po, vinfo_t *vself,
                                vinfo_t *vargs) {
  int tuplesize = PsycoTuple_Load(vargs); /* -1 if unknown */

  if (tuplesize == 2) {
    return PsycoNumber_Divmod(po, PsycoTuple_GET_ITEM(vargs, 0),
                              PsycoTuple_GET_ITEM(vargs, 1));
  }
  return psyco_generic_call(po, cimpl_divmod, CfCommonNewRefPyObject, "lv",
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
  DEFMETA(apply, METH_VARARGS);
  DEFMETA(divmod, METH_VARARGS);
#undef DEFMETA
  Py_XDECREF(md);
}
