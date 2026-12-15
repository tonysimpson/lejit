/*
 * The experimental C API of include/lejit_capi.h: the table LeJIT gives an
 * extension's LeInit_<name>, and calls of its LeValue functions from
 * compiled code.
 *
 * A module is found when it is imported (LeJIT wraps _imp.create_dynamic)
 * or, for one imported before LeJIT started, by a scan of sys.modules: its
 * file is opened again (it is loaded already) for LeInit_<name>, found as
 * CPython finds PyInit_<name>. LeInit_<name> keeps the table and gives its
 * LeMethodDefs, which pair PyMethodDef entries with LeValue functions;
 * compiled code looks a builtin up by its PyMethodDef's address. A
 * function found neither way is called as CPython calls it.
 *
 * Compiled code calls such a function through its module's LeJIT entry
 * (which sets compact mode for the call) with an array of LeValues in its
 * frame: a virtual int (not a bool) is passed as a raw int64, a virtual
 * float as a raw double, a virtual or compact value that has a compact
 * form as its block, anything else as a real object. The call is one that
 * may run Python, so a block it changed or made real is checked after it,
 * as after any such call. The result's kind is tested at run time: an
 * object or a block (a new reference) is taken as a compiled callee's
 * result is, a raw int64 or double becomes a virtual int or float, and an
 * error raises the exception the function set.
 *
 * The header reads blocks in place, through its mirror of their layouts
 * (checked against compact.h below); the table holds only what changes
 * LeJIT's state.
 *
 * The dicts and lists the table builds are compact blocks (compact.h):
 * dicts in the shared-keys form, one root of keys for each place in C that
 * calls LeDict_New (its return address); lists of raw ints or floats
 * where every item is one. Each value object is stored as an object, raw
 * numbers only through the typed setters.
 */
#include "pcapi.h"
#define LE_CAPI_TYPES_ONLY
#include "../include/lejit_capi.h"
#include "../Objects/pfloatobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/ptupleobject.h"
#include "../Python/pycompiler.h"
#include "../compact.h"
#include <dlfcn.h>

/*** The table ***/

#define BLOCK_OF(o) ((le_compact_t *)((uintptr_t)(o) - LE_COMPACT_TAG))
#define TAGGED(c) ((LeObject *)((uintptr_t)(c) | LE_COMPACT_TAG))

/* the slot format of an LE_VALUE_ kind */
static long
value_format(int kind)
{
    return kind == LE_VALUE_INT64    ? LE_SLOT_INT
           : kind == LE_VALUE_DOUBLE ? LE_SLOT_FLOAT
                                     : LE_SLOT_OBJECT;
}

/* value word w of kind 'kind' as a real object, a new reference */
static PyObject *
value_object(uintptr_t w, int kind)
{
    double d;
    if (kind == LE_VALUE_INT64)
        return PyLong_FromLongLong((long long)w);
    if (kind == LE_VALUE_DOUBLE) {
        memcpy(&d, &w, sizeof(d));
        return PyFloat_FromDouble(d);
    }
    if (w & LE_COMPACT_TAG)
        return le_compact_real(BLOCK_OF(w));
    Py_INCREF((PyObject *)w);
    return (PyObject *)w;
}

/* o as a real object, a new reference: a raw value boxed, a block made
   real; NULL with an exception */
static PyObject *
object_of(LeObject *o)
{
    uintptr_t w = (uintptr_t)o;
    if (LE_IS_RAW(o))
        return value_object(*(uintptr_t *)(w & ~(uintptr_t)LE_RAW_TAGS),
                            (w & LE_RAW_TAGS) == LE_RAW_INT64
                                ? LE_VALUE_INT64
                                : LE_VALUE_DOUBLE);
    return value_object(w, LE_VALUE_OBJECT);
}

static LeObject *
capi_dict_new(void *site)
{
    le_dict_keys_t *root = le_dict_root((PyObject *)site, -1);
    le_compact_t *c;
    if (root == NULL)
        return NULL;
    /* a site whose keys ran out of room makes table dicts */
    c = root->spent ? le_dict_new(le_dict_table_layouts[1], 0)
                    : le_shared_new(root->layout);
    return c == NULL ? NULL : TAGGED(c);
}

static int
real_dict_set(PyObject *d, PyObject *key, uintptr_t w, int kind)
{
    PyObject *v = value_object(w, kind);
    int r = v == NULL ? -1 : PyDict_SetItem(d, key, v);
    Py_XDECREF(v);
    return r;
}

static int
capi_dict_set_bytes(LeObject *d, const char *key, Py_ssize_t len, uintptr_t w,
                    int kind)
{
    PyObject *k;
    int r;
    if (LE_IS_BLOCK(d))
        return le_dict_store_bytes(BLOCK_OF(d), key, len, w,
                                   value_format(kind));
    if ((k = PyUnicode_DecodeUTF8(key, len, NULL)) == NULL)
        return -1;
    r = real_dict_set(d, k, w, kind);
    Py_DECREF(k);
    return r;
}

static int
capi_dict_set(LeObject *d, LeObject *key, uintptr_t w, int kind)
{
    le_compact_t *c;
    PyObject *real, *k;
    int r;
    if (!LE_IS_REAL(key)) {
        /* a block or raw key: its real object */
        if ((k = object_of(key)) == NULL)
            return -1;
        r = capi_dict_set(d, k, w, kind);
        Py_DECREF(k);
        return r;
    }
    if (!LE_IS_BLOCK(d))
        return real_dict_set(d, key, w, kind);
    c = BLOCK_OF(d);
    if (PyUnicode_CheckExact(key) && PyUnicode_READY(key) == 0)
        return (int)le_dict_any_store(c, key, w, value_format(kind));
    /* a key a compact dict can't take: the dict made real */
    if ((real = le_compact_real(c)) == NULL)
        return -1;
    Py_DECREF(real);
    return (int)le_dict_any_store(c, key, w, value_format(kind));
}

static LeObject *
capi_list_new(void)
{
    le_compact_list_t *c =
        le_list_new(le_list_layouts[LE_LIST_EMPTY], 0, 0, NULL);
    return c == NULL ? NULL : TAGGED(c);
}

static int
capi_list_append(LeObject *l, uintptr_t w, int kind)
{
    PyObject *real, *v;
    int r;
    if (LE_IS_BLOCK(l) && !(BLOCK_OF(l)->head & LE_COMPACT_TAG))
        return le_list_append_word((le_compact_list_t *)BLOCK_OF(l), w,
                                   value_format(kind));
    real = LE_IS_BLOCK(l) ? (PyObject *)LE_COMPACT_POINTER(BLOCK_OF(l)->head)
                          : (PyObject *)l;
    if ((v = value_object(w, kind)) == NULL)
        return -1;
    r = PyList_Append(real, v);
    Py_DECREF(v);
    return r;
}

static void
capi_incref(LeObject *o)
{
    Le_INCREF((uintptr_t)o);
}

static void
capi_decref(LeObject *o)
{
    Le_DECREF((uintptr_t)o);
}

static PyObject *
capi_real(LeObject *o)
{
    return le_compact_real(BLOCK_OF(o));
}

/* The block layouts the header reads in place, mirrored there: a
   difference is a build error here, and a change to them changes
   LE_CAPI_VERSION */
#define SAME_AT(type, field, mirror, mfield)                              \
    _Static_assert(offsetof(type, field) == offsetof(mirror, mfield),     \
                   "lejit_capi.h's " #mirror "." #mfield " is not " #type \
                   "." #field)
SAME_AT(le_compact_t, head, LeBlockLayout, head);
SAME_AT(le_compact_t, slots, LeBlockLayout, slots);
SAME_AT(le_compact_list_t, size, LeListLayout, size);
SAME_AT(le_compact_list_t, items, LeListLayout, u.items);
SAME_AT(le_compact_list_t, value, LeListLayout, u.value);
SAME_AT(le_dict_table_t, used, LeDictLayout, used);
SAME_AT(le_dict_table_t, nentries, LeDictLayout, nentries);
SAME_AT(le_dict_table_t, mask, LeDictLayout, mask);
SAME_AT(le_dict_table_t, entries, LeDictLayout, entries);
SAME_AT(le_dict_table_t, hashes, LeDictLayout, hashes);
SAME_AT(le_dict_table_t, indices, LeDictLayout, indices);
SAME_AT(le_dict_shared_t, used, LeDictLayout, used);
SAME_AT(le_dict_shared_t, nentries, LeDictLayout, nentries);
SAME_AT(le_dict_shared_t, entries, LeDictLayout, entries);
_Static_assert(offsetof(le_layout_t, tp) == LE_LAYOUT_TP_AT, "layout tp");
_Static_assert(offsetof(le_layout_t, order) == LE_LAYOUT_ORDER_AT,
               "layout order");
_Static_assert(offsetof(le_layout_t, kinds) == LE_LAYOUT_KINDS_AT,
               "layout kinds");
_Static_assert(offsetof(le_layout_t, ops) == LE_LAYOUT_OPS_AT, "layout ops");
_Static_assert(offsetof(le_layout_t, keys) == LE_LAYOUT_KEYS_AT,
               "layout keys");
_Static_assert(offsetof(le_layout_t, shared) == LE_LAYOUT_SHARED_AT,
               "layout shared");
_Static_assert(offsetof(le_layout_t, rkinds) == LE_LAYOUT_RKINDS_AT,
               "layout rkinds");
_Static_assert((int)LE_FORMAT_OBJECT == (int)LE_SLOT_OBJECT &&
                   (int)LE_FORMAT_INT == (int)LE_SLOT_INT &&
                   (int)LE_FORMAT_FLOAT == (int)LE_SLOT_FLOAT &&
                   (int)LE_FORMAT_NONE == (int)LE_SLOT_NONE &&
                   (int)LE_FORMAT_TRUE == (int)LE_SLOT_TRUE &&
                   (int)LE_FORMAT_FALSE == (int)LE_SLOT_FALSE &&
                   (int)LE_FORMAT_BOOL == (int)LE_SLOT_BOOL &&
                   (int)LE_FORMAT_LINK == (int)LE_SLOT_LINK &&
                   (int)LE_FORMAT_LINK_OR_NONE == (int)LE_SLOT_LINK_OR_NONE &&
                   (int)LE_FORMAT_UNSET == (int)LE_SLOT_UNSET &&
                   (int)LE_FORMAT_MAYBE_UNSET == (int)LE_SLOT_MAYBE_UNSET,
               "slot formats");
_Static_assert((int)LE_LIST_OF_OBJECTS == (int)LE_LIST_OBJECT &&
                   (int)LE_LIST_OF_INTS == (int)LE_LIST_INT &&
                   (int)LE_LIST_OF_FLOATS == (int)LE_LIST_FLOAT &&
                   (int)LE_LIST_OF_NONE == (int)LE_LIST_EMPTY &&
                   (int)LE_LIST_OF_REPEATS == (int)LE_LIST_REPEAT,
               "list kinds");
_Static_assert((int)LE_HEAD_REAL == (int)LE_COMPACT_TAG &&
                   (int)LE_DICT_EMPTY_INDEX == (int)LE_DKIX_EMPTY,
               "tags");

static const LeCapi capi_table = {
    .version = LE_CAPI_VERSION,
    .dict_new = capi_dict_new,
    .dict_set_bytes = capi_dict_set_bytes,
    .dict_set = capi_dict_set,
    .list_new = capi_list_new,
    .list_append = capi_list_append,
    .incref = capi_incref,
    .decref = capi_decref,
    .real = capi_real,
    .key_str = le_key_utf8,
};

/*** Finding a module's LeValue functions ***/

/* each PyMethodDef a module's LeInit_<name> paired with a function, in an
   open-addressed table */
typedef struct {
    PyMethodDef *ml;
    LeCFunction fn;
    LeEntry entry;
} known_t;
static known_t *known;
static size_t known_mask, nknown;

static known_t *
known_slot(PyMethodDef *ml)
{
    size_t i = ((uintptr_t)ml >> 4) & known_mask;
    while (known[i].ml != NULL && known[i].ml != ml) i = (i + 1) & known_mask;
    return &known[i];
}

/* ml's entry, its function fn, called through its module's LeJIT entry;
   false with no memory */
static bool
known_add(PyMethodDef *ml, LeCFunction fn, LeEntry entry)
{
    known_t *k;
    if (2 * (nknown + 1) > known_mask + 1) {
        known_t *old = known;
        size_t i, size = old == NULL ? 64 : 2 * (known_mask + 1);
        known = PyMem_Calloc(size, sizeof(*known));
        if (known == NULL) {
            known = old;
            return false;
        }
        known_mask = size - 1;
        for (i = 0; old != NULL && i < size / 2; i++)
            if (old[i].ml != NULL)
                *known_slot(old[i].ml) = old[i];
        PyMem_Free(old);
    }
    k = known_slot(ml);
    if (k->ml == NULL)
        nknown++;
    k->ml = ml;
    k->fn = fn;
    k->entry = entry;
    return true;
}

/* The extension module that 'spec' describes, loaded already: its
   LeInit_<name>, found as CPython finds PyInit_<name> (<name> the last part
   of spec.name, the file spec.origin), is called and its functions learnt.
   A module without one, or with a name that isn't ASCII, is left alone.
   Errors are cleared: the module's functions then run as CPython calls. */
static void
learn(PyObject *spec)
{
    PyObject *name = PyObject_GetAttrString(spec, "name");
    PyObject *origin = name == NULL || !PyUnicode_Check(name)
                           ? NULL
                           : PyObject_GetAttrString(spec, "origin");
    PyObject *path = origin == NULL || !PyUnicode_Check(origin)
                         ? NULL
                         : PyUnicode_EncodeFSDefault(origin);
    const char *last, *file, *c;
    char symbol[256], local[4096];
    size_t n;
    void *handle;
    const LeMethodDef *(*init)(const LeCapi *, LeEntry *);
    const LeMethodDef *defs;
    LeEntry entry = NULL;
    if (path == NULL || (last = PyUnicode_AsUTF8(name)) == NULL)
        goto done;
    last = strrchr(last, '.') != NULL ? strrchr(last, '.') + 1 : last;
    n = strlen(last);
    for (c = last; *c != 0 && (unsigned char)*c < 0x80; c++);
    if (*c != 0 || n == 0 || n > sizeof(symbol) - sizeof("LeInit_"))
        goto done;
    memcpy(symbol, "LeInit_", 7);
    memcpy(symbol + 7, last, n + 1);
    /* a path with no slash names a file in the current directory, as
       CPython opens it */
    file = PyBytes_AS_STRING(path);
    if (strchr(file, '/') == NULL) {
        if ((size_t)PyBytes_GET_SIZE(path) + 3 > sizeof(local))
            goto done;
        memcpy(local, "./", 2);
        memcpy(local + 2, file, (size_t)PyBytes_GET_SIZE(path) + 1);
        file = local;
    }
    if ((handle = dlopen(file, RTLD_LAZY | RTLD_NOLOAD)) == NULL) {
        dlerror();
        goto done;
    }
    *(void **)&init = dlsym(handle, symbol);
    /* CPython keeps the file loaded */
    dlclose(handle);
    if (init == NULL)
        dlerror();
    else if ((defs = init(&capi_table, &entry)) != NULL && entry != NULL)
        for (; defs->ml != NULL; defs++)
            if (defs->fn != NULL && !known_add(defs->ml, defs->fn, entry))
                break;
done:
    PyErr_Clear();
    Py_XDECREF(path);
    Py_XDECREF(origin);
    Py_XDECREF(name);
}

/* _imp.create_dynamic as CPython had it, which every import of an extension
   module calls (importlib's ExtensionFileLoader.create_module, looking it
   up on _imp at each call) */
static PyObject *create_dynamic;

/* what _imp.create_dynamic is under LeJIT: CPython's, the same arguments
   and errors, the module it made learnt */
static PyObject *
capi_create_dynamic(PyObject *self, PyObject *args, PyObject *kwargs)
{
    PyObject *m = PyObject_Call(create_dynamic, args, kwargs);
    if (m != NULL && PyTuple_GET_SIZE(args) > 0)
        learn(PyTuple_GET_ITEM(args, 0));
    return m;
}

static PyMethodDef create_dynamic_def = {
    "create_dynamic", (PyCFunction)(void (*)(void))capi_create_dynamic,
    METH_VARARGS | METH_KEYWORDS, NULL};

/* the extension modules in sys.modules learnt; a module's dict read
   directly, so that a lazy module isn't loaded */
static void
scan_modules(void)
{
    PyObject *modules = PySys_GetObject("modules");
    PyObject *external = PyImport_ImportModule("_frozen_importlib_external");
    PyObject *loader_type =
        external == NULL
            ? NULL
            : PyObject_GetAttrString(external, "ExtensionFileLoader");
    PyObject *all = loader_type == NULL || modules == NULL
                        ? NULL
                        : PyMapping_Values(modules);
    Py_ssize_t i;
    for (i = 0; all != NULL && i < PyList_GET_SIZE(all); i++) {
        PyObject *m = PyList_GET_ITEM(all, i), *spec, *loader;
        if (!PyModule_Check(m) ||
            (spec = PyDict_GetItemString(PyModule_GetDict(m), "__spec__")) ==
                NULL)
            continue;
        Py_INCREF(spec);
        loader = PyObject_GetAttrString(spec, "loader");
        if (loader != NULL && PyObject_IsInstance(loader, loader_type) > 0)
            learn(spec);
        PyErr_Clear();
        Py_XDECREF(loader);
        Py_DECREF(spec);
    }
    PyErr_Clear();
    Py_XDECREF(all);
    Py_XDECREF(loader_type);
    Py_XDECREF(external);
}

DEFINEFN void
PsycoCapi_Start(void)
{
    PyObject *imp, *module, *wrapper;
    /* the shared-keys and list forms the table builds in */
    if (le_dict_table_layouts[1] == NULL ||
        le_list_layouts[LE_LIST_EMPTY] == NULL || create_dynamic != NULL)
        return;
    if ((imp = PyImport_ImportModule("_imp")) == NULL) {
        PyErr_Clear();
        return;
    }
    create_dynamic = PyObject_GetAttrString(imp, "create_dynamic");
    if (create_dynamic != NULL) {
        if (PyCFunction_Check(create_dynamic))
            create_dynamic_def.ml_doc =
                ((PyCFunctionObject *)create_dynamic)->m_ml->ml_doc;
        module = PyObject_GetAttrString(create_dynamic, "__module__");
        PyErr_Clear();
        wrapper = PyCFunction_NewEx(&create_dynamic_def, imp, module);
        Py_XDECREF(module);
        if (wrapper == NULL ||
            PyObject_SetAttrString(imp, "create_dynamic", wrapper) < 0)
            Py_CLEAR(create_dynamic);
        Py_XDECREF(wrapper);
    }
    PyErr_Clear();
    Py_DECREF(imp);
    if (create_dynamic != NULL)
        scan_modules();
}

/* ml's record, or NULL */
static known_t *
capi_function(PyMethodDef *ml)
{
    known_t *k;
    if (known != NULL && (k = known_slot(ml))->ml == ml)
        return k;
    return NULL;
}

/*** Calls from compiled code ***/

/* the exception an LeValue function failed with: SystemError where it set
   none, as CPython checks a C function's NULL result */
static void
cimpl_capi_error(void)
{
    if (!PyErr_Occurred())
        PyErr_SetString(PyExc_SystemError,
                        "an LeValue function failed with no error");
}

/* the LeValue kind and word compiled code passes for argument v, new
   references: a virtual or compact value that has a compact form as its
   block, borrowed from the frame, which keeps it for the call; false on an
   error */
static bool
arg_value(PsycoObject *po, vinfo_t *v, vinfo_t **pkind, vinfo_t **pword)
{
    int kind = LE_VALUE_OBJECT;
    vinfo_t *w = NULL;
    if (v->source == VirtualTime_New(&psyco_computed_long) &&
        PsycoLong_Word(po, v, &w) == 1)
        kind = LE_VALUE_INT64;
    else if (v->source == VirtualTime_New(&psyco_computed_float)) {
        w = v->array->items[iFLOAT_OB_FVAL];
        vinfo_incref(w);
        kind = LE_VALUE_DOUBLE;
    }
    else if ((w = PsycoCompact_Word(po, v)) == NULL)
        return false;
    *pkind = vinfo_new(CompileTime_New(kind));
    *pword = w;
    return true;
}

DEFINEFN
vinfo_t *
PsycoCapi_Call(PsycoObject *po, PyMethodDef *ml, vinfo_t *vself,
               vinfo_t *vargs)
{
    known_t *k = capi_function(ml);
    vinfo_array_t *in, *out;
    vinfo_t *vkind, *w, *r = NULL;
    condition_code_t cc;
    int i, n;
    if (k == NULL || (n = PsycoTuple_Load(vargs)) < 0)
        return NULL;
    in = array_new(2 * n);
    for (i = 0; i < n; i++)
        if (!arg_value(po, PsycoTuple_GET_ITEM(vargs, i), &in->items[2 * i],
                       &in->items[2 * i + 1])) {
            array_delete(in, po);
            return NULL;
        }
    out = array_new(1);
    /* the module's LeJIT entry, which sets compact mode for the call */
    vkind = psyco_generic_call(po, (void *)k->entry, CfReturnTypeLong, "lvila",
                               (long)k->fn, vself, in, (long)n, out);
    array_delete(in, po);
    if (vkind == NULL) {
        array_delete(out, po);
        return NULL;
    }
    w = out->items[0];
    cc = integer_cmp_i(po, vkind, LE_VALUE_OBJECT, Py_EQ);
    if (cc == CC_ERROR)
        goto done;
    if (runtime_condition_t(po, cc)) {
        r = PsycoCompact_WordReturned(po, w);
        goto done;
    }
    cc = integer_cmp_i(po, vkind, LE_VALUE_DOUBLE, Py_EQ);
    if (cc == CC_ERROR)
        goto done;
    if (runtime_condition_t(po, cc)) {
        vinfo_incref(w);
        r = PsycoCompact_RawValue(w, LE_SLOT_FLOAT);
        goto done;
    }
    cc = integer_cmp_i(po, vkind, LE_VALUE_INT64, Py_EQ);
    if (cc == CC_ERROR)
        goto done;
    if (runtime_condition_t(po, cc)) {
        vinfo_incref(w);
        r = PsycoCompact_RawValue(w, LE_SLOT_INT);
        goto done;
    }
    psyco_generic_call(po, cimpl_capi_error, CfNoReturnValue | CfPyErrAlways,
                       "");
done:
    vinfo_decref(vkind, po);
    array_delete(out, po);
    return r;
}
