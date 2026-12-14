/*
 * Virtual ints, following the one-digit fast paths of 3.7's
 * Objects/longobject.c. A result is a virtual int whose [iLONG_VALUE] holds
 * the value as a machine word; it is boxed with PyLong_FromLong only if it
 * escapes. An operand takes the fast path if it has one digit, i.e.
 * |value| <= PyLong_MASK: for an int in memory that is one digit at most
 * (|ob_size| <= 1, or lv_tag's count where ints have one), for
 * a virtual one a range test on the word. Both are run-time conditions
 * (respawn), and an operand that fails falls back to CPython's slot, as
 * longobject.c does. Where the word operation is exact on any word, a
 * virtual operand is its whole word instead, with no range test: + - *
 * with the processor's overflow test (only an overflow goes to the slot),
 * & | ^, the left side of >>, compares, // % divmod() and /. Those take a
 * constant or a real int that fits in a word too (whole_word).
 *
 * + - * unary - ~ + abs(), bool, / and ** are translated from
 * longobject.c with the word representation (below). Not translated: the
 * representation itself (plong_medium_value, MEDIUM_VALUE and its guard on a
 * virtual int, which has no ob_size; PsycoLong_Sign), and what 3.7's C has no
 * word form of: long_richcompare (long_compare is a digit loop), long_hash's
 * one-digit cases, & | ^ << >> (digit loops) and // % divmod() (3.7's fast
 * paths read the digit and the sign, which a virtual int doesn't have;
 * they are computed on words with idiv).
 */
#include "plongobject.h"
#include "pboolobject.h"
#include "pfloatobject.h"
#include "ptupleobject.h"
#include "pconvert.h"
#include "../pycodegen.h"
#include "../initialize.h"

/* id ints (psyco_computed_id): id() of a compact instance, the address
   its object has once real (Objects/pobject.c:
   PsycoInstance_CompactAddress), with its block's weak cell, counted
   (compact.h:LE_CELL_TARGET). It holds the cell, not the block: the
   instance dies as CPython's object would, and its cell is emptied then.
   Compared or hashed, it is its address, and it moves as itself through
   locals, compiled calls and compact sets. Anything else, arithmetic
   included, is an escape: C code may read the address, so the cell's
   block, where it is still alive and compact, is made real at run time
   (compact.c:le_compact_id_real) and the frame's compact instances are
   tested again for it, after which it is a plain int. */
DEFINEFN vinfo_t *
PsycoLong_Id(PsycoObject *po, vinfo_t *address, vinfo_t *cell)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_computed_id));
    v->array = array_new(ID_TOTAL);
    v->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)(&PyLong_Type)));
    vinfo_incref(address);
    v->array->items[iLONG_VALUE] = address;
    PsycoCompact_Count(po, cell);
    vinfo_incref(cell);
    v->array->items[iID_CELL] = cell;
    return v;
}

/* v as a plain int: an id int's instance, where alive, made real first.
   Every virtual instance is made compact first, as for a call to C: one
   taken back from its block keeps its fields in the frame, not in it. */
static bool
id_made_plain(PsycoObject *po, vinfo_t *v)
{
    if (!PsycoLong_IsId(v))
        return true;
    if (po->pr.instances && (PsycoInstance_MakeCompact(po, &po->vlocals) < 0 ||
                             !PsycoCompact_OwnBorrowed(po, NULL)))
        return false;
    if (psyco_generic_call(po, le_compact_id_real,
                           CfNoReturnValue | CfReturnTypeInt | CfPyErrIfNeg |
                               CfNoPython | CfWalks,
                           "v", v->array->items[iID_CELL]) == NULL)
        return false;
    if (po->pr.instances && !PsycoInstance_AfterCall(po, NULL))
        return false;
    vinfo_setitem(po, v, iID_CELL, NULL);
    v->source = VirtualTime_New(&psyco_computed_long);
    return true;
}

/* a new reference to a word with the sign of the int: a virtual int's
   word, a real int's ob_size (or, where ints have an lv_tag, 1, 0 or -1);
   NULL on error */
static vinfo_t *
PsycoLong_Sign(PsycoObject *po, vinfo_t *v);

/* MEDIUM_VALUE(v) of an int that is one digit at run time, as a new
   reference in *pval. Returns 1; 0 if it isn't one digit (the caller falls
   back); -1 on error or promotion. */
static int
read_medium_value(PsycoObject *po, vinfo_t *v, vinfo_t **pval)
{
    vinfo_t *size, *digit0, *t;
    condition_code_t cc;
    vinfo_t *w = PsycoLong_IsVirtual(v) || is_runtime(v->source)
                     ? vinfo_getitem(v, iLONG_VALUE)
                     : NULL;

    if (w != NULL) {
        /* -PyLong_MASK <= w <= PyLong_MASK, as one unsigned comparison */
        t = integer_add_i(po, w, PyLong_MASK, false);
        if (t == NULL)
            return -1;
        cc = integer_cmp_i(po, t, 2 * PyLong_MASK, Py_LE | COMPARE_UNSIGNED);
        vinfo_decref(t, po);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_t(po, cc))
            return 0;
        vinfo_incref(w);
        *pval = w;
        return 1;
    }

#if LE_HAS_LONG_VALUE
    /* as _PyLong_CompactValue: at most one digit (there is always one,
       0 for zero), times 1 - the sign flags (0 positive, 1 zero, 2
       negative) */
    cc = PsycoLong_SizeWithin(po, v, 1);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_t(po, cc))
        return 0;
    size = PsycoLong_Sign(po, v);
    if (size == NULL)
        return -1;
    digit0 = psyco_get_const(po, v, LONG_ob_digit0);
    if (digit0 == NULL) {
        vinfo_decref(size, po);
        return -1;
    }
    *pval = integer_mul(po, size, digit0, false);
    vinfo_decref(size, po);
    return *pval != NULL ? 1 : -1;
#else
    size = psyco_get_const(po, v, LONG_ob_size);
    if (size == NULL)
        return -1;
    /* -1 <= ob_size <= 1 */
    t = integer_add_i(po, size, 1, false);
    if (t == NULL)
        return -1;
    cc = integer_cmp_i(po, t, 2, Py_LE | COMPARE_UNSIGNED);
    vinfo_decref(t, po);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_t(po, cc))
        return 0;
    if (is_runtime(size->source)) {
        /* a branch to a path of its own for zero would compile the rest of
           the code once more for each int that can be zero */
        *pval = psyco_long_size_times_digit(po, v, size);
        return *pval != NULL ? 1 : -1;
    }
    /* zero has no digit to read */
    cc = integer_cmp_i(po, size, 0, Py_EQ);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc)) {
        *pval = vinfo_new(CompileTime_New(0));
        return 1;
    }
    digit0 = psyco_get_const(po, v, LONG_ob_digit0);
    if (digit0 == NULL)
        return -1;
    /* ob_size is -1 or 1 here */
    *pval = integer_mul(po, size, digit0, false);
    return *pval != NULL ? 1 : -1;
#endif
}

/* the same; a run-time int keeps the value read as its [iLONG_VALUE], so
   reading it again costs only the range test */
static int
plong_medium_value(PsycoObject *po, vinfo_t *v, vinfo_t **pval)
{
    bool kept;
    int r;
    if (!id_made_plain(po, v))
        return -1;
    kept = PsycoLong_IsVirtual(v) || !is_runtime(v->source) ||
           vinfo_getitem(v, iLONG_VALUE) != NULL;
    r = read_medium_value(po, v, pval);
    if (r == 1 && !kept) {
        vinfo_incref(*pval);
        vinfo_setitem(po, v, iLONG_VALUE, *pval);
    }
    return r;
}

DEFINEFN int
PsycoLong_MediumValue(PsycoObject *po, vinfo_t *v, vinfo_t **pval)
{
    return plong_medium_value(po, v, pval);
}

static int
whole_word(PsycoObject *po, vinfo_t *v, vinfo_t **pw);

DEFINEFN int
PsycoLong_Word(PsycoObject *po, vinfo_t *v, vinfo_t **pw)
{
    return whole_word(po, v, pw);
}

static vinfo_t *
PsycoLong_Sign(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *r;
#if LE_HAS_LONG_VALUE
    vinfo_t *tag, *three, *flags, *one;
#endif
    if (!id_made_plain(po, v))
        return NULL;
    if (PsycoLong_IsVirtual(v)) {
        vinfo_incref(v->array->items[iLONG_VALUE]);
        return v->array->items[iLONG_VALUE];
    }
#if LE_HAS_LONG_VALUE
    /* 1 - the sign flags: 1, 0 or -1 */
    tag = psyco_get_const(po, v, LONG_lv_tag);
    if (tag == NULL)
        return NULL;
    three = vinfo_new(CompileTime_New(3));
    flags = integer_and(po, tag, three);
    vinfo_decref(three, po);
    if (flags == NULL)
        return NULL;
    one = vinfo_new(CompileTime_New(1));
    r = integer_sub(po, one, flags, false);
    vinfo_decref(one, po);
    vinfo_decref(flags, po);
    return r;
#else
    r = psyco_get_const(po, v, LONG_ob_size);
    if (r != NULL)
        vinfo_incref(r);
    return r;
#endif
}

DEFINEFN condition_code_t
PsycoLong_SizeWithin(PsycoObject *po, vinfo_t *v, long n)
{
    vinfo_t *size;
#if LE_HAS_LONG_VALUE
    /* the digit count is lv_tag >> 3 */
    size = psyco_get_const(po, v, LONG_lv_tag);
    if (size == NULL)
        return CC_ERROR;
    return integer_cmp_i(po, size, (n + 1) << 3, Py_LT | COMPARE_UNSIGNED);
#else
    vinfo_t *t;
    condition_code_t cc;
    /* -n <= ob_size <= n, as one unsigned comparison */
    size = psyco_get_const(po, v, LONG_ob_size);
    if (size == NULL)
        return CC_ERROR;
    t = integer_add_i(po, size, n, false);
    if (t == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, t, 2 * n, Py_LE | COMPARE_UNSIGNED);
    vinfo_decref(t, po);
    return cc;
#endif
}

DEFINEFN condition_code_t
PsycoLong_AllOneDigit(PsycoObject *po, vinfo_t **v, int n)
{
    vinfo_t *any = NULL, *size, *t;
    condition_code_t cc;
    int i;
#if LE_HAS_LONG_VALUE
    /* each lv_tag below 2 << 3, so all of them or'd */
    for (i = 0; i < n; i++) {
        size = psyco_get_const(po, v[i], LONG_lv_tag);
        if (size == NULL)
            goto error;
        if (any == NULL) {
            vinfo_incref(size);
            any = size;
            continue;
        }
        t = integer_or(po, any, size);
        vinfo_decref(any, po);
        if ((any = t) == NULL)
            return CC_ERROR;
    }
    cc = integer_cmp_i(po, any, 2 << 3, Py_LT | COMPARE_UNSIGNED);
#else
    /* each ob_size + 1 in 0..2: all of them or'd are at most 3, and none
       is 3 (the same + 1 has bit 2 set) */
    vinfo_t *any_next = NULL, *a, *next, *four;
    for (i = 0; i < n; i++) {
        size = psyco_get_const(po, v[i], LONG_ob_size);
        a = size == NULL ? NULL : integer_add_i(po, size, 1, false);
        next = a == NULL ? NULL : integer_add_i(po, a, 1, false);
        if (next == NULL) {
            vinfo_xdecref(a, po);
            goto error_next;
        }
        if (any == NULL) {
            any = a;
            any_next = next;
            continue;
        }
        t = integer_or(po, any, a);
        vinfo_decref(a, po);
        vinfo_decref(any, po);
        any = t;
        t = integer_or(po, any_next, next);
        vinfo_decref(next, po);
        vinfo_decref(any_next, po);
        any_next = t;
        if (any == NULL || any_next == NULL)
            goto error_next;
    }
    four = vinfo_new(CompileTime_New(4));
    t = integer_and(po, any_next, four);
    vinfo_decref(four, po);
    vinfo_decref(any_next, po);
    if (t == NULL)
        goto error;
    size = integer_or(po, any, t);
    vinfo_decref(t, po);
    vinfo_decref(any, po);
    if ((any = size) == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, any, 4, Py_LT | COMPARE_UNSIGNED);
#endif
    vinfo_decref(any, po);
    return cc;
#if !LE_HAS_LONG_VALUE
error_next:
    vinfo_xdecref(any_next, po);
#endif
error:
    vinfo_xdecref(any, po);
    return CC_ERROR;
}

/* PyNumber_AsSsize_t: an int whose type is known (or a subclass) inline
   when virtual or one digit, which always fits, and an int constant at
   compile time; anything else, and a constant that doesn't fit, is the
   call. An instance's __index__ that is a Python function is called
   directly (pconvert.c); another constant's is Python code, run each
   time */
DEFINEFN
vinfo_t *
PsycoNumber_AsSsize_t(PsycoObject *po, vinfo_t *v, PyObject *err)
{
    vinfo_t *w;
    PyTypeObject *tp;
    if (PsycoLong_IsVirtual(v)) {
        w = v->array->items[iLONG_VALUE];
        vinfo_incref(w);
        return w;
    }
    if (is_compiletime(v->source) &&
        PyLong_Check((PyObject *)CompileTime_Get(v->source)->value)) {
        Py_ssize_t i = PyNumber_AsSsize_t(
            (PyObject *)CompileTime_Get(v->source)->value, err);
        if (i != -1 || !PyErr_Occurred())
            return vinfo_new(CompileTime_New(i));
        PyErr_Clear();
    }
    else if ((tp = Psyco_KnownType(v)) != NULL &&
             PyType_TypeCheck(tp, &PyLong_Type)) {
        switch (plong_medium_value(po, v, &w)) {
            case 1:
                return w;
            case -1:
                return NULL;
        }
    }
    else if ((w = PsycoSpecial_AsSsize_t(po, v, err)) != VINFO_OK)
        return w;
    return psyco_generic_call(po, PyNumber_AsSsize_t,
                              CfReturnTypeNative | CfPyErrCheckMinus1, "vl", v,
                              (long)err);
}

DEFINEFN
vinfo_t *
PsycoLong_AsDouble(PsycoObject *po, vinfo_t *v)
{
    /* an int that fits in a word converts directly; (double)long rounds
       to nearest even, as PyLong_AsDouble does */
    vinfo_t *word, *x;
    switch (PsycoLong_Word(po, v, &word)) {
        case 1:
            break;
        case 0:
            return psyco_generic_call(po, PyLong_AsDouble,
                                      CfPyErrCheck | CfReturnTypeDouble, "v",
                                      v);
        default:
            return NULL;
    }
    if (is_runtime(word->source))
        x = psyco_float_from_word(po, word);
    else
        x = psyco_generic_call(po, cimpl_fp_from_long,
                               CfPure | CfReturnTypeDouble, "v", word);
    vinfo_decref(word, po);
    return x;
}

DEFINEFN
vinfo_t *
PsycoLong_FromUnsignedLong(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *result = psyco_generic_call(po, PyLong_FromUnsignedLong,
                                         CfCommonNewRefPyObject, "v", v);
    if (result != NULL)
        Psyco_AssertType(po, result, &PyLong_Type);
    return result;
}

DEFINEFN
vinfo_t *
PsycoLong_FromLong(PsycoObject *po, vinfo_t *v)
{
    vinfo_incref(v);
    return PsycoLong_FROM_WORD(v);
}

/* a Py_ssize_t is a long */
DEFINEFN
vinfo_t *
PsycoLong_FromSsize_t(PsycoObject *po, vinfo_t *v)
{
    vinfo_incref(v);
    return PsycoLong_FROM_WORD(v);
}

DEFINEFN
vinfo_t *
PsycoLong_FROM_LONG(PsycoObject *po, vinfo_t *v)
{
    return PsycoLong_FROM_WORD(v);
}

/***************************************************************/
/*** computing a virtual int                                 ***/

/* CPython's small-int cache as PyLong_FromLong finds it: the
   small_int_count ints from -small_int_low, each the same object whenever
   it is asked for. small_ints holds a reference to each. */
static PyObject **small_ints = NULL;
static long small_int_low = 0, small_int_count = 0;
static bool small_ints_mortal = false;

static bool
is_cached_int(long value)
{
    PyObject *a = PyLong_FromLong(value), *b = PyLong_FromLong(value);
    bool same = a != NULL && a == b;
    Py_XDECREF(a);
    Py_XDECREF(b);
    PyErr_Clear();
    return same;
}

DEFINEFN
PyObject *
PsycoLong_Shared(long value)
{
    if (value < -small_int_low || value >= small_int_count - small_int_low)
        return NULL;
    return small_ints[value + small_int_low];
}

static void
find_small_ints(void)
{
    long high = 0, i;
    while (is_cached_int(high)) high++;
    while (high > 0 && is_cached_int(-small_int_low - 1)) small_int_low++;
    if (high == 0)
        return;
    small_ints = PyMem_RawMalloc((small_int_low + high) * sizeof(PyObject *));
    if (small_ints == NULL)
        return;
    for (i = 0; i < small_int_low + high; i++) {
        small_ints[i] = PyLong_FromLong(i - small_int_low);
#if LE_HAS_IMMORTAL_OBJECTS
        small_ints_mortal |= !_Py_IsImmortal(small_ints[i]);
#else
        small_ints_mortal = true;
#endif
    }
    small_int_count = small_int_low + high;
}

static bool
compute_long_over(PsycoObject *po, vinfo_t *longobj, vinfo_t *old)
{
    vinfo_t *newobj;
    vinfo_t *x = vinfo_getitem(longobj, iLONG_VALUE);
    if (x == NULL)
        return false;
    if (is_runtime(x->source) && small_int_count > 0) {
        newobj = psyco_long_from_word(po, x, small_ints, small_int_low,
                                      small_int_count, small_ints_mortal, old);
        if (runtime_condition_f(po, CC_E)) {
            vinfo_decref(newobj, po);
            PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)),
                               NULL);
            return false;
        }
        newobj->source = add_rtref(newobj->source);
    }
    else
        newobj = psyco_generic_call(po, PyLong_FromLong,
                                    CfPure | CfCommonNewRefPyObject, "v", x);
    if (newobj == NULL)
        return false;
    /* move the resulting non-virtual Python object back into 'longobj' */
    vinfo_move(po, longobj, newobj);
    return true;
}

static bool
compute_long(PsycoObject *po, vinfo_t *longobj)
{
    return compute_long_over(po, longobj, NULL);
}

DEFINEFN bool
le_long_write_over(PyObject *o, long value)
{
    unsigned long magnitude =
        value < 0 ? 0UL - (unsigned long)value : (unsigned long)value;
    if (o == NULL || Py_TYPE(o) != &PyLong_Type || *(Py_ssize_t *)o != 1 ||
        magnitude > PyLong_MASK || small_int_count == 0 ||
        (unsigned long)(value + small_int_low) <
            (unsigned long)small_int_count ||
        (le_long_size(o) != 1 && le_long_size(o) != -1) ||
        le_new_reference_watched())
        return false;
    ((PyLongObject *)o)->LE_PyLongObject_digits[0] = (digit)magnitude;
#if LE_HAS_LONG_VALUE
    ((PyLongObject *)o)->long_value.lv_tag = value < 0 ? 10 : 8;
#else
    ((PyVarObject *)o)->ob_size = value < 0 ? -1 : 1;
#endif
    return true;
}

DEFINEFN bool
PsycoLong_ComputeOver(PsycoObject *po, vinfo_t *v, vinfo_t *old)
{
    extra_assert(v->source == VirtualTime_New(&psyco_computed_long));
    return compute_long_over(po, v, old);
}

static PyObject *
direct_compute_long(vinfo_t *longobj, char *data)
{
    long value = direct_read_vinfo(vinfo_getitem(longobj, iLONG_VALUE), data);
    if (value == -1 && PyErr_Occurred())
        return NULL;
    return PyLong_FromLong(value);
}

DEFINEVAR source_virtual_t psyco_computed_long;

static bool
compute_bool(PsycoObject *po, vinfo_t *boolobj)
{
    vinfo_t *newobj;
    vinfo_t *x = vinfo_getitem(boolobj, iLONG_VALUE);
    if (x == NULL)
        return false;
    newobj = psyco_generic_call(po, PyBool_FromLong,
                                CfPure | CfCommonNewRefPyObject, "v", x);
    if (newobj == NULL)
        return false;
    vinfo_move(po, boolobj, newobj);
    return true;
}

static PyObject *
direct_compute_bool(vinfo_t *boolobj, char *data)
{
    long value = direct_read_vinfo(vinfo_getitem(boolobj, iLONG_VALUE), data);
    if (value == -1 && PyErr_Occurred())
        return NULL;
    return PyBool_FromLong(value);
}

DEFINEVAR source_virtual_t psyco_computed_bool;

/* leaving compiled code: an escape */
static bool
compute_id(PsycoObject *po, vinfo_t *v)
{
    return id_made_plain(po, v) && compute_long(po, v);
}

/* from a map, as a frame read finds it while its frame is in a call,
   which tests the frame's compact instances again after it */
static PyObject *
direct_compute_id(vinfo_t *v, char *data)
{
    long id = direct_read_vinfo(vinfo_getitem(v, iLONG_VALUE), data);
    long cell;
    if (id == -1 && PyErr_Occurred())
        return NULL;
    cell = direct_read_vinfo(vinfo_getitem(v, iID_CELL), data);
    if (cell == -1 && PyErr_Occurred())
        return NULL;
    if (le_compact_id_real((le_compact_t *)cell) < 0)
        return NULL;
    return PyLong_FromLong(id);
}

DEFINEVAR source_virtual_t psyco_computed_id;

/***************************************************************/
/*** int objects meta-implementation                         ***/

/* CHECK_BINOP: 1 if both are ints, 0 if not, -1 on error or promotion */
static int
both_longs(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    int r = Psyco_VerifyType(po, v, &PyLong_Type);
    if (r != 1)
        return r;
    return Psyco_VerifyType(po, w, &PyLong_Type);
}

/* the slow path: CPython's own slot, on ints */
static vinfo_t *
plong_fallback2(PsycoObject *po, void *slot, vinfo_t *v, vinfo_t *w)
{
    vinfo_t *x =
        psyco_generic_call(po, slot, CfCommonNewRefPyObject, "vv", v, w);
    if (x != NULL)
        Psyco_AssertType(po, x, &PyLong_Type);
    return x;
}

/* + - * unary - ~ + abs() bool / **, as in Objects/longobject.c */
_Static_assert(sizeof(long) * 8 == 64, "words are longs");
_Static_assert(sizeof(int) * 8 == 32, "C ints are 32 bits");
_Static_assert(PyLong_MASK == 1073741823,
               "the word range of struct _longobject");

/* the flags of a C call that makes an int, and its result */
#define CF_LONG (CfCommonNewRefPyObject | CfNoPython | CfNoBlock)
static vinfo_t *
made_long(PsycoObject *po, vinfo_t *x)
{
    if (x != NULL)
        Psyco_AssertType(po, x, &PyLong_Type);
    return x;
}

/* CHECK_BINOP of longobject.c: true if both are ints, false with
 *result set (NotImplemented, or NULL on error) if not */
static bool
check_binop(PsycoObject *po, vinfo_t *v, vinfo_t *w, vinfo_t **result)
{
    PyTypeObject *tp = Psyco_NeedType(po, v);
    *result = NULL;
    if (tp == NULL)
        return false;
    if ((tp->tp_flags & Py_TPFLAGS_LONG_SUBCLASS) != 0) {
        tp = Psyco_NeedType(po, w);
        if (tp == NULL)
            return false;
        if ((tp->tp_flags & Py_TPFLAGS_LONG_SUBCLASS) != 0)
            return true;
    }
    *result = psyco_vi_NotImplemented();
    return false;
}

static vinfo_t *
_PsycoLong_Copy(PsycoObject *po, vinfo_t *src)
{
    return psyco_generic_call(po, _PyLong_Copy, CF_LONG, "v", src);
}

static vinfo_t *
long_neg(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *w_v, *x;
    switch (PsycoLong_MediumValue(po, v, &w_v)) {
        case 1:
            break;
        case 0:
            return made_long(po, psyco_generic_call(
                                     po, PyLong_Type.tp_as_number->nb_negative,
                                     CF_LONG, "v", v));
        default:
            return NULL;
    }
    /* in [-1073741823, 1073741823]: no overflow */
    x = integer_neg(po, w_v, false);
    vinfo_decref(w_v, po);
    return x != NULL ? PsycoLong_FROM_WORD(x) : NULL;
}

static vinfo_t *
long_long(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp_v = Psyco_NeedType(po, v);
    if (tp_v == NULL)
        return NULL;
    if (tp_v == &PyLong_Type) {
        vinfo_incref(v);
        return v;
    }
    return _PsycoLong_Copy(po, v);
}

static vinfo_t *
long_abs(PsycoObject *po, vinfo_t *v)
{
    condition_code_t cc;
    vinfo_t *sign = PsycoLong_Sign(po, v);
    if (sign == NULL)
        return NULL;
    cc = integer_cmp_i(po, sign, 0, Py_LT);
    vinfo_decref(sign, po);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc))
        return made_long(po, long_neg(po, v));
    return made_long(po, long_long(po, v));
}

/* whether a word read by PsycoLong_Word is known to be one digit: only a
   constant's */
static bool
word_is_medium(vinfo_t *w)
{
    long c;
    if (!is_compiletime(w->source))
        return false;
    c = CompileTime_Get(w->source)->value;
    return -PyLong_MASK <= c && c <= PyLong_MASK;
}

/* + - * of two words: of two medium ints the result fits in a word; where
   either may be wider, an overflow is tested, and only then is the result
   the slot's. 'slot' is the whole operation for the others, and 'cf' its
   flags */
static vinfo_t *
long_binop(PsycoObject *po, vinfo_t *a, vinfo_t *b, binaryfunc slot, int cf,
           vinfo_t *(*op)(PsycoObject *, vinfo_t *, vinfo_t *, bool))
{
    vinfo_t *w_a, *w_b, *x;
    bool ovf;
    if (!check_binop(po, a, b, &x))
        return x;
    switch (PsycoLong_Word(po, a, &w_a)) {
        case 1:
            break;
        case 0:
            return made_long(po, psyco_generic_call(po, slot, cf, "vv", a, b));
        default:
            return NULL;
    }
    switch (PsycoLong_Word(po, b, &w_b)) {
        case 1:
            break;
        case 0:
            x = made_long(po, psyco_generic_call(po, slot, cf, "vv", a, b));
            vinfo_decref(w_a, po);
            return x;
        default:
            vinfo_decref(w_a, po);
            return NULL;
    }
    ovf = !word_is_medium(w_a) || !word_is_medium(w_b);
    x = op(po, w_a, w_b, ovf);
    vinfo_decref(w_a, po);
    vinfo_decref(w_b, po);
    if (x != NULL)
        return PsycoLong_FROM_WORD(x);
    if (!ovf || PycException_Occurred(po))
        return NULL;
    /* on the path where it overflows */
    return made_long(po, psyco_generic_call(po, slot, cf, "vv", a, b));
}

static vinfo_t *
long_add(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    /* of medium ints in [-2147483646, 2147483646]: no overflow */
    return long_binop(po, a, b, PyLong_Type.tp_as_number->nb_add, CF_LONG,
                      integer_add);
}

static vinfo_t *
long_sub(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    /* of medium ints in [-2147483646, 2147483646]: no overflow */
    return long_binop(po, a, b, PyLong_Type.tp_as_number->nb_subtract, CF_LONG,
                      integer_sub);
}

static vinfo_t *
long_mul(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    /* of medium ints in [-1152921502459363329, 1152921502459363329]: no
       overflow */
    return long_binop(po, a, b, PyLong_Type.tp_as_number->nb_multiply,
                      CfCommonNewRefPyObject, integer_mul);
}

static vinfo_t *
long_bool(PsycoObject *po, vinfo_t *v)
{
    condition_code_t cc;
    vinfo_t *sign = PsycoLong_Sign(po, v);
    if (sign == NULL)
        return NULL;
    cc = integer_non_null(po, sign);
    vinfo_decref(sign, po);
    if (cc == CC_ERROR)
        return NULL;
    return psyco_vinfo_condition(po, cc);
}

static vinfo_t *
long_float(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *result = PsycoLong_AsDouble(po, v);
    if (result == NULL)
        return NULL;
    return PsycoFloat_FROM_DOUBLE(result);
}

static vinfo_t *
long_invert(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *w_v, *x, *y;
    switch (PsycoLong_MediumValue(po, v, &w_v)) {
        case 1:
            break;
        case 0:
            return made_long(
                po, psyco_generic_call(po, PyLong_Type.tp_as_number->nb_invert,
                                       CF_LONG, "v", v));
        default:
            return NULL;
    }
    /* in [-1073741822, 1073741824]: no overflow */
    x = integer_add_i(po, w_v, 1, false);
    vinfo_decref(w_v, po);
    if (x == NULL)
        return NULL;
    /* in [-1073741824, 1073741822]: no overflow */
    y = integer_neg(po, x, false);
    vinfo_decref(x, po);
    return y != NULL ? PsycoLong_FROM_WORD(y) : NULL;
}

static vinfo_t *
long_pow(PsycoObject *po, vinfo_t *v, vinfo_t *w, vinfo_t *x)
{
    /* an int to the power of 2 is its square, as an int */
    if (psyco_knowntobe(x, (long)Py_None) && is_compiletime(w->source)) {
        PyObject *exponent = (PyObject *)CompileTime_Get(w->source)->value;
        int overflow;
        if (PyLong_CheckExact(exponent) &&
            PyLong_AsLongAndOverflow(exponent, &overflow) == 2) {
            PyTypeObject *tp = Psyco_NeedType(po, v);
            if (tp == NULL)
                return NULL;
            if ((tp->tp_flags & Py_TPFLAGS_LONG_SUBCLASS) != 0)
                return long_mul(po, v, v);
        }
    }
    return psyco_generic_call(po, PyLong_Type.tp_as_number->nb_power,
                              CfCommonCheckNotImplemented, "vvv", v, w, x);
}

/* both words within 2**53 of zero and the divisor not zero: their doubles
   are exact, so dividing those rounds correctly, as long_true_divide's
   fast path does. 1 with the double in *px, 0 if not, -1 on error */
static int
true_divide_words(PsycoObject *po, vinfo_t *v, vinfo_t *w, vinfo_t *a,
                  vinfo_t *b, vinfo_t **px)
{
    vinfo_t *da, *db;
    condition_code_t cc = word_exact_as_double(po, a);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_t(po, cc))
        return 0;
    cc = word_exact_as_double(po, b);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_t(po, cc))
        return 0;
    cc = integer_cmp_i(po, b, 0, Py_NE);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_t(po, cc))
        return 0;
    if (is_compiletime(a->source) && is_compiletime(b->source)) {
        double q = (double)CompileTime_Get(a->source)->value /
                   (double)CompileTime_Get(b->source)->value;
        long bits;
        memcpy(&bits, &q, sizeof(bits));
        *px = vinfo_new(CompileTime_New(bits));
        return 1;
    }
    da = PsycoLong_AsDouble(po, v);
    if (da == NULL)
        return -1;
    db = PsycoLong_AsDouble(po, w);
    if (db == NULL) {
        vinfo_decref(da, po);
        return -1;
    }
    *px = psyco_float_op(po, FLOAT_OP_DIV, da, db);
    vinfo_decref(da, po);
    vinfo_decref(db, po);
    return 1;
}

static vinfo_t *
long_true_divide(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    vinfo_t *x, *a, *b;
    int r;
    if (!check_binop(po, v, w, &x))
        return x;
    r = PsycoLong_Word(po, v, &a);
    if (r < 0)
        return NULL;
    if (r > 0) {
        r = PsycoLong_Word(po, w, &b);
        if (r > 0) {
            r = true_divide_words(po, v, w, a, b, &x);
            vinfo_decref(b, po);
        }
        vinfo_decref(a, po);
        if (r < 0)
            return NULL;
        if (r > 0)
            return PsycoFloat_FROM_DOUBLE(x);
    }
    x = psyco_generic_call(po, PyLong_Type.tp_as_number->nb_true_divide,
                           CfCommonCheckNotImplemented, "vv", v, w);
    if (x != NULL && !IS_NOTIMPLEMENTED(x)) {
        /* CPython's int division always makes a new float */
        Psyco_AssertType(po, x, &PyFloat_Type);
        x = PsycoFloat_TakeFresh(po, x);
    }
    return x;
}

/* long_hash: a one-digit int hashes to its value, but -1 to -2 (-1 means
   an error) */
static long
cimpl_long_hash1(long v)
{
    return v == -1 ? -2 : v;
}

static vinfo_t *
plong_hash(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *a, *x;
    int r;
    if (PsycoLong_IsId(v)) {
        /* an address, below the hash modulus: its own hash */
        vinfo_incref(v->array->items[iLONG_VALUE]);
        return v->array->items[iLONG_VALUE];
    }
    r = plong_medium_value(po, v, &a);
    if (r < 0)
        return NULL;
    if (r == 0)
        return psyco_generic_call(po, PyLong_Type.tp_hash,
                                  CfReturnTypeLong | CfPyErrIfMinus1, "v", v);
    x = psyco_generic_call(po, cimpl_long_hash1, CfPure | CfReturnTypeLong,
                           "v", a);
    vinfo_decref(a, po);
    return x;
}

/* long_richcompare: for one-digit ints and virtual ints' words,
   long_compare is the comparison of their values */
static vinfo_t *
plong_richcompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    vinfo_t *a, *b;
    condition_code_t cc;
    int r = both_longs(po, v, w);
    if (r < 0)
        return NULL;
    if (r == 0)
        return psyco_vi_NotImplemented();

    r = PsycoLong_Word(po, v, &a);
    if (r < 0)
        return NULL;
    if (r > 0) {
        r = PsycoLong_Word(po, w, &b);
        if (r <= 0)
            vinfo_decref(a, po);
        if (r < 0)
            return NULL;
    }
    if (r == 0)
        return psyco_generic_call(po, PyLong_Type.tp_richcompare,
                                  CfCommonNewRefPyObject, "vvl", v, w,
                                  (long)op);
    cc = integer_cmp(po, a, b, op);
    vinfo_decref(b, po);
    vinfo_decref(a, po);
    if (cc == CC_ERROR)
        return NULL;
    return PsycoBool_FromCondition(po, cc);
}

/* & | ^ << >> on one-digit ints as word operations. Hand-written: 3.7's
   long_and etc. work on digit arrays with no one-digit fast path, but
   3.12's long_and/long_or/long_xor have one (_PyLong_IsCompact), which
   the word representation could translate there. & | ^ are exact on any
   two's-complement words, so a virtual int is its whole word and a real
   one may have two digits (bitop_word). A word
   shift has Python's meaning for >> (a count of 64 or more gives the
   sign, a negative one raises ValueError, as integer_rshift does), on any
   word; for << the count must be at most 32 and the value one digit,
   which keeps the result inside a word. */
enum { OP_AND, OP_OR, OP_XOR, OP_LSHIFT, OP_RSHIFT };

/* An int as a word in *pw, for operations exact on any word (& | ^, the
   left side of >>, compares, and + - * with their overflow test): a
   virtual int's or a run-time int's kept word, a constant's value if it
   fits, or a run-time int's where it fits: up to two digits read inline
   with no split, more by a C call; kept as its word (whoever wants one
   digit range-tests a kept word). 1; 0 if it doesn't fit (the caller falls
   back); -1 on error or promotion. */
/* a run-time int of more than two digits as a word, or LONG_MIN where it
   doesn't fit (LONG_MIN itself is one too: it goes the slow way) */
static long
cimpl_long_wide_word(PyObject *v)
{
    int overflow;
    long x = PyLong_AsLongAndOverflow(v, &overflow);
    return overflow != 0 ? LONG_MIN : x;
}

/* whole_word of a run-time int of more than two digits: a C call, rarely
   reached, and kept as its word as whole_word keeps one */
static int
wide_word(PsycoObject *po, vinfo_t *v, vinfo_t **pw)
{
    condition_code_t cc;
    vinfo_t *w = psyco_generic_call(po, cimpl_long_wide_word,
                                    CfPure | CfReturnTypeLong, "v", v);
    if (w == NULL)
        return -1;
    cc = integer_cmp_i(po, w, LONG_MIN, Py_NE);
    if (cc == CC_ERROR) {
        vinfo_decref(w, po);
        return -1;
    }
    if (!runtime_condition_t(po, cc)) {
        vinfo_decref(w, po);
        return 0;
    }
    vinfo_incref(w);
    vinfo_setitem(po, v, iLONG_VALUE, w);
    *pw = w;
    return 1;
}

static int
whole_word(PsycoObject *po, vinfo_t *v, vinfo_t **pw)
{
    vinfo_t *size, *w;
    condition_code_t cc;
    int r;
    if (!id_made_plain(po, v))
        return -1;
    w = PsycoLong_IsVirtual(v) || is_runtime(v->source)
            ? vinfo_getitem(v, iLONG_VALUE)
            : NULL;
    if (w != NULL) {
        vinfo_incref(w);
        *pw = w;
        return 1;
    }
    if (is_compiletime(v->source)) {
        int overflow;
        long value = PyLong_AsLongAndOverflow(
            (PyObject *)CompileTime_Get(v->source)->value, &overflow);
        if (overflow != 0)
            return 0;
        *pw = vinfo_new(CompileTime_New(value));
        return 1;
    }
    /* one digit, the common case, on a path of its own: two cost more to
       read */
    r = read_medium_value(po, v, pw);
    if (r != 0) {
        if (r == 1) {
            vinfo_incref(*pw);
            vinfo_setitem(po, v, iLONG_VALUE, *pw);
        }
        return r;
    }
    cc = PsycoLong_SizeWithin(po, v, 2);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_t(po, cc))
        return wide_word(po, v, pw);
#if LE_HAS_LONG_VALUE
    size = psyco_get_const(po, v, LONG_lv_tag);
#else
    size = psyco_get_const(po, v, LONG_ob_size);
#endif
    if (size == NULL)
        return -1;
    if (!is_runtime(size->source))
        return plong_medium_value(po, v, pw);
    *pw = psyco_long_two_digits(po, v, size);
    if (*pw == NULL)
        return -1;
    vinfo_incref(*pw);
    vinfo_setitem(po, v, iLONG_VALUE, *pw);
    return 1;
}

static vinfo_t *
plong_bitop(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op, void *slot)
{
    vinfo_t *a, *b, *x = NULL;
    int r = both_longs(po, v, w);
    if (r <= 0)
        return r < 0 ? NULL : psyco_vi_NotImplemented();
    r = op == OP_LSHIFT ? plong_medium_value(po, v, &a)
                        : whole_word(po, v, &a);
    if (r <= 0)
        return r < 0 ? NULL : plong_fallback2(po, slot, v, w);
    r = op == OP_LSHIFT || op == OP_RSHIFT ? plong_medium_value(po, w, &b)
                                           : whole_word(po, w, &b);
    if (r <= 0) {
        vinfo_decref(a, po);
        return r < 0 ? NULL : plong_fallback2(po, slot, v, w);
    }
    if (op == OP_LSHIFT) {
        condition_code_t cc =
            integer_cmp_i(po, b, 32, Py_LE | COMPARE_UNSIGNED);
        if (cc == CC_ERROR)
            goto done;
        if (!runtime_condition_t(po, cc)) {
            x = plong_fallback2(po, slot, v, w);
            goto done;
        }
    }
    switch (op) {
        case OP_AND:
            x = integer_and(po, a, b);
            break;
        case OP_OR:
            x = integer_or(po, a, b);
            break;
        case OP_XOR:
            x = integer_xor(po, a, b);
            break;
        case OP_LSHIFT:
            x = integer_lshift(po, a, b);
            break;
        default:
            x = integer_rshift(po, a, b);
            break;
    }
    if (x != NULL)
        x = PsycoLong_FROM_WORD(x);
done:
    vinfo_decref(a, po);
    vinfo_decref(b, po);
    return x;
}

#define BITOP(name, op, slotname)                                             \
    static vinfo_t *name(PsycoObject *po, vinfo_t *v, vinfo_t *w)             \
    {                                                                         \
        return plong_bitop(po, v, w, op, PyLong_Type.tp_as_number->slotname); \
    }
BITOP(plong_and, OP_AND, nb_and)
BITOP(plong_or, OP_OR, nb_or)
BITOP(plong_xor, OP_XOR, nb_xor)
BITOP(plong_lshift, OP_LSHIFT, nb_lshift)
BITOP(plong_rshift, OP_RSHIFT, nb_rshift)
#undef BITOP

/* // and % on words with Python's floor rounding (l_divmod): a constant
   positive power-of-two divisor is an arithmetic shift or a mask, any
   other divisor an idiv with the rounding fixed after it. A zero divisor,
   and -1 under the least word (the processor traps on both, and the
   quotient wants a big int), go to the real slot. 3.7's fast_floor_div
   and fast_mod need exactly one digit each and so are the same thing. */
static long
floor_div_known(long a, long b)
{
    long q = a / b;
    if (a % b != 0 && (a < 0) != (b < 0))
        q--;
    return q;
}

static long
floor_mod_known(long a, long b)
{
    long m = a % b;
    if (m != 0 && (m < 0) != (b < 0))
        m += b;
    return m;
}

/* false where word 'w' may be LONG_MIN */
static bool
word_above_min(vinfo_t *w)
{
    return is_nonneg(w->source) ||
           (is_compiletime(w->source) &&
            CompileTime_Get(w->source)->value != LONG_MIN);
}

/* the quotient and/or remainder of two words (*pq, *pm may be NULL when
   not wanted): 1, 0 if the slot must do it (it raises for a zero
   divisor), -1 on error */
static int
floor_divmod_words(PsycoObject *po, vinfo_t *a, vinfo_t *b, vinfo_t **pq,
                   vinfo_t **pm)
{
    condition_code_t cc;
    if (is_compiletime(b->source) && CompileTime_Get(b->source)->value > 0 &&
        (CompileTime_Get(b->source)->value &
         (CompileTime_Get(b->source)->value - 1)) == 0) {
        long d = CompileTime_Get(b->source)->value;
        int k = 0;
        while ((1L << k) != d) k++;
        if (pq != NULL && (*pq = integer_rshift_i(po, a, k)) == NULL)
            return -1;
        if (pm != NULL) {
            vinfo_t *mask = vinfo_new(CompileTime_New(d - 1));
            *pm = integer_and(po, a, mask);
            vinfo_decref(mask, po);
            if (*pm == NULL) {
                if (pq != NULL)
                    vinfo_decref(*pq, po);
                return -1;
            }
        }
        return 1;
    }
    cc = integer_cmp_i(po, b, 0, Py_NE);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_t(po, cc))
        return 0;
    if (!word_above_min(a) &&
        !(is_compiletime(b->source) &&
          CompileTime_Get(b->source)->value != -1) &&
        !is_nonneg(b->source)) {
        /* LONG_MIN // -1: the test is on whichever isn't known */
        cc = is_compiletime(a->source) ? integer_cmp_i(po, b, -1, Py_NE)
                                       : integer_cmp_i(po, a, LONG_MIN, Py_NE);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_t(po, cc))
            return 0;
    }
    if (is_compiletime(a->source) && is_compiletime(b->source)) {
        long x = CompileTime_Get(a->source)->value;
        long y = CompileTime_Get(b->source)->value;
        if (pq != NULL)
            *pq = vinfo_new(CompileTime_New(floor_div_known(x, y)));
        if (pm != NULL)
            *pm = vinfo_new(CompileTime_New(floor_mod_known(x, y)));
        return 1;
    }
    psyco_int_floor_divmod(po, a, b, pq, pm);
    return 1;
}

/* the real slot; divmod's returns a tuple, not an int */
static vinfo_t *
divmod_fallback(PsycoObject *po, int which, void *slot, vinfo_t *v, vinfo_t *w)
{
    if (which == 2)
        return psyco_generic_call(po, slot, CfCommonNewRefPyObject, "vv", v,
                                  w);
    return plong_fallback2(po, slot, v, w);
}

/* which: 0 //, 1 %, 2 divmod() */
static vinfo_t *
plong_divmod_op(PsycoObject *po, vinfo_t *v, vinfo_t *w, int which, void *slot)
{
    vinfo_t *a, *b, *q = NULL, *m = NULL, *x = NULL;
    int r = both_longs(po, v, w);
    if (r <= 0)
        return r < 0 ? NULL : psyco_vi_NotImplemented();
    r = PsycoLong_Word(po, w, &b);
    if (r <= 0)
        return r < 0 ? NULL : divmod_fallback(po, which, slot, v, w);
    r = PsycoLong_Word(po, v, &a);
    if (r <= 0) {
        vinfo_decref(b, po);
        return r < 0 ? NULL : divmod_fallback(po, which, slot, v, w);
    }
    r = floor_divmod_words(po, a, b, which != 1 ? &q : NULL,
                           which != 0 ? &m : NULL);
    if (r == 0)
        x = divmod_fallback(po, which, slot, v, w);
    else if (r > 0) {
        if (which == 0)
            x = PsycoLong_FROM_WORD(q);
        else if (which == 1)
            x = PsycoLong_FROM_WORD(m);
        else {
            vinfo_t *items[2];
            items[0] = PsycoLong_FROM_WORD(q);
            items[1] = PsycoLong_FROM_WORD(m);
            x = PsycoTuple_New(2, items);
            vinfo_decref(items[0], po);
            vinfo_decref(items[1], po);
        }
    }
    vinfo_decref(a, po);
    vinfo_decref(b, po);
    return x;
}

static vinfo_t *
plong_div(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    return plong_divmod_op(po, v, w, 0,
                           PyLong_Type.tp_as_number->nb_floor_divide);
}

static vinfo_t *
plong_mod(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    return plong_divmod_op(po, v, w, 1,
                           PyLong_Type.tp_as_number->nb_remainder);
}

static vinfo_t *
plong_divmod(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    return plong_divmod_op(po, v, w, 2, PyLong_Type.tp_as_number->nb_divmod);
}

/* an int operation on an id int (above) */
static vinfo_t *
id_view(vinfo_t *v)
{
    if (!PsycoLong_IsId(v)) {
        vinfo_incref(v);
        return v;
    }
    vinfo_incref(v->array->items[iLONG_VALUE]);
    return PsycoLong_FROM_WORD(v->array->items[iLONG_VALUE]);
}

/* arithmetic on an id int is an escape */
static vinfo_t *
id_binop(PsycoObject *po, vinfo_t *a, vinfo_t *b,
         vinfo_t *(*op)(PsycoObject *, vinfo_t *, vinfo_t *))
{
    if (!id_made_plain(po, a) || !id_made_plain(po, b))
        return NULL;
    return op(po, a, b);
}

#define ID_BINOP(name, op)                                        \
    static vinfo_t *name(PsycoObject *po, vinfo_t *a, vinfo_t *b) \
    {                                                             \
        return id_binop(po, a, b, op);                            \
    }
ID_BINOP(id_add, long_add)
ID_BINOP(id_sub, long_sub)
ID_BINOP(id_mul, long_mul)
ID_BINOP(id_and, plong_and)
ID_BINOP(id_or, plong_or)
ID_BINOP(id_xor, plong_xor)
ID_BINOP(id_lshift, plong_lshift)
ID_BINOP(id_rshift, plong_rshift)
ID_BINOP(id_div, plong_div)
ID_BINOP(id_mod, plong_mod)

/* compared, an id int is its address */
static vinfo_t *
id_richcompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    vinfo_t *vv, *vw, *r;
    if (!PsycoLong_IsId(v) && !PsycoLong_IsId(w))
        return plong_richcompare(po, v, w, op);
    vv = id_view(v);
    vw = id_view(w);
    r = plong_richcompare(po, vv, vw, op);
    vinfo_decref(vw, po);
    vinfo_decref(vv, po);
    return r;
}

INITIALIZATIONFN
void
psy_longobject_init(void)
{
    PyNumberMethods *m = PyLong_Type.tp_as_number;

    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_absolute, long_abs);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_add, id_add);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_bool, long_bool);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_float, long_float);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_invert, long_invert);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_positive, long_long);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_multiply, id_mul);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_negative, long_neg);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_power, long_pow);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_subtract, id_sub);
    Psyco_DefineMeta(PyLong_Type.tp_as_number->nb_true_divide,
                     long_true_divide);
    find_small_ints();
    Psyco_DefineMeta(m->nb_remainder, id_mod);
    Psyco_DefineMeta(m->nb_lshift, id_lshift);
    Psyco_DefineMeta(m->nb_rshift, id_rshift);
    Psyco_DefineMeta(m->nb_and, id_and);
    Psyco_DefineMeta(m->nb_xor, id_xor);
    Psyco_DefineMeta(m->nb_or, id_or);
    Psyco_DefineMeta(m->nb_floor_divide, id_div);
    Psyco_DefineMeta(m->nb_divmod, plong_divmod);
    Psyco_DefineMeta(PyLong_Type.tp_richcompare, id_richcompare);
    Psyco_DefineMeta(PyLong_Type.tp_hash, plong_hash);

    INIT_SVIRTUAL(psyco_computed_long, compute_long, direct_compute_long, 0, 0,
                  0);
    INIT_SVIRTUAL(psyco_computed_bool, compute_bool, direct_compute_bool, 0, 0,
                  0);
    INIT_SVIRTUAL(psyco_computed_id, compute_id, direct_compute_id,
                  1L << iID_CELL, 0, 0);
}
