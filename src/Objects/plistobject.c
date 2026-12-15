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
#include "pfloatobject.h"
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

/* made real from a call's record, as compute_vlist makes it */
static PyObject *
direct_compute_vlist(vinfo_t *v, char *data)
{
    int i, length = vlist_length(v);
    PyObject *list = PyList_New(length);
    for (i = 0; list != NULL && i < length; i++) {
        PyObject *item =
            direct_xobj_vinfo(v->array->items[VLIST_ITEMS + i], data);
        if (item == NULL)
            Py_CLEAR(list);
        else
            PyList_SET_ITEM(list, i, item);
    }
    return list;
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
    bool ok = true;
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
    int kind, i;
    vinfo_array_t *words;
    if (le_list_layouts[0] == NULL || vlist_length(v) > CLIST_WORDS_MAX)
        return compute_vinfo(v, po);
    for (i = 0; i < vlist_length(v); i++)
        PsycoCompact_StoredItem(po, v, VLIST_ITEMS + i);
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
PsycoList_FromRange(PsycoObject *po, vinfo_t **words)
{
    le_layout_t *l = le_list_layouts[LE_LIST_INT];
    vinfo_t *block, *r;
    if (l == NULL)
        return VINFO_OK;
    block = psyco_generic_call(
        po, le_list_range,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "lvvv",
        (long)l, words[0], words[1], words[2]);
    if (block == NULL)
        return NULL;
    r = PsycoList_NEW(0);
    PsycoCompact_Become(po, r, block, l);
    return r;
}

DEFINEFN
vinfo_t *
PsycoList_AsTuple(PsycoObject *po, vinfo_t *v)
{
    if (PsycoInstance_IsCompact(v))
        return psyco_generic_call(
            po, le_compact_as_tuple,
            CfCommonNewRefPyObject | CfNoPython | CfWalks | CfNoBlock, "v",
            v->array->items[iCOMPACT_BLOCK]);
    return psyco_generic_call(po, PyList_AsTuple,
                              CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                              "v", v);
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
        if (i >= le_compact_length((le_compact_t *)c))
            break;
        item = le_compact_item((le_compact_t *)c, i);
        if (item == NULL)
            return -1;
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
    return PsycoCompact_Check(po, v, pl);
}

/* compact list v of layout l, a new compact list made by 'fn' of 'args'
   (the block's then made from what the format gives), of 'layout' */
static vinfo_t *
clist_made(PsycoObject *po, le_layout_t *layout, void *fn, const char *fmt,
           vinfo_t *a, vinfo_t *b, vinfo_t *c)
{
    vinfo_t *r, *block;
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

/* whether sorting a list of layout l may run Python: where its items are
   objects, le_list_sort finds at run time whether they compare in C */
static bool
sorts_raw(le_layout_t *l)
{
    int kind = LE_LIST_KIND(l);
    return kind != LE_LIST_OBJECT && LE_LIST_REPEATED(kind) != LE_SLOT_OBJECT;
}

DEFINEFN vinfo_t *
PsycoList_Sorted(PsycoObject *po, vinfo_t *v, le_layout_t *l)
{
    vinfo_t *r, *block;
    block = psyco_generic_call(po, le_list_sorted,
                               CfReturnTypePtr | CfPyErrIfNull |
                                   (sorts_raw(l) ? CfNoPython | CfNoBlock : 0),
                               "v", v->array->items[iCOMPACT_BLOCK]);
    if (block == NULL)
        return NULL;
    r = PsycoList_NEW(0);
    PsycoCompact_Become(po, r, block, l);
    return r;
}

static vinfo_t *
clist_slice(PsycoObject *po, vinfo_t *list, le_layout_t *l, vinfo_t *i,
            vinfo_t *j, long step)
{
    vinfo_t *r, *block;
    if (step == 1)
        block = psyco_generic_call(
            po, le_list_slice,
            CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "vvv",
            list->array->items[iCOMPACT_BLOCK], i, j);
    else
        block = psyco_generic_call(
            po, le_list_slice_step,
            CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "vvvl",
            list->array->items[iCOMPACT_BLOCK], i, j, step);
    if (block == NULL)
        return NULL;
    r = PsycoList_NEW(0);
    PsycoCompact_Become(po, r, block, l);
    return r;
}

/* PsycoList_Unpack of a real list: its size compared with n, then its
   items read with their references */
static int
real_unpack(PsycoObject *po, vinfo_t *list, int n, vinfo_array_t *out)
{
    int i;
    condition_code_t cc;
    vinfo_t *ob_item, *size = psyco_get_field(po, list, VAR_size);
    if (size == NULL)
        return -1;
    cc = integer_cmp_i(po, size, n, Py_NE);
    vinfo_decref(size, po);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return 0; /* CPython's error */
    ob_item = psyco_get_field(po, list, LIST_ob_item);
    if (ob_item == NULL)
        return -1;
    for (i = 0; i < n; i++) {
        out->items[i] =
            psyco_get_nth_field(po, ob_item, FPYREF(LIST_itemsarray), i);
        if (out->items[i] == NULL)
            break;
    }
    vinfo_decref(ob_item, po);
    return i == n ? 1 : -1;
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
        return is_virtualtime(list->source) ? 0
                                            : real_unpack(po, list, n, out);
    live = PsycoCompact_Check(po, list, &l);
    if (live <= 0)
        return live;
    size = PsycoBlock_Size(po, list, l);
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
        out->items[i] = PsycoBlock_GetItem(po, list, l, vi);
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
   of 1 or -1, or any step of a compact list), whole exact lists, or single
   items (step 0). A source is a real list or a compact list whose items
   are an array (not a repeat). The pieces read their sources when the list
   is made, not when it is taken, so it stays virtual only while no code
   can run that changes a list (PsycoList_ForcePieces, and
   pycompiler.c:keeps_pieces); its items are then CPython's. A source is
   one a local variable holds, so a piece keeps it alive no longer than
   CPython does. Stored into a slice of an exact list (plist_ass_subscript),
   its items go straight in; anywhere else it is made as one list: a
   compact one where compiled code alone sees it (pieces_settle). With a
   compact source, the items are gathered as words of the compact list kind
   they all fit (pieces_kind), and a list made real is made compact first
   (compute_pieces). */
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

/* the items being gathered for a list, borrowed by no one: words of the
   list kind 'gathered_kind', each holding a new reference where it is an
   object's (a real object's, or a compact block's, tagged) until the list
   or the slice assignment takes it */
static uintptr_t *gathered = NULL;
static Py_ssize_t gathered_count = 0;
static int gathered_size = 0;
static int gathered_kind = LE_LIST_OBJECT;

static void
gathered_clear(void)
{
    if (gathered_kind != LE_LIST_OBJECT) {
        gathered_count = 0;
        return;
    }
    while (gathered_count > 0) {
        uintptr_t w = gathered[--gathered_count];
        if (w & LE_COMPACT_TAG)
            Le_DECREF(w);
        else
            Py_DECREF((PyObject *)w);
    }
}

/* room for n more words of list kind 'kind' */
static int
gathered_room(Py_ssize_t n, int kind)
{
    gathered_kind = kind;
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
    if (gathered_room(n, LE_LIST_OBJECT) < 0)
        return -1;
    for (; n > 0; n--, start += step) {
        Py_INCREF(items[start]);
        gathered[gathered_count++] = (uintptr_t)items[start];
    }
    return 0;
}

static int
cimpl_gather_item(PyObject *o)
{
    if (gathered_room(1, LE_LIST_OBJECT) < 0)
        return -1;
    Py_INCREF(o);
    gathered[gathered_count++] = (uintptr_t)o;
    return 0;
}

/* compact list c's slice, as words of list kind 'to' (c's own, or
   objects) */
static int
cimpl_gather_block(le_compact_list_t *c, Py_ssize_t start, Py_ssize_t stop,
                   long step, long to)
{
    Py_ssize_t n = PySlice_AdjustIndices(le_compact_length((le_compact_t *)c),
                                         &start, &stop, step);
    if (gathered_room(n, (int)to) < 0)
        return -1;
    if (le_list_words(c, start, n, step, (int)to, gathered + gathered_count) <
        0) {
        gathered_clear();
        return -1;
    }
    gathered_count += n;
    return 0;
}

/* one item's word w, of list kind 'to' (borrowed where an object's) */
static int
cimpl_gather_word(uintptr_t w, long to)
{
    if (gathered_room(1, (int)to) < 0)
        return -1;
    if (to == LE_LIST_OBJECT) {
        if (w & LE_COMPACT_TAG)
            Le_INCREF(w);
        else
            Py_INCREF((PyObject *)w);
    }
    gathered[gathered_count++] = w;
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
        items[k] = (PyObject *)gathered[k];
        gathered[k] = (uintptr_t)old;
    }
    gathered_clear();
    return 0;
}

/* the same into compact list c, the gathered words of its kind */
static int
cimpl_gathered_clist_ass_slice(le_compact_list_t *c, Py_ssize_t lo,
                               Py_ssize_t hi)
{
    Py_ssize_t n = gathered_count;
    gathered_count = 0;
    return le_list_ass_words(c, lo, hi, gathered, n);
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

/* the list kind of compact list v's items, its layout known, or -1 */
static int
clist_known_kind(vinfo_t *v)
{
    vinfo_t *vl = v->array->items[iCOMPACT_LAYOUT];
    if (vl == NULL || !is_compiletime(vl->source))
        return -1;
    return LE_LIST_KIND((le_layout_t *)CompileTime_Get(vl->source)->value);
}

/* whether a piece can read compact list v, checked: a local variable holds
   it, and its items are an array (not one repeated value) */
static int
clist_source(PsycoObject *po, vinfo_t *v)
{
    int kind;
    if (!PsycoInstance_IsCompact(v) || Psyco_KnownType(v) != &PyList_Type ||
        !held_by_local(po, v))
        return 0;
    kind = clist_known_kind(v);
    return kind >= 0 && LE_LIST_REPEATED(kind) < 0;
}

/* whether a piece of v is a slice of a compact list */
static bool
pieces_compact(vinfo_t *v)
{
    int k, n = pieces_count(v);
    for (k = 0; k < n; k++)
        if (piece_step(v, k) != 0 &&
            PsycoInstance_IsCompact(PIECE(v, k, PIECE_SRC)))
            return true;
    return false;
}

/* the list kind holding items of list kinds a and b */
static int
kinds_join(int a, int b)
{
    return b == LE_LIST_EMPTY || b == a ? a
           : a == LE_LIST_EMPTY         ? b
                                        : LE_LIST_OBJECT;
}

/* The list kind a compact list of v's items holds them in: a compact
   list's own, a real list's objects, an item's raw kind (its word then in
   raw[k]) or objects; raw only where all are alike, an empty list's
   aside; -1 on an error. Each compact list is checked first, as C code may
   have made it real (its items then gathered as objects). */
static int
pieces_kind(PsycoObject *po, vinfo_t *v, vinfo_t **raw)
{
    int k, n = pieces_count(v), kind = LE_LIST_EMPTY;
    for (k = 0; k < n; k++) {
        vinfo_t *src = PIECE(v, k, PIECE_SRC);
        raw[k] = NULL;
        if (piece_step(v, k) != 0 && PsycoInstance_IsCompact(src) &&
            PsycoCompact_Check(po, src, NULL) < 0)
            return -1;
    }
    for (k = 0; k < n; k++) {
        vinfo_t *src = PIECE(v, k, PIECE_SRC);
        int pk;
        if (piece_step(v, k) == 0) {
            pk = PsycoCompact_RawKind(po, src, &raw[k]);
            if (pk < 0) {
                while (k-- > 0) vinfo_xdecref(raw[k], po);
                return -1;
            }
        }
        else if (PsycoInstance_IsCompact(src))
            pk = clist_known_kind(src);
        else
            pk = LE_LIST_OBJECT;
        kind = kinds_join(kind, pk);
    }
    return kind;
}

/* the run-time calls that gather v's items as words of list kind 'to' for
   a compact list, with the raw words pieces_kind gave (consumed) */
static bool
pieces_gather_words(PsycoObject *po, vinfo_t *v, int to, vinfo_t **raw)
{
    vinfo_t *words[PIECES_MAX];
    int k, n = pieces_count(v);
    bool ok = true;
    /* an item's word first: making it compact may make a list */
    for (k = 0; k < n; k++) {
        words[k] = NULL;
        if (piece_step(v, k) != 0)
            continue;
        if (to == LE_LIST_OBJECT) {
            vinfo_xdecref(raw[k], po);
            words[k] =
                ok ? PsycoCompact_Word(po, PIECE(v, k, PIECE_SRC)) : NULL;
            ok = ok && words[k] != NULL;
        }
        else
            words[k] = raw[k];
        raw[k] = NULL;
    }
    for (k = 0; ok && k < n; k++) {
        vinfo_t *src = PIECE(v, k, PIECE_SRC);
        long step = piece_step(v, k);
        if (step == 0)
            ok = psyco_generic_call(po, cimpl_gather_word,
                                    CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                                    "vl", words[k], (long)to) != NULL;
        else if (PsycoInstance_IsCompact(src))
            ok = psyco_generic_call(po, cimpl_gather_block,
                                    CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                                    "vvvll", src->array->items[iCOMPACT_BLOCK],
                                    PIECE(v, k, PIECE_START),
                                    PIECE(v, k, PIECE_STOP), step,
                                    (long)to) != NULL;
        else
            ok = psyco_generic_call(po, cimpl_gather,
                                    CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                                    "vvvl", src, PIECE(v, k, PIECE_START),
                                    PIECE(v, k, PIECE_STOP), step) != NULL;
    }
    for (k = 0; k < n; k++) vinfo_xdecref(words[k], po);
    return ok;
}

static le_compact_list_t *
cimpl_clist_gathered(le_layout_t *layout)
{
    le_compact_list_t *r = le_list_new(layout, 0, gathered_count, NULL);
    if (r == NULL) {
        gathered_clear();
        return NULL;
    }
    if (gathered_count > 0)
        memcpy(r->items, gathered, gathered_count * sizeof(PyObject *));
    r->size = gathered_count;
    gathered_count = 0;
    return r;
}

/* pieces list v, a piece of which is a slice of a compact list, made a
   compact list of the kind pieces_kind gives: one slice as
   le_list_slice_step makes it */
static bool
pieces_made_compact(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *raw[PIECES_MAX], *block = NULL, *src = PIECE(v, 0, PIECE_SRC);
    int k, kind, n = pieces_count(v);
    char pieces = po->pr.pieces;
    po->pr.pieces = 0;
    kind = pieces_kind(po, v, raw);
    if (kind < 0)
        n = 0;
    else if (n == 1 && piece_step(v, 0) != 0 && PsycoInstance_IsCompact(src))
        block = psyco_generic_call(
            po, le_list_slice_step,
            CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "vvvl",
            src->array->items[iCOMPACT_BLOCK], PIECE(v, 0, PIECE_START),
            PIECE(v, 0, PIECE_STOP), piece_step(v, 0));
    else if (pieces_gather_words(po, v, kind, raw))
        block = psyco_generic_call(
            po, cimpl_clist_gathered,
            CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "l",
            (long)le_list_layouts[kind]);
    for (k = 0; k < n; k++) vinfo_xdecref(raw[k], po);
    po->pr.pieces = pieces;
    if (block == NULL)
        return false;
    PsycoCompact_Become(po, v, block, le_list_layouts[kind]);
    return true;
}

/* making the items runs no Python code; the other pieces lists are left */
static bool
compute_pieces(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *newobj;
    char pieces = po->pr.pieces;
    if (pieces_compact(v))
        return pieces_made_compact(po, v) && compute_vinfo(v, po);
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

/* what cimpl_list_slice, cimpl_list_slice_back and cimpl_gathered_list
   make, as a compact list of objects of 'layout' */
static le_compact_list_t *
cimpl_clist_slice(le_layout_t *layout, PyObject *src, Py_ssize_t start,
                  Py_ssize_t stop, long step)
{
    Py_ssize_t n = PySlice_AdjustIndices(PyList_GET_SIZE(src), &start, &stop,
                                         step),
               k;
    PyObject **items = ((PyListObject *)src)->ob_item;
    le_compact_list_t *r = le_list_new(layout, 0, n, NULL);
    if (r == NULL)
        return NULL;
    for (k = 0; k < n; k++, start += step) {
        Py_INCREF(items[start]);
        r->items[k] = (uintptr_t)items[start];
    }
    r->size = n;
    return r;
}

/* pieces list v made where it isn't seen outside compiled code: a compact
   list of its items, read now, as compute_pieces would read them */
static bool
pieces_settle(PsycoObject *po, vinfo_t *v)
{
    le_layout_t *layout = le_list_layouts[LE_LIST_OBJECT];
    vinfo_t *block;
    char pieces = po->pr.pieces;
    if (layout == NULL)
        return compute_vinfo(v, po);
    if (pieces_compact(v))
        return pieces_made_compact(po, v);
    po->pr.pieces = 0;
    if (pieces_count(v) == 1 && piece_step(v, 0) != 0)
        block = psyco_generic_call(
            po, cimpl_clist_slice,
            CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "lvvvl",
            (long)layout, PIECE(v, 0, PIECE_SRC), PIECE(v, 0, PIECE_START),
            PIECE(v, 0, PIECE_STOP), piece_step(v, 0));
    else if (!pieces_items_ready(po, v) || !pieces_gather(po, v))
        block = NULL;
    else
        block = psyco_generic_call(
            po, cimpl_clist_gathered,
            CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "l",
            (long)layout);
    po->pr.pieces = pieces;
    if (block == NULL)
        return false;
    PsycoCompact_Become(po, v, block, layout);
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

/* the pieces 'v' would give as part of a concatenation, or -1 if it gives
   none: a pieces list's own, a short virtual list's items, an exact list
   whole, real or compact (checked); -2 on an error */
static int
operand_pieces(PsycoObject *po, vinfo_t *v)
{
    int n;
    if (is_pieces(v))
        return pieces_count(v);
    n = PsycoList_Load(v);
    if (n >= 0)
        return n;
    if (PsycoInstance_IsCompact(v) && Psyco_KnownType(v) == &PyList_Type &&
        held_by_local(po, v)) {
        switch (PsycoCompact_Check(po, v, NULL)) {
            case -1:
                return -2;
            case 1:
                return clist_source(po, v) ? 1 : -1;
        }
    }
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

/* a + b as pieces, if one is pieces and together they are few enough;
   VINFO_OK where not, NULL on an error */
static vinfo_t *
pieces_concat(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    int na, nb;
    vinfo_t *r;
    if (!is_pieces(a) && !is_pieces(b))
        return VINFO_OK;
    na = operand_pieces(po, a);
    nb = na == -2 ? -2 : operand_pieces(po, b);
    if (na == -2 || nb == -2)
        return NULL;
    if (na < 0 || nb < 0 || na + nb > PIECES_MAX)
        return VINFO_OK;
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
            if (!pieces_settle(po, v))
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

/* compact list o, of list kind ko, its items made those of the wider kind
   'to' where that differs */
static bool
clist_widen(PsycoObject *po, vinfo_t *o, int ko, int to)
{
    le_layout_t *wider = le_list_layouts[to];
    if (to == ko)
        return true;
    if (psyco_generic_call(
            po, le_list_widen,
            CfCommonIntZeroOk | CfNoPython | CfWalks | CfNoBlock, "vl",
            o->array->items[iCOMPACT_BLOCK], (long)wider) == NULL)
        return false;
    vinfo_setitem(
        po, o, iCOMPACT_LAYOUT,
        vinfo_new(CompileTime_NewSk(sk_new((long)wider, SkFlagFixed))));
    return true;
}

/* le_list_ass_slice's call: where the items are objects, the old ones may
   be freed, with what they alone held, and their finalisers run */
static vinfo_t *
clist_ass_call(PsycoObject *po, int kind, void *fn, const char *fmt,
               vinfo_t *a, vinfo_t *b, vinfo_t *c, vinfo_t *d)
{
    if (kind == LE_LIST_OBJECT)
        return PsycoCompact_OwnBorrowed(po, NULL)
                   ? psyco_generic_call(po, fn, CfCommonIntZeroOk, fmt, a, b,
                                        c, d)
                   : NULL;
    return psyco_generic_call(
        po, fn, CfCommonIntZeroOk | CfNoPython | CfWalks | CfNoBlock, fmt, a,
        b, c, d);
}

/* o[i:j] = value, a pieces list, o a compact list of layout lo: value's
   items gathered as words of o's kind, o widened first where they are of
   another, and stored: 1; 0 where o turns out to have been made real
   (its slice assignment then left to the caller), -1 on an error */
static int
pieces_clist_ass_slice(PsycoObject *po, vinfo_t *o, le_layout_t *lo,
                       vinfo_t *i, vinfo_t *j, vinfo_t *value)
{
    vinfo_t *raw[PIECES_MAX];
    int k, kv, to, r = -1, ko = LE_LIST_KIND(lo), n = pieces_count(value);
    char pieces = po->pr.pieces;
    po->pr.pieces = 0;
    kv = pieces_kind(po, value, raw);
    if (kv < 0)
        n = 0;
    else if (!PsycoInstance_IsCompact(o))
        r = 0; /* a check of value's lists found o made real */
    else {
        to = kinds_join(ko, kv);
        if (clist_widen(po, o, ko, to) &&
            pieces_gather_words(po, value, to, raw) &&
            clist_ass_call(po, to, cimpl_gathered_clist_ass_slice, "vvv",
                           o->array->items[iCOMPACT_BLOCK], i, j,
                           NULL) != NULL)
            r = 1;
    }
    for (k = 0; k < n; k++) vinfo_xdecref(raw[k], po);
    po->pr.pieces = pieces;
    return r;
}

static int
cimpl_list_ass_slice(PyObject *self, Py_ssize_t start, Py_ssize_t stop,
                     PyObject *value);
static int
clist_ass_slice(PsycoObject *po, vinfo_t *o, vinfo_t *i, vinfo_t *j,
                vinfo_t *value);

/* whether the value stack holds v in more than one place */
static bool
stacked_twice(PsycoObject *po, vinfo_t *v)
{
    vinfo_t **stack = po->vlocals.items + po->pr.stack_base;
    int i, n = 0;
    for (i = 0; i < po->pr.stack_level; i++) n += stack[i] == v;
    return n > 1;
}

/* o[i:j] = value, a pieces list: its items gathered, then stored */
static vinfo_t *
pieces_ass_slice(PsycoObject *po, vinfo_t *o, vinfo_t *i, vinfo_t *j,
                 vinfo_t *value)
{
    vinfo_t *r;
    le_layout_t *lo;
    if (!PsycoList_ForcePieces(po, value))
        return NULL;
    if (stacked_twice(po, value)) {
        /* a later store of it (a = b[:] = c[1:]) sees the items as they
           are now, before this one changes o */
        if (!pieces_settle(po, value))
            return NULL;
        switch (clist_ass_slice(po, o, i, j, value)) {
            case -1:
                return NULL;
            case 1:
                return VINFO_OK;
        }
        return psyco_generic_call(po, cimpl_list_ass_slice, CfCommonIntZeroOk,
                                  "vvvv", o, i, j, value);
    }
    switch (PsycoList_Block(po, o, &lo)) {
        case -1:
            return NULL;
        case 1:
            if (LE_LIST_REPEATED(LE_LIST_KIND(lo)) >= 0)
                break;
            switch (pieces_clist_ass_slice(po, o, lo, i, j, value)) {
                case -1:
                    return NULL;
                case 1:
                    return VINFO_OK;
            }
    }
    if (pieces_compact(value) || PsycoInstance_IsCompact(o)) {
        /* value made a compact list, stored by list_ass_slice */
        if (!pieces_settle(po, value))
            return NULL;
        return psyco_generic_call(po, cimpl_list_ass_slice, CfCommonIntZeroOk,
                                  "vvvv", o, i, j, value);
    }
    /* making the items runs no Python code; letting go of the items they
       replace may, which leaves 'value', the only pieces list, as it is */
    po->pr.pieces = 0;
    /* in two calls, as a collection inside one can walk the frame, so
       neither takes stack arguments (x64/iencoding.c) */
    if (pieces_count(value) == 1 && piece_step(value, 0) != 0)
        r = psyco_generic_call(
                po, cimpl_gather, CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                "vvvl", PIECE(value, 0, PIECE_SRC),
                PIECE(value, 0, PIECE_START), PIECE(value, 0, PIECE_STOP),
                piece_step(value, 0)) == NULL
                ? NULL
                : psyco_generic_call(po, cimpl_gathered_ass_slice,
                                     CfCommonIntZeroOk | CfNoBlock, "vvv", o,
                                     i, j);
    else if (!pieces_items_ready(po, value) || !pieces_gather(po, value))
        r = NULL;
    else
        r = psyco_generic_call(po, cimpl_gathered_ass_slice,
                               CfCommonIntZeroOk | CfNoBlock, "vvv", o, i, j);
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
        result = psyco_item(po, a, i, LE_MSG_LIST_INDEX_RANGE);
        if (result != PSYCO_ITEM_REAL)
            return result;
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

    /* borrowed from the list, owned before anything could change it
       (Objects/pobject.h:PsycoItem_Lend) */
    result = psyco_get_field_array(po, ob_item, LIST_itemsarray, i);
    vinfo_decref(ob_item, po);
    if (result != NULL && is_runtime(result->source) &&
        !has_rtref(result->source))
        PsycoItem_Lend(po, result, a);
    else if (result != NULL)
        need_reference(po, result);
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
        vinfo_t *r =
            PsycoBlock_SetItem(po, a, i, v, LE_MSG_LIST_ASSIGN_INDEX_RANGE);
        if (r != PSYCO_ITEM_REAL)
            return r;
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

    /* the old item may be one the frame borrows */
    PsycoList_OwnItems(po);
    ob_item = psyco_get_field(po, a, LIST_ob_item);
    if (ob_item == NULL)
        return NULL;

    old_value = psyco_get_field_array(po, ob_item, LIST_itemsarray, i);
    ok = (old_value != NULL) && PsycoObject_ComputeOver(po, v, old_value) &&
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
        if (r != VINFO_OK)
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
        vinfo_t *r = PsycoBlock_SetItem(po, v, NULL, vitem, NULL);
        if (r != PSYCO_ITEM_REAL)
            return r != NULL;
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

/* list_subscript's slice case, after PySlice_Unpack */
static PyObject *
cimpl_list_slice_step(PyObject *self, Py_ssize_t start, Py_ssize_t stop,
                      long step)
{
    PyObject *r, *item;
    Py_ssize_t n, k;
    if (step == 1)
        return cimpl_list_slice(self, start, stop);
    n = PySlice_AdjustIndices(Py_SIZE(self), &start, &stop, step);
    r = PyList_New(n);
    if (r == NULL)
        return NULL;
    for (k = 0; k < n; k++, start += step) {
        item = PyList_GET_ITEM(self, start);
        Py_INCREF(item);
        PyList_SET_ITEM(r, k, item);
    }
    return r;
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
        long step;
        switch (PsycoSlice_UnpackStep(po, key, &i, &j, &step)) {
            case -1:
                return NULL;
            case 1:
                switch (PsycoCompact_Check(po, o, &l)) {
                    case 1:
                        if (clist_source(po, o)) {
                            /* a slice of it, to be made where used */
                            r = pieces_new(po, 1);
                            piece_set(r, 0, o, i, j, step);
                        }
                        else
                            r = clist_slice(po, o, l, i, j, step);
                        break;
                    case 0:
                        r = psyco_generic_call(po, cimpl_list_slice_step,
                                               CfCommonNewRefPyObject, "vvvl",
                                               o, i, j, step);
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
        long step;
        switch (PsycoSlice_UnpackStep(po, key, &i, &j, &step)) {
            case -1:
                return NULL;
            case 1:
                if (step != 1 && step != -1) {
                    vinfo_decref(j, po);
                    vinfo_decref(i, po);
                    break;
                }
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

/* o[i:j] = value, or del o[i:j] where value is NULL, of a compact list o
   and a compact or short virtual list value, which stay so: the items
   copied into o's block, o widened where value's are of another kind: 1;
   0 where they are no such lists, -1 on an error */
static int
clist_ass_slice(PsycoObject *po, vinfo_t *o, vinfo_t *i, vinfo_t *j,
                vinfo_t *value)
{
    le_layout_t *lo, *lv = NULL;
    int ko, kv, to;
    vinfo_t *r;
    if (!PsycoInstance_IsCompact(o) && !PsycoList_IsVirtual(o))
        return 0;
    if (value != NULL &&
        ((!PsycoInstance_IsCompact(value) && !PsycoList_IsVirtual(value)) ||
         Psyco_KnownType(value) != &PyList_Type))
        return 0;
    /* o may be a piece's source */
    if (!PsycoList_ForcePieces(po, NULL))
        return -1;
    if (value != NULL) {
        switch (PsycoList_Block(po, value, &lv)) {
            case 0:
                return 0;
            case -1:
                return -1;
        }
    }
    switch (PsycoList_Block(po, o, &lo)) {
        case 0:
            return 0;
        case -1:
            return -1;
    }
    /* o's test may have found value made real */
    if (value != NULL && !PsycoInstance_IsCompact(value))
        return 0;
    ko = LE_LIST_KIND(lo);
    kv = value != NULL ? LE_LIST_KIND(lv) : LE_LIST_EMPTY;
    if (LE_LIST_REPEATED(ko) >= 0 || LE_LIST_REPEATED(kv) >= 0)
        return 0;
    to = kinds_join(ko, kv);
    if (!clist_widen(po, o, ko, to))
        return -1;
    r = clist_ass_call(
        po, to, le_list_ass_slice, "vvvv", o->array->items[iCOMPACT_BLOCK], i,
        j,
        value != NULL ? value->array->items[iCOMPACT_BLOCK] : psyco_vi_Zero());
    return r != NULL ? 1 : -1;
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
        int done;
        switch (PsycoSlice_Unpack(po, key, &i, &j)) {
            case -1:
                return NULL;
            case 1:
                done = clist_ass_slice(po, o, i, j, value);
                if (done != 0) {
                    vinfo_decref(j, po);
                    vinfo_decref(i, po);
                    return done > 0 ? VINFO_OK : NULL;
                }
                if (value != NULL && is_pieces(value) &&
                    Psyco_KnownType(o) == &PyList_Type &&
                    (!is_virtualtime(o->source) ||
                     PsycoInstance_IsCompact(o) || PsycoList_IsVirtual(o)))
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
    le_layout_t *l;
    if (PsycoInstance_IsCompact(a)) {
        switch (PsycoCompact_Check(po, a, &l)) {
            case 1:
                return PsycoBlock_Size(po, a, l);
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
        switch (PsycoCompact_Check(po, a, NULL)) {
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
    v = PsycoCompact_StoredItem(po, a, VLIST_ITEMS);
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
                return PsycoLong_FROM_WORD(vinfo_new(
                    CompileTime_New((long)(sizeof(le_compact_t) +
                                           l->nslots * sizeof(uintptr_t)))));
            case -1:
                return NULL;
            default:
                return VINFO_OK;
        }
    if (tp != &PyList_Type && tp != &PySet_Type && tp != &PyFrozenSet_Type)
        return VINFO_OK;
    switch (PsycoCompact_Check(po, o, NULL)) {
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

/* l.sort() with no keywords: a compact list sorted in place where no
   comparison can run Python, else as its real list (le_list_sort) */
static vinfo_t *
plist_sort(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    le_layout_t *l;
    if (PsycoTuple_Load(vargs) == 0)
        switch (PsycoList_Block(po, self, &l)) {
            case 1:
                if (psyco_generic_call(
                        po, le_list_sort,
                        CfCommonIntZeroOk |
                            (sorts_raw(l) ? CfNoPython | CfNoBlock : 0),
                        "v", self->array->items[iCOMPACT_BLOCK]) == NULL)
                    return NULL;
                return psyco_vi_None();
            case -1:
                return NULL;
        }
    return PsycoCFunction_CallFast(po, cfunc_list_sort, list_sort_flags, self,
                                   vargs);
}

static PyCFunction cfunc_list_remove;

/* l.remove(x) of a compact list of raw ints, x an int or a bool, in the
   block (compact.c:le_list_remove_int) */
static vinfo_t *
plist_remove(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    le_layout_t *l;
    PyTypeObject *tp;
    switch (PsycoList_Block(po, self, &l)) {
        case 1:
            if (LE_LIST_KIND(l) != LE_LIST_INT)
                break;
            tp = Psyco_NeedType(po, x);
            if (tp == NULL)
                return NULL;
            if (tp != &PyLong_Type && tp != &PyBool_Type)
                break;
            if (psyco_generic_call(
                    po, le_list_remove_int,
                    CfCommonIntZeroOk | CfNoPython | CfWalks | CfNoBlock, "vv",
                    self->array->items[iCOMPACT_BLOCK], x) == NULL)
                return NULL;
            return psyco_vi_None();
        case -1:
            return NULL;
    }
    return psyco_generic_call(po, cfunc_list_remove, CfCommonNewRefPyObject,
                              "vv", self, x);
}

static PyCFunction cfunc_list_extend;

/* l.extend(x): a list x into a compact l is l[len(l):] = x, which
   list_extend's resize and copy are, both compact */
static vinfo_t *
plist_extend(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    vinfo_t *end;
    int done;
    if (Psyco_KnownType(self) == &PyList_Type &&
        Psyco_KnownType(x) == &PyList_Type) {
        end = vinfo_new(CompileTime_New(PY_SSIZE_T_MAX));
        done = clist_ass_slice(po, self, end, end, x);
        vinfo_decref(end, po);
        if (done != 0)
            return done > 0 ? psyco_vi_None() : NULL;
    }
    return psyco_generic_call(po, cfunc_list_extend, CfCommonNewRefPyObject,
                              "vv", self, x);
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
    cfunc_list_remove =
        Psyco_DefineMethodFn(&PyList_Type, "remove", METH_O, plist_remove);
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
    INIT_SVIRTUAL(psyco_computed_vlist, compute_vlist, direct_compute_vlist, 0,
                  NW_VLISTS, NW_FORCE);
    psyco_computed_vlist.direct_hands_off = true;
    INIT_SVIRTUAL_NOCALL(psyco_computed_pieces, compute_pieces, NW_VLISTS);

    /*psyco_empty_list = PsycoList_NEW(0);*/
}
