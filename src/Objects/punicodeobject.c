/*
 * str (PEP 393). Compiled code reads a str only through the fields every
 * kind shares (PyASCIIObject), and its characters inline only for a
 * compact ASCII string, the common case, or for a constant whose kind is
 * known now. Anything else (other kinds at run time; subclasses, which are
 * never compact; strings not yet "ready", whose length field is 0) goes to
 * a C call on a respawned branch. Strings are immutable, so constants fold.
 * A one-character result below 256 is CPython's own cached string (latin1[]
 * holds them, taken from CPython's cache at start-up), as unicode_char
 * returns, so identities match CPython's.
 *
 * Length and 'in' are translated from unicodeobject.c with the
 * descriptors below; the rest is the representation the C doesn't state: the
 * inline character read, the slices and compare's constant fold and one-call
 * equality.
 */
#include "punicodeobject.h"
#include "pstrbuild.h"
#include "pboolobject.h"
#include "piterobject.h"
#include "plistobject.h"
#include "plongobject.h"
#include "psearch.h"
#include "psliceobject.h"
#include "pconvert.h"
#include "pmethodobject.h"
#include "ptupleobject.h"
#include "ptypeobject.h"
#include "../pycodegen.h"
#include "../psyfunc.h"
#include "../codemanager.h"
#include "../Python/pycheader.h"
#include "../initialize.h"

/* which ASCII characters are whitespace (Py_UNICODE_ISSPACE), filled at
   start-up */
static unsigned char ascii_whitespace[128];

/* 'state' is read as its low byte, which holds the bit-fields interned,
   kind, compact, ascii and the top one, ready before 3.12 and
   statically_allocated from then (masks LE_BIT_, psyco.h's). Only
   'interned' changes once a string is ready; the rest of the word is
   padding that CPython never initialises. */
/* What says where a str's characters are and how wide they are: the
   state byte under form_mask (kind, compact, ascii, and ready where a str
   can be not ready). Found at start-up from strings CPython makes
   (form_find), so the top bit is read only where it means ready. A
   compact str's form is form_ascii or form_kind[its kind]; any other
   (not ready, not compact: a subclass, a legacy string) is read by a C
   call. */
static unsigned char str_ready_bit; /* 0 where every str is ready */
static unsigned char form_mask, form_ascii, form_kind[5];
/* where a compact str's characters start: ASCII, and any other */
static long data_ascii, data_compact;
/* ready, compact and ASCII */
#define STATE_COMPACT_ASCII                               \
    (str_ready_bit | LE_BIT_PyASCIIObject__state__ascii | \
     LE_BIT_PyASCIIObject__state__compact)

/* a run-time str's form, promoted, kept past its fields (a view, case map
   or character, which are virtual, has its own items there) */
#define iSTR_FORM FIELDS_TOTAL(UNICODE_state)

static PyObject *latin1[256];
static PyObject *unicode_empty; /* CPython's shared '' */
static binaryfunc unicode_subscript;

/* unicode_length and PyUnicode_Contains, translated from
   unicodeobject.c */
/* the C functions, for the fallbacks: set by the registration */
static PyCFunction cfunc_unicode_lstrip;
static PyCFunction cfunc_unicode_rstrip;
static PyCFunction cfunc_unicode_strip;

#define LEFTSTRIP 0
#define RIGHTSTRIP 1

static vinfo_t *
PsycoUnicode_Contains(PsycoObject *po, vinfo_t *str, vinfo_t *substr)
{
    if (is_compiletime(str->source) && is_compiletime(substr->source)) {
        int r = PyUnicode_Contains(
            (PyObject *)CompileTime_Get(str->source)->value,
            (PyObject *)CompileTime_Get(substr->source)->value);
        if (r >= 0)
            return vinfo_new(CompileTime_New(r));
        PyErr_Clear(); /* raised again at run time */
    }
    return psyco_generic_call(po, PyUnicode_Contains,
                              CfCommonIntBoolOrError | CfNoPython | CfNoBlock,
                              "vv", str, substr);
}

static condition_code_t
state_has(PsycoObject *po, vinfo_t *v, int bits);

static vinfo_t *
unicode_length(PsycoObject *po, vinfo_t *self)
{
    /* PyUnicode_READY: CPython measures a string not ready yet */
    condition_code_t cc = state_has(po, self, str_ready_bit);
    if (cc == CC_ERROR) {
        return NULL;
    }
    if (!runtime_condition_t(po, cc)) {
        return psyco_generic_call(
            po, PyUnicode_Type.tp_as_sequence->sq_length,
            CfCommonPySSizeTResult | CfNoPython | CfNoBlock, "v", self);
    }
    return psyco_get_field(po, self, UNICODE_length);
}

/* A view is a str not built yet: 'len' characters of 'root' (a real str,
   ready) from 'start'. It is exact str and its length is the real
   string's field, so len() and type tests read it as they would the
   object's. A view made from another view keeps that view as 'parent'
   and its own start in it as 'rel'; the root and start are the parent's
   followed down, so helpers read the characters without forcing.

   Forced, it is PyUnicode_Substring, the C function CPython's slices,
   strip and split items end in, so the result's identity is CPython's:
   the shared '' or a cached character when short, the string itself when
   the bounds take all of an exact str. A view of a view is
   Substring(parent, rel, ...) as CPython's would be, which keeps
   'w.strip() is w' when nothing was stripped. So that the parent need not
   be built for that:
     - a parent no one else holds is skipped (Substring of the root), as no
       one can compare with it;
     - the first child forced of a parent that is itself a view of a real
       str, while others hold the parent, is Substring of the root too,
       and the parent records it ('alias'): forced later, the parent is
       that child if their bounds are equal, as Substring(parent, ...)
       would have given the parent itself, else its own Substring;
     - otherwise the parent is forced first, as it is where a callee
       shares the parent or the child, since the other frame may force
       either.
   A view goes into a call as itself: an inlined body shares it, a
   separately compiled callee shares an identity word with it
   (pobject.h:psyco_vshare), and so does a case map or an int's decimal.
   Every other read of a field (state, hash, the characters through any
   other meta) forces the view. */
#define iVIEW_ROOT FIELDS_TOTAL(UNICODE_state)
#define iVIEW_START (iVIEW_ROOT + 1)
#define iVIEW_PARENT (iVIEW_ROOT + 2)
#define iVIEW_REL (iVIEW_ROOT + 3)
#define iVIEW_ALIAS (iVIEW_ROOT + 4)
#define iVIEW_ALIAS_START (iVIEW_ROOT + 5)
#define iVIEW_ALIAS_LEN (iVIEW_ROOT + 6)
#define VIEW_TOTAL (iVIEW_ROOT + 7)

/* and the forms a callee shares (pobject.h:psyco_vshare) */
static source_virtual_t psyco_computed_view, psyco_shared_view;

static bool
is_view(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_view) ||
           v->source == VirtualTime_New(&psyco_shared_view);
}

/* lower() or upper() not yet run, on a compact ASCII root (below) */
#define iCASE_ROOT FIELDS_TOTAL(UNICODE_state)
#define iCASE_START (iCASE_ROOT + 1)
#define iCASE_UPPER (iCASE_ROOT + 2)
#define CASE_TOTAL (iCASE_ROOT + 3)

static source_virtual_t psyco_computed_casemap, psyco_shared_casemap;

static bool
is_casemap(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_casemap) ||
           v->source == VirtualTime_New(&psyco_shared_casemap);
}

/* takes the references to start, len and rel */
static vinfo_t *
new_view(PsycoObject *po, vinfo_t *root, vinfo_t *start, vinfo_t *len,
         vinfo_t *parent, vinfo_t *rel)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_computed_view));
    vinfo_t **items;
    v->array = array_new(VIEW_TOTAL);
    items = v->array->items;
    items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyUnicode_Type));
    assert_nonneg(len);
    items[iUNICODE_LENGTH] = len;
    need_reference(po, root);
    vinfo_incref(root);
    items[iVIEW_ROOT] = root;
    items[iVIEW_START] = start;
    if (parent != NULL) {
        vinfo_incref(parent);
        items[iVIEW_PARENT] = parent;
        items[iVIEW_REL] = rel;
    }
    return v;
}

/* a view with an alias: the alias if the bounds are equal */
static PyObject *
cimpl_view_or_alias(PyObject *root, Py_ssize_t start, Py_ssize_t len,
                    PyObject *alias, Py_ssize_t astart, Py_ssize_t alen)
{
    if (astart == start && alen == len) {
        Py_INCREF(alias);
        return alias;
    }
    return PyUnicode_Substring(root, start, start + len);
}

/* 'shared': v is made for a shared view, whose object may be another
   frame's, so no parent records it as an alias */
static bool
make_view(PsycoObject *po, vinfo_t *v, bool shared)
{
    vinfo_t **items = v->array->items;
    vinfo_t *parent = items[iVIEW_PARENT], *alias_of = NULL;
    vinfo_t *base = items[iVIEW_ROOT], *start = items[iVIEW_START], *end, *r;
    if (items[iVIEW_ALIAS] != NULL) {
        r = psyco_generic_call(po, cimpl_view_or_alias,
                               CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                               "vvvvvv", base, start, items[iUNICODE_LENGTH],
                               items[iVIEW_ALIAS], items[iVIEW_ALIAS_START],
                               items[iVIEW_ALIAS_LEN]);
        goto done;
    }
    /* a parent kept as a str block since is no view any more */
    if (parent == NULL ||
        (is_view(parent) && !psyco_vshared(parent) && parent->refcount == 1))
        ; /* the root */
    else if (is_view(parent) && !psyco_vshared(parent) && !shared &&
             parent->array->items[iVIEW_PARENT] == NULL &&
             vinfo_getitem(parent, iVIEW_ALIAS) == NULL)
        alias_of = parent;
    else {
        if (!compute_vinfo(parent, po))
            return false;
        base = parent;
        start = items[iVIEW_REL];
    }
    end = integer_add(po, start, items[iUNICODE_LENGTH], false);
    if (end == NULL)
        return false;
    r = psyco_generic_call(po, PyUnicode_Substring,
                           CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                           "vvv", base, start, end);
    vinfo_decref(end, po);
done:
    if (r == NULL)
        return false;
    if (alias_of != NULL) {
        vinfo_t **p = alias_of->array->items;
        vinfo_incref(items[iVIEW_START]);
        p[iVIEW_ALIAS_START] = items[iVIEW_START];
        vinfo_incref(items[iUNICODE_LENGTH]);
        p[iVIEW_ALIAS_LEN] = items[iUNICODE_LENGTH];
    }
    /* the length stays: it is the real string's */
    vinfo_array_shrink(po, v, iVIEW_ROOT);
    vinfo_move(po, v, r);
    if (alias_of != NULL) {
        vinfo_incref(v); /* the alias */
        vinfo_setitem(po, alias_of, iVIEW_ALIAS, v);
    }
    return true;
}

static bool
compute_view(PsycoObject *po, vinfo_t *v)
{
    return make_view(po, v, false);
}

static bool
make_shared_view(PsycoObject *po, vinfo_t *v)
{
    return make_view(po, v, true);
}

static PyObject *
direct_compute_view(vinfo_t *v, char *data)
{
    vinfo_t *parent = vinfo_getitem(v, iVIEW_PARENT);
    vinfo_t *alias = vinfo_getitem(v, iVIEW_ALIAS);
    int real_parent = parent != NULL && !is_view(parent);
    PyObject *base, *r;
    Py_ssize_t start, len;
    len = direct_read_vinfo(vinfo_getitem(v, iUNICODE_LENGTH), data);
    start = direct_read_vinfo(
        vinfo_getitem(v, real_parent ? iVIEW_REL : iVIEW_START), data);
    if ((len == -1 || start == -1) && PyErr_Occurred())
        return NULL;
    if (alias != NULL &&
        direct_read_vinfo(vinfo_getitem(v, iVIEW_ALIAS_START), data) ==
            start &&
        direct_read_vinfo(vinfo_getitem(v, iVIEW_ALIAS_LEN), data) == len)
        return direct_xobj_vinfo(alias, data);
    base = direct_xobj_vinfo(
        vinfo_getitem(v, real_parent ? iVIEW_PARENT : iVIEW_ROOT), data);
    if (base == NULL)
        return NULL;
    r = PyUnicode_Substring(base, start, start + len);
    Py_DECREF(base);
    return r;
}

/* a str whose characters helpers can read: a view, or an exact str that
   is ready (tested at run time). New references to its root, its start
   there and its length, and the view itself as parent or NULL. 1, 0 for
   any other value, -1 on an error. */
static int
view_parts(PsycoObject *po, vinfo_t *v, vinfo_t **root, vinfo_t **start,
           vinfo_t **len, vinfo_t **parent)
{
    if (is_view(v)) {
        vinfo_t **items = v->array->items;
        *root = items[iVIEW_ROOT];
        *start = items[iVIEW_START];
        *len = items[iUNICODE_LENGTH];
        *parent = v;
        vinfo_incref(*root);
        vinfo_incref(*start);
        vinfo_incref(*len);
        vinfo_incref(v);
        return 1;
    }
    if (Psyco_KnownType(v) != &PyUnicode_Type || is_virtualtime(v->source))
        return 0;
    if (is_compiletime(v->source)) {
        if (!PyUnicode_IS_READY((PyObject *)CompileTime_Get(v->source)->value))
            return 0;
    }
    else {
        condition_code_t cc = state_has(po, v, str_ready_bit);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_t(po, cc))
            return 0;
    }
    *len = psyco_get_field(po, v, UNICODE_length);
    if (*len == NULL)
        return -1;
    *root = v;
    vinfo_incref(v);
    *start = psyco_vi_Zero();
    *parent = NULL;
    return 1;
}

static void
release_parts(PsycoObject *po, vinfo_t *root, vinfo_t *start, vinfo_t *len,
              vinfo_t *parent)
{
    vinfo_decref(root, po);
    vinfo_decref(start, po);
    vinfo_decref(len, po);
    vinfo_xdecref(parent, po);
}

/* the view of root[i:j] as part of a string with the given parts */
static vinfo_t *
sub_view(PsycoObject *po, vinfo_t *root, vinfo_t *start, vinfo_t *parent,
         vinfo_t *i, vinfo_t *j)
{
    vinfo_t *len = integer_sub(po, j, i, false), *rel = NULL;
    if (len == NULL)
        return NULL;
    if (parent != NULL && (rel = integer_sub(po, i, start, false)) == NULL) {
        vinfo_decref(len, po);
        return NULL;
    }
    if (rel != NULL)
        assert_nonneg(rel);
    vinfo_incref(i);
    return new_view(po, root, i, len, parent, rel);
}

/* ---- run-time helpers: CPython's loops on s[i:j] of a ready str ---- */

/* unicodeobject.c's BLOOM_MASK of a ready str, on 64-bit */
static unsigned long
bloom_mask(PyObject *sep)
{
    unsigned long mask = 0;
    Py_ssize_t k, n = PyUnicode_GET_LENGTH(sep);
    int kind = PyUnicode_KIND(sep);
    void *data = PyUnicode_DATA(sep);
    for (k = 0; k < n; k++)
        mask |= 1UL << (PyUnicode_READ(kind, data, k) & 63);
    return mask;
}

/* A helper giving two bounds returns the first and leaves the second
   here, which the code loads right after the call (VIEW_BOUND_end is
   mutable, so it is never folded or kept): only the call stands between
   the store and the load. */
struct view_bound {
    Py_ssize_t end;
};
static struct view_bound view_bound;
#define VIEW_BOUND_end \
    FMUT(NONNEG_FIELD(struct view_bound, end, NO_PREV_FIELD))

/* the bound the helper just called left */
static vinfo_t *
view_bound_end(PsycoObject *po)
{
    vinfo_t *g = vinfo_new(CompileTime_New((long)&view_bound));
    vinfo_t *r = psyco_get_field(po, g, VIEW_BOUND_end);
    vinfo_decref(g, po);
    return r;
}

/* the body once per kind, with 'd' the characters and SPACE CPython's
   whitespace test for them; a compact ASCII string first, its test the
   table (do_strip's ASCII arm) */
#define FOR_KIND(s, BODY)                                               \
    if (PyUnicode_IS_COMPACT_ASCII(s)) {                                \
        const Py_UCS1 *d = (const Py_UCS1 *)((PyASCIIObject *)(s) + 1); \
        BODY(ASCII_SPACE);                                              \
    }                                                                   \
    switch (PyUnicode_KIND(s)) {                                        \
        case PyUnicode_1BYTE_KIND: {                                    \
            const Py_UCS1 *d = PyUnicode_1BYTE_DATA(s);                 \
            BODY(Py_UNICODE_ISSPACE);                                   \
        }                                                               \
        case PyUnicode_2BYTE_KIND: {                                    \
            const Py_UCS2 *d = PyUnicode_2BYTE_DATA(s);                 \
            BODY(Py_UNICODE_ISSPACE);                                   \
        }                                                               \
        default: {                                                      \
            const Py_UCS4 *d = PyUnicode_4BYTE_DATA(s);                 \
            BODY(Py_UNICODE_ISSPACE);                                   \
        }                                                               \
    }
#define ASCII_SPACE(ch) (ascii_whitespace[ch])

/* do_strip's and _PyUnicode_XStrip's loops on s[i:j] (striptype as
   there): the new i, and the new j in view_bound */
#define STRIP_LOOPS(TEST)                 \
    if (striptype != RIGHTSTRIP)          \
        while (i < j && TEST(d[i])) i++;  \
    if (striptype != LEFTSTRIP) {         \
        j--;                              \
        while (j >= i && TEST(d[j])) j--; \
        j++;                              \
    }                                     \
    view_bound.end = j;                   \
    return i

#define STRIP_WS(SPACE) STRIP_LOOPS(SPACE)
static Py_ssize_t
cimpl_strip_ws(PyObject *s, Py_ssize_t i, Py_ssize_t j, long striptype)
{
    FOR_KIND(s, STRIP_WS)
}
#undef STRIP_WS

/* with sep's bloom mask */
static Py_ssize_t
cimpl_strip_chars(PyObject *s, Py_ssize_t i, Py_ssize_t j, long striptype,
                  PyObject *sep, unsigned long mask)
{
    Py_ssize_t seplen = PyUnicode_GET_LENGTH(sep);
#define IN_SEP(ch)                    \
    ((mask & (1UL << ((ch) & 63))) && \
     PyUnicode_FindChar(sep, ch, 0, seplen, 1) >= 0)
#define STRIP_SEP(SPACE) STRIP_LOOPS(IN_SEP)
    FOR_KIND(s, STRIP_SEP)
#undef STRIP_SEP
#undef IN_SEP
}
#undef STRIP_LOOPS

/* split.h:split_whitespace's two loops on s[i:n]: where the next item
   starts (-1 if none does), and where it ends in view_bound */
#define SPLIT_WS(SPACE)                \
    while (i < n && SPACE(d[i])) i++;  \
    if (i == n)                        \
        return -1;                     \
    j = i + 1;                         \
    while (j < n && !SPACE(d[j])) j++; \
    view_bound.end = j;                \
    return i
static Py_ssize_t
cimpl_split_ws(PyObject *s, Py_ssize_t i, Py_ssize_t n)
{
    Py_ssize_t j;
    FOR_KIND(s, SPLIT_WS)
}
#undef SPLIT_WS
#undef ASCII_SPACE
#undef FOR_KIND

/* where the item at i ends: the next 'sep' (one character) before n, or
   n */
static Py_ssize_t
cimpl_split_char_end(PyObject *s, Py_ssize_t i, Py_ssize_t n, Py_UCS4 ch)
{
    Py_ssize_t r = PyUnicode_FindChar(s, ch, i, n, 1);
    return r < 0 ? n : r;
}

/* the same for a longer 'sep' (ASCII 's', so no conversion of 'sep') */
static Py_ssize_t
cimpl_split_sep_end(PyObject *s, Py_ssize_t i, Py_ssize_t n, PyObject *sep)
{
    Py_ssize_t r = PyUnicode_Find(s, sep, i, n, 1);
    return r == -1 ? n : r; /* -2: an error */
}

/* find or rfind of 'sep' in s[i:j]: -1 not found, -2 an error */
static Py_ssize_t
cimpl_find(PyObject *s, Py_ssize_t i, Py_ssize_t j, PyObject *sep,
           long direction)
{
    return PyUnicode_Find(s, sep, i, j, (int)direction);
}

/* unicode_eq of s[i:i+n] and the str t, which may not be ready */
static int
cimpl_view_eq(PyObject *s, Py_ssize_t i, Py_ssize_t n, PyObject *t)
{
    int ks, kt;
    void *ds, *dt;
    Py_ssize_t k;
    if (PyUnicode_READY(t) == -1)
        return -1;
    if (PyUnicode_GET_LENGTH(t) != n)
        return 0;
    ks = PyUnicode_KIND(s);
    kt = PyUnicode_KIND(t);
    ds = PyUnicode_DATA(s);
    dt = PyUnicode_DATA(t);
    if (ks == kt)
        return memcmp((char *)ds + i * ks, dt, n * ks) == 0;
    for (k = 0; k < n; k++)
        if (PyUnicode_READ(ks, ds, i + k) != PyUnicode_READ(kt, dt, k))
            return 0;
    return 1;
}

/* the same of s[i:i+n] and t[j:j+m] */
static int
cimpl_views_eq(PyObject *s, Py_ssize_t i, Py_ssize_t n, PyObject *t,
               Py_ssize_t j, Py_ssize_t m)
{
    int ks = PyUnicode_KIND(s), kt = PyUnicode_KIND(t);
    void *ds = PyUnicode_DATA(s), *dt = PyUnicode_DATA(t);
    Py_ssize_t k;
    if (n != m)
        return 0;
    if (ks == kt)
        return memcmp((char *)ds + i * ks, (char *)dt + j * kt, n * ks) == 0;
    for (k = 0; k < n; k++)
        if (PyUnicode_READ(ks, ds, i + k) != PyUnicode_READ(kt, dt, j + k))
            return 0;
    return 1;
}

/* PyUnicode_Contains(s[i:i+n], sub) for a str 'sub' */
static int
cimpl_view_contains(PyObject *s, Py_ssize_t i, Py_ssize_t n, PyObject *sub)
{
    Py_ssize_t r = PyUnicode_Find(s, sub, i, i + n, 1);
    return r == -2 ? -1 : r >= 0;
}

/* a helper's call: never CfPure, as some leave a bound in view_bound */
#define VIEW_HELPER (CfReturnTypeLong | CfNoPython | CfNoBlock)

/* unicode_richcompare compares any two str instances, subclasses included
   (an override in a subclass is its own slot, tried by the caller); anything
   else is NotImplemented */
static bool
both_str(vinfo_t *v, vinfo_t *w)
{
    PyTypeObject *vtp = Psyco_KnownType(v);
    PyTypeObject *wtp = Psyco_KnownType(w);
    return vtp != NULL && wtp != NULL &&
           PyType_IsSubtype(vtp, &PyUnicode_Type) &&
           PyType_IsSubtype(wtp, &PyUnicode_Type);
}

/* le_unicode_eq needs both strings ready; a failure to ready one, which
   only running out of memory can cause, leaves its MemoryError set and
   compares unequal */
static int
cimpl_unicode_eq(PyObject *a, PyObject *b)
{
    return a == b || (PyUnicode_READY(a) == 0 && PyUnicode_READY(b) == 0 &&
                      le_unicode_eq(a, b));
}

/* the same for two ready strings of one length that are not the same
   object: two cached hashes that differ say unequal */
static int
cimpl_unicode_eq_rest(PyObject *a, PyObject *b)
{
    Py_hash_t ha = ((PyASCIIObject *)a)->hash;
    Py_hash_t hb = ((PyASCIIObject *)b)->hash;
    if (ha != -1 && hb != -1 && ha != hb)
        return 0;
    return le_unicode_eq(a, b);
}

/* unicode_richcompare's ordering of two str: 1 or 0, -1 with an error set
   (PyUnicode_Compare readies them) */
static int
cimpl_unicode_order(PyObject *a, PyObject *b, long op)
{
    int c = a == b ? 0 : PyUnicode_Compare(a, b);
    if (c == -1 && PyErr_Occurred())
        return -1;
    switch (op) {
        case Py_LT:
            return c < 0;
        case Py_LE:
            return c <= 0;
        case Py_GT:
            return c > 0;
        default:
            return c >= 0;
    }
}

/* == of two str, one a view at least: a known int, 1 if equal */
static vinfo_t *
views_eq(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    vinfo_t **a, **b;
    if (!is_view(v)) {
        vinfo_t *t = v;
        v = w;
        w = t;
    }
    a = v->array->items;
    if (!is_view(w))
        return psyco_generic_call(
            po, cimpl_view_eq, CfCommonIntBoolOrError | CfNoPython | CfNoBlock,
            "vvvv", a[iVIEW_ROOT], a[iVIEW_START], a[iUNICODE_LENGTH], w);
    b = w->array->items;
    return psyco_generic_call(
        po, cimpl_views_eq, CfReturnTypeInt | CfNoPython | CfNoBlock | CfPure,
        "vvvvvv", a[iVIEW_ROOT], a[iVIEW_START], a[iUNICODE_LENGTH],
        b[iVIEW_ROOT], b[iVIEW_START], b[iUNICODE_LENGTH]);
}

static int
cimpl_casemap_eq(PyObject *root, Py_ssize_t start, Py_ssize_t n, long upper,
                 PyObject *t);

/* the state byte has all of 'bits' at run time: a condition code */
static condition_code_t
state_has(PsycoObject *po, vinfo_t *v, int bits)
{
    vinfo_t *st, *vbits, *m;
    condition_code_t cc;
    if (bits == 0)
        return CC_ALWAYS_TRUE;
    st = psyco_get_const(po, v, UNICODE_state);
    if (st == NULL)
        return CC_ERROR;
    vbits = vinfo_new(CompileTime_New(bits));
    m = integer_and(po, st, vbits);
    vinfo_decref(vbits, po);
    if (m == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, m, bits, Py_EQ);
    vinfo_decref(m, po);
    return cc;
}

/* a constant exact str that is ready, or NULL */
static PyObject *
const_str(vinfo_t *v)
{
    PyObject *o;
    if (!is_compiletime(v->source))
        return NULL;
    o = (PyObject *)CompileTime_Get(v->source)->value;
    return o != NULL && PyUnicode_CheckExact(o) && PyUnicode_IS_READY(o)
               ? o
               : NULL;
}

/* ---- forms: where compiled code finds a str's characters ---- */

/* the kind and data offset of a compact str of form 'form': 1, else 0 */
static int
form_decode(long form, int *kind, long *data)
{
    int k;
    if (form == form_ascii) {
        *kind = PyUnicode_1BYTE_KIND;
        *data = data_ascii;
        return 1;
    }
    for (k = 1; k <= 4; k *= 2)
        if (form == form_kind[k]) {
            *kind = k;
            *data = data_compact;
            return 1;
        }
    return 0;
}

/* the kind of an exact str's characters (1, 2 or 4) and where they start
   in it, read once: a constant's now, a run-time one's form promoted and
   kept (iSTR_FORM), so each form seen gets code of its own and the code
   after it reads the characters with no test. 1; 0 where compiled code
   doesn't read its characters (not exact, virtual, not compact or not
   ready); -1 on an error or promotion. The ASCII form is the one whose
   data starts at data_ascii. */
static int
str_form(PsycoObject *po, vinfo_t *v, int *kind, long *data)
{
    vinfo_t *vf;
    long form;
    if (is_compiletime(v->source)) {
        PyObject *s = const_str(v);
        if (s == NULL || !PyUnicode_IS_COMPACT(s))
            return 0;
        *kind = PyUnicode_KIND(s);
        *data = (char *)PyUnicode_DATA(s) - (char *)s;
        return 1;
    }
    if (is_virtualtime(v->source) || Psyco_KnownType(v) != &PyUnicode_Type)
        return 0;
    vf = vinfo_getitem(v, iSTR_FORM);
    if (vf == NULL) {
        vinfo_t *st = psyco_get_const(po, v, UNICODE_state), *mask;
        if (st == NULL)
            return -1;
        mask = vinfo_new(CompileTime_New(form_mask));
        vf = integer_and(po, st, mask);
        vinfo_decref(mask, po);
        if (vf == NULL)
            return -1;
        vinfo_setitem(po, v, iSTR_FORM, vf);
        /* the form says all the state word is read for: kept, it would
           hold a register through every loop over the string */
        vinfo_setitem(po, v, FIELD_INDEX(UNICODE_state), NULL);
    }
    form = psyco_atcompiletime(po, vf);
    if (form == -1 && PycException_Occurred(po))
        return -1;
    return form_decode(form, kind, data);
}

DEFINEFN int
PsycoUnicode_Form(PsycoObject *po, vinfo_t *v, int *kind, long *data)
{
    return str_form(po, v, kind, data);
}

/* the code point at index i (in bounds) of a str of that kind and data */
static vinfo_t *
read_char(PsycoObject *po, vinfo_t *s, int kind, long data, vinfo_t *i)
{
    defield_t df = kind == PyUnicode_1BYTE_KIND   ? DEF_ARRAY(Py_UCS1, data)
                   : kind == PyUnicode_2BYTE_KIND ? DEF_ARRAY(Py_UCS2, data)
                                                  : DEF_ARRAY(Py_UCS4, data);
    vinfo_t *ch = psyco_get_field_array(po, s, df, i);
    if (ch != NULL && is_runtime(ch->source))
        assert_nonneg(ch);
    return ch;
}

/* ---- characters ---- */

/* A one-character str not made yet (s[i], an item of a for loop over a
   str, chr(n)), as Psyco's virtual characters were for Python 2's str: its
   code point, a raw int, past the fields, and its length, the real string's 1.
   'narrow' (a constant 1, or absent) says the code point came from a 1-byte
   string, so is below 256. ord() is the code point; ==, != and the orderings
   against another character or a constant compare ints; 'in' a constant str or
   frozenset is a range or table test. Anything else makes it real: below 256
   CPython's cached string (latin1[]), as unicode_char gives, from 256 up
   PyUnicode_FromOrdinal, a new object, made once per character: weight
   F at calls, so one that isn't inlined, which would make an object of
   its own from the same character, gets it made; an inlined body shares
   it (psyfunc.c:instance_spared). */
#define iCHAR_CODE FIELDS_TOTAL(UNICODE_state)
#define iCHAR_NARROW (iCHAR_CODE + 1)
#define CHAR_TOTAL (iCHAR_CODE + 2)

static source_virtual_t psyco_computed_char;

DEFINEFN void
PsycoUnicode_Forms(unsigned char *mask, unsigned char *ascii,
                   unsigned char *kind1, long *dascii, long *dcompact)
{
    *mask = form_mask;
    *ascii = form_ascii;
    *kind1 = form_kind[1];
    *dascii = data_ascii;
    *dcompact = data_compact;
}

DEFINEFN bool
PsycoUnicode_IsChar(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_char);
}

/* consumes 'code' */
static vinfo_t *
new_char(vinfo_t *code, bool narrow)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_computed_char));
    vinfo_t **items;
    v->array = array_new(CHAR_TOTAL);
    items = v->array->items;
    items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyUnicode_Type));
    items[iUNICODE_LENGTH] = vinfo_new(CompileTime_New(1));
    if (is_runtime(code->source))
        assert_nonneg(code);
    items[iCHAR_CODE] = code;
    if (narrow)
        items[iCHAR_NARROW] = vinfo_new(CompileTime_New(1));
    return v;
}

DEFINEFN vinfo_t *
PsycoUnicode_Char(PsycoObject *po, vinfo_t *code)
{
    vinfo_incref(code);
    return new_char(code, false);
}

static vinfo_t *
char_code(vinfo_t *v)
{
    return v->array->items[iCHAR_CODE];
}

DEFINEFN vinfo_t *
PsycoUnicode_CharCode(vinfo_t *v)
{
    return PsycoUnicode_IsChar(v) ? char_code(v) : NULL;
}

DEFINEFN vinfo_t *
PsycoUnicode_SmallCharCode(vinfo_t *v)
{
    vinfo_t *code;
    if (!PsycoUnicode_IsChar(v))
        return NULL;
    code = char_code(v);
    if (vinfo_getitem(v, iCHAR_NARROW) != NULL ||
        (is_compiletime(code->source) &&
         CompileTime_Get(code->source)->value < 256))
        return code;
    return NULL;
}

/* latin1[code], a code below 256 */
static vinfo_t *
latin1_load(PsycoObject *po, vinfo_t *code)
{
    vinfo_t *table = vinfo_new(CompileTime_New((long)latin1));
    vinfo_t *r = psyco_get_field_array(po, table,
                                       FPYREF(DEF_ARRAY(PyObject *, 0)), code);
    vinfo_decref(table, po);
    return r;
}

static bool
compute_char(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *code = char_code(v), *r;
    if (is_compiletime(code->source) &&
        CompileTime_Get(code->source)->value < 256) {
        PyObject *o = latin1[CompileTime_Get(code->source)->value];
        Py_INCREF(o);
        r = vinfo_new(CompileTime_NewSk(sk_new((long)o, SkFlagPyObj)));
    }
    else {
        condition_code_t cc =
            vinfo_getitem(v, iCHAR_NARROW) != NULL
                ? CC_ALWAYS_TRUE
                : integer_cmp_i(po, code, 256, Py_LT | COMPARE_UNSIGNED);
        if (cc == CC_ERROR)
            return false;
        if (runtime_condition_t(po, cc))
            r = latin1_load(po, code);
        else
            r = psyco_generic_call(po, PyUnicode_FromOrdinal,
                                   CfCommonNewRefPyObject | CfNoPython, "v",
                                   code);
    }
    if (r == NULL)
        return false;
    /* the length stays: it is the real string's */
    vinfo_array_shrink(po, v, iCHAR_CODE);
    vinfo_move(po, v, r);
    return true;
}

static PyObject *
direct_compute_char(vinfo_t *v, char *data)
{
    long c = direct_read_vinfo(vinfo_getitem(v, iCHAR_CODE), data);
    if (c == -1 && PyErr_Occurred())
        return NULL;
    return PyUnicode_FromOrdinal((int)c);
}

#define CHAR_NOT_ONE ((vinfo_t *)1)

/* the operation of 'b op a' for 'a op b' */
static const int swapped_op[] = {Py_GT, Py_GE, Py_EQ, Py_NE, Py_LT, Py_LE};

/* x | (a ^ b), consuming x */
static vinfo_t *
or_diff(PsycoObject *po, vinfo_t *x, vinfo_t *a, vinfo_t *b)
{
    vinfo_t *d, *r;
    if (x == NULL)
        return NULL;
    d = integer_xor(po, a, b);
    r = d == NULL ? NULL : integer_or(po, x, d);
    vinfo_xdecref(d, po);
    vinfo_decref(x, po);
    return r;
}

/* a == w for the code point a of a character and w a run-time exact str:
   w is one character, a. CC_ALWAYS_FALSE with *done false where w's
   characters aren't read here. */
static condition_code_t
char_eq_str(PsycoObject *po, vinfo_t *a, vinfo_t *w, bool *done)
{
    int kind;
    long data;
    vinfo_t *len, *zero, *ch, *one, *x;
    condition_code_t cc;
    *done = false;
    switch (str_form(po, w, &kind, &data)) {
        case -1:
            return CC_ERROR;
        case 0:
            return CC_ALWAYS_FALSE;
    }
    *done = true;
    len = psyco_get_const(po, w, UNICODE_length);
    if (len == NULL)
        return CC_ERROR;
    /* the first character, or the terminating 0 of '' */
    zero = psyco_vi_Zero();
    ch = read_char(po, w, kind, data, zero);
    vinfo_decref(zero, po);
    if (ch == NULL)
        return CC_ERROR;
    one = vinfo_new(CompileTime_New(1));
    x = integer_xor(po, len, one);
    vinfo_decref(one, po);
    x = or_diff(po, x, ch, a);
    vinfo_decref(ch, po);
    if (x == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, x, 0, Py_EQ);
    vinfo_decref(x, po);
    return cc;
}

/* v op w where one is a character and the other a character, a constant
   str or (for == and !=) a run-time exact str: a known bool, made from
   int compares; CHAR_NOT_ONE otherwise */
static vinfo_t *
char_compare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    PyObject *k;
    vinfo_t *a;
    condition_code_t cc;
    if (!PsycoUnicode_IsChar(v)) {
        vinfo_t *t = v;
        if (!PsycoUnicode_IsChar(w))
            return CHAR_NOT_ONE;
        v = w;
        w = t;
        op = swapped_op[op];
    }
    a = char_code(v);
    if (PsycoUnicode_IsChar(w))
        cc = integer_cmp(po, a, char_code(w), op);
    else if ((k = const_str(w)) != NULL) {
        Py_ssize_t n = PyUnicode_GET_LENGTH(k);
        long k0 = n > 0 ? (long)PyUnicode_READ_CHAR(k, 0) : 0;
        if (n == 0)
            cc = op == Py_NE || op == Py_GT || op == Py_GE ? CC_ALWAYS_TRUE
                                                           : CC_ALWAYS_FALSE;
        else if (n == 1)
            cc = integer_cmp_i(po, a, k0, op);
        else
            /* a shorter string with an equal first character is less */
            switch (op) {
                case Py_EQ:
                    cc = CC_ALWAYS_FALSE;
                    break;
                case Py_NE:
                    cc = CC_ALWAYS_TRUE;
                    break;
                case Py_LT:
                case Py_LE:
                    cc = integer_cmp_i(po, a, k0, Py_LE);
                    break;
                default:
                    cc = integer_cmp_i(po, a, k0, Py_GT);
                    break;
            }
    }
    else if ((op == Py_EQ || op == Py_NE) && is_runtime(w->source)) {
        bool done;
        cc = char_eq_str(po, a, w, &done);
        if (cc != CC_ERROR && !done)
            return CHAR_NOT_ONE;
        if (cc != CC_ERROR && op == Py_NE)
            cc = INVERT_CC(cc);
    }
    else
        return CHAR_NOT_ONE;
    if (cc == CC_ERROR)
        return NULL;
    return PsycoBool_FromCondition(po, cc);
}

/* ---- == and != of strings ---- */

/* the C call */
static condition_code_t
eq_call(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    condition_code_t cc;
    vinfo_t *x = psyco_generic_call(po, cimpl_unicode_eq,
                                    CfPure | CfReturnTypeInt, "vv", v, w);
    if (x == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, x);
    vinfo_decref(x, po);
    return cc;
}

static condition_code_t
eq_const(PsycoObject *po, vinfo_t *v, vinfo_t *w, PyObject *k);

/* x | ((word i of the characters of v, which start at 'data') ^ k) & mask),
   consuming x */
static vinfo_t *
or_word_diff(PsycoObject *po, vinfo_t *x, vinfo_t *v, long data, vinfo_t *i,
             uint64_t k, uint64_t mask)
{
    vinfo_t *word, *vk, *d, *t;
    if (x == NULL)
        return NULL;
    word = psyco_get_field_array(po, v, DEF_ARRAY(long, data), i);
    if (word == NULL) {
        vinfo_decref(x, po);
        return NULL;
    }
    vk = vinfo_new(CompileTime_New((long)k));
    d = integer_xor(po, word, vk);
    vinfo_decref(vk, po);
    vinfo_decref(word, po);
    if (d != NULL && mask != ~(uint64_t)0) {
        vk = vinfo_new(CompileTime_New((long)mask));
        t = integer_and(po, d, vk);
        vinfo_decref(vk, po);
        vinfo_decref(d, po);
        d = t;
    }
    t = d == NULL ? NULL : integer_or(po, x, d);
    vinfo_xdecref(d, po);
    vinfo_decref(x, po);
    return t;
}

/* v == k for v a run-time exact str and k a compact constant of at most
   EQ_WORDS_MAX bytes. Kinds are canonical, so a compact v of another form
   is unequal; one that isn't compact (or ready) goes to the C call. Then
   PsycoWords_Eq on its characters, which are 8-aligned in every form. */
static condition_code_t
eq_const(PsycoObject *po, vinfo_t *v, vinfo_t *w, PyObject *k)
{
    Py_ssize_t n = PyUnicode_GET_LENGTH(k);
    long bytes = n * PyUnicode_KIND(k);
    long data = (char *)PyUnicode_DATA(k) - (char *)k;
    long kform = *(unsigned char *)&((PyASCIIObject *)k)->state & form_mask;
    vinfo_t *vf = vinfo_getitem(v, iSTR_FORM), *len;
    condition_code_t cc;
    if (vf != NULL && is_compiletime(vf->source)) {
        int vkind;
        long vdata, form = CompileTime_Get(vf->source)->value;
        if (form != kform)
            return form_decode(form, &vkind, &vdata) ? CC_ALWAYS_FALSE
                                                     : eq_call(po, v, w);
    }
    else {
        vinfo_t *st = psyco_get_const(po, v, UNICODE_state), *vm, *m;
        if (st == NULL)
            return CC_ERROR;
        vm = vinfo_new(CompileTime_New(form_mask));
        m = integer_and(po, st, vm);
        vinfo_decref(vm, po);
        if (m == NULL)
            return CC_ERROR;
        cc = integer_cmp_i(po, m, kform, Py_EQ);
        vinfo_decref(m, po);
        if (cc == CC_ERROR)
            return CC_ERROR;
        if (!runtime_condition_t(po, cc))
            return eq_call(po, v, w);
    }
    len = psyco_get_const(po, v, UNICODE_length);
    if (len == NULL)
        return CC_ERROR;
    return PsycoWords_Eq(po, v, len, data, PyUnicode_DATA(k), n, bytes);
}

DEFINEFN condition_code_t
PsycoWords_Eq(PsycoObject *po, vinfo_t *v, vinfo_t *len, long data,
              const void *k, Py_ssize_t n, long bytes)
{
    uint64_t words[2] = {0, 0};
    vinfo_t *vn, *x, *i;
    condition_code_t cc;
    memcpy(words, k, bytes);
    vn = vinfo_new(CompileTime_New(n));
    x = integer_xor(po, len, vn);
    vinfo_decref(vn, po);
    if (bytes > 0) {
        i = psyco_vi_Zero();
        x = or_word_diff(
            po, x, v, data, i, words[0],
            bytes >= 8 ? ~(uint64_t)0 : ((uint64_t)1 << (8 * bytes)) - 1);
        vinfo_decref(i, po);
    }
    if (bytes > 8 && x != NULL) {
        cc = integer_cmp_i(po, len, n, Py_EQ);
        if (cc == CC_ERROR) {
            vinfo_decref(x, po);
            return CC_ERROR;
        }
        i = psyco_vinfo_condition(po, cc);
        x = i == NULL
                ? (vinfo_decref(x, po), NULL)
                : or_word_diff(po, x, v, data, i, words[1],
                               bytes >= 16
                                   ? ~(uint64_t)0
                                   : ((uint64_t)1 << (8 * (bytes - 8))) - 1);
        vinfo_xdecref(i, po);
    }
    if (x == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, x, 0, Py_EQ);
    vinfo_decref(x, po);
    return cc;
}

/* v == w for two run-time exact str: the same object, then the lengths,
   then a C call that compares cached hashes and the characters */
static condition_code_t
eq_runtime(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    condition_code_t cc;
    vinfo_t *lv, *lw, *x;
    cc = state_has(po, v, str_ready_bit);
    if (cc == CC_ERROR)
        return CC_ERROR;
    if (!runtime_condition_t(po, cc))
        return eq_call(po, v, w);
    cc = state_has(po, w, str_ready_bit);
    if (cc == CC_ERROR)
        return CC_ERROR;
    if (!runtime_condition_t(po, cc))
        return eq_call(po, v, w);
    cc = integer_cmp(po, v, w, Py_EQ);
    if (cc == CC_ERROR)
        return CC_ERROR;
    if (runtime_condition_f(po, cc))
        return CC_ALWAYS_TRUE;
    lv = psyco_get_const(po, v, UNICODE_length);
    lw = lv == NULL ? NULL : psyco_get_const(po, w, UNICODE_length);
    if (lw == NULL)
        return CC_ERROR;
    cc = integer_cmp(po, lv, lw, Py_NE);
    if (cc == CC_ERROR)
        return CC_ERROR;
    if (runtime_condition_f(po, cc))
        return CC_ALWAYS_FALSE;
    x = psyco_generic_call(po, cimpl_unicode_eq_rest,
                           CfPure | CfReturnTypeInt | CfNoPython | CfNoBlock,
                           "vv", v, w);
    if (x == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, x);
    vinfo_decref(x, po);
    return cc;
}

/* v == w, neither a view, a case map nor a character */
static condition_code_t
str_eq(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    PyObject *k;
    if (const_str(v) != NULL) {
        vinfo_t *t = v;
        v = w;
        w = t;
    }
    k = const_str(w);
    if (is_runtime(v->source) && Psyco_KnownType(v) == &PyUnicode_Type) {
        if (k != NULL) {
            if (PyUnicode_IS_COMPACT(k) &&
                PyUnicode_GET_LENGTH(k) * PyUnicode_KIND(k) <= EQ_WORDS_MAX)
                return eq_const(po, v, w, k);
        }
        else if (is_runtime(w->source) &&
                 Psyco_KnownType(w) == &PyUnicode_Type)
            return eq_runtime(po, v, w);
    }
    return eq_call(po, v, w);
}

/* unicode_richcompare. Strings are immutable, so two constants compare at
   compile time; anything else gives a known bool, not a new object to test
   with PyObject_IsTrue: == and != inline (str_eq) or by a C call, the
   orderings by a C call returning an int. */
static vinfo_t *
punicode_richcompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    vinfo_t *x;
    condition_code_t cc;
    if (!both_str(v, w))
        return psyco_vi_NotImplemented();
    if (op == Py_EQ || op == Py_NE) {
        x = PsycoUnicode_BuiltEq(po, v, w);
        if (x != VINFO_OK)
            goto eq;
    }
    if ((op == Py_EQ || op == Py_NE) &&
        ((is_casemap(v) && !is_virtualtime(w->source)) ||
         (is_casemap(w) && !is_virtualtime(v->source)))) {
        vinfo_t *m = is_casemap(v) ? v : w, *t = m == v ? w : v;
        vinfo_t **a = m->array->items;
        x = psyco_generic_call(po, cimpl_casemap_eq,
                               CfCommonIntBoolOrError | CfNoPython | CfNoBlock,
                               "vvvvv", a[iCASE_ROOT], a[iCASE_START],
                               a[iUNICODE_LENGTH], a[iCASE_UPPER], t);
        goto eq;
    }
    if ((op == Py_EQ || op == Py_NE) && (is_view(v) || is_view(w))) {
        x = views_eq(po, v, w);
        goto eq;
    }
    x = char_compare(po, v, w, op);
    if (x != CHAR_NOT_ONE)
        return x;
    if (is_compiletime(v->source) && is_compiletime(w->source)) {
        PyObject *r = PyUnicode_Type.tp_richcompare(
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
    if (op != Py_EQ && op != Py_NE) {
        x = psyco_generic_call(po, cimpl_unicode_order,
                               CfCommonIntBoolOrError | CfNoPython | CfNoBlock,
                               "vvl", v, w, (long)op);
        if (x == NULL)
            return NULL;
        cc = integer_non_null(po, x);
        vinfo_decref(x, po);
        if (cc == CC_ERROR)
            return NULL;
        return PsycoBool_FromCondition(po, cc);
    }
    cc = str_eq(po, v, w);
    goto known;
eq:
    if (x == NULL)
        return NULL;
    cc = integer_non_null(po, x);
    vinfo_decref(x, po);
known:
    if (cc == CC_ERROR)
        return NULL;
    if (op == Py_NE)
        cc = INVERT_CC(cc);
    return PsycoBool_FromCondition(po, cc);
}

/* unicode_subscript's integer case, for any str */
static PyObject *
cimpl_unicode_item(PyObject *s, Py_ssize_t i)
{
    if (PyUnicode_READY(s) == -1)
        return NULL;
    if (i < 0)
        i += PyUnicode_GET_LENGTH(s);
    if (i < 0 || i >= PyUnicode_GET_LENGTH(s)) {
        PyErr_SetString(PyExc_IndexError, LE_MSG_STR_INDEX_RANGE);
        return NULL;
    }
    return PyUnicode_FromOrdinal(PyUnicode_READ_CHAR(s, i));
}

/* the same for i of the view s[start:start+n] of a ready str */
static PyObject *
cimpl_view_item(PyObject *s, Py_ssize_t start, Py_ssize_t n, Py_ssize_t i)
{
    if (i < 0)
        i += n;
    if (i < 0 || i >= n) {
        PyErr_SetString(PyExc_IndexError, LE_MSG_STR_INDEX_RANGE);
        return NULL;
    }
    return PyUnicode_FromOrdinal(PyUnicode_READ_CHAR(s, start + i));
}

/* unicode_subscript's integer case then unicode_getitem, inline where the
   string's form is known (str_form): a character, not made yet. A view
   reads its root's character, the one its Substring would hold. */
static vinfo_t *
punicode_item(PsycoObject *po, vinfo_t *v, vinfo_t *i)
{
    int kind;
    long data;
    vinfo_t *root = v, *vlen, *ch, *release_me = NULL;
    condition_code_t cc;

    if (is_view(v))
        root = v->array->items[iVIEW_ROOT];
    switch (str_form(po, root, &kind, &data)) {
        case -1:
            return NULL;
        case 0:
            goto helper;
    }

    if (root != v)
        vlen = v->array->items[iUNICODE_LENGTH];
    else if ((vlen = psyco_get_const(po, v, UNICODE_length)) == NULL)
        return NULL;
    cc = integer_cmp_i(po, i, 0, Py_LT);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc)) {
        release_me = i = integer_add(po, i, vlen, false);
        if (i == NULL)
            return NULL;
    }
    else
        assert_nonneg(i);
    cc = integer_cmp(po, i, vlen, Py_GE | COMPARE_UNSIGNED);
    if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
        if (cc != CC_ERROR)
            PycException_SetString(po, PyExc_IndexError,
                                   LE_MSG_STR_INDEX_RANGE);
        vinfo_xdecref(release_me, po);
        return NULL;
    }
    if (root != v) {
        vinfo_t *idx = integer_add(po, i, v->array->items[iVIEW_START], false);
        vinfo_xdecref(release_me, po);
        if (idx == NULL)
            return NULL;
        assert_nonneg(idx);
        release_me = i = idx;
    }
    ch = read_char(po, root, kind, data, i);
    vinfo_xdecref(release_me, po);
    if (ch == NULL)
        return NULL;
    return new_char(ch, kind == PyUnicode_1BYTE_KIND);

helper:
    if (root != v) {
        vinfo_t **a = v->array->items;
        return psyco_generic_call(
            po, cimpl_view_item,
            CfCommonNewRefPyObject | CfNoPython | CfNoBlock, "vvvv", root,
            a[iVIEW_START], a[iUNICODE_LENGTH], i);
    }
    return psyco_generic_call(po, cimpl_unicode_item, CfCommonNewRefPyObject,
                              "vv", v, i);
}

/* The next character of a str iterator at 'index' over 'seq': 1 with *r
   the character; 0 at the end; 2 where its characters aren't read here;
   -1 on an error or promotion */
DEFINEFN int
PsycoUnicode_IterChar(PsycoObject *po, vinfo_t *seq, vinfo_t *index,
                      vinfo_t **r)
{
    int kind;
    long data;
    vinfo_t *len, *ch;
    condition_code_t cc;
    switch (str_form(po, seq, &kind, &data)) {
        case -1:
            return -1;
        case 0:
            return 2;
    }
    len = psyco_get_const(po, seq, UNICODE_length);
    if (len == NULL)
        return -1;
    cc = integer_cmp(po, index, len, Py_GE | COMPARE_UNSIGNED);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return 0;
    ch = read_char(po, seq, kind, data, index);
    if (ch == NULL)
        return -1;
    *r = new_char(ch, kind == PyUnicode_1BYTE_KIND);
    return 1;
}

/* unicode_iter: a virtual iterator over an exact str whose form is known,
   of the type CPython's would have (an ASCII one where the build has
   one) */
static getiterfunc unicode_iter;

static vinfo_t *
punicode_iter(PsycoObject *po, vinfo_t *s)
{
    int kind;
    long data;
    if (Psyco_KnownType(s) == &PyUnicode_Type) {
        if (is_virtualtime(s->source) && !compute_vinfo(s, po))
            return NULL;
        switch (str_form(po, s, &kind, &data)) {
            case -1:
                return NULL;
            case 1:
                return PsycoStrIter_New(po, s, data == data_ascii);
        }
    }
    return psyco_generic_call(po, unicode_iter, CfCommonNewRefPyObject, "v",
                              s);
}

/* ord() of a character or of an exact str whose form is known: a new
   reference to the code point, a word; CHAR_NOT_ONE for anything else,
   and on the path where the str isn't one character */
DEFINEFN vinfo_t *
PsycoUnicode_Ord(PsycoObject *po, vinfo_t *v)
{
    int kind;
    long data;
    vinfo_t *len, *zero, *r;
    condition_code_t cc;
    if (PsycoUnicode_IsChar(v)) {
        vinfo_incref(char_code(v));
        return char_code(v);
    }
    switch (str_form(po, v, &kind, &data)) {
        case -1:
            return NULL;
        case 0:
            return CHAR_NOT_ONE;
    }
    len = psyco_get_const(po, v, UNICODE_length);
    if (len == NULL)
        return NULL;
    cc = integer_cmp_i(po, len, 1, Py_EQ);
    if (cc == CC_ERROR)
        return NULL;
    if (!runtime_condition_t(po, cc))
        return CHAR_NOT_ONE;
    zero = psyco_vi_Zero();
    r = read_char(po, v, kind, data, zero);
    vinfo_decref(zero, po);
    return r;
}

/* ---- 'in' a constant set of characters ---- */

static int
cmp_ucs4(const void *a, const void *b)
{
    Py_UCS4 x = *(const Py_UCS4 *)a, y = *(const Py_UCS4 *)b;
    return x < y ? -1 : x > y;
}

/* the 1-character strings of a frozenset of exact str, or the characters
   of a str, into 'out' (at most 'max'), sorted, with no repeats: their
   count, or -1 where the set holds another value or more than 'max' */
static Py_ssize_t
const_chars(PyObject *k, Py_UCS4 *out, Py_ssize_t max)
{
    Py_ssize_t n = 0, i, j;
    if (PyUnicode_Check(k)) {
        if (PyUnicode_GET_LENGTH(k) > max)
            return -1;
        for (i = 0; i < PyUnicode_GET_LENGTH(k); i++)
            out[n++] = PyUnicode_READ_CHAR(k, i);
    }
    else {
        PyObject *it, *e;
        if (PySet_GET_SIZE(k) > max || (it = PyObject_GetIter(k)) == NULL) {
            PyErr_Clear();
            return -1;
        }
        while ((e = PyIter_Next(it)) != NULL) {
            if (!PyUnicode_CheckExact(e) || !PyUnicode_IS_READY(e))
                n = -1;
            else if (n >= 0 && PyUnicode_GET_LENGTH(e) == 1)
                out[n++] = PyUnicode_READ_CHAR(e, 0);
            Py_DECREF(e);
        }
        Py_DECREF(it);
        if (PyErr_Occurred()) {
            PyErr_Clear();
            return -1;
        }
        if (n < 0)
            return -1;
    }
    qsort(out, n, sizeof(Py_UCS4), cmp_ucs4);
    for (i = j = 0; i < n; i++)
        if (j == 0 || out[j - 1] != out[i])
            out[j++] = out[i];
    return j;
}

/* 'ch in k' for a character ch and a constant k, a str or a frozenset of
   exact str (whose items equal a character only by being it): a known int,
   1 if in; CHAR_NOT_ONE where k holds other values or spreads too far */
DEFINEFN vinfo_t *
PsycoUnicode_CharIn(PsycoObject *po, vinfo_t *ch, PyObject *k)
{
    Py_UCS4 cps[CHAR_TABLE_MAX];
    Py_ssize_t n = const_chars(k, cps, CHAR_TABLE_MAX);
    if (n < 0)
        return CHAR_NOT_ONE;
    return PsycoCode_In(po, char_code(ch), cps, n);
}

/* the most windows of CHAR_TABLE_MAX code points PsycoCode_In tests */
#define CHAR_WINDOWS_MAX 4

static vinfo_t *
code_in_window(PsycoObject *po, vinfo_t *code, const Py_UCS4 *cps,
               Py_ssize_t n);

DEFINEFN vinfo_t *
PsycoCode_In(PsycoObject *po, vinfo_t *code, const Py_UCS4 *cps, Py_ssize_t n)
{
    Py_ssize_t i, start, windows = 0;
    vinfo_t *r = NULL, *w, *t;
    if (is_compiletime(code->source)) {
        long c = CompileTime_Get(code->source)->value;
        for (i = 0; i < n && (long)cps[i] != c; i++);
        return vinfo_new(CompileTime_New(i < n));
    }
    if (n == 0)
        return psyco_vi_Zero();
    /* the sorted code points in windows of at most CHAR_TABLE_MAX, each
       tested on its own, the results or-ed */
    for (start = i = 0; i < n; start = i, windows++) {
        while (i < n && (long)cps[i] - (long)cps[start] < CHAR_TABLE_MAX) i++;
        if (windows == CHAR_WINDOWS_MAX) {
            vinfo_xdecref(r, po);
            return CHAR_NOT_ONE;
        }
    }
    for (start = i = 0; i < n; start = i) {
        while (i < n && (long)cps[i] - (long)cps[start] < CHAR_TABLE_MAX) i++;
        w = code_in_window(po, code, cps + start, i - start);
        t = w == NULL || r == NULL ? w : integer_or(po, r, w);
        if (r != NULL)
            vinfo_xdecref(w, po);
        vinfo_xdecref(r, po);
        if (t == NULL)
            return NULL;
        r = t;
    }
    return r;
}

/* the same for n code points spanning at most CHAR_TABLE_MAX: a known 0
   or 1 */
static vinfo_t *
code_in_window(PsycoObject *po, vinfo_t *code, const Py_UCS4 *cps,
               Py_ssize_t n)
{
    vinfo_t *t, *in, *idx, *vt, *b, *vk, *r;
    long lo, span, size;
    Py_ssize_t i;
    condition_code_t cc;
    PyObject *table;
    lo = cps[0];
    span = (long)cps[n - 1] - lo + 1;
    if (span == n) {
        if (n == 1)
            cc = integer_cmp_i(po, code, lo, Py_EQ);
        else {
            t = integer_add_i(po, code, -lo, true);
            if (t == NULL)
                return NULL;
            cc = integer_cmp_i(po, t, span, Py_LT | COMPARE_UNSIGNED);
            vinfo_decref(t, po);
        }
        return cc == CC_ERROR ? NULL : psyco_vinfo_condition(po, cc);
    }
    for (size = 8; size < span; size *= 2);
    table = PyBytes_FromStringAndSize(NULL, size);
    if (table == NULL) {
        psyco_virtualize_exception(po);
        return NULL;
    }
    memset(PyBytes_AS_STRING(table), 0, size);
    for (i = 0; i < n; i++) PyBytes_AS_STRING(table)[cps[i] - lo] = 1;
    vt = vinfo_new(CompileTime_New((long)PyBytes_AS_STRING(table)));
    le_piece_keep(table);
    /* (code - lo) < span, and the table's byte at it, read in bounds */
    t = integer_add_i(po, code, -lo, true);
    if (t == NULL) {
        vinfo_decref(vt, po);
        return NULL;
    }
    cc = integer_cmp_i(po, t, span, Py_LT | COMPARE_UNSIGNED);
    in = cc == CC_ERROR ? NULL : psyco_vinfo_condition(po, cc);
    vk = vinfo_new(CompileTime_New(size - 1));
    idx = in == NULL ? NULL : integer_and(po, t, vk);
    vinfo_decref(vk, po);
    vinfo_decref(t, po);
    b = idx == NULL
            ? NULL
            : psyco_get_field_array(po, vt, DEF_ARRAY(uint8_t, 0), idx);
    vinfo_decref(vt, po);
    vinfo_xdecref(idx, po);
    r = b == NULL ? NULL : integer_and(po, in, b);
    vinfo_xdecref(b, po);
    vinfo_xdecref(in, po);
    return r;
}

/* unicode_subscript's slice case with step 1, after PySlice_Unpack. The
   empty string is CPython's shared one, and PyUnicode_Substring gives the
   string itself for a full slice of an exact str (unicode_result_unchanged),
   a copy for a subclass. */
static PyObject *
cimpl_unicode_slice(PyObject *self, Py_ssize_t start, Py_ssize_t stop)
{
    if (PyUnicode_READY(self) == -1)
        return NULL;
    if (PySlice_AdjustIndices(PyUnicode_GET_LENGTH(self), &start, &stop, 1) <=
        0)
        return PyUnicode_New(0, 0);
    return PyUnicode_Substring(self, start, stop);
}

#define VIEW_NOT_ONE ((vinfo_t *)1)

/* v[i:j], step 1, as a view of a view or of an exact str: the bounds
   clipped as unicode_subscript's are. VIEW_NOT_ONE if v is neither. */
static vinfo_t *
slice_view(PsycoObject *po, vinfo_t *v, vinfo_t *i, vinfo_t *j)
{
    vinfo_t *root, *start, *len, *parent, *st, *n, *abs, *rel = NULL;
    vinfo_t *r = NULL;
    switch (view_parts(po, v, &root, &start, &len, &parent)) {
        case -1:
            return NULL;
        case 0:
            return VIEW_NOT_ONE;
    }
    if (!PsycoSlice_Bounds(po, len, i, j, &st, &n))
        goto done;
    abs = integer_add(po, start, st, false);
    if (abs == NULL) {
        vinfo_decref(n, po);
        vinfo_decref(st, po);
        goto done;
    }
    if (parent != NULL) {
        rel = st;
        vinfo_incref(rel);
    }
    vinfo_decref(st, po);
    r = new_view(po, root, abs, n, parent, rel);
done:
    release_parts(po, root, start, len, parent);
    return r;
}

/* unicode_subscript: an int index, an instance whose __index__ is called
   directly, or a virtual slice here, anything else in C. A slice of a constant
   exact str folds. */
static vinfo_t *
punicode_subscript(PsycoObject *po, vinfo_t *v, vinfo_t *key)
{
    vinfo_t *i, *j, *r;
    PyTypeObject *ktp = Psyco_NeedType(po, key);
    if (ktp == NULL)
        return NULL;
    if (ktp == &PySlice_Type) {
        switch (PsycoSlice_Unpack(po, key, &i, &j)) {
            case -1:
                return NULL;
            case 1:
                if (!(is_compiletime(v->source) && is_compiletime(i->source) &&
                      is_compiletime(j->source))) {
                    r = slice_view(po, v, i, j);
                    if (r != VIEW_NOT_ONE) {
                        vinfo_decref(j, po);
                        vinfo_decref(i, po);
                        return r;
                    }
                }
                r = psyco_generic_call(
                    po, cimpl_unicode_slice,
                    CfCommonNewRefPyObject |
                        (Psyco_KnownType(v) == &PyUnicode_Type ? CfPure : 0),
                    "vvv", v, i, j);
                vinfo_decref(j, po);
                vinfo_decref(i, po);
                if (r != NULL && !is_compiletime(r->source))
                    Psyco_AssertType(po, r, &PyUnicode_Type);
                return r;
        }
    }
    if (PyType_IsSubtype(ktp, &PyLong_Type))
        i = PsycoNumber_AsSsize_t(po, key, PyExc_IndexError);
    else if ((i = PsycoSpecial_AsSsize_t(po, key, PyExc_IndexError)) ==
             VINFO_OK)
        return psyco_generic_call(po, unicode_subscript,
                                  CfCommonNewRefPyObject, "vv", v, key);
    if (i == NULL)
        return NULL;
    r = PsycoUnicode_BuiltItem(po, v, i);
    if (r == VINFO_OK)
        r = punicode_item(po, v, i);
    vinfo_decref(i, po);
    return r;
}

/* ---- methods that make views ---- */

/* lstrip, rstrip and strip (do_argstrip's striptype) with no argument,
   None or a constant str: the bounds of _PyUnicode_XStrip's or do_strip's
   loops, then their Substring as a view. Anything else calls the C
   method. */
static vinfo_t *
strip_view(PsycoObject *po, vinfo_t *self, vinfo_t *vargs, int striptype)
{
    vinfo_t *root, *start, *len, *parent, *end, *i, *j, *r = NULL;
    vinfo_t *chars = NULL;
    unsigned long mask = 0;
    int n = PsycoTuple_Load(vargs);
    if (n < 0 || n > 1)
        return VIEW_NOT_ONE;
    if (n == 1) {
        chars = PsycoTuple_GET_ITEM(vargs, 0);
        if (psyco_knowntobe(chars, (long)Py_None))
            chars = NULL;
        else if (const_str(chars) == NULL)
            return VIEW_NOT_ONE;
        else
            mask = bloom_mask(const_str(chars));
    }
    switch (view_parts(po, self, &root, &start, &len, &parent)) {
        case -1:
            return NULL;
        case 0:
            return VIEW_NOT_ONE;
    }
    end = integer_add(po, start, len, false);
    if (end == NULL)
        goto done;
    if (chars == NULL)
        i = psyco_generic_call(po, cimpl_strip_ws, VIEW_HELPER, "vvvl", root,
                               start, end, (long)striptype);
    else
        i = psyco_generic_call(po, cimpl_strip_chars, VIEW_HELPER, "vvvlvl",
                               root, start, end, (long)striptype, chars,
                               (long)mask);
    if (i != NULL) {
        assert_nonneg(i);
        j = view_bound_end(po);
        if (j != NULL) {
            r = sub_view(po, root, start, parent, i, j);
            vinfo_decref(j, po);
        }
        vinfo_decref(i, po);
    }
    vinfo_decref(end, po);
done:
    release_parts(po, root, start, len, parent);
    return r;
}

#define STRIP_META(meta, cfunc, TYPE)                                        \
    static vinfo_t *meta(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)     \
    {                                                                        \
        vinfo_t *r = strip_view(po, self, vargs, TYPE);                      \
        return r != VIEW_NOT_ONE                                             \
                   ? r                                                       \
                   : PsycoCFunction_CallFast(po, cfunc, METH_FASTCALL, self, \
                                             vargs);                         \
    }
STRIP_META(punicode_lstrip, cfunc_unicode_lstrip, 0)
STRIP_META(punicode_rstrip, cfunc_unicode_rstrip, 1)
STRIP_META(punicode_strip, cfunc_unicode_strip, 2)
#undef STRIP_META

static PyCFunction cfunc_unicode_partition, cfunc_unicode_rpartition;

/* PyUnicode_Partition and PyUnicode_RPartition (the stringlib functions
   they call) with a constant non-empty separator: found, the pieces
   before and after are views (STRINGLIB_NEW gives what Substring does
   there, as neither can be the whole string) and the middle is the
   separator itself; not found, the string itself and two shared ''. */
static vinfo_t *
partition_view(PsycoObject *po, vinfo_t *self, vinfo_t *sep, int right)
{
    vinfo_t *root, *start, *len, *parent, *end, *pos, *after, *r = NULL;
    vinfo_t *items[3] = {NULL, NULL, NULL};
    condition_code_t cc;
    PyObject *s = const_str(sep);
    int k;
    if (s == NULL || PyUnicode_GET_LENGTH(s) == 0)
        return VIEW_NOT_ONE;
    switch (view_parts(po, self, &root, &start, &len, &parent)) {
        case -1:
            return NULL;
        case 0:
            return VIEW_NOT_ONE;
    }
    end = integer_add(po, start, len, false);
    if (end == NULL)
        goto done;
    pos = psyco_generic_call(
        po, cimpl_find,
        CfReturnTypeLong | CfPyErrCheckNeg | CfNoPython | CfNoBlock, "vvvvl",
        root, start, end, sep, right ? -1L : 1L);
    if (pos == NULL)
        goto done_end;
    cc = integer_cmp_i(po, pos, 0, Py_GE);
    if (cc == CC_ERROR)
        goto done_pos;
    if (runtime_condition_t(po, cc)) {
        assert_nonneg(pos);
        after = integer_add_i(po, pos, (long)PyUnicode_GET_LENGTH(s), false);
        if (after == NULL)
            goto done_pos;
        items[0] = sub_view(po, root, start, parent, start, pos);
        items[2] = sub_view(po, root, start, parent, after, end);
        vinfo_decref(after, po);
        if (items[0] == NULL || items[2] == NULL)
            goto done_items;
        items[1] = sep;
        vinfo_incref(sep);
    }
    else {
        for (k = 0; k < 3; k++)
            items[k] = vinfo_new(CompileTime_New((long)unicode_empty));
        vinfo_decref(items[right ? 2 : 0], po);
        items[right ? 2 : 0] = self;
        vinfo_incref(self);
    }
    r = PsycoTuple_New(3, items);
done_items:
    for (k = 0; k < 3; k++) vinfo_xdecref(items[k], po);
done_pos:
    vinfo_decref(pos, po);
done_end:
    vinfo_decref(end, po);
done:
    release_parts(po, root, start, len, parent);
    return r;
}

static vinfo_t *
punicode_partition(PsycoObject *po, vinfo_t *self, vinfo_t *sep)
{
    vinfo_t *r = partition_view(po, self, sep, 0);
    return r != VIEW_NOT_ONE
               ? r
               : psyco_generic_call(po, cfunc_unicode_partition,
                                    CfCommonNewRefPyObject, "vv", self, sep);
}

static vinfo_t *
punicode_rpartition(PsycoObject *po, vinfo_t *self, vinfo_t *sep)
{
    vinfo_t *r = partition_view(po, self, sep, 1);
    return r != VIEW_NOT_ONE
               ? r
               : psyco_generic_call(po, cfunc_unicode_rpartition,
                                    CfCommonNewRefPyObject, "vv", self, sep);
}

/* ---- lower() and upper() of an ASCII str ---- */

/* A case map is unicode_lower_impl's or unicode_upper_impl's ASCII path
   not yet run: ascii_upper_or_lower on 'len' characters of 'root' from
   'start', where root is a real str, compact and ASCII, and 'upper' a
   constant 0 or 1. It is made from an exact str, a view or another case
   map (whose map the new one replaces: on ASCII, lower(upper(x)) is
   lower(x)), so 'w.strip().lower()' reads the root's bytes once and
   builds one string. Forced, it is ascii_upper_or_lower's body:
   PyUnicode_New(len, 127), so '' is the shared one and one character a
   new object, as CPython's, then the map. A force for a dict key
   (PsycoUnicode_ForceKey) also stores the hash. len reads it unforced,
   == and != against a real str compare through the map, and anything
   else forces it. */

/* the bytes in 'A'..'Z' (or 'a'..'z') of 8 ASCII bytes, case flipped: no
   byte's sum carries, as each is below 0x80 */
static inline uint64_t
case_map8(uint64_t x, long upper)
{
    const uint64_t ones = 0x0101010101010101ULL;
    uint64_t lo = upper ? 'a' : 'A';
    uint64_t ge = x + ones * (0x80 - lo), gt = x + ones * (0x80 - lo - 26);
    return x ^ (((ge & ~gt) & (ones * 0x80)) >> 2);
}

/* The tail of fewer than 8 bytes as a little-endian word, and its store:
   two loads or stores of a fixed size that overlap where n is not a power
   of two (the overlapping bytes are the same), so no call to memcpy for a
   length known only at run time, which costs more than the map on a short
   word, and no byte past the n given is read or written. */
static inline uint64_t
load_tail(const unsigned char *s, Py_ssize_t n)
{
    uint32_t a, b;
    uint16_t c, d;
    if (n >= 4) {
        memcpy(&a, s, 4);
        memcpy(&b, s + n - 4, 4);
        return a | ((uint64_t)b << (8 * (n - 4)));
    }
    if (n >= 2) {
        memcpy(&c, s, 2);
        memcpy(&d, s + n - 2, 2);
        return c | ((uint64_t)d << (8 * (n - 2)));
    }
    return n ? s[0] : 0;
}

static inline void
store_tail(char *s, uint64_t w, Py_ssize_t n)
{
    uint32_t a, b;
    uint16_t c, d;
    if (n >= 4) {
        a = (uint32_t)w;
        b = (uint32_t)(w >> (8 * (n - 4)));
        memcpy(s, &a, 4);
        memcpy(s + n - 4, &b, 4);
    }
    else if (n >= 2) {
        c = (uint16_t)w;
        d = (uint16_t)(w >> (8 * (n - 2)));
        memcpy(s, &c, 2);
        memcpy(s + n - 2, &d, 2);
    }
    else if (n)
        s[0] = (char)w;
}

static void
case_map(char *dst, const char *src, Py_ssize_t n, long upper)
{
    uint64_t w;
    for (; n >= 8; n -= 8, src += 8, dst += 8) {
        memcpy(&w, src, 8);
        w = case_map8(w, upper);
        memcpy(dst, &w, 8);
    }
    w = case_map8(load_tail((const unsigned char *)src, n), upper);
    store_tail(dst, w, n);
}

/* ascii_upper_or_lower on root[start:start+len]; 'hashed': with the hash
   set, as unicode_hash would set it */
static PyObject *
cimpl_casemap(PyObject *root, Py_ssize_t start, Py_ssize_t len, long upper,
              long hashed)
{
    PyObject *r = PyUnicode_New(len, 127);
    const char *src = (const char *)((PyASCIIObject *)root + 1) + start;
    char *dst;
    if (r == NULL || len == 0)
        return r;
    dst = (char *)((PyASCIIObject *)r + 1);
    case_map(dst, src, len, upper);
    if (hashed)
        ((PyASCIIObject *)r)->hash = le_hash_bytes(dst, len);
    return r;
}

static bool
force_casemap(PsycoObject *po, vinfo_t *v, long hashed)
{
    vinfo_t **items = v->array->items;
    vinfo_t *r = psyco_generic_call(
        po, cimpl_casemap, CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
        "vvvvl", items[iCASE_ROOT], items[iCASE_START], items[iUNICODE_LENGTH],
        items[iCASE_UPPER], hashed);
    if (r == NULL)
        return false;
    vinfo_array_shrink(po, v, iCASE_ROOT);
    vinfo_move(po, v, r);
    return true;
}

static bool
compute_casemap(PsycoObject *po, vinfo_t *v)
{
    return force_casemap(po, v, 0);
}

static PyObject *
direct_compute_casemap(vinfo_t *v, char *data)
{
    PyObject *root, *r;
    Py_ssize_t start = direct_read_vinfo(vinfo_getitem(v, iCASE_START), data);
    Py_ssize_t len =
        direct_read_vinfo(vinfo_getitem(v, iUNICODE_LENGTH), data);
    long upper = direct_read_vinfo(vinfo_getitem(v, iCASE_UPPER), data);
    if ((len == -1 || start == -1) && PyErr_Occurred())
        return NULL;
    root = direct_xobj_vinfo(vinfo_getitem(v, iCASE_ROOT), data);
    if (root == NULL)
        return NULL;
    r = cimpl_casemap(root, start, len, upper, 0);
    Py_DECREF(root);
    return r;
}

DEFINEFN
bool
PsycoUnicode_ForceKey(PsycoObject *po, vinfo_t *v)
{
    if (psyco_vshared(v))
        return compute_vinfo(v, po);
    return !is_casemap(v) || force_casemap(po, v, 1);
}

DEFINEFN
bool
PsycoUnicode_ViewKeepable(vinfo_t *v)
{
    return is_view(v) && v->array->items[iVIEW_PARENT] == NULL &&
           vinfo_getitem(v, iVIEW_ALIAS) == NULL;
}

DEFINEFN
bool
PsycoUnicode_KeyParts(vinfo_t *v, vinfo_t **root, vinfo_t **start,
                      vinfo_t **len, long *map)
{
    vinfo_t **items;
    if (is_view(v)) {
        items = v->array->items;
        *root = items[iVIEW_ROOT];
        *start = items[iVIEW_START];
        *map = -1;
    }
    else if (is_casemap(v)) {
        items = v->array->items;
        *root = items[iCASE_ROOT];
        *start = items[iCASE_START];
        *map = CompileTime_Get(items[iCASE_UPPER]->source)->value;
    }
    else
        return false;
    *len = items[iUNICODE_LENGTH];
    return true;
}

DEFINEFN
bool
PsycoUnicode_DictKeyParts(vinfo_t *v, vinfo_t **root, vinfo_t **start,
                          vinfo_t **len, long *map)
{
    if (PsycoUnicode_KeyParts(v, root, start, len, map))
        return true;
    if (!PsycoUnicode_IsChar(v) || PsycoUnicode_SmallCharCode(v) != NULL)
        return false;
    *root = char_code(v);
    *start = *len = v->array->items[iUNICODE_LENGTH];
    *map = LE_KEY_CHAR;
    return true;
}

/* A character's code point is written into 'buf' in the kind of the
   string it makes, whose hash is that of those bytes; below 256 the hash
   is the cached string's. */
static void
char_key(le_strkey_t *k, Py_hash_t *hash, char *buf, Py_UCS4 ch)
{
    k->data = (const Py_UCS1 *)buf;
    k->length = 1;
    if (ch < 256) {
        PyObject *o = latin1[ch];
        buf[0] = (char)ch;
        k->kind = PyUnicode_1BYTE_KIND;
        *hash = ((PyASCIIObject *)o)->hash;
        if (*hash == -1)
            *hash = PyObject_Hash(o);
        return;
    }
    if (ch < 0x10000) {
        Py_UCS2 u = (Py_UCS2)ch;
        memcpy(buf, &u, sizeof(u));
        k->kind = PyUnicode_2BYTE_KIND;
    }
    else {
        memcpy(buf, &ch, sizeof(ch));
        k->kind = PyUnicode_4BYTE_KIND;
    }
    *hash = le_hash_bytes(buf, k->kind);
}

/* A view's characters are its root's, of the canonical kind where the
   root is ASCII; a case map's are mapped into 'buf' as cimpl_casemap
   writes them. The empty str's hash is 0, as
   unicode_hash's. */
DEFINEFN
int
PsycoUnicode_KeyChars(le_strkey_t *k, Py_hash_t *hash, char *buf,
                      PyObject *root, Py_ssize_t start, Py_ssize_t len,
                      long map)
{
    const char *src;
    if (map == LE_KEY_CHAR) {
        char_key(k, hash, buf, (Py_UCS4)(uintptr_t)root);
        return 1;
    }
    src = (const char *)((PyASCIIObject *)root + 1) + start;
    if (!PyUnicode_IS_COMPACT_ASCII(root))
        return 0;
    k->length = len;
    k->kind = PyUnicode_1BYTE_KIND;
    if (map < 0) {
        k->data = (const Py_UCS1 *)src;
        *hash = le_hash_bytes(src, len);
        return 1;
    }
    if (len > LE_KEY_BUF)
        return 0;
    k->data = (const Py_UCS1 *)buf;
    if (len == 0)
        *hash = 0;
    else {
        case_map(buf, src, len, map);
        *hash = le_hash_bytes(buf, len);
    }
    return 1;
}

/* takes the references to start and len */
static vinfo_t *
new_casemap(PsycoObject *po, vinfo_t *root, vinfo_t *start, vinfo_t *len,
            int upper)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_computed_casemap));
    vinfo_t **items;
    v->array = array_new(CASE_TOTAL);
    items = v->array->items;
    items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyUnicode_Type));
    assert_nonneg(len);
    items[iUNICODE_LENGTH] = len;
    need_reference(po, root);
    vinfo_incref(root);
    items[iCASE_ROOT] = root;
    items[iCASE_START] = start;
    items[iCASE_UPPER] = vinfo_new(CompileTime_New(upper));
    return v;
}

/* the case map of 'self' (an exact str, a view or a case map), or
   VIEW_NOT_ONE if its characters are not compact ASCII (tested at run
   time) */
static vinfo_t *
casemap_of(PsycoObject *po, vinfo_t *self, int upper)
{
    vinfo_t *root, *start, *len;
    if (is_casemap(self)) {
        vinfo_t **items = self->array->items;
        vinfo_incref(items[iCASE_START]);
        vinfo_incref(items[iUNICODE_LENGTH]);
        return new_casemap(po, items[iCASE_ROOT], items[iCASE_START],
                           items[iUNICODE_LENGTH], upper);
    }
    if (is_view(self))
        root = self->array->items[iVIEW_ROOT];
    else if (Psyco_KnownType(self) == &PyUnicode_Type &&
             !is_virtualtime(self->source))
        root = self;
    else
        return VIEW_NOT_ONE;
    if (is_compiletime(root->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(root->source)->value;
        if (!PyUnicode_IS_READY(o) || !PyUnicode_IS_COMPACT_ASCII(o))
            return VIEW_NOT_ONE;
    }
    else {
        condition_code_t cc = state_has(po, root, STATE_COMPACT_ASCII);
        if (cc == CC_ERROR)
            return NULL;
        if (!runtime_condition_t(po, cc))
            return VIEW_NOT_ONE;
    }
    if (root != self) {
        start = self->array->items[iVIEW_START];
        len = self->array->items[iUNICODE_LENGTH];
        vinfo_incref(start);
        vinfo_incref(len);
    }
    else {
        if ((len = psyco_get_const(po, self, UNICODE_length)) == NULL)
            return NULL;
        vinfo_incref(len);
        start = psyco_vi_Zero();
    }
    return new_casemap(po, root, start, len, upper);
}

static PyCFunction cfunc_unicode_lower, cfunc_unicode_upper;

static vinfo_t *
casemap_meta(PsycoObject *po, vinfo_t *self, int upper)
{
    vinfo_t *r = casemap_of(po, self, upper);
    if (r != VIEW_NOT_ONE)
        return r;
    r = psyco_generic_call(po,
                           upper ? cfunc_unicode_upper : cfunc_unicode_lower,
                           CfCommonNewRefPyObject, "vl", self, 0L);
    if (r != NULL && Psyco_KnownType(self) == &PyUnicode_Type)
        Psyco_AssertType(po, r, &PyUnicode_Type);
    return r;
}

static vinfo_t *
punicode_lower(PsycoObject *po, vinfo_t *self, vinfo_t *noarg)
{
    return casemap_meta(po, self, 0);
}

static vinfo_t *
punicode_upper(PsycoObject *po, vinfo_t *self, vinfo_t *noarg)
{
    return casemap_meta(po, self, 1);
}

/* unicode_eq of the case map of root[start:start+n] and the str t, which
   may not be ready: the map's result is ASCII, so of kind 1 */
static int
cimpl_casemap_eq(PyObject *root, Py_ssize_t start, Py_ssize_t n, long upper,
                 PyObject *t)
{
    const unsigned char *s =
        (const unsigned char *)((PyASCIIObject *)root + 1) + start;
    const unsigned char *d;
    unsigned char lo = upper ? 'a' : 'A';
    Py_ssize_t k;
    if (PyUnicode_READY(t) == -1)
        return -1;
    if (PyUnicode_GET_LENGTH(t) != n ||
        PyUnicode_KIND(t) != PyUnicode_1BYTE_KIND)
        return 0;
    d = PyUnicode_1BYTE_DATA(t);
    for (k = 0; k < n; k++) {
        unsigned char c = s[k];
        if ((unsigned char)(c - lo) < 26)
            c ^= 0x20;
        if (c != d[k])
            return 0;
    }
    return 1;
}

/* ---- consumers that read a view without forcing it ---- */

/* unicode_length (sq_length and mp_length) */
static vinfo_t *
punicode_length(PsycoObject *po, vinfo_t *self)
{
    vinfo_t *len;
    if (is_view(self) || is_casemap(self) || PsycoUnicode_IsChar(self)) {
        len = self->array->items[iUNICODE_LENGTH];
        vinfo_incref(len);
        return len;
    }
    if ((len = PsycoUnicode_BuiltLength(po, self)) != VINFO_OK)
        return len;
    return unicode_length(po, self);
}

/* PyUnicode_Contains, a view holding any str */
static vinfo_t *
punicode_contains(PsycoObject *po, vinfo_t *str, vinfo_t *sub)
{
    PyTypeObject *tp;
    vinfo_t *r;
    PyObject *k = const_str(str);
    if (k != NULL && PsycoUnicode_IsChar(sub)) {
        r = PsycoUnicode_CharIn(po, sub, k);
        if (r != CHAR_NOT_ONE)
            return r;
    }
    if (PsycoSearch_Contains(po, str, sub, &r))
        return r;
    if (is_view(str) && (tp = Psyco_KnownType(sub)) != NULL &&
        PyType_IsSubtype(tp, &PyUnicode_Type)) {
        vinfo_t **a = str->array->items;
        return psyco_generic_call(
            po, cimpl_view_contains,
            CfCommonIntBoolOrError | CfNoPython | CfNoBlock, "vvvv",
            a[iVIEW_ROOT], a[iVIEW_START], a[iUNICODE_LENGTH], sub);
    }
    return PsycoUnicode_Contains(po, str, sub);
}

/* ---- s.split([sep]) ---- */

/* The list, virtual: its source (an exact str or a view) and its
   separator (a constant str, or NULL for whitespace) past list's own
   fields, which it doesn't have. Forced, it is PyUnicode_Split, which
   str.split's impl is for a str or None separator. Fused with a for loop
   (PsycoUnicode_SplitIter), each item is a view of the source: split.h's
   STRINGLIB_NEW gives what Substring does, and the string itself as the
   one item when it holds no separator. A view source's root and bounds
   are kept as the list is made, as the scan reads the root even after
   the view itself is forced; its items are views of it, the parent. */
#define iSPLIT_SRC LIST_TOTAL
#define iSPLIT_SEP (LIST_TOTAL + 1)
#define iSPLIT_ROOT (LIST_TOTAL + 2) /* NULL: the source is the root */
#define iSPLIT_START (LIST_TOTAL + 3)
#define iSPLIT_END (LIST_TOTAL + 4)
#define SPLIT_TOTAL (LIST_TOTAL + 5)

static source_virtual_t psyco_computed_splitlist;
static PyCFunction cfunc_unicode_split;

DEFINEFN
bool
PsycoUnicode_IsSplitList(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_splitlist);
}

static bool
compute_splitlist(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *r = psyco_generic_call(
        po, PyUnicode_Split, CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
        "vvl", v->array->items[iSPLIT_SRC], v->array->items[iSPLIT_SEP], -1L);
    if (r == NULL)
        return false;
    vinfo_array_shrink(po, v, iSPLIT_SRC);
    vinfo_move(po, v, r);
    return true;
}

static PyObject *
direct_compute_splitlist(vinfo_t *v, char *data)
{
    PyObject *src = direct_xobj_vinfo(vinfo_getitem(v, iSPLIT_SRC), data);
    PyObject *sep, *r;
    if (src == NULL)
        return NULL;
    sep = (PyObject *)direct_read_vinfo(vinfo_getitem(v, iSPLIT_SEP), data);
    r = PyUnicode_Split(src, sep, -1);
    Py_DECREF(src);
    return r;
}

/* unicode_split with no argument, None or a constant non-empty str, and
   an exact str or a view as receiver. Anything else, maxsplit included,
   is CPython's function. */
static vinfo_t *
punicode_split(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    vinfo_t *sep = NULL, *r;
    int n = PsycoTuple_Load(vargs);
    if (Psyco_KnownType(self) != &PyUnicode_Type || n < 0 || n > 1)
        goto generic;
    if (n == 1) {
        sep = PsycoTuple_GET_ITEM(vargs, 0);
        if (psyco_knowntobe(sep, (long)Py_None))
            sep = NULL;
        else if (const_str(sep) == NULL ||
                 PyUnicode_GET_LENGTH(const_str(sep)) == 0)
            goto generic;
    }
    if (!is_view(self) && !compute_vinfo(self, po))
        return NULL;
    need_reference(po, self);
    r = vinfo_new(VirtualTime_New(&psyco_computed_splitlist));
    r->array = array_new(SPLIT_TOTAL);
    r->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyList_Type));
    vinfo_incref(self);
    r->array->items[iSPLIT_SRC] = self;
    if (sep != NULL) {
        /* the iterator's code is compiled for this separator, across
           merge points that would otherwise make it run-time */
        sk_mark_used(po, CompileTime_Get(sep->source));
        vinfo_incref(sep);
    }
    else
        sep = psyco_vi_Zero();
    r->array->items[iSPLIT_SEP] = sep;
    if (is_view(self)) {
        vinfo_t **a = self->array->items;
        vinfo_t *end =
            integer_add(po, a[iVIEW_START], a[iUNICODE_LENGTH], false);
        if (end == NULL) {
            vinfo_decref(r, po);
            return NULL;
        }
        vinfo_incref(a[iVIEW_ROOT]);
        r->array->items[iSPLIT_ROOT] = a[iVIEW_ROOT];
        vinfo_incref(a[iVIEW_START]);
        r->array->items[iSPLIT_START] = a[iVIEW_START];
        r->array->items[iSPLIT_END] = end;
    }
    return r;
generic:
    return PsycoCFunction_CallFast(po, cfunc_unicode_split,
                                   METH_FASTCALL | METH_KEYWORDS, self, vargs);
}

/* The iterator is LeJIT's virtual sequence iterator over the list (forced,
   it is that iterator over the real list at the index of the items
   given), with the scan position as one more word, in the root's
   characters when the source is a view. The root must be ready (a
   run-time test) and, for a separator longer than one character, ASCII,
   so that PyUnicode_Find never converts the separator once per item;
   otherwise it is the plain iterator, which forces the list. */
DEFINEFN
vinfo_t *
PsycoUnicode_SplitIter(PsycoObject *po, vinfo_t *list)
{
    vinfo_t *src = list->array->items[iSPLIT_SRC];
    vinfo_t *first = list->array->items[iSPLIT_START];
    PyObject *sep =
        (PyObject *)CompileTime_Get(list->array->items[iSPLIT_SEP]->source)
            ->value;
    int ascii = sep != NULL && PyUnicode_GET_LENGTH(sep) > 1;
    vinfo_t *it, *zero;
    if (list->refcount != 1)
        return PsycoListIter_New(po, list);
    if (first != NULL)
        src = list->array->items[iSPLIT_ROOT];
    if (is_compiletime(src->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(src->source)->value;
        if (!PyUnicode_IS_READY(o) ||
            (ascii && !PyUnicode_IS_COMPACT_ASCII(o)))
            return PsycoListIter_New(po, list);
    }
    else {
        condition_code_t cc =
            state_has(po, src, ascii ? STATE_COMPACT_ASCII : str_ready_bit);
        if (cc == CC_ERROR)
            return NULL;
        if (!runtime_condition_t(po, cc))
            return PsycoListIter_New(po, list);
    }
    it = PsycoListIter_New(po, list);
    zero = first != NULL ? first : psyco_vi_Zero();
    vinfo_setitem(po, it, iSEQITER_SPLIT_POS, make_runtime_copy(po, zero));
    if (first == NULL)
        vinfo_decref(zero, po);
    return it;
}

/* split.h's loops one item at a time: split_whitespace, split_char and
   split, without maxcount. The items of a view are views of it. */
DEFINEFN
vinfo_t *
PsycoUnicode_SplitNext(PsycoObject *po, vinfo_t *it, vinfo_t *list)
{
    vinfo_t *src = list->array->items[iSPLIT_SRC], *root = src, *n;
    vinfo_t *vsep = list->array->items[iSPLIT_SEP];
    PyObject *sep = (PyObject *)CompileTime_Get(vsep->source)->value;
    vinfo_t *pos = vinfo_getitem(it, iSEQITER_SPLIT_POS);
    vinfo_t *index, *start, *end = NULL, *next, *len, *r, *zero;
    condition_code_t cc;
    bool ok;

    if (list->array->items[iSPLIT_ROOT] != NULL) {
        root = list->array->items[iSPLIT_ROOT];
        n = list->array->items[iSPLIT_END];
    }
    else if ((n = psyco_get_const(po, src, UNICODE_length)) == NULL)
        return NULL;
    vinfo_incref(n);
    index = psyco_get_field(po, it, SEQITER_it_index);
    if (index == NULL)
        goto error_n;
    if (sep == NULL) {
        start = psyco_generic_call(po, cimpl_split_ws, VIEW_HELPER, "vvv",
                                   root, pos, n);
        if (start == NULL)
            goto error;
        if ((end = view_bound_end(po)) == NULL)
            goto error_start;
        cc = integer_cmp_i(po, start, 0, Py_LT);
    }
    else {
        /* past the end once the last item, which may be empty, is given */
        start = pos;
        vinfo_incref(start);
        cc = integer_cmp(po, pos, n, Py_GT);
    }
    if (cc == CC_ERROR)
        goto error_end;
    if (runtime_condition_f(po, cc)) {
        /* exhausted, as piter_iternext ends */
        vinfo_xdecref(end, po);
        vinfo_decref(start, po);
        vinfo_decref(index, po);
        vinfo_decref(n, po);
        zero = psyco_vi_Zero();
        ok = psyco_put_field(po, it, SEQITER_it_seq, zero);
        vinfo_decref(zero, po);
        if (ok)
            PycException_SetVInfo(po, PyExc_StopIteration, psyco_vi_None());
        return NULL;
    }
    assert_nonneg(start);
    if (sep != NULL) {
        if (PyUnicode_GET_LENGTH(sep) == 1)
            end = psyco_generic_call(po, cimpl_split_char_end, VIEW_HELPER,
                                     "vvvl", root, start, n,
                                     (long)PyUnicode_READ_CHAR(sep, 0));
        else
            end = psyco_generic_call(po, cimpl_split_sep_end,
                                     VIEW_HELPER | CfPyErrIfNeg, "vvvv", root,
                                     start, n, vsep);
    }
    if (end == NULL)
        goto error_start;
    assert_nonneg(end);
    if (sep == NULL) {
        next = end;
        vinfo_incref(next);
    }
    else if ((next = integer_add_i(po, end, (long)PyUnicode_GET_LENGTH(sep),
                                   false)) == NULL)
        goto error_end;
    if (root != src) {
        vinfo_setitem(po, it, iSEQITER_SPLIT_POS, next);
        r = sub_view(po, root, list->array->items[iSPLIT_START], src, start,
                     end);
        vinfo_decref(start, po);
        if (r == NULL) {
            vinfo_decref(end, po);
            goto error;
        }
    }
    else {
        len = integer_sub(po, end, start, false);
        if (len == NULL) {
            vinfo_decref(next, po);
            goto error_end;
        }
        vinfo_setitem(po, it, iSEQITER_SPLIT_POS, next);
        r = new_view(po, src, start, len, NULL, NULL);
    }
    vinfo_decref(n, po);
    next = integer_add_i(po, index, 1, true);
    if (next == NULL || !psyco_put_field(po, it, SEQITER_it_index, next)) {
        vinfo_decref(r, po);
        r = NULL;
    }
    vinfo_xdecref(next, po);
    vinfo_decref(end, po);
    vinfo_decref(index, po);
    return r;

error_end:
    vinfo_xdecref(end, po);
error_start:
    vinfo_decref(start, po);
error:
    vinfo_decref(index, po);
error_n:
    vinfo_decref(n, po);
    return NULL;
}

/* ---- sep.join(x) ---- */

static PyCFunction cfunc_unicode_join;

/* unicode_join is PyUnicode_Join(self, x), which for an exact list or
   tuple is _PyUnicode_JoinArray over its items, one buffer: called
   directly */
DEFINEFN
vinfo_t *
PsycoUnicode_Join(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    vinfo_t *list, *r;
    PyTypeObject *tp;
    le_layout_t *l;
    r = PsycoUnicode_JoinParts(po, self, x);
    if (r != VINFO_OK)
        return r;
    switch (PsycoList_Block(po, x, &l)) {
        case 1:
            /* a compact list's items read as a tuple of them */
            list = PsycoList_AsTuple(po, x);
            if (list == NULL)
                return NULL;
            r = psyco_generic_call(po, PyUnicode_Join, CfCommonNewRefPyObject,
                                   "vv", self, list);
            vinfo_decref(list, po);
            goto done;
        case -1:
            return NULL;
    }
    tp = Psyco_KnownType(x);
    if (tp == &PyList_Type || tp == &PyTuple_Type)
        r = psyco_generic_call(po, PyUnicode_Join, CfCommonNewRefPyObject,
                               "vv", self, x);
    else
        r = psyco_generic_call(po, cfunc_unicode_join, CfCommonNewRefPyObject,
                               "vv", self, x);
done:
    if (r != NULL)
        Psyco_AssertType(po, r, &PyUnicode_Type);
    return r;
}

/* ---- isascii, isdigit, isalpha, isspace and isprintable ----

   On a character, a test of its code point: below 256 a byte of a table
   filled at start-up from CPython's own tests, from 256 up a call to
   them. On an exact str or a view, one call to a helper that tests every
   character and returns a word, no bool object: a table per byte for one
   byte a character, CPython's tests for wider ones. isascii on an exact
   str reads the state's ascii bit. A subclass, a case map or a str built
   from parts calls the method. */
enum { IS_ASCII, IS_DIGIT, IS_ALPHA, IS_SPACE, IS_PRINTABLE, IS_METHODS };
static const char *const is_names[IS_METHODS] = {
    "isascii", "isdigit", "isalpha", "isspace", "isprintable"};
static PyCFunction is_cfuncs[IS_METHODS];
/* each test's result for each code point below 256 */
static unsigned char latin1_is[IS_METHODS][256];

static int
code_is(Py_UCS4 ch, long which)
{
    switch (which) {
        case IS_ASCII:
            return ch < 128;
        case IS_DIGIT:
            return Py_UNICODE_ISDIGIT(ch);
        case IS_ALPHA:
            return Py_UNICODE_ISALPHA(ch);
        case IS_SPACE:
            return Py_UNICODE_ISSPACE(ch);
    }
    return Py_UNICODE_ISPRINTABLE(ch);
}

static int
cimpl_code_is(Py_UCS4 ch, long which)
{
    return code_is(ch, which);
}

/* whether every character of s[off:off+n] (n -1: all of s) passes the
   test 'which'; an empty string is ASCII and printable, and nothing else,
   as the methods say. -1 on an error. */
static int
cimpl_str_is(PyObject *s, Py_ssize_t off, Py_ssize_t n, long which)
{
    const void *data;
    int kind;
    Py_ssize_t i;
    if (PyUnicode_READY(s) == -1)
        return -1;
    if (n < 0)
        n = PyUnicode_GET_LENGTH(s);
    if (n == 0)
        return which == IS_ASCII || which == IS_PRINTABLE;
    kind = PyUnicode_KIND(s);
    data = (const char *)PyUnicode_DATA(s) + off * kind;
    if (kind == PyUnicode_1BYTE_KIND) {
        const unsigned char *p = data, *table = latin1_is[which];
        for (i = 0; i < n; i++)
            if (!table[p[i]])
                return 0;
        return 1;
    }
    for (i = 0; i < n; i++)
        if (!code_is(PyUnicode_READ(kind, data, i), which))
            return 0;
    return 1;
}

#define IS_HELPER                                                           \
    (CfPure | CfReturnTypeInt | CfNotNegative | CfPyErrIfNeg | CfNoPython | \
     CfNoBlock)

/* a 0 or 1 word as a bool, consumed */
static vinfo_t *
bool_of(PsycoObject *po, vinfo_t *r)
{
    vinfo_t *b;
    if (r == NULL)
        return NULL;
    b = PsycoBool_FromZeroOrOne(po, r);
    vinfo_decref(r, po);
    return b;
}

static vinfo_t *
char_is(PsycoObject *po, vinfo_t *ch, int which)
{
    vinfo_t *code = char_code(ch), *table, *r;
    condition_code_t cc;
    if (is_compiletime(code->source))
        return PsycoBool_FromCondition(
            po, code_is((Py_UCS4)CompileTime_Get(code->source)->value, which)
                    ? CC_ALWAYS_TRUE
                    : CC_ALWAYS_FALSE);
    if (which == IS_ASCII) {
        cc = integer_cmp_i(po, code, 128, Py_LT | COMPARE_UNSIGNED);
        return cc == CC_ERROR ? NULL : PsycoBool_FromCondition(po, cc);
    }
    if (vinfo_getitem(ch, iCHAR_NARROW) == NULL) {
        cc = integer_cmp_i(po, code, 256, Py_LT | COMPARE_UNSIGNED);
        if (cc == CC_ERROR)
            return NULL;
        if (!runtime_condition_t(po, cc))
            return bool_of(po, psyco_generic_call(po, cimpl_code_is, IS_HELPER,
                                                  "vl", code, (long)which));
    }
    table = vinfo_new(CompileTime_New((long)latin1_is[which]));
    r = psyco_get_field_array(po, table, DEF_ARRAY(uint8_t, 0), code);
    vinfo_decref(table, po);
    return bool_of(po, r);
}

static vinfo_t *
str_is(PsycoObject *po, vinfo_t *self, int which)
{
    vinfo_t *root, *off, *n, *r;
    condition_code_t cc;
    if (PsycoUnicode_IsChar(self))
        return char_is(po, self, which);
    if (is_view(self)) {
        root = self->array->items[iVIEW_ROOT];
        off = self->array->items[iVIEW_START];
        n = self->array->items[iUNICODE_LENGTH];
        return bool_of(
            po, psyco_generic_call(po, cimpl_str_is, IS_HELPER, "vvvl", root,
                                   off, n, (long)which));
    }
    if (Psyco_KnownType(self) != &PyUnicode_Type ||
        is_virtualtime(self->source))
        return psyco_generic_call(po, is_cfuncs[which], CfCommonNewRefPyObject,
                                  "vl", self, 0L);
    if (which == IS_ASCII && is_runtime(self->source)) {
        /* a str not ready has no ascii bit yet */
        cc = state_has(po, self, str_ready_bit);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_t(po, cc)) {
            cc = state_has(po, self, LE_BIT_PyASCIIObject__state__ascii);
            return cc == CC_ERROR ? NULL : PsycoBool_FromCondition(po, cc);
        }
    }
    r = psyco_generic_call(po, cimpl_str_is, IS_HELPER, "vlll", self, 0L, -1L,
                           (long)which);
    return bool_of(po, r);
}

#define IS_META(meta, which)                                             \
    static vinfo_t *meta(PsycoObject *po, vinfo_t *self, vinfo_t *noarg) \
    {                                                                    \
        return str_is(po, self, which);                                  \
    }
IS_META(punicode_isascii, IS_ASCII)
IS_META(punicode_isdigit, IS_DIGIT)
IS_META(punicode_isalpha, IS_ALPHA)
IS_META(punicode_isspace, IS_SPACE)
IS_META(punicode_isprintable, IS_PRINTABLE)
#undef IS_META

static void
define_is_methods(void)
{
    static void *const metas[IS_METHODS] = {punicode_isascii, punicode_isdigit,
                                            punicode_isalpha, punicode_isspace,
                                            punicode_isprintable};
    int which, c;
    PyObject *d;
    for (which = 0; which < IS_METHODS; which++) {
        for (c = 0; c < 256; c++)
            latin1_is[which][c] = code_is((Py_UCS4)c, which) != 0;
        d = PyDict_GetItemString(le_type_dict(&PyUnicode_Type),
                                 is_names[which]);
        if (d != NULL && Py_TYPE(d) == &PyMethodDescr_Type &&
            ((PyMethodDescrObject *)d)->d_method->ml_flags == METH_NOARGS)
            is_cfuncs[which] =
                Psyco_DefineMethodFn(&PyUnicode_Type, (char *)is_names[which],
                                     METH_NOARGS, metas[which]);
    }
}

static unsigned char
state_byte(PyObject *s)
{
    return *(unsigned char *)&((PyASCIIObject *)s)->state;
}

/* the forms (above) from a fresh str of each width; the bits that say
   where the characters are must be the ones CPython's macros read */
static void
form_find(void)
{
    static const Py_UCS4 widest[4] = {127, 255, 0xffff, 0x10ffff};
    PyObject *s[4];
    int i;
    for (i = 0; i < 4; i++)
        if ((s[i] = PyUnicode_New(1, widest[i])) == NULL)
            Py_FatalError("lejit: no str to find str's layout from");
    str_ready_bit = state_byte(s[0]) & LE_BIT_PyASCIIObject__state__ready;
    form_mask = LE_BIT_PyASCIIObject__state__kind |
                LE_BIT_PyASCIIObject__state__compact |
                LE_BIT_PyASCIIObject__state__ascii | str_ready_bit;
    form_ascii = state_byte(s[0]) & form_mask;
    form_kind[1] = state_byte(s[1]) & form_mask;
    form_kind[2] = state_byte(s[2]) & form_mask;
    form_kind[4] = state_byte(s[3]) & form_mask;
    data_ascii = (char *)PyUnicode_DATA(s[0]) - (char *)s[0];
    data_compact = (char *)PyUnicode_DATA(s[1]) - (char *)s[1];
    for (i = 0; i < 4; i++) {
        int kind = i == 0 ? 1 : 1 << (i - 1);
        unsigned char st = state_byte(s[i]);
        if (!PyUnicode_IS_COMPACT(s[i]) || PyUnicode_KIND(s[i]) != kind ||
            (PyUnicode_IS_ASCII(s[i]) != 0) != (i == 0) ||
            ((st & LE_BIT_PyASCIIObject__state__kind) >> 2) != kind ||
            !(st & LE_BIT_PyASCIIObject__state__compact) ||
            ((st & LE_BIT_PyASCIIObject__state__ascii) != 0) != (i == 0) ||
            (char *)PyUnicode_DATA(s[i]) - (char *)s[i] !=
                (i == 0 ? data_ascii : data_compact) ||
            (i == 0 ? data_ascii : data_compact) % 8 != 0)
            Py_FatalError(
                "lejit: str layout is not what punicodeobject.c expects");
        Py_DECREF(s[i]);
    }
}

/* case_map against Py_TOLOWER and Py_TOUPPER on every length to 40 and
   each case of byte, with nothing written past the length */
static void
check_case_map(void)
{
    char src[41], b[42];
    int n, k, i;
    for (k = 0; k < 40; k++) src[k] = "aZ0 Mz.@[`{~"[k % 12] + (k / 12);
    for (n = 0; n <= 40; n++)
        for (k = 0; k < 2; k++) {
            b[n] = '#';
            case_map(b, src, n, k);
            for (i = 0; i < n; i++)
                if (b[i] !=
                    (char)(k ? Py_TOUPPER(src[i]) : Py_TOLOWER(src[i])))
                    Py_FatalError(
                        "lejit: case_map is not ascii_upper_or_lower's map");
            if (b[n] != '#')
                Py_FatalError("lejit: case_map writes past the length");
        }
}

/* compares, len() and 'in' of str blocks read them in place, through
   their borrowed faces (pobject.h:PsycoStr_Face) */
static vinfo_t *
face_richcompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    vinfo_t *fv = PsycoStr_Face(po, v), *fw, *r = NULL;
    if (fv == NULL)
        return NULL;
    if ((fw = PsycoStr_Face(po, w)) != NULL) {
        r = punicode_richcompare(po, fv, fw, op);
        vinfo_decref(fw, po);
    }
    vinfo_decref(fv, po);
    return r;
}

static vinfo_t *
face_length(PsycoObject *po, vinfo_t *self)
{
    vinfo_t *f = PsycoStr_Face(po, self), *r;
    if (f == NULL)
        return NULL;
    r = punicode_length(po, f);
    vinfo_decref(f, po);
    return r;
}

static vinfo_t *
face_contains(PsycoObject *po, vinfo_t *str, vinfo_t *sub)
{
    vinfo_t *fs = PsycoStr_Face(po, str), *fsub, *r = NULL;
    if (fs == NULL)
        return NULL;
    if ((fsub = PsycoStr_Face(po, sub)) != NULL) {
        r = punicode_contains(po, fs, fsub);
        vinfo_decref(fsub, po);
    }
    vinfo_decref(fs, po);
    return r;
}

INITIALIZATIONFN
void
psy_unicodeobject_init(void)
{
    int c;
    Py_UCS4 ch;
    form_find();
    for (ch = 0; ch < 128; ch++) ascii_whitespace[ch] = Py_UNICODE_ISSPACE(ch);
    for (c = 0; c < 256; c++)
        if ((latin1[c] = PyUnicode_FromOrdinal(c)) == NULL)
            Py_FatalError("lejit: no one-character strings");
    unicode_subscript = PyUnicode_Type.tp_as_mapping->mp_subscript;
    Psyco_DefineMeta(PyUnicode_Type.tp_richcompare, face_richcompare);
    Psyco_DefineMeta(unicode_subscript, punicode_subscript);
    unicode_iter = PyUnicode_Type.tp_iter;
    if (PsycoStrIter_Known())
        Psyco_DefineMeta(unicode_iter, punicode_iter);
    if ((unicode_empty = PyUnicode_New(0, 0)) == NULL)
        Py_FatalError("lejit: no empty string");
    /* the views' metas, which fall back on the translated ones */
    Psyco_DefineMeta(PyUnicode_Type.tp_as_sequence->sq_length, face_length);
    Psyco_DefineMeta(PyUnicode_Type.tp_as_sequence->sq_contains,
                     face_contains);
    cfunc_unicode_lstrip = Psyco_DefineMethodFn(
        &PyUnicode_Type, "lstrip", METH_FASTCALL, &punicode_lstrip);
    cfunc_unicode_rstrip = Psyco_DefineMethodFn(
        &PyUnicode_Type, "rstrip", METH_FASTCALL, &punicode_rstrip);
    cfunc_unicode_strip = Psyco_DefineMethodFn(&PyUnicode_Type, "strip",
                                               METH_FASTCALL, &punicode_strip);
    cfunc_unicode_split =
        Psyco_DefineMethodFn(&PyUnicode_Type, "split",
                             METH_FASTCALL | METH_KEYWORDS, punicode_split);
    cfunc_unicode_lower = Psyco_DefineMethodFn(&PyUnicode_Type, "lower",
                                               METH_NOARGS, punicode_lower);
    cfunc_unicode_upper = Psyco_DefineMethodFn(&PyUnicode_Type, "upper",
                                               METH_NOARGS, punicode_upper);
    check_case_map();
    define_is_methods();
    cfunc_unicode_join = Psyco_DefineMethodFn(&PyUnicode_Type, "join", METH_O,
                                              PsycoUnicode_Join);
    cfunc_unicode_partition = Psyco_DefineMethodFn(
        &PyUnicode_Type, "partition", METH_O, punicode_partition);
    cfunc_unicode_rpartition = Psyco_DefineMethodFn(
        &PyUnicode_Type, "rpartition", METH_O, punicode_rpartition);
    INIT_SVIRTUAL(psyco_computed_char, compute_char, direct_compute_char, 0, 0,
                  NW_FORCE);
    INIT_SVIRTUAL(psyco_computed_view, compute_view, direct_compute_view,
                  (1 << iVIEW_ROOT) | (1 << iVIEW_PARENT) | (1 << iVIEW_ALIAS),
                  4, NW_FORCE);
    INIT_SVIRTUAL(psyco_computed_casemap, compute_casemap,
                  direct_compute_casemap, 1 << iCASE_ROOT, 4, NW_FORCE);
    psyco_vshare_kind(&psyco_shared_view, &psyco_computed_view,
                      make_shared_view, iVIEW_ROOT);
    psyco_vshare_kind(&psyco_shared_casemap, &psyco_computed_casemap, NULL,
                      iCASE_ROOT);
    INIT_SVIRTUAL(psyco_computed_splitlist, compute_splitlist,
                  direct_compute_splitlist,
                  (1 << iSPLIT_SRC) | (1 << iSPLIT_ROOT), 1, NW_FORCE);
}
