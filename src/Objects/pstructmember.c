#include "pstructmember.h"
#include "../pycodegen.h"
#include "pfloatobject.h"
#include "plongobject.h"

DEFINEFN
vinfo_t *PsycoMember_GetOne(CompilerState *state, vinfo_t *addr, PyMemberDef *l) {
  condition_code_t cc;
  vinfo_t *v;
  vinfo_t *w;
  defield_t rdf;
  if (l->flags & READ_RESTRICTED)
    goto fallback;

  /* XXX add (some of) the missing types */
  switch (l->type) {
  case T_BYTE: /* read a byte, extend it signed */
    rdf = FMUT(DEF_ARRAY(signed char, 0));
    break;
  case T_UBYTE: /* read a byte, extend it unsigned */
    rdf = FMUT(UNSIGNED_ARRAY(unsigned char, 0));
    break;
  case T_SHORT: /* read a short, extend it signed */
    rdf = FMUT(DEF_ARRAY(signed short, 0));
    break;
  case T_USHORT: /* read a short, extend it unsigned */
    rdf = FMUT(UNSIGNED_ARRAY(unsigned short, 0));
    break;
  case T_INT:
  case T_UINT:
  case T_LONG:
  case T_ULONG: /* read a long */
    /* XXX assumes sizeof(int) == sizeof(long) */
    rdf = FMUT(DEF_ARRAY(long, 0));
    break;
  case T_FLOAT: /* read a long, turn it into a float */
    rdf = FMUT(DEF_ARRAY(float, 0));
    w = psyco_get_field_offset(state, addr, rdf, l->offset);
    if (w == NULL)
      return NULL;
    v = PsycoFloat_FromFloat(state, w);
    vinfo_decref(w, state);
    return v;
  case T_DOUBLE: /* read two longs, turn them into a double */
    rdf = FMUT(DEF_ARRAY(double, 0));
    w = psyco_get_field_offset(state, addr, rdf, l->offset);
    if (w == NULL)
      return NULL;
    v = PsycoFloat_FROM_DOUBLE(w);
    return v;
  case T_STRING: /* read a char*, turn it into a string */
    rdf = FMUT(DEF_ARRAY(char *, 0));
    w = psyco_get_field_offset(state, addr, rdf, l->offset);
    if (w == NULL)
      return NULL;
    cc = integer_non_null(state, w);
    if (cc == CC_ERROR) {
      vinfo_decref(w, state);
      return NULL;
    }

    if (runtime_condition_t(state, cc)) {
      /* the char* is not NULL */
      v = psyco_generic_call(state, PyUnicode_FromString, CfCommonNewRefPyObject,
                             "v", w);
      if (v != NULL)
        Psyco_AssertType(state, v, &PyUnicode_Type);
    } else {
      v = psyco_vi_None();
    }
    vinfo_decref(w, state);
    return v;
  case T_STRING_INPLACE: /* read an array of characters from the struct */
    w = integer_add_i(state, addr, l->offset, false);
    if (w == NULL)
      return NULL;
    v = psyco_generic_call(state, PyBytes_FromString, CfCommonNewRefPyObject, "v",
                           w);
    if (v != NULL)
      Psyco_AssertType(state, v, &PyBytes_Type);
    vinfo_decref(w, state);
    return v;
  case T_OBJECT: /* read a long, turn it into a PyObject with reference */
    rdf = FMUT(DEF_ARRAY(PyObject *, 0));
    v = psyco_get_field_offset(state, addr, rdf, l->offset);
    if (v == NULL)
      return NULL;
    cc = integer_non_null(state, v);
    if (cc == CC_ERROR) {
      vinfo_decref(v, state);
      return NULL;
    }

    if (runtime_condition_t(state, cc)) {
      /* 'v' contains a non-NULL value */
      need_reference(state, v);
    } else {
      /* 'v' contains NULL */
      vinfo_decref(v, state);
      v = psyco_vi_None();
    }
    return v;
  case T_OBJECT_EX: /* same as T_OBJECT, exception if NULL */
    rdf = FMUT(DEF_ARRAY(PyObject *, 0));
    v = psyco_get_field_offset(state, addr, rdf, l->offset);
    if (v == NULL)
      return NULL;
    cc = integer_non_null(state, v);
    if (cc == CC_ERROR) {
      vinfo_decref(v, state);
      return NULL;
    }

    if (runtime_condition_t(state, cc)) {
      /* 'v' contains a non-NULL value */
      need_reference(state, v);
    } else {
      /* 'v' contains NULL */
      vinfo_decref(v, state);
      PycException_SetString(state, PyExc_AttributeError, l->name);
      return NULL;
    }
    return v;
  default:
    goto fallback;
  }

  /* for integer fields of any size */
  v = psyco_get_field_offset(state, addr, rdf, l->offset);
  if (v != NULL) {
    if (l->type == T_UINT || l->type == T_ULONG) {
      vinfo_t *result = PsycoLong_FromUnsignedLong(state, v);
      vinfo_decref(v, state);
      v = result;
    } else {
      v = PsycoLong_FROM_LONG(state, v);
    }
  }
  return v;

fallback:
  /* call the Python implementation for cases we cannot handle directy */
  return psyco_generic_call(state, PyMember_GetOne, CfCommonNewRefPyObject, "vl",
                            addr, l);
}
