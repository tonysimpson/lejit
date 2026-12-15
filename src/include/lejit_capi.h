/* An experimental C API beside CPython's, with which native code builds and
   reads Python values without making them real objects. Every name here is
   a placeholder.

   An extension adopts it function by function. A function written for it
   takes its arguments as LeValues and returns one:

       static LeValue
       loads_le(LeObject *self, const LeValue *args, Py_ssize_t nargs);

   and is listed twice: in the module's PyMethodDef table through a CPython
   wrapper (LE_PYFUNCTION), and in an LeMethodDef table that pairs that
   PyMethodDef entry with the function itself. The module exports
   LeInit_<name> beside PyInit_<name> (LE_INIT). One build of the module
   runs with or without LeJIT:

   - Without LeJIT, nothing calls LeInit_<name>; Le_api stays NULL, and
     every function below is the CPython call it mirrors (LeDict_New is
     PyDict_New, LeObject is PyObject).
   - Under LeJIT, LeJIT calls LeInit_<name> with its own table when the
     module is imported (after PyInit_<name>, before a multi-phase
     module's exec slots), or when LeJIT starts for a module imported
     before, and learns the LeMethodDef table; from then on the functions
     here may build compact blocks, so call them only from LeValue
     functions. <name> is found as CPython finds PyInit_<name>: the last
     part of the module's name. Compiled code then calls the
     LeValue function directly: raw ints and floats are passed and returned
     unboxed, and the dicts and lists it builds are LeJIT's compact blocks,
     which become real objects only when CPython's interpreter or C code
     that isn't written for this API needs them. A call from CPython (the
     wrapper) runs as without LeJIT.

   An LeObject * is a real object or a compact block, whose word has its
   low bit set; never dereference one. Use it only with the functions here,
   and LeObject_AsPyObject for anything else. A PyObject * is an LeObject *.
   References are as CPython's: the function named here says which are new
   and which borrowed, as its CPython twin does. One translation unit per
   extension includes this header (Le_api is a static). */
#ifndef LEJIT_CAPI_H
#define LEJIT_CAPI_H

#include <Python.h>
#include <stdint.h>
#include <string.h>

typedef PyObject LeObject;

/* What an LeValue holds: an exception was raised (only as a result); an
   LeObject *, a reference (new as a result, borrowed as an argument); a raw
   int64; a raw double */
enum { LE_VALUE_ERROR, LE_VALUE_OBJECT, LE_VALUE_INT64, LE_VALUE_DOUBLE };

typedef struct {
    intptr_t kind;
    union {
        LeObject *o;
        int64_t i;
        double d;
        uintptr_t w;
    } u;
} LeValue;

typedef LeValue (*LeCFunction)(LeObject *self, const LeValue *args,
                               Py_ssize_t nargs);

/* 'ml' an entry of the module's PyMethodDef table, matched by address,
   'fn' its LeValue function; the table ends with {NULL, NULL} */
typedef struct {
    PyMethodDef *ml;
    LeCFunction fn;
} LeMethodDef;

/* The table LeJIT gives LeInit_<name>. The setters take a value word 'w'
   of kind 'kind' (LE_VALUE_...), borrowed. */
#define LE_CAPI_VERSION 1
typedef struct {
    int version;
    /* an empty dict, its keys learnt per 'site' */
    LeObject *(*dict_new)(void *site);
    /* d[key] = w, key UTF-8 bytes; 0, or -1 with an exception */
    int (*dict_set_bytes)(LeObject *d, const char *key, Py_ssize_t len,
                          uintptr_t w, int kind);
    /* d[key] = w, key any object; 0, or -1 with an exception */
    int (*dict_set)(LeObject *d, PyObject *key, uintptr_t w, int kind);
    LeObject *(*list_new)(void);
    int (*list_append)(LeObject *l, uintptr_t w, int kind);
    void (*incref)(LeObject *o);
    void (*decref)(LeObject *o);
    /* o's real object, a new reference */
    PyObject *(*real)(LeObject *o);
} LeCapi;

/* whether o is a compact block */
#define LE_IS_BLOCK(o) (((uintptr_t)(o) & 1) != 0)

#ifndef LE_CAPI_TYPES_ONLY

static const LeCapi *Le_api;

/*** References ***/

static inline void
Le_INCREF(LeObject *o)
{
    if (LE_IS_BLOCK(o))
        Le_api->incref(o);
    else
        Py_INCREF(o);
}

static inline void
Le_DECREF(LeObject *o)
{
    if (LE_IS_BLOCK(o))
        Le_api->decref(o);
    else
        Py_DECREF(o);
}

static inline void
Le_XDECREF(LeObject *o)
{
    if (o != NULL)
        Le_DECREF(o);
}

/* o as a real object, a new reference; NULL with an exception */
static inline PyObject *
LeObject_AsPyObject(LeObject *o)
{
    if (LE_IS_BLOCK(o))
        return Le_api->real(o);
    Py_INCREF(o);
    return o;
}

/*** Values ***/

/* o's reference is the value's */
static inline LeValue
LeValue_Object(LeObject *o)
{
    LeValue v;
    v.kind = o != NULL ? LE_VALUE_OBJECT : LE_VALUE_ERROR;
    v.u.o = o;
    return v;
}

static inline LeValue
LeValue_Int64(int64_t i)
{
    LeValue v;
    v.kind = LE_VALUE_INT64;
    v.u.i = i;
    return v;
}

static inline LeValue
LeValue_Double(double d)
{
    LeValue v;
    v.kind = LE_VALUE_DOUBLE;
    v.u.d = d;
    return v;
}

/* the result of a function that raised */
static inline LeValue
LeValue_Error(void)
{
    LeValue v;
    v.kind = LE_VALUE_ERROR;
    v.u.w = 0;
    return v;
}

/* v (taken) as a real object, a new reference; NULL with an exception */
static inline PyObject *
LeValue_AsPyObject(LeValue v)
{
    PyObject *r;
    switch (v.kind) {
        case LE_VALUE_OBJECT:
            if (!LE_IS_BLOCK(v.u.o))
                return v.u.o;
            r = Le_api->real(v.u.o);
            Le_api->decref(v.u.o);
            return r;
        case LE_VALUE_INT64:
            return PyLong_FromLongLong(v.u.i);
        case LE_VALUE_DOUBLE:
            return PyFloat_FromDouble(v.u.d);
        default:
            if (!PyErr_Occurred())
                PyErr_SetString(PyExc_SystemError,
                                "an LeValue function failed with no error");
            return NULL;
    }
}

/*** Arguments (borrowed), as CPython's converters, with their errors ***/

/* as PyFloat_AsDouble: -1.0 with an exception on an error */
static inline double
LeArg_AsDouble(LeValue v)
{
    PyObject *o;
    double d;
    if (v.kind == LE_VALUE_DOUBLE)
        return v.u.d;
    if (v.kind == LE_VALUE_INT64)
        return (double)v.u.i;
    if (!LE_IS_BLOCK(v.u.o))
        return PyFloat_AsDouble(v.u.o);
    if ((o = Le_api->real(v.u.o)) == NULL)
        return -1.0;
    d = PyFloat_AsDouble(o);
    Py_DECREF(o);
    return d;
}

/* as PyLong_AsLongLong: -1 with an exception on an error */
static inline int64_t
LeArg_AsInt64(LeValue v)
{
    PyObject *o;
    int64_t i;
    if (v.kind == LE_VALUE_INT64)
        return v.u.i;
    if (v.kind == LE_VALUE_OBJECT && !LE_IS_BLOCK(v.u.o))
        return PyLong_AsLongLong(v.u.o);
    if ((o = LeValue_AsPyObject(v.kind == LE_VALUE_OBJECT
                                    ? LeValue_Object(Le_api->real(v.u.o))
                                    : v)) == NULL)
        return -1;
    i = PyLong_AsLongLong(o);
    Py_DECREF(o);
    return i;
}

/* a str's UTF-8 bytes and their length, which live as long as the str, as
   PyUnicode_AsUTF8AndSize; NULL with an exception */
static inline const char *
LeArg_AsStrView(LeValue v, Py_ssize_t *len)
{
    if (v.kind != LE_VALUE_OBJECT || LE_IS_BLOCK(v.u.o) ||
        !PyUnicode_Check(v.u.o)) {
        PyErr_SetString(PyExc_TypeError, "a str is required");
        return NULL;
    }
    return PyUnicode_AsUTF8AndSize(v.u.o, len);
}

/* the argument as a real object, a new reference: a raw number boxed, a
   block made real; NULL with an exception */
static inline PyObject *
LeArg_AsPyObject(LeValue v)
{
    if (v.kind == LE_VALUE_OBJECT)
        return LeObject_AsPyObject(v.u.o);
    return LeValue_AsPyObject(v);
}

/*** str, int, float: real objects, as CPython makes them ***/

/* as PyUnicode_FromStringAndSize (UTF-8) */
static inline LeObject *
LeUnicode_FromStringAndSize(const char *s, Py_ssize_t n)
{
    Py_ssize_t i;
    uint64_t w, high = 0;
    PyObject *r;
    if (n > 1) {
        for (i = 0; i + 8 <= n; i += 8) {
            memcpy(&w, s + i, 8);
            high |= w;
        }
        for (; i < n; i++) high |= (unsigned char)s[i];
        if (high & 0x8080808080808080ULL)
            return PyUnicode_DecodeUTF8(s, n, NULL);
        r = PyUnicode_New(n, 127);
        if (r != NULL)
            memcpy(PyUnicode_DATA(r), s, n);
        return r;
    }
    return PyUnicode_DecodeUTF8(s, n, NULL);
}

static inline LeObject *
LeLong_FromLongLong(long long x)
{
    return PyLong_FromLongLong(x);
}

static inline LeObject *
LeFloat_FromDouble(double x)
{
    return PyFloat_FromDouble(x);
}

/*** dicts ***/

/* Without LeJIT, keys given as bytes are made into strs through a cache of
   recent ASCII keys, as orjson's: direct-mapped by a hash of the bytes, so
   the same key's str (and its hash, computed once) is used again */
#define LE_KEY_CACHE_SIZE 1024
#define LE_KEY_CACHE_LEN_MAX 64
static PyObject *le_key_cache[LE_KEY_CACHE_SIZE];

static inline PyObject *
le_key_str(const char *s, Py_ssize_t n)
{
    uint32_t h = 2166136261u;
    Py_ssize_t i;
    PyObject **slot, *k;
    if (n > LE_KEY_CACHE_LEN_MAX)
        return LeUnicode_FromStringAndSize(s, n);
    for (i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
    slot = &le_key_cache[(h ^ (h >> 16)) & (LE_KEY_CACHE_SIZE - 1)];
    k = *slot;
    if (k != NULL && PyUnicode_GET_LENGTH(k) == n &&
        memcmp(PyUnicode_DATA(k), s, n) == 0) {
        Py_INCREF(k);
        return k;
    }
    k = LeUnicode_FromStringAndSize(s, n);
    if (k == NULL || !PyUnicode_IS_ASCII(k))
        return k;
    if (PyObject_Hash(k) == -1) {
        Py_DECREF(k);
        return NULL;
    }
    Py_XSETREF(*slot, k);
    Py_INCREF(k);
    return k;
}

/* An empty dict. Under LeJIT the place it is called from is its site: the
   dicts a site makes share their keys, learnt as they are added (a dict
   whose keys come in the order the site's last ones did is built with no
   hashing). Not inlined, so that the return address is the caller's. */
static __attribute__((noinline)) LeObject *
LeDict_New(void)
{
    if (Le_api != NULL)
        return Le_api->dict_new(__builtin_return_address(0));
    return PyDict_New();
}

/* the word and kind a value object is stored as */
#define LE_OBJECT_WORD(v) ((uintptr_t)(v)), LE_VALUE_OBJECT

/* as PyDict_SetItem */
static inline int
LeDict_SetItem(LeObject *d, PyObject *key, LeObject *v)
{
    if (Le_api != NULL && (LE_IS_BLOCK(d) || LE_IS_BLOCK(v)))
        return Le_api->dict_set(d, key, LE_OBJECT_WORD(v));
    return PyDict_SetItem(d, key, v);
}

/* d[key] = v, key 'len' bytes of UTF-8 */
static inline int
LeDict_SetItemStringAndSize(LeObject *d, const char *key, Py_ssize_t len,
                            LeObject *v)
{
    PyObject *k;
    int r;
    if (Le_api != NULL && LE_IS_BLOCK(d))
        return Le_api->dict_set_bytes(d, key, len, LE_OBJECT_WORD(v));
    if ((k = le_key_str(key, len)) == NULL)
        return -1;
    r = LeDict_SetItem(d, k, v);
    Py_DECREF(k);
    return r;
}

/* as PyDict_SetItemString */
static inline int
LeDict_SetItemString(LeObject *d, const char *key, LeObject *v)
{
    return LeDict_SetItemStringAndSize(d, key, (Py_ssize_t)strlen(key), v);
}

/* d[key] = x, an int or a float, stored raw under LeJIT */
static inline int
LeDict_SetItemInt64(LeObject *d, const char *key, Py_ssize_t len, int64_t x)
{
    PyObject *v;
    int r;
    if (Le_api != NULL && LE_IS_BLOCK(d))
        return Le_api->dict_set_bytes(d, key, len, (uintptr_t)x,
                                      LE_VALUE_INT64);
    if ((v = PyLong_FromLongLong(x)) == NULL)
        return -1;
    r = LeDict_SetItemStringAndSize(d, key, len, v);
    Py_DECREF(v);
    return r;
}

static inline int
LeDict_SetItemDouble(LeObject *d, const char *key, Py_ssize_t len, double x)
{
    PyObject *v;
    uintptr_t w;
    int r;
    if (Le_api != NULL && LE_IS_BLOCK(d)) {
        memcpy(&w, &x, sizeof(w));
        return Le_api->dict_set_bytes(d, key, len, w, LE_VALUE_DOUBLE);
    }
    if ((v = PyFloat_FromDouble(x)) == NULL)
        return -1;
    r = LeDict_SetItemStringAndSize(d, key, len, v);
    Py_DECREF(v);
    return r;
}

/*** lists ***/

/* as PyList_New; under LeJIT a list of no items is a block */
static inline LeObject *
LeList_New(Py_ssize_t size)
{
    if (Le_api != NULL && size == 0)
        return Le_api->list_new();
    return PyList_New(size);
}

/* as PyList_Append */
static inline int
LeList_Append(LeObject *l, LeObject *v)
{
    if (Le_api != NULL && (LE_IS_BLOCK(l) || LE_IS_BLOCK(v)))
        return Le_api->list_append(l, LE_OBJECT_WORD(v));
    return PyList_Append(l, v);
}

static inline int
LeList_AppendInt64(LeObject *l, int64_t x)
{
    PyObject *v;
    int r;
    if (Le_api != NULL && LE_IS_BLOCK(l))
        return Le_api->list_append(l, (uintptr_t)x, LE_VALUE_INT64);
    if ((v = PyLong_FromLongLong(x)) == NULL)
        return -1;
    r = PyList_Append(l, v);
    Py_DECREF(v);
    return r;
}

static inline int
LeList_AppendDouble(LeObject *l, double x)
{
    PyObject *v;
    uintptr_t w;
    int r;
    if (Le_api != NULL && LE_IS_BLOCK(l)) {
        memcpy(&w, &x, sizeof(w));
        return Le_api->list_append(l, w, LE_VALUE_DOUBLE);
    }
    if ((v = PyFloat_FromDouble(x)) == NULL)
        return -1;
    r = PyList_Append(l, v);
    Py_DECREF(v);
    return r;
}

/*** The module's two entry points ***/

#define LE_ARGS_MAX 8

/* fn called from CPython, with real objects: it runs as without LeJIT */
static inline PyObject *
Le_CallFromPython(LeCFunction fn, PyObject *self, PyObject *const *args,
                  Py_ssize_t nargs)
{
    LeValue values[LE_ARGS_MAX];
    const LeCapi *api = Le_api;
    LeValue r;
    Py_ssize_t i;
    if (nargs > LE_ARGS_MAX) {
        PyErr_SetString(PyExc_TypeError, "too many arguments");
        return NULL;
    }
    for (i = 0; i < nargs; i++) {
        values[i].kind = LE_VALUE_OBJECT;
        values[i].u.o = args[i];
    }
    Le_api = NULL;
    r = fn(self, values, nargs);
    Le_api = api;
    return LeValue_AsPyObject(r);
}

/* a METH_FASTCALL function 'name' for the module's PyMethodDef table,
   which calls LeValue function 'fn' */
#define LE_PYFUNCTION(name, fn)                                  \
    static PyObject *name(PyObject *self, PyObject *const *args, \
                          Py_ssize_t nargs)                      \
    {                                                            \
        return Le_CallFromPython(fn, self, args, nargs);         \
    }

/* LeInit_<name>, which LeJIT calls with its table: 'defs', the module's
   LeMethodDef table, where LeJIT's table is one this header knows */
#define LE_INIT(name, defs)                                \
    __attribute__((visibility("default")))                 \
    const LeMethodDef *LeInit_##name(const LeCapi *api);   \
    __attribute__((visibility("default")))                 \
    const LeMethodDef *LeInit_##name(const LeCapi *api)    \
    {                                                      \
        if (api == NULL || api->version < LE_CAPI_VERSION) \
            return NULL;                                   \
        Le_api = api;                                      \
        return defs;                                       \
    }

#endif /* LE_CAPI_TYPES_ONLY */
#endif /* LEJIT_CAPI_H */
