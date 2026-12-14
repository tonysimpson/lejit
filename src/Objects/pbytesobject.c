#include "pbytesobject.h"
#include "pabstract.h"
#include "pboolobject.h"
#include "piterobject.h"
#include "plongobject.h"
#include "punicodeobject.h"
#include "psliceobject.h"
#include "../psyfunc.h"
#include "../Python/pycheader.h"
#include "../initialize.h"

/* unsigned, as a bytes' items are 0 to 255; ob_sval is of char */
#define BYTES_sval FREAD_AS(unsigned char, DEF_ITEMS(PyBytesObject, ob_sval))
/* ob_sval, 8-aligned and ended by a 0 byte, as PsycoWords_Eq needs */
#define BYTES_DATA ((long)offsetof(PyBytesObject, ob_sval))
_Static_assert(offsetof(PyBytesObject, ob_sval) % 8 == 0,
               "LeJIT: PyBytesObject.ob_sval is not 8-aligned");

static binaryfunc bytes_subscript;

/* bytes_subscript's slice case with step 1, after PySlice_Unpack */
static PyObject *
cimpl_bytes_slice(PyObject *self, Py_ssize_t start, Py_ssize_t stop)
{
    Py_ssize_t slicelength =
        PySlice_AdjustIndices(PyBytes_GET_SIZE(self), &start, &stop, 1);
    if (slicelength <= 0)
        return PyBytes_FromStringAndSize("", 0);
    if (start == 0 && slicelength == PyBytes_GET_SIZE(self) &&
        PyBytes_CheckExact(self)) {
        Py_INCREF(self);
        return self;
    }
    return PyBytes_FromStringAndSize(PyBytes_AS_STRING(self) + start,
                                     slicelength);
}

/* bytes_subscript: an int index gives the byte as a virtual int, a virtual
   slice is cimpl_bytes_slice (folding for a constant exact bytes); anything
   else in C */
static vinfo_t *
pbytes_subscript(PsycoObject *po, vinfo_t *v, vinfo_t *key)
{
    vinfo_t *i, *j, *vlen, *r;
    condition_code_t cc;
    PyTypeObject *ktp = Psyco_NeedType(po, key);
    if (ktp == NULL)
        return NULL;
    if (ktp == &PySlice_Type) {
        switch (PsycoSlice_Unpack(po, key, &i, &j)) {
            case -1:
                return NULL;
            case 1:
                r = psyco_generic_call(
                    po, cimpl_bytes_slice,
                    CfCommonNewRefPyObject |
                        (Psyco_KnownType(v) == &PyBytes_Type ? CfPure : 0),
                    "vvv", v, i, j);
                vinfo_decref(j, po);
                vinfo_decref(i, po);
                if (r != NULL && !is_compiletime(r->source))
                    Psyco_AssertType(po, r, &PyBytes_Type);
                return r;
        }
    }
    if (!PyType_IsSubtype(ktp, &PyLong_Type))
        return psyco_generic_call(po, bytes_subscript, CfCommonNewRefPyObject,
                                  "vv", v, key);
    i = PsycoNumber_AsSsize_t(po, key, PyExc_IndexError);
    if (i == NULL)
        return NULL;
    vlen = psyco_get_const(po, v, FIX_size);
    if (vlen == NULL)
        goto fail;
    cc = integer_cmp_i(po, i, 0, Py_LT);
    if (cc == CC_ERROR)
        goto fail;
    if (runtime_condition_f(po, cc)) {
        vinfo_t *j = integer_add(po, i, vlen, false);
        vinfo_decref(i, po);
        if (j == NULL)
            return NULL;
        i = j;
    }
    else
        assert_nonneg(i);
    cc = integer_cmp(po, i, vlen, Py_GE | COMPARE_UNSIGNED);
    if (cc == CC_ERROR)
        goto fail;
    if (runtime_condition_f(po, cc)) {
        PycException_SetString(po, PyExc_IndexError, LE_MSG_BYTES_INDEX_RANGE);
        goto fail;
    }
    r = psyco_get_field_array(po, v, BYTES_sval, i);
    vinfo_decref(i, po);
    if (r == NULL)
        return NULL;
    return PsycoLong_FROM_LONG(po, r);

fail:
    vinfo_decref(i, po);
    return NULL;
}

/* a constant exact bytes, or NULL */
static PyObject *
const_bytes(vinfo_t *v)
{
    PyObject *o;
    if (!is_compiletime(v->source))
        return NULL;
    o = (PyObject *)CompileTime_Get(v->source)->value;
    return o != NULL && PyBytes_CheckExact(o) ? o : NULL;
}

static bool
exact_runtime(vinfo_t *v)
{
    return is_runtime(v->source) && Psyco_KnownType(v) == &PyBytes_Type;
}

/* bytes_compare_eq, for any two bytes */
static int
cimpl_bytes_eq(PyObject *a, PyObject *b)
{
    return a == b || (Py_SIZE(a) == Py_SIZE(b) &&
                      memcmp(PyBytes_AS_STRING(a), PyBytes_AS_STRING(b),
                             Py_SIZE(a)) == 0);
}

/* bytes_richcompare's ordering of two bytes: 1 or 0, -1 on an error */
static int
cimpl_bytes_order(PyObject *a, PyObject *b, long op)
{
    PyObject *r = PyBytes_Type.tp_richcompare(a, b, (int)op);
    int c;
    if (r == NULL)
        return -1;
    c = r == Py_True;
    Py_DECREF(r);
    return c;
}

static condition_code_t
eq_call(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    condition_code_t cc;
    vinfo_t *x = psyco_generic_call(
        po, cimpl_bytes_eq, CfPure | CfReturnTypeInt | CfNoPython | CfNoBlock,
        "vv", v, w);
    if (x == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, x);
    vinfo_decref(x, po);
    return cc;
}

/* v == w for two bytes: against a short constant, the length and one or
   two words at once (PsycoWords_Eq); two run-time exact bytes, the same
   object, then the lengths, then memcmp */
static condition_code_t
bytes_eq(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    PyObject *k;
    vinfo_t *lv, *lw;
    condition_code_t cc;
    if (const_bytes(v) != NULL) {
        vinfo_t *t = v;
        v = w;
        w = t;
    }
    k = const_bytes(w);
    if (!exact_runtime(v))
        return eq_call(po, v, w);
    if (k != NULL) {
        if (PyBytes_GET_SIZE(k) > EQ_WORDS_MAX)
            return eq_call(po, v, w);
        lv = psyco_get_const(po, v, FIX_size);
        if (lv == NULL)
            return CC_ERROR;
        return PsycoWords_Eq(po, v, lv, BYTES_DATA, PyBytes_AS_STRING(k),
                             PyBytes_GET_SIZE(k), PyBytes_GET_SIZE(k));
    }
    if (!exact_runtime(w))
        return eq_call(po, v, w);
    cc = integer_cmp(po, v, w, Py_EQ);
    if (cc == CC_ERROR)
        return CC_ERROR;
    if (runtime_condition_f(po, cc))
        return CC_ALWAYS_TRUE;
    lv = psyco_get_const(po, v, FIX_size);
    lw = lv == NULL ? NULL : psyco_get_const(po, w, FIX_size);
    if (lw == NULL)
        return CC_ERROR;
    cc = integer_cmp(po, lv, lw, Py_NE);
    if (cc == CC_ERROR)
        return CC_ERROR;
    if (runtime_condition_f(po, cc))
        return CC_ALWAYS_FALSE;
    return eq_call(po, v, w);
}

/* bytes_richcompare: of two bytes a known bool, two constants folded;
   anything else (which may warn, under -b) the C slot */
static vinfo_t *
pbytes_richcompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    PyTypeObject *vtp = Psyco_KnownType(v), *wtp = Psyco_KnownType(w);
    condition_code_t cc;
    vinfo_t *x;
    if (vtp == NULL || wtp == NULL || !PyType_IsSubtype(vtp, &PyBytes_Type) ||
        !PyType_IsSubtype(wtp, &PyBytes_Type))
        return psyco_generic_call(po, PyBytes_Type.tp_richcompare,
                                  CfCommonCheckNotImplemented, "vvl", v, w,
                                  (long)op);
    if (is_compiletime(v->source) && is_compiletime(w->source)) {
        PyObject *r = PyBytes_Type.tp_richcompare(
            (PyObject *)CompileTime_Get(v->source)->value,
            (PyObject *)CompileTime_Get(w->source)->value, op);
        if (r == NULL) {
            psyco_virtualize_exception(po);
            return NULL;
        }
        cc = r == Py_True ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
        Py_DECREF(r);
        return PsycoBool_FromCondition(po, cc);
    }
    if (op == Py_EQ || op == Py_NE) {
        cc = bytes_eq(po, v, w);
        if (cc != CC_ERROR && op == Py_NE)
            cc = INVERT_CC(cc);
    }
    else {
        x = psyco_generic_call(po, cimpl_bytes_order,
                               CfCommonIntBoolOrError | CfNoPython | CfNoBlock,
                               "vvl", v, w, (long)op);
        if (x == NULL)
            return NULL;
        cc = integer_non_null(po, x);
        vinfo_decref(x, po);
    }
    if (cc == CC_ERROR)
        return NULL;
    return PsycoBool_FromCondition(po, cc);
}

/* _Py_bytes_contains of an int in range(256) */
static int
cimpl_bytes_has(PyObject *b, long c)
{
    return memchr(PyBytes_AS_STRING(b), (int)c, PyBytes_GET_SIZE(b)) != NULL;
}

/* bytes_contains: an int x of a word in range(256) in an exact bytes is
   memchr, or for a constant bytes a test of x (PsycoCode_In); anything
   else, and an int out of range, which raises, the C slot */
static vinfo_t *
pbytes_contains(PsycoObject *po, vinfo_t *b, vinfo_t *x)
{
    vinfo_t *w, *r;
    condition_code_t cc;
    PyObject *k = const_bytes(b);
    PyTypeObject *tp = Psyco_KnownType(x);
    if ((k != NULL || exact_runtime(b)) && tp == &PyLong_Type)
        switch (PsycoLong_Word(po, x, &w)) {
            case -1:
                return NULL;
            case 1:
                cc = integer_cmp_i(po, w, 256, Py_LT | COMPARE_UNSIGNED);
                if (cc == CC_ERROR || !runtime_condition_t(po, cc)) {
                    vinfo_decref(w, po);
                    if (cc == CC_ERROR)
                        return NULL;
                    break;
                }
                r = NULL;
                if (k != NULL) {
                    Py_UCS4 cps[256];
                    char seen[256] = {0};
                    Py_ssize_t n = 0, i;
                    for (i = 0; i < PyBytes_GET_SIZE(k); i++)
                        seen[(unsigned char)PyBytes_AS_STRING(k)[i]] = 1;
                    for (i = 0; i < 256; i++)
                        if (seen[i])
                            cps[n++] = (Py_UCS4)i;
                    r = PsycoCode_In(po, w, cps, n);
                    if (r == NULL) {
                        vinfo_decref(w, po);
                        return NULL;
                    }
                }
                if (r == NULL || r == (vinfo_t *)1)
                    r = psyco_generic_call(
                        po, cimpl_bytes_has,
                        CfPure | CfReturnTypeInt | CfNoPython | CfNoBlock,
                        "vv", b, w);
                vinfo_decref(w, po);
                return r;
        }
    return psyco_generic_call(po, PyBytes_Type.tp_as_sequence->sq_contains,
                              CfCommonIntBoolOrError, "vv", b, x);
}

/* bytes_iter: a virtual iterator over an exact bytes */
static getiterfunc bytes_iter;

static vinfo_t *
pbytes_iter(PsycoObject *po, vinfo_t *b)
{
    if (const_bytes(b) != NULL || exact_runtime(b))
        return PsycoBytesIter_New(po, b);
    return psyco_generic_call(po, bytes_iter, CfCommonNewRefPyObject, "v", b);
}

/* striter_next: the byte as a virtual int, ending at the size */
DEFINEFN int
PsycoBytes_IterItem(PsycoObject *po, vinfo_t *seq, vinfo_t *index, vinfo_t **r)
{
    vinfo_t *len = psyco_get_const(po, seq, FIX_size), *c;
    condition_code_t cc;
    if (len == NULL)
        return -1;
    cc = integer_cmp(po, index, len, Py_GE | COMPARE_UNSIGNED);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return 0;
    c = psyco_get_field_array(po, seq, BYTES_sval, index);
    if (c == NULL)
        return -1;
    *r = PsycoLong_FROM_LONG(po, c);
    return 1;
}

/* the bytes slots translated from bytesobject.c (sq_length) */
static vinfo_t *
bytes_length(PsycoObject *po, vinfo_t *a)
{
    return psyco_get_field(po, a, FIX_size);
}

INITIALIZATIONFN
void
psy_bytesobject_init(void)
{
    bytes_subscript = PyBytes_Type.tp_as_mapping->mp_subscript;
    Psyco_DefineMeta(PyBytes_Type.tp_as_sequence->sq_length, bytes_length);
    Psyco_DefineMeta(bytes_subscript, pbytes_subscript);
    Psyco_DefineMeta(PyBytes_Type.tp_richcompare, pbytes_richcompare);
    Psyco_DefineMeta(PyBytes_Type.tp_as_sequence->sq_contains,
                     pbytes_contains);
    bytes_iter = PyBytes_Type.tp_iter;
    if (PsycoBytesIter_Known())
        Psyco_DefineMeta(bytes_iter, pbytes_iter);
}
