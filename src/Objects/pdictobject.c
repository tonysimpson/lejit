#include "pdictobject.h"
#include "pmethodobject.h"
#include "ptupleobject.h"
#include "punicodeobject.h"
/* LE_GC_IS_TRACKED */
#include "../mechanisms/store_gc.h"
#include "../psyfunc.h"
#include "../Python/pbltinmodule.h"
#include "../initialize.h"
#include "../compact.h"
#include "../pycodegen.h"
#include "plongobject.h"

/* ma_used is read as its low 32 bits (psyco.h's layouts) */
#define DICT_ma_used FMUT(DEF_FIELD(PyDictObject, ma_used, OB_type))
#define iDICT_MA_USED FIELD_INDEX(DICT_ma_used)

DEFINEFN
vinfo_t *
PsycoDict_New(PsycoObject *po)
{
    /* XXX no virtual dicts yet */
    vinfo_t *v =
        psyco_generic_call(po, PyDict_New, CfCommonNewRefPyObject, "");
    if (v == NULL)
        return NULL;

    /* the result is a dict */
    Psyco_AssertType(po, v, &PyDict_Type);
    return v;
}

#if LE_HAS_PYDICT_NEWPRESIZED
DEFINEFN
vinfo_t *
_PsycoDict_NewPresized(PsycoObject *po, long minused)
{
    if (minused > 5) {
        vinfo_t *v = psyco_generic_call(po, _PyDict_NewPresized,
                                        CfCommonNewRefPyObject, "l", minused);
        if (v == NULL)
            return NULL;
        /* the result is a dict */
        Psyco_AssertType(po, v, &PyDict_Type);
        return v;
    }
    else
        return PsycoDict_New(po);
}
#endif

DEFINEFN
bool
PsycoDict_SetItemC(PsycoObject *po, vinfo_t *vdict, PyObject *key,
                   vinfo_t *vvalue)
{
    return psyco_generic_call(po, PyDict_SetItem, CfCommonIntZeroOk, "vlv",
                              vdict, (long)key, vvalue) != NULL;
}

/* Pending keywords: a call's keyword arguments, names constant, as the
   dict CPython would make of them, made only if something needs it. The
   binder reads them (psyfunc.c:_PsycoEval_EvalCodeWithName), a vectorcall
   passes them with the names (pabstract.c:psyco_vectorcall); anything
   else forces them, which builds the dict CPython's tp_call gets.
   A call site makes one and passes it to its call alone, so it is never a
   local, and no frame sees it. An empty one is also the dict of
   f(*a, **k), on the value stack from its BUILD_MAP to its call, where
   nothing runs code. Layout: [iOB_TYPE],
   [iDICT_MA_USED] the count, [iPENDING_NAMES] the names, a tuple constant,
   then the values. */
static source_virtual_t psyco_pending_keywords;
#define iPENDING_NAMES FIELDS_TOTAL(DICT_ma_used)
#define iPENDING_VALUES (iPENDING_NAMES + 1)

static bool
compute_pending_keywords(PsycoObject *po, vinfo_t *v)
{
    PyObject *names =
        (PyObject *)CompileTime_Get(v->array->items[iPENDING_NAMES]->source)
            ->value;
    int i, n = (int)PyTuple_GET_SIZE(names);
    vinfo_t *d;
#if LE_HAS_PYDICT_NEWPRESIZED
    if (n > 5)
        d = psyco_generic_call(po, _PyDict_NewPresized, CfCommonNewRefPyObject,
                               "l", (long)n);
    else
#endif
        d = psyco_generic_call(po, PyDict_New, CfCommonNewRefPyObject, "");
    if (d == NULL)
        return false;
    for (i = 0; i < n; i++)
        if (!PsycoDict_SetItemC(po, d, PyTuple_GET_ITEM(names, i),
                                v->array->items[iPENDING_VALUES + i])) {
            vinfo_decref(d, po);
            return false;
        }
    /* only the type stays known: the rest was the call's */
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_move(po, v, d);
    return true;
}

DEFINEFN
vinfo_t *
PsycoDict_PendingKeywords(PyObject *names, vinfo_t **values)
{
    int i, n = (int)PyTuple_GET_SIZE(names);
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_pending_keywords));
    v->array = array_new(iPENDING_VALUES + n);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyDict_Type));
    v->array->items[iDICT_MA_USED] = vinfo_new(CompileTime_New(n));
    /* the code's constant, which the code object holds */
    v->array->items[iPENDING_NAMES] = vinfo_new(CompileTime_New((long)names));
    for (i = 0; i < n; i++) {
        vinfo_incref(values[i]);
        v->array->items[iPENDING_VALUES + i] = values[i];
    }
    return v;
}

DEFINEFN
PyObject *
PsycoDict_PendingNames(vinfo_t *v, vinfo_t ***values)
{
    if (!is_virtualtime(v->source) ||
        VirtualTime_Get(v->source) != &psyco_pending_keywords)
        return NULL;
    *values = &v->array->items[iPENDING_VALUES];
    return (PyObject *)CompileTime_Get(v->array->items[iPENDING_NAMES]->source)
        ->value;
}

static PyObject *no_names;

DEFINEFN
vinfo_t *
PsycoDict_PendingEmpty(void)
{
    return PsycoDict_PendingKeywords(no_names, NULL);
}

DEFINEFN
int
PsycoDict_MergeEmpty(PsycoObject *po, vinfo_t *d, vinfo_t *update)
{
    vinfo_t **values;
    PyObject *names = PsycoDict_PendingNames(d, &values);
    PyTypeObject *t;
    if (names != NULL && PyTuple_GET_SIZE(names) != 0)
        return 0;
    t = Psyco_NeedType(po, update);
    if (t == NULL)
        return -1;
    if (t != &PyDict_Type)
        return 0;
    /* merging an empty exact dict changes nothing and runs no code */
    switch (
        runtime_NON_NULL_f(po, psyco_get_field(po, update, DICT_ma_used))) {
        case 0:
            return 1;
        case 1:
            return 0;
        default:
            return -1;
    }
}

/*** Compact dicts (compact.h:le_compact_dict_t) ***/

/* A dict compiled code makes is compact while its keys are all exact ints
   that fit a C long, or all exact strs: d[k], d[k] = v, del d[k], k in d,
   len(d), d.get, d.setdefault and iteration over it and its views are
   done on the block. Anything else (another key, a method this file
   doesn't do, C code) makes it real first, in its insertion order, at
   which point it is the dict CPython would have. It is held as a compact
   instance of type dict. */

#define CDICT_word FMUT(DEF_ARRAY(long, 0))
#define CDICT_USED offsetof(le_compact_dict_t, used)
#define CDICT_ENTRIES offsetof(le_compact_dict_t, entries)
#define CDICT_MASK offsetof(le_compact_dict_t, mask)
#define CDICT_INDICES offsetof(le_compact_dict_t, indices)
#define CDICT_index FMUT(DEF_ARRAY(int32_t, 0))
/* an entry's words: its hash, key and value */
#define CDICT_ENTRY_WORDS 3

DEFINEFN
vinfo_t *
PsycoDict_Compact(PsycoObject *po)
{
    le_layout_t *layout =
        le_dict_layouts[LE_DKEY_EMPTY * LE_DICT_VALUES + LE_LIST_EMPTY];
    vinfo_t *v, *block;
    if (layout == NULL)
        return PsycoDict_New(po);
    v = vinfo_new(VirtualTime_New(&psyco_compact_instance));
    v->array = array_new(iCOMPACT_MINE + 1);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyDict_Type));
    if (!PsycoRegion_MarkFor(po, v)) {
        vinfo_decref(v, po);
        return NULL;
    }
    block = psyco_generic_call(
        po, le_dict_new,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "l",
        (long)layout);
    if (block == NULL) {
        vinfo_decref(v, po);
        return NULL;
    }
    PsycoCompact_Become(po, v, block, layout);
    return v;
}

static vinfo_t *
cdict_field(PsycoObject *po, vinfo_t *d, long offset)
{
    return psyco_get_field_offset(po, d->array->items[iCOMPACT_BLOCK],
                                  CDICT_word, offset);
}

/* The key kind a compact dict keeps 'key' in, its word a new reference in
   *pw: LE_DKEY_INT (a C long) or LE_DKEY_STR (the str itself); -1 for a
   key of any other kind (*pw NULL), the type of one not known promoted
   first; -2 on an error. */
static int
cdict_key(PsycoObject *po, vinfo_t *key, vinfo_t **pw)
{
    PyTypeObject *tp;
    int kind;
    *pw = NULL;
    if (PsycoLong_IsId(key))
        return -1;
    tp = Psyco_NeedType(po, key);
    if (tp == NULL)
        return -2;
    if (tp == &PyUnicode_Type) {
        if (!PsycoUnicode_ForceKey(po, key))
            return -2;
        vinfo_incref(key);
        *pw = key;
        return LE_DKEY_STR;
    }
    if (tp != &PyLong_Type)
        return -1;
    kind = PsycoCompact_RawKind(po, key, pw);
    if (kind < 0)
        return -2;
    if (kind == LE_SLOT_INT)
        return LE_DKEY_INT;
    vinfo_xdecref(*pw, po);
    *pw = NULL;
    return -1;
}

/* The first probe of compact.c:dict_slot, inline: for an int key, or a
   str constant (its hash known), compared by identity. The pointer to
   the value word where the entry it finds holds key; 0 where it finds
   none; VINFO_OK where le_dict_find must look further (or can't say: an
   int key of -1, whose hash isn't itself). A new reference. */
static vinfo_t *
cdict_probe(PsycoObject *po, vinfo_t *d, int kind, vinfo_t *kw)
{
    vinfo_t *hash, *mask, *i, *indices, *ix, *at, *entries, *w, *r;
    condition_code_t cc;
    if (is_compiletime(kw->source)) {
        long k = CompileTime_Get(kw->source)->value;
        Py_hash_t h = kind == LE_DKEY_INT ? le_long_hash(k)
                                          : PyObject_Hash((PyObject *)k);
        if (h == -1) {
            PyErr_Clear();
            return VINFO_OK;
        }
        hash = vinfo_new(CompileTime_New((long)h));
    }
    else {
        if (kind != LE_DKEY_INT)
            return VINFO_OK;
        cc = integer_cmp_i(po, kw, -1, Py_EQ);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc))
            return VINFO_OK;
        vinfo_incref(kw);
        hash = kw;
    }
    mask = cdict_field(po, d, CDICT_MASK);
    i = mask == NULL ? NULL : integer_and(po, hash, mask);
    vinfo_decref(hash, po);
    vinfo_xdecref(mask, po);
    if (i == NULL)
        return NULL;
    indices = cdict_field(po, d, CDICT_INDICES);
    ix = indices == NULL ? NULL
                         : psyco_get_field_array(po, indices, CDICT_index, i);
    vinfo_xdecref(indices, po);
    vinfo_decref(i, po);
    if (ix == NULL)
        return NULL;
    r = NULL;
    cc = integer_cmp_i(po, ix, -1, Py_EQ);
    if (cc == CC_ERROR)
        goto out;
    if (runtime_condition_f(po, cc)) {
        r = psyco_vi_Zero();
        goto out;
    }
    cc = integer_cmp_i(po, ix, 0, Py_LT);
    if (cc == CC_ERROR)
        goto out;
    if (runtime_condition_f(po, cc)) {
        r = VINFO_OK;
        goto out;
    }
    assert_nonneg(ix);
    /* entry ix's key, then the address of its value */
    at = integer_add(po, ix, ix, false);
    w = at == NULL ? NULL : integer_add(po, at, ix, false);
    vinfo_xdecref(at, po);
    at = w == NULL ? NULL : integer_add_i(po, w, 1, false);
    vinfo_xdecref(w, po);
    entries = at == NULL ? NULL : cdict_field(po, d, CDICT_ENTRIES);
    w = entries == NULL ? NULL
                        : psyco_get_field_array(po, entries, CDICT_word, at);
    cc = w == NULL ? CC_ERROR : integer_cmp(po, w, kw, Py_EQ);
    vinfo_xdecref(w, po);
    if (cc != CC_ERROR) {
        if (runtime_condition_t(po, cc)) {
            vinfo_t *three = vinfo_new(CompileTime_New(3));
            vinfo_t *off = integer_lshift(po, at, three);
            vinfo_decref(three, po);
            r = off == NULL ? NULL : integer_add(po, entries, off, false);
            vinfo_xdecref(off, po);
            if (r != NULL) {
                w = integer_add_i(po, r, sizeof(uintptr_t), false);
                vinfo_decref(r, po);
                r = w;
            }
        }
        else
            r = VINFO_OK;
    }
    vinfo_xdecref(entries, po);
    vinfo_xdecref(at, po);
out:
    vinfo_decref(ix, po);
    return r;
}

/* the word of the value of key (word 'kw', of kind 'kind') in checked
   compact dict d of layout l, or 0 where d doesn't hold it: known so at
   compile time where d holds no key of that kind, as an int is never
   equal to a str. A new reference. */
static vinfo_t *
cdict_find(PsycoObject *po, vinfo_t *d, le_layout_t *l, int kind, vinfo_t *kw)
{
    vinfo_t *r;
    if (LE_DICT_KEY(l) != kind)
        return psyco_vi_Zero();
    r = cdict_probe(po, d, kind, kw);
    if (r != VINFO_OK)
        return r;
    return psyco_generic_call(po, le_dict_find,
                              CfReturnTypePtr | CfNoPython | CfNoBlock, "vv",
                              d->array->items[iCOMPACT_BLOCK], kw);
}

/* the value word w (borrowed) of a dict of layout l holds, a new
   reference */
static vinfo_t *
cdict_value(PsycoObject *po, le_layout_t *l, vinfo_t *w)
{
    int kind = LE_DICT_VALUE(l);
    if (kind == LE_LIST_INT || kind == LE_LIST_FLOAT) {
        vinfo_incref(w);
        return PsycoCompact_RawValue(w, kind);
    }
    return PsycoCompact_Value(po, w);
}

/* the value at the value word pointer p (not 0) of a dict of layout l, a
   new reference */
static vinfo_t *
cdict_read(PsycoObject *po, le_layout_t *l, vinfo_t *p)
{
    vinfo_t *w = psyco_get_field_offset(po, p, CDICT_word, 0), *r;
    if (w == NULL)
        return NULL;
    r = cdict_value(po, l, w);
    vinfo_decref(w, po);
    return r;
}

/* Where d is compact: 1 with *pl its layout and *pkind and *pkw key's
   kind and word (a new reference); 0 where it isn't or key is of no kind
   it keeps, d then left as it is or real; -1 on an error. */
static int
cdict_ready(PsycoObject *po, vinfo_t *d, vinfo_t *key, le_layout_t **pl,
            int *pkind, vinfo_t **pkw)
{
    int r;
    if (!PsycoInstance_IsCompact(d))
        return 0;
    *pkind = cdict_key(po, key, pkw);
    if (*pkind == -2)
        return -1;
    if (*pkind == -1)
        return 0;
    r = PsycoCompact_Check(po, d, pl);
    if (r != 1)
        vinfo_decref(*pkw, po);
    return r;
}

static void
key_error(PsycoObject *po, vinfo_t *key)
{
    /* an int or a str: no tuple, so KeyError(key) as _PyErr_SetKeyError
       makes it */
    vinfo_incref(key);
    PycException_SetVInfo(po, PyExc_KeyError, key);
}

/* d[key] of compact dict d, 0 where d isn't compact or can't keep key
   (d may then be real); 'dflt' NULL for a KeyError where absent, else the
   value then; NULL on an error */
static vinfo_t *
cdict_get(PsycoObject *po, vinfo_t *d, vinfo_t *key, vinfo_t *dflt)
{
    le_layout_t *l;
    int kind;
    vinfo_t *kw, *p, *r = NULL;
    condition_code_t cc;
    switch (cdict_ready(po, d, key, &l, &kind, &kw)) {
        case 1:
            break;
        case 0:
            return VINFO_OK;
        default:
            return NULL;
    }
    p = cdict_find(po, d, l, kind, kw);
    vinfo_decref(kw, po);
    if (p == NULL)
        return NULL;
    cc = integer_non_null(po, p);
    if (cc != CC_ERROR) {
        if (runtime_condition_t(po, cc))
            r = cdict_read(po, l, p);
        else if (dflt != NULL) {
            vinfo_incref(dflt);
            r = dflt;
        }
        else
            key_error(po, key);
    }
    vinfo_decref(p, po);
    return r;
}

/* the word to store for 'value', of *pkind (a list item's kind), before
   d's check, as making it compact or real may run code; NULL on an error */
static vinfo_t *
cdict_value_word(PsycoObject *po, vinfo_t *value, int *pkind)
{
    vinfo_t *w;
    *pkind = PsycoCompact_RawKind(po, value, &w);
    if (*pkind < 0)
        return NULL;
    return *pkind == LE_LIST_OBJECT ? PsycoCompact_Word(po, value) : w;
}

static int
cdict_store(PsycoObject *po, vinfo_t *d, vinfo_t *key, vinfo_t *value);

/* d.setdefault(key, dflt) of compact dict d: the value where key is
   there, else dflt, stored; VINFO_OK as cdict_get's; NULL on an error */
static vinfo_t *
cdict_setdefault(PsycoObject *po, vinfo_t *d, vinfo_t *key, vinfo_t *dflt)
{
    le_layout_t *l;
    int kind;
    vinfo_t *kw, *p, *r = NULL;
    condition_code_t cc;
    switch (cdict_ready(po, d, key, &l, &kind, &kw)) {
        case 1:
            break;
        case 0:
            return VINFO_OK;
        default:
            return NULL;
    }
    p = cdict_find(po, d, l, kind, kw);
    vinfo_decref(kw, po);
    if (p == NULL)
        return NULL;
    cc = integer_non_null(po, p);
    if (cc != CC_ERROR && runtime_condition_t(po, cc)) {
        r = cdict_read(po, l, p);
        vinfo_decref(p, po);
        return r;
    }
    vinfo_decref(p, po);
    if (cc == CC_ERROR)
        return NULL;
    switch (cdict_store(po, d, key, dflt)) {
        case 1:
            vinfo_incref(dflt);
            return dflt;
        case 0:
            return VINFO_OK;
        default:
            return NULL;
    }
}

/* value word w stored over old: w counted, the reference old held
   dropped */
static void
cimpl_value_relink(uintptr_t w, uintptr_t old)
{
    le_compact_link(w);
    if (old & LE_COMPACT_TAG)
        le_compact_unlink(old);
    else
        Py_DECREF((PyObject *)old);
}

/* d[key] = value where d is compact and keeps key: 1; 0 where it isn't
   or can't keep key, d then left as it is or real; -1 on an error. The
   key's type is promoted first, before any code is emitted: a promotion
   compiles the instruction again. */
static int
cdict_store(PsycoObject *po, vinfo_t *d, vinfo_t *key, vinfo_t *value)
{
    le_layout_t *l, *to;
    int kind, vkind, now, tov, r;
    vinfo_t *kw, *vw, *p;
    if (!PsycoInstance_IsCompact(d))
        return 0;
    if (Psyco_NeedType(po, key) == NULL)
        return -1;
    vw = cdict_value_word(po, value, &vkind);
    if (vw == NULL)
        return -1;
    r = cdict_ready(po, d, key, &l, &kind, &kw);
    if (r != 1) {
        vinfo_decref(vw, po);
        return r;
    }
    now = LE_DICT_KEY(l);
    if (now != LE_DKEY_EMPTY && now != kind) {
        /* keys of two kinds: real */
        vinfo_decref(kw, po);
        vinfo_decref(vw, po);
        return 0;
    }
    now = LE_DICT_VALUE(l);
    tov = now == vkind || now == LE_LIST_EMPTY ? vkind : LE_LIST_OBJECT;
    to = le_dict_layouts[kind * LE_DICT_VALUES + tov];
    r = -1;
    if (to != l) {
        if (psyco_generic_call(
                po, le_dict_widen, CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                "vl", d->array->items[iCOMPACT_BLOCK], (long)to) == NULL)
            goto out;
        vinfo_setitem(
            po, d, iCOMPACT_LAYOUT,
            vinfo_new(CompileTime_NewSk(sk_new((long)to, SkFlagFixed))));
    }
    if (tov == LE_LIST_OBJECT && vkind != LE_LIST_OBJECT) {
        vinfo_decref(vw, po);
        vw = PsycoCompact_Word(po, value);
        if (vw == NULL)
            goto out;
    }
    if (tov == LE_LIST_OBJECT && !PsycoInstance_IsCompact(value))
        consume_reference(po, vw);
    if (tov == LE_LIST_OBJECT)
        po->pr.unlinked = 1;
    p = cdict_probe(po, d, kind, kw);
    if (p == NULL)
        goto out;
    if (p != VINFO_OK && !psyco_knowntobe(p, 0)) {
        /* over the value it holds */
        vinfo_t *old = tov == LE_LIST_OBJECT
                           ? psyco_get_field_offset(po, p, CDICT_word, 0)
                           : NULL;
        bool ok = (tov != LE_LIST_OBJECT || old != NULL) &&
                  psyco_put_field_offset(po, p, CDICT_word, 0, vw);
        ok = ok &&
             (old == NULL || psyco_generic_call(po, cimpl_value_relink,
                                                CfNoReturnValue | CfNoPython,
                                                "vv", vw, old) != NULL);
        vinfo_xdecref(old, po);
        vinfo_decref(p, po);
        if (ok)
            r = 1;
        goto out;
    }
    if (p != VINFO_OK)
        vinfo_decref(p, po);
    if (psyco_generic_call(po, le_dict_store,
                           CfCommonIntZeroOk | CfNoPython | CfNoBlock, "vvv",
                           d->array->items[iCOMPACT_BLOCK], kw, vw) != NULL)
        r = 1;
out:
    vinfo_decref(kw, po);
    if (vw != NULL)
        PsycoCompact_WordRelease(po, vw);
    return r;
}

/* del d[key] where d is compact and keeps key: 1; 0 as cdict_store; -1
   on an error, a KeyError where absent */
static int
cdict_delete(PsycoObject *po, vinfo_t *d, vinfo_t *key)
{
    le_layout_t *l;
    int kind, r;
    vinfo_t *kw, *done;
    condition_code_t cc;
    r = cdict_ready(po, d, key, &l, &kind, &kw);
    if (r != 1)
        return r;
    if (LE_DICT_KEY(l) != kind) {
        vinfo_decref(kw, po);
        key_error(po, key);
        return -1;
    }
    done = psyco_generic_call(po, le_dict_delete,
                              CfReturnTypeInt | CfNoPython | CfNoBlock, "vv",
                              d->array->items[iCOMPACT_BLOCK], kw);
    vinfo_decref(kw, po);
    if (done == NULL)
        return -1;
    po->pr.unlinked = 1;
    cc = integer_non_null(po, done);
    vinfo_decref(done, po);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_t(po, cc))
        return 1;
    key_error(po, key);
    return -1;
}

/* key in d where d is compact and keeps key: the 0 or 1 word; VINFO_OK
   as cdict_get's; NULL on an error */
static vinfo_t *
cdict_contains(PsycoObject *po, vinfo_t *d, vinfo_t *key)
{
    le_layout_t *l;
    int kind;
    vinfo_t *kw, *p, *r;
    condition_code_t cc;
    switch (cdict_ready(po, d, key, &l, &kind, &kw)) {
        case 1:
            break;
        case 0:
            return VINFO_OK;
        default:
            return NULL;
    }
    p = cdict_find(po, d, l, kind, kw);
    vinfo_decref(kw, po);
    if (p == NULL)
        return NULL;
    cc = integer_non_null(po, p);
    r = cc == CC_ERROR ? NULL : psyco_vinfo_condition(po, cc);
    vinfo_decref(p, po);
    return r;
}

/* len(d) of compact d: its count; VINFO_OK where C code made it real */
static vinfo_t *
cdict_len(PsycoObject *po, vinfo_t *d)
{
    vinfo_t *used;
    switch (PsycoCompact_Check(po, d, NULL)) {
        case 1:
            used = cdict_field(po, d, CDICT_USED);
            if (used != NULL)
                assert_nonneg(used);
            return used;
        case 0:
            return VINFO_OK;
        default:
            return NULL;
    }
}

/*** Iterators over compact dicts and their views ***/

/* A virtual view of a compact dict: d.keys(), d.values() or d.items(),
   made real as that method of the real dict. */
#define iDICTVIEW_DICT (iOB_TYPE + 1)
#define DICTVIEW_TOTAL (iOB_TYPE + 2)
static source_virtual_t psyco_computed_dictview;

/* A virtual iterator over one: dictiterobject's fields (the dict, or 0
   once exhausted; its size as the iterator was made; the next entry; the
   items left). Made real, it is the real dict's iterator of that kind in
   that state, at the position of the items it gave: the real dict's
   entries have no holes. Compiled code falls back to it where the dict
   was made real or changed size (the RuntimeError is then CPython's
   own). */
typedef struct {
    PyObject_HEAD PyDictObject *di_dict;
    Py_ssize_t di_used;
    Py_ssize_t di_pos;
    PyObject *di_result;
    Py_ssize_t len;
} le_dictiter_t;
#define iDICTITER_DICT (iOB_TYPE + 1)
#define iDICTITER_USED (iOB_TYPE + 2)
#define iDICTITER_POS (iOB_TYPE + 3)
#define iDICTITER_LEN (iOB_TYPE + 4)
#define DICTITER_TOTAL (iOB_TYPE + 5)
static source_virtual_t psyco_computed_dictiter;

/* whether dictiterobject is le_dictiter_t, and whether an iterator that
   finds an entry more than the dict had raises (both checked at
   start-up); the views' methods, by kind (0 keys, 1 values, 2 items) */
static bool dictiter_known = false, keys_changed_raises = false;
static PyCFunction view_methods[3];
static PyTypeObject *view_types[3] = {&PyDictKeys_Type, &PyDictValues_Type,
                                      &PyDictItems_Type};
static PyTypeObject *iter_types[3] = {
    &PyDictIterKey_Type, &PyDictIterValue_Type, &PyDictIterItem_Type};

static int
iter_kind(PyTypeObject *tp)
{
    int k;
    for (k = 0; k < 3; k++)
        if (iter_types[k] == tp || view_types[k] == tp)
            return k;
    return -1;
}

static PyObject *
cimpl_dictview(PyObject *d, long kind)
{
    return view_methods[kind](d, NULL);
}

static bool
compute_dictview(PsycoObject *po, vinfo_t *v)
{
    int kind = iter_kind(Psyco_KnownType(v));
    vinfo_t *newobj = psyco_generic_call(
        po, cimpl_dictview, CfCommonNewRefPyObject | CfNoPython, "vl",
        v->array->items[iDICTVIEW_DICT], (long)kind);
    if (newobj == NULL)
        return false;
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_move(po, v, newobj);
    return true;
}

/* iter() of the real dict's view of 'kind' (or of the dict, for keys) at
   an iterator's state */
static PyObject *
cimpl_dictiter_at(PyObject *d, long kind, Py_ssize_t used, Py_ssize_t len)
{
    PyObject *it, *view = kind == 0 ? d : view_methods[kind](d, NULL);
    if (view == NULL)
        return NULL;
    it = PyObject_GetIter(view);
    if (kind != 0)
        Py_DECREF(view);
    if (it != NULL) {
        le_dictiter_t *di = (le_dictiter_t *)it;
        di->di_used = used;
        di->di_pos = used - len;
        di->len = len;
    }
    return it;
}

/* an exhausted dict iterator of 'kind', as dictiter_iternext* leave it */
static PyObject *
cimpl_dictiter_exhausted(long kind)
{
    PyObject *empty = PyDict_New(), *it;
    if (empty == NULL)
        return NULL;
    it = cimpl_dictiter_at(empty, kind, 0, 0);
    Py_DECREF(empty);
    if (it != NULL)
        Py_CLEAR(((le_dictiter_t *)it)->di_dict);
    return it;
}

static bool
compute_dictiter(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *d = v->array->items[iDICTITER_DICT], *newobj;
    long kind = iter_kind(Psyco_KnownType(v));
    if (psyco_knowntobe(d, 0))
        newobj = psyco_generic_call(po, cimpl_dictiter_exhausted,
                                    CfCommonNewRefPyObject, "l", kind);
    else
        newobj = psyco_generic_call(
            po, cimpl_dictiter_at, CfCommonNewRefPyObject, "vlvv", d, kind,
            v->array->items[iDICTITER_USED], v->array->items[iDICTITER_LEN]);
    if (newobj == NULL)
        return false;
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_move(po, v, newobj);
    return true;
}

/* a virtual iterator of 'kind' over compact dict d, or VINFO_OK where C
   code made d real */
static vinfo_t *
cdict_iter(PsycoObject *po, vinfo_t *d, int kind)
{
    vinfo_t *it, *used, *zero;
    if (!dictiter_known)
        return VINFO_OK;
    switch (PsycoCompact_Check(po, d, NULL)) {
        case 1:
            break;
        case 0:
            return VINFO_OK;
        default:
            return NULL;
    }
    used = cdict_field(po, d, CDICT_USED);
    if (used == NULL)
        return NULL;
    it = vinfo_new(VirtualTime_New(&psyco_computed_dictiter));
    it->array = array_new(DICTITER_TOTAL);
    it->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)iter_types[kind]));
    vinfo_incref(d);
    it->array->items[iDICTITER_DICT] = d;
    vinfo_incref(used);
    it->array->items[iDICTITER_USED] = used;
    it->array->items[iDICTITER_LEN] = used;
    /* run-time at once, so that the loop isn't specialised on it */
    zero = psyco_vi_Zero();
    it->array->items[iDICTITER_POS] = make_runtime_copy(po, zero);
    vinfo_decref(zero, po);
    return it;
}

/* dict's tp_iter */
static vinfo_t *
pdict_iter(PsycoObject *po, vinfo_t *d)
{
    if (PsycoInstance_IsCompact(d)) {
        vinfo_t *r = cdict_iter(po, d, 0);
        if (r != VINFO_OK)
            return r;
    }
    return psyco_generic_call(po, PyDict_Type.tp_iter, CfCommonNewRefPyObject,
                              "v", d);
}

/* d.keys(), d.values() and d.items() */
static vinfo_t *
cdict_view(PsycoObject *po, vinfo_t *d, int kind)
{
    vinfo_t *v;
    if (!dictiter_known || !PsycoInstance_IsCompact(d))
        return psyco_generic_call(po, view_methods[kind],
                                  CfCommonNewRefPyObject, "vl", d, 0L);
    v = vinfo_new(VirtualTime_New(&psyco_computed_dictview));
    v->array = array_new(DICTVIEW_TOTAL);
    v->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)view_types[kind]));
    vinfo_incref(d);
    v->array->items[iDICTVIEW_DICT] = d;
    return v;
}

static vinfo_t *
pdict_keys(PsycoObject *po, vinfo_t *d, vinfo_t *noarg)
{
    return cdict_view(po, d, 0);
}

static vinfo_t *
pdict_values(PsycoObject *po, vinfo_t *d, vinfo_t *noarg)
{
    return cdict_view(po, d, 1);
}

static vinfo_t *
pdict_items(PsycoObject *po, vinfo_t *d, vinfo_t *noarg)
{
    return cdict_view(po, d, 2);
}

/* the views' tp_iter */
static vinfo_t *
pdictview_iter(PsycoObject *po, vinfo_t *v)
{
    int kind = iter_kind(Psyco_KnownType(v));
    if (v->source == VirtualTime_New(&psyco_computed_dictview) &&
        PsycoInstance_IsCompact(v->array->items[iDICTVIEW_DICT])) {
        vinfo_t *r = cdict_iter(po, v->array->items[iDICTVIEW_DICT], kind);
        if (r != VINFO_OK)
            return r;
    }
    return psyco_generic_call(po, view_types[kind]->tp_iter,
                              CfCommonNewRefPyObject, "v", v);
}

static vinfo_t *
dictiter_stop(PsycoObject *po, vinfo_t *it)
{
    vinfo_setitem(po, it, iDICTITER_DICT, psyco_vi_Zero());
    PycException_SetVInfo(po, PyExc_StopIteration, psyco_vi_None());
    return NULL;
}

/* word k (CDICT_ENTRY_WORDS) of entry i of checked compact dict d */
static vinfo_t *
cdict_entry_word(PsycoObject *po, vinfo_t *d, vinfo_t *i, int k)
{
    vinfo_t *entries, *at, *at2, *w;
    at = integer_add(po, i, i, false);
    at2 = at == NULL ? NULL : integer_add(po, at, i, false);
    vinfo_xdecref(at, po);
    if (at2 == NULL)
        return NULL;
    at = integer_add_i(po, at2, k, false);
    vinfo_decref(at2, po);
    if (at == NULL)
        return NULL;
    entries = cdict_field(po, d, CDICT_ENTRIES);
    w = entries == NULL ? NULL
                        : psyco_get_field_array(po, entries, CDICT_word, at);
    vinfo_xdecref(entries, po);
    vinfo_decref(at, po);
    return w;
}

/* dictiter_iternextkey, _iternextvalue and _iternextitem */
static vinfo_t *
pdictiter_next(PsycoObject *po, vinfo_t *it)
{
    vinfo_t *d, *used, *i, *next, *left, *r = NULL, *kw, *vw;
    le_layout_t *l;
    int kind = iter_kind(Psyco_KnownType(it));
    condition_code_t cc;
    if (it->source != VirtualTime_New(&psyco_computed_dictiter))
        goto real;
    d = it->array->items[iDICTITER_DICT];
    if (psyco_knowntobe(d, 0)) {
        PycException_SetVInfo(po, PyExc_StopIteration, psyco_vi_None());
        return NULL;
    }
    if (!PsycoInstance_IsCompact(d))
        goto real;
    switch (PsycoCompact_Check(po, d, &l)) {
        case 1:
            break;
        case 0:
            goto real;
        default:
            return NULL;
    }
    used = cdict_field(po, d, CDICT_USED);
    cc = used == NULL
             ? CC_ERROR
             : integer_cmp(po, used, it->array->items[iDICTITER_USED], Py_NE);
    vinfo_xdecref(used, po);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc))
        goto real;
    i = psyco_generic_call(
        po, le_dict_next, CfReturnTypeLong | CfNoPython | CfNoBlock, "vv",
        d->array->items[iCOMPACT_BLOCK], it->array->items[iDICTITER_POS]);
    if (i == NULL)
        return NULL;
    cc = integer_cmp_i(po, i, 0, Py_LT);
    if (cc == CC_ERROR) {
        vinfo_decref(i, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(i, po);
        return dictiter_stop(po, it);
    }
    assert_nonneg(i);
    if (keys_changed_raises) {
        /* an entry more than the dict had as the iterator was made */
        cc = integer_cmp_i(po, it->array->items[iDICTITER_LEN], 0, Py_EQ);
        if (cc == CC_ERROR) {
            vinfo_decref(i, po);
            return NULL;
        }
        if (runtime_condition_f(po, cc)) {
            vinfo_decref(i, po);
            vinfo_setitem(po, it, iDICTITER_DICT, psyco_vi_Zero());
            PycException_SetString(po, PyExc_RuntimeError,
                                   "dictionary keys changed during iteration");
            return NULL;
        }
    }
    kw = kind == 1 ? NULL : cdict_entry_word(po, d, i, 1);
    vw = kind == 0 ? NULL : cdict_entry_word(po, d, i, 2);
    if ((kind != 1 && kw == NULL) || (kind != 0 && vw == NULL))
        goto done;
    if (kind != 1) {
        vinfo_t *k =
            LE_DICT_KEY(l) == LE_DKEY_INT
                ? (vinfo_incref(kw), PsycoCompact_RawValue(kw, LE_SLOT_INT))
                : PsycoCompact_Value(po, kw);
        vinfo_decref(kw, po);
        kw = k;
        if (kw == NULL)
            goto done;
    }
    if (kind != 0) {
        vinfo_t *v = cdict_value(po, l, vw);
        vinfo_decref(vw, po);
        vw = v;
        if (vw == NULL)
            goto done;
    }
    if (kind == 2) {
        vinfo_t *pair[2] = {kw, vw};
        r = PsycoTuple_New(2, pair);
    }
    else {
        r = kind == 0 ? kw : vw;
        vinfo_incref(r);
    }
    next = integer_add_i(po, i, 1, false);
    left = next == NULL
               ? NULL
               : integer_add_i(po, it->array->items[iDICTITER_LEN], -1, false);
    if (left == NULL) {
        vinfo_xdecref(next, po);
        vinfo_decref(r, po);
        r = NULL;
        goto done;
    }
    vinfo_setitem(po, it, iDICTITER_POS, next);
    vinfo_setitem(po, it, iDICTITER_LEN, left);
done:
    vinfo_xdecref(kw, po);
    vinfo_xdecref(vw, po);
    vinfo_decref(i, po);
    return r;
real:
    return psyco_generic_call(po, iter_types[kind]->tp_iternext,
                              CfCommonIterNext, "v", it);
}

/* whether the iterators' layout is le_dictiter_t's; then whether one
   raises where its dict lost a key and gained another */
static bool
dictiter_layout_matches(void)
{
    PyObject *d = PyDict_New(), *one = PyLong_FromLong(1), *two = NULL;
    PyObject *it = NULL, *k;
    bool ok = d != NULL && one != NULL && PyDict_SetItem(d, one, one) == 0 &&
              (it = PyObject_GetIter(d)) != NULL &&
              Py_TYPE(it) == &PyDictIterKey_Type;
    if (ok) {
        le_dictiter_t *di = (le_dictiter_t *)it;
        ok = di->di_dict == (PyDictObject *)d && di->di_used == 1 &&
             di->di_pos == 0 && di->di_result == NULL && di->len == 1;
    }
    if (ok) {
        k = PyIter_Next(it);
        Py_XDECREF(k);
        two = PyLong_FromLong(2);
        ok = k != NULL && two != NULL && PyDict_DelItem(d, one) == 0 &&
             PyDict_SetItem(d, two, two) == 0;
    }
    if (ok) {
        k = PyIter_Next(it);
        Py_XDECREF(k);
        keys_changed_raises =
            k == NULL && PyErr_ExceptionMatches(PyExc_RuntimeError);
        ok = keys_changed_raises || k != NULL;
    }
    Py_XDECREF(it);
    Py_XDECREF(one);
    Py_XDECREF(two);
    Py_XDECREF(d);
    PyErr_Clear();
    return ok;
}

static void
cdict_init(void)
{
    static const char *names[3] = {"keys", "values", "items"};
    int k;
    le_compact_dict_init();
    if (le_dict_layouts[0] == NULL)
        return;
    for (k = 0; k < 3; k++) {
        PyObject *m =
            PyDict_GetItemString(le_type_dict(&PyDict_Type), names[k]);
        if (m == NULL || Py_TYPE(m) != &PyMethodDescr_Type ||
            ((PyMethodDescrObject *)m)->d_method->ml_flags != METH_NOARGS)
            return;
        view_methods[k] = ((PyMethodDescrObject *)m)->d_method->ml_meth;
    }
    dictiter_known = dictiter_layout_matches();
    if (!dictiter_known)
        return;
    Psyco_DefineMeta(PyDict_Type.tp_iter, pdict_iter);
    Psyco_DefineMethodFn(&PyDict_Type, "keys", METH_NOARGS, pdict_keys);
    Psyco_DefineMethodFn(&PyDict_Type, "values", METH_NOARGS, pdict_values);
    Psyco_DefineMethodFn(&PyDict_Type, "items", METH_NOARGS, pdict_items);
    for (k = 0; k < 3; k++) {
        Psyco_DefineMeta(view_types[k]->tp_iter, pdictview_iter);
        Psyco_DefineMeta(iter_types[k]->tp_iternext, pdictiter_next);
    }
    INIT_SVIRTUAL_NOCALL(psyco_computed_dictview, compute_dictview, 1);
    INIT_SVIRTUAL_NOCALL(psyco_computed_dictiter, compute_dictiter, 1);
}

DEFINEFN
bool
PsycoDict_SetItem(PsycoObject *po, vinfo_t *d, vinfo_t *key, vinfo_t *value)
{
    switch (cdict_store(po, d, key, value)) {
        case 1:
            return true;
        case 0:
            return psyco_generic_call(po, PyDict_SetItem, CfCommonIntZeroOk,
                                      "vvv", d, key, value) != NULL;
        default:
            return false;
    }
}

/* the dict slots and methods translated from dictobject.c */
/* the C functions, for the fallbacks: set by the registration */
static PyCFunction cfunc_dict_get;
static PyCFunction cfunc_dict_setdefault;

/* dictobject.c's macros for the keys' layout, which it keeps to itself */
#define DKIX_EMPTY (-1)
#define DKIX_DUMMY (-2)
#define DKIX_ERROR (-3)
#define DK_SIZE(dk) le_dict_size((le_dictkeys_t *)(dk))
#define DK_MASK(dk) (DK_SIZE(dk) - 1)

static PyObject *
cimpl_dict_get_impl(PyDictObject *self, PyObject *key, PyObject *default_value)
{
#if LE_HAS_DICT_KEYS_KIND
    /* dict_get_impl's lookup, _Py_dict_lookup, is hidden */
    PyObject *val = PyDict_GetItemWithError((PyObject *)self, key);
    if (val == NULL) {
        if (PyErr_Occurred())
            return NULL;
        val = default_value;
    }
#else
    PyObject *val = NULL;
    Py_hash_t hash;
    Py_ssize_t ix;
    if (!PyUnicode_CheckExact(key) ||
        (hash = ((PyASCIIObject *)key)->hash) == -1) {
        hash = PyObject_Hash(key);
        if (hash == -1)
            return NULL;
    }
    ix = (self->ma_keys->dk_lookup)(self, key, hash, &val);
    if (ix == DKIX_ERROR)
        return NULL;
    if (ix == DKIX_EMPTY || val == NULL) {
        val = default_value;
    }
#endif
    Py_INCREF(val);
    return val;
}

static Py_ssize_t
cimpl_dictkeys_get_index(const PyDictKeysObject *keys, Py_ssize_t i)
{
    Py_ssize_t s = DK_SIZE(keys);
    Py_ssize_t ix;
    if (s <= 0xff) {
        const int8_t *indices = (const int8_t *)(keys->dk_indices);
        ix = indices[i];
    }
    else if (s <= 0xffff) {
        const int16_t *indices = (const int16_t *)(keys->dk_indices);
        ix = indices[i];
    }
    else if (s > 0xffffffff) {
        const int64_t *indices = (const int64_t *)(keys->dk_indices);
        ix = indices[i];
    }
    else {
        const int32_t *indices = (const int32_t *)(keys->dk_indices);
        ix = indices[i];
    }
    assert(ix >= DKIX_DUMMY);
    return ix;
}

static PyObject *
cimpl_dict_setdefault_impl(PyDictObject *self, PyObject *key,
                           PyObject *default_value)
{
    PyObject *val;
    val = PyDict_SetDefault((PyObject *)self, key, default_value);
    Py_XINCREF(val);
    return val;
}

static int
cimpl_unicode_eq_str_key(PyObject *aa, const le_strkey_t *bb)
{
    PyUnicodeObject *a = (PyUnicodeObject *)aa;
    const le_strkey_t *b = bb;
    if (PyUnicode_READY(a) == -1) {
        Py_UNREACHABLE();
    }
    if (PyUnicode_GET_LENGTH(a) != (b->length))
        return 0;
    if (PyUnicode_GET_LENGTH(a) == 0)
        return 1;
    if (PyUnicode_KIND(a) != PyUnicode_1BYTE_KIND)
        return 0;
    return memcmp(PyUnicode_1BYTE_DATA(a), (b->data),
                  PyUnicode_GET_LENGTH(a) * PyUnicode_KIND(a)) == 0;
}

static Py_ssize_t
cimpl_lookdict_unicode_str_key(PyDictObject *mp, const le_strkey_t *key,
                               Py_hash_t hash, PyObject **value_addr)
{
    le_dictkeys_t *dk = (le_dictkeys_t *)mp->ma_keys;
    size_t mask = DK_MASK(dk);
    size_t perturb = (size_t)hash;
    size_t i = (size_t)hash & mask;
    for (;;) {
        Py_ssize_t ix = cimpl_dictkeys_get_index(dk, i);
        if (ix == DKIX_EMPTY) {
            *value_addr = NULL;
            return DKIX_EMPTY;
        }
        if (ix >= 0) {
            PyObject **ep = le_dict_key_slot(dk, ix);
            if (le_dict_hash(dk, ix) == hash &&
                cimpl_unicode_eq_str_key(ep[0], key)) {
                *value_addr = ep[1];
                return ix;
            }
        }
        perturb >>= 5;
        i = mask & (i * 5 + perturb + 1);
    }
    Py_UNREACHABLE();
}

#if !LE_HAS_DICT_KEYS_KIND
static Py_ssize_t
cimpl_lookdict_unicode_nodummy_str_key(PyDictObject *mp,
                                       const le_strkey_t *key, Py_hash_t hash,
                                       PyObject **value_addr)
{
    le_dictkeys_t *dk = (le_dictkeys_t *)mp->ma_keys;
    size_t mask = DK_MASK(dk);
    size_t perturb = (size_t)hash;
    size_t i = (size_t)hash & mask;
    for (;;) {
        Py_ssize_t ix = cimpl_dictkeys_get_index(dk, i);
        if (ix == DKIX_EMPTY) {
            *value_addr = NULL;
            return DKIX_EMPTY;
        }
        PyObject **ep = le_dict_key_slot(dk, ix);
        if (le_dict_hash(dk, ix) == hash &&
            cimpl_unicode_eq_str_key(ep[0], key)) {
            *value_addr = ep[1];
            return ix;
        }
        perturb >>= 5;
        i = mask & (i * 5 + perturb + 1);
    }
    Py_UNREACHABLE();
}
#else
/* unicodekeys_lookup_unicode, for keys that are all exact str */
static Py_ssize_t
cimpl_lookdict_unicode(PyDictObject *mp, PyObject *key, Py_hash_t hash,
                       PyObject **value_addr)
{
    le_dictkeys_t *dk = (le_dictkeys_t *)mp->ma_keys;
    size_t mask = DK_MASK(dk);
    size_t perturb = (size_t)hash;
    size_t i = (size_t)hash & mask;
    for (;;) {
        Py_ssize_t ix = cimpl_dictkeys_get_index(dk, i);
        if (ix == DKIX_EMPTY) {
            *value_addr = NULL;
            return DKIX_EMPTY;
        }
        if (ix >= 0) {
            PyObject **ep = le_dict_key_slot(dk, ix);
            if (ep[0] == key ||
                (le_dict_hash(dk, ix) == hash && le_unicode_eq(ep[0], key))) {
                *value_addr = ep[1];
                return ix;
            }
        }
        perturb >>= 5;
        i = mask & (i * 5 + perturb + 1);
    }
    Py_UNREACHABLE();
}
#endif

static vinfo_t *
dict_get(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    int nargs;
    vinfo_t *default_value;
    vinfo_t *key;
    vinfo_t *return_value;
    nargs = PsycoTuple_Load(vargs);
    if ((nargs == 1 || nargs == 2) && PsycoInstance_IsCompact(self)) {
        default_value =
            nargs == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : psyco_vi_None();
        return_value =
            cdict_get(po, self, PsycoTuple_GET_ITEM(vargs, 0), default_value);
        if (nargs == 1)
            vinfo_decref(default_value, po);
        if (return_value != VINFO_OK)
            return return_value;
    }
    if (nargs < 1 || nargs > 2) {
        return PsycoCFunction_CallFast(po, cfunc_dict_get, METH_FASTCALL, self,
                                       vargs);
    }
    if (nargs == 1) {
        key = PsycoTuple_GET_ITEM(vargs, 0);
        default_value = psyco_vi_None();
        return_value =
            psyco_generic_call(po, cimpl_dict_get_impl, CfCommonNewRefPyObject,
                               "vvv", self, key, default_value);
        vinfo_decref(default_value, po);
        return return_value;
    }
    else {
        key = PsycoTuple_GET_ITEM(vargs, 0);
        default_value = PsycoTuple_GET_ITEM(vargs, 1);
        return psyco_generic_call(po, cimpl_dict_get_impl,
                                  CfCommonNewRefPyObject, "vvv", self, key,
                                  default_value);
    }
}

static vinfo_t *
dict_length(PsycoObject *po, vinfo_t *mp)
{
    if (PsycoInstance_IsCompact(mp)) {
        vinfo_t *r = cdict_len(po, mp);
        if (r != VINFO_OK)
            return r;
    }
    return psyco_get_field(po, mp, DICT_ma_used);
}

static vinfo_t *
dict_setdefault(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    int nargs;
    vinfo_t *default_value;
    vinfo_t *key;
    vinfo_t *return_value;
    nargs = PsycoTuple_Load(vargs);
    if ((nargs == 1 || nargs == 2) && PsycoInstance_IsCompact(self)) {
        default_value =
            nargs == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : psyco_vi_None();
        return_value = cdict_setdefault(
            po, self, PsycoTuple_GET_ITEM(vargs, 0), default_value);
        if (nargs == 1)
            vinfo_decref(default_value, po);
        if (return_value != VINFO_OK)
            return return_value;
    }
    if (nargs < 1 || nargs > 2) {
        return PsycoCFunction_CallFast(po, cfunc_dict_setdefault,
                                       METH_FASTCALL, self, vargs);
    }
    if (nargs == 1) {
        key = PsycoTuple_GET_ITEM(vargs, 0);
        default_value = psyco_vi_None();
        return_value = psyco_generic_call(po, cimpl_dict_setdefault_impl,
                                          CfCommonNewRefPyObject, "vvv", self,
                                          key, default_value);
        vinfo_decref(default_value, po);
        return return_value;
    }
    else {
        key = PsycoTuple_GET_ITEM(vargs, 0);
        default_value = PsycoTuple_GET_ITEM(vargs, 1);
        return_value = psyco_generic_call(po, cimpl_dict_setdefault_impl,
                                          CfCommonNewRefPyObject, "vvv", self,
                                          key, default_value);
        return return_value;
    }
}

/* The exact-str key probe of d[k], k in d and d[k] = v. A dict whose keys
   are all exact str looks a key up with lookdict_unicode or
   lookdict_unicode_nodummy (dk_lookup), or where keys have a kind,
   DICT_KEYS_UNICODE's unicodekeys_lookup_unicode, which compare by
   identity, hash and bytes, run no Python and cannot fail. The metas below
   take an exact dict and a key that may be a str; at run time, for an exact
   str key and one of those two lookups, the helpers call it directly with the
   str's own hash (PyObject_Hash computes and caches it if not yet known, as
   dictobject.c does), and otherwise CPython's own function, so a str
   subclass or a key with its own __eq__ anywhere in the dict takes
   CPython's path. A store over a key found is insertdict's own
   replacement; a new key is _PyDict_SetItem_KnownHash's. d.get is the
   translated meta's copy of dict_get_impl, which already calls dk_lookup
   with the cached hash (or PyDict_GetItemWithError, which does the same),
   except in a fused get then store. A view or a case map key is probed without
   being built (below); where it must be built, a case map is built with its
   hash (PsycoUnicode_ForceKey), which the probe then reads. */
#if !LE_HAS_DICT_KEYS_KIND
static dict_lookup_func lookdict_unicode_fn, lookdict_unicode_nodummy_fn;
#endif
static binaryfunc dict_subscript_fn;
static objobjargproc dict_ass_sub_fn;
static _PyCFunctionFast dict_get_fn;

/* ix (>= 0 found, DKIX_EMPTY not), or -2: CPython's function, or -3: an
   error */
static Py_ssize_t
str_probe(PyDictObject *mp, PyObject *key, Py_hash_t *phash, PyObject **pvalue)
{
#if LE_HAS_DICT_KEYS_KIND
    Py_hash_t hash;
    if (!PyUnicode_CheckExact(key) ||
        ((le_dictkeys_t *)mp->ma_keys)->dk_kind != DICT_KEYS_UNICODE)
        return -2;
#else
    dict_lookup_func f = mp->ma_keys->dk_lookup;
    Py_hash_t hash;
    if (!PyUnicode_CheckExact(key) ||
        (f != lookdict_unicode_nodummy_fn && f != lookdict_unicode_fn))
        return -2;
#endif
    hash = ((PyASCIIObject *)key)->hash;
    if (hash == -1 && (hash = PyObject_Hash(key)) == -1)
        return -3;
    *phash = hash;
#if LE_HAS_DICT_KEYS_KIND
    return cimpl_lookdict_unicode(mp, key, hash, pvalue);
#else
    return f(mp, key, hash, pvalue);
#endif
}

/* The slot the get of a fused get then store found (pycompiler.c:
   dict_str_fusion), good while 'mp' has these keys and this version tag:
   the tag names one state of one dict, so the slot is the one a new probe
   for the same key would find. Every such get writes it or clears it, and
   the key is held from the get to the store; any record that names the
   key at the store was therefore written while that key object was alive,
   for that key. Code run between the two (an operator's Python) may write
   its own, which the store then fails to match.
   A key not built is named by its root, start, length and map instead
   (start -1 for a key object): the root is held from the get to the
   store too, and equal parts are equal strings, so the same slot.
   Where dicts have no version tag, the key object the entry held stands
   for the tag: the entry holds it still only if no change took it out (a
   deleted entry's key is NULL, and a key put back goes into a new entry),
   and an entry of these keys holding that key is the slot a new probe
   finds. */
static struct {
    PyDictObject *mp;
    PyObject *key;
    Py_ssize_t start, len;
    long map;
    PyDictKeysObject *keys;
#if LE_HAS_DICT_VERSION_TAG
    uint64_t tag;
#else
    PyObject *held; /* the entry's key, borrowed: only compared */
#endif
    Py_ssize_t ix;
} probed;

static void
remember_parts(PyDictObject *mp, PyObject *key, Py_ssize_t start,
               Py_ssize_t len, long map, Py_ssize_t ix)
{
    probed.mp = mp;
    probed.key = key;
    probed.start = start;
    probed.len = len;
    probed.map = map;
    probed.keys = mp->ma_keys;
#if LE_HAS_DICT_VERSION_TAG
    probed.tag = mp->ma_version_tag;
#else
    probed.held = *le_dict_key_slot((le_dictkeys_t *)mp->ma_keys, ix);
#endif
    probed.ix = ix;
}

static void
remember(PyDictObject *mp, PyObject *key, Py_ssize_t ix)
{
    remember_parts(mp, key, -1, 0, 0, ix);
}

static bool
recorded(PyDictObject *mp, PyObject *key, Py_ssize_t start, Py_ssize_t len,
         long map)
{
    return probed.mp == mp && probed.key == key && probed.start == start &&
           (start < 0 || (probed.len == len && probed.map == map)) &&
           probed.keys == mp->ma_keys &&
#if LE_HAS_DICT_VERSION_TAG
           probed.tag == mp->ma_version_tag;
#else
           probed.ix < ((le_dictkeys_t *)mp->ma_keys)->dk_nentries &&
           *le_dict_key_slot((le_dictkeys_t *)mp->ma_keys, probed.ix) ==
               probed.held;
#endif
}

static void
cimpl_dictstr_forget(void)
{
    probed.mp = NULL;
}

/* _PyObject_GC_MAY_BE_TRACKED */
#define MAY_BE_TRACKED(o) \
    (PyObject_IS_GC(o) && (!PyTuple_CheckExact(o) || LE_GC_IS_TRACKED(o)))

/* insertdict's path for a key found at ix of a combined table of a dict
   no watcher watches; 'key' NULL for a key not built (a str, which the GC
   never tracks) */
static int
store_found(PyDictObject *mp, PyObject *key, Py_ssize_t ix, PyObject *value)
{
    PyObject **slot = le_dict_key_slot((le_dictkeys_t *)mp->ma_keys, ix) + 1;
    PyObject *old = *slot;
    Py_XINCREF(key);
    Py_INCREF(value);
    if (!LE_GC_IS_TRACKED(mp) &&
        ((key != NULL && MAY_BE_TRACKED(key)) || MAY_BE_TRACKED(value)))
        PyObject_GC_Track(mp);
    *slot = value;
#if LE_HAS_DICT_VERSION_TAG
    mp->ma_version_tag = le_dict_version += LE_DICT_VERSION_STEP;
#endif
    Py_XDECREF(old); /* may run any code */
    Py_XDECREF(key);
    return 0;
}

/* 'record': the get of a fused pair */
static PyObject *
cimpl_dictstr_getitem(PyDictObject *mp, PyObject *key, long record)
{
    PyObject *value;
    Py_hash_t hash;
    Py_ssize_t ix;
    if (record)
        probed.mp = NULL;
    ix = str_probe(mp, key, &hash, &value);
    if (ix == -2)
        return dict_subscript_fn((PyObject *)mp, key);
    if (ix == -3)
        return NULL;
    if (ix < 0) {
        _PyErr_SetKeyError(key); /* dict_subscript's KeyError */
        return NULL;
    }
    if (record)
        remember(mp, key, ix);
    Py_INCREF(value);
    return value;
}

/* d.get(k) (nargs 1) and d.get(k, x) (2), the get of a fused pair */
static PyObject *
cimpl_dictstr_get(PyDictObject *mp, PyObject *key, PyObject *dflt, long nargs)
{
    PyObject *value;
    Py_hash_t hash;
    Py_ssize_t ix;
    probed.mp = NULL;
    ix = str_probe(mp, key, &hash, &value);
    if (ix == -2) {
        PyObject *args[2] = {key, dflt};
        return dict_get_fn((PyObject *)mp, args, nargs);
    }
    if (ix == -3)
        return NULL;
    if (ix < 0)
        value = nargs == 2 ? dflt : Py_None;
    else
        remember(mp, key, ix);
    Py_INCREF(value);
    return value;
}

static int
cimpl_dictstr_contains(PyDictObject *mp, PyObject *key)
{
    PyObject *value;
    Py_hash_t hash;
    Py_ssize_t ix = str_probe(mp, key, &hash, &value);
    if (ix == -2)
        return PyDict_Contains((PyObject *)mp, key);
    if (ix == -3)
        return -1;
    return ix >= 0;
}

/* 'fused': the store of a fused pair */
static int
cimpl_dictstr_setitem(PyDictObject *mp, PyObject *key, PyObject *value,
                      long fused)
{
    PyObject *old;
    Py_hash_t hash;
    Py_ssize_t ix;
    if (le_dict_watched(mp)) {
        probed.mp = NULL;
        return PyDict_SetItem((PyObject *)mp, key, value);
    }
    if (fused) {
        if (recorded(mp, key, -1, 0, 0)) {
            probed.mp = NULL;
            return store_found(mp, key, probed.ix, value);
        }
        probed.mp = NULL;
    }
    ix = str_probe(mp, key, &hash, &old);
    if (ix == -2)
        return PyDict_SetItem((PyObject *)mp, key, value);
    if (ix == -3)
        return -1;
    if (ix < 0)
        return _PyDict_SetItem_KnownHash((PyObject *)mp, key, value, hash);
    return store_found(mp, key, ix, value);
}

/* ---- a key not built: a view or a case map (punicodeobject.c) ----

   d[k], k in d, d.get(k[, x]) and d[k] = v with k a view or a case map
   probe with its characters through the copies of
   lookdict_unicode and lookdict_unicode_nodummy, which are CPython's but
   for comparing and hashing those characters instead of an object's, so
   no key object is made. A key is built only where one must exist:
   inserted by a store, held by a KeyError, or where the probe can't be
   used (another lookup function, a root not compact ASCII, a case map
   too long for the buffer). There the helper returns 'key needed', having
   done nothing, and the compiled code takes a branch, made only when
   first taken (runtime_condition_f), that forces the key and calls the
   object-key helper. So the virtual becomes CPython's object wherever
   one exists, and the key a store inserts is the str any later use of
   the variable sees, as in CPython. */

/* 'key needed': a value no dict holds, as nothing else can reach it */
static PyObject key_needed = {.ob_refcnt = 1, .ob_type = &PyBaseObject_Type};

/* ix, DKIX_EMPTY, or -2: the key is needed */
static Py_ssize_t
key_probe(PyDictObject *mp, PyObject *root, Py_ssize_t start, Py_ssize_t len,
          long map, PyObject **pvalue)
{
    le_strkey_t k;
    Py_hash_t hash;
    char buf[LE_KEY_BUF];
#if LE_HAS_DICT_KEYS_KIND
    if (((le_dictkeys_t *)mp->ma_keys)->dk_kind != DICT_KEYS_UNICODE)
        return -2;
#else
    dict_lookup_func f = mp->ma_keys->dk_lookup;
    if (f != lookdict_unicode_nodummy_fn && f != lookdict_unicode_fn)
        return -2;
#endif
    if (!PsycoUnicode_KeyChars(&k, &hash, buf, root, start, len, map))
        return -2;
#if !LE_HAS_DICT_KEYS_KIND
    if (f == lookdict_unicode_nodummy_fn)
        return cimpl_lookdict_unicode_nodummy_str_key(mp, &k, hash, pvalue);
#endif
    return cimpl_lookdict_unicode_str_key(mp, &k, hash, pvalue);
}

static PyObject *
needed(void)
{
    Py_INCREF(&key_needed);
    return &key_needed;
}

/* d[k]; 'record': the get of a fused pair. A missing key's KeyError
   holds the key, so needs it. */
static PyObject *
cimpl_dictkey_getitem(PyDictObject *mp, PyObject *root, Py_ssize_t start,
                      Py_ssize_t len, long map, long record)
{
    PyObject *value;
    Py_ssize_t ix;
    if (record)
        probed.mp = NULL;
    ix = key_probe(mp, root, start, len, map, &value);
    if (ix < 0)
        return needed();
    if (record)
        remember_parts(mp, root, start, len, map, ix);
    Py_INCREF(value);
    return value;
}

/* d.get(k) (dflt None) and d.get(k, dflt); 'record': the get of a fused
   pair */
static PyObject *
cimpl_dictkey_get(PyDictObject *mp, PyObject *root, Py_ssize_t start,
                  Py_ssize_t len, long map, PyObject *dflt, long record)
{
    PyObject *value;
    Py_ssize_t ix;
    if (record)
        probed.mp = NULL;
    ix = key_probe(mp, root, start, len, map, &value);
    if (ix == -2)
        return needed();
    if (ix < 0)
        value = dflt;
    else if (record)
        remember_parts(mp, root, start, len, map, ix);
    Py_INCREF(value);
    return value;
}

/* 1 or 0, or 2: the key is needed */
static int
cimpl_dictkey_contains(PyDictObject *mp, PyObject *root, Py_ssize_t start,
                       Py_ssize_t len, long map)
{
    PyObject *value;
    Py_ssize_t ix = key_probe(mp, root, start, len, map, &value);
    return ix == -2 ? 2 : ix >= 0;
}

/* 0 stored over the key found, or 1: the key is needed (to insert it, or
   to store into a dict a watcher watches); 'fused': the store of a fused
   pair */
static int
cimpl_dictkey_setitem(PyDictObject *mp, PyObject *root, Py_ssize_t start,
                      Py_ssize_t len, long map, PyObject *value, long fused)
{
    PyObject *old;
    Py_ssize_t ix;
    if (le_dict_watched(mp)) {
        probed.mp = NULL;
        return 1;
    }
    if (fused) {
        if (recorded(mp, root, start, len, map)) {
            probed.mp = NULL;
            return store_found(mp, NULL, probed.ix, value);
        }
        probed.mp = NULL;
    }
    ix = key_probe(mp, root, start, len, map, &old);
    if (ix < 0)
        return 1;
    return store_found(mp, NULL, ix, value);
}

/* r, a helper's result, or NULL with *need set on the branch where it is
   'sentinel' (r released); NULL with *need false on an error */
static vinfo_t *
unless_needed(PsycoObject *po, vinfo_t *r, long sentinel, bool *need)
{
    condition_code_t cc;
    *need = false;
    if (r == NULL)
        return NULL;
    cc = integer_cmp_i(po, r, sentinel, Py_EQ);
    if (cc == CC_ERROR) {
        vinfo_decref(r, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(r, po);
        *need = true;
        return NULL;
    }
    return r;
}

#define PROBE_FLAGS (CfNoPython | CfNoBlock)

/* each: the probe of k, a view or a case map; NULL (or false) with *need
   set where the key must be built first */
static vinfo_t *
key_getitem(PsycoObject *po, vinfo_t *mp, vinfo_t *k, bool record, bool *need)
{
    vinfo_t *root, *start, *len;
    long map;
    PsycoUnicode_KeyParts(k, &root, &start, &len, &map);
    return unless_needed(
        po,
        psyco_generic_call(po, cimpl_dictkey_getitem,
                           CfCommonNewRefPyObjectNoError | PROBE_FLAGS,
                           "vvvvll", mp, root, start, len, map, (long)record),
        (long)&key_needed, need);
}

static vinfo_t *
key_get(PsycoObject *po, vinfo_t *mp, vinfo_t *k, vinfo_t *dflt, bool record,
        bool *need)
{
    vinfo_t *root, *start, *len, *r, *none = NULL;
    long map;
    PsycoUnicode_KeyParts(k, &root, &start, &len, &map);
    if (dflt == NULL)
        dflt = none = psyco_vi_None();
    r = psyco_generic_call(
        po, cimpl_dictkey_get, CfCommonNewRefPyObjectNoError | PROBE_FLAGS,
        "vvvvlvl", mp, root, start, len, map, dflt, (long)record);
    vinfo_xdecref(none, po);
    return unless_needed(po, r, (long)&key_needed, need);
}

static vinfo_t *
key_contains(PsycoObject *po, vinfo_t *mp, vinfo_t *k, bool *need)
{
    vinfo_t *root, *start, *len;
    long map;
    PsycoUnicode_KeyParts(k, &root, &start, &len, &map);
    return unless_needed(
        po,
        psyco_generic_call(po, cimpl_dictkey_contains,
                           CfReturnTypeInt | CfNotNegative | PROBE_FLAGS,
                           "vvvvl", mp, root, start, len, map),
        2, need);
}

static bool
key_setitem(PsycoObject *po, vinfo_t *mp, vinfo_t *k, vinfo_t *value,
            bool fused, bool *need)
{
    vinfo_t *root, *start, *len, *r;
    long map;
    PsycoUnicode_KeyParts(k, &root, &start, &len, &map);
    /* the old value's decref may run any code */
    r = unless_needed(
        po,
        psyco_generic_call(po, cimpl_dictkey_setitem,
                           CfReturnTypeInt | CfNotNegative, "vvvvlvl", mp,
                           root, start, len, map, value, (long)fused),
        1, need);
    vinfo_xdecref(r, po);
    return r != NULL;
}

static bool
not_built(vinfo_t *k)
{
    vinfo_t *root, *start, *len;
    long map;
    return PsycoUnicode_KeyParts(k, &root, &start, &len, &map);
}

DEFINEFN
bool
PsycoDict_StrKey(vinfo_t *mp, vinfo_t *key)
{
    PyTypeObject *tk = Psyco_KnownType(key);
    return dict_get_fn != NULL && Psyco_KnownType(mp) == &PyDict_Type &&
           !PsycoInstance_IsCompact(mp) &&
           (tk == NULL || tk == &PyUnicode_Type);
}

DEFINEFN
vinfo_t *
PsycoDict_StrGetItem(PsycoObject *po, vinfo_t *mp, vinfo_t *key, bool record)
{
    if (not_built(key)) {
        bool need;
        vinfo_t *r = key_getitem(po, mp, key, record, &need);
        if (!need)
            return r;
    }
    if (!PsycoUnicode_ForceKey(po, key))
        return NULL;
    return psyco_generic_call(po, cimpl_dictstr_getitem,
                              CfCommonNewRefPyObject, "vvl", mp, key,
                              (long)record);
}

DEFINEFN
vinfo_t *
PsycoDict_StrGet(PsycoObject *po, vinfo_t *mp, vinfo_t *key, vinfo_t *dflt)
{
    if (not_built(key)) {
        bool need;
        vinfo_t *r = key_get(po, mp, key, dflt, true, &need);
        if (!need)
            return r;
    }
    if (!PsycoUnicode_ForceKey(po, key))
        return NULL;
    if (dflt == NULL)
        return psyco_generic_call(po, cimpl_dictstr_get,
                                  CfCommonNewRefPyObject, "vvll", mp, key, 0L,
                                  1L);
    return psyco_generic_call(po, cimpl_dictstr_get, CfCommonNewRefPyObject,
                              "vvvl", mp, key, dflt, 2L);
}

DEFINEFN
bool
PsycoDict_StrSetItem(PsycoObject *po, vinfo_t *mp, vinfo_t *key,
                     vinfo_t *value, bool fused)
{
    if (not_built(key)) {
        bool need, ok = key_setitem(po, mp, key, value, fused, &need);
        if (!need)
            return ok;
        fused = false; /* the helper cleared the record */
    }
    if (!PsycoUnicode_ForceKey(po, key))
        return false;
    return psyco_generic_call(po, cimpl_dictstr_setitem, CfCommonIntZeroOk,
                              "vvvl", mp, key, value, (long)fused) != NULL;
}

DEFINEFN
bool
PsycoDict_StrForget(PsycoObject *po)
{
    return psyco_generic_call(po, cimpl_dictstr_forget,
                              CfNoReturnValue | CfNoPython | CfNoBlock,
                              "") != NULL;
}

static vinfo_t *
pdict_subscript(PsycoObject *po, vinfo_t *mp, vinfo_t *key)
{
    if (PsycoInstance_IsCompact(mp)) {
        vinfo_t *r = cdict_get(po, mp, key, NULL);
        if (r != VINFO_OK)
            return r;
    }
    if (!PsycoDict_StrKey(mp, key))
        return psyco_generic_call(po, dict_subscript_fn,
                                  CfCommonNewRefPyObject, "vv", mp, key);
    return PsycoDict_StrGetItem(po, mp, key, false);
}

static vinfo_t *
pdict_contains(PsycoObject *po, vinfo_t *mp, vinfo_t *key)
{
    if (PsycoInstance_IsCompact(mp)) {
        vinfo_t *r = cdict_contains(po, mp, key);
        if (r != VINFO_OK)
            return r;
    }
    if (!PsycoDict_StrKey(mp, key))
        return psyco_generic_call(po, PyDict_Contains, CfCommonIntBoolOrError,
                                  "vv", mp, key);
    if (not_built(key)) {
        bool need;
        vinfo_t *r = key_contains(po, mp, key, &need);
        if (!need)
            return r;
    }
    if (!PsycoUnicode_ForceKey(po, key))
        return NULL;
    return psyco_generic_call(po, cimpl_dictstr_contains,
                              CfCommonIntBoolOrError, "vv", mp, key);
}

/* value NULL: del d[k] */
static vinfo_t *
pdict_ass_sub(PsycoObject *po, vinfo_t *mp, vinfo_t *key, vinfo_t *value)
{
    int r = value == NULL ? cdict_delete(po, mp, key)
                          : cdict_store(po, mp, key, value);
    if (r != 0)
        return r > 0 ? VINFO_OK : NULL;
    if (value == NULL)
        return psyco_generic_call(po, dict_ass_sub_fn, CfCommonIntZeroOk,
                                  "vvl", mp, key, (long)NULL);
    if (!PsycoDict_StrKey(mp, key))
        return psyco_generic_call(po, dict_ass_sub_fn, CfCommonIntZeroOk,
                                  "vvv", mp, key, value);
    return PsycoDict_StrSetItem(po, mp, key, value, false) ? VINFO_OK : NULL;
}

/* d.get(k[, x]): the translated meta, after a pending case map key is
   built with its hash */
static vinfo_t *
pdict_get(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    int n = PsycoTuple_Load(vargs);
    vinfo_t *key = n == 1 || n == 2 ? PsycoTuple_GET_ITEM(vargs, 0) : NULL;
    if (key != NULL && not_built(key) && dict_get_fn != NULL &&
        Psyco_KnownType(self) == &PyDict_Type) {
        bool need;
        vinfo_t *r = key_get(po, self, key,
                             n == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : NULL,
                             false, &need);
        if (!need)
            return r;
    }
    if (key != NULL && !PsycoUnicode_ForceKey(po, key))
        return NULL;
    return dict_get(po, self, vargs);
}

/* Where keys have no kind, lookdict_unicode_nodummy is the lookup of a new
   dict of str keys, and lookdict_unicode that of one which has lost a key;
   a key of another type gives a third. dict.get's C function serves a fused
   get's other keys. Without all of them the probe is not used. */
static void
define_str_probes(void)
{
    PyObject *get;
#if !LE_HAS_DICT_KEYS_KIND
    PyObject *d = PyDict_New(), *e = PyDict_New();
    dict_lookup_func a = NULL, b = NULL, c = NULL;
    if (d != NULL && PyDict_SetItemString(d, "a", Py_None) == 0) {
        a = ((PyDictObject *)d)->ma_keys->dk_lookup;
        if (PyDict_DelItemString(d, "a") == 0)
            b = ((PyDictObject *)d)->ma_keys->dk_lookup;
    }
    if (e != NULL && PyDict_SetItem(e, Py_None, Py_None) == 0)
        c = ((PyDictObject *)e)->ma_keys->dk_lookup;
    Py_XDECREF(d);
    Py_XDECREF(e);
    PyErr_Clear();
    if (a == NULL || b == NULL || c == NULL || a == b || c == a || c == b)
        return;
#endif
    get = PyDict_GetItemString(le_type_dict(&PyDict_Type), "get");
    if (get == NULL || Py_TYPE(get) != &PyMethodDescr_Type ||
        ((PyMethodDescrObject *)get)->d_method->ml_flags != METH_FASTCALL)
        return;
#if !LE_HAS_DICT_KEYS_KIND
    lookdict_unicode_nodummy_fn = a;
    lookdict_unicode_fn = b;
#endif
    dict_get_fn =
        (_PyCFunctionFast)(void (*)(void))((PyMethodDescrObject *)get)
            ->d_method->ml_meth;
}

/* d.update(x) of one pending generator only the call holds, into an
   exact dict: run fused, adding each pair as dict() does (GENEXPR_DICT),
   as dict_update_arg merges an object with no keys() (a generator) with
   PyDict_MergeFromSeq2 */
static PyCFunction cfunc_dict_update;

static vinfo_t *
pdict_update(PsycoObject *po, vinfo_t *self, vinfo_t *vargs, vinfo_t *vkw)
{
    int fuse = 0;
    if (Psyco_KnownType(self) == &PyDict_Type && psyco_knowntobe(vkw, 0) &&
        PsycoTuple_Load(vargs) == 1)
        fuse = psyco_genexpr_fuse(po, PsycoTuple_GET_ITEM(vargs, 0));
    if (fuse < 0)
        return NULL;
    if (fuse > 0)
        return psyco_genexpr_into(po, PsycoTuple_GET_ITEM(vargs, 0),
                                  GENEXPR_DICT, self);
    return psyco_generic_call(po, cfunc_dict_update, CfCommonNewRefPyObject,
                              "vvv", self, vargs, vkw);
}

INITIALIZATIONFN
void
psy_dictobject_init(void)
{
    Psyco_DefineMeta(PyDict_Type.tp_as_mapping->mp_length, dict_length);
    cfunc_dict_get =
        Psyco_DefineMethodFn(&PyDict_Type, "get", METH_FASTCALL, &pdict_get);
    cfunc_dict_setdefault = Psyco_DefineMethodFn(
        &PyDict_Type, "setdefault", METH_FASTCALL, &dict_setdefault);
    cfunc_dict_update = Psyco_DefineMethodFn(
        &PyDict_Type, "update", METH_VARARGS | METH_KEYWORDS, &pdict_update);
    /* a dict is mutable: made real before any call it would go into */
    INIT_SVIRTUAL_NOCALL(psyco_pending_keywords, compute_pending_keywords,
                         NW_VLISTS);
    no_names = PyTuple_New(0);
    dict_subscript_fn = PyDict_Type.tp_as_mapping->mp_subscript;
    dict_ass_sub_fn = PyDict_Type.tp_as_mapping->mp_ass_subscript;
    define_str_probes();
    Psyco_DefineMeta(dict_subscript_fn, pdict_subscript);
    Psyco_DefineMeta(dict_ass_sub_fn, pdict_ass_sub);
    Psyco_DefineMeta(PyDict_Type.tp_as_sequence->sq_contains, pdict_contains);
    cdict_init();
}
