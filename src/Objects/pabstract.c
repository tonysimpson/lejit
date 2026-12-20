#include "pabstract.h"
#include "pclassobject.h"
#include "pfuncobject.h"
#include "piterobject.h"
#include "plongobject.h"
#include "pmethodobject.h"
#include "ptupleobject.h"

/*** This file is translated from the original 'abstract.c', see comments
     in the original file for the general ideas about the algorithms. ***/

#define PsycoIndex_Check(tp)                                                   \
  ((tp)->tp_as_number != NULL && (tp)->tp_as_number->nb_index != NULL)

/* Shorthand to return certain errors */

static vinfo_t *type_error(CompilerState *state, const char *msg) {
  PycException_SetString(state, PyExc_TypeError, msg);
  return NULL;
}

DEFINEFN
vinfo_t *PsycoObject_Call(CompilerState *state, vinfo_t *callable_object,
                          vinfo_t *args,
                          vinfo_t *kw) { /* 'kw' may not be NULL */
  ternaryfunc call;
  PyTypeObject *tp = Psyco_NeedType(state, callable_object);
  if (tp == NULL)
    return NULL;

  if ((call = tp->tp_call) != NULL) {
    return Psyco_META3(state, call, CfCommonNewRefPyObject, "vvv", callable_object,
                       args, kw);
  }
  PycException_SetFormat(state, PyExc_TypeError,
                         "object of type '%.100s' is not callable",
                         tp->tp_name);
  return NULL;
}

DEFINEFN
vinfo_t *PsycoObject_GetItem(CompilerState *state, vinfo_t *o, vinfo_t *key) {
  PyMappingMethods *m;
  PyTypeObject *tp = Psyco_NeedType(state, o);
  if (tp == NULL)
    return NULL;
  if (Psyco_TypeCanChange(tp))
    return psyco_generic_call(state, PyObject_GetItem, CfCommonNewRefPyObject,
                              "vv", o, key);

  m = tp->tp_as_mapping;
  if (m && m->mp_subscript)
    return Psyco_META2(state, m->mp_subscript, CfCommonNewRefPyObject, "vv", o,
                       key);

  if (tp->tp_as_sequence) {
    /* TypeSwitch */
    PyTypeObject *ktp = Psyco_NeedType(state, key);
    if (ktp == NULL)
      return NULL;

    if (PyType_TypeCheck(ktp, &PyLong_Type)) {
      vinfo_t *result;
      vinfo_t *key_value = PsycoLong_AsLong(state, key);
      if (key_value == NULL)
        return NULL;
      result = PsycoSequence_GetItem(state, o, key_value);
      vinfo_decref(key_value, state);
      return result;
    }
  }

  return psyco_generic_call(state, PyObject_GetItem, CfCommonNewRefPyObject, "vv",
                            o, key);
}

DEFINEFN
bool PsycoObject_SetItem(CompilerState *state, vinfo_t *o, vinfo_t *key,
                         vinfo_t *value) {
  PyMappingMethods *m;
  PyTypeObject *tp = Psyco_NeedType(state, o);
  if (tp == NULL)
    return false;
  if (Psyco_TypeCanChange(tp))
    goto generic;

  m = tp->tp_as_mapping;
  if (m && m->mp_ass_subscript) {
    char *vargs = (value != NULL) ? "vvv" : "vvl";
    return Psyco_META3(state, m->mp_ass_subscript, CfCommonIntZeroOk, vargs, o,
                       key, value) != NULL;
  }

  if (tp->tp_as_sequence) {
    /* TypeSwitch */
    PyTypeObject *ktp = Psyco_NeedType(state, key);
    if (ktp == NULL)
      return false;

    if (PyType_TypeCheck(ktp, &PyLong_Type)) {
      bool result;
      vinfo_t *key_value = PsycoLong_AsLong(state, key);
      if (key_value == NULL)
        return false;
      result = PsycoSequence_SetItem(state, o, key_value, value);
      vinfo_decref(key_value, state);
      return result;
    }
  }

generic:
  if (value == NULL)
    return psyco_generic_call(state, PyObject_DelItem, CfCommonIntZeroOk, "vv", o,
                              key) != NULL;
  return psyco_generic_call(state, PyObject_SetItem, CfCommonIntZeroOk, "vvv", o,
                            key, value) != NULL;
}

DEFINEFN
vinfo_t *PsycoObject_Size(CompilerState *state, vinfo_t *vi) {
  PySequenceMethods *m;
  void *f;
  PyTypeObject *tp = Psyco_NeedType(state, vi);
  if (tp == NULL)
    return NULL;

  m = tp->tp_as_sequence;
  if (m && m->sq_length)
    f = m->sq_length;
  else {
    PyMappingMethods *m2 = tp->tp_as_mapping;
    if (m2 && m2->mp_length)
      f = m2->mp_length;
    else
      return type_error(state, "len() of unsized object");
  }

  return Psyco_META1(state, f, CfCommonPySSizeTResult, "v", vi);
}

DEFINEFN
vinfo_t *psyco_generic_immut_ob_size(CompilerState *state, vinfo_t *vi) {
  return psyco_get_field(state, vi, FIX_size);
}

DEFINEFN
vinfo_t *psyco_generic_mut_ob_size(CompilerState *state, vinfo_t *vi) {
  return psyco_get_field(state, vi, VAR_size);
}

DEFINEFN
vinfo_t *PsycoSequence_GetItem(CompilerState *state, vinfo_t *o, vinfo_t *i) {
  PySequenceMethods *m;
  PyTypeObject *tp = Psyco_NeedType(state, o);
  if (tp == NULL)
    return NULL;

  m = tp->tp_as_sequence;
  if (m && m->sq_item) {
    vinfo_t *result;
    vinfo_t *release_me = NULL;
    if (m->sq_length) {
      condition_code_t cc = integer_cmp_i(state, i, 0, Py_LT);
      if (cc == CC_ERROR)
        return NULL;
      if (runtime_condition_f(state, cc)) {
        vinfo_t *l =
            Psyco_META1(state, m->sq_length, CfCommonPySSizeTResult, "v", o);
        if (l == NULL)
          return NULL;
        release_me = i = integer_add(state, i, l, false);
        vinfo_decref(l, state);
        if (i == NULL)
          return NULL;
      } else
        assert_nonneg(i);
    }
    result = Psyco_META2(state, m->sq_item, CfCommonNewRefPyObject, "vv", o, i);
    vinfo_xdecref(release_me, state);
    return result;
  }

  return type_error(state, "unindexable object");
}

DEFINEFN
bool PsycoSequence_SetItem(CompilerState *state, vinfo_t *o, vinfo_t *i,
                           vinfo_t *value) {
  PySequenceMethods *m;
  PyTypeObject *tp = Psyco_NeedType(state, o);
  if (tp == NULL)
    return false;

  m = tp->tp_as_sequence;
  if (m && m->sq_ass_item) {
    bool result;
    char *vargs;
    vinfo_t *release_me = NULL;
    if (m->sq_length) {
      condition_code_t cc = integer_cmp_i(state, i, 0, Py_LT);
      if (cc == CC_ERROR)
        return false;
      if (runtime_condition_f(state, cc)) {
        vinfo_t *l =
            Psyco_META1(state, m->sq_length, CfCommonPySSizeTResult, "v", o);
        if (l == NULL)
          return false;
        release_me = i = integer_add(state, i, l, false);
        vinfo_decref(l, state);
        if (i == NULL)
          return false;
      } else
        assert_nonneg(i);
    }
    vargs = (value != NULL) ? "vvv" : "vvl";
    result = Psyco_META3(state, m->sq_ass_item, CfCommonIntZeroOk, vargs, o, i,
                         value) != NULL;
    vinfo_xdecref(release_me, state);
    return result;
  }

  type_error(state, (value != NULL) ? "object doesn't support item assignment"
                                 : "object doesn't support item deletion");
  return false;
}

DEFINEFN
vinfo_t *PsycoSequence_Contains(CompilerState *state, vinfo_t *seq, vinfo_t *ob) {
  PySequenceMethods *sqm;
  PyTypeObject *tp = Psyco_NeedType(state, seq);
  if (tp == NULL)
    return NULL;

  sqm = tp->tp_as_sequence;
  if (!Psyco_TypeCanChange(tp) && sqm != NULL && sqm->sq_contains != NULL)
    return Psyco_META2(state, sqm->sq_contains, CfCommonIntBoolOrError, "vv", seq,
                       ob);

  /* XXX implement me */
  return psyco_generic_call(state, PySequence_Contains, CfCommonIntBoolOrError,
                            "vv", seq, ob);
}

DEFINEFN
vinfo_t *PsycoSequence_Tuple(CompilerState *state, vinfo_t *seq) {
  /* XXX implement me */
  vinfo_t *v = psyco_generic_call(state, PySequence_Tuple, CfCommonNewRefPyObject,
                                  "v", seq);
  if (v == NULL)
    return NULL;

  /* the result is a tuple */
  Psyco_AssertType(state, v, &PyTuple_Type);
  return v;
}

#define NB_SLOT(x) offsetof(PyNumberMethods, x)
#define NB_UNARYOP(nb_methods, slot) ((unaryfunc *)(&((char *)nb_methods)[slot]))
#define NB_BINOP(nb_methods, slot) ((binaryfunc *)(&((char *)nb_methods)[slot]))
#define NB_TERNOP(nb_methods, slot)                                            \
  ((ternaryfunc *)(&((char *)nb_methods)[slot]))

/* In the functions below, 'python_op' is Python's own function for the
   operation. We call it if a class could be given new methods later. */

static vinfo_t *unary_op(CompilerState *state, vinfo_t *vi, const int op_slot,
                         unaryfunc python_op) {
  PyTypeObject *tp = Psyco_NeedType(state, vi);
  if (tp == NULL)
    return NULL;

  if (!Psyco_TypeCanChange(tp) && tp->tp_as_number != NULL) {
    unaryfunc slot = *NB_UNARYOP(tp->tp_as_number, op_slot);
    if (slot != NULL)
      return Psyco_META1(state, slot, CfCommonNewRefPyObject, "v", vi);
  }
  return psyco_generic_call(state, python_op, CfCommonNewRefPyObject, "v", vi);
}

#define UNARY_FUNC(name, op)                                                   \
  DEFINEFN vinfo_t *PsycoNumber_##name(CompilerState *state, vinfo_t *vi) {         \
    return unary_op(state, vi, NB_SLOT(op), PyNumber_##name);                     \
  }

UNARY_FUNC(Positive, nb_positive)
UNARY_FUNC(Negative, nb_negative)
UNARY_FUNC(Invert, nb_invert)
UNARY_FUNC(Absolute, nb_absolute)

static vinfo_t *binary_op1(CompilerState *state, vinfo_t *v, vinfo_t *w,
                           const int op_slot, binaryfunc python_op) {
  vinfo_t *x;
  binaryfunc slotv = NULL;
  binaryfunc slotw = NULL;

  PyTypeObject *vtp;
  PyTypeObject *wtp;
  vtp = Psyco_NeedType(state, v);
  if (vtp == NULL)
    return NULL;
  wtp = Psyco_NeedType(state, w);
  if (wtp == NULL)
    return NULL;
  if (Psyco_TypeCanChange(vtp) || Psyco_TypeCanChange(wtp))
    return psyco_generic_call(state, python_op, CfCommonNewRefPyObject, "vv", v,
                              w);

  if (vtp->tp_as_number != NULL)
    slotv = *NB_BINOP(vtp->tp_as_number, op_slot);
  if (wtp != vtp && wtp->tp_as_number != NULL) {
    slotw = *NB_BINOP(wtp->tp_as_number, op_slot);
    if (slotw == slotv)
      slotw = NULL;
  }
  if (slotv) {
    if (slotw && PyType_IsSubtype(wtp, vtp)) {
      x = Psyco_META2(state, slotw, CfCommonCheckNotImplemented, "vv", v, w);
      if (IS_IMPLEMENTED(x))
        return x;          /* may be NULL */
      vinfo_decref(x, state); /* can't do it */
      slotw = NULL;
    }
    x = Psyco_META2(state, slotv, CfCommonCheckNotImplemented, "vv", v, w);
    if (IS_IMPLEMENTED(x))
      return x;
    vinfo_decref(x, state); /* can't do it */
  }
  if (slotw) {
    x = Psyco_META2(state, slotw, CfCommonCheckNotImplemented, "vv", v, w);
    if (IS_IMPLEMENTED(x))
      return x;
    vinfo_decref(x, state); /* can't do it */
  }
  return psyco_vi_NotImplemented();
}

static vinfo_t *binop_type_error(CompilerState *state, vinfo_t *v, vinfo_t *w,
                                 const char *op_name) {
  PycException_SetFormat(
      state, PyExc_TypeError, "unsupported operand type(s) for %s: '%s' and '%s'",
      op_name, Psyco_FastType(v)->tp_name, Psyco_FastType(w)->tp_name);
  return NULL;
}

static vinfo_t *binary_op(CompilerState *state, vinfo_t *v, vinfo_t *w,
                          const int op_slot, binaryfunc python_op,
                          const char *op_name) {
  vinfo_t *result = binary_op1(state, v, w, op_slot, python_op);
  if (!IS_IMPLEMENTED(result)) {
    vinfo_decref(result, state);
    return binop_type_error(state, v, w, op_name);
  }
  return result;
}

#define BINARY_FUNC(name, op, op_name)                                         \
  DEFINEFN vinfo_t *PsycoNumber_##name(CompilerState *state, vinfo_t *v,            \
                                       vinfo_t *w) {                           \
    return binary_op(state, v, w, NB_SLOT(op), PyNumber_##name, op_name);         \
  }

BINARY_FUNC(Or, nb_or, "|")
BINARY_FUNC(Xor, nb_xor, "^")
BINARY_FUNC(And, nb_and, "&")
BINARY_FUNC(Lshift, nb_lshift, "<<")
BINARY_FUNC(Rshift, nb_rshift, ">>")
BINARY_FUNC(Subtract, nb_subtract, "-")
BINARY_FUNC(Divmod, nb_divmod, "divmod()")

/* XXX tp_flags test -- not done in Python either, check future releases */
BINARY_FUNC(FloorDivide, nb_floor_divide, "//")
BINARY_FUNC(TrueDivide, nb_true_divide, "/")
BINARY_FUNC(Remainder, nb_remainder, "%")

DEFINEFN
vinfo_t *PsycoNumber_Add(CompilerState *state, vinfo_t *v, vinfo_t *w) {
  vinfo_t *result = binary_op1(state, v, w, NB_SLOT(nb_add), PyNumber_Add);
  if (!IS_IMPLEMENTED(result)) {
    PySequenceMethods *m;
    vinfo_decref(result, state);
    m = Psyco_FastType(v)->tp_as_sequence;
    if (m && m->sq_concat) {
      result =
          Psyco_META2(state, m->sq_concat, CfCommonNewRefPyObject, "vv", v, w);
    } else {
      return binop_type_error(state, v, w, "+");
    }
  }
  return result;
}

static vinfo_t *psequence_repeat(CompilerState *state, void *repeatfunc,
                                 vinfo_t *vseq, vinfo_t *vn) {
  PyTypeObject *tp = Psyco_FastType(vn);
  vinfo_t *vcount;
  vinfo_t *result;

  if (PyType_TypeCheck(tp, &PyLong_Type)) {
    vcount = PsycoLong_AsLong(state, vn);
  } else if (PsycoIndex_Check(tp)) {
    vcount = psyco_generic_call(state, PyNumber_AsSsize_t, CfCommonPySSizeTResult,
                                "vl", vn, (long)PyExc_OverflowError);
  } else {
    return type_error(state, "can't multiply sequence to non-int");
  }
  if (vcount == NULL)
    return NULL;

  result =
      Psyco_META2(state, repeatfunc, CfCommonNewRefPyObject, "vv", vseq, vcount);
  vinfo_decref(vcount, state);
  return result;
}

DEFINEFN
vinfo_t *PsycoNumber_Multiply(CompilerState *state, vinfo_t *v, vinfo_t *w) {
  vinfo_t *result =
      binary_op1(state, v, w, NB_SLOT(nb_multiply), PyNumber_Multiply);
  if (!IS_IMPLEMENTED(result)) {
    PySequenceMethods *mv = Psyco_FastType(v)->tp_as_sequence;
    PySequenceMethods *mw = Psyco_FastType(w)->tp_as_sequence;
    vinfo_decref(result, state);
    if (mv && mv->sq_repeat) {
      return psequence_repeat(state, mv->sq_repeat, v, w);
    } else if (mw && mw->sq_repeat) {
      return psequence_repeat(state, mw->sq_repeat, w, v);
    }
    result = binop_type_error(state, v, w, "*");
  }
  return result;
}

DEFINEFN
vinfo_t *PsycoNumber_Power(CompilerState *state, vinfo_t *v1, vinfo_t *v2,
                           vinfo_t *v3) {
  /* limited support -- the goal is only to support
     (long or float) ** (long or float) */
  vinfo_t *x;
  PyTypeObject *vtp;
  PyTypeObject *wtp;
  ternaryfunc f = NULL;
  vtp = Psyco_NeedType(state, v1);
  if (vtp == NULL)
    return NULL;
  if (vtp != &PyLong_Type && vtp != &PyFloat_Type)
    goto fallback;
  wtp = Psyco_NeedType(state, v2);
  if (wtp == NULL)
    return NULL;
  if (wtp != &PyLong_Type && wtp != &PyFloat_Type)
    goto fallback;
  if (vtp == &PyFloat_Type || wtp == &PyFloat_Type)
    f = PyFloat_Type.tp_as_number->nb_power;
  else if (vtp == &PyLong_Type || wtp == &PyLong_Type)
    f = PyLong_Type.tp_as_number->nb_power;
  if (f == NULL) {
    goto fallback;
  }
  x = Psyco_META3(state, f, CfCommonNewRefPyObject, "vvv", v1, v2, v3);
  if (IS_IMPLEMENTED(x))
    return x; /* may be NULL */
  vinfo_decref(x, state);

fallback:
  return psyco_generic_call(state, PyNumber_Power, CfCommonNewRefPyObject, "vvv",
                            v1, v2, v3);
}

DEFINEFN
vinfo_t *PsycoNumber_PowerNoMod(CompilerState *state, vinfo_t *v, vinfo_t *w) {
  vinfo_t *none = psyco_vi_None();
  vinfo_t *result = PsycoNumber_Power(state, v, w, none);
  vinfo_decref(none, state);
  return result;
}

static vinfo_t *binary_iop1(CompilerState *state, vinfo_t *v, vinfo_t *w,
                            const int iop_slot, const int op_slot,
                            binaryfunc python_op) {
  PyNumberMethods *mv;
  PyTypeObject *vtp = Psyco_NeedType(state, v);
  if (vtp == NULL)
    return NULL;
  if (Psyco_TypeCanChange(vtp))
    return psyco_generic_call(state, python_op, CfCommonNewRefPyObject, "vv", v,
                              w);

  mv = vtp->tp_as_number;
  if (mv != NULL) {
    binaryfunc slot = *NB_BINOP(mv, iop_slot);
    if (slot) {
      vinfo_t *x =
          Psyco_META2(state, slot, CfCommonCheckNotImplemented, "vv", v, w);
      if (IS_IMPLEMENTED(x))
        return x;
      vinfo_decref(x, state);
    }
  }
  return binary_op1(state, v, w, op_slot, python_op);
}

static vinfo_t *binary_iop(CompilerState *state, vinfo_t *v, vinfo_t *w,
                           const int iop_slot, const int op_slot,
                           binaryfunc python_op, const char *op_name) {
  vinfo_t *result = binary_iop1(state, v, w, iop_slot, op_slot, python_op);
  if (!IS_IMPLEMENTED(result)) {
    vinfo_decref(result, state);
    return binop_type_error(state, v, w, op_name);
  }
  return result;
}

#define INPLACE_BINOP(name, iop, op, op_name)                                  \
  DEFINEFN vinfo_t *PsycoNumber_##name(CompilerState *state, vinfo_t *v,            \
                                       vinfo_t *w) {                           \
    return binary_iop(state, v, w, NB_SLOT(iop), NB_SLOT(op), PyNumber_##name,    \
                      op_name);                                                \
  }

INPLACE_BINOP(InPlaceOr, nb_inplace_or, nb_or, "|=")
INPLACE_BINOP(InPlaceXor, nb_inplace_xor, nb_xor, "^=")
INPLACE_BINOP(InPlaceAnd, nb_inplace_and, nb_and, "&=")
INPLACE_BINOP(InPlaceLshift, nb_inplace_lshift, nb_lshift, "<<=")
INPLACE_BINOP(InPlaceRshift, nb_inplace_rshift, nb_rshift, ">>=")
INPLACE_BINOP(InPlaceSubtract, nb_inplace_subtract, nb_subtract, "-=")
INPLACE_BINOP(InPlaceFloorDivide, nb_inplace_floor_divide, nb_floor_divide,
              "//=")
INPLACE_BINOP(InPlaceTrueDivide, nb_inplace_true_divide, nb_true_divide, "/=")
INPLACE_BINOP(InPlaceRemainder, nb_inplace_remainder, nb_remainder, "%=")

DEFINEFN
vinfo_t *PsycoNumber_InPlaceAdd(CompilerState *state, vinfo_t *v, vinfo_t *w) {
  vinfo_t *result =
      binary_iop1(state, v, w, NB_SLOT(nb_inplace_add), NB_SLOT(nb_add),
                  PyNumber_InPlaceAdd);
  if (!IS_IMPLEMENTED(result)) {
    PyTypeObject *vtp = Psyco_FastType(v);
    PySequenceMethods *m = vtp->tp_as_sequence;
    vinfo_decref(result, state);
    if (m != NULL) {
      binaryfunc f = m->sq_inplace_concat;
      if (f == NULL)
        f = m->sq_concat;
      if (f != NULL)
        return Psyco_META2(state, f, CfCommonNewRefPyObject, "vv", v, w);
    }
    result = binop_type_error(state, v, w, "+=");
  }
  return result;
}

DEFINEFN
vinfo_t *PsycoNumber_InPlaceMultiply(CompilerState *state, vinfo_t *v, vinfo_t *w) {
  vinfo_t *result =
      binary_iop1(state, v, w, NB_SLOT(nb_inplace_multiply), NB_SLOT(nb_multiply),
                  PyNumber_InPlaceMultiply);
  if (!IS_IMPLEMENTED(result)) {
    PyTypeObject *vtp = Psyco_FastType(v);
    PyTypeObject *wtp = Psyco_FastType(w);
    PySequenceMethods *mv = vtp->tp_as_sequence;
    PySequenceMethods *mw = wtp->tp_as_sequence;
    vinfo_decref(result, state);
    if (mv != NULL) {
      void *f = NULL;
      f = mv->sq_inplace_repeat;
      if (f == NULL)
        f = mv->sq_repeat;
      if (f != NULL)
        return psequence_repeat(state, f, v, w);
    } else if (mw != NULL) {
      /* Note that the right hand operand should not be
       * mutated in this case so sq_inplace_repeat is not
       * used. */
      if (mw->sq_repeat)
        return psequence_repeat(state, mw->sq_repeat, w, v);
    }
    result = binop_type_error(state, v, w, "*=");
  }
  return result;
}

DEFINEFN
vinfo_t *PsycoNumber_InPlacePower(CompilerState *state, vinfo_t *v1, vinfo_t *v2,
                                  vinfo_t *v3) {
  /* XXX implement the ternary operators */
  return psyco_generic_call(state, PyNumber_InPlacePower, CfCommonNewRefPyObject,
                            "vvv", v1, v2, v3);
}

DEFINEFN
vinfo_t *PsycoNumber_InPlacePowerNoMod(CompilerState *state, vinfo_t *v,
                                       vinfo_t *w) {
  vinfo_t *none = psyco_vi_None();
  vinfo_t *result = PsycoNumber_InPlacePower(state, v, w, none);
  vinfo_decref(none, state);
  return result;
}

DEFINEFN
vinfo_t *PsycoNumber_MatrixMultiply(CompilerState *state, vinfo_t *v, vinfo_t *w) {
  return psyco_generic_call(state, PyNumber_MatrixMultiply, CfCommonNewRefPyObject,
                            "vv", v, w);
}

DEFINEFN
vinfo_t *PsycoNumber_InPlaceMatrixMultiply(CompilerState *state, vinfo_t *v,
                                           vinfo_t *w) {
  return psyco_generic_call(state, PyNumber_InPlaceMatrixMultiply,
                            CfCommonNewRefPyObject, "vv", v, w);
}

DEFINEFN
vinfo_t *PsycoObject_GetIter(CompilerState *state, vinfo_t *vi) {
  getiterfunc f;
  PyTypeObject *t = Psyco_NeedType(state, vi);
  if (t == NULL)
    return NULL;
  f = t->tp_iter;
  if (f == NULL) {
    if (PsycoSequence_Check(t))
      return PsycoSeqIter_New(state, vi);
    PycException_SetString(state, PyExc_TypeError, "iteration over non-sequence");
    return NULL;
  } else {
    return Psyco_META1(state, f, CfCommonNewRefPyObject, "v", vi);
  }
}

DEFINEFN
vinfo_t *PsycoIter_Next(CompilerState *state, vinfo_t *iter) {
  PyTypeObject *tp = Psyco_NeedType(state, iter);
  if (tp == NULL)
    return NULL;
  if (!PsycoIter_Check(tp)) {
    PycException_SetFormat(state, PyExc_TypeError,
                           "'%.100s' object is not an iterator", tp->tp_name);
    return NULL;
  }
  return Psyco_META1(state, tp->tp_iternext, CfCommonIterNext, "v", iter);
}

DEFINEFN
vinfo_t *psyco_generic_subscript(CompilerState *state, vinfo_t *o, vinfo_t *key) {
  /* This is the meta-implementation of the mapping item assignment
     for sequences, which is called for any expression of the
     form a[n]. It expects n to be an integer or a slice object. */

  /* TypeSwitch */
  PyTypeObject *ktp = Psyco_NeedType(state, key);
  if (ktp == NULL)
    return NULL;

  if (PyType_TypeCheck(ktp, &PyLong_Type)) {
    vinfo_t *result;
    vinfo_t *key_value = PsycoLong_AsLong(state, key);
    if (key_value == NULL)
      return NULL;
    result = PsycoSequence_GetItem(state, o, key_value);
    vinfo_decref(key_value, state);
    return result;
  } else {
    PyTypeObject *tp = Psyco_NeedType(state, o);
    if (tp == NULL)
      return NULL;
    extra_assert(tp->tp_as_mapping != NULL);
    extra_assert(tp->tp_as_mapping->mp_subscript != NULL);
    return psyco_generic_call(state, tp->tp_as_mapping->mp_subscript,
                              CfCommonNewRefPyObject, "vv", o, key);
  }
}

DEFINEFN
vinfo_t *psyco_generic_ass_subscript(CompilerState *state, vinfo_t *o, vinfo_t *key,
                                     vinfo_t *value) {
  /* see psyco_generic_subscript() for comments */

  /* TypeSwitch */
  PyTypeObject *ktp = Psyco_NeedType(state, key);
  if (ktp == NULL)
    return NULL;

  if (PyType_TypeCheck(ktp, &PyLong_Type)) {
    bool result;
    vinfo_t *key_value = PsycoLong_AsLong(state, key);
    if (key_value == NULL)
      return NULL;
    result = PsycoSequence_SetItem(state, o, key_value, value);
    vinfo_decref(key_value, state);
    return result ? VINFO_OK : NULL;
  } else {
    char *vargs = (value != NULL) ? "vvv" : "vvl";
    PyTypeObject *tp = Psyco_NeedType(state, o);
    if (tp == NULL)
      return NULL;
    extra_assert(tp->tp_as_mapping != NULL);
    extra_assert(tp->tp_as_mapping->mp_ass_subscript != NULL);
    return psyco_generic_call(state, tp->tp_as_mapping->mp_ass_subscript,
                              CfCommonIntZeroOk, vargs, o, key, value);
  }
}
