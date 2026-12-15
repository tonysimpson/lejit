/* An experimental C API beside CPython's, with which native code builds and
   reads Python values without making them real objects. Every name here is
   a placeholder.

   An extension adopts it function by function. A function written for it
   takes its arguments as LeValues and returns one:

       static LeValue
       loads_le(LeObject *self, const LeValue *args, Py_ssize_t nargs);

   and is listed twice: in the module's PyMethodDef table through a CPython
   entry (LE_PYFUNCTION), and in an LeMethodDef table that pairs that
   PyMethodDef entry with the function itself. The module exports
   LeInit_<name> beside PyInit_<name> (LE_INIT). One build of the module
   runs with or without LeJIT:

   - Without LeJIT, nothing calls LeInit_<name>, and every function below
     is the CPython call it mirrors (LeDict_New is PyDict_New, LeObject is
     PyObject).
   - Under LeJIT, LeJIT calls LeInit_<name> with its own table when the
     module is imported, or when LeJIT starts for a module imported
     before, and learns the LeMethodDef table. <name> is found as CPython
     finds PyInit_<name>: the last part of the module's name. Compiled
     code then calls the LeValue function directly, through the module's
     LeJIT entry: raw ints and floats are passed and returned unboxed, and
     dicts and lists are LeJIT's compact blocks, passed and returned as
     they are, which become real objects only when CPython's interpreter
     or C code that isn't written for this API needs them.

   What the constructors (LeDict_New, LeList_New) build is the calling
   thread's mode: compact blocks inside a call from compiled code, real
   objects everywhere else, including a call from CPython (the
   interpreter, map(), other C), which takes the CPython entry. Each entry
   sets the mode for the call and puts back the one it found, as does
   LeObject_Call around a call into Python. The functions on objects that
   exist follow the object: a block's go to LeJIT, a real object's are
   CPython's.

   An LeObject * is a real object; a compact block, whose word has its low
   bit set; or, as a read's result only, a raw int64 or double: the
   address of the word that holds it in its container, tagged, borrowed
   and good while the container is unchanged. Never dereference one. Use
   it only with the functions here, and LeObject_AsPyObject for anything
   else. A PyObject * is an LeObject *. References are as CPython's: the
   function named here says which are new and which borrowed, as its
   CPython twin does. One translation unit per extension includes this
   header (the table and the mode are statics). */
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

/* The module's LeJIT entry, which compiled code calls: fn(self, args,
   nargs) in compact mode, its result's word in out[0] and its kind
   returned */
typedef long (*LeEntry)(LeCFunction fn, LeObject *self, const LeValue *args,
                        Py_ssize_t nargs, uintptr_t *out);

/* The table LeJIT gives LeInit_<name>. The setters take a value word 'w'
   of kind 'kind' (LE_VALUE_...), borrowed. The readers' results are
   borrowed. */
#define LE_CAPI_VERSION 2
typedef struct {
    int version;
    /* an empty dict, its keys learnt per 'site' */
    LeObject *(*dict_new)(void *site);
    /* d[key] = w, key UTF-8 bytes; 0, or -1 with an exception */
    int (*dict_set_bytes)(LeObject *d, const char *key, Py_ssize_t len,
                          uintptr_t w, int kind);
    /* d[key] = w, key any object; 0, or -1 with an exception */
    int (*dict_set)(LeObject *d, LeObject *key, uintptr_t w, int kind);
    LeObject *(*list_new)(void);
    int (*list_append)(LeObject *l, uintptr_t w, int kind);
    void (*incref)(LeObject *o);
    void (*decref)(LeObject *o);
    /* o's real object, a new reference */
    PyObject *(*real)(LeObject *o);
    /* the reads of a block, as the functions of the same name below */
    LeObject *(*dict_get_bytes)(LeObject *d, const char *key, Py_ssize_t len);
    LeObject *(*dict_get)(LeObject *d, LeObject *key);
    int (*dict_next)(LeObject *d, Py_ssize_t *pos, LeObject **key,
                     LeObject **value);
    Py_ssize_t (*list_size)(LeObject *l);
    LeObject *(*list_get)(LeObject *l, Py_ssize_t i);
    PyTypeObject *(*type)(LeObject *o);
} LeCapi;

/* whether o is a compact block */
#define LE_IS_BLOCK(o) (((uintptr_t)(o) & 1) != 0)
/* a raw value's tags: the address of an int64 or of a double */
#define LE_RAW_INT64 2
#define LE_RAW_DOUBLE 6
#define LE_RAW_TAGS 7
/* whether o is a raw value */
#define LE_IS_RAW(o) (((uintptr_t)(o) & 2) != 0)
/* whether o is a real object */
#define LE_IS_REAL(o) (((uintptr_t)(o) & LE_RAW_TAGS) == 0)

#ifndef LE_CAPI_TYPES_ONLY

/* LeJIT's table, set once by LeInit_<name>; NULL without LeJIT */
static const LeCapi *Le_api;
/* what the constructors build on this thread: real objects (0) or compact
   blocks (1), which only a call from LeJIT sets */
static __thread int le_mode __attribute__((tls_model("initial-exec")));

/*** References ***/

/* a raw value holds no reference: Le_INCREF and Le_DECREF ignore one */
static inline void
Le_INCREF(LeObject *o)
{
    if (LE_IS_REAL(o))
        Py_INCREF(o);
    else if (LE_IS_BLOCK(o))
        Le_api->incref(o);
}

static inline void
Le_DECREF(LeObject *o)
{
    if (LE_IS_REAL(o))
        Py_DECREF(o);
    else if (LE_IS_BLOCK(o))
        Le_api->decref(o);
}

static inline void
Le_XDECREF(LeObject *o)
{
    if (o != NULL)
        Le_DECREF(o);
}

static inline int64_t
le_raw_int64(LeObject *o)
{
    int64_t i;
    memcpy(&i, (const char *)((uintptr_t)o & ~(uintptr_t)LE_RAW_TAGS),
           sizeof(i));
    return i;
}

static inline double
le_raw_double(LeObject *o)
{
    double d;
    memcpy(&d, (const char *)((uintptr_t)o & ~(uintptr_t)LE_RAW_TAGS),
           sizeof(d));
    return d;
}

/* o as a real object, a new reference: a raw value boxed, a block made
   real; NULL with an exception */
static inline PyObject *
LeObject_AsPyObject(LeObject *o)
{
    if (LE_IS_REAL(o)) {
        Py_INCREF(o);
        return o;
    }
    if (LE_IS_BLOCK(o))
        return Le_api->real(o);
    if (((uintptr_t)o & LE_RAW_TAGS) == LE_RAW_INT64)
        return PyLong_FromLongLong(le_raw_int64(o));
    return PyFloat_FromDouble(le_raw_double(o));
}

/* as Py_TYPE: o's type, borrowed (a raw value's is int or float) */
static inline PyTypeObject *
Le_TYPE(LeObject *o)
{
    if (LE_IS_REAL(o))
        return Py_TYPE(o);
    if (LE_IS_BLOCK(o))
        return Le_api->type(o);
    if (((uintptr_t)o & LE_RAW_TAGS) == LE_RAW_INT64)
        return &PyLong_Type;
    return &PyFloat_Type;
}

/*** Values ***/

/* o's reference is the value's; a raw value's number is */
static inline LeValue
LeValue_Object(LeObject *o)
{
    LeValue v;
    if (LE_IS_RAW(o)) {
        if (((uintptr_t)o & LE_RAW_TAGS) == LE_RAW_INT64) {
            v.kind = LE_VALUE_INT64;
            v.u.i = le_raw_int64(o);
        }
        else {
            v.kind = LE_VALUE_DOUBLE;
            v.u.d = le_raw_double(o);
        }
        return v;
    }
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

/*** Reading any value. Each given NULL returns -1 (NULL) and leaves the
     exception set, so that a failed read's result can be passed on;
     check -1 and PyErr_Occurred() as with CPython's converters. ***/

/* as PyFloat_AsDouble: a float, a raw double or int, or anything CPython
   converts */
static inline double
LeObject_AsDouble(LeObject *o)
{
    PyObject *r;
    double d;
    if (o == NULL)
        return -1.0;
    if (LE_IS_REAL(o))
        return PyFloat_AsDouble(o);
    if (((uintptr_t)o & LE_RAW_TAGS) == LE_RAW_DOUBLE)
        return le_raw_double(o);
    if (((uintptr_t)o & LE_RAW_TAGS) == LE_RAW_INT64)
        return (double)le_raw_int64(o);
    if ((r = Le_api->real(o)) == NULL)
        return -1.0;
    d = PyFloat_AsDouble(r);
    Py_DECREF(r);
    return d;
}

/* as PyLong_AsLongLong */
static inline int64_t
LeObject_AsInt64(LeObject *o)
{
    PyObject *r;
    int64_t i;
    if (o == NULL)
        return -1;
    if (LE_IS_REAL(o))
        return PyLong_AsLongLong(o);
    if (((uintptr_t)o & LE_RAW_TAGS) == LE_RAW_INT64)
        return le_raw_int64(o);
    if ((r = LeObject_AsPyObject(o)) == NULL)
        return -1;
    i = PyLong_AsLongLong(r);
    Py_DECREF(r);
    return i;
}

/* as PyUnicode_AsUTF8AndSize: a str's UTF-8 bytes, which live as long as
   it does, and their length */
static inline const char *
LeObject_AsUTF8AndSize(LeObject *o, Py_ssize_t *len)
{
    PyObject *r;
    const char *s;
    if (o == NULL)
        return NULL;
    if (LE_IS_REAL(o))
        return PyUnicode_AsUTF8AndSize(o, len);
    /* a block made real keeps its real object; a raw number fails */
    if ((r = LeObject_AsPyObject(o)) == NULL)
        return NULL;
    s = PyUnicode_AsUTF8AndSize(r, len);
    Py_DECREF(r);
    return s;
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

/* Real dicts' keys given as bytes are made into strs through a cache of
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

/* An empty dict. In compact mode the place it is called from is its
   site: the dicts a site makes share their keys, learnt as they are added
   (a dict whose keys come in the order the site's last ones did is built
   with no hashing). Not inlined, so that the return address is the
   caller's. */
static __attribute__((noinline)) LeObject *
LeDict_New(void)
{
    if (le_mode)
        return Le_api->dict_new(__builtin_return_address(0));
    return PyDict_New();
}

/* the word and kind value v is stored as: a raw value's number */
static inline uintptr_t
le_word(LeObject *v, int *kind)
{
    if (LE_IS_RAW(v)) {
        *kind = ((uintptr_t)v & LE_RAW_TAGS) == LE_RAW_INT64 ? LE_VALUE_INT64
                                                             : LE_VALUE_DOUBLE;
        return *(const uintptr_t *)((uintptr_t)v & ~(uintptr_t)LE_RAW_TAGS);
    }
    *kind = LE_VALUE_OBJECT;
    return (uintptr_t)v;
}

/* as PyDict_SetItem */
static inline int
LeDict_SetItem(LeObject *d, LeObject *key, LeObject *v)
{
    uintptr_t w;
    int kind;
    if (LE_IS_REAL(d) && LE_IS_REAL(key) && LE_IS_REAL(v))
        return PyDict_SetItem(d, key, v);
    w = le_word(v, &kind);
    return Le_api->dict_set(d, key, w, kind);
}

/* d[key] = v, key 'len' bytes of UTF-8 */
static inline int
LeDict_SetItemStringAndSize(LeObject *d, const char *key, Py_ssize_t len,
                            LeObject *v)
{
    PyObject *k;
    uintptr_t w;
    int kind, r;
    if (!LE_IS_REAL(d) || !LE_IS_REAL(v)) {
        w = le_word(v, &kind);
        return Le_api->dict_set_bytes(d, key, len, w, kind);
    }
    if ((k = le_key_str(key, len)) == NULL)
        return -1;
    r = PyDict_SetItem(d, k, v);
    Py_DECREF(k);
    return r;
}

/* as PyDict_SetItemString */
static inline int
LeDict_SetItemString(LeObject *d, const char *key, LeObject *v)
{
    return LeDict_SetItemStringAndSize(d, key, (Py_ssize_t)strlen(key), v);
}

/* d[key] = x, an int or a float, stored raw in a block */
static inline int
LeDict_SetItemInt64(LeObject *d, const char *key, Py_ssize_t len, int64_t x)
{
    PyObject *v;
    int r;
    if (LE_IS_BLOCK(d))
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
    if (LE_IS_BLOCK(d)) {
        memcpy(&w, &x, sizeof(w));
        return Le_api->dict_set_bytes(d, key, len, w, LE_VALUE_DOUBLE);
    }
    if ((v = PyFloat_FromDouble(x)) == NULL)
        return -1;
    r = LeDict_SetItemStringAndSize(d, key, len, v);
    Py_DECREF(v);
    return r;
}

/* d[key], key 'len' bytes of UTF-8, borrowed; NULL with KeyError where d
   has no such key, or with another exception */
static inline LeObject *
LeDict_GetItemStringAndSize(LeObject *d, const char *key, Py_ssize_t len)
{
    PyObject *k, *v;
    if (!LE_IS_REAL(d))
        return Le_api->dict_get_bytes(d, key, len);
    if ((k = le_key_str(key, len)) == NULL)
        return NULL;
    v = PyDict_GetItemWithError(d, k);
    if (v == NULL && !PyErr_Occurred())
        PyErr_SetObject(PyExc_KeyError, k);
    Py_DECREF(k);
    return v;
}

/* the same, key a C string */
static inline LeObject *
LeDict_GetItemString(LeObject *d, const char *key)
{
    return LeDict_GetItemStringAndSize(d, key, (Py_ssize_t)strlen(key));
}

/* the same, key any object */
static inline LeObject *
LeDict_GetItem(LeObject *d, LeObject *key)
{
    PyObject *v;
    if (!LE_IS_REAL(d) || !LE_IS_REAL(key))
        return Le_api->dict_get(d, key);
    v = PyDict_GetItemWithError(d, key);
    if (v == NULL && !PyErr_Occurred()) {
        PyObject *args = PyTuple_Pack(1, key);
        if (args != NULL) {
            PyErr_SetObject(PyExc_KeyError, args);
            Py_DECREF(args);
        }
    }
    return v;
}

/* as PyDict_Next: d's next key and value, borrowed, from *pos; 0 at the
   end */
static inline int
LeDict_Next(LeObject *d, Py_ssize_t *pos, LeObject **key, LeObject **value)
{
    if (!LE_IS_REAL(d))
        return Le_api->dict_next(d, pos, key, value);
    return PyDict_Next(d, pos, key, value);
}

/*** lists ***/

/* as PyList_New; in compact mode a list of no items is a block */
static inline LeObject *
LeList_New(Py_ssize_t size)
{
    if (le_mode && size == 0)
        return Le_api->list_new();
    return PyList_New(size);
}

/* as PyList_Append */
static inline int
LeList_Append(LeObject *l, LeObject *v)
{
    uintptr_t w;
    int kind;
    if (LE_IS_REAL(l) && LE_IS_REAL(v))
        return PyList_Append(l, v);
    w = le_word(v, &kind);
    return Le_api->list_append(l, w, kind);
}

static inline int
LeList_AppendInt64(LeObject *l, int64_t x)
{
    PyObject *v;
    int r;
    if (LE_IS_BLOCK(l))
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
    if (LE_IS_BLOCK(l)) {
        memcpy(&w, &x, sizeof(w));
        return Le_api->list_append(l, w, LE_VALUE_DOUBLE);
    }
    if ((v = PyFloat_FromDouble(x)) == NULL)
        return -1;
    r = PyList_Append(l, v);
    Py_DECREF(v);
    return r;
}

/* as PyList_Size */
static inline Py_ssize_t
LeList_Size(LeObject *l)
{
    if (!LE_IS_REAL(l))
        return Le_api->list_size(l);
    return PyList_Size(l);
}

/* as PyList_GetItem: item i, borrowed; NULL with IndexError where l has
   none */
static inline LeObject *
LeList_GetItem(LeObject *l, Py_ssize_t i)
{
    if (!LE_IS_REAL(l))
        return Le_api->list_get(l, i);
    return PyList_GetItem(l, i);
}

/*** Calls into Python ***/

/* as PyObject_Call, its arguments made real, in real mode */
static inline PyObject *
LeObject_Call(LeObject *callable, LeObject *args, LeObject *kwargs)
{
    PyObject *f = LeObject_AsPyObject(callable), *a = NULL, *k = NULL, *r;
    int mode = le_mode;
    if (f == NULL || (a = LeObject_AsPyObject(args)) == NULL ||
        (kwargs != NULL && (k = LeObject_AsPyObject(kwargs)) == NULL)) {
        Py_XDECREF(f);
        Py_XDECREF(a);
        return NULL;
    }
    le_mode = 0;
    r = PyObject_Call(f, a, k);
    le_mode = mode;
    Py_DECREF(f);
    Py_DECREF(a);
    Py_XDECREF(k);
    return r;
}

/*** The module's entries ***/

#define LE_ARGS_MAX 8

/* fn called from CPython, with real objects, in real mode */
static inline PyObject *
Le_CallFromPython(LeCFunction fn, PyObject *self, PyObject *const *args,
                  Py_ssize_t nargs)
{
    LeValue values[LE_ARGS_MAX];
    LeValue r;
    Py_ssize_t i;
    int mode = le_mode;
    if (nargs > LE_ARGS_MAX) {
        PyErr_SetString(PyExc_TypeError, "too many arguments");
        return NULL;
    }
    for (i = 0; i < nargs; i++) {
        values[i].kind = LE_VALUE_OBJECT;
        values[i].u.o = args[i];
    }
    le_mode = 0;
    r = fn(self, values, nargs);
    le_mode = mode;
    return LeValue_AsPyObject(r);
}

/* fn called from compiled code, in compact mode (LeEntry) */
static inline long
le_call_from_lejit(LeCFunction fn, LeObject *self, const LeValue *args,
                   Py_ssize_t nargs, uintptr_t *out)
{
    int mode = le_mode;
    LeValue r;
    le_mode = 1;
    r = fn(self, args, nargs);
    le_mode = mode;
    out[0] = r.u.w;
    return (long)r.kind;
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
   LeMethodDef table, and its LeJIT entry in *entry, where LeJIT's table
   is one this header knows */
#define LE_INIT(name, defs)                                              \
    __attribute__((visibility("default")))                               \
    const LeMethodDef *LeInit_##name(const LeCapi *api, LeEntry *entry); \
    __attribute__((visibility("default")))                               \
    const LeMethodDef *LeInit_##name(const LeCapi *api, LeEntry *entry)  \
    {                                                                    \
        if (api == NULL || api->version < LE_CAPI_VERSION)               \
            return NULL;                                                 \
        Le_api = api;                                                    \
        *entry = le_call_from_lejit;                                     \
        return defs;                                                     \
    }

#endif /* LE_CAPI_TYPES_ONLY */
#endif /* LEJIT_CAPI_H */
