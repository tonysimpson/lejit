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

/* The table LeJIT gives LeInit_<name>: only what changes LeJIT's state
   (making, storing, counting, making real, the key cache); the readers
   are this header's own. The setters take a value word 'w' of kind 'kind'
   (LE_VALUE_...), borrowed. The version covers the table and the block
   layouts mirrored below: an extension built for another version runs as
   without LeJIT until it is rebuilt. */
#define LE_CAPI_VERSION 4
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
    /* the str of the 'len' bytes of UTF-8 at 'key', a new reference, from
       LeJIT's key cache: the same object as a compact dict's key while the
       cache keeps it; NULL with an exception */
    PyObject *(*key_str)(const char *key, Py_ssize_t len);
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

/* The blocks the readers read, as LeJIT lays them out (compact.h), part
   of the API: a change to anything here changes LE_CAPI_VERSION. LeJIT
   checks these against its own when it is built (Modules/pcapi.c).

   A block's word is its address with the low bit set. Its head is its
   layout's address (below 4 GB, aligned to 16), or, once C code made it
   real, its real object's address with the low bit set. Of a layout the
   readers read its type, its 'order' (a list's kind), its slot formats
   'kinds', 'ops' (not NULL: laid out by LeJIT's own code), and a dict's
   'keys' (a shaped dict: a tuple of its keys, exact strs and ints, entry
   i's value in slot i), 'shared' (not NULL: a shared-keys dict) and
   'rkinds' (a shared-keys dict's entry formats, two an entry, the
   value's second). */
typedef struct {
    uintptr_t head;
    uintptr_t meta;
    uintptr_t id;
    uintptr_t slots[];
} LeBlockLayout;
/* a list: 'size' items in 'items', each in the list's kind, or, for a
   repeat, the one value 'value' */
typedef struct {
    uintptr_t head;
    uintptr_t meta;
    uintptr_t id;
    Py_ssize_t size;
    Py_ssize_t allocated;
    union {
        uintptr_t *items;
        uintptr_t value;
    } u;
} LeListLayout;
/* a shared-keys or table dict's entries, at its slot 0: entry e's key and
   value words entries[2 * e] and [2 * e + 1], 'nentries' used. A
   shared-keys dict has no holes; a table's deleted entries are 0, and it
   has CPython's index ('hashes', 'indices', 'mask'). */
typedef struct {
    Py_ssize_t used;
    Py_ssize_t nentries;
    Py_ssize_t usable;
    size_t mask;
    uintptr_t *entries;
    Py_hash_t *hashes;
    size_t words;
    uintptr_t unicode;
    uint64_t version;
    int32_t indices[];
} LeDictLayout;
#define LE_LAYOUT_TP_AT 0
#define LE_LAYOUT_ORDER_AT 16
#define LE_LAYOUT_KINDS_AT 64
#define LE_LAYOUT_OPS_AT 808
#define LE_LAYOUT_KEYS_AT 816
#define LE_LAYOUT_SHARED_AT 832
#define LE_LAYOUT_RKINDS_AT 840
/* what a word of each format holds: a real object or a tagged block; a C
   long; a double; None, True or False (the word unused); 0 or 1; a block;
   a block or 0 for None; nothing; an object or 0 for nothing */
enum {
    LE_FORMAT_OBJECT,
    LE_FORMAT_INT,
    LE_FORMAT_FLOAT,
    LE_FORMAT_NONE,
    LE_FORMAT_TRUE,
    LE_FORMAT_FALSE,
    LE_FORMAT_BOOL,
    LE_FORMAT_LINK,
    LE_FORMAT_LINK_OR_NONE,
    LE_FORMAT_UNSET,
    LE_FORMAT_MAYBE_UNSET
};
/* a list's kind: items of format object, int or float; none yet; or a
   repeat, LE_LIST_OF_REPEATS + its value's format */
enum {
    LE_LIST_OF_OBJECTS,
    LE_LIST_OF_INTS,
    LE_LIST_OF_FLOATS,
    LE_LIST_OF_NONE,
    LE_LIST_OF_REPEATS
};
#define LE_HEAD_REAL 1
#define LE_HEAD_LAYOUT_MASK ((uintptr_t)0xFFFFFFF0)
#define LE_HEAD_REAL_MASK ((((uintptr_t)1 << 48) - 1) & ~(uintptr_t)15)
#define LE_DICT_EMPTY_INDEX (-1)
#define LE_DICT_PERTURB_SHIFT 5

/* A typed function's result: its value and its kind (LE_VALUE_...), an
   error where it raised. Returned in two registers. */
typedef struct {
    union {
        int64_t i;
        double d;
        LeObject *o;
    } value;
    intptr_t kind;
} LeResult;

/* the type of a typed function's parameter or result: an int64 (C long or
   long long), a C int, a double, or an LeObject * */
enum {
    LE_TYPE_OBJECT = LE_VALUE_OBJECT,
    LE_TYPE_INT64 = LE_VALUE_INT64,
    LE_TYPE_DOUBLE = LE_VALUE_DOUBLE,
    LE_TYPE_INT
};
/* what a typed function takes first: nothing, its module, an instance */
enum { LE_SELF_NONE, LE_SELF_MODULE, LE_SELF_INSTANCE };

/* A typed function as LeJIT learns it: its CPython entry (the
   PyMethodDef's ml_meth), its LeJIT entry (the function's own signature,
   called in compact mode), the types of its 'nargs' parameters after
   'self', and its result's */
typedef struct {
    void *cpython;
    void *lejit;
    const unsigned char *types;
    int nargs;
    int result;
    int self;
    int unused;
} LeTypedDef;

/* What LeInit_<name> gives LeJIT: its LeJIT entry for LeValue functions,
   its LeMethodDef table (or NULL), and its typed functions */
typedef struct {
    LeEntry entry;
    const LeMethodDef *defs;
    const LeTypedDef *typed;
    Py_ssize_t ntyped;
} LeModule;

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

/*** Blocks, read in place ***/

static inline LeBlockLayout *
le_block(LeObject *o)
{
    return (LeBlockLayout *)((uintptr_t)o - 1);
}

/* block o's layout, or NULL where C code made it real */
static inline const char *
le_layout(LeObject *o)
{
    uintptr_t head = le_block(o)->head;
    return head & LE_HEAD_REAL ? NULL
                               : (const char *)(head & LE_HEAD_LAYOUT_MASK);
}

#define LE_LAYOUT_FIELD(l, at, type) (*(type const *)((l) + (at)))

/* what the readers read block o as: what it is of these, else other */
enum {
    LE_FORM_OTHER,
    LE_FORM_LIST,
    LE_FORM_SHAPED,
    LE_FORM_SHARED,
    LE_FORM_TABLE
};
static inline int
le_form(const char *l)
{
    PyTypeObject *tp = LE_LAYOUT_FIELD(l, LE_LAYOUT_TP_AT, PyTypeObject *);
    if (LE_LAYOUT_FIELD(l, LE_LAYOUT_OPS_AT, void *) != NULL)
        return LE_FORM_OTHER;
    if (tp == &PyList_Type)
        return LE_FORM_LIST;
    if (tp != &PyDict_Type)
        return LE_FORM_OTHER;
    if (LE_LAYOUT_FIELD(l, LE_LAYOUT_KEYS_AT, PyObject *) != NULL)
        return LE_FORM_SHAPED;
    if (LE_LAYOUT_FIELD(l, LE_LAYOUT_SHARED_AT, void *) != NULL)
        return LE_FORM_SHARED;
    return LE_FORM_TABLE;
}

/* the real object of block o, borrowed (the block keeps it): made real
   now where C code hadn't; NULL with an exception */
static inline PyObject *
le_block_real(LeObject *o)
{
    uintptr_t head = le_block(o)->head;
    PyObject *r;
    if (head & LE_HEAD_REAL)
        return (PyObject *)(head & LE_HEAD_REAL_MASK);
    if ((r = Le_api->real(o)) != NULL)
        Py_DECREF(r);
    return r;
}

/* the LeObject * of the word at 'at', of format 'format': a real object
   or block as it is, a number its word's address tagged, None and bools
   their objects; NULL where it is unset */
static inline LeObject *
le_word_value(const uintptr_t *at, int format)
{
    switch (format) {
        case LE_FORMAT_INT:
            return (LeObject *)((uintptr_t)at | LE_RAW_INT64);
        case LE_FORMAT_FLOAT:
            return (LeObject *)((uintptr_t)at | LE_RAW_DOUBLE);
        case LE_FORMAT_NONE:
            return Py_None;
        case LE_FORMAT_TRUE:
            return Py_True;
        case LE_FORMAT_FALSE:
            return Py_False;
        case LE_FORMAT_BOOL:
            return *at ? Py_True : Py_False;
        case LE_FORMAT_LINK_OR_NONE:
            return *at != 0 ? (LeObject *)*at : Py_None;
        case LE_FORMAT_UNSET:
            return NULL;
        default:
            return (LeObject *)*at;
    }
}

/* as Py_TYPE: o's type, borrowed (a raw value's is int or float) */
static inline PyTypeObject *
Le_TYPE(LeObject *o)
{
    const char *l;
    if (LE_IS_REAL(o))
        return Py_TYPE(o);
    if (LE_IS_BLOCK(o)) {
        if ((l = le_layout(o)) == NULL)
            return Py_TYPE(le_block_real(o));
        return LE_LAYOUT_FIELD(l, LE_LAYOUT_TP_AT, PyTypeObject *);
    }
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

/* whether str s is the 'len' bytes of UTF-8 at 'key' */
static inline int
le_str_is_bytes(PyObject *s, const char *key, Py_ssize_t len)
{
    const char *utf8;
    Py_ssize_t n;
    if (PyUnicode_IS_COMPACT_ASCII(s))
        return PyUnicode_GET_LENGTH(s) == len &&
               memcmp(PyUnicode_DATA(s), key, (size_t)len) == 0;
    if ((utf8 = PyUnicode_AsUTF8AndSize(s, &n)) == NULL) {
        PyErr_Clear();
        return 0;
    }
    return n == len && memcmp(utf8, key, (size_t)len) == 0;
}

/* whether stored key s (a word) and 'key', an exact str or int, are the
   same key: 1, 0, or -1 where only CPython's comparison may tell (s is
   another kind of key) */
static inline int
le_key_same(uintptr_t s, PyObject *key)
{
    PyObject *k = (PyObject *)s;
    int r;
    if (k == key)
        return 1;
    if (!LE_IS_REAL(k) || (!PyUnicode_CheckExact(k) && !PyLong_CheckExact(k)))
        return -1;
    if (Py_TYPE(k) != Py_TYPE(key))
        return 0;
    r = PyUnicode_CheckExact(k) ? PyUnicode_Compare(k, key) == 0
                                : PyObject_RichCompareBool(k, key, Py_EQ);
    if (PyErr_Occurred()) {
        PyErr_Clear();
        return -1;
    }
    return r > 0;
}

/* the entry of key (an exact str or int, of hash 'hash') in table dict
   t, as CPython's probe finds it; -1 where it has none; -2 where only
   CPython's comparison may tell */
static __attribute__((noinline, unused)) Py_ssize_t
le_table_find(const LeDictLayout *t, PyObject *key, Py_hash_t hash)
{
    size_t perturb = (size_t)hash, i = (size_t)hash & t->mask;
    for (;;) {
        int32_t ix = t->indices[i];
        int same;
        if (ix == LE_DICT_EMPTY_INDEX)
            return -1;
        if (ix >= 0 && t->entries[2 * ix + 1] != 0 &&
            ((PyObject *)t->entries[2 * ix] == key || t->hashes[ix] == hash)) {
            same = le_key_same(t->entries[2 * ix], key);
            if (same != 0)
                return same > 0 ? ix : -2;
        }
        perturb >>= LE_DICT_PERTURB_SHIFT;
        i = (i * 5 + perturb + 1) & t->mask;
    }
}

/* d[key] of real dict d, borrowed; NULL with KeyError where it has none */
static inline LeObject *
le_real_dict_get(PyObject *d, PyObject *key)
{
    PyObject *v = PyDict_GetItemWithError(d, key), *args;
    if (v == NULL && !PyErr_Occurred() &&
        (args = PyTuple_Pack(1, key)) != NULL) {
        PyErr_SetObject(PyExc_KeyError, args);
        Py_DECREF(args);
    }
    return v;
}

/* the value of key (an exact str or int) in compact dict d of layout l
   and form 'form', borrowed; NULL with KeyError where it has none, or
   with no exception set where only CPython's lookup may tell */
static __attribute__((noinline, unused)) LeObject *
le_block_dict_get(LeObject *d, const char *l, int form, PyObject *key)
{
    const LeDictLayout *t = (const LeDictLayout *)le_block(d)->slots[0];
    LeObject *v = NULL;
    Py_ssize_t i, n;
    Py_hash_t hash;
    int same;
    if (form == LE_FORM_SHAPED) {
        PyObject *keys = LE_LAYOUT_FIELD(l, LE_LAYOUT_KEYS_AT, PyObject *);
        const unsigned char *kinds =
            (const unsigned char *)(l + LE_LAYOUT_KINDS_AT);
        n = PyTuple_GET_SIZE(keys);
        for (i = 0; i < n; i++)
            if (PyTuple_GET_ITEM(keys, i) == key)
                break;
        if (i == n)
            for (i = 0; i < n; i++) {
                same = le_key_same((uintptr_t)PyTuple_GET_ITEM(keys, i), key);
                if (same < 0)
                    return NULL;
                if (same > 0)
                    break;
            }
        /* a maybe-unset slot's 0 is no value */
        if (i < n)
            v = le_word_value(&le_block(d)->slots[i], kinds[i]);
    }
    else if (form == LE_FORM_SHARED) {
        const unsigned char *rkinds =
            LE_LAYOUT_FIELD(l, LE_LAYOUT_RKINDS_AT, unsigned char *);
        n = t->used;
        /* its keys are exact strs, mostly the same objects as the key */
        for (i = 0; i < n; i++)
            if ((PyObject *)t->entries[2 * i] == key)
                break;
        if (i == n && PyUnicode_CheckExact(key))
            for (i = 0; i < n; i++)
                if (le_key_same(t->entries[2 * i], key) > 0)
                    break;
        if (i < n)
            v = le_word_value(&t->entries[2 * i + 1], rkinds[2 * i + 1]);
    }
    else {
        if ((hash = PyObject_Hash(key)) == -1)
            return NULL;
        i = le_table_find(t, key, hash);
        if (i == -2)
            return NULL;
        if (i >= 0)
            v = (LeObject *)t->entries[2 * i + 1];
    }
    if (v == NULL) {
        PyObject *args = PyTuple_Pack(1, key);
        if (args != NULL) {
            PyErr_SetObject(PyExc_KeyError, args);
            Py_DECREF(args);
        }
    }
    return v;
}

/* d[key], key any object, borrowed; NULL with KeyError where d has no
   such key, or with another exception */
static inline LeObject *
LeDict_GetItem(LeObject *d, LeObject *key)
{
    PyObject *real;
    const char *l;
    LeObject *v;
    int form;
    if (!LE_IS_REAL(key)) {
        if ((real = LeObject_AsPyObject(key)) == NULL)
            return NULL;
        v = LeDict_GetItem(d, real);
        Py_DECREF(real);
        return v;
    }
    if (LE_IS_REAL(d))
        return le_real_dict_get(d, key);
    if ((l = le_layout(d)) != NULL &&
        (PyUnicode_CheckExact(key) || PyLong_CheckExact(key)) &&
        (form = le_form(l)) >= LE_FORM_SHAPED) {
        v = le_block_dict_get(d, l, form, key);
        if (v != NULL || PyErr_Occurred())
            return v;
    }
    /* a key or a block only CPython's lookup reads */
    if ((real = le_block_real(d)) == NULL)
        return NULL;
    return le_real_dict_get(real, key);
}

/* the same, key 'len' bytes of UTF-8 */
static inline LeObject *
LeDict_GetItemStringAndSize(LeObject *d, const char *key, Py_ssize_t len)
{
    PyObject *k, *v;
    const char *l;
    int form;
    if (LE_IS_BLOCK(d) && (l = le_layout(d)) != NULL &&
        ((form = le_form(l)) == LE_FORM_SHARED || form == LE_FORM_SHAPED)) {
        /* compared as bytes, with no str made */
        Py_ssize_t e;
        if (form == LE_FORM_SHARED) {
            const LeDictLayout *t =
                (const LeDictLayout *)le_block(d)->slots[0];
            const unsigned char *rkinds =
                LE_LAYOUT_FIELD(l, LE_LAYOUT_RKINDS_AT, unsigned char *);
            for (e = 0; e < t->used; e++)
                if (le_str_is_bytes((PyObject *)t->entries[2 * e], key, len))
                    return le_word_value(&t->entries[2 * e + 1],
                                         rkinds[2 * e + 1]);
        }
        else {
            PyObject *keys = LE_LAYOUT_FIELD(l, LE_LAYOUT_KEYS_AT, PyObject *);
            const unsigned char *kinds =
                (const unsigned char *)(l + LE_LAYOUT_KINDS_AT);
            for (e = 0; e < PyTuple_GET_SIZE(keys); e++)
                if (PyUnicode_CheckExact(PyTuple_GET_ITEM(keys, e)) &&
                    le_str_is_bytes(PyTuple_GET_ITEM(keys, e), key, len)) {
                    v = le_word_value(&le_block(d)->slots[e], kinds[e]);
                    if (v != NULL)
                        return v;
                    break;
                }
        }
        if ((k = PyUnicode_DecodeUTF8(key, len, NULL)) != NULL) {
            PyErr_SetObject(PyExc_KeyError, k);
            Py_DECREF(k);
        }
        return NULL;
    }
    k = LE_IS_BLOCK(d) ? Le_api->key_str(key, len) : le_key_str(key, len);
    if (k == NULL)
        return NULL;
    v = LeDict_GetItem(d, k);
    Py_DECREF(k);
    return v;
}

/* the same, key a C string */
static inline LeObject *
LeDict_GetItemString(LeObject *d, const char *key)
{
    return LeDict_GetItemStringAndSize(d, key, (Py_ssize_t)strlen(key));
}

/* as PyDict_Next: d's next key and value, borrowed, from *pos; 0 at the
   end */
static inline int
LeDict_Next(LeObject *d, Py_ssize_t *pos, LeObject **key, LeObject **value)
{
    const LeDictLayout *t;
    const char *l;
    PyObject *real;
    Py_ssize_t i = *pos;
    int form;
    if (LE_IS_REAL(d))
        return PyDict_Next(d, pos, key, value);
    if ((l = le_layout(d)) == NULL || (form = le_form(l)) < LE_FORM_SHAPED) {
        if ((real = le_block_real(d)) == NULL) {
            PyErr_Clear();
            return 0;
        }
        return PyDict_Next(real, pos, key, value);
    }
    if (form == LE_FORM_SHAPED) {
        PyObject *keys = LE_LAYOUT_FIELD(l, LE_LAYOUT_KEYS_AT, PyObject *);
        const unsigned char *kinds =
            (const unsigned char *)(l + LE_LAYOUT_KINDS_AT);
        for (; i < PyTuple_GET_SIZE(keys); i++) {
            LeObject *v = le_word_value(&le_block(d)->slots[i], kinds[i]);
            if (v == NULL)
                continue;
            *pos = i + 1;
            if (key != NULL)
                *key = PyTuple_GET_ITEM(keys, i);
            if (value != NULL)
                *value = v;
            return 1;
        }
        return 0;
    }
    t = (const LeDictLayout *)le_block(d)->slots[0];
    for (; i >= 0 && i < t->nentries; i++) {
        if (t->entries[2 * i + 1] == 0 && form == LE_FORM_TABLE)
            continue;
        *pos = i + 1;
        if (key != NULL)
            *key = (LeObject *)t->entries[2 * i];
        if (value != NULL)
            *value = form == LE_FORM_TABLE
                         ? (LeObject *)t->entries[2 * i + 1]
                         : le_word_value(
                               &t->entries[2 * i + 1],
                               LE_LAYOUT_FIELD(l, LE_LAYOUT_RKINDS_AT,
                                               unsigned char *)[2 * i + 1]);
        return 1;
    }
    return 0;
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
    const char *layout;
    PyObject *real;
    if (LE_IS_REAL(l))
        return PyList_Size(l);
    if ((layout = le_layout(l)) != NULL && le_form(layout) == LE_FORM_LIST)
        return ((const LeListLayout *)le_block(l))->size;
    if ((real = le_block_real(l)) == NULL)
        return -1;
    return PyList_Size(real);
}

/* as PyList_GetItem: item i, borrowed; NULL with IndexError where l has
   none */
static inline LeObject *
LeList_GetItem(LeObject *l, Py_ssize_t i)
{
    const LeListLayout *c = (const LeListLayout *)le_block(l);
    const char *layout;
    PyObject *real;
    int kind;
    if (LE_IS_REAL(l))
        return PyList_GetItem(l, i);
    if ((layout = le_layout(l)) != NULL && le_form(layout) == LE_FORM_LIST) {
        if ((size_t)i >= (size_t)c->size) {
            PyErr_SetString(PyExc_IndexError, "list index out of range");
            return NULL;
        }
        kind = (int)LE_LAYOUT_FIELD(layout, LE_LAYOUT_ORDER_AT, uintptr_t);
        if (kind < LE_LIST_OF_NONE)
            return le_word_value(&c->u.items[i], kind);
        return le_word_value(&c->u.value, kind - LE_LIST_OF_REPEATS);
    }
    if ((real = le_block_real(l)) == NULL)
        return NULL;
    return PyList_GetItem(real, i);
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

/*** Typed functions ***

   A function with C parameters and a C result, declared before its
   definition, which the compiler checks against the declaration:

       LE_FUNC(double, dist, double, double);
       static LE_RESULT(double)
       dist(double x, double y)
       {
           LE_RETURN(sqrt(x * x + y * y));
       }

   LE_FUNC(R, name, types...) takes no self; LE_MODULE_FUNC(R, name,
   types...) takes the module first, an LeObject * not listed;
   LE_METHOD(R, name, Self *, types...) takes the instance first, of its
   type's own struct. Types (up to six): int64_t (long, long long), int,
   double, LeObject * (borrowed); the result's the same (an LeObject * a
   new reference). Any other is a compile error. The body ends with
   LE_RETURN(v), LE_RAISE(exc, msg) or LE_RAISE_CURRENT(); a plain return
   doesn't compile. LE_RETURN's number is converted to the result type as
   C's return converts it.

   The declaration makes two entries: the CPython entry, which converts
   its arguments as CPython's converters do (PyFloat_AsDouble,
   PyLong_AsLong, ...) and calls the function in real mode, put in a
   PyMethodDef table by LE_PYMETHOD(name, doc); and the LeJIT entry, of
   the function's own signature, which compiled code calls directly, with
   numbers in registers, in compact mode, where it has at most five
   parameters after its self (else it calls the CPython entry). LE_INIT
   gives LeJIT every typed function of the extension. */

/* the result type: one for every R, which R only checks */
extern LeResult le_result_type;
#define LE_RESULT(R)                            \
    __typeof__(_Generic((R *)0,                 \
                   long *: le_result_type,      \
                   long long *: le_result_type, \
                   int *: le_result_type,       \
                   double *: le_result_type,    \
                   LeObject **: le_result_type))

static inline LeResult
le_result_int64(int64_t i)
{
    LeResult r;
    r.value.i = i;
    r.kind = LE_VALUE_INT64;
    return r;
}

static inline LeResult
le_result_double(double d)
{
    LeResult r;
    r.value.d = d;
    r.kind = LE_VALUE_DOUBLE;
    return r;
}

/* o's reference is the result's; a raw value's number is; NULL an error
   (the exception set) */
static inline LeResult
le_result_object(LeObject *o)
{
    LeValue v = LeValue_Object(o);
    LeResult r;
    r.value.i = v.u.i;
    r.kind = v.kind;
    return r;
}

static inline LeResult
le_result_error(void)
{
    LeResult r;
    r.value.i = 0;
    r.kind = LE_VALUE_ERROR;
    return r;
}

#define LE_RETURN(v)                  \
    return _Generic((v),              \
        double: le_result_double,     \
        float: le_result_double,      \
        LeObject *: le_result_object, \
        default: le_result_int64)(v)
#define LE_RAISE(exc, msg)             \
    do {                               \
        PyErr_SetString((exc), (msg)); \
        return le_result_error();      \
    } while (0)
/* the exception set already, as by a failed read or converter */
#define LE_RAISE_CURRENT() return le_result_error()

/* r as a real object, a new reference; NULL with an exception */
static inline PyObject *
le_result_py(LeResult r)
{
    LeValue v;
    v.kind = r.kind;
    v.u.i = r.value.i;
    return LeValue_AsPyObject(v);
}

/* r as a function of result type 'type' gives it: a number converted
   to its type as C's return converts it */
static inline LeResult
le_result_as(int type, LeResult r)
{
    if (type == LE_TYPE_DOUBLE && r.kind == LE_VALUE_INT64) {
        r.value.d = (double)r.value.i;
        r.kind = LE_VALUE_DOUBLE;
    }
    else if (type != LE_TYPE_DOUBLE && type != LE_TYPE_OBJECT &&
             r.kind == LE_VALUE_DOUBLE) {
        r.value.i = (int64_t)r.value.d;
        r.kind = LE_VALUE_INT64;
    }
    if (type == LE_TYPE_INT && r.kind == LE_VALUE_INT64)
        r.value.i = (int)r.value.i;
    return r;
}

/* the code of type T, a compile error for any other */
#define LE__TYPE(T)                 \
    _Generic((T *)0,                \
        long *: LE_TYPE_INT64,      \
        long long *: LE_TYPE_INT64, \
        int *: LE_TYPE_INT,         \
        double *: LE_TYPE_DOUBLE,   \
        LeObject **: LE_TYPE_OBJECT)
/* the kind of value a function of result type R returns */
#define LE__RESULT(R)                \
    _Generic((R *)0,                 \
        long *: LE_VALUE_INT64,      \
        long long *: LE_VALUE_INT64, \
        int *: LE_VALUE_INT64,       \
        double *: LE_VALUE_DOUBLE,   \
        LeObject **: LE_VALUE_OBJECT)

/* argument o converted as CPython's converter for the type of *out: 0,
   or -1 with its exception */
static inline int
le_conv_long(PyObject *o, long *out)
{
    *out = PyLong_AsLong(o);
    return *out == -1 && PyErr_Occurred() ? -1 : 0;
}

static inline int
le_conv_long_long(PyObject *o, long long *out)
{
    *out = PyLong_AsLongLong(o);
    return *out == -1 && PyErr_Occurred() ? -1 : 0;
}

static inline int
le_conv_int(PyObject *o, int *out)
{
    long x = PyLong_AsLong(o);
    if (x == -1 && PyErr_Occurred())
        return -1;
    if (x > INT_MAX || x < INT_MIN) {
        PyErr_SetString(PyExc_OverflowError,
                        "Python int too large to convert to C int");
        return -1;
    }
    *out = (int)x;
    return 0;
}

static inline int
le_conv_double(PyObject *o, double *out)
{
    *out = PyFloat_AsDouble(o);
    return *out == -1.0 && PyErr_Occurred() ? -1 : 0;
}

static inline int
le_conv_object(PyObject *o, LeObject **out)
{
    *out = o;
    return 0;
}

#define LE__CONV(i)                                           \
    if (_Generic(&a##i,                                       \
            long *: le_conv_long,                             \
            long long *: le_conv_long_long,                   \
            int *: le_conv_int,                               \
            double *: le_conv_double,                         \
            LeObject **: le_conv_object)(args[i], &a##i) < 0) \
        return NULL;

/* the CPython entry's count check, as Argument Clinic words it */
static inline int
le_check_nargs(const char *name, Py_ssize_t nargs, Py_ssize_t n)
{
    if (nargs == n)
        return 0;
    PyErr_Format(PyExc_TypeError, "%.200s expected %zd argument%s, got %zd",
                 name, n, n == 1 ? "" : "s", nargs);
    return -1;
}

/* per count of parameters: their declarations (first or after self),
   names, types and conversions */
#define LE__COUNT(...) LE__COUNT_(x, ##__VA_ARGS__, 6, 5, 4, 3, 2, 1, 0)
#define LE__COUNT_(x, a, b, c, d, e, f, n, ...) n
#define LE__CAT(a, b) LE__CAT_(a, b)
#define LE__CAT_(a, b) a##b
#define LE__EACH(what, ...) LE__CAT(what, LE__COUNT(__VA_ARGS__))(__VA_ARGS__)

#define LE__PARAMS0() void
#define LE__PARAMS1(t0) t0 a0
#define LE__PARAMS2(t0, t1) t0 a0, t1 a1
#define LE__PARAMS3(t0, t1, t2) t0 a0, t1 a1, t2 a2
#define LE__PARAMS4(t0, t1, t2, t3) t0 a0, t1 a1, t2 a2, t3 a3
#define LE__PARAMS5(t0, t1, t2, t3, t4) t0 a0, t1 a1, t2 a2, t3 a3, t4 a4
#define LE__PARAMS6(t0, t1, t2, t3, t4, t5) \
    t0 a0, t1 a1, t2 a2, t3 a3, t4 a4, t5 a5
#define LE__MORE0()
#define LE__MORE1(...) , LE__PARAMS1(__VA_ARGS__)
#define LE__MORE2(...) , LE__PARAMS2(__VA_ARGS__)
#define LE__MORE3(...) , LE__PARAMS3(__VA_ARGS__)
#define LE__MORE4(...) , LE__PARAMS4(__VA_ARGS__)
#define LE__MORE5(...) , LE__PARAMS5(__VA_ARGS__)
#define LE__MORE6(...) , LE__PARAMS6(__VA_ARGS__)
#define LE__NAMES0()
#define LE__NAMES1(...) a0
#define LE__NAMES2(...) a0, a1
#define LE__NAMES3(...) a0, a1, a2
#define LE__NAMES4(...) a0, a1, a2, a3
#define LE__NAMES5(...) a0, a1, a2, a3, a4
#define LE__NAMES6(...) a0, a1, a2, a3, a4, a5
#define LE__ANAMES0()
#define LE__ANAMES1(...) , a0
#define LE__ANAMES2(...) , a0, a1
#define LE__ANAMES3(...) , a0, a1, a2
#define LE__ANAMES4(...) , a0, a1, a2, a3
#define LE__ANAMES5(...) , a0, a1, a2, a3, a4
#define LE__ANAMES6(...) , a0, a1, a2, a3, a4, a5
#define LE__TYPES0() 0
#define LE__TYPES1(t0) LE__TYPE(t0)
#define LE__TYPES2(t0, ...) LE__TYPE(t0), LE__TYPES1(__VA_ARGS__)
#define LE__TYPES3(t0, ...) LE__TYPE(t0), LE__TYPES2(__VA_ARGS__)
#define LE__TYPES4(t0, ...) LE__TYPE(t0), LE__TYPES3(__VA_ARGS__)
#define LE__TYPES5(t0, ...) LE__TYPE(t0), LE__TYPES4(__VA_ARGS__)
#define LE__TYPES6(t0, ...) LE__TYPE(t0), LE__TYPES5(__VA_ARGS__)
#define LE__DECLS0()
#define LE__DECLS1(t0) t0 a0;
#define LE__DECLS2(t0, t1) \
    t0 a0;                 \
    t1 a1;
#define LE__DECLS3(t0, t1, t2) \
    t0 a0;                     \
    t1 a1;                     \
    t2 a2;
#define LE__DECLS4(t0, t1, t2, t3) \
    t0 a0;                         \
    t1 a1;                         \
    t2 a2;                         \
    t3 a3;
#define LE__DECLS5(t0, t1, t2, t3, t4) \
    t0 a0;                             \
    t1 a1;                             \
    t2 a2;                             \
    t3 a3;                             \
    t4 a4;
#define LE__DECLS6(t0, t1, t2, t3, t4, t5) \
    t0 a0;                                 \
    t1 a1;                                 \
    t2 a2;                                 \
    t3 a3;                                 \
    t4 a4;                                 \
    t5 a5;
#define LE__CONVS0()
#define LE__CONVS1(...) LE__CONV(0)
#define LE__CONVS2(...) LE__CONV(0) LE__CONV(1)
#define LE__CONVS3(...) LE__CONV(0) LE__CONV(1) LE__CONV(2)
#define LE__CONVS4(...) LE__CONV(0) LE__CONV(1) LE__CONV(2) LE__CONV(3)
#define LE__CONVS5(...) \
    LE__CONV(0) LE__CONV(1) LE__CONV(2) LE__CONV(3) LE__CONV(4)
#define LE__CONVS6(...) \
    LE__CONV(0) LE__CONV(1) LE__CONV(2) LE__CONV(3) LE__CONV(4) LE__CONV(5)

#define LE__UNPAREN(x) LE__UNPAREN_ x
#define LE__UNPAREN_(...) __VA_ARGS__

/* the prototype, then the LeJIT entry, the CPython entry and the record
   LE_INIT finds in the extension's section le_typed. 'params' is the
   parameter list, 'lcall' and 'pcall' the arguments the entries pass, in
   parentheses. */
#define LE__TYPED(R, name, selfkind, params, lcall, pcall, ...)               \
    static LE_RESULT(R) name(LE__UNPAREN(params));                            \
    static LeResult le_lejit_##name(LE__UNPAREN(params))                      \
    {                                                                         \
        int mode = le_mode;                                                   \
        LeResult r;                                                           \
        le_mode = 1;                                                          \
        r = name(LE__UNPAREN(lcall));                                         \
        le_mode = mode;                                                       \
        return le_result_as(LE__TYPE(R), r);                                  \
    }                                                                         \
    static PyObject *le_cpython_##name(PyObject *self, PyObject *const *args, \
                                       Py_ssize_t nargs)                      \
    {                                                                         \
        int mode = le_mode;                                                   \
        LeResult r;                                                           \
        LE__EACH(LE__DECLS, __VA_ARGS__)                                      \
        (void)self;                                                           \
        (void)args;                                                           \
        if (le_check_nargs(#name, nargs, LE__COUNT(__VA_ARGS__)) < 0)         \
            return NULL;                                                      \
        LE__EACH(LE__CONVS, __VA_ARGS__)                                      \
        le_mode = 0;                                                          \
        r = name(LE__UNPAREN(pcall));                                         \
        le_mode = mode;                                                       \
        return le_result_py(le_result_as(LE__TYPE(R), r));                    \
    }                                                                         \
    static const unsigned char le_types_##name[] = {                          \
        LE__EACH(LE__TYPES, __VA_ARGS__)};                                    \
    static const LeTypedDef le_typed_##name __attribute__((                   \
        used, section("le_typed"), aligned(8))) = {(void *)le_cpython_##name, \
                                                   (void *)le_lejit_##name,   \
                                                   le_types_##name,           \
                                                   LE__COUNT(__VA_ARGS__),    \
                                                   LE__RESULT(R),             \
                                                   selfkind,                  \
                                                   0}

#define LE_FUNC(R, name, ...)                                             \
    LE__TYPED(R, name, LE_SELF_NONE, (LE__EACH(LE__PARAMS, __VA_ARGS__)), \
              (LE__EACH(LE__NAMES, __VA_ARGS__)),                         \
              (LE__EACH(LE__NAMES, __VA_ARGS__)), ##__VA_ARGS__)
#define LE_MODULE_FUNC(R, name, ...)                             \
    LE__TYPED(R, name, LE_SELF_MODULE,                           \
              (LeObject * self LE__EACH(LE__MORE, __VA_ARGS__)), \
              (self LE__EACH(LE__ANAMES, __VA_ARGS__)),          \
              (self LE__EACH(LE__ANAMES, __VA_ARGS__)), ##__VA_ARGS__)
#define LE_METHOD(R, name, Self, ...)                      \
    LE__TYPED(R, name, LE_SELF_INSTANCE,                   \
              (Self self LE__EACH(LE__MORE, __VA_ARGS__)), \
              (self LE__EACH(LE__ANAMES, __VA_ARGS__)),    \
              ((Self)self LE__EACH(LE__ANAMES, __VA_ARGS__)), ##__VA_ARGS__)

/* the PyMethodDef of typed function 'name', for a module's or a type's
   table */
#define LE_PYMETHOD(name, doc) \
    {#name, (PyCFunction)(void (*)(void))le_cpython_##name, METH_FASTCALL, doc}

/* the extension's typed functions, its section le_typed */
extern const LeTypedDef __start_le_typed[]
    __attribute__((weak, visibility("hidden")));
extern const LeTypedDef __stop_le_typed[]
    __attribute__((weak, visibility("hidden")));

/* LeInit_<name>, which LeJIT calls with its table: 1 with the module's
   LeJIT entry, its LeMethodDef table 'table' (or NULL) and its typed
   functions in *m, where LeJIT's table and block layouts are this
   header's version; else 0, and the module runs as without LeJIT */
#define LE_INIT(name, table)                                  \
    __attribute__((visibility("default"))) int LeInit_##name( \
        const LeCapi *api, LeModule *m);                      \
    __attribute__((visibility("default"))) int LeInit_##name( \
        const LeCapi *api, LeModule *m)                       \
    {                                                         \
        if (api == NULL || api->version != LE_CAPI_VERSION)   \
            return 0;                                         \
        Le_api = api;                                         \
        m->entry = le_call_from_lejit;                        \
        m->defs = (table);                                    \
        m->typed = __start_le_typed;                          \
        m->ntyped = __start_le_typed == NULL                  \
                        ? 0                                   \
                        : __stop_le_typed - __start_le_typed; \
        return 1;                                             \
    }

#endif /* LE_CAPI_TYPES_ONLY */
#endif /* LEJIT_CAPI_H */
