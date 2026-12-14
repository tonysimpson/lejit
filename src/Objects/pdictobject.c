#include "pdictobject.h"
#include "../compact.h"
#include "pmethodobject.h"
#include "ptupleobject.h"
#include "pexcobject.h"
#include "punicodeobject.h"
#include "pfloatobject.h"
#include "plongobject.h"
/* LE_GC_IS_TRACKED */
#include "../mechanisms/store_gc.h"
#include "../psyfunc.h"
#include "../pycodegen.h"
#include "../Python/pbltinmodule.h"
#include "../Python/frames.h"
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
   [iDICT_WORD] and [iDICT_WRITTEN] a shaped dict's identity word and
   writes while it is passed into a compiled call that isn't inlined, as a
   virtual instance's (pobject.c:iINST_WORD, iINST_WRITTEN), else NULL,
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
   list. One passed into a compiled call that isn't inlined crosses it as
   its values and an identity word, as a virtual instance does
   (pobject.h:PsycoInstance_Share): a store into a key it holds stays in
   the frame's values, for its return to give back; anything else makes
   it compact, or real, through the word. */
static source_virtual_t psyco_pending_keywords;
static source_virtual_t psyco_shaped_dict;
static bool
table_form_on(void);
#define iDICT_KEYS FIELDS_TOTAL(DICT_ma_used)
#define iDICT_MADE (iDICT_KEYS + 1)
#define iDICT_WORD (iDICT_KEYS + 2)
#define iDICT_WRITTEN (iDICT_KEYS + 3)
#define iDICT_VALUES (iDICT_KEYS + 4)
#define iPENDING_NAMES iDICT_KEYS
#define iPENDING_VALUES iDICT_VALUES
#define SHAPED_MAX PsycoDict_SHAPED_MAX

static bool
shk_megamorphic(vinfo_t *v);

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
    /* a shared one is its word's: made compact through it, then real */
    if (PsycoDict_IsShared(v))
        return PsycoCompact_Ready(po, v) && compute_vinfo(v, po);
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

/* Made from a call's record, as a frame read finds it, as dict_face makes
   it. A shared one is its word's block where it has one, made real; else,
   while the frame is handed to ceval (psyco_record_homes), the word takes
   a block made real as the dict built, so every frame of the call goes on
   with that object. */
static PyObject *
direct_shaped_dict(vinfo_t *v, char *data)
{
    PyObject *keys = dict_keys_of(v), *d;
    long made = CompileTime_Get(v->array->items[iDICT_MADE]->source)->value;
    vinfo_t *word = v->array->items[iDICT_WORD];
    le_compact_t **w = NULL;
    Py_ssize_t i, n = PyTuple_GET_SIZE(keys);
    if (word != NULL) {
        w = (le_compact_t **)direct_read_vinfo(word, data);
        if (*w != NULL)
            return le_compact_real(*w);
        if (le_shared_elsewhere(w, v, data, &d))
            return d;
    }
    d = le_dict_presized(keys, made);
    if (d == NULL)
        return NULL;
    for (i = 0; i < n; i++) {
        PyObject *value =
            direct_xobj_vinfo(v->array->items[iDICT_VALUES + i], data);
        int r = value == NULL
                    ? -1
                    : PyDict_SetItem(d, PyTuple_GET_ITEM(keys, i), value);
        Py_XDECREF(value);
        if (r < 0) {
            Py_DECREF(d);
            return NULL;
        }
    }
    if (w != NULL && psyco_record_homes) {
        unsigned char kinds[SHAPED_MAX];
        le_layout_t *l;
        le_compact_t *c;
        memset(kinds, LE_SLOT_UNSET, sizeof kinds);
        l = le_layout_dict(keys, (uintptr_t)made, kinds, n > 0 ? n : 1);
        c = l != NULL ? LeBlock_New(l) : NULL;
        if (c == NULL) {
            Py_DECREF(d);
            return NULL;
        }
        Py_INCREF(d);
        le_compact_made_real(c, d);
        *w = c; /* the block's maker's count */
    }
    return d;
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
bool
PsycoDict_IsShared(vinfo_t *v)
{
    return is_shaped(v) && v->array->items[iDICT_WORD] != NULL;
}

DEFINEFN
int
PsycoDict_SharedParts(void)
{
    return iDICT_WORD;
}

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
    /* a shared one keeps a store into a key it holds; anything else goes
       through its word */
    if (PsycoDict_IsShared(v) &&
        (e < 0 || PsycoInstance_IsVirtual(value) || is_shaped(value)))
        return false;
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
    if (PsycoDict_IsShared(v))
        PsycoInstance_FieldWritten(po, v, e);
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
        Psyco_KnownType(v) != &PyDict_Type || shk_megamorphic(v))
        return 0;
    r = PsycoCompact_Check(po, v, pl);
    if (r <= 0 || (*pl)->keys == NULL)
        return r < 0 ? r : 0;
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
        Psyco_KnownType(v) != &PyDict_Type || shk_megamorphic(v) ||
        (tk != NULL && tk != &PyUnicode_Type && tk != &PyLong_Type))
        return 0;
    r = PsycoCompact_Check(po, v, pl);
    if (r <= 0 || (*pl)->keys == NULL)
        return r < 0 ? r : 0;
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
    if (empty == NULL || (n == 0 && !table_form_on()) || n > SHAPED_MAX)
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

/*** Compact dicts in the table form (compact.h:le_dict_table_t) ***/

/* A dict with keys known only at run time: a display of such keys, a
   shaped dict given or losing one, or an empty display made compact. The
   block is held as a compact instance of type dict; every operation below
   checks its layout first. Its keys are hashed as CPython hashes them, a
   Python __hash__ by a compiled call, once per operation, and compared in
   CPython's probe: identity, then equal hashes, then ==, which C does
   where it runs no Python (le_dict_lookup) and compiled code does where
   it may, by a compiled call (table_find). Anything else makes it real
   (compact.c:dict_table_fill). */
#define CDICT_word FMUT(DEF_ARRAY(long, 0))
#define CDICT_TABLE offsetof(le_compact_t, slots)
#define DTABLE_USED offsetof(le_dict_table_t, used)
#define DTABLE_ENTRIES offsetof(le_dict_table_t, entries)
/* a str's hash, which it sets when first asked */
#define STR_HASH FMUT(DEF_ARRAY(Py_hash_t, offsetof(PyASCIIObject, hash)))
#define DTABLE_MASK offsetof(le_dict_table_t, mask)
#define DTABLE_index \
    FMUT(DEF_ARRAY(int32_t, offsetof(le_dict_table_t, indices)))

/* the room a dict made empty has: CPython's first table's */
#define TABLE_ROOM 5

static bool
table_form_on(void)
{
    return le_dict_table_layouts[1] != NULL;
}

/* whether layout l is the table form's */
static bool
is_table_layout(le_layout_t *l)
{
    return l->tp == &PyDict_Type && l->keys == NULL && l->storage != NULL &&
           l->storage->var == LE_VAR_DICT;
}

/* 1 where v is a compact dict in the table form, checked; 0 where it is
   not, or C code made it real (v is real then); -1 on an error */
static int
table_check(PsycoObject *po, vinfo_t *v)
{
    le_layout_t *l;
    int r;
    if (!PsycoInstance_IsCompact(v) || Psyco_KnownType(v) != &PyDict_Type)
        return 0;
    r = PsycoCompact_Check(po, v, &l);
    if (r <= 0)
        return r;
    return is_table_layout(l);
}

static vinfo_t *
table_of(PsycoObject *po, vinfo_t *v)
{
    return psyco_get_field_offset(po, v->array->items[iCOMPACT_BLOCK],
                                  CDICT_word, CDICT_TABLE);
}

static vinfo_t *
table_field(PsycoObject *po, vinfo_t *v, long offset)
{
    vinfo_t *t = table_of(po, v), *r;
    if (t == NULL)
        return NULL;
    r = psyco_get_field_offset(po, t, CDICT_word, offset);
    vinfo_decref(t, po);
    return r;
}

/* word k (0 the key, 1 the value) of entry ix of checked table dict v */
static vinfo_t *
table_word(PsycoObject *po, vinfo_t *v, vinfo_t *ix, int k)
{
    vinfo_t *entries = table_field(po, v, DTABLE_ENTRIES), *at, *w = NULL;
    if (entries == NULL)
        return NULL;
    at = integer_add(po, ix, ix, false);
    if (at != NULL && k != 0) {
        vinfo_t *next = integer_add_i(po, at, k, false);
        vinfo_decref(at, po);
        at = next;
    }
    if (at != NULL)
        w = psyco_get_field_array(po, entries, CDICT_word, at);
    vinfo_xdecref(at, po);
    vinfo_decref(entries, po);
    return w;
}

/* the value of entry ix of checked table dict v, a new reference */
static vinfo_t *
table_value(PsycoObject *po, vinfo_t *v, vinfo_t *ix)
{
    vinfo_t *w = table_word(po, v, ix, 1), *r;
    if (w == NULL)
        return NULL;
    r = PsycoCompact_Value(po, w, PsycoCompact_LenderOf(v));
    vinfo_decref(w, po);
    return r;
}

/* Compact dict v, after its check, made a table dict, in place where it
   is shaped (le_dict_to_table): 1, 0 where it is neither, -1 on an
   error. A virtual shaped dict is made compact first; an empty one
   becomes a table dict at once. */
static int
table_form(PsycoObject *po, vinfo_t *v)
{
    le_layout_t *l, *to;
    int r;
    if (!table_form_on())
        return 0;
    if (is_shaped(v)) {
        if (PyTuple_GET_SIZE(dict_keys_of(v)) == 0)
            return PsycoDict_TableNew(po, v) ? 1 : -1;
        if (!PsycoCompact_Ready(po, v))
            return -1;
    }
    if (!PsycoInstance_IsCompact(v) || Psyco_KnownType(v) != &PyDict_Type)
        return 0;
    r = PsycoCompact_Check(po, v, &l);
    if (r <= 0)
        return r;
    if (is_table_layout(l))
        return 1;
    if (l->shared != NULL) {
        to = le_dict_table_layouts[1];
        if (psyco_generic_call(po, le_shared_to_table,
                               CfCommonIntZeroOk | CfNoPython | CfNoBlock, "v",
                               v->array->items[iCOMPACT_BLOCK]) == NULL)
            return -1;
        vinfo_setitem(
            po, v, iCOMPACT_LAYOUT,
            vinfo_new(CompileTime_NewSk(sk_new((long)to, SkFlagFixed))));
        return 1;
    }
    to = le_dict_table_layouts[l->nslots];
    if (psyco_generic_call(
            po, le_dict_to_table,
            CfCommonIntZeroOk | CfNoPython | CfWalks | CfNoBlock, "vl",
            v->array->items[iCOMPACT_BLOCK], (long)to) == NULL)
        return -1;
    vinfo_setitem(po, v, iCOMPACT_LAYOUT,
                  vinfo_new(CompileTime_NewSk(sk_new((long)to, SkFlagFixed))));
    return 1;
}

DEFINEFN
bool
PsycoDict_TableNew(PsycoObject *po, vinfo_t *v)
{
    le_layout_t *layout = le_dict_table_layouts[TABLE_ROOM];
    vinfo_t *block = psyco_generic_call(
        po, le_dict_new,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "ll",
        (long)layout, 0L);
    if (block == NULL)
        return false;
    if (PsycoDict_IsShared(v)) {
        int r = PsycoInstance_WordTakes(po, v, block);
        if (r <= 0)
            return r == 0;
    }
    PsycoCompact_Become(po, v, block, layout);
    return true;
}

DEFINEFN
vinfo_t *
PsycoDict_NewTable(PsycoObject *po, long presize)
{
    le_layout_t *layout = le_dict_table_layouts[TABLE_ROOM];
    vinfo_t *block;
    if (!table_form_on())
        return NULL;
    block = psyco_generic_call(
        po, le_dict_new,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "ll",
        (long)layout, presize);
    return block == NULL ? NULL : PsycoCompact_New(po, block, layout);
}

/* hash(key) as a dict takes it, raising CPython's error for a key it
   can't hash; a run-time word */
/* whether a dict wraps a TypeError hashing its key, as CPython's
   dict_unhashable_type does: found at start-up */
static bool unhashable_wrapped = false;

static void
cimpl_dict_unhashable(PyObject *key)
{
    PyObject *t, *v, *tb;
    if (!PyErr_ExceptionMatches(PyExc_TypeError))
        return;
    PyErr_Fetch(&t, &v, &tb);
    PyErr_NormalizeException(&t, &v, &tb);
    PyErr_Format(PyExc_TypeError, "cannot use '%T' as a dict key (%S)", key,
                 v);
    Py_XDECREF(t);
    Py_XDECREF(v);
    Py_XDECREF(tb);
}

static bool
unhashable_wrap_found(void)
{
    PyObject *d = PyDict_New(), *k = PyList_New(0), *t, *v, *tb, *s;
    bool found = false;
    if (d != NULL && k != NULL && PyDict_Contains(d, k) < 0 &&
        PyErr_ExceptionMatches(PyExc_TypeError)) {
        PyErr_Fetch(&t, &v, &tb);
        PyErr_NormalizeException(&t, &v, &tb);
        s = v != NULL ? PyObject_Str(v) : NULL;
        found = s != NULL && PyUnicode_CompareWithASCIIString(
                                 s,
                                 "cannot use 'list' as a dict key "
                                 "(unhashable type: 'list')") == 0;
        Py_XDECREF(s);
        Py_XDECREF(t);
        Py_XDECREF(v);
        Py_XDECREF(tb);
    }
    PyErr_Clear();
    Py_XDECREF(d);
    Py_XDECREF(k);
    return found;
}

/* key's type where known, found str by a guard where it can be, as a
   dict's keys are most often str: in '*tk', NULL where not known; false
   on an error */
static bool
key_type(PsycoObject *po, vinfo_t *key, PyTypeObject **tk)
{
    *tk = Psyco_KnownType(key);
    if (*tk == NULL && !PsycoInstance_IsCompact(key)) {
        vinfo_t *vt = psyco_get_field(po, key, OB_type);
        condition_code_t cc =
            vt == NULL ? CC_ERROR
                       : integer_cmp_i(po, vt, (long)&PyUnicode_Type, Py_EQ);
        vinfo_xdecref(vt, po);
        if (cc == CC_ERROR)
            return false;
        if (runtime_condition_t(po, cc)) {
            Psyco_AssertType(po, key, &PyUnicode_Type);
            *tk = &PyUnicode_Type;
        }
    }
    return true;
}

DEFINEFN bool
PsycoDict_KeyTypesKnown(PsycoObject *po, vinfo_t *key)
{
    PyTypeObject *tk;
    if (!table_form_on())
        return true;
    if (!key_type(po, key, &tk))
        return false;
    if (tk == NULL)
        tk = Psyco_NeedType(po, key);
    if (tk == NULL)
        return false;
    return tk != &PyTuple_Type || PsycoTuple_HashTypesKnown(po, key);
}

static vinfo_t *
dict_hash(PsycoObject *po, vinfo_t *key)
{
    /* a str's or bytes' hash runs no Python: a call that may would make
       the frame's virtual values real */
    PyTypeObject *tk;
    vinfo_t *h;
    if (!key_type(po, key, &tk))
        return NULL;
    if (tk == &PyUnicode_Type && !is_virtualtime(key->source)) {
        /* the hash a str caches, where it has one */
        condition_code_t cc;
        h = psyco_get_field_offset(po, key, STR_HASH, 0);
        cc = h == NULL ? CC_ERROR : integer_cmp_i(po, h, -1, Py_NE);
        if (cc == CC_ERROR) {
            vinfo_xdecref(h, po);
            return NULL;
        }
        if (runtime_condition_t(po, cc))
            return h;
        vinfo_decref(h, po);
    }
    h = tk == &PyUnicode_Type || tk == &PyBytes_Type
            ? psyco_generic_call(
                  po, tk->tp_hash,
                  CfReturnTypeLong | CfPyErrIfMinus1 | CfNoPython | CfNoBlock,
                  "v", key)
            : PsycoObject_Hash(po, key);
    if (h == NULL && unhashable_wrapped && PycException_Occurred(po) &&
        PycException_IsPython(po) && PycException_AtRunTime(po))
        psyco_generic_call(po, cimpl_dict_unhashable,
                           CfReturnTypeVoid | CfPyErrAlways, "v", key);
    return h;
}

/* the word a lookup gives C for key, which the frame keeps alive: a
   compact block's, tagged, or the real object; NULL on an error */
static vinfo_t *
key_word(PsycoObject *po, vinfo_t *key)
{
    if (!PsycoCompact_Ready(po, key))
        return NULL;
    if (PsycoInstance_IsCompact(key))
        return integer_add_i(po, key->array->items[iCOMPACT_BLOCK],
                             LE_COMPACT_TAG, true);
    vinfo_incref(key);
    return key;
}

/* After a compiled == that may have run Python: whether the probe goes on
   (1), restarts (0) because v's table or entry ix's key changed, as
   CPython restarts where its keys or the entry's key did, or v was made
   real (-2), or -1 on an error */
static int
table_unchanged(PsycoObject *po, vinfo_t *v, vinfo_t *table, vinfo_t *ix,
                vinfo_t *word)
{
    vinfo_t *now, *w;
    condition_code_t cc;
    int r = table_check(po, v);
    if (r <= 0)
        return r < 0 ? -1 : -2;
    now = table_of(po, v);
    cc = now == NULL ? CC_ERROR : integer_cmp(po, now, table, Py_NE);
    vinfo_xdecref(now, po);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return 0;
    w = table_word(po, v, ix, 0);
    cc = w == NULL ? CC_ERROR : integer_cmp(po, w, word, Py_NE);
    vinfo_xdecref(w, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc) ? 0 : 1;
}

/* the rest of a probe that met a second key to compare with ==, in C:
   each compared as CPython compares, with the real objects (a compact
   one made real); the entry found, -1, -3 on an error, or -4 where the
   dict was made real meanwhile */
static long
cimpl_dict_lookup_rest(le_compact_t *c, uintptr_t key, Py_hash_t hash,
                       long from)
{
    PyObject *k = (PyObject *)le_dict_resolve(key), *start;
    if ((uintptr_t)k & LE_COMPACT_TAG) {
        k = le_compact_real((le_compact_t *)((uintptr_t)k - LE_COMPACT_TAG));
        if (k == NULL)
            return -3;
    }
    else
        Py_INCREF(k);
    for (;;) {
        le_dict_table_t *t;
        uintptr_t sk;
        long ix;
        int cmp;
        if (c->head & LE_COMPACT_TAG) {
            Py_DECREF(k);
            return -4;
        }
        t = LE_DICT_TABLE(c);
        from = le_dict_lookup(c, key, hash, from);
        if (from >= -1) {
            Py_DECREF(k);
            return from;
        }
        ix = from & 0xFFFFFFFF;
        sk = t->entries[2 * ix];
        start = (PyObject *)le_dict_resolve(sk);
        if ((uintptr_t)start & LE_COMPACT_TAG)
            start = le_compact_real(
                (le_compact_t *)((uintptr_t)start - LE_COMPACT_TAG));
        else
            Py_INCREF(start);
        cmp = start == NULL ? -1 : PyObject_RichCompareBool(start, k, Py_EQ);
        Py_XDECREF(start);
        if (cmp < 0) {
            Py_DECREF(k);
            return -3;
        }
        if (c->head & LE_COMPACT_TAG) {
            Py_DECREF(k);
            return -4;
        }
        if (LE_DICT_TABLE(c) != t || t->entries[2 * ix] != sk)
            from = 0;
        else if (cmp > 0) {
            Py_DECREF(k);
            return ix;
        }
    }
}

/* stored key start == key, as CPython's probe compares them: compiled
   where start's class is known, as it is (behind a guard) where it is
   key's */
static vinfo_t *
key_eq(PsycoObject *po, vinfo_t *start, vinfo_t *key)
{
    PyTypeObject *tk = Psyco_KnownType(key);
    if (PsycoInstance_IsCompact(start)) {
        vinfo_t *vl = start->array->items[iCOMPACT_LAYOUT], *kl;
        condition_code_t cc;
        if (!is_runtime(vl->source))
            return PsycoObject_RichCompareBool(po, start, key, Py_EQ);
        kl = PsycoInstance_IsCompact(key) ? key->array->items[iCOMPACT_LAYOUT]
                                          : NULL;
        if (kl != NULL && is_compiletime(kl->source)) {
            long layout = CompileTime_Get(kl->source)->value;
            cc = integer_cmp_i(po, vl, layout, Py_EQ);
            if (cc == CC_ERROR)
                return NULL;
            if (runtime_condition_t(po, cc)) {
                vinfo_setitem(
                    po, start, iCOMPACT_LAYOUT,
                    vinfo_new(CompileTime_NewSk(sk_new(layout, SkFlagFixed))));
                return PsycoObject_RichCompareBool(po, start, key, Py_EQ);
            }
        }
        return psyco_generic_call(po, PyObject_RichCompareBool,
                                  CfCommonInquiry, "vvl", start, key,
                                  (long)Py_EQ);
    }
    if (Psyco_KnownType(start) == NULL && tk != NULL) {
        vinfo_t *vt = psyco_get_field(po, start, OB_type);
        condition_code_t cc =
            vt == NULL ? CC_ERROR : integer_cmp_i(po, vt, (long)tk, Py_EQ);
        vinfo_xdecref(vt, po);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_t(po, cc))
            Psyco_AssertType(po, start, tk);
    }
    if (Psyco_KnownType(start) == NULL)
        return psyco_generic_call(po, PyObject_RichCompareBool,
                                  CfCommonInquiry, "vvl", start, key,
                                  (long)Py_EQ);
    return PsycoObject_RichCompareBool(po, start, key, Py_EQ);
}

/* The entry of key (its hash and word given) in checked table dict v, as
   CPython's probe finds it, the probe's == of a key that may run Python
   made here as a compiled call: a run-time index, -1 where v doesn't
   hold key; PSYCO_ITEM_REAL where v was made real meanwhile (for the
   caller's real path, which may hash and compare again); NULL on an
   error. 'store': the probe of a store (le_dict_lookup_store). *pword is
   given again after an ==, which may have made key real. */
static vinfo_t *
table_find(PsycoObject *po, vinfo_t *v, vinfo_t *key, vinfo_t *hash,
           vinfo_t **pword, bool store)
{
    vinfo_t *word = *pword;
    vinfo_t *block = v->array->items[iCOMPACT_BLOCK];
    vinfo_t *r, *ix = NULL, *table = NULL, *sk = NULL, *start = NULL;
    vinfo_t *eq = NULL, *mask;
    condition_code_t cc;
    int u;
    r = psyco_generic_call(po, store ? le_dict_lookup_store : le_dict_lookup,
                           CfReturnTypeLong | CfNoPython | CfNoBlock, "vvvl",
                           block, word, hash, 0L);
    if (r == NULL)
        return NULL;
    cc = integer_cmp_i(po, r, -1, Py_LT);
    if (cc == CC_ERROR || !runtime_condition_f(po, cc))
        goto done;
    /* a key to compare with == that may run Python: compiled */
    mask = vinfo_new(CompileTime_New(0xFFFFFFFFL));
    ix = integer_and(po, r, mask);
    vinfo_decref(mask, po);
    table = ix == NULL ? NULL : table_of(po, v);
    sk = table == NULL ? NULL : table_word(po, v, ix, 0);
    start = sk == NULL ? NULL
                       : PsycoCompact_Value(po, sk, PsycoCompact_LenderOf(v));
    if (start == NULL)
        goto fail;
    if (!PsycoCompact_OwnBorrowed(po, NULL))
        goto fail;
    eq = key_eq(po, start, key);
    if (eq == NULL)
        goto fail;
    vinfo_decref(word, po);
    word = *pword = key_word(po, key);
    if (word == NULL)
        goto fail;
    u = table_unchanged(po, v, table, ix, sk);
    if (u < 0) {
        if (u == -1)
            goto fail;
        vinfo_decref(r, po);
        r = PSYCO_ITEM_REAL;
        goto done;
    }
    block = v->array->items[iCOMPACT_BLOCK];
    if (u > 0) {
        cc = integer_non_null(po, eq);
        if (cc == CC_ERROR)
            goto fail;
        if (runtime_condition_t(po, cc)) {
            vinfo_decref(r, po);
            r = ix;
            ix = NULL;
            goto done;
        }
    }
    else {
        vinfo_decref(r, po);
        r = psyco_vi_Zero();
    }
    /* on in C, Python compared there */
    {
        vinfo_t *rest =
            psyco_generic_call(po, cimpl_dict_lookup_rest, CfReturnTypeLong,
                               "vvvv", block, word, hash, r);
        vinfo_decref(r, po);
        r = rest;
        if (r == NULL)
            goto fail;
        cc = integer_cmp_i(po, r, -3, Py_EQ);
        if (cc == CC_ERROR)
            goto fail;
        if (runtime_condition_f(po, cc)) {
            vinfo_decref(r, po);
            r = NULL;
            PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)),
                               NULL);
            goto done;
        }
        cc = integer_cmp_i(po, r, -4, Py_EQ);
        if (cc == CC_ERROR)
            goto fail;
        if (runtime_condition_f(po, cc)) {
            vinfo_decref(r, po);
            r = table_check(po, v) < 0 ? NULL : PSYCO_ITEM_REAL;
        }
    }
    goto done;
fail:
    vinfo_xdecref(r, po);
    r = NULL;
done:
    vinfo_xdecref(eq, po);
    vinfo_xdecref(start, po);
    vinfo_xdecref(sk, po);
    vinfo_xdecref(table, po);
    vinfo_xdecref(ix, po);
    return r;
}

/* table_find, its probe's first index slot compiled: an empty slot is a
   miss, and an entry holding key's own word is found, as CPython's probe
   finds them before comparing; anything else goes on in table_find. With
   'fresh' (a display's keys, most often new) the empty slot is the one
   expected, so a display's keys respawn only where they collide */
static vinfo_t *
table_find_first(PsycoObject *po, vinfo_t *v, vinfo_t *key, vinfo_t *hash,
                 vinfo_t **pword, bool store, bool fresh)
{
    vinfo_t *t, *mask, *i, *ix, *sk;
    condition_code_t cc;
    if (store && le_dict_store_grows() &&
        Psyco_KnownType(key) != &PyUnicode_Type)
        return table_find(po, v, key, hash, pword, store);
    t = table_of(po, v);
    if (t == NULL)
        return NULL;
    mask = psyco_get_field_offset(po, t, CDICT_word, DTABLE_MASK);
    i = mask == NULL ? NULL : integer_and(po, hash, mask);
    vinfo_xdecref(mask, po);
    ix = i == NULL ? NULL : psyco_get_field_array(po, t, DTABLE_index, i);
    vinfo_xdecref(i, po);
    vinfo_decref(t, po);
    if (ix == NULL)
        return NULL;
    cc = integer_cmp_i(po, ix, LE_DKIX_EMPTY, Py_EQ);
    if (cc == CC_ERROR)
        goto fail;
    if (fresh ? runtime_condition_t(po, cc) : runtime_condition_f(po, cc)) {
        vinfo_decref(ix, po);
        return vinfo_new(CompileTime_New(-1));
    }
    cc = integer_cmp_i(po, ix, 0, Py_GE);
    if (cc == CC_ERROR)
        goto fail;
    if (runtime_condition_t(po, cc)) {
        sk = table_word(po, v, ix, 0);
        cc = sk == NULL ? CC_ERROR : integer_cmp(po, sk, *pword, Py_EQ);
        vinfo_xdecref(sk, po);
        if (cc == CC_ERROR)
            goto fail;
        if (runtime_condition_t(po, cc)) {
            assert_nonneg(ix);
            return ix;
        }
    }
    vinfo_decref(ix, po);
    return table_find(po, v, key, hash, pword, store);
fail:
    vinfo_decref(ix, po);
    return NULL;
}

static bool
table_wanted(vinfo_t *v);

/* The entry the get of a fused get then store found in a table dict
   (pycompiler.c:dict_str_fusion), good while its table has this version:
   as for the real dict's (dict_str_fusion's record below), the get writes
   it or clears it and the key is held from the get to the store. */
static struct {
    uintptr_t table;
    uintptr_t version;
    uintptr_t key;
    uintptr_t ix;
} table_probed;
#define PROBED(f) offsetof(__typeof__(table_probed), f)
#define DTABLE_VERSION offsetof(le_dict_table_t, version)

/* what the operation of the instruction being compiled is to a fused get
   then store of a table dict: 1 its get, 2 its store, else 0; and the
   instruction */
static int table_fusing = 0;
static PsycoObject *table_fusing_po;
static int table_fusing_at;

/* table_fusing for the operation of instruction being compiled, cleared */
static int
fusing_taken(PsycoObject *po)
{
    int which = table_fusing;
    table_fusing = 0;
    return table_fusing_po == po && table_fusing_at == po->pr.next_instr
               ? which
               : 0;
}

static vinfo_t *
probed_at(void)
{
    return vinfo_new(CompileTime_New((long)&table_probed));
}

static bool
probed_put(PsycoObject *po, long offset, vinfo_t *value)
{
    vinfo_t *at = probed_at();
    bool ok = psyco_put_field_offset(po, at, CDICT_word, offset, value);
    vinfo_decref(at, po);
    return ok;
}

static vinfo_t *
probed_get(PsycoObject *po, long offset)
{
    vinfo_t *at = probed_at(), *r;
    r = psyco_get_field_offset(po, at, CDICT_word, offset);
    vinfo_decref(at, po);
    return r;
}

DEFINEFN bool
PsycoDict_TableFusing(PsycoObject *po, vinfo_t *d, int which)
{
    table_fusing = 0;
    if (d == NULL || !table_wanted(d))
        return true;
    if (which == 1) {
        vinfo_t *zero = psyco_vi_Zero();
        bool ok = probed_put(po, PROBED(table), zero);
        vinfo_decref(zero, po);
        if (!ok)
            return false;
    }
    table_fusing = which;
    table_fusing_po = po;
    table_fusing_at = po->pr.next_instr;
    return true;
}

/* the found entry ix of key's word in checked table dict v recorded */
static bool
table_record(PsycoObject *po, vinfo_t *v, vinfo_t *word, vinfo_t *ix)
{
    vinfo_t *t = table_of(po, v), *ver;
    bool ok;
    if (t == NULL)
        return false;
    ver = psyco_get_field_offset(po, t, CDICT_word, DTABLE_VERSION);
    ok = ver != NULL && probed_put(po, PROBED(version), ver) &&
         probed_put(po, PROBED(key), word) && probed_put(po, PROBED(ix), ix) &&
         probed_put(po, PROBED(table), t);
    vinfo_xdecref(ver, po);
    vinfo_decref(t, po);
    return ok;
}

/* the entry recorded for key's word in checked table dict v, where the
   record is good; VINFO_OK where it isn't; NULL on an error */
static vinfo_t *
table_recorded(PsycoObject *po, vinfo_t *v, vinfo_t *word)
{
    vinfo_t *t = table_of(po, v), *a = NULL, *b = NULL;
    condition_code_t cc = CC_ERROR;
    if (t == NULL)
        return NULL;
    a = probed_get(po, PROBED(table));
    if (a != NULL)
        cc = integer_cmp(po, a, t, Py_EQ);
    vinfo_xdecref(a, po);
    if (cc == CC_ERROR || !runtime_condition_t(po, cc))
        goto out;
    a = probed_get(po, PROBED(version));
    b = psyco_get_field_offset(po, t, CDICT_word, DTABLE_VERSION);
    cc = a == NULL || b == NULL ? CC_ERROR : integer_cmp(po, a, b, Py_EQ);
    vinfo_xdecref(a, po);
    vinfo_xdecref(b, po);
    if (cc == CC_ERROR || !runtime_condition_t(po, cc))
        goto out;
    a = probed_get(po, PROBED(key));
    cc = a == NULL ? CC_ERROR : integer_cmp(po, a, word, Py_EQ);
    vinfo_xdecref(a, po);
    if (cc == CC_ERROR || !runtime_condition_t(po, cc))
        goto out;
    vinfo_decref(t, po);
    a = probed_get(po, PROBED(ix));
    if (a != NULL)
        assert_nonneg(a);
    return a;
out:
    vinfo_decref(t, po);
    return cc == CC_ERROR ? NULL : VINFO_OK;
}

/* What an operation of key on dict v needs: key's hash, as CPython takes
   it first, its word, and v checked in the table form (moved to it first
   where 'to_table'): 1; 0 where v isn't a table dict (v may be real now,
   for the caller's real path, the hash taken: *phash set); -1 on an
   error */
static int
table_prepare(PsycoObject *po, vinfo_t *v, vinfo_t *key, vinfo_t **phash,
              vinfo_t **pword)
{
    int r;
    *phash = *pword = NULL;
    *phash = dict_hash(po, key);
    if (*phash == NULL)
        return -1;
    *pword = key_word(po, key);
    if (*pword == NULL)
        return -1;
    /* __hash__ may have run code that made v real */
    r = table_check(po, v);
    if (r == 0)
        vinfo_decref(*pword, po);
    if (r == 0)
        *pword = NULL;
    return r;
}

/* whether v is a dict the table form may take: shaped, or compact */
static bool
table_wanted(vinfo_t *v)
{
    return table_form_on() &&
           (is_shaped(v) || (PsycoInstance_IsCompact(v) &&
                             Psyco_KnownType(v) == &PyDict_Type));
}

/* KeyError(key), virtual: made only if something looks at it */
static vinfo_t *
key_error(PsycoObject *po, vinfo_t *key)
{
    PsycoException_RaiseNew(po, PyExc_KeyError, key);
    return NULL;
}

/* the operations; each returns NULL on an error and PSYCO_ITEM_REAL where
   v is not (or no longer) a table dict, for its caller's real path */
enum { TABLE_GETITEM, TABLE_GET, TABLE_CONTAINS };

/*** Compact dicts in the shared-keys form (compact.h:le_dict_keys_t) ***/

static vinfo_t *
table_len(PsycoObject *po, vinfo_t *v);

/* An empty dict given a str key at run time takes the shared-keys form
   (shk_new): a block whose layout is its keys object's, its entries apart
   (le_dict_shared_t), laid out as a table's first fields and entries, so
   that its length, its keys by entry and iteration are read as a
   table's. A store is one call (le_shared_store), after which its layout
   is read again where next checked, as it may have moved to a branch, a
   wider format or the table form. A read by a constant key the keys
   object holds is compiled: its entry and format are known, read through
   the replay log as the keys object grows; any other read by an exact
   str is a call. Any other key, a delete and a pop move it to the table
   form first (table_form); anything else makes it real
   (compact.c:dict_shared_fill). */

/* 1 where v is a compact dict in the shared-keys form, checked, *pl its
   layout; 0 where it is not, or C code made it real; -1 on an error */
static int
shk_check(PsycoObject *po, vinfo_t *v, le_layout_t **pl)
{
    int r;
    if (!table_form_on() || !PsycoInstance_IsCompact(v) ||
        Psyco_KnownType(v) != &PyDict_Type)
        return 0;
    r = PsycoCompact_Check(po, v, pl);
    if (r <= 0)
        return r;
    return (*pl)->shared != NULL;
}

/* whether compact dict v's layout is run-time, at a site that has seen
   too many to promote it: a shared-keys dict's change with its keys, so
   that a site its dicts pass through may see many. Its operations then
   tell its form apart in C (compact.h:le_dict_any_store), as checking it
   would make it real. */
static bool
shk_megamorphic(vinfo_t *v)
{
    vinfo_t *vl;
    if (!table_form_on() || !PsycoInstance_IsCompact(v) ||
        Psyco_KnownType(v) != &PyDict_Type ||
        v->array->count <= iCOMPACT_LAYOUT)
        return false;
    vl = v->array->items[iCOMPACT_LAYOUT];
    return vl != NULL && is_megamorphic(vl->source);
}

/* key in d, or d[key] (take), of a compact dict at such a site, key an
   exact str: the found condition, or the value or NULL (*pmissing set)
   where missing; NULL on an error */
static vinfo_t *
shk_any_find(PsycoObject *po, vinfo_t *v, vinfo_t *key, bool take,
             condition_code_t *pmissing)
{
    vinfo_t *hash = dict_hash(po, key), *word, *r;
    if (hash == NULL)
        return NULL;
    word = key_word(po, key);
    r = word == NULL || !PsycoCompact_OwnBorrowed(po, NULL)
            ? NULL
            : psyco_generic_call(
                  po, le_dict_any_find, CfReturnTypeLong | CfPyErrIfMinus1,
                  "vvvl", v->array->items[iCOMPACT_BLOCK], word, hash,
                  (long)take);
    vinfo_xdecref(word, po);
    vinfo_decref(hash, po);
    *pmissing = r == NULL ? CC_ERROR : integer_cmp_i(po, r, 0, Py_EQ);
    if (*pmissing == CC_ERROR) {
        vinfo_xdecref(r, po);
        return NULL;
    }
    return r;
}

/* virtual v, an empty dict, made a shared-keys dict of the root of the
   site storing into it: 1; 0 where that site makes table dicts now, or v
   was made real; -1 on an error */
static int
shk_new(PsycoObject *po, vinfo_t *v)
{
    le_dict_keys_t *root =
        le_dict_root((PyObject *)po->pr.co, po->pr.next_instr);
    le_layout_t *layout;
    vinfo_t *block;
    bool spent;
    if (root == NULL)
        OUT_OF_MEMORY();
    spent = root->spent;
    LE_LOG_READ(po, spent, 0);
    if (spent)
        return 0;
    layout = root->layout;
    LE_LOG_READ(po, layout, 0);
    block = psyco_generic_call(
        po, le_shared_new,
        CfReturnTypePtr | CfPyErrIfNull | CfNoPython | CfNoBlock, "l",
        (long)layout);
    if (block == NULL)
        return -1;
    if (PsycoDict_IsShared(v)) {
        int r = PsycoInstance_WordTakes(po, v, block);
        if (r <= 0)
            return r;
    }
    PsycoCompact_Become(po, v, block, layout);
    return 1;
}

/* d[key] = value into checked shared-keys dict v, key an exact str and
   value in format 'kind', its word w: VINFO_OK, or NULL on an error */
static vinfo_t *
shk_put(PsycoObject *po, vinfo_t *v, vinfo_t *key, vinfo_t *w, int kind)
{
    vinfo_t *word = key_word(po, key), *old;
    condition_code_t cc;
    bool ok;
    if (word == NULL)
        return NULL;
    old = psyco_generic_call(
        po, le_shared_store,
        CfReturnTypeLong | CfPyErrIfMinus1 | CfNoPython | CfNoBlock, "vvvl",
        v->array->items[iCOMPACT_BLOCK], word, w, (long)kind);
    vinfo_decref(word, po);
    if (old == NULL)
        return NULL;
    /* a branch, a wider format or the table form */
    cc = PsycoCompact_LayoutChanged(po, v) ? integer_non_null(po, old)
                                           : CC_ERROR;
    if (cc == CC_ERROR) {
        vinfo_decref(old, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        /* the value replaced, let go of, which may run Python */
        ok = PsycoCompact_OwnBorrowed(po, NULL) &&
             psyco_generic_call(po, le_dict_word_drop, CfNoReturnValue, "v",
                                old) != NULL;
        vinfo_decref(old, po);
        return ok ? VINFO_OK : NULL;
    }
    vinfo_decref(old, po);
    return VINFO_OK;
}

/* The format a shared-keys dict keeps value in and its word, a new
   reference in *pw (0 for None, True and False): a compact block's,
   tagged, as a link; a raw value's; any other made ready, as an object.
   -1 on an error. */
static int
shk_format(PsycoObject *po, vinfo_t *value, vinfo_t **pw)
{
    int kind;
    *pw = NULL;
    if (!PsycoInstance_IsCompact(value)) {
        kind = PsycoCompact_DictFormat(po, value, pw);
        if (kind < 0)
            return -1;
        if (kind != LE_SLOT_OBJECT) {
            if (*pw == NULL)
                *pw = psyco_vi_Zero();
            return kind;
        }
        if (!PsycoCompact_Ready(po, value))
            return -1;
    }
    if (PsycoInstance_IsCompact(value)) {
        *pw = integer_add_i(po, value->array->items[iCOMPACT_BLOCK],
                            LE_COMPACT_TAG, true);
        return *pw == NULL ? -1 : LE_SLOT_LINK;
    }
    if (!compute_vinfo(value, po))
        return -1;
    vinfo_incref(value);
    *pw = value;
    return LE_SLOT_OBJECT;
}

/* d[key] = value where d is an empty dict or in the shared-keys form and
   key an exact str: VINFO_OK, NULL on an error, or PSYCO_ITEM_REAL where
   v is neither (or no longer), for the table form or the real path */
static vinfo_t *
shk_store(PsycoObject *po, vinfo_t *v, vinfo_t *key, vinfo_t *value)
{
    le_layout_t *l;
    vinfo_t *w, *r;
    int kind, k;
    if (!table_form_on() || Psyco_KnownType(key) != &PyUnicode_Type)
        return PSYCO_ITEM_REAL;
    if (is_shaped(v) ? PyTuple_GET_SIZE(dict_keys_of(v)) != 0
                     : !PsycoInstance_IsCompact(v) ||
                           Psyco_KnownType(v) != &PyDict_Type)
        return PSYCO_ITEM_REAL;
    kind = shk_format(po, value, &w);
    if (kind < 0)
        return NULL;
    if (shk_megamorphic(v)) {
        vinfo_t *word = key_word(po, key);
        r = word == NULL || !PsycoCompact_OwnBorrowed(po, NULL)
                ? NULL
                : psyco_generic_call(po, le_dict_any_store,
                                     CfReturnTypeLong | CfPyErrIfMinus1, "vvvl",
                                     v->array->items[iCOMPACT_BLOCK], word, w,
                                     (long)kind);
        vinfo_xdecref(word, po);
        vinfo_decref(w, po);
        vinfo_xdecref(r, po);
        return r == NULL ? NULL : VINFO_OK;
    }
    k = is_shaped(v) ? shk_new(po, v) : 1;
    if (k > 0)
        k = shk_check(po, v, &l);
    r = k < 0 ? NULL : k == 0 ? PSYCO_ITEM_REAL : shk_put(po, v, key, w, kind);
    vinfo_decref(w, po);
    return r;
}

/* the value of compact dict v's entry e (a run-time value), read by a
   call, a raw one boxed */
static vinfo_t *
shk_value_rt(PsycoObject *po, vinfo_t *v, vinfo_t *e)
{
    vinfo_t *w = psyco_generic_call(
        po, le_shared_value,
        CfReturnTypeLong | CfPyErrIfNull | CfNoPython | CfNoBlock, "vv",
        v->array->items[iCOMPACT_BLOCK], e);
    vinfo_t *r;
    if (w == NULL)
        return NULL;
    r = PsycoCompact_ValueTaken(po, w);
    vinfo_decref(w, po);
    return r;
}

/* the miss of a read: KeyError, or the default */
static vinfo_t *
shk_missing(PsycoObject *po, vinfo_t *key, int op, vinfo_t *dflt)
{
    if (op == TABLE_GETITEM)
        return key_error(po, key);
    vinfo_incref(dflt);
    return dflt;
}

/* d[key], d.get(key, dflt), key in d of checked shared-keys dict v of
   layout l, by key a constant str its keys hold at entry e, of format
   'kind': compiled */
static vinfo_t *
shk_read_known(PsycoObject *po, vinfo_t *v, vinfo_t *key, long e, int kind,
               int op, vinfo_t *dflt)
{
    vinfo_t *used = table_len(po, v), *entries, *w = NULL;
    condition_code_t cc =
        used == NULL ? CC_ERROR : integer_cmp_i(po, used, e, Py_GT);
    vinfo_xdecref(used, po);
    if (cc == CC_ERROR)
        return NULL;
    if (op == TABLE_CONTAINS)
        return psyco_vinfo_condition(po, cc);
    if (!runtime_condition_t(po, cc))
        return shk_missing(po, key, op, dflt);
    if (LE_SLOT_HOLDS(kind) || kind == LE_SLOT_INT ||
        kind == LE_SLOT_FLOAT || kind == LE_SLOT_BOOL) {
        entries = table_field(po, v, DTABLE_ENTRIES);
        if (entries == NULL)
            return NULL;
        w = psyco_get_field_offset(po, entries, CDICT_word,
                                   (2 * e + 1) * sizeof(uintptr_t));
        vinfo_decref(entries, po);
        if (w == NULL)
            return NULL;
    }
    return PsycoCompact_KindValue(po, v, kind, w);
}

/* d[key], d.get(key, dflt), key in d where d is in the shared-keys form
   and key an exact str: as table_read_in */
static vinfo_t *
shk_read(PsycoObject *po, vinfo_t *v, vinfo_t *key, int op, vinfo_t *dflt)
{
    le_layout_t *l;
    PyTypeObject *tk;
    vinfo_t *hash, *word, *e, *r;
    condition_code_t cc;
    int k;
    if (!table_form_on() || !PsycoInstance_IsCompact(v) ||
        Psyco_KnownType(v) != &PyDict_Type)
        return PSYCO_ITEM_REAL;
    if (!key_type(po, key, &tk))
        return NULL;
    if (tk != &PyUnicode_Type)
        return PSYCO_ITEM_REAL;
    if (shk_megamorphic(v)) {
        r = shk_any_find(po, v, key, op != TABLE_CONTAINS, &cc);
        if (r == NULL)
            return NULL;
        if (op == TABLE_CONTAINS) {
            vinfo_decref(r, po);
            return psyco_vinfo_condition(po, INVERT_CC(cc));
        }
        if (runtime_condition_f(po, cc)) {
            vinfo_decref(r, po);
            return shk_missing(po, key, op, dflt);
        }
        e = PsycoCompact_ValueTaken(po, r);
        vinfo_decref(r, po);
        return e;
    }
    k = shk_check(po, v, &l);
    if (k <= 0)
        return k < 0 ? NULL : PSYCO_ITEM_REAL;
    if (is_compiletime(key->source)) {
        /* its keys grow: a replay reads what the compile read */
        long at = le_shared_keys_find(
            l->shared, (PyObject *)CompileTime_Get(key->source)->value);
        int kind;
        LE_LOG_READ(po, at, 0);
        kind = at >= 0 ? l->rkinds[2 * at + 1] : LE_SLOT_UNSET;
        LE_LOG_READ(po, kind, 0);
        if (kind != LE_SLOT_UNSET)
            return shk_read_known(po, v, key, at, kind, op, dflt);
    }
    hash = dict_hash(po, key);
    if (hash == NULL)
        return NULL;
    word = key_word(po, key);
    e = word == NULL ? NULL
                     : psyco_generic_call(
                           po, le_shared_find,
                           CfReturnTypeLong | CfNoPython | CfNoBlock, "vvv",
                           v->array->items[iCOMPACT_BLOCK], word, hash);
    vinfo_xdecref(word, po);
    vinfo_decref(hash, po);
    if (e == NULL)
        return NULL;
    cc = integer_cmp_i(po, e, 0, op == TABLE_CONTAINS ? Py_GE : Py_LT);
    if (cc == CC_ERROR) {
        vinfo_decref(e, po);
        return NULL;
    }
    if (op == TABLE_CONTAINS) {
        vinfo_decref(e, po);
        return psyco_vinfo_condition(po, cc);
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(e, po);
        return shk_missing(po, key, op, dflt);
    }
    assert_nonneg(e);
    r = shk_value_rt(po, v, e);
    vinfo_decref(e, po);
    return r;
}

/* d.setdefault(key, dflt) of a dict in the shared-keys form, key an
   exact str: as table_take_in */
static vinfo_t *
shk_setdefault(PsycoObject *po, vinfo_t *v, vinfo_t *key, vinfo_t *dflt)
{
    le_layout_t *l;
    PyTypeObject *tk;
    vinfo_t *hash, *word, *e, *w, *r;
    condition_code_t cc;
    int k, kind;
    if (!table_form_on() || !PsycoInstance_IsCompact(v) ||
        Psyco_KnownType(v) != &PyDict_Type)
        return PSYCO_ITEM_REAL;
    if (!key_type(po, key, &tk))
        return NULL;
    if (tk != &PyUnicode_Type)
        return PSYCO_ITEM_REAL;
    if (shk_megamorphic(v)) {
        r = shk_any_find(po, v, key, true, &cc);
        if (r == NULL)
            return NULL;
        if (!runtime_condition_f(po, cc)) {
            e = PsycoCompact_ValueTaken(po, r);
            vinfo_decref(r, po);
            return e;
        }
        vinfo_decref(r, po);
        kind = shk_format(po, dflt, &w);
        if (kind < 0)
            return NULL;
        word = key_word(po, key);
        r = word == NULL || !PsycoCompact_OwnBorrowed(po, NULL)
                ? NULL
                : psyco_generic_call(po, le_dict_any_store,
                                     CfReturnTypeLong | CfPyErrIfMinus1, "vvvl",
                                     v->array->items[iCOMPACT_BLOCK], word, w,
                                     (long)kind);
        vinfo_xdecref(word, po);
        vinfo_decref(w, po);
        if (r == NULL)
            return NULL;
        vinfo_decref(r, po);
        vinfo_incref(dflt);
        return dflt;
    }
    k = shk_check(po, v, &l);
    if (k <= 0)
        return k < 0 ? NULL : PSYCO_ITEM_REAL;
    hash = dict_hash(po, key);
    if (hash == NULL)
        return NULL;
    word = key_word(po, key);
    e = word == NULL ? NULL
                     : psyco_generic_call(
                           po, le_shared_find,
                           CfReturnTypeLong | CfNoPython | CfNoBlock, "vvv",
                           v->array->items[iCOMPACT_BLOCK], word, hash);
    vinfo_xdecref(word, po);
    vinfo_decref(hash, po);
    if (e == NULL)
        return NULL;
    cc = integer_cmp_i(po, e, 0, Py_LT);
    if (cc == CC_ERROR) {
        vinfo_decref(e, po);
        return NULL;
    }
    if (!runtime_condition_f(po, cc)) {
        assert_nonneg(e);
        r = shk_value_rt(po, v, e);
        vinfo_decref(e, po);
        return r;
    }
    vinfo_decref(e, po);
    kind = shk_format(po, dflt, &w);
    if (kind < 0)
        return NULL;
    /* the default made ready may have made v real */
    k = shk_check(po, v, &l);
    r = k < 0 ? NULL : k == 0 ? PSYCO_ITEM_REAL : shk_put(po, v, key, w, kind);
    vinfo_decref(w, po);
    if (r == NULL || r == PSYCO_ITEM_REAL)
        return r;
    vinfo_incref(dflt);
    return dflt;
}

/* d[key], d.get(key, dflt), key in d */
static vinfo_t *
table_read_in(PsycoObject *po, vinfo_t *v, vinfo_t *key, int op, vinfo_t *dflt)
{
    vinfo_t *hash, *word, *ix, *r;
    condition_code_t cc;
    bool record = fusing_taken(po) == 1;
    int k;
    r = shk_read(po, v, key, op, dflt);
    if (r != PSYCO_ITEM_REAL)
        return r;
    k = table_form(po, v);
    if (k <= 0)
        return k < 0 ? NULL : PSYCO_ITEM_REAL;
    k = table_prepare(po, v, key, &hash, &word);
    if (k <= 0) {
        vinfo_xdecref(hash, po);
        vinfo_xdecref(word, po);
        return k < 0 ? NULL : PSYCO_ITEM_REAL;
    }
    ix = table_find_first(po, v, key, hash, &word, false, false);
    vinfo_decref(hash, po);
    if (ix == NULL || ix == PSYCO_ITEM_REAL) {
        vinfo_xdecref(word, po);
        return ix;
    }
    cc = integer_cmp_i(po, ix, 0, Py_LT);
    if (cc == CC_ERROR) {
        vinfo_decref(ix, po);
        vinfo_decref(word, po);
        return NULL;
    }
    if (record && runtime_condition_f(po, cc))
        cc = CC_ALWAYS_TRUE;
    else if (record) {
        assert_nonneg(ix);
        if (!table_record(po, v, word, ix)) {
            vinfo_decref(ix, po);
            vinfo_decref(word, po);
            return NULL;
        }
        cc = CC_ALWAYS_FALSE;
    }
    vinfo_decref(word, po);
    if (op == TABLE_CONTAINS) {
        r = psyco_vinfo_condition(po, cc);
        vinfo_decref(ix, po);
        /* r is 1 where missing */
        cc = r == NULL ? CC_ERROR : integer_cmp_i(po, r, 0, Py_EQ);
        vinfo_xdecref(r, po);
        return cc == CC_ERROR ? NULL : psyco_vinfo_condition(po, cc);
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(ix, po);
        if (op == TABLE_GETITEM)
            return key_error(po, key);
        vinfo_incref(dflt);
        return dflt;
    }
    assert_nonneg(ix);
    r = table_value(po, v, ix);
    vinfo_decref(ix, po);
    return r;
}

/* le_dict_replace of entry ix of checked table dict v by object vw, not
   a compact value's word, compiled: VINFO_OK, or NULL on an error */
static vinfo_t *
table_replace(PsycoObject *po, vinfo_t *v, vinfo_t *ix, vinfo_t *vw)
{
    vinfo_t *entries = table_field(po, v, DTABLE_ENTRIES), *at, *old = NULL;
    condition_code_t cc;
    bool ok;
    if (entries == NULL)
        return NULL;
    at = integer_add(po, ix, ix, false);
    if (at != NULL) {
        vinfo_t *next = integer_add_i(po, at, 1, false);
        vinfo_decref(at, po);
        at = next;
    }
    old =
        at == NULL ? NULL : psyco_get_field_array(po, entries, CDICT_word, at);
    ok = old != NULL;
    if (ok) {
        psyco_incref_v(po, vw);
        ok = psyco_put_field_array(po, entries, CDICT_word, at, vw);
    }
    vinfo_xdecref(at, po);
    vinfo_decref(entries, po);
    if (!ok) {
        vinfo_xdecref(old, po);
        return NULL;
    }
    {
        vinfo_t *tag = vinfo_new(CompileTime_New(LE_COMPACT_TAG));
        vinfo_t *bit = integer_and(po, old, tag);
        vinfo_decref(tag, po);
        cc = bit == NULL ? CC_ERROR : integer_non_null(po, bit);
        vinfo_xdecref(bit, po);
    }
    if (cc == CC_ERROR) {
        vinfo_decref(old, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        ok = psyco_generic_call(po, le_dict_word_drop, CfNoReturnValue, "v",
                                old) != NULL;
        vinfo_decref(old, po);
        return ok ? VINFO_OK : NULL;
    }
    psyco_decref_rt(po, old);
    vinfo_decref(old, po);
    return VINFO_OK;
}

/* d[key] = value: VINFO_OK; 'fresh' for a display's store */
static vinfo_t *
table_store_in(PsycoObject *po, vinfo_t *v, vinfo_t *key, vinfo_t *value,
               bool fresh)
{
    vinfo_t *hash, *word, *ix, *vw = NULL, *r = NULL;
    condition_code_t cc;
    bool fused = fusing_taken(po) == 2;
    int k;
    /* hashing the key promotes types, which restarts the instruction:
       before making the value ready, which may run code */
    if (!PsycoDict_KeyTypesKnown(po, key))
        return NULL;
    r = shk_store(po, v, key, value);
    if (r != PSYCO_ITEM_REAL)
        return r;
    r = NULL;
    if (!PsycoCompact_Ready(po, value))
        return NULL;
    k = table_form(po, v);
    if (k <= 0)
        return k < 0 ? NULL : PSYCO_ITEM_REAL;
    k = table_prepare(po, v, key, &hash, &word);
    if (k <= 0) {
        vinfo_xdecref(hash, po);
        vinfo_xdecref(word, po);
        return k < 0 ? NULL : PSYCO_ITEM_REAL;
    }
    ix = fused ? table_recorded(po, v, word) : VINFO_OK;
    if (ix == VINFO_OK)
        ix = table_find_first(po, v, key, hash, &word, true, fresh);
    if (ix == NULL || ix == PSYCO_ITEM_REAL) {
        r = ix;
        goto done;
    }
    vw =
        PsycoInstance_IsCompact(value)
            ? integer_add_i(po, value->array->items[iCOMPACT_BLOCK],
                            LE_COMPACT_TAG, true)
            : (compute_vinfo(value, po) ? (vinfo_incref(value), value) : NULL);
    cc = vw == NULL ? CC_ERROR : integer_cmp_i(po, ix, 0, Py_LT);
    if (cc == CC_ERROR)
        goto done;
    if (runtime_condition_f(po, cc))
        r = psyco_generic_call(
            po, le_dict_insert, CfCommonIntZeroOk | CfNoPython | CfNoBlock,
            "vvvv", v->array->items[iCOMPACT_BLOCK], word, hash, vw);
    else if (!PsycoInstance_IsCompact(value)) {
        /* compiled: the old value let go may run Python */
        if (PsycoCompact_OwnBorrowed(po, NULL))
            r = table_replace(po, v, ix, vw);
    }
    else {
        if (PsycoCompact_OwnBorrowed(po, NULL))
            r = psyco_generic_call(po, le_dict_replace, CfNoReturnValue, "vvv",
                                   v->array->items[iCOMPACT_BLOCK], ix, vw);
    }
    if (r != NULL)
        r = VINFO_OK;
done:
    vinfo_xdecref(vw, po);
    if (ix != PSYCO_ITEM_REAL)
        vinfo_xdecref(ix, po);
    vinfo_decref(hash, po);
    vinfo_xdecref(word, po);
    return r;
}

/* del d[key] (dflt NULL, 'pop' false), d.pop(key[, dflt]) ('pop'),
   d.setdefault(key, dflt) ('pop' false, dflt given) */
enum { TABLE_DEL, TABLE_POP, TABLE_SETDEFAULT };
static vinfo_t *
table_take_in(PsycoObject *po, vinfo_t *v, vinfo_t *key, int op, vinfo_t *dflt)
{
    vinfo_t *hash, *word, *ix, *r = NULL, *vw = NULL;
    condition_code_t cc;
    int k;
    if (op == TABLE_SETDEFAULT && !PsycoCompact_Ready(po, dflt))
        return NULL;
    if (op == TABLE_SETDEFAULT) {
        r = shk_setdefault(po, v, key, dflt);
        if (r != PSYCO_ITEM_REAL)
            return r;
        r = NULL;
    }
    k = table_form(po, v);
    if (k <= 0)
        return k < 0 ? NULL : PSYCO_ITEM_REAL;
    if (op == TABLE_POP) {
        /* an empty dict's pop hashes nothing */
        vinfo_t *used = table_field(po, v, DTABLE_USED);
        cc = used == NULL ? CC_ERROR : integer_cmp_i(po, used, 0, Py_EQ);
        vinfo_xdecref(used, po);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc)) {
            if (dflt == NULL)
                return key_error(po, key);
            vinfo_incref(dflt);
            return dflt;
        }
    }
    k = table_prepare(po, v, key, &hash, &word);
    if (k <= 0) {
        vinfo_xdecref(hash, po);
        vinfo_xdecref(word, po);
        return k < 0 ? NULL : PSYCO_ITEM_REAL;
    }
    ix = table_find(po, v, key, hash, &word, op == TABLE_SETDEFAULT);
    if (ix == NULL || ix == PSYCO_ITEM_REAL) {
        r = ix;
        goto done;
    }
    cc = integer_cmp_i(po, ix, 0, Py_LT);
    if (cc == CC_ERROR)
        goto done;
    if (runtime_condition_f(po, cc)) {
        if (op == TABLE_SETDEFAULT) {
            vw = PsycoInstance_IsCompact(dflt)
                     ? integer_add_i(po, dflt->array->items[iCOMPACT_BLOCK],
                                     LE_COMPACT_TAG, true)
                     : (compute_vinfo(dflt, po) ? (vinfo_incref(dflt), dflt)
                                                : NULL);
            if (vw != NULL &&
                psyco_generic_call(po, le_dict_insert,
                                   CfCommonIntZeroOk | CfNoPython | CfNoBlock,
                                   "vvvv", v->array->items[iCOMPACT_BLOCK],
                                   word, hash, vw) != NULL) {
                vinfo_incref(dflt);
                r = dflt;
            }
        }
        else if (dflt == NULL)
            key_error(po, key);
        else {
            vinfo_incref(dflt);
            r = dflt;
        }
        goto done;
    }
    assert_nonneg(ix);
    if (op == TABLE_SETDEFAULT) {
        r = table_value(po, v, ix);
        goto done;
    }
    if (!PsycoCompact_OwnBorrowed(po, NULL))
        goto done;
    if (op == TABLE_DEL) {
        if (psyco_generic_call(po, le_dict_delete, CfNoReturnValue, "vv",
                               v->array->items[iCOMPACT_BLOCK], ix) != NULL)
            r = VINFO_OK;
    }
    else {
        vinfo_t *w =
            psyco_generic_call(po, le_dict_pop, CfReturnTypeLong, "vv",
                               v->array->items[iCOMPACT_BLOCK], ix);
        if (w != NULL) {
            r = PsycoCompact_ValueTaken(po, w);
            vinfo_decref(w, po);
        }
    }
done:
    vinfo_xdecref(vw, po);
    if (ix != PSYCO_ITEM_REAL)
        vinfo_xdecref(ix, po);
    vinfo_decref(hash, po);
    vinfo_xdecref(word, po);
    return r;
}

/* len(d) of a checked table dict */
static vinfo_t *
table_len(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *used = table_field(po, v, DTABLE_USED);
    if (used != NULL)
        assert_nonneg(used);
    return used;
}

/* A table operation keeps a compact tuple key's items read from its hash
   to its last comparison (pr.kept_key), dropping them once it ends: a
   promotion of an item's type, which restarts the instruction, must
   still be known when the probe compares the key. */
static vinfo_t *
key_kept(PsycoObject *po, vinfo_t *key, vinfo_t *outer, vinfo_t *r)
{
    po->pr.kept_key = outer;
    if (r != NULL)
        PsycoTuple_CompactDone(po, key);
    return r;
}

static vinfo_t *
table_read(PsycoObject *po, vinfo_t *v, vinfo_t *key, int op, vinfo_t *dflt)
{
    vinfo_t *outer = po->pr.kept_key;
    po->pr.kept_key = key;
    return key_kept(po, key, outer, table_read_in(po, v, key, op, dflt));
}

static vinfo_t *
table_store(PsycoObject *po, vinfo_t *v, vinfo_t *key, vinfo_t *value,
            bool fresh)
{
    vinfo_t *outer = po->pr.kept_key;
    po->pr.kept_key = key;
    return key_kept(po, key, outer, table_store_in(po, v, key, value, fresh));
}

static vinfo_t *
table_take(PsycoObject *po, vinfo_t *v, vinfo_t *key, int op, vinfo_t *dflt)
{
    vinfo_t *outer = po->pr.kept_key;
    po->pr.kept_key = key;
    return key_kept(po, key, outer, table_take_in(po, v, key, op, dflt));
}

DEFINEFN
bool
PsycoDict_TableStore(PsycoObject *po, vinfo_t *d, vinfo_t *key, vinfo_t *value)
{
    vinfo_t *r = table_store(po, d, key, value, true);
    /* a display's dict joins the frame only once made: a call while it
       is filled, finding no compact instance there, said none was */
    po->pr.instances = 1;
    if (r == PSYCO_ITEM_REAL)
        return psyco_generic_call(po, PyDict_SetItem, CfCommonIntZeroOk, "vvv",
                                  d, key, value) != NULL;
    return r != NULL;
}

/*** Iterating a table dict ***/

/* A virtual iterator of a table dict, of type PyDictIterKey_Type,
   PyDictIterValue_Type or PyDictIterItem_Type: dictiterobject's fields
   (the dict, or 0 once exhausted; its size when the iterator was made;
   the next entry; the items left). Made real, it is the real dict's
   iterator in that state: the real dict keeps the table's entries in
   their places (compact.c:dict_table_fill), so the state is the same.
   Compiled code makes it real, and lets CPython's step raise, where the
   dict changed size or its entries ran out early (keys changed during
   iteration), or C code made the dict real. A view of a table dict
   (keys(), values(), items()) is virtual too, until something but its
   iteration needs it. */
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
#define iDICTVIEW_DICT (iOB_TYPE + 1)
#define DICTVIEW_TOTAL (iOB_TYPE + 2)

static source_virtual_t psyco_computed_dictiter;
static source_virtual_t psyco_computed_dictview;
/* whether dictiterobject's layout is le_dictiter_t's, checked at start-up */
static bool dictiter_known = false;
static PyObject *view_names[3];

static bool
dictiter_layout_matches(void)
{
    PyObject *d = PyDict_New(), *it = NULL;
    bool ok = d != NULL && PyDict_SetItem(d, Py_None, Py_None) == 0 &&
              (it = PyObject_GetIter(d)) != NULL &&
              Py_TYPE(it) == &PyDictIterKey_Type;
    if (ok) {
        le_dictiter_t *di = (le_dictiter_t *)it;
        ok = di->di_dict == (PyDictObject *)d && di->di_used == 1 &&
             di->di_pos == 0 && di->di_result == NULL && di->len == 1;
    }
    Py_XDECREF(it);
    Py_XDECREF(d);
    PyErr_Clear();
    return ok;
}

/* which of keys, values and items an iterator or view type is */
static int
view_kind(PyTypeObject *tp)
{
    if (tp == &PyDictIterKey_Type || tp == &PyDictKeys_Type)
        return 0;
    if (tp == &PyDictIterValue_Type || tp == &PyDictValues_Type)
        return 1;
    return 2;
}

static PyTypeObject *const iter_types[3] = {
    &PyDictIterKey_Type, &PyDictIterValue_Type, &PyDictIterItem_Type};

/* the view of real dict d of kind 'kind' */
static PyObject *
cimpl_dict_view(PyObject *d, long kind)
{
    return PyObject_CallMethodObjArgs(d, view_names[kind], NULL);
}

/* iter() of real dict d's view of kind 'kind', at an iterator's state */
static PyObject *
cimpl_dictiter_at(PyObject *d, long kind, Py_ssize_t used, Py_ssize_t pos,
                  Py_ssize_t len)
{
    PyObject *view = kind == 0 ? (Py_INCREF(d), d) : cimpl_dict_view(d, kind);
    PyObject *it = view == NULL ? NULL : PyObject_GetIter(view);
    Py_XDECREF(view);
    if (it != NULL) {
        le_dictiter_t *di = (le_dictiter_t *)it;
        di->di_used = used;
        di->di_pos = pos;
        di->len = len;
    }
    return it;
}

/* an exhausted iterator of kind 'kind', as dictiter_iternext leaves one */
static PyObject *
cimpl_dictiter_exhausted(long kind)
{
    PyObject *empty = PyDict_New(), *it;
    if (empty == NULL)
        return NULL;
    it = cimpl_dictiter_at(empty, kind, 0, 0, 0);
    Py_DECREF(empty);
    if (it != NULL)
        Py_CLEAR(((le_dictiter_t *)it)->di_dict);
    return it;
}

static bool
compute_dictiter(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *d = v->array->items[iDICTITER_DICT], *newobj;
    long kind = view_kind(
        (PyTypeObject *)CompileTime_Get(v->array->items[iOB_TYPE]->source)
            ->value);
    if (psyco_knowntobe(d, 0))
        newobj = psyco_generic_call(po, cimpl_dictiter_exhausted,
                                    CfCommonNewRefPyObject, "l", kind);
    else
        newobj = psyco_generic_call(
            po, cimpl_dictiter_at, CfCommonNewRefPyObject, "vlvvv", d, kind,
            v->array->items[iDICTITER_USED], v->array->items[iDICTITER_POS],
            v->array->items[iDICTITER_LEN]);
    if (newobj == NULL)
        return false;
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_move(po, v, newobj);
    return true;
}

static bool
compute_dictview(PsycoObject *po, vinfo_t *v)
{
    long kind = view_kind(
        (PyTypeObject *)CompileTime_Get(v->array->items[iOB_TYPE]->source)
            ->value);
    vinfo_t *newobj =
        psyco_generic_call(po, cimpl_dict_view, CfCommonNewRefPyObject, "vl",
                           v->array->items[iDICTVIEW_DICT], kind);
    if (newobj == NULL)
        return false;
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_move(po, v, newobj);
    return true;
}

/* 1 where v is a table dict, 2 where it is in the shared-keys form,
   checked, whose entries are read as a table's; 0 where it is neither,
   or C code made it real; -1 on an error */
static int
iter_check(PsycoObject *po, vinfo_t *v)
{
    le_layout_t *l;
    int r;
    if (!PsycoInstance_IsCompact(v) || Psyco_KnownType(v) != &PyDict_Type)
        return 0;
    r = PsycoCompact_Check(po, v, &l);
    if (r <= 0)
        return r;
    return is_table_layout(l) ? 1 : l->shared != NULL ? 2 : 0;
}

/* the value of entry ix of d, checked by iter_check as 'form' */
static vinfo_t *
iter_value(PsycoObject *po, vinfo_t *d, vinfo_t *ix, int form)
{
    return form == 2 ? shk_value_rt(po, d, ix) : table_value(po, d, ix);
}

/* a virtual iterator of kind 'kind' of checked table dict d */
static vinfo_t *
dictiter_new(PsycoObject *po, vinfo_t *d, int kind)
{
    vinfo_t *it, *used, *zero;
    used = table_len(po, d);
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

/* dict_iter */
static vinfo_t *
pdict_iter(PsycoObject *po, vinfo_t *v)
{
    switch (dictiter_known ? iter_check(po, v) : 0) {
        case 1:
        case 2:
            return dictiter_new(po, v, 0);
        case -1:
            return NULL;
    }
    return psyco_generic_call(po, PyDict_Type.tp_iter, CfCommonNewRefPyObject,
                              "v", v);
}

/* keys(), values(), items() of a table dict: a virtual view */
static vinfo_t *
dict_view(PsycoObject *po, vinfo_t *self, int kind, PyCFunction cfunc)
{
    static PyTypeObject *const view_types[3] = {
        &PyDictKeys_Type, &PyDictValues_Type, &PyDictItems_Type};
    vinfo_t *v;
    switch (dictiter_known ? iter_check(po, self) : 0) {
        case 1:
        case 2:
            v = vinfo_new(VirtualTime_New(&psyco_computed_dictview));
            v->array = array_new(DICTVIEW_TOTAL);
            v->array->items[iOB_TYPE] =
                vinfo_new(CompileTime_New((long)view_types[kind]));
            vinfo_incref(self);
            v->array->items[iDICTVIEW_DICT] = self;
            return v;
        case -1:
            return NULL;
    }
    return psyco_generic_call(po, cfunc, CfCommonNewRefPyObject, "vl", self,
                              0L);
}

static PyCFunction cfunc_dict_keys, cfunc_dict_values, cfunc_dict_items;

static vinfo_t *
pdict_keys(PsycoObject *po, vinfo_t *self, vinfo_t *noarg)
{
    return dict_view(po, self, 0, cfunc_dict_keys);
}

static vinfo_t *
pdict_values(PsycoObject *po, vinfo_t *self, vinfo_t *noarg)
{
    return dict_view(po, self, 1, cfunc_dict_values);
}

static vinfo_t *
pdict_items(PsycoObject *po, vinfo_t *self, vinfo_t *noarg)
{
    return dict_view(po, self, 2, cfunc_dict_items);
}

/* a view's tp_iter: of a virtual view of a table dict, the virtual
   iterator */
static vinfo_t *
dictview_iter(PsycoObject *po, vinfo_t *v, getiterfunc fn)
{
    if (v->source == VirtualTime_New(&psyco_computed_dictview)) {
        vinfo_t *d = v->array->items[iDICTVIEW_DICT];
        PyTypeObject *tp =
            (PyTypeObject *)CompileTime_Get(v->array->items[iOB_TYPE]->source)
                ->value;
        switch (iter_check(po, d)) {
            case 1:
            case 2:
                return dictiter_new(po, d, view_kind(tp));
            case -1:
                return NULL;
        }
    }
    return psyco_generic_call(po, fn, CfCommonNewRefPyObject, "v", v);
}

static vinfo_t *
pdictkeys_iter(PsycoObject *po, vinfo_t *v)
{
    return dictview_iter(po, v, PyDictKeys_Type.tp_iter);
}

static vinfo_t *
pdictvalues_iter(PsycoObject *po, vinfo_t *v)
{
    return dictview_iter(po, v, PyDictValues_Type.tp_iter);
}

static vinfo_t *
pdictitems_iter(PsycoObject *po, vinfo_t *v)
{
    return dictview_iter(po, v, PyDictItems_Type.tp_iter);
}

static vinfo_t *
dictiter_stop(PsycoObject *po)
{
    PycException_SetVInfo(po, PyExc_StopIteration, psyco_vi_None());
    return NULL;
}

/* dictiter_iternextkey, value and item, on the virtual iterator */
static vinfo_t *
dictiter_next(PsycoObject *po, vinfo_t *it, iternextfunc fn)
{
    vinfo_t *d, *used, *i, *next, *left, *r = NULL;
    condition_code_t cc;
    int kind, form;
    if (it->source != VirtualTime_New(&psyco_computed_dictiter))
        goto real;
    d = it->array->items[iDICTITER_DICT];
    if (psyco_knowntobe(d, 0))
        return dictiter_stop(po);
    switch (form = iter_check(po, d)) {
        case 1:
        case 2:
            break;
        case 0:
            goto real;
        default:
            return NULL;
    }
    used = table_len(po, d);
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
        /* as dictiter_iternextkey: the dict dropped */
        vinfo_decref(i, po);
        vinfo_setitem(po, it, iDICTITER_DICT, psyco_vi_Zero());
        return dictiter_stop(po);
    }
    /* an entry where none was left: CPython's error, from its own step */
    cc = integer_cmp_i(po, it->array->items[iDICTITER_LEN], 0, Py_EQ);
    if (cc == CC_ERROR) {
        vinfo_decref(i, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(i, po);
        goto real;
    }
    assert_nonneg(i);
    kind = view_kind(
        (PyTypeObject *)CompileTime_Get(it->array->items[iOB_TYPE]->source)
            ->value);
    if (kind == 0) {
        vinfo_t *w = table_word(po, d, i, 0);
        r = w == NULL ? NULL
                      : PsycoCompact_Value(po, w, PsycoCompact_LenderOf(d));
        vinfo_xdecref(w, po);
    }
    else if (kind == 1)
        r = iter_value(po, d, i, form);
    else {
        vinfo_t *w = table_word(po, d, i, 0), *kv[2];
        kv[0] = w == NULL
                    ? NULL
                    : PsycoCompact_Value(po, w, PsycoCompact_LenderOf(d));
        vinfo_xdecref(w, po);
        kv[1] = kv[0] == NULL ? NULL : iter_value(po, d, i, form);
        if (kv[1] != NULL)
            r = PsycoTuple_New(2, kv);
        vinfo_xdecref(kv[0], po);
        vinfo_xdecref(kv[1], po);
    }
    next = r == NULL ? NULL : integer_add_i(po, i, 1, false);
    left = next == NULL
               ? NULL
               : integer_add_i(po, it->array->items[iDICTITER_LEN], -1, false);
    vinfo_decref(i, po);
    if (left == NULL) {
        vinfo_xdecref(next, po);
        vinfo_xdecref(r, po);
        return NULL;
    }
    vinfo_setitem(po, it, iDICTITER_POS, next);
    vinfo_setitem(po, it, iDICTITER_LEN, left);
    return r;
real:
    return psyco_generic_call(po, fn, CfCommonIterNext, "v", it);
}

static vinfo_t *
pdictiter_nextkey(PsycoObject *po, vinfo_t *it)
{
    return dictiter_next(po, it, PyDictIterKey_Type.tp_iternext);
}

static vinfo_t *
pdictiter_nextvalue(PsycoObject *po, vinfo_t *it)
{
    return dictiter_next(po, it, PyDictIterValue_Type.tp_iternext);
}

static vinfo_t *
pdictiter_nextitem(PsycoObject *po, vinfo_t *it)
{
    return dictiter_next(po, it, PyDictIterItem_Type.tp_iternext);
}

static void
table_init(void)
{
    if (!table_form_on())
        return;
    dictiter_known = dictiter_layout_matches();
    if (!dictiter_known) {
#if ALL_CHECKS
        fprintf(stderr,
                "lejit: dict iterators differ from CPython's here: "
                "iterating a dict makes it real\n");
#endif
        return;
    }
    view_names[0] = PyUnicode_InternFromString("keys");
    view_names[1] = PyUnicode_InternFromString("values");
    view_names[2] = PyUnicode_InternFromString("items");
    Psyco_DefineMeta(PyDict_Type.tp_iter, pdict_iter);
    Psyco_DefineMeta(PyDictKeys_Type.tp_iter, pdictkeys_iter);
    Psyco_DefineMeta(PyDictValues_Type.tp_iter, pdictvalues_iter);
    Psyco_DefineMeta(PyDictItems_Type.tp_iter, pdictitems_iter);
    Psyco_DefineMeta(PyDictIterKey_Type.tp_iternext, pdictiter_nextkey);
    Psyco_DefineMeta(PyDictIterValue_Type.tp_iternext, pdictiter_nextvalue);
    Psyco_DefineMeta(PyDictIterItem_Type.tp_iternext, pdictiter_nextitem);
    cfunc_dict_keys =
        Psyco_DefineMethodFn(&PyDict_Type, "keys", METH_NOARGS, &pdict_keys);
    cfunc_dict_values = Psyco_DefineMethodFn(&PyDict_Type, "values",
                                             METH_NOARGS, &pdict_values);
    cfunc_dict_items =
        Psyco_DefineMethodFn(&PyDict_Type, "items", METH_NOARGS, &pdict_items);
    INIT_SVIRTUAL_NOCALL(psyco_computed_dictiter, compute_dictiter, 1);
    INIT_SVIRTUAL_NOCALL(psyco_computed_dictview, compute_dictview, 1);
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
    if (shk_megamorphic(mp))
        return psyco_generic_call(
            po, le_dict_any_len,
            CfReturnTypeLong | CfNotNegative | CfNoPython | CfNoBlock, "v",
            mp->array->items[iCOMPACT_BLOCK]);
    if (PsycoInstance_IsCompact(mp)) {
        le_layout_t *l;
        int r = PsycoCompact_Check(po, mp, &l);
        if (r < 0)
            return NULL;
        if (r > 0 && (is_table_layout(l) || l->shared != NULL))
            return table_len(po, mp);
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
    if ((nargs == 1 || nargs == 2) && table_wanted(self) &&
        !(is_shaped(self) && const_key(PsycoTuple_GET_ITEM(vargs, 0)))) {
        vinfo_t *dflt =
            nargs == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : psyco_vi_None();
        vinfo_t *r = table_take(po, self, PsycoTuple_GET_ITEM(vargs, 0),
                                TABLE_SETDEFAULT, dflt);
        if (nargs != 2)
            vinfo_decref(dflt, po);
        if (r != PSYCO_ITEM_REAL)
            return r;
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

/* 'missing': a key a subscript didn't find, whose KeyError compiled code
   raises virtual; a value no dict holds, as nothing else can reach it */
static PyObject key_missing = {.ob_refcnt = 1, .ob_type = &PyBaseObject_Type};

static PyObject *
missing(void)
{
    Py_INCREF(&key_missing);
    return &key_missing;
}

/* d[k] for an exact dict and a key whose hash and compare run no Python
   (an exact int): the value, or 'missing' */
static PyObject *
cimpl_dict_getitem_known(PyObject *mp, PyObject *key)
{
    PyObject *value = PyDict_GetItemWithError(mp, key);
    if (value == NULL)
        return PyErr_Occurred() ? NULL : missing();
    Py_INCREF(value);
    return value;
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
    if (ix < 0)
        return missing(); /* dict_subscript's KeyError, raised virtual */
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

/* d[key] = a float of fval or an int of ival, the store of a fused pair:
   written into the value the get found in place where compiled code
   would write it (pobject.h:PsycoObject_ComputeOver), else a new number
   stored */
static int
dictstr_setnumber(PyDictObject *mp, PyObject *key, bool is_float, double fval,
                  long ival)
{
    PyObject *v;
    int r;
    if (!le_dict_watched(mp) && recorded(mp, key, -1, 0, 0)) {
        v = le_dict_key_slot((le_dictkeys_t *)mp->ma_keys, probed.ix)[1];
        if (is_float ? le_float_write_over(v, fval)
                     : le_long_write_over(v, ival)) {
            probed.mp = NULL;
#if LE_HAS_DICT_VERSION_TAG
            mp->ma_version_tag = le_dict_version += LE_DICT_VERSION_STEP;
#endif
            return 0;
        }
    }
    v = is_float ? PyFloat_FromDouble(fval) : PyLong_FromLong(ival);
    if (v == NULL) {
        probed.mp = NULL;
        return -1;
    }
    r = cimpl_dictstr_setitem(mp, key, v, 1);
    Py_DECREF(v);
    return r;
}

static int
cimpl_dictstr_setfloat(PyDictObject *mp, PyObject *key, double fval)
{
    return dictstr_setnumber(mp, key, true, fval, 0);
}

static int
cimpl_dictstr_setint(PyDictObject *mp, PyObject *key, long ival)
{
    return dictstr_setnumber(mp, key, false, 0.0, ival);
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

/* r, a subscript's result, or NULL with the virtual KeyError(key) raised
   on the branch where it is 'missing' */
static vinfo_t *
unless_missing(PsycoObject *po, vinfo_t *r, vinfo_t *key)
{
    bool miss;
    r = unless_needed(po, r, (long)&key_missing, &miss);
    if (miss)
        return key_error(po, key);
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
           !PsycoInstance_IsCompact(mp) &&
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
    return unless_missing(
        po,
        psyco_generic_call(po, cimpl_dictstr_getitem, CfCommonNewRefPyObject,
                           "vvl", mp, key, (long)record),
        key);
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
    if (fused && PsycoObject_Reusable(value)) {
        if (value->source == VirtualTime_New(&psyco_computed_float))
            return psyco_generic_call(
                       po, cimpl_dictstr_setfloat, CfCommonIntZeroOk, "vvd",
                       mp, key, value->array->items[iFLOAT_OB_FVAL]) != NULL;
        return psyco_generic_call(po, cimpl_dictstr_setint, CfCommonIntZeroOk,
                                  "vvv", mp, key,
                                  value->array->items[iLONG_VALUE]) != NULL;
    }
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
    if (r > 0 && e >= 0)
        return PsycoBlock_GetSlot(po, mp, l, e);
    if (r > 0 && table_form_on())
        return key_error(po, key);
    /* a miss: the KeyError of the real dict */
    if (!shaped_rt_compact(po, mp, key))
        return NULL;
    r = compact_entry_rt(po, mp, key, &l, &ve);
    if (r < 0)
        return NULL;
    if (r > 0 && (v = compact_value_rt(po, mp, l, ve)) != PSYCO_ITEM_REAL)
        return v;
    if (table_wanted(mp) && !(is_shaped(mp) && const_key(key) != NULL) &&
        (v = table_read(po, mp, key, TABLE_GETITEM, NULL)) != PSYCO_ITEM_REAL)
        return v;
    if (is_shaped(mp)) {
        int e = shaped_entry(po, mp, key);
        if (e >= 0)
            return shaped_value(mp, e);
        if (e == -3)
            return NULL;
        if (e == -1 && table_form_on())
            return key_error(po, key);
        /* a miss: the KeyError of the real dict */
        if (e == -1 && !compute_vinfo(mp, po))
            return NULL;
    }
    if (Psyco_KnownType(mp) == &PyDict_Type &&
        Psyco_KnownType(key) == &PyLong_Type)
        return unless_missing(
            po,
            psyco_generic_call(po, cimpl_dict_getitem_known,
                               CfCommonNewRefPyObject | CfNoPython, "vv", mp,
                               key),
            key);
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
    if (table_wanted(mp) && !(is_shaped(mp) && const_key(key) != NULL)) {
        ve = table_read(po, mp, key, TABLE_CONTAINS, NULL);
        if (ve != PSYCO_ITEM_REAL)
            return ve;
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
    /* a compact dict stores a constant tuple in its form */
    if (value != NULL && PsycoInstance_IsCompact(mp)) {
        vinfo_t *form = PsycoTuple_StoredForm(value), *r = NULL;
        if (form != value)
            r = pdict_ass_sub(po, mp, key, form);
        vinfo_decref(form, po);
        if (form != value)
            return r;
    }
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
        /* a shared one it can't keep goes compact through its word, and
           takes the store as a compact dict */
        if (PsycoDict_IsShared(mp)) {
            if (!PsycoCompact_Ready(po, mp))
                return NULL;
            if (PsycoInstance_IsCompact(mp))
                return pdict_ass_sub(po, mp, key, value);
        }
    }
    if (table_wanted(mp)) {
        vinfo_t *r = value != NULL ? table_store(po, mp, key, value, false)
                                   : table_take(po, mp, key, TABLE_DEL, NULL);
        if (r != PSYCO_ITEM_REAL)
            return r;
    }
    if (is_shaped(mp) && !compute_vinfo(mp, po))
        return NULL;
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
    if (key != NULL && table_wanted(self) &&
        !(is_shaped(self) && const_key(key) != NULL)) {
        vinfo_t *dflt =
            n == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : psyco_vi_None();
        vinfo_t *r = table_read(po, self, key, TABLE_GET, dflt);
        if (n != 2)
            vinfo_decref(dflt, po);
        if (r != PSYCO_ITEM_REAL)
            return r;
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

/* d.pop(k[, x]) */
static PyCFunction cfunc_dict_pop;
static int dict_pop_flags;

static vinfo_t *
pdict_pop(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    int n = PsycoTuple_Load(vargs);
    if ((n == 1 || n == 2) && table_wanted(self)) {
        vinfo_t *r =
            table_take(po, self, PsycoTuple_GET_ITEM(vargs, 0), TABLE_POP,
                       n == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : NULL);
        if (r != PSYCO_ITEM_REAL)
            return r;
    }
    if (dict_pop_flags == METH_FASTCALL)
        return PsycoCFunction_CallFast(po, cfunc_dict_pop, METH_FASTCALL, self,
                                       vargs);
    return psyco_generic_call(po, cfunc_dict_pop, CfCommonNewRefPyObject, "vv",
                              self, vargs);
}

/* the flags of dict's method 'name', or -1 */
static int
dict_method_flags(const char *name)
{
    PyObject *d = PyDict_GetItemString(le_type_dict(&PyDict_Type), name);
    if (d == NULL || Py_TYPE(d) != &PyMethodDescr_Type)
        return -1;
    return ((PyMethodDescrObject *)d)->d_method->ml_flags;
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
    /* a dict is mutable: made real before any call it would go into */
    INIT_SVIRTUAL_NOCALL(psyco_pending_keywords, dict_face, NW_VLISTS);
    /* a shaped dict is read from a record as an instance is, as it can
       cross a compiled call (direct_shaped_dict): its values are
       objects */
    INIT_SVIRTUAL(psyco_shaped_dict, dict_face, direct_shaped_dict,
                  ~((1L << iDICT_VALUES) - 1), NW_VLISTS, NW_FORCE);
    psyco_shaped_dict.direct_hands_off = true;
    no_names = PyTuple_New(0);
    shapes = PyDict_New();
    le_compact_dict_init();
    dict_from_items = (from_items_fn)dlsym(RTLD_DEFAULT, "_PyDict_FromItems");
    dict_new_presized = (PyObject * (*)(Py_ssize_t))
        dlsym(RTLD_DEFAULT, "_PyDict_NewPresized");
    if (dict_new_presized != NULL && !presized_ok(dict_new_presized))
        dict_new_presized = NULL;
    define_str_probes();
    table_init();
    unhashable_wrapped = unhashable_wrap_found();
    dict_pop_flags = dict_method_flags("pop");
    if (table_form_on() &&
        (dict_pop_flags == METH_FASTCALL || dict_pop_flags == METH_VARARGS))
        cfunc_dict_pop = Psyco_DefineMethodFn(&PyDict_Type, "pop",
                                              dict_pop_flags, &pdict_pop);
}
