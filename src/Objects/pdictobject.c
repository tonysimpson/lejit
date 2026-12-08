#include "pdictobject.h"
#include "pmethodobject.h"
#include "ptupleobject.h"
#include "punicodeobject.h"
/* LE_GC_IS_TRACKED */
#include "../mechanisms/store_gc.h"
#include "../psyfunc.h"
#include "../pycodegen.h"
#include "../Python/pbltinmodule.h"
#include "../initialize.h"
#include <dlfcn.h>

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

/* A dict made virtually, its keys known while compiling, as the parts
   [iOB_TYPE] dict, [iDICT_MA_USED] the count, [iDICT_KEYS] the keys in
   insertion order, a tuple constant, [iDICT_MADE] how many of them CPython
   made the dict with at once (a display, a call's keywords given to C),
   then the values in the keys' order. Made real (dict_face) as CPython
   made it: presized for those keys, then the others inserted, so its
   table, its allocations and its entries' positions are CPython's.

   Two kinds share it:
   - pending keywords: a call's keyword arguments, names constant, made
     only if something needs them. The binder reads them
     (psyfunc.c:_PsycoEval_EvalCodeWithName), a vectorcall passes them
     with the names (pabstract.c:psyco_vectorcall); anything else forces
     them, which builds the dict CPython's tp_call gets. A call site makes
     one and passes it to its call alone, so it is never a local, and no
     frame sees it. An empty one is also the dict of f(*a, **k), on the
     value stack from its BUILD_MAP to its call, where nothing runs code.
   - shaped dicts: a display whose keys are exact str or int constants. Its
   keys tuple is its shape, one object per sequence of keys (shape_of), kept
   for good, so paths that made the same keys share a block. A read, a store,
   'in', get and setdefault with a constant key are done while compiling; a
   read, 'in' or get with a key known only at run time makes it compact
   (shaped_rt_compact); anything else makes it real, as for a virtual
   list. */
static source_virtual_t psyco_pending_keywords;
static source_virtual_t psyco_shaped_dict;
#define iDICT_KEYS FIELDS_TOTAL(DICT_ma_used)
#define iDICT_MADE (iDICT_KEYS + 1)
#define iDICT_VALUES (iDICT_KEYS + 2)
#define iPENDING_NAMES iDICT_KEYS
#define iPENDING_VALUES iDICT_VALUES
#define SHAPED_MAX PsycoDict_SHAPED_MAX

static PyObject *
dict_keys_of(vinfo_t *v)
{
    return (PyObject *)CompileTime_Get(v->array->items[iDICT_KEYS]->source)
        ->value;
}

/* How CPython presizes a dict of str keys made at once: _PyDict_NewPresized
   where its table is the one CPython's displays get (presized_ok); else
   _PyDict_FromItems where exported; else none, which allocates once more
   for more than five keys but gives the same table. */
typedef PyObject *(*from_items_fn)(PyObject *const *, Py_ssize_t,
                                   PyObject *const *, Py_ssize_t, Py_ssize_t);
static from_items_fn dict_from_items;
static PyObject *(*dict_new_presized)(Py_ssize_t);

/* up to five keys, CPython's table is the one inserting them gives */
DEFINEFN
PyObject *
le_dict_presized(PyObject *keys, long made)
{
    PyObject *nones[SHAPED_MAX];
    Py_ssize_t i;
    if (made <= 5)
        return PyDict_New();
    if (dict_new_presized != NULL)
        return dict_new_presized(made);
    if (dict_from_items == NULL)
        return PyDict_New();
    for (i = 0; i < made; i++) nones[i] = Py_None;
    return dict_from_items(&PyTuple_GET_ITEM(keys, 0), 1, nones, 1, made);
}

/* whether _PyDict_NewPresized gives a dict of str keys the table a
   display of them gets */
static bool
presized_ok(PyObject *(*presized)(Py_ssize_t))
{
    PyObject *code, *display = NULL, *made = NULL, *key;
    Py_ssize_t i, n = 7;
    bool ok = false;
    code = Py_CompileString(
        "{'a': 0, 'b': 0, 'c': 0, 'd': 0, 'e': 0, "
        "'f': 0, 'g': 0}",
        "<lejit>", Py_eval_input);
    if (code != NULL)
        display =
            PyEval_EvalCode(code, PyEval_GetBuiltins(), PyEval_GetBuiltins());
    if (display != NULL && (made = presized(n)) != NULL) {
        for (i = 0; i < n; i++) {
            key = PyUnicode_FromOrdinal('a' + (int)i);
            if (key == NULL || PyDict_SetItem(made, key, Py_None) < 0) {
                Py_XDECREF(key);
                break;
            }
            Py_DECREF(key);
        }
        if (i == n) {
            PyObject *a = PyObject_CallMethod(made, "__sizeof__", NULL);
            PyObject *b = PyObject_CallMethod(display, "__sizeof__", NULL);
            ok = a != NULL && b != NULL &&
                 PyObject_RichCompareBool(a, b, Py_EQ) == 1;
            Py_XDECREF(a);
            Py_XDECREF(b);
        }
    }
    Py_XDECREF(code);
    Py_XDECREF(display);
    Py_XDECREF(made);
    PyErr_Clear();
    return ok;
}

static bool
dict_face(PsycoObject *po, vinfo_t *v)
{
    PyObject *names = dict_keys_of(v);
    long made = CompileTime_Get(v->array->items[iDICT_MADE]->source)->value;
    int i, n = (int)PyTuple_GET_SIZE(names);
    vinfo_t *d;
    if (made <= 5)
        d = psyco_generic_call(po, PyDict_New, CfCommonNewRefPyObject, "");
    else
        d = psyco_generic_call(po, le_dict_presized, CfCommonNewRefPyObject,
                               "ll", (long)names, made);
    if (d == NULL)
        return false;
    for (i = 0; i < n; i++)
        if (!PsycoDict_SetItemC(po, d, PyTuple_GET_ITEM(names, i),
                                v->array->items[iDICT_VALUES + i])) {
            vinfo_decref(d, po);
            return false;
        }
    /* only the type stays known: the rest was virtual */
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_move(po, v, d);
    return true;
}

static vinfo_t *
dict_virtual(source_virtual_t *sv, PyObject *keys, long made, vinfo_t **values,
             int flags)
{
    int i, n = (int)PyTuple_GET_SIZE(keys);
    vinfo_t *v = vinfo_new(VirtualTime_New(sv));
    v->array = array_new(iDICT_VALUES + n);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)&PyDict_Type));
    v->array->items[iDICT_MA_USED] =
        vinfo_new(CompileTime_NewSk(sk_new(n, flags)));
    /* a code constant, which the code object holds, or a shape */
    v->array->items[iDICT_KEYS] =
        vinfo_new(CompileTime_NewSk(sk_new((long)keys, flags)));
    v->array->items[iDICT_MADE] =
        vinfo_new(CompileTime_NewSk(sk_new(made, flags)));
    for (i = 0; i < n; i++) {
        vinfo_incref(values[i]);
        v->array->items[iDICT_VALUES + i] = values[i];
    }
    return v;
}

DEFINEFN
vinfo_t *
PsycoDict_PendingKeywords(PyObject *names, vinfo_t **values)
{
    return dict_virtual(&psyco_pending_keywords, names,
                        PyTuple_GET_SIZE(names), values, 0);
}

static PyObject *no_names;
static PyObject *shapes; /* tuple of keys -> itself, kept for good */

/* the shape of these keys (a tuple of exact str and int, none equal),
   borrowed;
   NULL where it can't be made */
static PyObject *
shape_of(PyObject *keys)
{
    PyObject *shape = PyDict_SetDefault(shapes, keys, keys);
    if (shape == NULL)
        PyErr_Clear();
    return shape;
}

DEFINEFN
bool
PsycoDict_IsShaped(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_shaped_dict);
}
#define is_shaped PsycoDict_IsShaped

DEFINEFN
int
PsycoDict_ShapedParts(vinfo_t *v, PyObject **keys, long *made)
{
    *keys = dict_keys_of(v);
    *made = CompileTime_Get(v->array->items[iDICT_MADE]->source)->value;
    return iDICT_VALUES;
}

/* the exact str or int constant k is, or NULL: keys compared without
   Python code, an int never equal to a str */
static PyObject *
const_key(vinfo_t *k)
{
    PyObject *o;
    if (!is_compiletime(k->source))
        return NULL;
    o = (PyObject *)CompileTime_Get(k->source)->value;
    return o != NULL && (PyUnicode_CheckExact(o) || PyLong_CheckExact(o))
               ? o
               : NULL;
}

/* the entry of exact str or int 'key' in shaped dict v, or -1 */
static int
shaped_find(vinfo_t *v, PyObject *key)
{
    return (int)le_shape_find(dict_keys_of(v), key);
}

/* the shape of 'keys' then 'key', borrowed; NULL where it can't be made */
static PyObject *
shape_with(PyObject *keys, PyObject *key)
{
    Py_ssize_t i, n = PyTuple_GET_SIZE(keys);
    PyObject *grown = PyTuple_New(n + 1), *shape;
    if (grown == NULL) {
        PyErr_Clear();
        return NULL;
    }
    for (i = 0; i < n; i++) {
        Py_INCREF(PyTuple_GET_ITEM(keys, i));
        PyTuple_SET_ITEM(grown, i, PyTuple_GET_ITEM(keys, i));
    }
    Py_INCREF(key);
    PyTuple_SET_ITEM(grown, n, key);
    shape = shape_of(grown);
    Py_DECREF(grown);
    return shape;
}

/* d[key] = value into shaped dict v, as CPython's insert: false where
   the dict can't take it shaped (the caller then makes it real) */
static bool
shaped_store(PsycoObject *po, vinfo_t *v, PyObject *key, vinfo_t *value)
{
    PyObject *keys, *shape;
    Py_ssize_t n;
    int e;
    if (vinfo_would_be_recursive(v, value))
        return false;
    e = shaped_find(v, key);
    if (e < 0) {
        keys = dict_keys_of(v);
        n = PyTuple_GET_SIZE(keys);
        if (n >= SHAPED_MAX || (shape = shape_with(keys, key)) == NULL)
            return false;
        e = (int)n;
        vinfo_array_grow(v, iDICT_VALUES + e + 1);
        vinfo_setitem(
            po, v, iDICT_KEYS,
            vinfo_new(CompileTime_NewSk(sk_new((long)shape, SkFlagFixed))));
        vinfo_setitem(
            po, v, iDICT_MA_USED,
            vinfo_new(CompileTime_NewSk(sk_new((long)n + 1, SkFlagFixed))));
    }
    need_reference(po, value);
    vinfo_incref(value);
    vinfo_setitem(po, v, iDICT_VALUES + e, value);
    return true;
}

/* Shaped dict v given a key: its entry (>= 0), or -1 where the key is a
   constant it doesn't hold, or -2 where v was made real (the key isn't
   an exact str or int constant), or -3 on an error */
static int
shaped_entry(PsycoObject *po, vinfo_t *v, vinfo_t *key)
{
    vinfo_t *e;
    int r;
    if (const_key(key) == NULL)
        return compute_vinfo(v, po) ? -2 : -3;
    e = psyco_slot_of(po, v, NULL, key);
    if (e == NULL)
        return -3;
    r = (int)CompileTime_Get(e->source)->value;
    vinfo_decref(e, po);
    return r;
}

static vinfo_t *
shaped_value(vinfo_t *v, int e)
{
    vinfo_t *r = v->array->items[iDICT_VALUES + e];
    vinfo_incref(r);
    return r;
}

/* A compact dict: a shaped dict kept in a block (pobject.c:dict_compact),
   as it is held by compiled code across calls and in other blocks, its
   keys its layout's (compact.h:le_layout_dict). Compact dict v given a
   key: 1 where key is an exact str or int constant, *pl v's layout, checked,
   and *pe the key's entry, or -1 where v doesn't hold it; 0 where v is no
   compact dict, the key is no such constant, or C code made v real, which
   v then is; -1 on an error. */
static int
compact_entry(PsycoObject *po, vinfo_t *v, vinfo_t *key, le_layout_t **pl,
              int *pe)
{
    vinfo_t *e;
    int r;
    if (const_key(key) == NULL || !PsycoInstance_IsCompact(v) ||
        Psyco_KnownType(v) != &PyDict_Type)
        return 0;
    r = PsycoCompact_Check(po, v, pl);
    if (r <= 0)
        return r;
    e = psyco_slot_of(po, v, *pl, key);
    if (e == NULL)
        return -1;
    *pe = (int)CompileTime_Get(e->source)->value;
    vinfo_decref(e, po);
    return 1;
}

/* Compact dict v given a key known only at run time: 1 where it is an
   exact str or int then, *pl v's layout, checked, and *pe the key's entry, a
   run-time value, -1 where v doesn't hold it; 0 where v is no compact
   dict, its values are of kinds no run-time slot read gives (several, or
   floats), C code made v real, or the key is no exact str or int, for the
   caller's real path; -1 on an error. */
static int
compact_entry_rt(PsycoObject *po, vinfo_t *v, vinfo_t *key, le_layout_t **pl,
                 vinfo_t **pe)
{
    PyTypeObject *tk = Psyco_KnownType(key);
    condition_code_t cc;
    int r, kind;
    vinfo_t *e;
    if (const_key(key) != NULL || !PsycoInstance_IsCompact(v) ||
        Psyco_KnownType(v) != &PyDict_Type ||
        (tk != NULL && tk != &PyUnicode_Type && tk != &PyLong_Type))
        return 0;
    r = PsycoCompact_Check(po, v, pl);
    if (r <= 0)
        return r;
    kind = (*pl)->kinds[0];
    for (r = 1; r < PyTuple_GET_SIZE((*pl)->keys); r++)
        if ((*pl)->kinds[r] != kind)
            return 0;
    if (kind == LE_SLOT_FLOAT)
        return 0;
    e = psyco_slot_of(po, v, *pl, key);
    if (e == NULL)
        return -1;
    cc = integer_cmp_i(po, e, -2, Py_EQ);
    if (cc == CC_ERROR) {
        vinfo_decref(e, po);
        return -1;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(e, po);
        return 0;
    }
    *pe = e;
    return 1;
}

/* shaped dict v given a key known only at run time, which compact_entry_rt
   may find: v made compact for it, where it would be made real */
static bool
shaped_rt_compact(PsycoObject *po, vinfo_t *v, vinfo_t *key)
{
    PyTypeObject *tk;
    if (!is_shaped(v) || is_compiletime(key->source))
        return true;
    tk = Psyco_KnownType(key);
    if (tk != NULL && tk != &PyUnicode_Type && tk != &PyLong_Type)
        return true;
    return PsycoCompact_Ready(po, v);
}

/* the value of run-time entry e (consumed) of compact dict v, of layout l;
   where e is -1, v is made real for the caller's real path, and
   PSYCO_ITEM_REAL is returned */
static vinfo_t *
compact_value_rt(PsycoObject *po, vinfo_t *v, le_layout_t *l, vinfo_t *e)
{
    vinfo_t *r;
    condition_code_t cc = integer_cmp_i(po, e, -1, Py_EQ);
    if (cc == CC_ERROR) {
        vinfo_decref(e, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(e, po);
        return compute_vinfo(v, po) ? PSYCO_ITEM_REAL : NULL;
    }
    assert_nonneg(e);
    r = PsycoBlock_GetItem(po, v, l, e);
    vinfo_decref(e, po);
    return r;
}

/* d[key] = value for compact dict v of layout l, just checked, which
   doesn't hold exact str or int constant 'key': the key added, value stored in
   the slot after the last key's, as CPython appends an entry; false where
   the block has no room for it (the caller then makes v real), or on an
   error, *error set */
static bool
compact_add(PsycoObject *po, vinfo_t *v, le_layout_t *l, vinfo_t *key,
            vinfo_t *value, bool *error)
{
    Py_ssize_t n = PyTuple_GET_SIZE(l->keys);
    PyObject *shape;
    le_layout_t *grown;
    *error = false;
    if (n >= l->nslots || vinfo_would_be_recursive(v, value) ||
        (shape = shape_with(l->keys, const_key(key))) == NULL)
        return false;
    grown = le_layout_dict(shape, l->order, l->kinds, l->nslots);
    if (grown == NULL) {
        PyErr_Clear();
        return false;
    }
    /* the store into its unset slot moves the block to the layout with it
       set */
    if (!PsycoBlock_SetSlot(po, v, grown, (int)n, value)) {
        *error = true;
        return false;
    }
    return true;
}

DEFINEFN
vinfo_t *
PsycoDict_ShapedDisplay(PsycoObject *po, vinfo_t **keys, vinfo_t **values,
                        int n)
{
    PyObject *empty = shape_of(no_names);
    vinfo_t *v;
    int i;
    /* an empty display stays real: nothing measured gains from shaping
       it, and it changes how code storing it into an instance compiles */
    if (empty == NULL || n == 0 || n > SHAPED_MAX)
        return NULL;
    for (i = 0; i < n; i++)
        if (const_key(keys[i]) == NULL)
            return NULL;
    v = dict_virtual(&psyco_shaped_dict, empty, 0, NULL, SkFlagFixed);
    for (i = 0; i < n; i++)
        if (!shaped_store(po, v, const_key(keys[i]), values[i])) {
            vinfo_decref(v, po);
            return NULL;
        }
    /* a key given twice: CPython presized for more keys than it holds */
    if (PyTuple_GET_SIZE(dict_keys_of(v)) != n) {
        vinfo_decref(v, po);
        return NULL;
    }
    /* like a virtual instance, no Python sees it (pobject.c's walks) */
    po->pr.instances = 1;
    vinfo_setitem(po, v, iDICT_MADE,
                  vinfo_new(CompileTime_NewSk(sk_new(n, SkFlagFixed))));
    return v;
}

DEFINEFN
void
PsycoDict_Released(vinfo_t *v)
{
    int i, j;
    if (!is_shaped(v) || v->array->count <= iDICT_VALUES)
        return;
    for (i = iDICT_VALUES, j = v->array->count - 1; i < j; i++, j--) {
        vinfo_t *a = v->array->items[i];
        v->array->items[i] = v->array->items[j];
        v->array->items[j] = a;
    }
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
        le_layout_t *l;
        int r = PsycoCompact_Check(po, mp, &l);
        if (r < 0)
            return NULL;
        if (r > 0)
            return PsycoBlock_Size(po, mp, l);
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
        le_layout_t *l;
        bool error;
        int e, r;
        if (nargs == 2 &&
            !PsycoCompact_Ready(po, PsycoTuple_GET_ITEM(vargs, 1)))
            return NULL;
        r = compact_entry(po, self, PsycoTuple_GET_ITEM(vargs, 0), &l, &e);
        if (r < 0)
            return NULL;
        if (r > 0 && e >= 0)
            return PsycoBlock_GetSlot(po, self, l, e);
        if (r > 0) {
            default_value =
                nargs == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : psyco_vi_None();
            if (nargs == 2)
                vinfo_incref(default_value);
            if (compact_add(po, self, l, PsycoTuple_GET_ITEM(vargs, 0),
                            default_value, &error))
                return default_value;
            vinfo_decref(default_value, po);
            if (error)
                return NULL;
        }
    }
    if ((nargs == 1 || nargs == 2) && is_shaped(self)) {
        PyObject *k;
        int e = shaped_entry(po, self, PsycoTuple_GET_ITEM(vargs, 0));
        if (e == -3)
            return NULL;
        if (e >= 0)
            return shaped_value(self, e);
        if (e == -1) {
            k = const_key(PsycoTuple_GET_ITEM(vargs, 0));
            default_value =
                nargs == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : psyco_vi_None();
            if (nargs == 2)
                vinfo_incref(default_value);
            if (shaped_store(po, self, k, default_value))
                return default_value;
            vinfo_decref(default_value, po);
            if (!compute_vinfo(self, po))
                return NULL;
        }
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
   pair. Compiled code calls one of the two below, which take no stack
   arguments: they would sit where the caller's frame base goes
   (x64/iencoding.h:FRAME_BASE_OFFSET). */
static inline PyObject *
dictkey_get(PyDictObject *mp, PyObject *root, Py_ssize_t start, Py_ssize_t len,
            long map, PyObject *dflt, long record)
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

static PyObject *
cimpl_dictkey_get(PyDictObject *mp, PyObject *root, Py_ssize_t start,
                  Py_ssize_t len, long map, PyObject *dflt)
{
    return dictkey_get(mp, root, start, len, map, dflt, 0);
}

static PyObject *
cimpl_dictkey_get_record(PyDictObject *mp, PyObject *root, Py_ssize_t start,
                         Py_ssize_t len, long map, PyObject *dflt)
{
    return dictkey_get(mp, root, start, len, map, dflt, 1);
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
   pair. Compiled code calls one of the two below, as dictkey_get's. */
static inline int
dictkey_setitem(PyDictObject *mp, PyObject *root, Py_ssize_t start,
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

static int
cimpl_dictkey_setitem(PyDictObject *mp, PyObject *root, Py_ssize_t start,
                      Py_ssize_t len, long map, PyObject *value)
{
    return dictkey_setitem(mp, root, start, len, map, value, 0);
}

static int
cimpl_dictkey_setitem_fused(PyDictObject *mp, PyObject *root, Py_ssize_t start,
                            Py_ssize_t len, long map, PyObject *value)
{
    return dictkey_setitem(mp, root, start, len, map, value, 1);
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
        po, record ? cimpl_dictkey_get_record : cimpl_dictkey_get,
        CfCommonNewRefPyObjectNoError | PROBE_FLAGS, "vvvvlv", mp, root, start,
        len, map, dflt);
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
        psyco_generic_call(
            po, fused ? cimpl_dictkey_setitem_fused : cimpl_dictkey_setitem,
            CfReturnTypeInt | CfNotNegative, "vvvvlv", mp, root, start, len,
            map, value),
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
    return dict_get_fn != NULL && !is_shaped(mp) &&
           Psyco_KnownType(mp) == &PyDict_Type &&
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
    le_layout_t *l;
    int e, r = compact_entry(po, mp, key, &l, &e);
    vinfo_t *ve, *v;
    if (r < 0)
        return NULL;
    /* a miss: the KeyError of the real dict */
    if (r > 0 && e >= 0)
        return PsycoBlock_GetSlot(po, mp, l, e);
    if (!shaped_rt_compact(po, mp, key))
        return NULL;
    r = compact_entry_rt(po, mp, key, &l, &ve);
    if (r < 0)
        return NULL;
    if (r > 0 && (v = compact_value_rt(po, mp, l, ve)) != PSYCO_ITEM_REAL)
        return v;
    if (is_shaped(mp)) {
        int e = shaped_entry(po, mp, key);
        if (e >= 0)
            return shaped_value(mp, e);
        if (e == -3)
            return NULL;
        /* a miss: the KeyError of the real dict */
        if (e == -1 && !compute_vinfo(mp, po))
            return NULL;
    }
    if (!PsycoDict_StrKey(mp, key))
        return psyco_generic_call(po, dict_subscript_fn,
                                  CfCommonNewRefPyObject, "vv", mp, key);
    return PsycoDict_StrGetItem(po, mp, key, false);
}

static vinfo_t *
pdict_contains(PsycoObject *po, vinfo_t *mp, vinfo_t *key)
{
    le_layout_t *l;
    int e, r = compact_entry(po, mp, key, &l, &e);
    vinfo_t *ve;
    if (r < 0)
        return NULL;
    if (r > 0)
        return vinfo_new(CompileTime_New(e >= 0));
    if (!shaped_rt_compact(po, mp, key))
        return NULL;
    r = compact_entry_rt(po, mp, key, &l, &ve);
    if (r < 0)
        return NULL;
    if (r > 0) {
        condition_code_t cc = integer_cmp_i(po, ve, 0, Py_GE);
        vinfo_decref(ve, po);
        return cc == CC_ERROR ? NULL : psyco_vinfo_condition(po, cc);
    }
    if (is_shaped(mp)) {
        int e = shaped_entry(po, mp, key);
        if (e == -3)
            return NULL;
        if (e != -2)
            return vinfo_new(CompileTime_New(e >= 0));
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
    /* into a compact dict: the slot of a key it holds stored, or a new
       key added where its block has room, the value made ready for a
       block first, as that may make values real */
    if (value != NULL && PsycoInstance_IsCompact(mp) && const_key(key)) {
        le_layout_t *l;
        int e, r;
        if (!PsycoCompact_Ready(po, value))
            return NULL;
        r = compact_entry(po, mp, key, &l, &e);
        if (r < 0)
            return NULL;
        if (r > 0 && e >= 0)
            return PsycoBlock_SetSlot(po, mp, l, e, value) ? VINFO_OK : NULL;
        if (r > 0) {
            bool error;
            if (compact_add(po, mp, l, key, value, &error))
                return VINFO_OK;
            if (error)
                return NULL;
        }
    }
    if (is_shaped(mp)) {
        PyObject *k = const_key(key);
        if (value != NULL && k != NULL && shaped_store(po, mp, k, value))
            return VINFO_OK;
        if (!compute_vinfo(mp, po))
            return NULL;
    }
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
    if (key != NULL) {
        le_layout_t *l;
        vinfo_t *ve;
        int e, r = compact_entry(po, self, key, &l, &e);
        if (r < 0)
            return NULL;
        if (r > 0 && e >= 0)
            return PsycoBlock_GetSlot(po, self, l, e);
        if (r > 0) {
            if (n == 1)
                return psyco_vi_None();
            key = PsycoTuple_GET_ITEM(vargs, 1);
            vinfo_incref(key);
            return key;
        }
        if (!shaped_rt_compact(po, self, key))
            return NULL;
        r = compact_entry_rt(po, self, key, &l, &ve);
        if (r < 0)
            return NULL;
        if (r > 0) {
            condition_code_t cc = integer_cmp_i(po, ve, -1, Py_EQ);
            if (cc == CC_ERROR) {
                vinfo_decref(ve, po);
                return NULL;
            }
            if (runtime_condition_f(po, cc)) {
                vinfo_decref(ve, po);
                if (n == 1)
                    return psyco_vi_None();
                key = PsycoTuple_GET_ITEM(vargs, 1);
                vinfo_incref(key);
                return key;
            }
            return compact_value_rt(po, self, l, ve);
        }
    }
    if (key != NULL && is_shaped(self)) {
        int e = shaped_entry(po, self, key);
        if (e == -3)
            return NULL;
        if (e >= 0)
            return shaped_value(self, e);
        if (e == -1) {
            if (n == 1)
                return psyco_vi_None();
            key = PsycoTuple_GET_ITEM(vargs, 1);
            vinfo_incref(key);
            return key;
        }
    }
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
    dict_subscript_fn = PyDict_Type.tp_as_mapping->mp_subscript;
    dict_ass_sub_fn = PyDict_Type.tp_as_mapping->mp_ass_subscript;
    Psyco_DefineMeta(dict_subscript_fn, pdict_subscript);
    Psyco_DefineMeta(dict_ass_sub_fn, pdict_ass_sub);
    Psyco_DefineMeta(PyDict_Type.tp_as_sequence->sq_contains, pdict_contains);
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
    INIT_SVIRTUAL_NOCALL(psyco_pending_keywords, dict_face, NW_VLISTS);
    INIT_SVIRTUAL_NOCALL(psyco_shaped_dict, dict_face, NW_VLISTS);
    no_names = PyTuple_New(0);
    shapes = PyDict_New();
    dict_from_items = (from_items_fn)dlsym(RTLD_DEFAULT, "_PyDict_FromItems");
    dict_new_presized = (PyObject * (*)(Py_ssize_t))
        dlsym(RTLD_DEFAULT, "_PyDict_NewPresized");
    if (dict_new_presized != NULL && !presized_ok(dict_new_presized))
        dict_new_presized = NULL;
    define_str_probes();
}
