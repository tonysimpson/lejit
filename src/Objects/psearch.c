/*
 * startswith, endswith, find, rfind, index, count and 'in' on str and
 * bytes. Each is one call to a helper that runs no Python and returns a
 * word: no argument parsing, no result object, no truth test. The helper
 * gets the object to search (a str or bytes, a subclass too, or a str
 * view's root, so a view is searched without being made), the view's
 * start and length in it (length -1: the whole object), start and end as
 * words (_PyEval_SliceIndex's, None as its default), and the needle: an
 * object of the haystack's type, a constant tuple of exact ones, or one
 * character (a constant one-character needle, or a bytes needle given as
 * an int).
 *
 * The helpers search the characters with ADJUST_INDICES' bounds and
 * stringlib's rules for empty needles and counts (without overlaps), so
 * results are CPython's: memchr and memrchr (SIMD in glibc) for one
 * character in one-byte data, a loop for one character in wider data,
 * memcmp for a prefix or suffix, and for longer needles CPython's own
 * search (PyUnicode_Find, PyUnicode_Count) on a str's root, or for bytes
 * memmem forwards and a loop backwards. memmem in place of CPython's
 * search on a short str costs more than it saves ('low' in an 8-character
 * str: 240 instructions against 184). Anything else (keywords, needles and
 * bounds of other types, a case map, an int out of range) calls the method
 * itself, which raises CPython's errors.
 */
#include "psearch.h"
#include "pbytesobject.h"
#include "pboolobject.h"
#include "plongobject.h"
#include "pmethodobject.h"
#include "psliceobject.h"
#include "ptupleobject.h"
#include "punicodeobject.h"
#include "pstrbuild.h"
#include "../pycodegen.h"
#include "../Python/pycompiler.h"
#include "../Python/pycheader.h"
#include "../initialize.h"

#define SEARCH_HELPER \
    (CfReturnTypeLong | CfNotNegative | CfPyErrIfNeg | CfNoPython | CfNoBlock)

/* the characters of s, a str (made ready) or bytes, whose kind is 1;
   false on an error */
static bool
search_chars(PyObject *s, const char **data, int *kind, Py_ssize_t *len)
{
    if (PyBytes_Check(s)) {
        *data = PyBytes_AS_STRING(s);
        *kind = PyUnicode_1BYTE_KIND;
        *len = PyBytes_GET_SIZE(s);
        return true;
    }
    if (PyUnicode_READY(s) == -1)
        return false;
    *data = (const char *)PyUnicode_DATA(s);
    *kind = PyUnicode_KIND(s);
    *len = PyUnicode_GET_LENGTH(s);
    return true;
}

/* the characters of s[off:off+*n] (*n -1: all of s, set to its length),
   with start and end made as ADJUST_INDICES makes them on that length,
   which leaves a start past the end; false on an error */
static bool
search_text(PyObject *s, Py_ssize_t off, Py_ssize_t *n, Py_ssize_t *start,
            Py_ssize_t *end, const char **data, int *kind)
{
    Py_ssize_t len;
    if (!search_chars(s, data, kind, &len))
        return false;
    *data += off * *kind;
    if (*n < 0)
        *n = len;
    if (*end > *n)
        *end = *n;
    else if (*end < 0 && (*end += *n) < 0)
        *end = 0;
    if (*start < 0 && (*start += *n) < 0)
        *start = 0;
    return true;
}

/* where ch is in data[start:end], plus one, searched forwards (direction
   1) or backwards (-1); 0 if it isn't */
static Py_ssize_t
search_char(const char *data, int kind, Py_ssize_t start, Py_ssize_t end,
            Py_UCS4 ch, long direction)
{
    const char *p;
    Py_ssize_t i;
    if (end - start < 1)
        return 0;
    if (kind == PyUnicode_1BYTE_KIND) {
        if (ch > 0xff)
            return 0;
        p = direction > 0 ? memchr(data + start, (int)ch, end - start)
                          : memrchr(data + start, (int)ch, end - start);
        return p == NULL ? 0 : p - data + 1;
    }
    if (direction > 0) {
        for (i = start; i < end; i++)
            if (PyUnicode_READ(kind, data, i) == ch)
                return i + 1;
    }
    else {
        for (i = end; i-- > start;)
            if (PyUnicode_READ(kind, data, i) == ch)
                return i + 1;
    }
    return 0;
}

/* tailmatch: whether 'sub' is at the start (direction -1) or end (1) of
   data[start:end]; -1 on an error */
static int
search_tail(const char *data, int kind, Py_ssize_t start, Py_ssize_t end,
            PyObject *sub, long direction)
{
    const char *sub_data;
    int sub_kind;
    Py_ssize_t m, at, i;
    if (!search_chars(sub, &sub_data, &sub_kind, &m))
        return -1;
    end -= m;
    if (end < start)
        return 0;
    if (m == 0)
        return 1;
    at = direction > 0 ? end : start;
    if (sub_kind == kind)
        return memcmp(data + at * kind, sub_data, m * kind) == 0;
    for (i = 0; i < m; i++)
        if (PyUnicode_READ(kind, data, at + i) !=
            PyUnicode_READ(sub_kind, sub_data, i))
            return 0;
    return 1;
}

/* startswith (direction -1) or endswith (1): 1, 0, or -1 on an error */
static Py_ssize_t
search_tail_one(PyObject *s, Py_ssize_t off, Py_ssize_t n, Py_ssize_t start,
                Py_ssize_t end, PyObject *sub, long direction)
{
    const char *data;
    int kind;
    if (!search_text(s, off, &n, &start, &end, &data, &kind))
        return -1;
    return search_tail(data, kind, start, end, sub, direction);
}

/* the same for a tuple of needles: whether any matches */
static Py_ssize_t
search_tail_any(PyObject *s, Py_ssize_t off, Py_ssize_t n, Py_ssize_t start,
                Py_ssize_t end, PyObject *subs, long direction)
{
    const char *data;
    int kind, r;
    Py_ssize_t i;
    if (!search_text(s, off, &n, &start, &end, &data, &kind))
        return -1;
    for (i = 0; i < PyTuple_GET_SIZE(subs); i++) {
        r = search_tail(data, kind, start, end, PyTuple_GET_ITEM(subs, i),
                        direction);
        if (r != 0)
            return r;
    }
    return 0;
}

/* find (direction 1) or rfind (-1) in the view, plus one: 0 when not
   found, -1 on an error */
static Py_ssize_t
search_find(PyObject *s, Py_ssize_t off, Py_ssize_t n, Py_ssize_t start,
            Py_ssize_t end, PyObject *sub, long direction)
{
    const char *data, *sub_data, *p;
    int kind, sub_kind;
    Py_ssize_t m, r;
    if (!search_text(s, off, &n, &start, &end, &data, &kind) ||
        !search_chars(sub, &sub_data, &sub_kind, &m))
        return -1;
    if (sub_kind > kind || end - start < m)
        return 0;
    if (m == 0)
        return (direction > 0 ? start : end) + 1;
    if (m == 1)
        return search_char(data, kind, start, end,
                           PyUnicode_READ(sub_kind, sub_data, 0), direction);
    if (PyBytes_Check(s) && direction > 0) {
        p = memmem(data + start, end - start, sub_data, m);
        return p == NULL ? 0 : p - data + 1;
    }
    if (PyBytes_Check(s)) {
        for (r = end - m; r >= start; r--)
            if (data[r] == sub_data[0] && memcmp(data + r, sub_data, m) == 0)
                return r + 1;
        return 0;
    }
    r = PyUnicode_Find(s, sub, off + start, off + end, (int)direction);
    return r == -2 ? -1 : r == -1 ? 0 : r - off + 1;
}

/* the same for one character 'ch' */
static Py_ssize_t
search_find_char(PyObject *s, Py_ssize_t off, Py_ssize_t n, Py_ssize_t start,
                 Py_ssize_t end, Py_ssize_t ch, long direction)
{
    const char *data;
    int kind;
    if (!search_text(s, off, &n, &start, &end, &data, &kind))
        return -1;
    return search_char(data, kind, start, end, (Py_UCS4)ch, direction);
}

/* the helpers above for each direction: at most six arguments, all in
   registers */
#define SEARCH_DIRECTED(name, core, Needle, direction)                   \
    static Py_ssize_t name(PyObject *s, Py_ssize_t off, Py_ssize_t n,    \
                           Py_ssize_t start, Py_ssize_t end, Needle sub) \
    {                                                                    \
        return core(s, off, n, start, end, sub, direction);              \
    }
SEARCH_DIRECTED(cimpl_search_starts, search_tail_one, PyObject *, -1)
SEARCH_DIRECTED(cimpl_search_ends, search_tail_one, PyObject *, 1)
SEARCH_DIRECTED(cimpl_search_starts_any, search_tail_any, PyObject *, -1)
SEARCH_DIRECTED(cimpl_search_ends_any, search_tail_any, PyObject *, 1)
SEARCH_DIRECTED(cimpl_search_find, search_find, PyObject *, 1)
SEARCH_DIRECTED(cimpl_search_rfind, search_find, PyObject *, -1)
SEARCH_DIRECTED(cimpl_search_find_char, search_find_char, Py_ssize_t, 1)
SEARCH_DIRECTED(cimpl_search_rfind_char, search_find_char, Py_ssize_t, -1)
#undef SEARCH_DIRECTED

/* how many times ch is in data[start:end] */
static Py_ssize_t
search_count_char(const char *data, int kind, Py_ssize_t start, Py_ssize_t end,
                  Py_UCS4 ch)
{
    const char *p, *last;
    Py_ssize_t count = 0, i;
    if (kind != PyUnicode_1BYTE_KIND) {
        for (i = start; i < end; i++)
            count += PyUnicode_READ(kind, data, i) == ch;
        return count;
    }
    if (end - start < 1 || ch > 0xff)
        return 0;
    p = data + start;
    last = data + end;
    while (p < last && (p = memchr(p, (int)ch, last - p)) != NULL) {
        count++;
        p++;
    }
    return count;
}

/* count of a needle in the view, without overlaps, or -1 on an error */
static Py_ssize_t
cimpl_search_count(PyObject *s, Py_ssize_t off, Py_ssize_t n, Py_ssize_t start,
                   Py_ssize_t end, PyObject *sub)
{
    const char *data, *sub_data, *p, *last;
    int kind, sub_kind;
    Py_ssize_t m, count = 0;
    if (!search_text(s, off, &n, &start, &end, &data, &kind) ||
        !search_chars(sub, &sub_data, &sub_kind, &m))
        return -1;
    if (sub_kind > kind || end - start < m)
        return 0;
    if (m == 0)
        return end - start + 1;
    if (m == 1)
        return search_count_char(data, kind, start, end,
                                 PyUnicode_READ(sub_kind, sub_data, 0));
    if (!PyBytes_Check(s))
        return PyUnicode_Count(s, sub, off + start, off + end);
    p = data + start;
    last = data + end;
    while (last - p >= m && (p = memmem(p, last - p, sub_data, m)) != NULL) {
        count++;
        p += m;
    }
    return count;
}

/* the same for one character 'ch' */
static Py_ssize_t
cimpl_search_count_char(PyObject *s, Py_ssize_t off, Py_ssize_t n,
                        Py_ssize_t start, Py_ssize_t end, Py_ssize_t ch)
{
    const char *data;
    int kind;
    if (!search_text(s, off, &n, &start, &end, &data, &kind))
        return -1;
    if (end - start < 1)
        return 0;
    return search_count_char(data, kind, start, end, (Py_UCS4)ch);
}

/* ---- the metas ---- */

enum { SEARCH_STR, SEARCH_BYTES, SEARCH_TYPES };
enum {
    SEARCH_STARTSWITH,
    SEARCH_ENDSWITH,
    SEARCH_FIND,
    SEARCH_RFIND,
    SEARCH_INDEX,
    SEARCH_COUNT,
    SEARCH_METHODS
};
static const char *const search_names[SEARCH_METHODS] = {
    "startswith", "endswith", "find", "rfind", "index", "count"};
static PyTypeObject *const search_types[SEARCH_TYPES] = {&PyUnicode_Type,
                                                         &PyBytes_Type};

/* each method's C function and calling convention (METH_VARARGS or
   METH_FASTCALL, by version), found at start-up */
static struct {
    PyCFunction cfunc;
    int flags;
} search_methods[SEARCH_TYPES][SEARCH_METHODS];

static vinfo_t *
search_by_method(PsycoObject *po, int type, int op, vinfo_t *self,
                 vinfo_t *vargs)
{
    PyCFunction f = search_methods[type][op].cfunc;
    if (search_methods[type][op].flags == METH_FASTCALL)
        return PsycoCFunction_CallFast(po, f, METH_FASTCALL, self, vargs);
    return psyco_generic_call(po, f, CfCommonNewRefPyObject, "vv", self,
                              vargs);
}

/* the object a helper reads for 'self', and the view's start and length
   in it (-1: the whole object), as new references; false for anything
   else */
static bool
search_haystack(int type, vinfo_t *self, vinfo_t **s, vinfo_t **off,
                vinfo_t **n)
{
    PyTypeObject *tp;
    long map;
    if (type == SEARCH_STR && PsycoUnicode_KeyParts(self, s, off, n, &map)) {
        if (map != -1)
            return false; /* a case map */
        vinfo_incref(*s);
        vinfo_incref(*off);
        vinfo_incref(*n);
        return true;
    }
    tp = Psyco_KnownType(self);
    if (tp == NULL || is_virtualtime(self->source) ||
        !PyType_IsSubtype(tp, search_types[type]))
        return false;
    *s = self;
    vinfo_incref(self);
    *off = psyco_vi_Zero();
    *n = vinfo_new(CompileTime_New(-1));
    return true;
}

/* a constant needle of one character: true with it in *ch */
static bool
const_char(int type, PyObject *o, Py_ssize_t *ch)
{
    if (type == SEARCH_STR) {
        if (!PyUnicode_CheckExact(o) || !PyUnicode_IS_READY(o) ||
            PyUnicode_GET_LENGTH(o) != 1)
            return false;
        *ch = PyUnicode_READ_CHAR(o, 0);
        return true;
    }
    if (PyBytes_CheckExact(o) && PyBytes_GET_SIZE(o) == 1) {
        *ch = (unsigned char)PyBytes_AS_STRING(o)[0];
        return true;
    }
    if (PyLong_CheckExact(o)) {
        *ch = PyLong_AsSsize_t(o);
        if (*ch == -1 && PyErr_Occurred())
            PyErr_Clear();
        return *ch >= 0 && *ch <= 255;
    }
    return false;
}

/* The needle 'sub' of the method 'op' as a helper takes it: 1 with
   *ch a word for one character, or NULL and 'sub' to pass as it is; 0
   for what the helpers don't take; -1 on an error or promotion. */
static int
search_needle(PsycoObject *po, int type, int op, vinfo_t *sub, vinfo_t **ch)
{
    PyTypeObject *tp;
    PyObject *o;
    Py_ssize_t c;
    condition_code_t cc;
    bool tail = op == SEARCH_STARTSWITH || op == SEARCH_ENDSWITH;
    int k;
    *ch = NULL;
    if (is_compiletime(sub->source)) {
        o = (PyObject *)CompileTime_Get(sub->source)->value;
        if (!tail && const_char(type, o, &c)) {
            *ch = vinfo_new(CompileTime_New(c));
            return 1;
        }
        if (tail && PyTuple_CheckExact(o)) {
            for (k = 0; k < PyTuple_GET_SIZE(o); k++)
                if (Py_TYPE(PyTuple_GET_ITEM(o, k)) != search_types[type])
                    return 0;
            return 1;
        }
    }
    tp = Psyco_NeedType(po, sub);
    if (tp == NULL)
        return -1;
    if (PyType_IsSubtype(tp, search_types[type]))
        return 1;
    if (type != SEARCH_BYTES || tail || tp != &PyLong_Type)
        return 0;
    /* an int needle of bytes: a byte, or the method's ValueError */
    switch (PsycoLong_Word(po, sub, ch)) {
        case -1:
            return -1;
        case 0:
            return 0;
    }
    cc = integer_cmp_i(po, *ch, 256, Py_LT | COMPARE_UNSIGNED);
    if (cc != CC_ERROR && runtime_condition_t(po, cc))
        return 1;
    vinfo_decref(*ch, po);
    *ch = NULL;
    return cc == CC_ERROR ? -1 : 0;
}

/* The method 'op' of self with the arguments vargs (a tuple). 0 for what
   the helpers don't take, with nothing done. */
static int
search_call(PsycoObject *po, int type, int op, vinfo_t *self, vinfo_t *vargs,
            vinfo_t **result)
{
    vinfo_t *sub, *ch, *start = NULL, *end = NULL, *s, *off, *n, *r, *pos;
    condition_code_t cc;
    bool tail = op == SEARCH_STARTSWITH || op == SEARCH_ENDSWITH;
    long direction = op == SEARCH_STARTSWITH || op == SEARCH_RFIND ? -1 : 1;
    int nargs = PsycoTuple_Load(vargs), k;
    if (nargs < 1 || nargs > 3)
        return 0;
    sub = PsycoTuple_GET_ITEM(vargs, 0);
    k = search_needle(po, type, op, sub, &ch);
    if (k == 1 && nargs >= 2)
        k = PsycoSlice_Index(po, PsycoTuple_GET_ITEM(vargs, 1), 0, &start);
    if (k == 1 && nargs >= 3)
        k = PsycoSlice_Index(po, PsycoTuple_GET_ITEM(vargs, 2), PY_SSIZE_T_MAX,
                             &end);
    if (k == 1 && !search_haystack(type, self, &s, &off, &n))
        k = 0;
    if (k != 1) {
        vinfo_xdecref(ch, po);
        vinfo_xdecref(start, po);
        vinfo_xdecref(end, po);
        *result = NULL;
        return k;
    }
    *result = NULL;
    if (start == NULL)
        start = psyco_vi_Zero();
    if (end == NULL)
        end = vinfo_new(CompileTime_New(PY_SSIZE_T_MAX));
    if (tail) {
        bool any =
            is_compiletime(sub->source) &&
            PyTuple_Check((PyObject *)CompileTime_Get(sub->source)->value);
        void *f = direction > 0 ? (any ? (void *)cimpl_search_ends_any
                                       : (void *)cimpl_search_ends)
                                : (any ? (void *)cimpl_search_starts_any
                                       : (void *)cimpl_search_starts);
        r = psyco_generic_call(po, f, SEARCH_HELPER, "vvvvvv", s, off, n,
                               start, end, sub);
    }
    else if (op == SEARCH_COUNT)
        r = ch ? psyco_generic_call(po, cimpl_search_count_char, SEARCH_HELPER,
                                    "vvvvvv", s, off, n, start, end, ch)
               : psyco_generic_call(po, cimpl_search_count, SEARCH_HELPER,
                                    "vvvvvv", s, off, n, start, end, sub);
    else if (ch)
        r = psyco_generic_call(po,
                               direction > 0 ? (void *)cimpl_search_find_char
                                             : (void *)cimpl_search_rfind_char,
                               SEARCH_HELPER, "vvvvvv", s, off, n, start, end,
                               ch);
    else
        r = psyco_generic_call(po,
                               direction > 0 ? (void *)cimpl_search_find
                                             : (void *)cimpl_search_rfind,
                               SEARCH_HELPER, "vvvvvv", s, off, n, start, end,
                               sub);
    if (r == NULL)
        goto done;
    if (tail) {
        *result = PsycoBool_FromZeroOrOne(po, r);
        vinfo_decref(r, po);
        goto done;
    }
    if (op == SEARCH_COUNT) {
        *result = PsycoLong_FROM_LONG(po, r);
        goto done;
    }
    if (op == SEARCH_INDEX) {
        /* not found: the method raises its own ValueError */
        cc = integer_cmp_i(po, r, 0, Py_EQ);
        if (cc == CC_ERROR) {
            vinfo_decref(r, po);
            goto done;
        }
        if (runtime_condition_f(po, cc)) {
            vinfo_decref(r, po);
            *result = search_by_method(po, type, op, self, vargs);
            goto done;
        }
    }
    pos = integer_add_i(po, r, -1, false);
    vinfo_decref(r, po);
    if (pos != NULL)
        *result = PsycoLong_FROM_LONG(po, pos);
done:
    vinfo_xdecref(ch, po);
    vinfo_decref(start, po);
    vinfo_decref(end, po);
    vinfo_decref(s, po);
    vinfo_decref(off, po);
    vinfo_decref(n, po);
    return 1;
}

#define SEARCH_META(meta, type, op)                                      \
    static vinfo_t *meta(PsycoObject *po, vinfo_t *self, vinfo_t *vargs) \
    {                                                                    \
        vinfo_t *r;                                                      \
        switch (search_call(po, type, op, self, vargs, &r)) {            \
            case 0:                                                      \
                return search_by_method(po, type, op, self, vargs);      \
            case -1:                                                     \
                return NULL;                                             \
        }                                                                \
        return r;                                                        \
    }
SEARCH_META(pstr_startswith_view, SEARCH_STR, SEARCH_STARTSWITH)

/* a str built from parts answers from its parts, unbuilt */
static vinfo_t *
pstr_startswith(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    if (PsycoTuple_Load(vargs) == 1) {
        vinfo_t *r = PsycoUnicode_PartsStartsWith(
            po, self, PsycoTuple_GET_ITEM(vargs, 0));
        if (r != VINFO_OK) {
            vinfo_t *b = r != NULL ? PsycoBool_FromZeroOrOne(po, r) : NULL;
            vinfo_xdecref(r, po);
            return b;
        }
    }
    return pstr_startswith_view(po, self, vargs);
}
SEARCH_META(pstr_endswith, SEARCH_STR, SEARCH_ENDSWITH)
SEARCH_META(pstr_find, SEARCH_STR, SEARCH_FIND)
SEARCH_META(pstr_rfind, SEARCH_STR, SEARCH_RFIND)
SEARCH_META(pstr_index, SEARCH_STR, SEARCH_INDEX)
SEARCH_META(pstr_count, SEARCH_STR, SEARCH_COUNT)
SEARCH_META(pbytes_startswith, SEARCH_BYTES, SEARCH_STARTSWITH)
SEARCH_META(pbytes_endswith, SEARCH_BYTES, SEARCH_ENDSWITH)
SEARCH_META(pbytes_find, SEARCH_BYTES, SEARCH_FIND)
SEARCH_META(pbytes_rfind, SEARCH_BYTES, SEARCH_RFIND)
SEARCH_META(pbytes_index, SEARCH_BYTES, SEARCH_INDEX)
SEARCH_META(pbytes_count, SEARCH_BYTES, SEARCH_COUNT)
#undef SEARCH_META

/* 'sub in s' by the find helper: 1 with the result, an int 0 or 1, in
 *result (NULL on an error); 0 for anything else, with nothing done */
static int
search_contains(PsycoObject *po, int type, vinfo_t *seq, vinfo_t *sub,
                vinfo_t **result)
{
    vinfo_t *s, *off, *n, *start, *end, *ch, *r;
    condition_code_t cc;
    int k;
    *result = NULL;
    if (is_compiletime(seq->source))
        return 0; /* folded, or a set of characters */
    k = search_needle(po, type, SEARCH_FIND, sub, &ch);
    if (k == 1 && !search_haystack(type, seq, &s, &off, &n)) {
        vinfo_xdecref(ch, po);
        k = 0;
    }
    if (k != 1)
        return k;
    start = psyco_vi_Zero();
    end = vinfo_new(CompileTime_New(PY_SSIZE_T_MAX));
    r = ch ? psyco_generic_call(po, cimpl_search_find_char, SEARCH_HELPER,
                                "vvvvvv", s, off, n, start, end, ch)
           : psyco_generic_call(po, cimpl_search_find, SEARCH_HELPER, "vvvvvv",
                                s, off, n, start, end, sub);
    vinfo_xdecref(ch, po);
    vinfo_decref(s, po);
    vinfo_decref(off, po);
    vinfo_decref(n, po);
    vinfo_decref(start, po);
    vinfo_decref(end, po);
    if (r == NULL)
        return 1;
    cc = integer_cmp_i(po, r, 0, Py_NE);
    vinfo_decref(r, po);
    if (cc != CC_ERROR)
        *result = psyco_vinfo_condition(po, cc);
    return 1;
}

DEFINEFN
int
PsycoSearch_Contains(PsycoObject *po, vinfo_t *str, vinfo_t *sub,
                     vinfo_t **result)
{
    PyObject *c;
    /* a one-character constant: anything else goes on as it did, to
       PyUnicode_Contains */
    if (!is_compiletime(sub->source))
        return 0;
    c = (PyObject *)CompileTime_Get(sub->source)->value;
    if (!PyUnicode_CheckExact(c) || !PyUnicode_IS_READY(c) ||
        PyUnicode_GET_LENGTH(c) != 1)
        return 0;
    return search_contains(po, SEARCH_STR, str, sub, result) != 0;
}

static objobjproc bytes_contains;

static vinfo_t *
pbytes_contains(PsycoObject *po, vinfo_t *seq, vinfo_t *sub)
{
    vinfo_t *r;
    switch (PsycoBytes_ConstContains(po, seq, sub, &r)) {
        case 1:
            return r;
        case -1:
            return NULL;
    }
    switch (search_contains(po, SEARCH_BYTES, seq, sub, &r)) {
        case 1:
            return r;
        case -1:
            return NULL;
    }
    return psyco_generic_call(po, bytes_contains, CfCommonIntBoolOrError, "vv",
                              seq, sub);
}

INITIALIZATIONFN
void
psy_searchobject_init(void)
{
    static void *const metas[SEARCH_TYPES][SEARCH_METHODS] = {
        {pstr_startswith, pstr_endswith, pstr_find, pstr_rfind, pstr_index,
         pstr_count},
        {pbytes_startswith, pbytes_endswith, pbytes_find, pbytes_rfind,
         pbytes_index, pbytes_count}};
    int type, op, flags;
    PyObject *d;
    for (type = 0; type < SEARCH_TYPES; type++)
        for (op = 0; op < SEARCH_METHODS; op++) {
            d = PyDict_GetItemString(le_type_dict(search_types[type]),
                                     search_names[op]);
            flags = d != NULL && Py_TYPE(d) == &PyMethodDescr_Type
                        ? ((PyMethodDescrObject *)d)->d_method->ml_flags
                        : -1;
            /* another convention: not registered, and listed as such */
            if (flags != METH_FASTCALL && flags != METH_VARARGS)
                flags = METH_FASTCALL;
            search_methods[type][op].flags = flags;
            search_methods[type][op].cfunc = Psyco_DefineMethodFn(
                search_types[type], (char *)search_names[op], flags,
                metas[type][op]);
        }
    bytes_contains = PyBytes_Type.tp_as_sequence->sq_contains;
    Psyco_DefineMeta(bytes_contains, pbytes_contains);
}
