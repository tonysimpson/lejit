/*
 * Virtual tuples. vinfo->array layout: [iOB_TYPE] = &PyTuple_Type and
 * [iFIX_SIZE] = length (both constants), then the items from iTUPLE_OB_ITEM.
 * compute_tuple materialises a tuple when it escapes: if every item is a
 * constant the tuple is built now and becomes a constant, otherwise
 * PyTuple_New and item stores are emitted. Tuples are immutable, so they stay
 * virtual across calls. PsycoTuple_Load is how other code gets a compile-time
 * length and the item vinfos (it returns -1 if the length is unknown, and
 * refuses constant tuples longer than CT_TUPLE_LOAD_SIZE_LIMIT, but a
 * function's defaults: PsycoTuple_LoadDefaults).
 *
 * Compact tuples: a virtual tuple stored where it outlives the registers
 * (a compact list, a compact instance's slot, another compact tuple, a
 * loop head past the nesting limit) becomes a block of the compact heap,
 * held as a compact instance is (pobject.c:tuple_compact), its layout of
 * its length and the kind of each item. Its length, items, unpacking,
 * iteration, `in` and `==` are read from the block, behind the check that
 * C code hasn't made it real; C code gets a real copy, which is exact, as
 * a tuple can't change (compact.c:le_compact_real).
 */
#include "ptupleobject.h"
#include "piterobject.h"
#include "pboolobject.h"
#include "pfloatobject.h"
#include "plongobject.h"
#include "../initialize.h"

/***************************************************************/
/***   Virtual tuples                                        ***/

DEFINEVAR source_virtual_t psyco_computed_tuple;
DEFINEVAR source_virtual_t psyco_unpacked_so_far;
DEFINEVAR source_virtual_t psyco_unpacked_all;
/* a virtual tuple passed to a compiled callee: its items, then the address
   of the identity word of the frame that made it (PsycoTuple_Share) */
static source_virtual_t psyco_shared_tuple;
/* the flags of a C call that makes a tuple, and its result */
#define CF_TUPLE (CfCommonNewRefPyObject | CfNoPython | CfNoBlock)
#define CF_SHARE CF_TUPLE

/* PsycoTuple_New, compute_tuple and direct_compute_tuple: a virtual
   PyTuple_New */
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
/* CPython builds a tuple untracked unless an item's type is one the GC
   tracks (tupleobject.c:_PyTuple_FromArraySteal); PyTuple_New tracks it */
static void
cimpl_tuple_untrack_atoms(PyObject *o)
{
    Py_ssize_t i;
    for (i = 0; i < PyTuple_GET_SIZE(o); i++)
        if (PyType_IS_GC(Py_TYPE(PyTuple_GET_ITEM(o, i))))
            return;
    PyObject_GC_UnTrack(o);
}
#endif
/* PyTuple_New(n) and PyTuple_SET_ITEM for each item, on raw values */
static PyObject *
direct_compute_items(vinfo_t *v, char *data, int n)
{
    int i;
    PyObject *o = PyTuple_New(n);
    if (o == NULL)
        return NULL;
    for (i = 0; i < n; i++) {
        PyObject *item =
            direct_xobj_vinfo(v->array->items[iTUPLE_OB_ITEM + i], data);
        if (item == NULL) {
            Py_DECREF(o);
            return NULL;
        }
        PyTuple_SET_ITEM(o, i, item);
    }
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
    cimpl_tuple_untrack_atoms(o);
#endif
    return o;
}
static PyObject *
direct_compute_tuple(vinfo_t *v, char *data)
{
    return direct_compute_items(v, data, v->array->count - iTUPLE_OB_ITEM);
}

/* the identity word's object, building it from the items the first time;
   the word owns a reference until the frame that made it takes it */
static PyObject *
direct_compute_shared_tuple(vinfo_t *v, char *data)
{
    int n = v->array->count - iTUPLE_OB_ITEM - 1;
    PyObject **word = (PyObject **)direct_read_vinfo(
        v->array->items[iTUPLE_OB_ITEM + n], data);
    if (*word == NULL) {
        PyObject *o = direct_compute_items(v, data, n);
        if (o == NULL)
            return NULL;
        *word = o;
    }
    Py_INCREF(*word);
    return *word;
}

DEFINEFN PyObject *
PsycoTuple_FromArraySteal(PyObject **items, int n)
{
    int i;
    PyObject *o = PyTuple_New(n);
    if (o == NULL) {
        for (i = 0; i < n; i++) Py_DECREF(items[i]);
        return NULL;
    }
    for (i = 0; i < n; i++) PyTuple_SET_ITEM(o, i, items[i]);
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
    cimpl_tuple_untrack_atoms(o);
#endif
    return o;
}

/* forced: a constant if every item is one and CPython would share the
   object (rule allocator_pure), else PyTuple_New(n) at run time and the items
   stored */
static bool
compute_tuple(PsycoObject *po, vinfo_t *v)
{
    int i, n = v->array->count - iTUPLE_OB_ITEM;
    vinfo_t *newobj = NULL;
    extra_assert(n ==
                 CompileTime_Get(v->array->items[iFIX_SIZE]->source)->value);
    for (i = 0; i < n; i++)
        if (!is_compiletime(v->array->items[iTUPLE_OB_ITEM + i]->source))
            break;
    if (i == n) {
        PyObject *o = direct_compute_tuple(v, NULL);
        if (o == NULL)
            OUT_OF_MEMORY();
        newobj = psyco_shared_constant(o);
    }
    if (newobj == NULL) {
        newobj = psyco_generic_call(
            po, PyTuple_New, CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
            "l", (long)n);
        if (newobj == NULL)
            return false;
        for (i = 0; i < n; i++)
            if (!psyco_put_nth_field(po, newobj, FMUT(FPYREF(TUPLE_ob_item)),
                                     i, v->array->items[iTUPLE_OB_ITEM + i])) {
                vinfo_decref(newobj, po);
                return false;
            }
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
        if (n > 0 &&
            !psyco_generic_call(po, cimpl_tuple_untrack_atoms,
                                CfNoReturnValue | CfNoPython | CfNoBlock, "v",
                                newobj)) {
            vinfo_decref(newobj, po);
            return false;
        }
#endif
    }
    vinfo_move(po, v, newobj);
    return true;
}

/* the object of identity word 'word', which becomes 'built' if it is still
   empty; a new reference */
static PyObject *
cimpl_tuple_share(PyObject **word, PyObject *built)
{
    if (*word == NULL) {
        Py_INCREF(built);
        *word = built;
    }
    Py_INCREF(*word);
    return *word;
}

/* forced: built as a plain virtual tuple would be, then the identity
   word's object, which the first force of any frame sharing it chose */
static bool
compute_shared_tuple(PsycoObject *po, vinfo_t *v)
{
    int n = v->array->count - iTUPLE_OB_ITEM - 1;
    vinfo_t *vaddr = v->array->items[iTUPLE_OB_ITEM + n];
    vinfo_t *built, *result;
    vinfo_incref(vaddr);
    vinfo_array_shrink(po, v, iTUPLE_OB_ITEM + n);
    built = PsycoTuple_New(n, &PsycoTuple_GET_ITEM(v, 0));
    if (!compute_tuple(po, built)) {
        vinfo_decref(built, po);
        vinfo_decref(vaddr, po);
        return false;
    }
    result = psyco_generic_call(po, cimpl_tuple_share, CF_SHARE, "vv", vaddr,
                                built);
    vinfo_decref(built, po);
    vinfo_decref(vaddr, po);
    if (result == NULL)
        return false;
    vinfo_move(po, v, result);
    return true;
}

DEFINEFN
void
PsycoTuple_Share(vinfo_t *v, vinfo_t *vaddr)
{
    int n = v->array->count;
    v->array = array_grow1(v->array, n + 1);
    v->array->items[n] = vaddr;
    v->source = VirtualTime_New(&psyco_shared_tuple);
}

DEFINEFN
bool
PsycoTuple_IsShared(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_shared_tuple);
}

DEFINEFN
bool
PsycoTuple_IsPlain(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_tuple);
}

DEFINEFN
void
PsycoTuple_Unshare(PsycoObject *po, vinfo_t *v, vinfo_t *vword)
{
    vinfo_array_shrink(po, v, v->array->count - 1);
    if (vword == NULL)
        v->source = VirtualTime_New(&psyco_computed_tuple);
    else
        vinfo_move(po, v, vword);
}

/* a virtual tuple of count items, taking new references to source[0..count)
   (or filled by the caller when source is NULL) */
DEFINEFN
vinfo_t *
PsycoTuple_New(int count, vinfo_t **source)
{
    int i;
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_computed_tuple));
    v->array = array_new(iTUPLE_OB_ITEM + count);
    v->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)&PyTuple_Type));
    /* fixed: the items are the array's, so a snapshot of another length
       must never match by un-promoting it */
    v->array->items[iFIX_SIZE] =
        vinfo_new(CompileTime_NewSk(sk_new(count, SkFlagFixed)));
    if (source != NULL)
        for (i = 0; i < count; i++) {
            vinfo_incref(source[i]);
            v->array->items[iTUPLE_OB_ITEM + i] = source[i];
        }
    return v;
}

DEFINEFN
vinfo_t *
psyco_constant_form(PyObject *o, int nw)
{
    vinfo_t *v;
    int i, n;
    if (Py_TYPE(o) == &PyBool_Type)
        return PsycoBool_FROM_WORD(vinfo_new(CompileTime_New(o == Py_True)));
    if (Py_TYPE(o) == &PyLong_Type) {
        int overflow;
        long x = PyLong_AsLongAndOverflow(o, &overflow);
        if (overflow != 0)
            return NULL;
        return PsycoLong_FROM_WORD(vinfo_new(CompileTime_New(x)));
    }
    if (Py_TYPE(o) == &PyFloat_Type) {
        double d = PyFloat_AS_DOUBLE(o);
        long bits;
        if (isnan(d))
            return NULL;
        memcpy(&bits, &d, sizeof(bits));
        return PsycoFloat_FROM_DOUBLE(vinfo_new(CompileTime_New(bits)));
    }
    if (Py_TYPE(o) != &PyTuple_Type)
        return NULL;
    n = (int)PyTuple_GET_SIZE(o);
    nw -= psyco_computed_tuple.nested_weight[NWI_NORMAL];
    if (n == 0 || n > CT_TUPLE_LOAD_SIZE_LIMIT || nw <= 0)
        return NULL;
    v = PsycoTuple_New(n, NULL);
    for (i = 0; i < n; i++) {
        PyObject *item = PyTuple_GET_ITEM(o, i);
        vinfo_t *w = psyco_constant_form(item, nw);
        if (w == NULL) {
            Py_INCREF(item);
            w = vinfo_new(CompileTime_NewSk(sk_new((long)item, SkFlagPyObj)));
        }
        PsycoTuple_SET_ITEM(v, i, w);
    }
    return v;
}

DEFINEFN
vinfo_t *
PsycoTuple_StoredForm(vinfo_t *v)
{
    PyObject *o;
    vinfo_t *form = NULL;
    if (is_compiletime(v->source) &&
        (o = (PyObject *)CompileTime_Get(v->source)->value) != NULL &&
        Py_TYPE(o) == &PyTuple_Type)
        form = psyco_constant_form(o, NESTED_WEIGHT_END);
    if (form == NULL) {
        vinfo_incref(v);
        form = v;
    }
    return form;
}

static int
tuple_load(vinfo_t *tuple, int limit)
{
    int size;
    /* if the tuple is virtual, then all items in its
       vinfo_array_t are already filled */
    if (tuple->source == VirtualTime_New(&psyco_computed_tuple))
        size = tuple->array->count - iTUPLE_OB_ITEM;
    else if (tuple->source == VirtualTime_New(&psyco_shared_tuple))
        size = tuple->array->count - iTUPLE_OB_ITEM - 1;
    else if (is_compiletime(tuple->source)) {
        /* a constant tuple means constant tuple items */
        int i;
        PyObject *o = (PyObject *)(CompileTime_Get(tuple->source)->value);
        /* BUILD_*_UNPACK asks about any constant, such as a global
           list */
        if (!PyTuple_Check(o))
            return -1;
        size = PyTuple_GET_SIZE(o);
        if (tuple->array->count < iTUPLE_OB_ITEM + size) {
            if (size > limit)
                return -1;
            vinfo_array_grow(tuple, iTUPLE_OB_ITEM + size);
        }
        /* load the tuple into the vinfo_array_t */
        for (i = 0; i < size; i++) {
            if (PsycoTuple_GET_ITEM(tuple, i) == NULL) {
                PyObject *item = PyTuple_GET_ITEM(o, i);
                source_known_t *sk;
                Py_INCREF(item);
                sk = sk_new((long)item, SkFlagPyObj);
                PsycoTuple_GET_ITEM(tuple, i) =
                    vinfo_new(CompileTime_NewSk(sk));
            }
        }
    }
    else
        return -1;
    return size;
}

DEFINEFN
int
PsycoTuple_Load(vinfo_t *tuple)
{
    return tuple_load(tuple, CT_TUPLE_LOAD_SIZE_LIMIT);
}

DEFINEFN
int
PsycoTuple_LoadDefaults(vinfo_t *tuple)
{
    return tuple_load(tuple, INT_MAX);
}

DEFINEFN
vinfo_t *
PsycoTuple_LengthPromoted(PsycoObject *po, vinfo_t *tuple)
{
    vinfo_t *vsize, *items[CT_TUPLE_LOAD_SIZE_LIMIT];
    long size;
    int i;
    vsize = psyco_get_const(po, tuple, FIX_size);
    if (vsize == NULL)
        return NULL;
    size = psyco_atcompiletime(po, vsize);
    if (size < 0)
        return NULL;
    if (size > CT_TUPLE_LOAD_SIZE_LIMIT) {
        vinfo_incref(tuple);
        return tuple;
    }
    for (i = 0; i < size; i++) {
        items[i] = psyco_get_nth_const(po, tuple, TUPLE_ob_item, i);
        if (items[i] == NULL)
            return NULL;
    }
    return PsycoTuple_New((int)size, items);
}

/*** Compact tuples ***/

/* While an operation reads a compact tuple's items, they are kept in its
   own array, so that they are in the frame's state: a promotion of one,
   of its type say, restarts the instruction with them, known. */
#define iCTUPLE_VIEW (iCOMPACT_LENDER + 1)

DEFINEFN
int
PsycoTuple_CompactItems(PsycoObject *po, vinfo_t *v, vinfo_t **view)
{
    le_layout_t *l;
    int i, r;
    vinfo_t *t;
    if (!PsycoInstance_IsCompact(v))
        return 0;
    t = vinfo_getitem(v, iCTUPLE_VIEW);
    if (t != NULL) {
        /* read on this path already, before a promotion */
        vinfo_incref(t);
        *view = t;
        return 1;
    }
    r = PsycoCompact_Check(po, v, &l);
    if (r <= 0)
        return r;
    t = PsycoTuple_New((int)l->nslots, NULL);
    for (i = 0; i < l->nslots; i++) {
        vinfo_t *item = PsycoBlock_GetSlot(po, v, l, i);
        if (item == NULL) {
            vinfo_decref(t, po);
            return -1;
        }
        PsycoTuple_SET_ITEM(t, i, item);
    }
    vinfo_incref(t);
    vinfo_setitem(po, v, iCTUPLE_VIEW, t);
    *view = t;
    return 1;
}

DEFINEFN
void
PsycoTuple_CompactDone(PsycoObject *po, vinfo_t *v)
{
    if (PsycoInstance_IsCompact(v) && vinfo_getitem(v, iCTUPLE_VIEW) != NULL)
        vinfo_setitem(po, v, iCTUPLE_VIEW, NULL);
}

/* whether t's items can be had at compile time, without making it real */
static bool
items_known(vinfo_t *t)
{
    return PsycoInstance_IsCompact(t) || PsycoTuple_Load(t) >= 0;
}

/* t's items, in a virtual tuple or t itself, a new reference: 1, 0 where
   t is real, or -1 on an error */
static int
items_of(PsycoObject *po, vinfo_t *t, vinfo_t **items)
{
    int r = PsycoTuple_CompactItems(po, t, items);
    if (r != 0)
        return r;
    if (PsycoTuple_Load(t) < 0)
        return 0;
    vinfo_incref(t);
    *items = t;
    return 1;
}

/* tuplerichcompare's == or != (op) of tuples of known items a and b: the
   items compared in turn, each by identity first, until one differs */
static bool
need_item_types(PsycoObject *po, vinfo_t *a, int n);

static vinfo_t *
items_equal(PsycoObject *po, vinfo_t *a, vinfo_t *b, int op)
{
    int n = PsycoTuple_Load(a), m = PsycoTuple_Load(b), i;
    /* promoted before any comparison runs code, as a promotion restarts
       the instruction */
    if (!need_item_types(po, a, n < m ? n : m) ||
        !need_item_types(po, b, n < m ? n : m))
        return NULL;
    for (i = 0; i < n && i < m; i++) {
        condition_code_t cc;
        vinfo_t *k = PsycoObject_RichCompareBool(
            po, PsycoTuple_GET_ITEM(a, i), PsycoTuple_GET_ITEM(b, i), Py_EQ);
        if (k == NULL)
            return NULL;
        cc = integer_non_null(po, k);
        vinfo_decref(k, po);
        if (cc == CC_ERROR)
            return NULL;
        if (!runtime_condition_t(po, cc))
            return op == Py_EQ ? psyco_vi_Py_False() : psyco_vi_Py_True();
    }
    return (n == m) == (op == Py_EQ) ? psyco_vi_Py_True()
                                     : psyco_vi_Py_False();
}

/* the slots of tupleobject.c: sq_length, sq_item, sq_contains, sq_concat,
   sq_repeat, tp_richcompare */

static vinfo_t *
made_tuple(PsycoObject *po, vinfo_t *t)
{
    if (t != NULL)
        Psyco_AssertType(po, t, &PyTuple_Type);
    return t;
}

#if LE_HAS_TUPLE_GET_EMPTY
static vinfo_t *
tuple_get_empty(PsycoObject *po)
{
    /* tupleobject.c's empty tuple, which PyTuple_New(0) gives */
    return vinfo_new(
        CompileTime_NewSk(sk_new((long)PyTuple_New(0), SkFlagPyObj)));
}
#endif

static vinfo_t *
tupleconcat(PsycoObject *po, vinfo_t *a, vinfo_t *bb)
{
    binaryfunc concat = PyTuple_Type.tp_as_sequence->sq_concat;
    PyTypeObject *tp_a, *tp_bb;
    int alen, blen;

    alen = PsycoTuple_Load(a);
    if (alen < 0 || alen > 16) {
        return made_tuple(
            po, psyco_generic_call(po, concat, CF_TUPLE, "vv", a, bb));
    }
    tp_bb = Psyco_NeedType(po, bb);
    if (tp_bb == NULL) {
        return NULL;
    }
    if (alen == 0 && tp_bb == &PyTuple_Type) {
        vinfo_incref(bb);
        return bb;
    }
    if ((tp_bb->tp_flags & Py_TPFLAGS_TUPLE_SUBCLASS) == 0) {
        PycException_SetTypeFormat(po, PyExc_TypeError, LE_MSG_TUPLE_CONCAT,
                                   NULL, tp_bb, NULL);
        return NULL;
    }
    blen = PsycoTuple_Load(bb);
    if (blen < 0 || blen > 16) {
        return made_tuple(
            po, psyco_generic_call(po, concat, CF_TUPLE, "vv", a, bb));
    }
    if (blen == 0) {
        tp_a = Psyco_NeedType(po, a);
        if (tp_a == NULL) {
            return NULL;
        }
        if (tp_a == &PyTuple_Type) {
            vinfo_incref(a);
            return a;
        }
    }
#if LE_HAS_TUPLE_GET_EMPTY
    if (alen + blen == 0) {
        return made_tuple(po, tuple_get_empty(po));
    }
#endif
    return made_tuple(po,
                      psyco_generic_call(po, concat, CF_TUPLE, "vv", a, bb));
}

/* the types of the items of a, a tuple of n known items */
static bool
need_item_types(PsycoObject *po, vinfo_t *a, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        if (Psyco_NeedType(po, PsycoTuple_GET_ITEM(a, i)) == NULL) {
            return false;
        }
    }
    return true;
}

static vinfo_t *
tuplecontains(PsycoObject *po, vinfo_t *a, vinfo_t *el)
{
    vinfo_t *cmp, *k;
    condition_code_t cc;
    int i, n;

    if (PsycoInstance_IsCompact(a)) {
        vinfo_t *items;
        int known = PsycoTuple_CompactItems(po, a, &items);
        if (known < 0)
            return NULL;
        if (known > 0) {
            cmp = tuplecontains(po, items, el);
            vinfo_decref(items, po);
            if (cmp != NULL)
                PsycoTuple_CompactDone(po, a);
            return cmp;
        }
    }
    n = PsycoTuple_Load(a);
    if (n < 0 || n > 16) {
        return psyco_generic_call(po, PyTuple_Type.tp_as_sequence->sq_contains,
                                  CfCommonIntBoolOrError, "vv", a, el);
    }
#if LE_HAS_CONTAINS_ITEM_FIRST
    if (!need_item_types(po, a, n) || Psyco_NeedType(po, el) == NULL) {
        return NULL;
    }
#else
    if (Psyco_NeedType(po, el) == NULL || !need_item_types(po, a, n)) {
        return NULL;
    }
#endif
    cmp = vinfo_new(CompileTime_New(0));
    for (i = 0;; i++) {
        cc = integer_non_null(po, cmp);
        if (cc == CC_ERROR) {
            vinfo_decref(cmp, po);
            return NULL;
        }
        if (!(runtime_condition_t(po, INVERT_CC(cc)) && i < n))
            break;
#if LE_HAS_CONTAINS_ITEM_FIRST
        k = PsycoObject_RichCompareBool(po, PsycoTuple_GET_ITEM(a, i), el,
                                        Py_EQ);
#else
        k = PsycoObject_RichCompareBool(po, el, PsycoTuple_GET_ITEM(a, i),
                                        Py_EQ);
#endif
        vinfo_decref(cmp, po);
        cmp = k;
        if (cmp == NULL) {
            return NULL;
        }
    }
    return cmp;
}

/* whether virtual tuple a holds a virtual or compact instance */
static bool
holds_instance(vinfo_t *a)
{
    int i, n = a->array->count - iTUPLE_OB_ITEM;
    for (i = 0; i < n; i++) {
        vinfo_t *v = PsycoTuple_GET_ITEM(a, i);
        if (v != NULL &&
            (PsycoInstance_IsVirtual(v) || PsycoInstance_IsCompact(v)))
            return true;
    }
    return false;
}

static vinfo_t *
tupleitem(PsycoObject *po, vinfo_t *a, vinfo_t *i)
{
    condition_code_t cc;
    vinfo_t *size;
    /* an item at an index known only at run time: of the tuple made
       compact, not real, where that keeps instances it holds compact */
    if (PsycoTuple_IsPlain(a) && !is_compiletime(i->source) &&
        holds_instance(a) && !PsycoCompact_Settle(po, a))
        return NULL;
    if (PsycoInstance_IsCompact(a)) {
        vinfo_t *item = psyco_item(po, a, i, LE_MSG_TUPLE_INDEX_RANGE);
        if (item != PSYCO_ITEM_REAL)
            return item;
    }
    size = psyco_get_field(po, a, FIX_size);
    if (size == NULL) {
        return NULL;
    }
    cc = integer_cmp(po, i, size, Py_GE | COMPARE_UNSIGNED);
    vinfo_decref(size, po);
    if (cc == CC_ERROR) {
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        PycException_SetString(po, PyExc_IndexError, LE_MSG_TUPLE_INDEX_RANGE);
        return NULL;
    }
    return psyco_get_field_array(po, a, FPYREF(TUPLE_ob_item), i);
}

/* tuple_iter: a virtual tuple_iterator (piterobject.c) */
static vinfo_t *
ptuple_iter(PsycoObject *po, vinfo_t *a)
{
    vinfo_incref(a);
    return PsycoTupleIter_NEW(po, a);
}

static vinfo_t *
tuplelength(PsycoObject *po, vinfo_t *a)
{
    /* a compact tuple's length is its layout's, made real or not */
    if (PsycoInstance_IsCompact(a)) {
        le_layout_t *l;
        int known = PsycoCompact_Layout(po, a, &l);
        if (known < 0)
            return NULL;
        if (known > 0)
            return vinfo_new(CompileTime_New(l->nslots));
    }
    return psyco_get_field(po, a, FIX_size);
}

static vinfo_t *
tuplerepeat(PsycoObject *po, vinfo_t *a, vinfo_t *n)
{
    ssizeargfunc repeat = PyTuple_Type.tp_as_sequence->sq_repeat;
    PyTypeObject *tp_a;
    Py_ssize_t n_k;
    int len;

    if (!is_compiletime(n->source)) {
        return made_tuple(
            po, psyco_generic_call(po, repeat, CF_TUPLE, "vv", a, n));
    }
    n_k = (Py_ssize_t)CompileTime_Get(n->source)->value;
    len = PsycoTuple_Load(a);
    if (len < 0 || len > 16) {
        return made_tuple(
            po, psyco_generic_call(po, repeat, CF_TUPLE, "vl", a, (long)n_k));
    }
    if (len == 0 || n_k == 1) {
        tp_a = Psyco_NeedType(po, a);
        if (tp_a == NULL) {
            return NULL;
        }
        if (tp_a == &PyTuple_Type) {
            vinfo_incref(a);
            return a;
        }
    }
    if (len == 0 || n_k <= 0) {
#if LE_HAS_TUPLE_GET_EMPTY
        return made_tuple(po, tuple_get_empty(po));
#else
        return made_tuple(
            po, psyco_generic_call(po, repeat, CF_TUPLE, "vl", a, (long)n_k));
#endif
    }
    if (n_k > PY_SSIZE_T_MAX / len) {
        return made_tuple(
            po, psyco_generic_call(po, PyErr_NoMemory, CF_TUPLE, ""));
    }
    return made_tuple(
        po, psyco_generic_call(po, repeat, CF_TUPLE, "vl", a, (long)n_k));
}

static vinfo_t *
tuplerichcompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    PyTypeObject *tp_v, *tp_w;

    tp_v = Psyco_NeedType(po, v);
    if (tp_v == NULL) {
        return NULL;
    }
    if ((tp_v->tp_flags & Py_TPFLAGS_TUPLE_SUBCLASS) == 0) {
        return psyco_vi_NotImplemented();
    }
    tp_w = Psyco_NeedType(po, w);
    if (tp_w == NULL) {
        return NULL;
    }
    if ((tp_w->tp_flags & Py_TPFLAGS_TUPLE_SUBCLASS) == 0) {
        return psyco_vi_NotImplemented();
    }
    if ((op == Py_EQ || op == Py_NE) &&
        (PsycoInstance_IsCompact(v) || PsycoInstance_IsCompact(w)) &&
        items_known(v) && items_known(w)) {
        vinfo_t *a, *b, *r = NULL;
        int known = items_of(po, v, &a);
        if (known < 0)
            return NULL;
        if (known > 0) {
            known = items_of(po, w, &b);
            if (known > 0) {
                r = items_equal(po, a, b, op);
                vinfo_decref(b, po);
            }
            vinfo_decref(a, po);
            if (r != NULL) {
                PsycoTuple_CompactDone(po, v);
                PsycoTuple_CompactDone(po, w);
            }
            if (known != 0)
                return r;
        }
    }
    return psyco_generic_call(po, PyTuple_Type.tp_richcompare,
                              CfCommonCheckNotImplemented, "vvl", v, w,
                              (long)op);
}

/* tuple_hash, for a tuple whose items are known: CPython's algorithm over
   the items' hashes, compiled, so that the tuple is never built. Which
   algorithm CPython has is found at start-up (tuple_hash_kind). */
enum { TUPLE_HASH_UNKNOWN, TUPLE_HASH_XXHASH, TUPLE_HASH_MULTIPLIER };
static int tuple_hash_kind;

#define XXPRIME_1 ((uint64_t)11400714785074694791ULL)
#define XXPRIME_2 ((uint64_t)14029467366897019727ULL)
#define XXPRIME_5 ((uint64_t)2870177450012600261ULL)

static uint64_t
xxhash_step(uint64_t acc, uint64_t lane)
{
    acc += lane * XXPRIME_2;
    acc = (acc << 31) | (acc >> 33);
    return acc * XXPRIME_1;
}

static uint64_t
xxhash_end(uint64_t acc, long n)
{
    acc += (uint64_t)n ^ (XXPRIME_5 ^ 3527539UL);
    return acc == (uint64_t)-1 ? 1546275796 : acc;
}

/* the hash of (1, 2) by each algorithm, to recognise CPython's */
static int
tuple_hash_detect(void)
{
    uint64_t x, mult = 1000003;
    Py_hash_t h;
    PyObject *t = Py_BuildValue("(ii)", 1, 2);
    if (t == NULL)
        return TUPLE_HASH_UNKNOWN;
    h = PyObject_Hash(t);
    Py_DECREF(t);
    if (h ==
        (Py_hash_t)xxhash_end(xxhash_step(xxhash_step(XXPRIME_5, 1), 2), 2))
        return TUPLE_HASH_XXHASH;
    x = (0x345678 ^ 1) * mult;
    mult += 82520 + 2;
    x = (x ^ 2) * mult;
    x += 97531;
    if (h == (Py_hash_t)x)
        return TUPLE_HASH_MULTIPLIER;
    PyErr_Clear();
    return TUPLE_HASH_UNKNOWN;
}

static vinfo_t *
word(long value)
{
    return vinfo_new(CompileTime_New(value));
}

/* 'acc op value', consuming 'acc' */
static vinfo_t *
hash_op(PsycoObject *po, vinfo_t *acc, long value,
        vinfo_t *(*op)(PsycoObject *, vinfo_t *, vinfo_t *))
{
    vinfo_t *v = word(value), *r = op(po, acc, v);
    vinfo_decref(v, po);
    vinfo_decref(acc, po);
    return r;
}

static vinfo_t *
op_mul(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    return integer_mul(po, a, b, false);
}

static vinfo_t *
op_add(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    return integer_add(po, a, b, false);
}

/* the rotation left by 31 of xxHash, consuming 'acc' */
static vinfo_t *
rotate31(PsycoObject *po, vinfo_t *acc)
{
    vinfo_t *left, *right, *r = NULL;
    vinfo_incref(acc);
    left = hash_op(po, acc, 31, integer_lshift);
    if (left == NULL) {
        vinfo_decref(acc, po);
        return NULL;
    }
    right = integer_urshift_i(po, acc, 33);
    vinfo_decref(acc, po);
    if (right != NULL) {
        r = integer_or(po, left, right);
        vinfo_decref(right, po);
    }
    vinfo_decref(left, po);
    return r;
}

static vinfo_t *
items_hash(PsycoObject *po, vinfo_t *items)
{
    int n = PsycoTuple_Load(items), i;
    uint64_t mult = 1000003;
    vinfo_t *acc, *lane, *v;
    condition_code_t cc;
    bool xx = tuple_hash_kind == TUPLE_HASH_XXHASH;
    acc = word(xx ? (long)XXPRIME_5 : 0x345678);
    for (i = 0; i < n; i++) {
        lane = PsycoObject_Hash(po, PsycoTuple_GET_ITEM(items, i));
        if (lane == NULL) {
            vinfo_decref(acc, po);
            return NULL;
        }
        if (xx) {
            v = hash_op(po, lane, (long)XXPRIME_2, op_mul);
            if (v == NULL) {
                vinfo_decref(acc, po);
                return NULL;
            }
            lane = op_add(po, acc, v);
            vinfo_decref(v, po);
            vinfo_decref(acc, po);
            acc = lane == NULL ? NULL : rotate31(po, lane);
            if (acc != NULL)
                acc = hash_op(po, acc, (long)XXPRIME_1, op_mul);
        }
        else {
            v = integer_xor(po, acc, lane);
            vinfo_decref(lane, po);
            vinfo_decref(acc, po);
            acc = v == NULL ? NULL : hash_op(po, v, (long)mult, op_mul);
            mult += 82520 + 2 * (uint64_t)(n - 1 - i);
        }
        if (acc == NULL)
            return NULL;
    }
    acc = hash_op(po, acc,
                  xx ? (long)((uint64_t)n ^ (XXPRIME_5 ^ 3527539UL)) : 97531,
                  op_add);
    if (acc == NULL)
        return NULL;
    cc = integer_cmp_i(po, acc, -1, Py_EQ);
    if (cc == CC_ERROR) {
        vinfo_decref(acc, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(acc, po);
        acc = word(xx ? 1546275796 : -2);
    }
    return acc;
}

DEFINEFN bool
PsycoTuple_HashTypesKnown(PsycoObject *po, vinfo_t *t)
{
    vinfo_t *items;
    int known =
        tuple_hash_kind == TUPLE_HASH_UNKNOWN ? 0 : items_of(po, t, &items);
    int n, i;
    bool ok = true;
    if (known <= 0)
        return known == 0;
    n = PsycoTuple_Load(items);
    for (i = 0; ok && i < n; i++) {
        vinfo_t *item = PsycoTuple_GET_ITEM(items, i);
        PyTypeObject *tp = Psyco_NeedType(po, item);
        ok = tp != NULL &&
             (tp != &PyTuple_Type || PsycoTuple_HashTypesKnown(po, item));
    }
    vinfo_decref(items, po);
    return ok;
}

static vinfo_t *
ptuple_hash(PsycoObject *po, vinfo_t *t)
{
    vinfo_t *items, *r;
    int known =
        tuple_hash_kind == TUPLE_HASH_UNKNOWN ? 0 : items_of(po, t, &items);
    if (known < 0)
        return NULL;
    if (known == 0)
        return psyco_generic_call(po, PyTuple_Type.tp_hash,
                                  CfReturnTypeLong | CfPyErrIfMinus1, "v", t);
    r = items_hash(po, items);
    vinfo_decref(items, po);
    if (r != NULL)
        PsycoTuple_CompactDone(po, t);
    return r;
}

INITIALIZATIONFN
void
psy_tupleobject_init(void)
{
    PyMappingMethods *mm;
    Psyco_DefineMeta(PyTuple_Type.tp_as_sequence->sq_concat, tupleconcat);
    Psyco_DefineMeta(PyTuple_Type.tp_as_sequence->sq_contains, tuplecontains);
    Psyco_DefineMeta(PyTuple_Type.tp_as_sequence->sq_item, tupleitem);
    Psyco_DefineMeta(PyTuple_Type.tp_as_sequence->sq_length, tuplelength);
    Psyco_DefineMeta(PyTuple_Type.tp_iter, ptuple_iter);
    Psyco_DefineMeta(PyTuple_Type.tp_as_sequence->sq_repeat, tuplerepeat);
    Psyco_DefineMeta(PyTuple_Type.tp_richcompare, tuplerichcompare);
    tuple_hash_kind = tuple_hash_detect();
    Psyco_DefineMeta(PyTuple_Type.tp_hash, ptuple_hash);

    mm = PyTuple_Type.tp_as_mapping;
    if (mm) { /* Python >= 2.3 */
        Psyco_DefineMeta(mm->mp_subscript, psyco_generic_subscript);
    }

    /* the force and direct functions, with their weights */
    INIT_SVIRTUAL(psyco_computed_tuple, compute_tuple, direct_compute_tuple,
                  (-1 << iTUPLE_OB_ITEM), NW_TUPLES_NORMAL, NW_TUPLES_FUNCALL);
    psyco_unpacked_so_far = psyco_computed_tuple;
    psyco_unpacked_all = psyco_computed_tuple;
    INIT_SVIRTUAL(psyco_shared_tuple, compute_shared_tuple,
                  direct_compute_shared_tuple, (-1 << iTUPLE_OB_ITEM),
                  NW_TUPLES_NORMAL, NW_TUPLES_FUNCALL);
}
