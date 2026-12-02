/*
 * Virtual lists, for short lists only (length <= VLIST_LENGTH_MAX, i.e. 3).
 * Layout: [iOB_TYPE], [iVAR_SIZE] = length, [LIST_ob_item] (unset while
 * virtual), then the items from VLIST_ITEMS. One that would grow, be
 * indexed with a run-time index, or go into a compact block goes compact
 * (below); anything else that needs the object gets a real list
 * (compute_vlist: PyList_New and the item stores). The list tp_iter slot is
 * redirected to a virtual list_iterator (piterobject.c).
 *
 * Compact lists (compact.h:le_compact_list_t): an exact list compiled code
 * made, in LeJIT's compact heap, held as a compact instance is
 * (pobject.h:PsycoCompact_Become). Compiled code appends, reads and writes
 * items, takes its length, iterates, unpacks and slices it in place,
 * behind a test that C code hasn't made it real; C code given it gets a
 * real list (compact.c:le_compact_real) its block then forwards to.
 *
 * Pieces lists: an exact list's slice, or a concatenation of slices, whole
 * lists and items, not made yet (psyco_computed_pieces, below).
 */
#include "plistobject.h"
#include "plongobject.h"
#include "piterobject.h"
#include "punicodeobject.h"
#include "psliceobject.h"
#include "../pycodegen.h"
#include "../psyfunc.h"
#include "../Python/pbltinmodule.h"
#include "../initialize.h"
#include "../compact.h"
#include "pmethodobject.h"
#include "ptupleobject.h"

/***************************************************************/
/* virtual short lists.                                        */

/*DEFINEVAR vinfo_t* psyco_empty_list;*/
static source_virtual_t psyco_computed_vlist;

PSY_INLINE int
vlist_length(vinfo_t *v)
{
    int len = v->array->count - VLIST_ITEMS;
#if ALL_CHECKS
    vinfo_t *vlen = vinfo_getitem(v, iVAR_SIZE);
    extra_assert(vlen != NULL);
    extra_assert(len == CompileTime_Get(vlen->source)->value);
#endif
    return len;
}

static bool
compute_vlist(PsycoObject *po, vinfo_t *v)
{
    int length = vlist_length(v);
    vinfo_t *newobj;
    vinfo_t *ob_item;

    newobj = psyco_generic_call(po, PyList_New, CfCommonNewRefPyObject, "l",
                                (long)length);
    if (newobj == NULL)
        return false;

    /* write the storing of the objects in the list */
    if (length > 0) {
        int i;
        ob_item = psyco_get_field(po, newobj, LIST_ob_item);
        if (ob_item == NULL)
            goto fail;

        for (i = 0; i < length; i++) {
            vinfo_t *vi = v->array->items[VLIST_ITEMS + i];
            extra_assert(vi != NULL);
            if (!psyco_put_nth_field(po, ob_item, FPYREF(LIST_itemsarray), i,
                                     vi))
                goto fail2;
        }
        vinfo_decref(ob_item, po);
    }

    /* forget fields that were only relevant in virtual-time */
    vinfo_array_shrink(po, v, LIST_TOTAL);
    psyco_forget_field(po, v, VAR_size);

    /* move the resulting non-virtual Python object back into 'v' */
    vinfo_move(po, v, newobj);
    return true;

fail2:
    vinfo_decref(ob_item, po);
fail:
    vinfo_decref(newobj, po);
    return false;
}

DEFINEFN
bool
PsycoList_IsVirtual(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_vlist);
}

/*** compact lists ***/

PSY_INLINE vinfo_t *
PsycoList_NEW(int size);

#define CLIST_word FMUT(DEF_ARRAY(long, 0))
#define CLIST_SIZE offsetof(le_compact_list_t, size)
#define CLIST_ALLOCATED offsetof(le_compact_list_t, allocated)
#define CLIST_ITEMS offsetof(le_compact_list_t, items)
/* the most items a virtual list made compact passes in one call */
#define CLIST_WORDS_MAX 64

/* The kind of compact list virtual list v's items and 'item' (where not
   NULL) are kept in: LE_LIST_EMPTY where there are none, a raw kind
   where all are of it, its items' raw words then in 'raw', else
   LE_LIST_OBJECT; -1 on an error. */
static int
vlist_kind(PsycoObject *po, vinfo_t *v, vinfo_t *item, vinfo_array_t *raw)
{
    int i, n = vlist_length(v), kind = LE_LIST_EMPTY;
    for (i = 0; i <= n && kind != LE_LIST_OBJECT; i++) {
        vinfo_t *f = i < n ? v->array->items[VLIST_ITEMS + i] : item, *w;
        int k;
        if (f == NULL)
            continue;
        k = PsycoCompact_RawKind(po, f, &w);
        if (k < 0)
            return -1;
        if (i < n)
            raw->items[i] = w;
        else if (w != NULL)
            vinfo_decref(w, po);
        kind = kind == LE_LIST_EMPTY || kind == k ? k : LE_LIST_OBJECT;
    }
    return kind;
}

/* virtual list v as a compact list of 'kind' with room for 'allocated'
   (its length at least): its items' words given to the block, raw ones
   from 'words' (vlist_kind), consumed */
static bool
vlist_compact(PsycoObject *po, vinfo_t *v, int kind, Py_ssize_t allocated,
              vinfo_array_t *words)
{
    int i, n = vlist_length(v);
    le_layout_t *layout = le_list_layouts[kind];
    vinfo_t *block;
    bool ok = PsycoRegion_MarkFor(po, v);
    for (i = 0; ok && i < n && kind == LE_LIST_OBJECT; i++)
        ok = PsycoCompact_Ready(po, v->array->items[VLIST_ITEMS + i]);
    for (i = 0; ok && i < n && kind == LE_LIST_OBJECT; i++) {
        vinfo_xdecref(words->items[i], po);
        words->items[i] =
            PsycoCompact_Word(po, v->array->items[VLIST_ITEMS + i]);
        ok = words->items[i] != NULL;
    }
    block = !ok ? NULL
                : psyco_generic_call(
                      po, le_list_new,
                      CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock,
                      "llli", (long)layout, (long)n, (long)allocated, words);
    array_delete(words, po);
    if (block == NULL)
        return false;
    PsycoCompact_Become(po, v, block, layout);
    return true;
}

/* virtual list v made compact, its items with 'item' it is about to hold
   of one raw kind, else objects, or none */
static bool
vlist_settle(PsycoObject *po, vinfo_t *v, vinfo_t *item)
{
    int kind;
    vinfo_array_t *words;
    if (le_list_layouts[0] == NULL || vlist_length(v) > CLIST_WORDS_MAX)
        return compute_vinfo(v, po);
    words = array_new(vlist_length(v));
    kind = vlist_kind(po, v, item, words);
    if (kind < 0) {
        array_delete(words, po);
        return false;
    }
    return vlist_compact(po, v, kind, vlist_length(v), words);
}

DEFINEFN
bool
PsycoList_Compact(PsycoObject *po, vinfo_t *v)
{
    return vlist_settle(po, v, NULL);
}

DEFINEFN
vinfo_t *
PsycoList_AsTuple(PsycoObject *po, vinfo_t *v)
{
    if (PsycoInstance_IsCompact(v))
        return psyco_generic_call(
            po, le_list_as_tuple,
            CfCommonNewRefPyObject | CfNoPython | CfNoBlock, "v",
            v->array->items[iCOMPACT_BLOCK]);
    return psyco_generic_call(po, PyList_AsTuple,
                              CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                              "v", v);
}

/* whether compact list v is still compact on this path: 1 (*pl its
   layout); 0 where C code made it real, v then the real list; -1 on an
   error */
static int
clist_live(PsycoObject *po, vinfo_t *v, le_layout_t **pl)
{
    return PsycoCompact_Check(po, v, pl);
}

static vinfo_t *
clist_field(PsycoObject *po, vinfo_t *v, long offset)
{
    return psyco_get_field_offset(po, v->array->items[iCOMPACT_BLOCK],
                                  CLIST_word, offset);
}

/* the condition that index i is past the list's end */
static condition_code_t
clist_past(PsycoObject *po, vinfo_t *v, vinfo_t *i)
{
    condition_code_t cc;
    vinfo_t *size = clist_field(po, v, CLIST_SIZE);
    if (size == NULL)
        return CC_ERROR;
    cc = integer_cmp(po, i, size, Py_GE | COMPARE_UNSIGNED);
    vinfo_decref(size, po);
    return cc;
}

static vinfo_t *
clist_word(PsycoObject *po, vinfo_t *v, vinfo_t *i)
{
    vinfo_t *w, *items = clist_field(po, v, CLIST_ITEMS);
    if (items == NULL)
        return NULL;
    w = psyco_get_field_array(po, items, CLIST_word, i);
    vinfo_decref(items, po);
    return w;
}

/* item i of compact list v, of layout l, in bounds: a new reference */
static vinfo_t *
clist_read(PsycoObject *po, vinfo_t *v, le_layout_t *l, vinfo_t *i)
{
    int kind = LE_LIST_KIND(l), repeated = LE_LIST_REPEATED(kind);
    vinfo_t *w, *r;
    switch (repeated) {
        case LE_SLOT_NONE:
            return psyco_vi_None();
        case LE_SLOT_TRUE:
            return psyco_vi_Py_True();
        case LE_SLOT_FALSE:
            return psyco_vi_Py_False();
    }
#if ALL_CHECKS
    /* checked builds: the item checked as compiled code reads it
       (compact.h:le_verify_item) */
    if (psyco_generic_call(po, le_verify_item, CfNoReturnValue | CfNoPython,
                           "vvl", v->array->items[iCOMPACT_BLOCK], i,
                           (long)"list item read") == NULL)
        return NULL;
#endif
    if (repeated >= 0) {
        kind = repeated;
        w = clist_field(po, v, CLIST_ITEMS);
    }
    else
        w = clist_word(po, v, i);
    if (w == NULL)
        return NULL;
    if (kind == LE_LIST_INT || kind == LE_LIST_FLOAT)
        return PsycoCompact_RawValue(w, kind);
    r = PsycoCompact_Value(po, w);
    vinfo_decref(w, po);
    return r;
}

static vinfo_t *
clist_item(PsycoObject *po, vinfo_t *v, le_layout_t *l, vinfo_t *i)
{
    condition_code_t cc = clist_past(po, v, i);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc)) {
        PycException_SetString(po, PyExc_IndexError, LE_MSG_LIST_INDEX_RANGE);
        return NULL;
    }
    assert_nonneg(i);
    return clist_read(po, v, l, i);
}

/* Before the list's check, what a store of v into a compact list writes:
   v's raw word, of *pkind, or its object word (LE_LIST_OBJECT), as making
   it compact or real may run code; NULL on an error. */
static vinfo_t *
store_prepare(PsycoObject *po, vinfo_t *v, int *pkind)
{
    vinfo_t *w;
    *pkind = PsycoCompact_RawKind(po, v, &w);
    if (*pkind < 0)
        return NULL;
    return *pkind == LE_LIST_OBJECT ? PsycoCompact_Word(po, v) : w;
}

/* After the check of 'list', of layout *pl: the word to store for v, of
   'kind', from store_prepare (consumed): the list widened first where its
   items are of another kind, *pl then the wider layout, and v boxed where
   they are objects, which runs no code. A real object's reference is
   taken by the store. NULL on an error. */
static vinfo_t *
store_word(PsycoObject *po, vinfo_t *list, le_layout_t **pl, vinfo_t *v,
           int kind, vinfo_t *word)
{
    int now = LE_LIST_KIND(*pl), repeated = LE_LIST_REPEATED(now);
    int to = now == kind || now == LE_LIST_EMPTY          ? kind
             : repeated == kind && kind != LE_LIST_OBJECT ? kind
                                                          : LE_LIST_OBJECT;
    if (to != now) {
        le_layout_t *wider = le_list_layouts[to];
        if (psyco_generic_call(po, le_list_widen,
                               CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                               "vl", list->array->items[iCOMPACT_BLOCK],
                               (long)wider) == NULL) {
            vinfo_decref(word, po);
            return NULL;
        }
        vinfo_setitem(
            po, list, iCOMPACT_LAYOUT,
            vinfo_new(CompileTime_NewSk(sk_new((long)wider, SkFlagFixed))));
        *pl = wider;
    }
    if (to == LE_LIST_OBJECT && kind != LE_LIST_OBJECT) {
        vinfo_decref(word, po);
        word = PsycoCompact_Word(po, v);
        if (word == NULL)
            return NULL;
    }
    if (to == LE_LIST_OBJECT && !PsycoInstance_IsCompact(v))
        consume_reference(po, word);
    return word;
}

/* item word w stored over old: w counted, the reference old held dropped */
static void
cimpl_item_relink(uintptr_t w, uintptr_t old)
{
    le_compact_link(w);
    if (old & LE_COMPACT_TAG)
        le_compact_unlink(old);
    else
        Py_DECREF((PyObject *)old);
}

/* item i = v, its word and kind from store_prepare (consumed); NULL on an
   error */
static vinfo_t *
clist_ass_item(PsycoObject *po, vinfo_t *list, le_layout_t *l, vinfo_t *i,
               vinfo_t *v, int kind, vinfo_t *word)
{
    vinfo_t *items, *old;
    bool ok;
    condition_code_t cc = clist_past(po, list, i);
    if (cc == CC_ERROR) {
        vinfo_decref(word, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(word, po);
        PycException_SetString(po, PyExc_IndexError,
                               LE_MSG_LIST_ASSIGN_INDEX_RANGE);
        return NULL;
    }
    assert_nonneg(i);
    word = store_word(po, list, &l, v, kind, word);
    if (word == NULL)
        return NULL;
    items = clist_field(po, list, CLIST_ITEMS);
    old = items == NULL || LE_LIST_KIND(l) != LE_LIST_OBJECT
              ? NULL
              : psyco_get_field_array(po, items, CLIST_word, i);
    ok = items != NULL && (old != NULL || LE_LIST_KIND(l) != LE_LIST_OBJECT);
    ok = ok && psyco_put_field_array(po, items, CLIST_word, i, word);
    vinfo_xdecref(items, po);
    ok = ok && (old == NULL || psyco_generic_call(po, cimpl_item_relink,
                                                  CfNoReturnValue | CfNoPython,
                                                  "vv", word, old) != NULL);
    if (old != NULL)
        po->pr.unlinked = 1;
#if ALL_CHECKS
    ok = ok &&
         psyco_generic_call(po, le_verify_item, CfNoReturnValue | CfNoPython,
                            "vvl", list->array->items[iCOMPACT_BLOCK], i,
                            (long)"list item store") != NULL;
#endif
    PsycoCompact_WordRelease(po, word);
    vinfo_xdecref(old, po);
    return ok ? VINFO_OK : NULL;
}

/* v appended, its word and kind from store_prepare (consumed), where the
   list has room, after a resize as CPython's where it hasn't */
static bool
clist_append(PsycoObject *po, vinfo_t *list, le_layout_t *l, vinfo_t *v,
             int kind, vinfo_t *word)
{
    vinfo_t *block = list->array->items[iCOMPACT_BLOCK];
    vinfo_t *size, *allocated, *items, *more;
    condition_code_t cc;
    bool ok;
    word = store_word(po, list, &l, v, kind, word);
    if (word == NULL)
        return false;
    size = clist_field(po, list, CLIST_SIZE);
    if (size == NULL) {
        vinfo_decref(word, po);
        return false;
    }
    allocated = clist_field(po, list, CLIST_ALLOCATED);
    if (allocated == NULL) {
        vinfo_decref(size, po);
        vinfo_decref(word, po);
        return false;
    }
    cc = integer_cmp(po, size, allocated, Py_GE);
    vinfo_decref(allocated, po);
    more = cc == CC_ERROR ? NULL : integer_add_i(po, size, 1, false);
    if (more == NULL) {
        vinfo_decref(size, po);
        vinfo_decref(word, po);
        return false;
    }
    if (runtime_condition_f(po, cc) &&
        psyco_generic_call(po, le_list_resize,
                           CfCommonIntZeroOk | CfNoPython | CfNoBlock, "vv",
                           block, more) == NULL) {
        vinfo_decref(more, po);
        vinfo_decref(size, po);
        vinfo_decref(word, po);
        return false;
    }
    items = clist_field(po, list, CLIST_ITEMS);
    ok = items != NULL &&
         psyco_put_field_array(po, items, CLIST_word, size, word) &&
         psyco_put_field_offset(po, block, CLIST_word, CLIST_SIZE, more);
    ok = ok && (!PsycoInstance_IsCompact(v) || PsycoCompact_Link(po, word));
    vinfo_xdecref(items, po);
    vinfo_decref(more, po);
    vinfo_decref(size, po);
    PsycoCompact_WordRelease(po, word);
    return ok;
}

/* list_contains on a compact list, as CPython's on the real list it may
   become meanwhile: the comparisons may run any code. A compact item is
   made real to be compared, a raw one boxed. */
static int
cimpl_clist_contains(le_compact_list_t *c, PyObject *el)
{
    Py_ssize_t i;
    int cmp = 0;
    for (i = 0; cmp == 0; i++) {
        PyObject *item;
        if (c->head & LE_COMPACT_TAG) {
            PyObject *l = (PyObject *)LE_COMPACT_POINTER(c->head);
            if (i >= PyList_GET_SIZE(l))
                break;
            item = PyList_GET_ITEM(l, i);
            Py_INCREF(item);
        }
        else {
            if (i >= c->size)
                break;
            item = le_list_item(c, i);
            if (item == NULL)
                return -1;
        }
        /* list_contains changed its order with tuplecontains */
#if LE_HAS_CONTAINS_ITEM_FIRST
        cmp = PyObject_RichCompareBool(item, el, Py_EQ);
#else
        cmp = PyObject_RichCompareBool(el, item, Py_EQ);
#endif
        Py_DECREF(item);
    }
    return cmp;
}

DEFINEFN int
PsycoList_Block(PsycoObject *po, vinfo_t *v, le_layout_t **pl)
{
    if (PsycoList_IsVirtual(v) && le_list_layouts[0] != NULL &&
        !PsycoList_Compact(po, v))
        return -1;
    if (!PsycoInstance_IsCompact(v) || Psyco_KnownType(v) != &PyList_Type)
        return 0;
    return clist_live(po, v, pl);
}

DEFINEFN vinfo_t *
PsycoList_Size(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *size = clist_field(po, v, CLIST_SIZE);
    if (size != NULL)
        assert_nonneg(size);
    return size;
}

/* compact list v of layout l, a new compact list made by 'fn' of 'args'
   (the block's then made from what the format gives), of 'layout' */
static vinfo_t *
clist_made(PsycoObject *po, le_layout_t *layout, void *fn, const char *fmt,
           vinfo_t *a, vinfo_t *b, vinfo_t *c)
{
    vinfo_t *r, *block;
    if (!PsycoRegion_MarkFor(po, NULL))
        return NULL;
    block = psyco_generic_call(
        po, fn, CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, fmt,
        a, b, c);
    if (block == NULL)
        return NULL;
    r = PsycoList_NEW(0);
    PsycoCompact_Become(po, r, block, layout);
    return r;
}

DEFINEFN vinfo_t *
PsycoList_Copy(PsycoObject *po, vinfo_t *v, le_layout_t *l)
{
    vinfo_t *lo = psyco_vi_Zero(), *r;
    vinfo_t *hi = vinfo_new(CompileTime_New(PY_SSIZE_T_MAX));
    r = clist_made(po, l, le_list_slice, "vvv",
                   v->array->items[iCOMPACT_BLOCK], lo, hi);
    vinfo_decref(hi, po);
    vinfo_decref(lo, po);
    return r;
}

/* whether a list of layout l keeps raw words that sort by value (raw
   ints or floats, a repeat of one value, or none) */
static bool
sorts_raw(le_layout_t *l)
{
    int kind = LE_LIST_KIND(l);
    return kind != LE_LIST_OBJECT && LE_LIST_REPEATED(kind) != LE_SLOT_OBJECT;
}

/* sorted(c): PySequence_List of its items, made as a tuple's are, which
   gives the list the room sorted() would, then sorted in place */
static PyObject *
cimpl_sorted_real(le_compact_list_t *c)
{
    PyObject *t = le_list_as_tuple(c), *r;
    if (t == NULL)
        return NULL;
    r = PySequence_List(t);
    Py_DECREF(t);
    if (r != NULL && PyList_Sort(r) < 0)
        Py_CLEAR(r);
    return r;
}

DEFINEFN vinfo_t *
PsycoList_SortedReal(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *r =
        psyco_generic_call(po, cimpl_sorted_real, CfCommonNewRefPyObject, "v",
                           v->array->items[iCOMPACT_BLOCK]);
    if (r != NULL)
        Psyco_AssertType(po, r, &PyList_Type);
    return r;
}

DEFINEFN vinfo_t *
PsycoList_Sorted(PsycoObject *po, vinfo_t *v, le_layout_t *l)
{
    if (!sorts_raw(l))
        return VINFO_OK;
    return clist_made(po, l, le_list_sorted, "v",
                      v->array->items[iCOMPACT_BLOCK], NULL, NULL);
}

static vinfo_t *
clist_slice(PsycoObject *po, vinfo_t *list, le_layout_t *l, vinfo_t *i,
            vinfo_t *j)
{
    vinfo_t *r, *block;
    if (!PsycoRegion_MarkFor(po, NULL))
        return NULL;
    block = psyco_generic_call(
        po, le_list_slice,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "vvv",
        list->array->items[iCOMPACT_BLOCK], i, j);
    if (block == NULL)
        return NULL;
    r = PsycoList_NEW(0);
    PsycoCompact_Become(po, r, block, l);
    return r;
}

DEFINEFN
int
PsycoList_Unpack(PsycoObject *po, vinfo_t *list, int n, vinfo_array_t *out)
{
    int i, live;
    condition_code_t cc;
    vinfo_t *size;
    le_layout_t *l;
    if (PsycoList_IsVirtual(list)) {
        if (vlist_length(list) != n)
            return 0;
        for (i = 0; i < n; i++) {
            out->items[i] = list->array->items[VLIST_ITEMS + i];
            vinfo_incref(out->items[i]);
            need_reference(po, out->items[i]);
        }
        return 1;
    }
    if (!PsycoInstance_IsCompact(list))
        return 0;
    live = clist_live(po, list, &l);
    if (live <= 0)
        return live;
    size = clist_field(po, list, CLIST_SIZE);
    if (size == NULL)
        return -1;
    cc = integer_cmp_i(po, size, n, Py_NE);
    vinfo_decref(size, po);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return 0; /* CPython's error, from the list made real */
    for (i = 0; i < n; i++) {
        vinfo_t *vi = vinfo_new(CompileTime_New(i));
        out->items[i] = clist_read(po, list, l, vi);
        vinfo_decref(vi, po);
        if (out->items[i] == NULL)
            return -1;
    }
    return 1;
}

PSY_INLINE vinfo_t *
list_maybe_compute(PsycoObject *po, vinfo_t *v)
{
    /* a list too long to stay virtual goes compact; decref v in case of
       error. */
    if (vlist_length(v) > VLIST_LENGTH_MAX) {
        if (!PsycoList_Compact(po, v)) {
            /* error */
            vinfo_decref(v, po);
            v = NULL;
        }
    }
    return v;
}

PSY_INLINE vinfo_t *
PsycoList_NEW(int size)
{
    /* returns a virtual list. The caller should use list_maybe_compute()
       after initialization. */
    vinfo_t *r = vinfo_new(VirtualTime_New(&psyco_computed_vlist));
    r->array = array_new(VLIST_ITEMS + size);
    r->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)(&PyList_Type)));
    r->array->items[iVAR_SIZE] =
        vinfo_new(CompileTime_NewSk(sk_new(size, SkFlagFixed)));
    return r;
}

DEFINEFN
vinfo_t *
PsycoList_New(PsycoObject *po, int size, vinfo_t **source)
{
    vinfo_t *v;
    int i;
    vinfo_t *r = PsycoList_NEW(size);
    extra_assert(source != NULL);
    for (i = 0; i < size; i++) {
        v = source[i];
        vinfo_incref(v);
        r->array->items[VLIST_ITEMS + i] = v;
    }
    return list_maybe_compute(po, r);
}

DEFINEFN
int
PsycoList_Load(vinfo_t *list)
{
    /* only for virtual lists */
    if (list->source == VirtualTime_New(&psyco_computed_vlist))
        return vlist_length(list);
    else
        return -1;
}

/***************************************************************/
/* pieces lists.                                               */

/* A list CPython would make from up to PIECES_MAX pieces: slices of exact
   lists (a source, its start and stop as PySlice_Unpack gives them, a step
   of 1 or -1), whole exact lists, or single items (step 0). The pieces read
   their sources when the list is made, not when it is taken, so it stays
   virtual only while no code can run that changes a list
   (PsycoList_ForcePieces, and pycompiler.c:keeps_pieces); its items are
   then CPython's. A source is one a local variable holds, so a piece keeps
   it alive no longer than CPython does. Stored into a slice of an exact
   list (plist_ass_subscript), its items go straight in; anywhere else it is
   made as one list. */
#define PIECES_MAX 4
#define PIECE_SRC 0
#define PIECE_START 1
#define PIECE_STOP 2
#define PIECE_STEP 3
#define PIECE_WORDS 4
#define PIECES_FIRST LIST_TOTAL
#define PIECE(v, k, f) \
    ((v)->array->items[PIECES_FIRST + (k) * PIECE_WORDS + (f)])

static source_virtual_t psyco_computed_pieces;

PSY_INLINE int
is_pieces(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_pieces);
}

PSY_INLINE int
pieces_count(vinfo_t *v)
{
    return (v->array->count - PIECES_FIRST) / PIECE_WORDS;
}

PSY_INLINE long
piece_step(vinfo_t *v, int k)
{
    return CompileTime_Get(PIECE(v, k, PIECE_STEP)->source)->value;
}

/* the items being gathered for a list, borrowed by no one: each holds a
   new reference until the list or the slice assignment takes it */
static PyObject **gathered = NULL;
static Py_ssize_t gathered_count = 0;
static int gathered_size = 0;

static void
gathered_clear(void)
{
    while (gathered_count > 0) Py_DECREF(gathered[--gathered_count]);
}

static int
gathered_room(Py_ssize_t n)
{
    if (le_grow(&gathered, &gathered_size, gathered_count + n, 64,
                sizeof *gathered) < 0) {
        gathered_clear();
        PyErr_NoMemory();
        return -1;
    }
    return 0;
}

/* list_subscript's slice of src (an exact list): its items appended */
static int
cimpl_gather(PyObject *src, Py_ssize_t start, Py_ssize_t stop, long step)
{
    Py_ssize_t n =
        PySlice_AdjustIndices(PyList_GET_SIZE(src), &start, &stop, step);
    PyObject **items = ((PyListObject *)src)->ob_item;
    if (gathered_room(n) < 0)
        return -1;
    for (; n > 0; n--, start += step) {
        Py_INCREF(items[start]);
        gathered[gathered_count++] = items[start];
    }
    return 0;
}

static int
cimpl_gather_item(PyObject *o)
{
    if (gathered_room(1) < 0)
        return -1;
    Py_INCREF(o);
    gathered[gathered_count++] = o;
    return 0;
}

/* what list_concat and list_slice make: PyList_New(n) holding them */
static PyObject *
cimpl_gathered_list(void)
{
    PyObject *r = PyList_New(gathered_count);
    if (r == NULL) {
        gathered_clear();
        return NULL;
    }
    if (gathered_count > 0)
        memcpy(((PyListObject *)r)->ob_item, gathered,
               gathered_count * sizeof(PyObject *));
    gathered_count = 0;
    return r;
}

/* list_ass_subscript's step-1 case, list_ass_slice, with the gathered items
   as the value. Of the same length as what they replace, they are swapped
   in and the old items decrefed from the last, as list_ass_slice decrefs
   them; otherwise list_ass_slice itself does it, resizing as CPython
   does. */
static int
cimpl_gathered_ass_slice(PyObject *self, Py_ssize_t lo, Py_ssize_t hi)
{
    PyObject **items, *v;
    Py_ssize_t k;
    int r;
    PySlice_AdjustIndices(Py_SIZE(self), &lo, &hi, 1);
    if (hi < lo)
        hi = lo;
    if (hi - lo != gathered_count) {
        v = cimpl_gathered_list();
        if (v == NULL)
            return -1;
        r = PyList_SetSlice(self, lo, hi, v);
        Py_DECREF(v);
        return r;
    }
    items = ((PyListObject *)self)->ob_item + lo;
    for (k = 0; k < gathered_count; k++) {
        PyObject *old = items[k];
        items[k] = gathered[k];
        gathered[k] = old;
    }
    while (gathered_count > 0) Py_DECREF(gathered[--gathered_count]);
    return 0;
}

/* the same for one piece, a slice of src */
static int
cimpl_ass_slice_from(PyObject *self, Py_ssize_t lo, Py_ssize_t hi,
                     PyObject *src, Py_ssize_t start, Py_ssize_t stop,
                     long step)
{
    if (cimpl_gather(src, start, stop, step) < 0)
        return -1;
    return cimpl_gathered_ass_slice(self, lo, hi);
}

/* list_subscript's case for a step of -1 */
static PyObject *
cimpl_list_slice_back(PyObject *self, Py_ssize_t start, Py_ssize_t stop)
{
    if (cimpl_gather(self, start, stop, -1) < 0)
        return NULL;
    return cimpl_gathered_list();
}

static PyObject *
cimpl_list_slice(PyObject *self, Py_ssize_t start, Py_ssize_t stop);

/* make the pieces' items exist first: an item that is itself a virtual list
   gathers its own when made, so it is made before this list's gathering
   starts */
static bool
pieces_items_ready(PsycoObject *po, vinfo_t *v)
{
    int k, n = pieces_count(v);
    for (k = 0; k < n; k++)
        if (!compute_vinfo(PIECE(v, k, PIECE_SRC), po))
            return false;
    return true;
}

/* the run-time calls that gather v's items */
static bool
pieces_gather(PsycoObject *po, vinfo_t *v)
{
    int k, n = pieces_count(v);
    for (k = 0; k < n; k++) {
        vinfo_t *r;
        long step = piece_step(v, k);
        if (step == 0)
            r = psyco_generic_call(po, cimpl_gather_item,
                                   CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                                   "v", PIECE(v, k, PIECE_SRC));
        else
            r = psyco_generic_call(
                po, cimpl_gather, CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                "vvvl", PIECE(v, k, PIECE_SRC), PIECE(v, k, PIECE_START),
                PIECE(v, k, PIECE_STOP), step);
        if (r == NULL)
            return false;
    }
    return true;
}

/* making the items runs no Python code; the other pieces lists are left */
static bool
compute_pieces(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *newobj;
    char pieces = po->pr.pieces;
    po->pr.pieces = 0;
    if (pieces_count(v) == 1 && piece_step(v, 0) != 0) {
        /* one slice: what list_subscript does */
        newobj = psyco_generic_call(
            po,
            piece_step(v, 0) == 1 ? (void *)cimpl_list_slice
                                  : (void *)cimpl_list_slice_back,
            CfCommonNewRefPyObject | CfNoPython | CfNoBlock, "vvv",
            PIECE(v, 0, PIECE_SRC), PIECE(v, 0, PIECE_START),
            PIECE(v, 0, PIECE_STOP));
    }
    else if (!pieces_items_ready(po, v) || !pieces_gather(po, v))
        newobj = NULL;
    else
        newobj = psyco_generic_call(
            po, cimpl_gathered_list,
            CfCommonNewRefPyObject | CfNoPython | CfNoBlock, "");
    po->pr.pieces = pieces;
    if (newobj == NULL)
        return false;
    vinfo_array_shrink(po, v, LIST_TOTAL);
    vinfo_move(po, v, newobj);
    Psyco_AssertType(po, v, &PyList_Type);
    return true;
}

/* a pieces list of n pieces, their words to be set */
static vinfo_t *
pieces_new(PsycoObject *po, int n)
{
    vinfo_t *r = vinfo_new(VirtualTime_New(&psyco_computed_pieces));
    r->array = array_new(PIECES_FIRST + n * PIECE_WORDS);
    r->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyList_Type));
    po->pr.pieces = 1;
    return r;
}

static void
piece_set(vinfo_t *r, int k, vinfo_t *src, vinfo_t *start, vinfo_t *stop,
          long step)
{
    vinfo_incref(src);
    PIECE(r, k, PIECE_SRC) = src;
    if (start == NULL) {
        start = psyco_vi_Zero();
        stop = psyco_vi_Zero();
    }
    else {
        vinfo_incref(start);
        vinfo_incref(stop);
    }
    PIECE(r, k, PIECE_START) = start;
    PIECE(r, k, PIECE_STOP) = stop;
    PIECE(r, k, PIECE_STEP) = vinfo_new(CompileTime_New(step));
}

/* whether a local variable holds 'v' */
static int
held_by_local(PsycoObject *po, vinfo_t *v)
{
    int i;
    for (i = 0; i < po->pr.stack_base; i++)
        if (LOC_LOCALS_PLUS[i] == v)
            return 1;
    return 0;
}

/* the pieces 'v' would give as part of a concatenation, or -1 if it gives
   none: a pieces list's own, a short virtual list's items, an exact list
   whole */
static int
operand_pieces(PsycoObject *po, vinfo_t *v)
{
    int n;
    if (is_pieces(v))
        return pieces_count(v);
    n = PsycoList_Load(v);
    if (n >= 0)
        return n;
    if (Psyco_KnownType(v) == &PyList_Type && !is_virtualtime(v->source) &&
        held_by_local(po, v))
        return 1;
    return -1;
}

static int
operand_copy(PsycoObject *po, vinfo_t *r, int k, vinfo_t *v)
{
    int i, n;
    if (is_pieces(v)) {
        n = pieces_count(v);
        for (i = 0; i < n; i++)
            piece_set(r, k + i, PIECE(v, i, PIECE_SRC),
                      PIECE(v, i, PIECE_START), PIECE(v, i, PIECE_STOP),
                      piece_step(v, i));
        return k + n;
    }
    n = PsycoList_Load(v);
    if (n >= 0) {
        for (i = 0; i < n; i++)
            piece_set(r, k + i, v->array->items[VLIST_ITEMS + i], NULL, NULL,
                      0);
        return k + n;
    }
    {
        vinfo_t *lo = vinfo_new(CompileTime_New(0));
        vinfo_t *hi = vinfo_new(CompileTime_New(PY_SSIZE_T_MAX));
        piece_set(r, k, v, lo, hi, 1);
        vinfo_decref(hi, po);
        vinfo_decref(lo, po);
        return k + 1;
    }
}

/* a + b as pieces, if one is pieces and together they are few enough */
static vinfo_t *
pieces_concat(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    int na, nb;
    vinfo_t *r;
    if (!is_pieces(a) && !is_pieces(b))
        return NULL;
    na = operand_pieces(po, a);
    nb = operand_pieces(po, b);
    if (na < 0 || nb < 0 || na + nb > PIECES_MAX)
        return NULL;
    r = pieces_new(po, na + nb);
    operand_copy(po, r, operand_copy(po, r, 0, a), b);
    return r;
}

static bool
force_walk(PsycoObject *po, vinfo_array_t *a, vinfo_t *keep, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL || v == keep)
            continue;
        if (is_pieces(v)) {
            if (!compute_vinfo(v, po))
                return false;
        }
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END) {
            if (!force_walk(po, v->array, keep, depth + 1))
                return false;
        }
    }
    return true;
}

/* make every pieces list but 'keep' (NULL: all of them) */
DEFINEFN
bool
PsycoList_ForcePieces(PsycoObject *po, vinfo_t *keep)
{
    if (!po->pr.pieces)
        return true;
    po->pr.pieces = 0;
    if (!force_walk(po, &po->vlocals, keep, 0))
        return false;
    if (keep != NULL)
        po->pr.pieces = 1;
    return true;
}

/* whether a slice of o can be a piece: o is held by a local variable, so
   the piece keeps it no longer than CPython would */
static int
slice_makes_piece(PsycoObject *po, vinfo_t *o)
{
    return !is_virtualtime(o->source) && held_by_local(po, o);
}

/* o[i:j] = value, a pieces list: its items gathered, then stored */
static vinfo_t *
pieces_ass_slice(PsycoObject *po, vinfo_t *o, vinfo_t *i, vinfo_t *j,
                 vinfo_t *value)
{
    vinfo_t *r;
    if (!PsycoList_ForcePieces(po, value))
        return NULL;
    /* making the items runs no Python code */
    po->pr.pieces = 0;
    if (pieces_count(value) == 1 && piece_step(value, 0) != 0)
        r = psyco_generic_call(
            po, cimpl_ass_slice_from,
            CfCommonIntZeroOk | CfNoPython | CfNoBlock, "vvvvvvl", o, i, j,
            PIECE(value, 0, PIECE_SRC), PIECE(value, 0, PIECE_START),
            PIECE(value, 0, PIECE_STOP), piece_step(value, 0));
    else if (!pieces_items_ready(po, value) || !pieces_gather(po, value))
        r = NULL;
    else
        r = psyco_generic_call(po, cimpl_gathered_ass_slice,
                               CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                               "vvv", o, i, j);
    po->pr.pieces = 1;
    return r;
}

/***************************************************************/
/*** list objects meta-implementation                        ***/

DEFINEFN
vinfo_t *
plist_item(PsycoObject *po, vinfo_t *a, vinfo_t *i)
{
    condition_code_t cc;
    vinfo_t *vlen;
    vinfo_t *ob_item;
    vinfo_t *result;

    if (PsycoList_IsVirtual(a) && !is_compiletime(i->source) &&
        !PsycoList_Compact(po, a))
        return NULL;
    if (PsycoInstance_IsCompact(a)) {
        le_layout_t *l;
        switch (clist_live(po, a, &l)) {
            case 1:
                return clist_item(po, a, l, i);
            case -1:
                return NULL;
        }
    }
    vlen = psyco_get_field(po, a, VAR_size);
    if (vlen == NULL)
        return NULL;

    cc = integer_cmp(po, i, vlen, Py_GE | COMPARE_UNSIGNED);
    vinfo_decref(vlen, po);
    if (cc == CC_ERROR)
        return NULL;

    if (runtime_condition_f(po, cc)) {
        PycException_SetString(po, PyExc_IndexError, LE_MSG_LIST_INDEX_RANGE);
        return NULL;
    }
    assert_nonneg(i);

    if (a->source == VirtualTime_New(&psyco_computed_vlist) &&
        is_compiletime(i->source)) {
        /* optimize virtual lists */
        vlist_length(a); /* for the assert()s */
        result =
            vinfo_getitem(a, VLIST_ITEMS + CompileTime_Get(i->source)->value);
        extra_assert(result != NULL);
        vinfo_incref(result);
        need_reference(po, result);
        return result;
    }

    ob_item = psyco_get_field(po, a, LIST_ob_item);
    if (ob_item == NULL)
        return NULL;

    result = psyco_get_field_array(po, ob_item, FPYREF(LIST_itemsarray), i);
    vinfo_decref(ob_item, po);
    return result;
}

static vinfo_t *
plist_ass_item(PsycoObject *po, vinfo_t *a, vinfo_t *i, vinfo_t *v)
{
    condition_code_t cc;
    vinfo_t *vlen;
    vinfo_t *ob_item;
    vinfo_t *old_value;
    bool ok;

    if (v == NULL) {
        /* XXX implement item deletion */
        return psyco_generic_call(po, PyList_Type.tp_as_sequence->sq_ass_item,
                                  CfCommonIntZeroOk, "vvl", a, i, (long)NULL);
    }

    /* the list may be a piece's source */
    if (!PsycoList_ForcePieces(po, NULL))
        return NULL;
    if (PsycoList_IsVirtual(a) && !is_compiletime(i->source) &&
        !PsycoList_Compact(po, a))
        return NULL;
    if (PsycoInstance_IsCompact(a)) {
        /* making v compact or real may run code: before the test */
        le_layout_t *l;
        int kind;
        vinfo_t *word = store_prepare(po, v, &kind);
        if (word == NULL)
            return NULL;
        switch (clist_live(po, a, &l)) {
            case 1:
                return clist_ass_item(po, a, l, i, v, kind, word);
            case -1:
                vinfo_decref(word, po);
                return NULL;
        }
        vinfo_decref(word, po);
    }
    vlen = psyco_get_field(po, a, VAR_size);
    if (vlen == NULL)
        return NULL;

    cc = integer_cmp(po, i, vlen, Py_GE | COMPARE_UNSIGNED);
    vinfo_decref(vlen, po);
    if (cc == CC_ERROR)
        return NULL;

    if (runtime_condition_f(po, cc)) {
        PycException_SetString(po, PyExc_IndexError,
                               LE_MSG_LIST_ASSIGN_INDEX_RANGE);
        return NULL;
    }
    assert_nonneg(i);

    if (a->source == VirtualTime_New(&psyco_computed_vlist) &&
        is_compiletime(i->source) && !vinfo_would_be_recursive(a, v)) {
        /* optimize virtual lists */
        vlist_length(a); /* for the assert()s */
        vinfo_incref(v);
        vinfo_setitem(po, a, VLIST_ITEMS + CompileTime_Get(i->source)->value,
                      v);
        return VINFO_OK;
    }

    ob_item = psyco_get_field(po, a, LIST_ob_item);
    if (ob_item == NULL)
        return NULL;

    old_value = psyco_get_field_array(po, ob_item, LIST_itemsarray, i);
    ok = (old_value != NULL) &&
         psyco_put_field_array(po, ob_item, FPYREF(LIST_itemsarray), i, v);

    vinfo_decref(ob_item, po);
    if (ok)
        psyco_decref_v(po, old_value);
    vinfo_xdecref(old_value, po);

    return ok ? VINFO_OK : NULL;
}

/* a + b of two compact lists whose items are kept alike, or where one
   has none yet: a new compact list; VINFO_OK where they aren't such */
static vinfo_t *
clist_concat(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    le_layout_t *la, *lb, *to;
    int ka, kb;
    if (PsycoList_IsVirtual(a) && PsycoList_IsVirtual(b))
        return VINFO_OK;
    switch (PsycoList_Block(po, a, &la)) {
        case 0:
            return VINFO_OK;
        case -1:
            return NULL;
    }
    switch (PsycoList_Block(po, b, &lb)) {
        case 0:
            return VINFO_OK;
        case -1:
            return NULL;
    }
    /* b's test may have found a made real */
    if (!PsycoInstance_IsCompact(a))
        return VINFO_OK;
    ka = LE_LIST_KIND(la);
    kb = LE_LIST_KIND(lb);
    if (LE_LIST_REPEATED(ka) >= 0 || LE_LIST_REPEATED(kb) >= 0 ||
        (ka != kb && ka != LE_LIST_EMPTY && kb != LE_LIST_EMPTY))
        return VINFO_OK;
    to = ka == LE_LIST_EMPTY ? lb : la;
    return clist_made(po, to, le_list_concat, "vvl",
                      a->array->items[iCOMPACT_BLOCK],
                      b->array->items[iCOMPACT_BLOCK], (vinfo_t *)to);
}

static vinfo_t *
psyco_plist_concat(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    PyTypeObject *btp = Psyco_NeedType(po, b);
    if (btp == NULL)
        return NULL;

    if (btp == &PyList_Type && Psyco_KnownType(a) == &PyList_Type) {
        vinfo_t *r = pieces_concat(po, a, b);
        if (r != NULL)
            return r;
        r = clist_concat(po, a, b);
        if (r != VINFO_OK)
            return r;
    }
    if (PyType_TypeCheck(btp, &PyList_Type)) {
        vinfo_t *r;
        int alen, blen;

        blen = PsycoList_Load(b);
        if (blen >= 0) {
            alen = PsycoList_Load(a);
            if (alen >= 0) {
                /* known source list lengths:
                   build a virtual list */
                vinfo_t *buffer[VLIST_LENGTH_MAX * 2];
                extra_assert(alen <= VLIST_LENGTH_MAX);
                extra_assert(blen <= VLIST_LENGTH_MAX);
                memcpy(buffer, a->array->items + VLIST_ITEMS,
                       alen * sizeof(vinfo_t *));
                memcpy(buffer + alen, b->array->items + VLIST_ITEMS,
                       blen * sizeof(vinfo_t *));
                return PsycoList_New(po, alen + blen, buffer);
            }
            else if (blen == 1) {
                /* XXX - fallback to an append ? */
            }
        }
        /* fallback - but we still know that the result is a list */
        r = psyco_generic_call(po, PyList_Type.tp_as_sequence->sq_concat,
                               CfCommonNewRefPyObject, "vv", a, b);
        if (r != NULL)
            Psyco_AssertType(po, r, &PyList_Type);
        return r;
    }

    /* fallback */
    return psyco_generic_call(po, PyList_Type.tp_as_sequence->sq_concat,
                              CfCommonNewRefPyObject, "vv", a, b);
}

DEFINEFN
bool
PsycoList_Append(PsycoObject *po, vinfo_t *v, vinfo_t *vitem)
{
    if (PsycoList_IsVirtual(v) && !vlist_settle(po, v, vitem))
        return false;
    if (PsycoInstance_IsCompact(v)) {
        /* making the item compact or real may run code: before the test */
        le_layout_t *l;
        int kind;
        vinfo_t *word = store_prepare(po, vitem, &kind);
        if (word == NULL)
            return false;
        switch (clist_live(po, v, &l)) {
            case 1:
                return clist_append(po, v, l, vitem, kind, word);
            case -1:
                vinfo_decref(word, po);
                return false;
        }
        vinfo_decref(word, po);
    }
    /* use the real PyList_Append */
    return psyco_generic_call(po, PyList_Append, CfCommonIntZeroOk, "vv", v,
                              vitem) != NULL;
}

/* list_subscript's slice case with step 1, after PySlice_Unpack */
static PyObject *
cimpl_list_slice(PyObject *self, Py_ssize_t start, Py_ssize_t stop)
{
    if (PySlice_AdjustIndices(Py_SIZE(self), &start, &stop, 1) <= 0)
        return PyList_New(0);
    return PyList_GetSlice(self, start, stop);
}

/* list_ass_subscript's slice case with step 1: list_ass_slice, which
   PyList_SetSlice is (value NULL deletes) */
static int
cimpl_list_ass_slice(PyObject *self, Py_ssize_t start, Py_ssize_t stop,
                     PyObject *value)
{
    PySlice_AdjustIndices(Py_SIZE(self), &start, &stop, 1);
    return PyList_SetSlice(self, start, stop, value);
}

/* list_subscript is also list.__getitem__ (METH_COEXIST), so
   super().__getitem__(i) brings it a subclass instance whose own slots run
   Python code; the generic meta would dispatch on those */
static vinfo_t *
plist_subscript(PsycoObject *po, vinfo_t *o, vinfo_t *key)
{
    /* a subclass's slots behind guards, as the generic meta
       reads them */
    void *slots[3];
    void *list_slots[3];
    int i;
    PyTypeObject *tp = Psyco_NeedType(po, o);
    if (tp == NULL)
        return NULL;
    slots[0] = &tp->tp_as_mapping->mp_subscript;
    slots[1] = &tp->tp_as_sequence->sq_item;
    slots[2] = &tp->tp_as_sequence->sq_length;
    list_slots[0] = PyList_Type.tp_as_mapping->mp_subscript;
    list_slots[1] = PyList_Type.tp_as_sequence->sq_item;
    list_slots[2] = PyList_Type.tp_as_sequence->sq_length;
    for (i = 0; i < 3; i++) {
        void *f;
        switch (Psyco_TypeSlot(po, tp, slots[i], &f)) {
            case 1:
                if (f == list_slots[i])
                    break;
                /* fall through */
            case 0:
                return psyco_generic_call(
                    po, PyList_Type.tp_as_mapping->mp_subscript,
                    CfCommonNewRefPyObject, "vv", o, key);
            default:
                return NULL;
        }
    }
    if (PsycoInstance_IsCompact(o) && Psyco_KnownType(key) == &PySlice_Type) {
        vinfo_t *i, *j, *r = NULL;
        le_layout_t *l;
        switch (PsycoSlice_Unpack(po, key, &i, &j)) {
            case -1:
                return NULL;
            case 1:
                switch (clist_live(po, o, &l)) {
                    case 1:
                        r = clist_slice(po, o, l, i, j);
                        break;
                    case 0:
                        r = psyco_generic_call(po, cimpl_list_slice,
                                               CfCommonNewRefPyObject, "vvv",
                                               o, i, j);
                        if (r != NULL)
                            Psyco_AssertType(po, r, &PyList_Type);
                        break;
                }
                vinfo_decref(j, po);
                vinfo_decref(i, po);
                return r;
        }
    }
    if (tp == &PyList_Type && slice_makes_piece(po, o)) {
        vinfo_t *i, *j, *r;
        int step;
        switch (PsycoSlice_UnpackStep(po, key, &i, &j, &step)) {
            case -1:
                return NULL;
            case 1:
                r = pieces_new(po, 1);
                piece_set(r, 0, o, i, j, step);
                vinfo_decref(j, po);
                vinfo_decref(i, po);
                return r;
        }
    }
    if (Psyco_KnownType(key) == &PySlice_Type) {
        vinfo_t *i, *j, *r;
        switch (PsycoSlice_Unpack(po, key, &i, &j)) {
            case -1:
                return NULL;
            case 1:
                r = psyco_generic_call(po, cimpl_list_slice,
                                       CfCommonNewRefPyObject, "vvv", o, i, j);
                vinfo_decref(j, po);
                vinfo_decref(i, po);
                if (r != NULL)
                    Psyco_AssertType(po, r, &PyList_Type);
                return r;
        }
    }
    return psyco_generic_subscript(po, o, key);
}

/* list_ass_subscript: a virtual slice is cimpl_list_ass_slice */
static vinfo_t *
plist_ass_subscript(PsycoObject *po, vinfo_t *o, vinfo_t *key, vinfo_t *value)
{
    PyTypeObject *ktp = Psyco_NeedType(po, key);
    if (ktp == NULL)
        return NULL;
    if (ktp == &PySlice_Type) {
        vinfo_t *i, *j, *r;
        switch (PsycoSlice_Unpack(po, key, &i, &j)) {
            case -1:
                return NULL;
            case 1:
                if (value != NULL && is_pieces(value) &&
                    Psyco_KnownType(o) == &PyList_Type &&
                    !is_virtualtime(o->source))
                    r = pieces_ass_slice(po, o, i, j, value);
                else if (value != NULL)
                    r = psyco_generic_call(po, cimpl_list_ass_slice,
                                           CfCommonIntZeroOk, "vvvv", o, i, j,
                                           value);
                else
                    r = psyco_generic_call(po, cimpl_list_ass_slice,
                                           CfCommonIntZeroOk, "vvvl", o, i, j,
                                           0L);
                vinfo_decref(j, po);
                vinfo_decref(i, po);
                return r;
        }
    }
    return psyco_generic_ass_subscript(po, o, key, value) ? VINFO_OK : NULL;
}

/* list_iter; a str.split() list held only by the caller is iterated
   without being made */
static vinfo_t *
plist_iter(PsycoObject *po, vinfo_t *v)
{
    if (PsycoUnicode_IsSplitList(v))
        return PsycoUnicode_SplitIter(po, v);
    return PsycoListIter_New(po, v);
}

/* listobject.c's sq_length */
static vinfo_t *
list_length(PsycoObject *po, vinfo_t *a)
{
    if (PsycoInstance_IsCompact(a)) {
        switch (clist_live(po, a, NULL)) {
            case 1: {
                vinfo_t *size = clist_field(po, a, CLIST_SIZE);
                if (size != NULL)
                    assert_nonneg(size);
                return size;
            }
            case -1:
                return NULL;
        }
    }
    return psyco_get_field(po, a, VAR_size);
}

/* list_contains */
static vinfo_t *
list_contains(PsycoObject *po, vinfo_t *a, vinfo_t *el)
{
    if (PsycoInstance_IsCompact(a)) {
        switch (clist_live(po, a, NULL)) {
            case 1:
                return psyco_generic_call(po, cimpl_clist_contains,
                                          CfCommonIntBoolOrError, "vv",
                                          a->array->items[iCOMPACT_BLOCK], el);
            case -1:
                return NULL;
        }
    }
    return psyco_generic_call(po, PyList_Type.tp_as_sequence->sq_contains,
                              CfCommonIntBoolOrError, "vv", a, el);
}

/* [v] * n of a one-item virtual list: a repeat list, of v's kind, v's
   word borrowed */
static vinfo_t *
plist_repeat(PsycoObject *po, vinfo_t *a, vinfo_t *n)
{
    vinfo_t *v, *word = NULL, *block, *r;
    int kind = LE_SLOT_OBJECT;
    if (!PsycoList_IsVirtual(a) || vlist_length(a) != 1 ||
        le_list_layouts[0] == NULL) {
        le_layout_t *l;
        switch (PsycoList_Block(po, a, &l)) {
            case 1:
                return clist_made(po, l, le_list_mul, "vv",
                                  a->array->items[iCOMPACT_BLOCK], n, NULL);
            case -1:
                return NULL;
        }
        return psyco_generic_call(po, PyList_Type.tp_as_sequence->sq_repeat,
                                  CfCommonNewRefPyObject, "vv", a, n);
    }
    v = a->array->items[VLIST_ITEMS];
    if (is_compiletime(v->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(v->source)->value;
        kind = o == Py_None    ? LE_SLOT_NONE
               : o == Py_True  ? LE_SLOT_TRUE
               : o == Py_False ? LE_SLOT_FALSE
                               : LE_SLOT_OBJECT;
    }
    if (kind == LE_SLOT_OBJECT) {
        kind = PsycoCompact_RawKind(po, v, &word);
        if (kind < 0)
            return NULL;
        if (kind == LE_SLOT_OBJECT &&
            (word = PsycoCompact_Word(po, v)) == NULL)
            return NULL;
    }
    if (!PsycoRegion_MarkFor(po, NULL)) {
        vinfo_xdecref(word, po);
        return NULL;
    }
    if (word == NULL)
        word = psyco_vi_Zero();
    block = psyco_generic_call(
        po, le_list_repeat,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "lvv",
        (long)le_list_layouts[LE_LIST_REPEAT + kind], n, word);
    vinfo_decref(word, po);
    if (block == NULL)
        return NULL;
    r = PsycoList_NEW(0);
    PsycoCompact_Become(po, r, block, le_list_layouts[LE_LIST_REPEAT + kind]);
    return r;
}

static PyCFunction cfunc_list_append;

/* l.append(x) */
static vinfo_t *
plist_append(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    if (PsycoInstance_IsCompact(self) || PsycoList_IsVirtual(self))
        return PsycoList_Append(po, self, x) ? psyco_vi_None() : NULL;
    return psyco_generic_call(po, cfunc_list_append, CfCommonNewRefPyObject,
                              "vv", self, x);
}

static PyCFunction cfunc_getsizeof;
static int getsizeof_flags;

/* sys.getsizeof(o) of a compact list: the size it has now, its block and
   item array; of a compact set, its block and table; of a compact tuple,
   its block's; VINFO_OK where o isn't
   one */
static vinfo_t *
compact_sizeof(PsycoObject *po, vinfo_t *o)
{
    PyTypeObject *tp;
    le_layout_t *l;
    if (!PsycoInstance_IsCompact(o))
        return VINFO_OK;
    tp = Psyco_NeedType(po, o);
    if (tp == NULL)
        return NULL;
    if (tp == &PyTuple_Type)
        switch (PsycoCompact_Check(po, o, &l)) {
            case 1:
                return PsycoLong_FROM_WORD(vinfo_new(CompileTime_New(
                    (long)(sizeof(le_compact_t) +
                           (l->nslots + l->reserved) * sizeof(uintptr_t)))));
            case -1:
                return NULL;
            default:
                return VINFO_OK;
        }
    if (tp != &PyList_Type && tp != &PySet_Type && tp != &PyFrozenSet_Type)
        return VINFO_OK;
    switch (clist_live(po, o, NULL)) {
        case 1: {
            vinfo_t *size =
                psyco_generic_call(po,
                                   tp == &PyList_Type ? (void *)le_list_sizeof
                                                      : (void *)le_set_sizeof,
                                   CfReturnTypeLong | CfNoPython | CfNoBlock,
                                   "v", o->array->items[iCOMPACT_BLOCK]);
            return size == NULL ? NULL : PsycoLong_FROM_WORD(size);
        }
        case -1:
            return NULL;
    }
    return VINFO_OK;
}

static vinfo_t *
psys_getsizeof(PsycoObject *po, vinfo_t *self, vinfo_t *vargs, vinfo_t *vkw)
{
    if (psyco_knowntobe(vkw, 0) && PsycoTuple_Load(vargs) == 1) {
        vinfo_t *r = compact_sizeof(po, PsycoTuple_GET_ITEM(vargs, 0));
        if (r != VINFO_OK)
            return r;
    }
    return psyco_generic_call(po, cfunc_getsizeof, CfCommonNewRefPyObject,
                              "vvv", self, vargs, vkw);
}

/* the same where sys.getsizeof is a fastcall builtin */
static vinfo_t *
psys_getsizeof_fast(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    if (PsycoTuple_Load(vargs) == 1) {
        vinfo_t *r = compact_sizeof(po, PsycoTuple_GET_ITEM(vargs, 0));
        if (r != VINFO_OK)
            return r;
    }
    return PsycoCFunction_CallFast(po, cfunc_getsizeof, getsizeof_flags, self,
                                   vargs);
}

static void
getsizeof_init(void)
{
    PyObject *sys = Psyco_DefineMetaModule("sys");
    PyObject *f = Psyco_GetModuleObject(sys, "getsizeof", &PyCFunction_Type);
    if (f != NULL && (PyCFunction_GET_FLAGS(f) & METH_FASTCALL))
        cfunc_getsizeof = Psyco_DefineModuleFast(
            sys, "getsizeof", &getsizeof_flags, psys_getsizeof_fast);
    else
        cfunc_getsizeof = Psyco_DefineModuleFn(
            sys, "getsizeof", METH_VARARGS | METH_KEYWORDS, psys_getsizeof);
    Py_XDECREF(f);
    Py_XDECREF(sys);
}

static PyCFunction cfunc_list_sort;
static int list_sort_flags;

/* l.sort() with no keywords: a compact list of raw items sorted in place,
   as no comparison runs Python */
static vinfo_t *
plist_sort(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    le_layout_t *l;
    if (PsycoTuple_Load(vargs) == 0)
        switch (PsycoList_Block(po, self, &l)) {
            case 1:
                if (!sorts_raw(l))
                    break;
                if (psyco_generic_call(
                        po, le_list_sort,
                        CfCommonIntZeroOk | CfNoPython | CfNoBlock, "v",
                        self->array->items[iCOMPACT_BLOCK]) == NULL)
                    return NULL;
                return psyco_vi_None();
            case -1:
                return NULL;
        }
    return PsycoCFunction_CallFast(po, cfunc_list_sort, list_sort_flags, self,
                                   vargs);
}

static PyCFunction cfunc_list_extend;

/* l.extend(x): a pending generator only the call holds runs fused
   (psyfunc.c:psyco_call_genexpr), each value appended to the list, as
   list_extend appends what it iterates */
static vinfo_t *
plist_extend(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    int fuse =
        Psyco_KnownType(self) == &PyList_Type ? psyco_genexpr_fuse(po, x) : 0;
    if (fuse < 0)
        return NULL;
    if (fuse == 0)
        return psyco_generic_call(po, cfunc_list_extend,
                                  CfCommonNewRefPyObject, "vv", self, x);
    return psyco_genexpr_into(po, x, GENEXPR_LIST, self);
}

INITIALIZATIONFN
void
psy_listobject_init(void)
{
    PyMappingMethods *mm;
    PySequenceMethods *m = PyList_Type.tp_as_sequence;
    Psyco_DefineMeta(PyList_Type.tp_as_sequence->sq_length, list_length);
    Psyco_DefineMeta(m->sq_item, plist_item);
    Psyco_DefineMeta(m->sq_ass_item, plist_ass_item);
    Psyco_DefineMeta(m->sq_concat, psyco_plist_concat);

    mm = PyList_Type.tp_as_mapping;
    if (mm) {
        Psyco_DefineMeta(mm->mp_subscript, plist_subscript);
        Psyco_DefineMeta(mm->mp_ass_subscript, plist_ass_subscript);
    }

    cfunc_list_extend =
        Psyco_DefineMethodFn(&PyList_Type, "extend", METH_O, plist_extend);
    cfunc_list_append =
        Psyco_DefineMethodFn(&PyList_Type, "append", METH_O, plist_append);
    {
        PyObject *sort =
            PyDict_GetItemString(le_type_dict(&PyList_Type), "sort");
        if (sort != NULL && Py_TYPE(sort) == &PyMethodDescr_Type &&
            ((PyMethodDescrObject *)sort)->d_method->ml_flags ==
                (METH_FASTCALL | METH_KEYWORDS)) {
            list_sort_flags = METH_FASTCALL | METH_KEYWORDS;
            cfunc_list_sort = Psyco_DefineMethodFn(
                &PyList_Type, "sort", list_sort_flags, plist_sort);
        }
    }
    Psyco_DefineMeta(m->sq_contains, list_contains);
    Psyco_DefineMeta(m->sq_repeat, plist_repeat);
    getsizeof_init();
    le_compact_list_init();

    /* iter(l) is a virtual list_iterator (piterobject.c) */
    if (PyList_Type.tp_iter != NULL)
        Psyco_DefineMeta(PyList_Type.tp_iter, &plist_iter);

    /* list object are mutable;
       they must be forced out of virtual-time across function calls */
    INIT_SVIRTUAL_NOCALL(psyco_computed_vlist, compute_vlist, NW_VLISTS);
    INIT_SVIRTUAL_NOCALL(psyco_computed_pieces, compute_pieces, NW_VLISTS);

    /*psyco_empty_list = PsycoList_NEW(0);*/
}
