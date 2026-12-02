/*
 * Compact sets (compact.h:le_compact_set_t). A set compiled code makes
 * goes compact as it is made, and stays so while it holds only ints: each
 * an int that fits a C long, or the id() of a virtual or compact instance,
 * which the set then keeps compact, with the address its id() gave. Its
 * table is CPython's, so `len`, `in`, `add` and iteration are done on the
 * block, and its order is the real set's. Anything else (another kind of
 * key, a method this file doesn't do, C code) makes it real first, as
 * any compact instance, at which point it is exactly the set CPython would
 * have. It is held as a compact instance, of type set or frozenset.
 */
#include "psetobject.h"
#include "plongobject.h"
#include "../compact.h"
#include "../Python/pycompiler.h"
#include "../initialize.h"

#define CSET_word FMUT(DEF_ARRAY(long, 0))
#define CSET_USED offsetof(le_compact_set_t, used)
#define CSET_MASK offsetof(le_compact_set_t, mask)
#define CSET_TABLE offsetof(le_compact_set_t, table)
#define CSET_OWNERS offsetof(le_compact_set_t, owners)

static vinfo_t *
cset_field(PsycoObject *po, vinfo_t *set, long offset)
{
    return psyco_get_field_offset(po, set->array->items[iCOMPACT_BLOCK],
                                  CSET_word, offset);
}

DEFINEFN
vinfo_t *
PsycoSet_New(PsycoObject *po)
{
    le_layout_t *layout = le_set_layouts[0];
    vinfo_t *v, *block;
    if (layout == NULL)
        return psyco_generic_call(po, PySet_New, CfCommonNewRefPyObject, "l",
                                  0L);
    v = vinfo_new(VirtualTime_New(&psyco_compact_instance));
    v->array = array_new(iCOMPACT_LENDER + 1);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PySet_Type));
    block = psyco_generic_call(
        po, le_set_new,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "l",
        (long)layout);
    if (block == NULL) {
        vinfo_decref(v, po);
        return NULL;
    }
    PsycoCompact_Become(po, v, block, layout);
    return v;
}

/* le_long_hash of raw int w: the value itself below the hash modulus,
   but -1, which is -2; C past it */
static vinfo_t *
long_hash(PsycoObject *po, vinfo_t *w)
{
    const long below = (long)_PyHASH_MODULUS - 1;
    vinfo_t *shifted;
    condition_code_t cc;
    if (is_compiletime(w->source))
        return vinfo_new(
            CompileTime_New(le_long_hash(CompileTime_Get(w->source)->value)));
    /* -below < w < below */
    shifted = integer_add_i(po, w, below - 1, false);
    if (shifted == NULL)
        return NULL;
    cc = integer_cmp_i(po, shifted, 2 * (below - 1), Py_LE | COMPARE_UNSIGNED);
    vinfo_decref(shifted, po);
    if (cc == CC_ERROR)
        return NULL;
    if (!runtime_condition_t(po, cc))
        return psyco_generic_call(po, le_long_hash,
                                  CfPure | CfReturnTypeLong | CfNoPython, "v",
                                  w);
    cc = integer_cmp_i(po, w, -1, Py_EQ);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc))
        return vinfo_new(CompileTime_New(-2));
    vinfo_incref(w);
    return w;
}

/* What a compact set keeps for v: 1, its key's word in *pkey, its hash in
   *phash and its owner's word (a block, tagged) in *powner, or NULL where
   it has none (or isn't asked for: 'owned' false), each a new reference;
   0 where v is not an int the set can keep so; -1 on an error. An id
   int's owner is made compact here, before the set is checked: that runs
   no code, but making a set real may. */
static int
set_key(PsycoObject *po, vinfo_t *v, bool owned, vinfo_t **pkey,
        vinfo_t **phash, vinfo_t **powner)
{
    vinfo_t *w;
    int kind;
    *powner = NULL;
    if (PsycoLong_IsId(v) &&
        is_virtualtime(v->array->items[iID_OWNER]->source)) {
        vinfo_t *owner = v->array->items[iID_OWNER];
        if (owned) {
            vinfo_t *ow = PsycoCompact_Word(po, owner);
            if (ow == NULL)
                return -1;
            if (PsycoInstance_IsCompact(owner))
                *powner = ow;
            else
                vinfo_decref(ow, po);
        }
        /* an address, below the hash modulus: its own hash */
        w = v->array->items[iLONG_VALUE];
        vinfo_incref(w);
        vinfo_incref(w);
        *pkey = w;
        *phash = w;
        return 1;
    }
    /* as compact lists take ints: of a type known already */
    if (Psyco_KnownType(v) != &PyLong_Type || PsycoLong_IsId(v))
        return 0;
    kind = PsycoCompact_RawKind(po, v, &w);
    if (kind < 0)
        return -1;
    if (kind != LE_SLOT_INT)
        return 0;
    *pkey = w;
    *phash = long_hash(po, w);
    if (*phash == NULL) {
        vinfo_decref(w, po);
        return -1;
    }
    return 1;
}

static void
key_drop(PsycoObject *po, vinfo_t *key, vinfo_t *hash, vinfo_t *owner)
{
    vinfo_decref(key, po);
    vinfo_decref(hash, po);
    vinfo_xdecref(owner, po);
}

/* word 'k' of entry i of table 'table': 0 its hash, 1 its key */
static vinfo_t *
entry_word(PsycoObject *po, vinfo_t *table, vinfo_t *i, int k)
{
    vinfo_t *at = integer_add(po, i, i, false), *w;
    if (at == NULL)
        return NULL;
    if (k != 0) {
        vinfo_t *next = integer_add_i(po, at, k, false);
        vinfo_decref(at, po);
        if (next == NULL)
            return NULL;
        at = next;
    }
    w = psyco_get_field_array(po, table, CSET_word, at);
    vinfo_decref(at, po);
    return w;
}

/* entry i of table 'table' set to hash and key */
static bool
entry_store(PsycoObject *po, vinfo_t *table, vinfo_t *i, vinfo_t *hash,
            vinfo_t *key)
{
    vinfo_t *at = integer_add(po, i, i, false), *next;
    bool ok;
    if (at == NULL)
        return false;
    ok = psyco_put_field_array(po, table, CSET_word, at, hash);
    next = ok ? integer_add_i(po, at, 1, false) : NULL;
    ok = next != NULL && psyco_put_field_array(po, table, CSET_word, next, key);
    vinfo_xdecref(next, po);
    vinfo_decref(at, po);
    return ok;
}

/* set_add on checked compact set 'set', with no owner: where the first
   entry the hash finds is empty, stored there inline, and the table grown
   in C once it is full by set_add's rule; anything else in C */
static bool
cset_add(PsycoObject *po, vinfo_t *set, vinfo_t *key, vinfo_t *hash)
{
    vinfo_t *block = set->array->items[iCOMPACT_BLOCK];
    vinfo_t *mask, *table = NULL, *i, *w, *used = NULL, *more = NULL;
    vinfo_t *five = NULL, *three = NULL, *limit = NULL, *r;
    condition_code_t cc;
    bool ok = false;
    mask = cset_field(po, set, CSET_MASK);
    if (mask == NULL)
        return false;
    i = integer_and(po, hash, mask);
    if (i == NULL)
        goto done;
    table = cset_field(po, set, CSET_TABLE);
    w = table == NULL ? NULL : entry_word(po, table, i, 0);
    cc = w == NULL ? CC_ERROR : integer_cmp_i(po, w, -1, Py_EQ);
    vinfo_xdecref(w, po);
    if (cc == CC_ERROR)
        goto done;
    if (!runtime_condition_t(po, cc)) {
        r = psyco_generic_call(po, le_set_add,
                               CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                               "vvvl", block, key, hash, 0L);
        ok = r != NULL;
        goto done;
    }
    if (!entry_store(po, table, i, hash, key))
        goto done;
    used = cset_field(po, set, CSET_USED);
    more = used == NULL ? NULL : integer_add_i(po, used, 1, false);
    if (more == NULL ||
        !psyco_put_field_offset(po, block, CSET_word, CSET_USED, more))
        goto done;
    /* grown where used * 5 >= mask * 3 */
    five = vinfo_new(CompileTime_New(5));
    three = vinfo_new(CompileTime_New(3));
    r = integer_mul(po, more, five, false);
    limit = integer_mul(po, mask, three, false);
    cc = r == NULL || limit == NULL
             ? CC_ERROR
             : integer_cmp(po, r, limit, Py_GE | COMPARE_UNSIGNED);
    vinfo_xdecref(r, po);
    if (cc == CC_ERROR)
        goto done;
    if (runtime_condition_f(po, cc)) {
        r = psyco_generic_call(po, le_set_grow,
                               CfCommonIntZeroOk | CfNoPython | CfNoBlock, "v",
                               block);
        ok = r != NULL;
    }
    else
        ok = true;
done:
    vinfo_xdecref(limit, po);
    vinfo_xdecref(three, po);
    vinfo_xdecref(five, po);
    vinfo_xdecref(more, po);
    vinfo_xdecref(used, po);
    vinfo_xdecref(table, po);
    vinfo_xdecref(i, po);
    vinfo_decref(mask, po);
    return ok;
}

static PyCFunction cfunc_set_add;

DEFINEFN
bool
PsycoSet_Add(PsycoObject *po, vinfo_t *set, vinfo_t *v)
{
    vinfo_t *key, *hash, *owner, *r;
    int k;
    if (PsycoInstance_IsCompact(set)) {
        k = set_key(po, v, true, &key, &hash, &owner);
        if (k < 0)
            return false;
        if (k > 0) {
            switch (PsycoCompact_Check(po, set, NULL)) {
                case 1:
                    if (owner == NULL) {
                        bool ok = cset_add(po, set, key, hash);
                        key_drop(po, key, hash, owner);
                        return ok;
                    }
                    r = psyco_generic_call(
                        po, le_set_add,
                        CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                        owner != NULL ? "vvvv" : "vvvl",
                        set->array->items[iCOMPACT_BLOCK], key, hash,
                        owner != NULL ? (long)owner : 0L);
                    key_drop(po, key, hash, owner);
                    return r != NULL;
                case -1:
                    key_drop(po, key, hash, owner);
                    return false;
            }
            key_drop(po, key, hash, owner);
        }
    }
    return psyco_generic_call(po, PySet_Add, CfCommonIntZeroOk, "vv", set,
                              v) != NULL;
}

/* s.add(x) */
static vinfo_t *
pset_add(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    if (PsycoInstance_IsCompact(self))
        return PsycoSet_Add(po, self, x) ? psyco_vi_None() : NULL;
    return psyco_generic_call(po, cfunc_set_add, CfCommonNewRefPyObject, "vv",
                              self, x);
}

/* setobject.c's sq_length */
static vinfo_t *
pset_len(PsycoObject *po, vinfo_t *a)
{
    if (PsycoInstance_IsCompact(a)) {
        switch (PsycoCompact_Check(po, a, NULL)) {
            case 1: {
                vinfo_t *used = cset_field(po, a, CSET_USED);
                if (used != NULL)
                    assert_nonneg(used);
                return used;
            }
            case -1:
                return NULL;
        }
    }
    return psyco_get_field_offset(po, a, FMUT(DEF_ARRAY(Py_ssize_t, 0)),
                                  offsetof(PySetObject, used));
}

/* whether checked compact set 'set' holds key: the first entry its hash
   finds looked at inline, empty or the key; past it, set_lookkey's probes
   in C. A new reference. */
static vinfo_t *
cset_lookup(PsycoObject *po, vinfo_t *set, vinfo_t *key, vinfo_t *hash)
{
    vinfo_t *mask, *table, *i, *w, *r = NULL;
    condition_code_t cc;
    mask = cset_field(po, set, CSET_MASK);
    if (mask == NULL)
        return NULL;
    i = integer_and(po, hash, mask);
    vinfo_decref(mask, po);
    if (i == NULL)
        return NULL;
    table = cset_field(po, set, CSET_TABLE);
    w = table == NULL ? NULL : entry_word(po, table, i, 0);
    cc = w == NULL ? CC_ERROR : integer_cmp_i(po, w, -1, Py_EQ);
    vinfo_xdecref(w, po);
    if (cc == CC_ERROR)
        goto done;
    if (runtime_condition_f(po, cc)) {
        r = psyco_vi_Zero();
        goto done;
    }
    w = entry_word(po, table, i, 1);
    cc = w == NULL ? CC_ERROR : integer_cmp(po, w, key, Py_EQ);
    vinfo_xdecref(w, po);
    if (cc == CC_ERROR)
        goto done;
    if (runtime_condition_t(po, cc))
        r = psyco_vi_One();
    else
        r = psyco_generic_call(po, le_set_lookup,
                               CfReturnTypeInt | CfNoPython | CfNoBlock, "vvv",
                               set->array->items[iCOMPACT_BLOCK], key, hash);
done:
    vinfo_xdecref(table, po);
    vinfo_decref(i, po);
    return r;
}

/* setobject.c's sq_contains */
static vinfo_t *
pset_contains(PsycoObject *po, vinfo_t *a, vinfo_t *el)
{
    if (PsycoInstance_IsCompact(a)) {
        vinfo_t *key, *hash, *owner, *r;
        int k = set_key(po, el, false, &key, &hash, &owner);
        if (k < 0)
            return NULL;
        if (k > 0) {
            switch (PsycoCompact_Check(po, a, NULL)) {
                case 1:
                    r = cset_lookup(po, a, key, hash);
                    key_drop(po, key, hash, owner);
                    return r;
                case -1:
                    key_drop(po, key, hash, owner);
                    return NULL;
            }
            key_drop(po, key, hash, owner);
        }
    }
    return psyco_generic_call(po, PySet_Type.tp_as_sequence->sq_contains,
                              CfCommonIntBoolOrError, "vv", a, el);
}

DEFINEFN
vinfo_t *
PsycoSet_Frozen(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *used, *block, *r;
    condition_code_t cc;
    if (!PsycoInstance_IsCompact(v) || Psyco_KnownType(v) != &PySet_Type)
        return NULL;
    switch (PsycoCompact_Check(po, v, NULL)) {
        case 1:
            break;
        case 0:
            return NULL;
        default:
            return NULL;
    }
    /* an empty one is frozenset()'s, which may be one object */
    used = cset_field(po, v, CSET_USED);
    if (used == NULL)
        return NULL;
    cc = integer_cmp_i(po, used, 0, Py_EQ);
    vinfo_decref(used, po);
    if (cc == CC_ERROR || runtime_condition_f(po, cc))
        return NULL;
    r = vinfo_new(VirtualTime_New(&psyco_compact_instance));
    r->array = array_new(iCOMPACT_LENDER + 1);
    r->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)&PyFrozenSet_Type));
    block = psyco_generic_call(
        po, le_set_copy,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "vl",
        v->array->items[iCOMPACT_BLOCK], (long)le_set_layouts[1]);
    if (block == NULL) {
        vinfo_decref(r, po);
        return NULL;
    }
    PsycoCompact_Become(po, r, block, le_set_layouts[1]);
    return r;
}

/*** Iterators ***/

/* A virtual iterator of a compact set: setiterobject's fields (the set,
   or 0 once exhausted; its size when the iterator was made; the next
   index; the items left). Made real, it is the real set's iterator in
   that state, which compiled code also falls back to when the set was
   made real or changed size (the RuntimeError is then setiter_iternext's
   own). */
typedef struct {
    PyObject_HEAD PySetObject *si_set;
    Py_ssize_t si_used;
    Py_ssize_t si_pos;
    Py_ssize_t len;
} le_setiter_t;

#define iSETITER_SET (iOB_TYPE + 1)
#define iSETITER_USED (iOB_TYPE + 2)
#define iSETITER_POS (iOB_TYPE + 3)
#define iSETITER_LEN (iOB_TYPE + 4)
#define SETITER_TOTAL (iOB_TYPE + 5)

static source_virtual_t psyco_computed_setiter;
/* whether setiterobject's layout is le_setiter_t's, checked at start-up */
static bool setiter_known = false;

static bool
setiter_layout_matches(void)
{
    PyObject *s = PySet_New(NULL), *one = PyLong_FromLong(1), *it = NULL;
    bool ok = s != NULL && one != NULL && PySet_Add(s, one) == 0 &&
              (it = PyObject_GetIter(s)) != NULL &&
              Py_TYPE(it) == &PySetIter_Type;
    if (ok) {
        le_setiter_t *si = (le_setiter_t *)it;
        ok = si->si_set == (PySetObject *)s && si->si_used == 1 &&
             si->si_pos == 0 && si->len == 1;
    }
    Py_XDECREF(it);
    Py_XDECREF(one);
    Py_XDECREF(s);
    PyErr_Clear();
    return ok;
}

/* iter() of the real set at an iterator's state */
static PyObject *
cimpl_setiter_at(PyObject *set, Py_ssize_t used, Py_ssize_t pos,
                 Py_ssize_t len)
{
    PyObject *it = PyObject_GetIter(set);
    if (it != NULL) {
        le_setiter_t *si = (le_setiter_t *)it;
        si->si_used = used;
        si->si_pos = pos;
        si->len = len;
    }
    return it;
}

/* an exhausted set iterator, as setiter_iternext leaves it */
static PyObject *
cimpl_setiter_exhausted(void)
{
    PyObject *empty = PySet_New(NULL), *it;
    if (empty == NULL)
        return NULL;
    it = PyObject_GetIter(empty);
    Py_DECREF(empty);
    if (it != NULL)
        Py_CLEAR(((le_setiter_t *)it)->si_set);
    return it;
}

static bool
compute_setiter(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *set = v->array->items[iSETITER_SET], *newobj;
    if (psyco_knowntobe(set, 0))
        newobj = psyco_generic_call(po, cimpl_setiter_exhausted,
                                    CfCommonNewRefPyObject, "");
    else
        newobj = psyco_generic_call(
            po, cimpl_setiter_at, CfCommonNewRefPyObject, "vvvv", set,
            v->array->items[iSETITER_USED], v->array->items[iSETITER_POS],
            v->array->items[iSETITER_LEN]);
    if (newobj == NULL)
        return false;
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_move(po, v, newobj);
    return true;
}

/* setobject.c's tp_iter */
static vinfo_t *
pset_iter(PsycoObject *po, vinfo_t *v)
{
    if (setiter_known && PsycoInstance_IsCompact(v)) {
        vinfo_t *it, *used, *zero;
        switch (PsycoCompact_Check(po, v, NULL)) {
            case 1:
                used = cset_field(po, v, CSET_USED);
                if (used == NULL)
                    return NULL;
                it = vinfo_new(VirtualTime_New(&psyco_computed_setiter));
                it->array = array_new(SETITER_TOTAL);
                it->array->items[iOB_TYPE] =
                    vinfo_new(CompileTime_New((long)&PySetIter_Type));
                vinfo_incref(v);
                it->array->items[iSETITER_SET] = v;
                vinfo_incref(used);
                it->array->items[iSETITER_USED] = used;
                it->array->items[iSETITER_LEN] = used;
                /* run-time at once, so that the loop isn't specialised on
                   it */
                zero = psyco_vi_Zero();
                it->array->items[iSETITER_POS] = make_runtime_copy(po, zero);
                vinfo_decref(zero, po);
                return it;
            case -1:
                return NULL;
        }
    }
    return psyco_generic_call(po, PySet_Type.tp_iter, CfCommonNewRefPyObject,
                              "v", v);
}

static vinfo_t *
setiter_stop(PsycoObject *po)
{
    PycException_SetVInfo(po, PyExc_StopIteration, psyco_vi_None());
    return NULL;
}

/* the key at index i of checked compact set 'set', a new reference: the
   id int of its owner where it has one, else the int */
static vinfo_t *
cset_key_at(PsycoObject *po, vinfo_t *set, vinfo_t *i)
{
    vinfo_t *table, *key, *owners, *ow, *owner, *r;
    condition_code_t cc;
    table = cset_field(po, set, CSET_TABLE);
    key = table == NULL ? NULL : entry_word(po, table, i, 1);
    vinfo_xdecref(table, po);
    if (key == NULL)
        return NULL;
    owners = cset_field(po, set, CSET_OWNERS);
    cc = owners == NULL ? CC_ERROR : integer_non_null(po, owners);
    if (cc == CC_ERROR) {
        vinfo_xdecref(owners, po);
        vinfo_decref(key, po);
        return NULL;
    }
    if (!runtime_condition_f(po, cc)) {
        vinfo_decref(owners, po);
        return PsycoCompact_RawValue(key, LE_SLOT_INT);
    }
    ow = psyco_get_field_array(po, owners, CSET_word, i);
    vinfo_decref(owners, po);
    cc = ow == NULL ? CC_ERROR : integer_non_null(po, ow);
    if (cc == CC_ERROR) {
        vinfo_xdecref(ow, po);
        vinfo_decref(key, po);
        return NULL;
    }
    if (!runtime_condition_t(po, cc)) {
        vinfo_decref(ow, po);
        return PsycoCompact_RawValue(key, LE_SLOT_INT);
    }
    owner = PsycoCompact_Value(po, ow, set->array->items[iCOMPACT_BLOCK]);
    vinfo_decref(ow, po);
    if (owner == NULL) {
        vinfo_decref(key, po);
        return NULL;
    }
    r = PsycoLong_Id(key, owner);
    vinfo_decref(owner, po);
    vinfo_decref(key, po);
    return r;
}

/* setiter_iternext */
static vinfo_t *
psetiter_next(PsycoObject *po, vinfo_t *it)
{
    vinfo_t *set, *used, *i, *next, *left, *r;
    condition_code_t cc;
    if (it->source != VirtualTime_New(&psyco_computed_setiter))
        goto real;
    set = it->array->items[iSETITER_SET];
    if (psyco_knowntobe(set, 0))
        return setiter_stop(po);
    if (!PsycoInstance_IsCompact(set))
        goto real;
    switch (PsycoCompact_Check(po, set, NULL)) {
        case 1:
            break;
        case 0:
            goto real;
        default:
            return NULL;
    }
    used = cset_field(po, set, CSET_USED);
    cc = used == NULL
             ? CC_ERROR
             : integer_cmp(po, used, it->array->items[iSETITER_USED], Py_NE);
    vinfo_xdecref(used, po);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc))
        goto real;
    i = psyco_generic_call(
        po, le_set_next, CfReturnTypeLong | CfNoPython | CfNoBlock, "vv",
        set->array->items[iCOMPACT_BLOCK], it->array->items[iSETITER_POS]);
    if (i == NULL)
        return NULL;
    cc = integer_cmp_i(po, i, 0, Py_LT);
    if (cc == CC_ERROR) {
        vinfo_decref(i, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        /* as setiter_iternext: the set dropped */
        vinfo_decref(i, po);
        vinfo_setitem(po, it, iSETITER_SET, psyco_vi_Zero());
        return setiter_stop(po);
    }
    assert_nonneg(i);
    r = cset_key_at(po, set, i);
    next = r == NULL ? NULL : integer_add_i(po, i, 1, false);
    left = next == NULL
               ? NULL
               : integer_add_i(po, it->array->items[iSETITER_LEN], -1, false);
    vinfo_decref(i, po);
    if (left == NULL) {
        vinfo_xdecref(next, po);
        vinfo_xdecref(r, po);
        return NULL;
    }
    vinfo_setitem(po, it, iSETITER_POS, next);
    vinfo_setitem(po, it, iSETITER_LEN, left);
    return r;
real:
    return psyco_generic_call(po, PySetIter_Type.tp_iternext, CfCommonIterNext,
                              "v", it);
}

INITIALIZATIONFN
void
psy_setobject_init(void)
{
    PySequenceMethods *m = PySet_Type.tp_as_sequence;
    le_compact_set_init();
    if (le_set_layouts[0] == NULL)
        return;
    Psyco_DefineMeta(m->sq_length, pset_len);
    Psyco_DefineMeta(m->sq_contains, pset_contains);
    cfunc_set_add = Psyco_DefineMethodFn(&PySet_Type, "add", METH_O, pset_add);
    setiter_known = setiter_layout_matches();
    if (setiter_known) {
        Psyco_DefineMeta(PySet_Type.tp_iter, pset_iter);
        Psyco_DefineMeta(PySetIter_Type.tp_iternext, psetiter_next);
    }
    INIT_SVIRTUAL_NOCALL(psyco_computed_setiter, compute_setiter, 1);
}
