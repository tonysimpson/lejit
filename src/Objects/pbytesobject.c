#include "pbytesobject.h"
#include "pabstract.h"
#include "pstrbuild.h"
#include "pboolobject.h"
#include "piterobject.h"
#include "plongobject.h"
#include "punicodeobject.h"
#include "psliceobject.h"
#include "../psyfunc.h"
#include "../pycodegen.h"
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

/* A view is a bytes not built yet: 'len' bytes of 'root' (a real exact
   bytes) from 'start'. It is exact bytes and its size is the real one's
   field, so len() and type tests read it as they would the object's; b[i],
   slices, ==, ord() and * read the root. A slice of a view keeps that view as
   'parent' and its own start in it as 'rel'.

   Forced, it is what bytes_subscript gives: the root itself when the
   bounds take all of it, the shared b'' or a cached byte when short, else
   a copy (cimpl_bytes_sub). A view of a view is the parent's slice, the
   parent made first, which keeps 'b[:] is b' for a view b; a parent no one
   else holds is skipped, as no one can compare with it, unless a callee
   shares it (pobject.h:psyco_vshare). Every other read of a field (the
   hash, the bytes through any other meta) forces the view. */
#define iBVIEW_ROOT FIELDS_TOTAL(FIX_size)
#define iBVIEW_START (iBVIEW_ROOT + 1)
#define iBVIEW_PARENT (iBVIEW_ROOT + 2)
#define iBVIEW_REL (iBVIEW_ROOT + 3)
#define BVIEW_TOTAL (iBVIEW_ROOT + 4)

static source_virtual_t psyco_computed_bview, psyco_shared_bview;

static bool
is_bview(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_bview) ||
           v->source == VirtualTime_New(&psyco_shared_bview);
}

/* bytes_subscript's slice of 'len' bytes of exact bytes 'base' from
   'start', in bounds */
static PyObject *
cimpl_bytes_sub(PyObject *base, Py_ssize_t start, Py_ssize_t len)
{
    if (start == 0 && len == PyBytes_GET_SIZE(base)) {
        Py_INCREF(base);
        return base;
    }
    return PyBytes_FromStringAndSize(PyBytes_AS_STRING(base) + start, len);
}

static bool
compute_bview(PsycoObject *po, vinfo_t *v)
{
    vinfo_t **items = v->array->items;
    vinfo_t *parent = items[iBVIEW_PARENT];
    vinfo_t *base = items[iBVIEW_ROOT], *start = items[iBVIEW_START], *r;
    if (parent != NULL && !(is_virtualtime(parent->source) &&
                            !psyco_vshared(parent) && parent->refcount == 1)) {
        if (!compute_vinfo(parent, po))
            return false;
        base = parent;
        start = items[iBVIEW_REL];
    }
    r = psyco_generic_call(po, cimpl_bytes_sub,
                           CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                           "vvv", base, start, items[iFIX_SIZE]);
    if (r == NULL)
        return false;
    /* the size stays: it is the real object's */
    vinfo_array_shrink(po, v, iBVIEW_ROOT);
    vinfo_move(po, v, r);
    return true;
}

static PyObject *
direct_compute_bview(vinfo_t *v, char *data)
{
    vinfo_t *parent = vinfo_getitem(v, iBVIEW_PARENT);
    int real_parent = parent != NULL && !is_virtualtime(parent->source);
    PyObject *base, *r;
    Py_ssize_t start, len;
    len = direct_read_vinfo(vinfo_getitem(v, iFIX_SIZE), data);
    start = direct_read_vinfo(
        vinfo_getitem(v, real_parent ? iBVIEW_REL : iBVIEW_START), data);
    if ((len == -1 || start == -1) && PyErr_Occurred())
        return NULL;
    base = direct_xobj_vinfo(
        vinfo_getitem(v, real_parent ? iBVIEW_PARENT : iBVIEW_ROOT), data);
    if (base == NULL)
        return NULL;
    r = cimpl_bytes_sub(base, start, len);
    Py_DECREF(base);
    return r;
}

/* an exact bytes, real or a view: new references to its root, its start
   there and its size, and the view itself as parent or NULL; false for
   anything else */
static bool
bview_parts(PsycoObject *po, vinfo_t *v, vinfo_t **root, vinfo_t **start,
            vinfo_t **len, vinfo_t **parent)
{
    if (is_bview(v)) {
        vinfo_t **items = v->array->items;
        *root = items[iBVIEW_ROOT];
        *start = items[iBVIEW_START];
        *len = items[iFIX_SIZE];
        *parent = v;
        vinfo_incref(*root);
        vinfo_incref(*start);
        vinfo_incref(*len);
        vinfo_incref(v);
        return true;
    }
    if (Psyco_KnownType(v) != &PyBytes_Type || is_virtualtime(v->source))
        return false;
    /* borrowed */
    *len = psyco_get_const(po, v, FIX_size);
    if (*len == NULL)
        return false;
    vinfo_incref(*len);
    *root = v;
    vinfo_incref(v);
    *start = psyco_vi_Zero();
    *parent = NULL;
    return true;
}

static void
release_bparts(PsycoObject *po, vinfo_t *root, vinfo_t *start, vinfo_t *len,
               vinfo_t *parent)
{
    vinfo_decref(root, po);
    vinfo_decref(start, po);
    vinfo_decref(len, po);
    vinfo_xdecref(parent, po);
}

/* v[i:j] of an exact bytes or a view, as a view; NULL on an error */
static vinfo_t *
bslice_view(PsycoObject *po, vinfo_t *root, vinfo_t *start, vinfo_t *len,
            vinfo_t *parent, vinfo_t *i, vinfo_t *j)
{
    vinfo_t *st, *n, *abs, *v;
    vinfo_t **items;
    if (!PsycoSlice_Bounds(po, len, i, j, &st, &n))
        return NULL;
    abs = integer_add(po, start, st, false);
    if (abs == NULL) {
        vinfo_decref(n, po);
        vinfo_decref(st, po);
        return NULL;
    }
    v = vinfo_new(VirtualTime_New(&psyco_computed_bview));
    v->array = array_new(BVIEW_TOTAL);
    items = v->array->items;
    items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyBytes_Type));
    items[iFIX_SIZE] = n;
    need_reference(po, root);
    vinfo_incref(root);
    items[iBVIEW_ROOT] = root;
    items[iBVIEW_START] = abs;
    if (parent != NULL) {
        vinfo_incref(parent);
        items[iBVIEW_PARENT] = parent;
        items[iBVIEW_REL] = st;
    }
    else
        vinfo_decref(st, po);
    return v;
}

/* bytes_subscript: an int index gives the byte as a virtual int, a step-1
   slice of an exact bytes or a view a view, of any other bytes
   cimpl_bytes_slice (folding for a constant exact bytes); anything else
   in C */
static vinfo_t *
pbytes_subscript(PsycoObject *po, vinfo_t *v, vinfo_t *key)
{
    vinfo_t *i, *j, *vlen, *r, *root, *start, *parent;
    condition_code_t cc;
    PyTypeObject *ktp = Psyco_NeedType(po, key);
    if (ktp == NULL)
        return NULL;
    if (ktp == &PySlice_Type) {
        switch (PsycoSlice_Unpack(po, key, &i, &j)) {
            case -1:
                return NULL;
            case 1:
                if (!(is_compiletime(v->source) && is_compiletime(i->source) &&
                      is_compiletime(j->source)) &&
                    bview_parts(po, v, &root, &start, &vlen, &parent)) {
                    r = bslice_view(po, root, start, vlen, parent, i, j);
                    release_bparts(po, root, start, vlen, parent);
                }
                else if (PycException_Occurred(po))
                    r = NULL;
                else {
                    r = psyco_generic_call(
                        po, cimpl_bytes_slice,
                        CfCommonNewRefPyObject |
                            (Psyco_KnownType(v) == &PyBytes_Type ? CfPure : 0),
                        "vvv", v, i, j);
                    if (r != NULL && !is_compiletime(r->source))
                        Psyco_AssertType(po, r, &PyBytes_Type);
                }
                vinfo_decref(j, po);
                vinfo_decref(i, po);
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
    if (is_bview(v)) {
        vinfo_t *at = integer_add(po, i, v->array->items[iBVIEW_START], false);
        if (at == NULL)
            goto fail;
        assert_nonneg(at);
        r = psyco_get_field_array(po, v->array->items[iBVIEW_ROOT], BYTES_sval,
                                  at);
        vinfo_decref(at, po);
    }
    else
        r = psyco_get_field_array(po, v, BYTES_sval, i);
    vinfo_decref(i, po);
    if (r == NULL)
        return NULL;
    return PsycoLong_FROM_LONG(po, r);

fail:
    vinfo_decref(i, po);
    return NULL;
}

/* bytes_richcompare's == of s[i:i+n] and t[j:j+m], both exact bytes */
static int
cimpl_bviews_eq(PyObject *s, Py_ssize_t i, Py_ssize_t n, PyObject *t,
                Py_ssize_t j, Py_ssize_t m)
{
    return n == m &&
           memcmp(PyBytes_AS_STRING(s) + i, PyBytes_AS_STRING(t) + j, n) == 0;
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

/* v == w for two exact bytes, one a view at least: the roots read */
static condition_code_t
bviews_eq(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    vinfo_t *a[4], *b[4], *x;
    condition_code_t cc;
    if (!bview_parts(po, v, &a[0], &a[1], &a[2], &a[3]))
        return CC_ERROR;
    if (!bview_parts(po, w, &b[0], &b[1], &b[2], &b[3])) {
        release_bparts(po, a[0], a[1], a[2], a[3]);
        return CC_ERROR;
    }
    x = psyco_generic_call(po, cimpl_bviews_eq,
                           CfReturnTypeInt | CfNoPython | CfNoBlock | CfPure,
                           "vvvvvv", a[0], a[1], a[2], b[0], b[1], b[2]);
    release_bparts(po, a[0], a[1], a[2], a[3]);
    release_bparts(po, b[0], b[1], b[2], b[3]);
    if (x == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, x);
    vinfo_decref(x, po);
    return cc;
}

/* v == w for two bytes: a view's roots read (bviews_eq); against a short
   constant, the length and one or two words at once (PsycoWords_Eq); two
   run-time exact bytes, the same object, then the lengths, then memcmp */
static condition_code_t
bytes_eq(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    PyObject *k;
    vinfo_t *lv, *lw;
    condition_code_t cc;
    if ((is_bview(v) || is_bview(w)) && Psyco_KnownType(v) == &PyBytes_Type &&
        Psyco_KnownType(w) == &PyBytes_Type)
        return bviews_eq(po, v, w);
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

DEFINEFN
int
PsycoBytes_ConstContains(PsycoObject *po, vinfo_t *b, vinfo_t *x,
                         vinfo_t **result)
{
    vinfo_t *w, *r;
    condition_code_t cc;
    PyObject *k = const_bytes(b);
    Py_UCS4 cps[256];
    char seen[256] = {0};
    Py_ssize_t n = 0, i;
    *result = NULL;
    if (k == NULL || Psyco_KnownType(x) != &PyLong_Type)
        return 0;
    switch (PsycoLong_Word(po, x, &w)) {
        case -1:
            return -1;
        case 0:
            return 0;
    }
    cc = integer_cmp_i(po, w, 256, Py_LT | COMPARE_UNSIGNED);
    if (cc == CC_ERROR || !runtime_condition_t(po, cc)) {
        vinfo_decref(w, po);
        return cc == CC_ERROR ? -1 : 0;
    }
    for (i = 0; i < PyBytes_GET_SIZE(k); i++)
        seen[(unsigned char)PyBytes_AS_STRING(k)[i]] = 1;
    for (i = 0; i < 256; i++)
        if (seen[i])
            cps[n++] = (Py_UCS4)i;
    r = PsycoCode_In(po, w, cps, n);
    vinfo_decref(w, po);
    if (r == (vinfo_t *)1)
        return 0;
    *result = r;
    return r == NULL ? -1 : 1;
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

DEFINEFN vinfo_t *
PsycoBytes_Ord(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *root, *start, *len, *parent, *r;
    condition_code_t cc;
    if (!bview_parts(po, v, &root, &start, &len, &parent))
        return PycException_Occurred(po) ? NULL : BYTES_NOT_ONE;
    cc = integer_cmp_i(po, len, 1, Py_EQ);
    if (cc == CC_ERROR)
        r = NULL;
    else if (runtime_condition_t(po, cc))
        r = psyco_get_field_array(po, root, BYTES_sval, start);
    else
        r = BYTES_NOT_ONE;
    release_bparts(po, root, start, len, parent);
    return r;
}

/* bytes_repeat of what a view is made as, root[start:start+len], with no
   parent of its own (compute_bview) */
static ssizeargfunc bytes_repeat;

static PyObject *
cimpl_bview_repeat(PyObject *root, Py_ssize_t start, Py_ssize_t len,
                   Py_ssize_t n)
{
    PyObject *b = cimpl_bytes_sub(root, start, len), *r;
    if (b == NULL)
        return NULL;
    r = bytes_repeat(b, n);
    Py_DECREF(b);
    return r;
}

/* b * n of a view not shared with a callee (whose word may already hold
   its object) that forcing would make from its root: one call */
static vinfo_t *
pbytes_repeat(PsycoObject *po, vinfo_t *a, vinfo_t *n)
{
    vinfo_t **items, *parent, *r;
    if (a->source != VirtualTime_New(&psyco_computed_bview))
        return psyco_generic_call(po, bytes_repeat, CfCommonNewRefPyObject,
                                  "vv", a, n);
    items = a->array->items;
    parent = items[iBVIEW_PARENT];
    if (parent != NULL && !(is_virtualtime(parent->source) &&
                            !psyco_vshared(parent) && parent->refcount == 1))
        return psyco_generic_call(po, bytes_repeat, CfCommonNewRefPyObject,
                                  "vv", a, n);
    r = psyco_generic_call(po, cimpl_bview_repeat,
                           CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                           "vvvv", items[iBVIEW_ROOT], items[iBVIEW_START],
                           items[iFIX_SIZE], n);
    if (r != NULL)
        Psyco_AssertType(po, r, &PyBytes_Type);
    return r;
}

/* the bytes slots translated from bytesobject.c (sq_length) */
static vinfo_t *
bytes_length(PsycoObject *po, vinfo_t *a)
{
    vinfo_t *len = PsycoBytes_BuiltLength(po, a);
    if (len != VINFO_OK)
        return len;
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
    bytes_repeat = PyBytes_Type.tp_as_sequence->sq_repeat;
    Psyco_DefineMeta(bytes_repeat, pbytes_repeat);
    bytes_iter = PyBytes_Type.tp_iter;
    if (PsycoBytesIter_Known())
        Psyco_DefineMeta(bytes_iter, pbytes_iter);
    INIT_SVIRTUAL(psyco_computed_bview, compute_bview, direct_compute_bview,
                  (1 << iBVIEW_ROOT) | (1 << iBVIEW_PARENT), 4, NW_FORCE);
    psyco_vshare_kind(&psyco_shared_bview, &psyco_computed_bview, NULL,
                      iBVIEW_ROOT);
}
