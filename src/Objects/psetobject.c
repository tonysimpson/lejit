/*
 * Compact sets (compact.h:le_compact_set_t). A set compiled code makes
 * goes compact as it is made, and stays so while its keys are of kinds it
 * can hold: ints (each an int that fits a C long, or the id() of a
 * virtual or compact instance, with the instance's weak cell, so that the
 * instance stays compact and dies as CPython's would), and, once it holds
 * anything else, objects: a real object hashed without running code here, or
 * an instance whose class hashes by address (its id(), which keeps it compact)
 * or with a Python __hash__, compiled. Its table is CPython's, so `len`, `in`,
 * `add`, `discard`, `remove` and iteration are done on the block, with
 * the comparisons CPython makes, in its order, and its order is the real
 * set's. Anything else (an unhashable key, a method this file doesn't
 * do, C code) makes it real first, as any compact instance, at which
 * point it is exactly the set CPython would have. It is held as a
 * compact instance, of type set or frozenset.
 */
#include "psetobject.h"
#include "plongobject.h"
#include "punicodeobject.h"
#include "../compact.h"
#include "../Python/pycompiler.h"
#include "../initialize.h"

#define CSET_word FMUT(DEF_ARRAY(long, 0))
#define CSET_USED offsetof(le_compact_set_t, used)
#define CSET_FILL offsetof(le_compact_set_t, fill)
#define CSET_MASK offsetof(le_compact_set_t, mask)
#define CSET_TABLE offsetof(le_compact_set_t, table)
#define CSET_IDS offsetof(le_compact_set_t, ids)

/* whether a TypeError from a key's hash is given again as CPython's
   "cannot use ... as a set element" (setobject.c:set_unhashable_type),
   found at start-up */
static bool hash_error_wrapped;
/* whether keys other than ints are held: not where CPython gives such an
   error in a way this doesn't know */
static bool object_keys = true;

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
        return psyco_generic_call(
            po, le_long_hash, CfPure | CfReturnTypeLong | CfNoPython, "v", w);
    cc = integer_cmp_i(po, w, -1, Py_EQ);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc))
        return vinfo_new(CompileTime_New(-2));
    vinfo_incref(w);
    return w;
}

/* What a compact set of ints keeps for v: 1, its key's word in *pkey and
   its hash in *phash, each a new reference, and in *pid, where v is an id
   int, its block's weak cell (borrowed; the set counts its own), else
   NULL; 0 where v is not an int the
   set can keep so; -1 on an error. */
static int
set_key(PsycoObject *po, vinfo_t *v, vinfo_t **pkey, vinfo_t **phash,
        vinfo_t **pid)
{
    vinfo_t *w;
    int kind;
    *pid = PsycoLong_IsId(v) ? v->array->items[iID_CELL] : NULL;
    if (*pid != NULL) {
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
key_drop(PsycoObject *po, vinfo_t *key, vinfo_t *hash)
{
    vinfo_decref(key, po);
    vinfo_decref(hash, po);
}

/* set_unhashable_type: a TypeError, exactly, from the hash of a key of
   type tp, given again naming the key's type */
static void
cimpl_hash_error(PyTypeObject *tp)
{
    PyObject *type, *value, *tb;
    PyErr_Fetch(&type, &value, &tb);
    PyErr_NormalizeException(&type, &value, &tb);
    if (value == NULL || Py_TYPE(value) != (PyTypeObject *)PyExc_TypeError) {
        PyErr_Restore(type, value, tb);
        return;
    }
    PyErr_Format(PyExc_TypeError, "cannot use '%N' as a set element (%S)", tp,
                 value);
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(tb);
}

/* after the hash of a key of type tp raised: where CPython gives a
   TypeError again (set_unhashable_type), so is it */
static void
hash_failed(PsycoObject *po, PyTypeObject *tp)
{
    vinfo_t *exc, *val, *tb;
    if (!hash_error_wrapped || !PycException_Is(po, &ERtPython))
        return;
    switch (
        runtime_NON_NULL_f(po, PycException_Matches(po, PyExc_TypeError))) {
        case true:
            break;
        default:
            return;
    }
    /* the run-time exception stays set, for the call to read */
    exc = po->pr.exc;
    val = po->pr.val;
    tb = po->pr.tb;
    po->pr.exc = po->pr.val = po->pr.tb = NULL;
    psyco_generic_call(po, cimpl_hash_error, CfNoReturnValue | CfPyErrAlways,
                       "l", (long)tp);
    vinfo_xdecref(exc, po);
    vinfo_xdecref(val, po);
    vinfo_xdecref(tb, po);
}

/* What a compact set of objects keeps for v: 1, its word in *pword and its
   hash in *phash, each a new reference, v made ready to be held
   (compact, or real); 0 where this doesn't hash v (CPython's own path
   then); -1 on an error. A compact instance whose class hashes by address
   is hashed by its id(), so that it stays compact; one whose class has a
   Python __hash__ has it compiled. Anything else is hashed as compiled
   code hashes it, and held real. */
static int
set_object_key(PsycoObject *po, vinfo_t *v, vinfo_t **pword, vinfo_t **phash)
{
    PyTypeObject *tp = Psyco_NeedType(po, v);
    vinfo_t *a;
    if (tp == NULL)
        return -1;
    /* CPython's own: a set key, which `in` tries again as a frozenset, and
       what it can't hash */
    if (PyType_IsSubtype(tp, &PySet_Type) ||
        PyType_IsSubtype(tp, &PyFrozenSet_Type) || tp->tp_hash == NULL ||
        tp->tp_hash == PyObject_HashNotImplemented)
        return 0;
    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
        (PsycoInstance_IsVirtual(v) || PsycoInstance_IsCompact(v)) &&
        tp->tp_hash == PyBaseObject_Type.tp_hash) {
        if (!le_pointer_hash_matches)
            return 0;
        if (!PsycoCompact_Ready(po, v))
            return -1;
        a = PsycoInstance_IsCompact(v) ? PsycoInstance_CompactAddress(po, v)
                                       : (vinfo_incref(v), v);
        if (a == NULL)
            return -1;
        *phash =
            psyco_generic_call(po, le_pointer_hash,
                               CfPure | CfReturnTypeLong | CfNoPython, "v", a);
        vinfo_decref(a, po);
    }
    else {
        /* a compact tuple, or list, is held real */
        if (PsycoInstance_IsCompact(v) &&
            !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) && !compute_vinfo(v, po))
            return -1;
        *phash = PsycoObject_Hash(po, v);
        if (*phash == NULL) {
            hash_failed(po, tp);
            return -1;
        }
        if (!PsycoCompact_ReadyKey(po, v)) {
            vinfo_decref(*phash, po);
            return -1;
        }
    }
    if (*phash == NULL)
        return -1;
    if (PsycoInstance_IsCompact(v))
        *pword = integer_add_i(po, v->array->items[iCOMPACT_BLOCK],
                               LE_COMPACT_TAG, true);
    else if (is_virtualtime(v->source) && !compute_vinfo(v, po))
        *pword = NULL;
    else {
        vinfo_incref(v);
        *pword = v;
    }
    if (*pword == NULL) {
        vinfo_decref(*phash, po);
        return -1;
    }
    return 1;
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
    ok =
        next != NULL && psyco_put_field_array(po, table, CSET_word, next, key);
    vinfo_xdecref(next, po);
    vinfo_decref(at, po);
    return ok;
}

/* one more of the block's field at 'offset', a new reference to it */
static vinfo_t *
cset_count_up(PsycoObject *po, vinfo_t *set, long offset)
{
    vinfo_t *n = cset_field(po, set, offset), *more;
    if (n == NULL)
        return NULL;
    more = integer_add_i(po, n, 1, false);
    vinfo_decref(n, po);
    if (more != NULL &&
        !psyco_put_field_offset(po, set->array->items[iCOMPACT_BLOCK],
                                CSET_word, offset, more)) {
        vinfo_decref(more, po);
        return NULL;
    }
    return more;
}

/* set_add on checked compact set of ints 'set', of a key that is no id:
   where the first entry the hash finds is empty, stored there inline,
   and the table grown in C once it is full by set_add's rule; anything
   else in C */
static bool
cset_add(PsycoObject *po, vinfo_t *set, vinfo_t *key, vinfo_t *hash)
{
    vinfo_t *block = set->array->items[iCOMPACT_BLOCK];
    vinfo_t *mask, *table = NULL, *i, *w, *used = NULL, *fill = NULL;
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
    used = cset_count_up(po, set, CSET_USED);
    fill = used == NULL ? NULL : cset_count_up(po, set, CSET_FILL);
    if (fill == NULL)
        goto done;
    /* grown where fill * 5 >= mask * 3 */
    five = vinfo_new(CompileTime_New(5));
    three = vinfo_new(CompileTime_New(3));
    r = integer_mul(po, fill, five, false);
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
    vinfo_xdecref(fill, po);
    vinfo_xdecref(used, po);
    vinfo_xdecref(table, po);
    vinfo_xdecref(i, po);
    vinfo_decref(mask, po);
    return ok;
}

/* whether checked compact set of ints 'set' holds key: the first entry
   its hash finds looked at inline, empty or the key; past it, the probe in
   C. A new reference. */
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

/* how le_set_paused is read, by compiled code, just after the probe
   paused */
static long
cimpl_set_paused(void)
{
    return le_set_paused;
}

/* whether key word 'word' is of shape 'shape' (le_set_word_shape) */
static condition_code_t
same_shape(PsycoObject *po, vinfo_t *word, long shape)
{
    condition_code_t cc;
    vinfo_t *t =
        psyco_generic_call(po, le_set_word_shape,
                           CfPure | CfReturnTypeLong | CfNoPython, "v", word);
    if (t == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, t, shape, Py_EQ);
    vinfo_decref(t, po);
    return cc;
}

/* Where compiled code compares an object's key 'start' with key v, of
   type tp: where start is a block of v's layout, known, or a real object
   of v's type, and tp has a Python __eq__, the comparison compiled, start
   held while it runs; else none (-1), for C to make. v's word is 'word'.
   Both are checked at run time, as nothing can be promoted behind calls
   that ran Python. A new reference; NULL on an error. */
static vinfo_t *
compare_compiled(PsycoObject *po, vinfo_t *start, vinfo_t *v, vinfo_t *word,
                 PyTypeObject *tp)
{
    vinfo_t *w, *sv, *cmp, *vl = NULL;
    long shape = (long)tp;
    bool unchecked, python_call;
    condition_code_t cc;
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        tp->tp_richcompare == PyBaseObject_Type.tp_richcompare)
        return vinfo_new(CompileTime_New(-1));
    if (PsycoInstance_IsCompact(v)) {
        vl = v->array->items[iCOMPACT_LAYOUT];
        if (!is_compiletime(vl->source))
            return vinfo_new(CompileTime_New(-1));
        shape = CompileTime_Get(vl->source)->value;
    }
    /* v's class, read when compiling, checked again too: the hash may
       have run Python that assigned it (Psyco_TypesStale) */
    cc = same_shape(po, word, shape);
    if (cc == CC_ERROR)
        return NULL;
    if (!runtime_condition_t(po, cc))
        return vinfo_new(CompileTime_New(-1));
    cc = same_shape(po, start, shape);
    if (cc == CC_ERROR)
        return NULL;
    if (!runtime_condition_t(po, cc)) {
        /* or a real object of v's type, where v is a block */
        if (vl == NULL)
            return vinfo_new(CompileTime_New(-1));
        cc = same_shape(po, start, (long)tp);
        if (cc == CC_ERROR)
            return NULL;
        if (!runtime_condition_t(po, cc))
            return vinfo_new(CompileTime_New(-1));
        vl = NULL;
    }
    w = psyco_generic_call(po, le_set_word_ref,
                           CfReturnTypeLong | CfNoPython | CfNoBlock, "v",
                           start);
    if (w == NULL)
        return NULL;
    sv = PsycoCompact_ValueTaken(po, w);
    vinfo_decref(w, po);
    if (sv == NULL)
        return NULL;
    /* a path of PsycoCompact_ValueTaken's the shape checked rules out */
    if (PsycoInstance_IsCompact(sv) != (vl != NULL)) {
        vinfo_decref(sv, po);
        return vinfo_new(CompileTime_New(-1));
    }
    if (vl != NULL) {
        Py_INCREF(tp);
        vinfo_setitem(
            po, sv, iOB_TYPE,
            vinfo_new(CompileTime_NewSk(sk_new((long)tp, SkFlagPyObj))));
        vinfo_setitem(
            po, sv, iCOMPACT_LAYOUT,
            vinfo_new(CompileTime_NewSk(sk_new(shape, SkFlagFixed))));
    }
    else
        Psyco_AssertType(po, sv, tp);
    unchecked = po->pr.class_unchecked;
    python_call = po->pr.python_call;
    po->pr.class_unchecked = false;
    po->pr.python_call = false;
    cmp = PsycoObject_RichCompareBool(po, sv, v, Py_EQ);
    po->pr.class_unchecked |= unchecked;
    po->pr.python_call |= python_call;
    vinfo_decref(sv, po);
    return cmp;
}

/* how many comparisons with Python __eq__ one op compiles; those after
   them are made in C, the keys made real */
#define CSET_COMPARES 8

/* the key word of v, as cset_op holds it: its block's, tagged, or v
   itself, real */
static vinfo_t *
key_word(PsycoObject *po, vinfo_t *v)
{
    if (PsycoInstance_IsCompact(v))
        return integer_add_i(po, v->array->items[iCOMPACT_BLOCK],
                             LE_COMPACT_TAG, true);
    if (is_virtualtime(v->source) && !compute_vinfo(v, po))
        return NULL;
    vinfo_incref(v);
    return v;
}

/* One step of op 'op' on the set of block 'block', paused (r, its
   le_set_find result): the comparison at the pause compiled, and the
   probe gone on with, pausing again if 'again'. le_set_after_compare's
   result, a new reference; NULL on an error. */
static vinfo_t *
cset_compare_step(PsycoObject *po, vinfo_t *block, vinfo_t *v, vinfo_t *hash,
                  PyTypeObject *tp, long op, vinfo_t *r, bool again)
{
    vinfo_t *i, *paused = NULL, *table = NULL, *start = NULL, *cmp = NULL;
    vinfo_t *word = NULL, *opcmp = NULL, *sh = NULL, *at = NULL, *after = NULL;
    i = integer_rshift_i(po, r, 2);
    paused = i == NULL ? NULL
                       : psyco_generic_call(
                             po, cimpl_set_paused,
                             CfReturnTypeLong | CfNoPython | CfNoBlock, "");
    table = paused == NULL
                ? NULL
                : psyco_get_field_offset(po, block, CSET_word, CSET_TABLE);
    start = table == NULL ? NULL : entry_word(po, table, i, 1);
    word = start == NULL ? NULL : key_word(po, v);
    cmp = word == NULL ? NULL
          : tp == NULL ? vinfo_new(CompileTime_New(-1))
                       : compare_compiled(po, start, v, word, tp);
    if (cmp == NULL)
        goto error;
    /* the comparison may have made v real, its block let go of */
    vinfo_decref(word, po);
    word = key_word(po, v);
    if (word == NULL)
        goto error;
    /* le_set_after_compare's 'at': again * 16 + op * 4 + cmp + 1, at bit
       LE_SET_PAUSE_OP of the pause */
    opcmp = integer_add_i(po, cmp, (again ? 16 : 0) + op * 4 + 1, false);
    sh = opcmp == NULL ? NULL : vinfo_new(CompileTime_New(LE_SET_PAUSE_OP));
    at = sh == NULL ? NULL : integer_lshift(po, opcmp, sh);
    vinfo_xdecref(sh, po);
    sh = at == NULL ? NULL : integer_add(po, paused, at, false);
    if (sh != NULL)
        after =
            psyco_generic_call(po, le_set_after_compare,
                               CfReturnTypeLong | CfNotNegative | CfPyErrIfNeg,
                               "vvvvvv", block, word, hash, table, start, sh);
error:
    vinfo_xdecref(sh, po);
    vinfo_xdecref(at, po);
    vinfo_xdecref(opcmp, po);
    vinfo_xdecref(word, po);
    vinfo_xdecref(cmp, po);
    vinfo_xdecref(start, po);
    vinfo_xdecref(table, po);
    vinfo_xdecref(paused, po);
    vinfo_xdecref(i, po);
    return after;
}

/* Op 'op' (compact.h:LE_SET_FIND...) on compact set 'set' of key v, held
   as word 'word', of hash 'hash', by CPython's probe in C (le_set_find):
   where it pauses at a key whose comparison with v may run Python, that
   comparison compiled, and the probe gone on with in C, up to
   CSET_COMPARES times. le_set_find's result, a new reference; NULL on an
   error. */
static vinfo_t *
cset_object_op(PsycoObject *po, vinfo_t *set, vinfo_t *v, vinfo_t *word,
               vinfo_t *hash, long op)
{
    /* held: a comparison may make the set real */
    vinfo_t *block = set->array->items[iCOMPACT_BLOCK];
    vinfo_t *r, *code, *three, *next;
    PyTypeObject *tp = Psyco_KnownType(v);
    condition_code_t cc;
    int n;
    /* a discard lets go of the key, which may run code */
    int flags = CfReturnTypeLong | CfNotNegative | CfPyErrIfNeg |
                (op == LE_SET_DISCARD ? 0 : CfNoPython | CfNoBlock);
    vinfo_incref(block);
    r = psyco_generic_call(po, le_set_find, flags, "vvvl", block, word, hash,
                           op);
    for (n = 1; r != NULL && n <= CSET_COMPARES; n++) {
        three = vinfo_new(CompileTime_New(3));
        code = integer_and(po, r, three);
        vinfo_decref(three, po);
        cc = code == NULL ? CC_ERROR
                          : integer_cmp_i(po, code, LE_SET_COMPARE, Py_EQ);
        vinfo_xdecref(code, po);
        if (cc == CC_ERROR) {
            vinfo_decref(r, po);
            r = NULL;
            break;
        }
        if (!runtime_condition_f(po, cc))
            break;
        next = cset_compare_step(po, block, v, hash, tp, op, r,
                                 n < CSET_COMPARES);
        vinfo_decref(r, po);
        r = next;
    }
    vinfo_decref(block, po);
    return r;
}

/* Op 'op' on compact set 'set' of key v, in its block: 1, *found whether v
   was there (a new reference), 0 where this can't (the set made real, or
   a key this doesn't hash: CPython's path then), -1 on an error */
static int
cset_op(PsycoObject *po, vinfo_t *set, vinfo_t *v, long op, vinfo_t **found)
{
    vinfo_t *key, *hash, *word, *r;
    le_layout_t *l;
    vinfo_t *id;
    int k = set_key(po, v, &key, &hash, &id);
    *found = NULL;
    if (k < 0)
        return -1;
    if (k > 0) {
        switch (PsycoCompact_Check(po, set, &l)) {
            case 1:
                break;
            case 0:
                key_drop(po, key, hash);
                return 0;
            default:
                key_drop(po, key, hash);
                return -1;
        }
        if (!LE_SET_OBJECTS(l)) {
            vinfo_t *block = set->array->items[iCOMPACT_BLOCK];
            if (op == LE_SET_FIND)
                *found = cset_lookup(po, set, key, hash);
            else if (op == LE_SET_DISCARD)
                *found = psyco_generic_call(
                    po, le_set_discard_int,
                    CfReturnTypeInt | CfNoPython | CfNoBlock, "vvv", block,
                    key, hash);
            else if (id == NULL)
                *found = cset_add(po, set, key, hash) ? psyco_vi_Zero() : NULL;
            else
                *found = psyco_generic_call(
                             po, le_set_add,
                             CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                             "vvvv", block, key, hash, id) != NULL
                             ? psyco_vi_Zero()
                             : NULL;
            key_drop(po, key, hash);
            return *found != NULL ? 1 : -1;
        }
        /* a set of objects holds the int CPython would */
        vinfo_decref(key, po);
        if (!PsycoCompact_ReadyKey(po, v)) {
            vinfo_decref(hash, po);
            return -1;
        }
        vinfo_incref(v);
        word = v;
    }
    else {
        if (!object_keys)
            return 0;
        k = set_object_key(po, v, &word, &hash);
        if (k <= 0)
            return k;
    }
    r = cset_object_op(po, set, v, word, hash, op);
    vinfo_decref(word, po);
    vinfo_decref(hash, po);
    if (r == NULL)
        return -1;
    /* an add makes the set one of objects */
    if (op == LE_SET_ADD)
        vinfo_setitem(po, set, iCOMPACT_LAYOUT,
                      vinfo_new(CompileTime_NewSk(
                          sk_new((long)le_set_layouts[2], SkFlagFixed))));
    {
        vinfo_t *three = vinfo_new(CompileTime_New(3)), *code;
        condition_code_t cc;
        code = integer_and(po, r, three);
        vinfo_decref(three, po);
        vinfo_decref(r, po);
        cc = code == NULL ? CC_ERROR
                          : integer_cmp_i(po, code, LE_SET_FOUND, Py_EQ);
        vinfo_xdecref(code, po);
        if (cc == CC_ERROR)
            return -1;
        *found = psyco_vinfo_condition(po, cc);
    }
    return 1;
}

static PyCFunction cfunc_set_add;

DEFINEFN
bool
PsycoSet_Add(PsycoObject *po, vinfo_t *set, vinfo_t *v)
{
    vinfo_t *found;
    if (PsycoInstance_IsCompact(set) && Psyco_KnownType(set) == &PySet_Type) {
        switch (cset_op(po, set, v, LE_SET_ADD, &found)) {
            case 1:
                vinfo_decref(found, po);
                return true;
            case -1:
                return false;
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

static PyCFunction cfunc_set_discard, cfunc_set_remove;

/* s.discard(x) */
static vinfo_t *
pset_discard(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    vinfo_t *found;
    if (PsycoInstance_IsCompact(self))
        switch (cset_op(po, self, x, LE_SET_DISCARD, &found)) {
            case 1:
                vinfo_decref(found, po);
                return psyco_vi_None();
            case -1:
                return NULL;
        }
    return psyco_generic_call(po, cfunc_set_discard, CfCommonNewRefPyObject,
                              "vv", self, x);
}

/* _PyErr_SetKeyError(key) */
static void
cimpl_key_error(PyObject *key)
{
    PyObject *args = PyTuple_Pack(1, key);
    if (args != NULL) {
        PyErr_SetObject(PyExc_KeyError, args);
        Py_DECREF(args);
    }
}

/* s.remove(x) */
static vinfo_t *
pset_remove(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    vinfo_t *found;
    condition_code_t cc;
    if (PsycoInstance_IsCompact(self))
        switch (cset_op(po, self, x, LE_SET_DISCARD, &found)) {
            case 1:
                cc = integer_non_null(po, found);
                vinfo_decref(found, po);
                if (cc == CC_ERROR)
                    return NULL;
                if (runtime_condition_t(po, cc))
                    return psyco_vi_None();
                psyco_generic_call(po, cimpl_key_error,
                                   CfNoReturnValue | CfPyErrAlways, "v", x);
                return NULL;
            case -1:
                return NULL;
        }
    return psyco_generic_call(po, cfunc_set_remove, CfCommonNewRefPyObject,
                              "vv", self, x);
}

static PyCFunction cfunc_set_clear;

/* s.clear() of a compact set, in its block: letting go of a set of
   objects' keys may run code */
static vinfo_t *
pset_clear(PsycoObject *po, vinfo_t *self, vinfo_t *noarg)
{
    le_layout_t *l;
    if (PsycoInstance_IsCompact(self))
        switch (PsycoCompact_Check(po, self, &l)) {
            case 1:
                if (psyco_generic_call(
                        po, le_set_clear,
                        CfCommonIntZeroOk |
                            (LE_SET_OBJECTS(l) ? 0 : CfNoPython | CfNoBlock),
                        "v", self->array->items[iCOMPACT_BLOCK]) == NULL)
                    return NULL;
                return psyco_vi_None();
            case -1:
                return NULL;
        }
    return psyco_generic_call(po, cfunc_set_clear, CfCommonNewRefPyObject,
                              "vl", self, 0L);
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

/* setobject.c's sq_contains */
static vinfo_t *
pset_contains(PsycoObject *po, vinfo_t *a, vinfo_t *el)
{
    vinfo_t *found;
    /* a character in a constant frozenset of str */
    if (PsycoUnicode_IsChar(el) && is_compiletime(a->source) &&
        PyFrozenSet_CheckExact(
            (PyObject *)CompileTime_Get(a->source)->value)) {
        found = PsycoUnicode_CharIn(
            po, el, (PyObject *)CompileTime_Get(a->source)->value);
        if (found != (vinfo_t *)1)
            return found;
    }
    if (PsycoInstance_IsCompact(a))
        switch (cset_op(po, a, el, LE_SET_FIND, &found)) {
            case 1:
                return found;
            case -1:
                return NULL;
        }
    return psyco_generic_call(po, PySet_Type.tp_as_sequence->sq_contains,
                              CfCommonIntBoolOrError, "vv", a, el);
}

DEFINEFN
vinfo_t *
PsycoSet_Frozen(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *used, *block, *r;
    le_layout_t *l, *to;
    condition_code_t cc;
    if (!PsycoInstance_IsCompact(v) || Psyco_KnownType(v) != &PySet_Type)
        return NULL;
    if (PsycoCompact_Check(po, v, &l) != 1)
        return NULL;
    to = le_set_layouts[LE_SET_OBJECTS(l) ? 3 : 1];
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
        v->array->items[iCOMPACT_BLOCK], (long)to);
    if (block == NULL) {
        vinfo_decref(r, po);
        return NULL;
    }
    PsycoCompact_Become(po, r, block, to);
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

/* the key at index i of checked compact set 'set', of layout l, a new
   reference: in a set of ints, an id int where it is marked one, else the
   int; in one of objects, the object, a block lent by the set */
static vinfo_t *
cset_key_at(PsycoObject *po, vinfo_t *set, le_layout_t *l, vinfo_t *i)
{
    vinfo_t *table, *key, *ids, *mark, *r;
    condition_code_t cc;
    table = cset_field(po, set, CSET_TABLE);
    key = table == NULL ? NULL : entry_word(po, table, i, 1);
    vinfo_xdecref(table, po);
    if (key == NULL)
        return NULL;
    if (LE_SET_OBJECTS(l)) {
        r = PsycoCompact_Value(po, key, PsycoCompact_LenderOf(set));
        vinfo_decref(key, po);
        return r;
    }
    ids = cset_field(po, set, CSET_IDS);
    cc = ids == NULL ? CC_ERROR : integer_non_null(po, ids);
    if (cc == CC_ERROR) {
        vinfo_xdecref(ids, po);
        vinfo_decref(key, po);
        return NULL;
    }
    if (!runtime_condition_f(po, cc)) {
        vinfo_decref(ids, po);
        return PsycoCompact_RawValue(key, LE_SLOT_INT);
    }
    mark = psyco_get_field_array(po, ids, CSET_word, i);
    vinfo_decref(ids, po);
    cc = mark == NULL ? CC_ERROR : integer_non_null(po, mark);
    if (cc == CC_ERROR) {
        vinfo_xdecref(mark, po);
        vinfo_decref(key, po);
        return NULL;
    }
    if (!runtime_condition_t(po, cc)) {
        vinfo_decref(mark, po);
        return PsycoCompact_RawValue(key, LE_SLOT_INT);
    }
    r = PsycoLong_Id(po, key, mark);
    vinfo_decref(mark, po);
    vinfo_decref(key, po);
    return r;
}

/* setiter_iternext */
static vinfo_t *
psetiter_next(PsycoObject *po, vinfo_t *it)
{
    vinfo_t *set, *used, *i, *next, *left, *r;
    le_layout_t *l;
    condition_code_t cc;
    if (it->source != VirtualTime_New(&psyco_computed_setiter))
        goto real;
    set = it->array->items[iSETITER_SET];
    if (psyco_knowntobe(set, 0))
        return setiter_stop(po);
    if (!PsycoInstance_IsCompact(set))
        goto real;
    switch (PsycoCompact_Check(po, set, &l)) {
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
    r = cset_key_at(po, set, l, i);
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

/* Whether CPython gives a TypeError from a key's hash again, naming the
   key's type, as cimpl_hash_error does: a list added to a set, whose
   message is compared with cimpl_hash_error's of list's own */
static bool
hash_error_wrapping(void)
{
    PyObject *s = PySet_New(NULL), *l = PyList_New(0), *type, *value, *tb;
    PyObject *ours = NULL, *theirs = NULL;
    PyObject *prefix = PyUnicode_FromString("cannot use '");
    bool wrapped = false;
    if (s != NULL && l != NULL && PySet_Add(s, l) < 0) {
        PyErr_Fetch(&type, &value, &tb);
        theirs = value != NULL ? PyObject_Str(value) : NULL;
        Py_XDECREF(type);
        Py_XDECREF(value);
        Py_XDECREF(tb);
        if (theirs != NULL && prefix != NULL &&
            PyUnicode_Tailmatch(theirs, prefix, 0, PY_SSIZE_T_MAX, -1) == 1 &&
            PyObject_Hash(l) == -1) {
            cimpl_hash_error(&PyList_Type);
            PyErr_Fetch(&type, &value, &tb);
            ours = value != NULL ? PyObject_Str(value) : NULL;
            Py_XDECREF(type);
            Py_XDECREF(value);
            Py_XDECREF(tb);
            wrapped = ours != NULL && PyUnicode_Compare(ours, theirs) == 0;
            /* a wrapping not this one: no object keys are hashed here */
            if (!wrapped)
                object_keys = false;
        }
    }
    Py_XDECREF(prefix);
    Py_XDECREF(ours);
    Py_XDECREF(theirs);
    Py_XDECREF(l);
    Py_XDECREF(s);
    PyErr_Clear();
    return wrapped;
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
    cfunc_set_clear =
        Psyco_DefineMethodFn(&PySet_Type, "clear", METH_NOARGS, pset_clear);
    cfunc_set_discard =
        Psyco_DefineMethodFn(&PySet_Type, "discard", METH_O, pset_discard);
    cfunc_set_remove =
        Psyco_DefineMethodFn(&PySet_Type, "remove", METH_O, pset_remove);
    hash_error_wrapped = hash_error_wrapping();
    setiter_known = setiter_layout_matches();
    if (setiter_known) {
        Psyco_DefineMeta(PySet_Type.tp_iter, pset_iter);
        Psyco_DefineMeta(PySetIter_Type.tp_iternext, psetiter_next);
    }
    INIT_SVIRTUAL_NOCALL(psyco_computed_setiter, compute_setiter, 1);
}
