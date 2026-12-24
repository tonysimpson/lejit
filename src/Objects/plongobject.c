#include "plongobject.h"
#include "pfloatobject.h"
#include "pboolobject.h"
#include <float.h> /* DBL_MANT_DIG */

Value *
PsycoLong_AsLong(CompilerState *state, Value *v)
{
    /* XXX implement me */
    return psyco_generic_call(state, PyLong_AsLong,
                              CfReturnTypeLong | CfPyErrCheckMinus1, "v", v);
}

bool
PsycoLong_AsDouble(CompilerState *state, Value *v, Value **vd)
{
    Value *word = PsycoLong_AsWord(state, v);
    if (word != NULL) {
        *vd = psyco_generic_call(state, cimpl_fp_from_long,
                                 CfPure | CfReturnTypeDouble, "v", word);
        return *vd != NULL;
    }
    if (Exception_Occurred(state)) {
        return false;
    }
    *vd = psyco_generic_call(state, PyLong_AsDouble,
                             CfPyErrCheckMinus1 | CfReturnTypeDouble, "v", v);
    return *vd != NULL;
}

Value *
PsycoLong_FromUnsignedLong(CompilerState *state, Value *v)
{
    Value *result = psyco_generic_call(state, PyLong_FromUnsignedLong,
                                       CfCommonNewRefPyObject, "v", v);
    if (result != NULL) {
        Psyco_AssertType(state, result, &PyLong_Type);
    }
    return result;
}

Value *
PsycoLong_FromLong(CompilerState *state, Value *v)
{
    Value *result = psyco_generic_call(state, PyLong_FromLong,
                                       CfCommonNewRefPyObject, "v", v);
    if (result != NULL) {
        Psyco_AssertType(state, result, &PyLong_Type);
    }
    return result;
}

Value *
PsycoLong_FROM_LONG(CompilerState *state, Value *v)
{
    Value *result = PsycoLong_FromLong(state, v);
    if (result != NULL) {
        Value_Decref(v, state);
    }
    return result;
}

Value *
PsycoLong_AsWord(CompilerState *state, Value *v)
{
    Value *word = Value_GetItem(v, iLONG_WORD);
    if (word != NULL) {
        return word;
    }
    if (is_compiletime(v->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(v->source)->value;
        int overflow;
        long value = PyLong_AsLongAndOverflow(o, &overflow);
        if (overflow != 0) {
            return NULL;
        }
        word = Value_New(CompileTime_New(value));
    }
    else {
        /* only a compact int's value is read inline, as
           _PyLong_CompactValue reads it: its one digit times its sign,
           which is 1 - (lv_tag & _PyLong_SIGN_MASK) */
        Value *tag = psyco_get_const(state, v, LONG_lv_tag);
        if (tag == NULL) {
            return NULL;
        }
        Condition compact = integer_cmp_i(
            state, tag, 2 << _PyLong_NON_SIZE_BITS, Py_LT | COMPARE_UNSIGNED);
        if (compact == CC_ERROR || !runtime_condition_t(state, compact)) {
            return NULL;
        }
        Value *first_digit = psyco_get_const(state, v, LONG_digit0);
        if (first_digit == NULL) {
            return NULL;
        }
        Value *sign_mask = Value_New(CompileTime_New(_PyLong_SIGN_MASK));
        Value *sign_bits = integer_and(state, tag, sign_mask);
        Value_Decref(sign_mask, state);
        if (sign_bits == NULL) {
            return NULL;
        }
        Value *one = Value_New(CompileTime_New(1));
        Value *sign = integer_sub(state, one, sign_bits, false);
        Value_Decref(one, state);
        Value_Decref(sign_bits, state);
        if (sign == NULL) {
            return NULL;
        }
        word = integer_mul(state, sign, first_digit, false);
        Value_Decref(sign, state);
        if (word == NULL) {
            return NULL;
        }
    }
    Value_SetItem(state, v, iLONG_WORD, word);
    return word;
}

static bool
compute_long(CompilerState *state, Value *v)
{
    Value *word = Value_GetItem(v, iLONG_WORD);
    Value *object = psyco_generic_call(
        state, PyLong_FromLong, CfPure | CfCommonNewRefPyObject, "v", word);
    if (object == NULL) {
        return false;
    }
    /* 'v' keeps its word, so it isn't read from the object again */
    Value_Move(state, v, object);
    return true;
}

static PyObject *
direct_compute_long(Value *v, char *data)
{
    long word = direct_read_value(Value_GetItem(v, iLONG_WORD), data);
    if (PyErr_Occurred()) {
        return NULL;
    }
    return PyLong_FromLong(word);
}

VirtualSource psyco_computed_long;

#define RETLONG(arity, cname, slotname)                                       \
    DEF_KNOWN_RET_TYPE_##arity(cname, PyLong_Type.tp_as_number->slotname,     \
                               (arity) == 1 ? (CfCommonNewRefPyObject)        \
                                            : (CfCommonCheckNotImplemented),  \
                               &PyLong_Type)

#define RETFLOAT(arity, cname, slotname)                                      \
    DEF_KNOWN_RET_TYPE_##arity(cname, PyLong_Type.tp_as_number->slotname,     \
                               (arity) == 1 ? (CfCommonNewRefPyObject)        \
                                            : (CfCommonCheckNotImplemented),  \
                               &PyFloat_Type)

/* + and - only read their arguments, so they can't see the exception being
   handled, and with two constants the result is worked out when compiling:
   a number about as big as they are */
#define RETLONG_PURE(cname, slotname)                                         \
    DEF_KNOWN_RET_TYPE_2(cname, PyLong_Type.tp_as_number->slotname,           \
                         CfPure | CfCommonCheckNotImplemented, &PyLong_Type)

RETLONG_PURE(plong_add_objects, nb_add)
RETLONG_PURE(plong_sub_objects, nb_subtract)
RETLONG(2, plong_mul_objects, nb_multiply)
RETLONG(2, plong_mod_objects, nb_remainder)
RETLONG(1, plong_neg_objects, nb_negative)
RETLONG(1, plong_pos_objects, nb_positive)
RETLONG(1, plong_abs_objects, nb_absolute)
RETLONG(1, plong_invert_objects, nb_invert)
RETLONG(2, plong_lshift_objects, nb_lshift)
RETLONG(2, plong_rshift_objects, nb_rshift)
RETLONG(2, plong_and_objects, nb_and)
RETLONG(2, plong_xor_objects, nb_xor)
RETLONG(2, plong_or_objects, nb_or)
RETLONG(2, plong_div_objects, nb_floor_divide)
RETFLOAT(2, plong_true_divide_objects, nb_true_divide)

#undef RETLONG
#undef RETLONG_PURE
#undef RETFLOAT

/* The value of the int 'v' as a machine word. Gives NULL where 'v' isn't
   an int, or isn't a word, and then 'Exception_Occurred' tells whether
   that was an error. */
static Value *
long_word(CompilerState *state, Value *v)
{
    PyTypeObject *tp = Psyco_NeedType(state, v);
    if (tp == NULL || !PsycoLong_Check(tp)) {
        return NULL;
    }
    return PsycoLong_AsWord(state, v);
}

/* As CHECK_BINOP in longobject.c: 1 if both are ints, else 0, so the
   operation gives NotImplemented at once and the other's slot has it
   without the int being made into an object; -1 for an error. */
static int
both_ints(CompilerState *state, Value *v, Value *w)
{
    PyTypeObject *vtp = Psyco_NeedType(state, v);
    if (vtp == NULL) {
        return -1;
    }
    PyTypeObject *wtp = Psyco_NeedType(state, w);
    if (wtp == NULL) {
        return -1;
    }
    return PsycoLong_Check(vtp) && PsycoLong_Check(wtp);
}

/* An int operation done on machine words where it can be, by 'on_words',
   which gives NULL with no exception set if the result doesn't fit a word.
   Anything else is the object version's, 'on_objects'. */
static Value *
long_operation(CompilerState *state, Value *v, Value *w,
               Value *(*on_words)(CompilerState *, Value *, Value *, bool),
               Value *(*on_objects)(CompilerState *, Value *, Value *))
{
    switch (both_ints(state, v, w)) {
    case -1:
        return NULL;
    case 0:
        return Value_NotImplemented();
    }
    Value *a = PsycoLong_AsWord(state, v);
    Value *b = a == NULL ? NULL : PsycoLong_AsWord(state, w);
    if (b != NULL) {
        Value *result = on_words(state, a, b, true);
        if (result != NULL) {
            return PsycoLong_FROM_WORD(result);
        }
    }
    if (Exception_Occurred(state)) {
        return NULL;
    }
    return on_objects(state, v, w);
}

/* the same for an operation on one int */
static Value *
long_unary_operation(CompilerState *state, Value *v,
                     Value *(*on_word)(CompilerState *, Value *, bool),
                     Value *(*on_object)(CompilerState *, Value *))
{
    Value *a = long_word(state, v);
    if (a != NULL) {
        Value *result = on_word(state, a, true);
        if (result != NULL) {
            return PsycoLong_FROM_WORD(result);
        }
    }
    if (Exception_Occurred(state)) {
        return NULL;
    }
    return on_object(state, v);
}

/* the operations whose result always fits a word, so they take no
   overflow test, in the form long_operation calls */
static Value *
word_and(CompilerState *state, Value *a, Value *b, bool ovf)
{
    return integer_and(state, a, b);
}

static Value *
word_or(CompilerState *state, Value *a, Value *b, bool ovf)
{
    return integer_or(state, a, b);
}

static Value *
word_xor(CompilerState *state, Value *a, Value *b, bool ovf)
{
    return integer_xor(state, a, b);
}

static Value *
word_invert(CompilerState *state, Value *a, bool ovf)
{
    return integer_inv(state, a);
}

/* +x is x, as a new reference */
static Value *
word_pos(CompilerState *state, Value *a, bool ovf)
{
    Value_Incref(a);
    return a;
}

/* C's / and % round toward zero, and Python's floor: where there is a
   remainder of the other sign from the divisor, the quotient is one less
   and the remainder one divisor more, as in longobject.c's l_divmod */
static long
cimpl_floor_divide(long a, long b)
{
    long quotient = a / b;
    long remainder = a % b;
    return remainder != 0 && (remainder ^ b) < 0 ? quotient - 1 : quotient;
}

static long
cimpl_floor_modulo(long a, long b)
{
    long remainder = a % b;
    return remainder != 0 && (remainder ^ b) < 0 ? remainder + b : remainder;
}

/* Whether 'a' can be divided by 'b' as words: not by zero, which raises,
   and not the lowest word by -1, whose quotient doesn't fit a word and
   whose % traps in C. Either test is made while compiling where 'b' is
   known. */
static bool
word_divisible(CompilerState *state, Value *a, Value *b)
{
    Condition nonzero = integer_non_null(state, b);
    if (nonzero == CC_ERROR || !runtime_condition_t(state, nonzero)) {
        return false;
    }
    Condition not_minus_one = integer_cmp_i(state, b, -1, Py_NE);
    if (not_minus_one == CC_ERROR) {
        return false;
    }
    if (runtime_condition_t(state, not_minus_one)) {
        return true;
    }
    Condition not_lowest = integer_cmp_i(state, a, LONG_MIN, Py_NE);
    return not_lowest != CC_ERROR && runtime_condition_t(state, not_lowest);
}

static Value *
word_floor_divide(CompilerState *state, Value *a, Value *b, bool ovf)
{
    if (!word_divisible(state, a, b)) {
        return NULL;
    }
    return psyco_generic_call(state, cimpl_floor_divide,
                              CfPure | CfReturnTypeLong, "vv", a, b);
}

static Value *
word_floor_modulo(CompilerState *state, Value *a, Value *b, bool ovf)
{
    if (!word_divisible(state, a, b)) {
        return NULL;
    }
    return psyco_generic_call(state, cimpl_floor_modulo,
                              CfPure | CfReturnTypeLong, "vv", a, b);
}

/* a << count fits a word where shifting it back gives a again. That is
   also so for a count of 64 or more, which gives 0, only where a is 0; a
   negative count raises ValueError, as in Python. */
static Value *
word_lshift(CompilerState *state, Value *a, Value *count, bool ovf)
{
    Value *shifted = integer_lshift(state, a, count);
    if (shifted == NULL) {
        return NULL;
    }
    Value *back = integer_rshift(state, shifted, count);
    if (back == NULL) {
        Value_Decref(shifted, state);
        return NULL;
    }
    Condition fits = integer_cmp(state, back, a, Py_EQ);
    Value_Decref(back, state);
    if (fits == CC_ERROR || !runtime_condition_t(state, fits)) {
        Value_Decref(shifted, state);
        return NULL;
    }
    return shifted;
}

/* a >> count is a's sign for a count of 64 or more, as in Python */
static Value *
word_rshift(CompilerState *state, Value *a, Value *count, bool ovf)
{
    return integer_rshift(state, a, count);
}

static Value *
plong_add(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, integer_add, plong_add_objects);
}

static Value *
plong_sub(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, integer_sub, plong_sub_objects);
}

static Value *
plong_mul(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, integer_mul, plong_mul_objects);
}

static Value *
plong_and(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, word_and, plong_and_objects);
}

static Value *
plong_or(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, word_or, plong_or_objects);
}

static Value *
plong_xor(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, word_xor, plong_xor_objects);
}

static Value *
plong_neg(CompilerState *state, Value *v)
{
    return long_unary_operation(state, v, integer_neg, plong_neg_objects);
}

static Value *
plong_abs(CompilerState *state, Value *v)
{
    return long_unary_operation(state, v, integer_abs, plong_abs_objects);
}

static Value *
plong_invert(CompilerState *state, Value *v)
{
    return long_unary_operation(state, v, word_invert, plong_invert_objects);
}

/* a word as a double, exactly: as in long_true_divide, a word of at most
   DBL_MANT_DIG bits. Gives false where it isn't one, or for an error. */
static bool
exact_double(CompilerState *state, Value *word)
{
    const long limit = 1L << DBL_MANT_DIG;
    /* -limit <= word <= limit, as one unsigned comparison */
    Value *shifted = integer_add_i(state, word, limit, false);
    if (shifted == NULL) {
        return false;
    }
    Condition fits =
        integer_cmp_i(state, shifted, 2 * limit, Py_LE | COMPARE_UNSIGNED);
    Value_Decref(shifted, state);
    return fits != CC_ERROR && runtime_condition_t(state, fits);
}

static double
cimpl_long_true_divide(long a, long b)
{
    return (double)a / (double)b;
}

/* two words that are exact doubles divide to the correctly rounded result,
   as long_true_divide's fast path finds; anything else, dividing by zero
   too, is CPython's */
static Value *
plong_true_divide(CompilerState *state, Value *v, Value *w)
{
    switch (both_ints(state, v, w)) {
    case -1:
        return NULL;
    case 0:
        return Value_NotImplemented();
    }
    Value *a = PsycoLong_AsWord(state, v);
    Value *b = a == NULL ? NULL : PsycoLong_AsWord(state, w);
    if (b != NULL && exact_double(state, a) && exact_double(state, b)) {
        Condition nonzero = integer_non_null(state, b);
        if (nonzero != CC_ERROR && runtime_condition_t(state, nonzero)) {
            Value *x =
                psyco_generic_call(state, cimpl_long_true_divide,
                                   CfPure | CfReturnTypeDouble, "vv", a, b);
            return x != NULL ? PsycoFloat_FROM_DOUBLE(x) : NULL;
        }
    }
    if (Exception_Occurred(state)) {
        return NULL;
    }
    return plong_true_divide_objects(state, v, w);
}

static Value *
plong_pos(CompilerState *state, Value *v)
{
    return long_unary_operation(state, v, word_pos, plong_pos_objects);
}

static Value *
plong_div(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, word_floor_divide, plong_div_objects);
}

static Value *
plong_mod(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, word_floor_modulo, plong_mod_objects);
}

static Value *
plong_lshift(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, word_lshift, plong_lshift_objects);
}

static Value *
plong_rshift(CompilerState *state, Value *v, Value *w)
{
    return long_operation(state, v, w, word_rshift, plong_rshift_objects);
}

/* ints compare as words where they are words; anything else is
   long_richcompare's, which gives a bool for two ints */
static Value *
plong_richcompare(CompilerState *state, Value *v, Value *w, int op)
{
    switch (both_ints(state, v, w)) {
    case -1:
        return NULL;
    case 0:
        return Value_NotImplemented();
    }
    Value *a = PsycoLong_AsWord(state, v);
    Value *b = a == NULL ? NULL : PsycoLong_AsWord(state, w);
    if (b != NULL) {
        Condition compared = integer_cmp(state, a, b, op);
        if (compared == CC_ERROR) {
            return NULL;
        }
        return PsycoBool_FromCondition(state, compared);
    }
    if (Exception_Occurred(state)) {
        return NULL;
    }
    Value *result =
        psyco_generic_call(state, PyLong_Type.tp_richcompare,
                           CfCommonNewRefPyObject, "vvl", v, w, (long)op);
    if (result != NULL) {
        Psyco_AssertType(state, result, &PyBool_Type);
    }
    return result;
}

static Value *
plong_pow(CompilerState *state, Value *v1, Value *v2, Value *v3)
{
    /* XXX tony: this is done rather then using a RET* macro because
    nb_power can return PyLongObject or PyFloatObject? Is this true.
     */
    return psyco_generic_call(state, PyLong_Type.tp_as_number->nb_power,
                              CfCommonCheckNotImplemented, "vvv", v1, v2, v3);
}

void
psy_longobject_init(void)
{
    PyNumberMethods *m = PyLong_Type.tp_as_number;

    Psyco_DefineMeta(PyLong_Type.tp_richcompare, plong_richcompare);
    Psyco_DefineMeta(m->nb_add, plong_add);
    Psyco_DefineMeta(m->nb_subtract, plong_sub);
    Psyco_DefineMeta(m->nb_multiply, plong_mul);
    Psyco_DefineMeta(m->nb_true_divide, plong_true_divide);
    Psyco_DefineMeta(m->nb_remainder, plong_mod);
    Psyco_DefineMeta(m->nb_power, plong_pow);
    Psyco_DefineMeta(m->nb_negative, plong_neg);
    Psyco_DefineMeta(m->nb_positive, plong_pos);
    Psyco_DefineMeta(m->nb_absolute, plong_abs);
    Psyco_DefineMeta(m->nb_invert, plong_invert);
    Psyco_DefineMeta(m->nb_lshift, plong_lshift);
    Psyco_DefineMeta(m->nb_rshift, plong_rshift);
    Psyco_DefineMeta(m->nb_and, plong_and);
    Psyco_DefineMeta(m->nb_xor, plong_xor);
    Psyco_DefineMeta(m->nb_or, plong_or);
    Psyco_DefineMeta(m->nb_floor_divide, plong_div);

    INIT_SVIRTUAL(psyco_computed_long, compute_long, direct_compute_long, 0, 0,
                  0);
}
