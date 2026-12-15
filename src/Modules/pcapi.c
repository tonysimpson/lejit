/*
 * The experimental C API of include/lejit_capi.h: the table LeJIT gives an
 * extension's LeInit_<name>, and calls of its LeValue functions from
 * compiled code.
 *
 * A module is found the first time compiled code calls one of its
 * METH_FASTCALL functions: its file is the one holding the PyMethodDef
 * (dladdr), opened again (it is loaded already) for LeInit_<name>, <name>
 * the file's name up to its first dot, as CPython finds PyInit_<name>.
 * LeInit_<name> keeps the table and gives its LeMethodDefs, which pair
 * PyMethodDef entries with LeValue functions.
 *
 * Compiled code calls such a function with an array of LeValues in its
 * frame: a virtual int (not a bool) is passed as a raw int64, a virtual
 * float as a raw double, anything else as an object, made real as for any
 * C call. The result's kind is tested at run time: an object or a block
 * (a new reference) is taken as a compiled callee's result is, a raw int64
 * or double becomes a virtual int or float, and an error raises the
 * exception the function set.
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
capi_dict_set(LeObject *d, PyObject *key, uintptr_t w, int kind)
{
    le_compact_t *c;
    PyObject *real;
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
};

/*** Finding a module's LeValue functions ***/

/* each PyMethodDef asked about, with its function or NULL, in an
   open-addressed table */
typedef struct {
    PyMethodDef *ml;
    LeCFunction fn;
} known_t;
static known_t *known;
static size_t known_mask, nknown;
/* the files already opened for LeInit_<name> */
static void **opened;
static size_t nopened;

static known_t *
known_slot(PyMethodDef *ml)
{
    size_t i = ((uintptr_t)ml >> 4) & known_mask;
    while (known[i].ml != NULL && known[i].ml != ml) i = (i + 1) & known_mask;
    return &known[i];
}

/* ml's entry, its function fn; false with no memory */
static bool
known_add(PyMethodDef *ml, LeCFunction fn)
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
    return true;
}

/* the file 'path', loaded at 'base', opened again for its LeInit_<name>,
   whose functions are learnt */
static void
file_open(const char *path, void *base)
{
    const char *name = strrchr(path, '/');
    char symbol[256];
    size_t n;
    void *handle, **more;
    const LeMethodDef *(*init)(const LeCapi *);
    const LeMethodDef *defs;
    more = PyMem_Realloc(opened, (nopened + 1) * sizeof(*opened));
    if (more == NULL)
        return;
    opened = more;
    opened[nopened++] = base;
    name = name != NULL ? name + 1 : path;
    n = strcspn(name, ".");
    if (n == 0 || n > sizeof(symbol) - sizeof("LeInit_"))
        return;
    memcpy(symbol, "LeInit_", 7);
    memcpy(symbol + 7, name, n);
    symbol[7 + n] = 0;
    handle = dlopen(path, RTLD_LAZY | RTLD_NOLOAD);
    if (handle == NULL)
        return;
    *(void **)&init = dlsym(handle, symbol);
    /* CPython keeps the file loaded */
    dlclose(handle);
    if (init == NULL || (defs = init(&capi_table)) == NULL)
        return;
    for (; defs->ml != NULL; defs++)
        if (defs->fn != NULL && !known_add(defs->ml, defs->fn))
            return;
}

/* ml's LeValue function, or NULL */
static LeCFunction
capi_function(PyMethodDef *ml)
{
    Dl_info info;
    known_t *k;
    size_t i;
    if (known != NULL && (k = known_slot(ml))->ml == ml)
        return k->fn;
    /* the shared-keys and list forms it builds in */
    if (le_dict_table_layouts[1] == NULL ||
        le_list_layouts[LE_LIST_EMPTY] == NULL)
        return NULL;
    if (dladdr(ml, &info) != 0 && info.dli_fname != NULL &&
        info.dli_fbase != NULL) {
        for (i = 0; i < nopened && opened[i] != info.dli_fbase; i++);
        if (i == nopened)
            file_open(info.dli_fname, info.dli_fbase);
    }
    if (known != NULL && (k = known_slot(ml))->ml == ml)
        return k->fn;
    known_add(ml, NULL);
    return NULL;
}

/*** Calls from compiled code ***/

/* fn(self, args, nargs), its result's word in out[0] and its kind
   returned */
static long
cimpl_capi_call(LeCFunction fn, PyObject *self, const LeValue *args,
                long nargs, uintptr_t *out)
{
    LeValue r = fn(self, args, nargs);
    out[0] = r.u.w;
    return (long)r.kind;
}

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
   references */
static void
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
    else {
        w = v;
        vinfo_incref(w);
    }
    *pkind = vinfo_new(CompileTime_New(kind));
    *pword = w;
}

DEFINEFN
vinfo_t *
PsycoCapi_Call(PsycoObject *po, PyMethodDef *ml, vinfo_t *vself,
               vinfo_t *vargs)
{
    LeCFunction fn = capi_function(ml);
    vinfo_array_t *in, *out;
    vinfo_t *vkind, *w, *r = NULL;
    condition_code_t cc;
    int i, n;
    if (fn == NULL || (n = PsycoTuple_Load(vargs)) < 0)
        return NULL;
    in = array_new(2 * n);
    for (i = 0; i < n; i++)
        arg_value(po, PsycoTuple_GET_ITEM(vargs, i), &in->items[2 * i],
                  &in->items[2 * i + 1]);
    out = array_new(1);
    vkind = psyco_generic_call(po, cimpl_capi_call, CfReturnTypeLong, "lvila",
                               (long)fn, vself, in, (long)n, out);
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
