#include "pobject.h"
#include "pabstract.h"
#include "pboolobject.h"
#include "plongobject.h"
#include "psliceobject.h"
#include "../psyfunc.h"
#include "../pycodegen.h"
#include "../Python/pycheader.h"
#include "../initialize.h"

/* unsigned, as a bytes' items are 0 to 255; ob_sval is of char */
#define BYTES_sval FREAD_AS(unsigned char, DEF_ITEMS(PyBytesObject, ob_sval))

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
   slices and == read the root. A slice of a view keeps that view as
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

/* bytes_subscript's step-1 bounds of x[i:j] on a size n
   (PySlice_AdjustIndices): the start, and the length (0 if empty) */
static Py_ssize_t
cimpl_bslice_start(Py_ssize_t n, Py_ssize_t i, Py_ssize_t j)
{
    return PySlice_AdjustIndices(n, &i, &j, 1) <= 0 ? n : i;
}

static Py_ssize_t
cimpl_bslice_len(Py_ssize_t n, Py_ssize_t i, Py_ssize_t j)
{
    Py_ssize_t r = PySlice_AdjustIndices(n, &i, &j, 1);
    return r < 0 ? 0 : r;
}

#define BVIEW_HELPER (CfReturnTypeLong | CfNoPython | CfNoBlock | CfPure)

/* v[i:j] of an exact bytes or a view, as a view; NULL on an error */
static vinfo_t *
bslice_view(PsycoObject *po, vinfo_t *root, vinfo_t *start, vinfo_t *len,
            vinfo_t *parent, vinfo_t *i, vinfo_t *j)
{
    vinfo_t *st, *n, *abs, *v;
    vinfo_t **items;
    st = psyco_generic_call(po, cimpl_bslice_start, BVIEW_HELPER, "vvv", len,
                            i, j);
    if (st == NULL)
        return NULL;
    n = psyco_generic_call(po, cimpl_bslice_len, BVIEW_HELPER, "vvv", len, i,
                           j);
    if (n == NULL) {
        vinfo_decref(st, po);
        return NULL;
    }
    assert_nonneg(st);
    assert_nonneg(n);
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

/* bytes_richcompare: == and != with a view read the roots; anything else
   in C */
static vinfo_t *
pbytes_richcompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    vinfo_t *a[4], *b[4], *x;
    condition_code_t cc;
    if ((op == Py_EQ || op == Py_NE) && (is_bview(v) || is_bview(w)) &&
        Psyco_KnownType(v) == &PyBytes_Type &&
        Psyco_KnownType(w) == &PyBytes_Type) {
        if (!bview_parts(po, v, &a[0], &a[1], &a[2], &a[3]))
            return NULL;
        if (!bview_parts(po, w, &b[0], &b[1], &b[2], &b[3])) {
            release_bparts(po, a[0], a[1], a[2], a[3]);
            return NULL;
        }
        x = psyco_generic_call(
            po, cimpl_bviews_eq,
            CfReturnTypeInt | CfNoPython | CfNoBlock | CfPure, "vvvvvv", a[0],
            a[1], a[2], b[0], b[1], b[2]);
        release_bparts(po, a[0], a[1], a[2], a[3]);
        release_bparts(po, b[0], b[1], b[2], b[3]);
        if (x == NULL)
            return NULL;
        cc = integer_non_null(po, x);
        vinfo_decref(x, po);
        if (cc == CC_ERROR)
            return NULL;
        if (op == Py_NE)
            cc = INVERT_CC(cc);
        return PsycoBool_FromCondition(po, cc);
    }
    return psyco_generic_call(po, PyBytes_Type.tp_richcompare,
                              CfCommonCheckNotImplemented, "vvl", v, w,
                              (long)op);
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
    INIT_SVIRTUAL(psyco_computed_bview, compute_bview, direct_compute_bview,
                  (1 << iBVIEW_ROOT) | (1 << iBVIEW_PARENT), 4, NW_FORCE);
    psyco_vshare_kind(&psyco_shared_bview, &psyco_computed_bview, NULL,
                      iBVIEW_ROOT);
}
