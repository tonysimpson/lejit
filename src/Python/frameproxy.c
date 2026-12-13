#include "frameproxy.h"
#include "../generators.h"
#include "genreal.h"

/* A compiled frame's value shown to a frame reader (frameproxy.h).
   Forwarding is modelled on CPython's weakref.proxy
   (Objects/weakrefobject.c). */
typedef struct proxy_s {
    PyObject_HEAD le_proxy_place_t place; /* its frame; place.co held */
    /* a body's generator, which keeps its words: the real object, or its
       block, counted */
    PyObject *gen;
    le_compact_t *gen_block;
    le_compact_t *block; /* counted; NULL for a virtual value */
    int local, depth;
    signed char path[LE_PROXY_PATH];
    PyObject *real; /* once made real */
    int dead;
    /* on the list of proxies (le_proxy_sweep) */
    struct proxy_s *prev, *next;
} proxy_t;

/* one type for values that can't be called, one for those that can, so
   that callable() tells them apart, as weakref.proxy's two types do; both
   named ProxyLocal */
static PyTypeObject ProxyLocal_Type, ProxyLocalCallable_Type;

#define PROXY(o) ((proxy_t *)(o))

DEFINEFN bool
le_proxy_check(PyObject *o)
{
    return Py_TYPE(o) == &ProxyLocal_Type ||
           Py_TYPE(o) == &ProxyLocalCallable_Type;
}

static bool
block_real(le_compact_t *c)
{
    return (c->head & LE_COMPACT_TAG) && LE_COMPACT_POINTER(c->head) != 0;
}

/* Every proxy. A block's count is unseen by CPython's collector, so a
   cycle through one (a block holding a real object that holds the proxy)
   would never be freed: the collections that look for cycles of blocks
   first let each proxy go of its block where it no longer needs it
   (le_proxy_sweep). */
static proxy_t *proxies = NULL;

/* a proxy of a value of type tp (NULL: unknown) of the frame at 'place' */
static proxy_t *
proxy_new(const le_proxy_place_t *place, PyTypeObject *tp)
{
    proxy_t *p = PyObject_GC_New(proxy_t, tp != NULL && tp->tp_call != NULL
                                              ? &ProxyLocalCallable_Type
                                              : &ProxyLocal_Type);
    if (p == NULL)
        return NULL;
    p->place = *place;
    Py_INCREF(place->co);
    p->gen = NULL;
    p->gen_block = NULL;
    if (place->words != NULL) {
        PyObject *g = le_gen_holder_of_words(place->words, &p->gen_block);
        if (g != NULL) {
            Py_INCREF(g);
            p->gen = g;
        }
        else
            Le_INCREF((uintptr_t)p->gen_block | LE_COMPACT_TAG);
    }
    p->block = NULL;
    p->local = p->depth = 0;
    p->real = NULL;
    p->dead = 0;
    p->prev = NULL;
    p->next = proxies;
    if (proxies != NULL)
        proxies->prev = p;
    proxies = p;
    PyObject_GC_Track(p);
    return p;
}

static void
block_let_go(proxy_t *p)
{
    le_compact_t *c = p->block;
    if (c == NULL)
        return;
    p->block = NULL;
    le_compact_drop(c);
}

/* the proxy's frame is gone, or its value real: it holds nothing of it */
static void
place_let_go(proxy_t *p)
{
    le_compact_t *c = p->gen_block;
    p->gen_block = NULL;
    Py_CLEAR(p->gen);
    if (c != NULL)
        le_compact_drop(c);
}

/* where p's frame is, its generator's words now */
static const le_proxy_place_t *
place_of(proxy_t *p)
{
    if (p->gen != NULL)
        p->place.words = le_gen_words_of(p->gen);
    else if (p->gen_block != NULL)
        p->place.words =
            p->gen_block->head == LE_COMPACT_TAG /* forgotten */
                ? NULL
                : le_gen_words_of(
                      (PyObject *)((uintptr_t)p->gen_block | LE_COMPACT_TAG));
    else
        return p->place.words == NULL ? &p->place : NULL;
    return p->place.words != NULL ? &p->place : NULL;
}

static bool
place_running(proxy_t *p)
{
    const le_proxy_place_t *pl = place_of(p);
    return pl != NULL && le_proxy_place_running(pl);
}

DEFINEFN PyObject *
le_proxy_block(const le_proxy_place_t *place, le_compact_t *c)
{
    proxy_t *p;
    if (block_real(c)) {
        PyObject *r = (PyObject *)LE_COMPACT_POINTER(c->head);
        Py_INCREF(r);
        return r;
    }
    if ((p = proxy_new(
             place, ((le_layout_t *)LE_COMPACT_POINTER(c->head))->tp)) == NULL)
        return NULL;
    Le_INCREF((uintptr_t)c | LE_COMPACT_TAG);
    p->block = c;
    return (PyObject *)p;
}

DEFINEFN PyObject *
le_proxy_local(const le_proxy_place_t *place, int local,
               const signed char *path, int depth, PyTypeObject *tp)
{
    proxy_t *p = proxy_new(place, tp);
    if (p == NULL)
        return NULL;
    p->local = local;
    p->depth = depth;
    memcpy(p->path, path, depth);
    return (PyObject *)p;
}

/* the frame has gone, and the value with it */
static PyObject *
dead(proxy_t *p)
{
    p->dead = 1;
    block_let_go(p);
    place_let_go(p);
    PyErr_Format(PyExc_ReferenceError, "Dead frame %p:%p", p->place.ret,
                 p->place.base);
    return NULL;
}

/* the real object 'p' stands for, borrowed: made real, and its frame
   handed to ceval, the first time; NULL with an exception */
static PyObject *
proxy_real(proxy_t *p)
{
    PyObject *r;
    if (p->real != NULL)
        return p->real;
    if (p->dead)
        return dead(p);
    if (p->block != NULL) {
        if (!block_real(p->block)) {
            if ((p->block->head & LE_COMPACT_TAG) || !place_running(p))
                return dead(p);
            if (le_proxy_place_hand_off(place_of(p)) < 0)
                return NULL;
        }
        r = le_compact_real(p->block);
    }
    else {
        const le_proxy_place_t *pl = place_of(p);
        r = pl != NULL
                ? le_proxy_place_value(pl, p->local, p->path, p->depth, true)
                : NULL;
        if (r == NULL && !PyErr_Occurred())
            return dead(p);
    }
    if (r == NULL)
        return NULL;
    p->real = r;
    block_let_go(p);
    place_let_go(p);
    return r;
}

DEFINEFN PyObject *
le_proxy_real(PyObject *o)
{
    PyObject *r = proxy_real(PROXY(o));
    Py_XINCREF(r);
    return r;
}

/* the proxy a view's block part is given as: of the frame of the proxy
   whose view is being made */
static proxy_t *viewing;

static PyObject *
view_wrap(le_compact_t *c)
{
    return le_proxy_block(place_of(viewing), c);
}

/* what 'p' stands for now, as a reader sees it, a new reference: the real
   object where it is real, else a view made for the reader, its compact
   parts proxies; where there is no view of it, it is made real. NULL with
   an exception. */
static PyObject *
proxy_view(proxy_t *p)
{
    PyObject *v;
    proxy_t *was = viewing;
    if (p->real != NULL || p->dead) {
        v = proxy_real(p);
        Py_XINCREF(v);
        return v;
    }
    if (p->block != NULL) {
        if (block_real(p->block))
            return le_proxy_real((PyObject *)p);
        if ((p->block->head & LE_COMPACT_TAG) || !place_running(p))
            return dead(p);
        viewing = p;
        v = le_compact_view(p->block, view_wrap);
        viewing = was;
    }
    else {
        const le_proxy_place_t *pl = place_of(p);
        v = pl != NULL
                ? le_proxy_place_value(pl, p->local, p->path, p->depth, false)
                : NULL;
        if (v == NULL && !PyErr_Occurred())
            return dead(p);
    }
    if (v == NULL && !PyErr_Occurred())
        return le_proxy_real((PyObject *)p);
    return v;
}

/* the object a proxy given as an argument stands for (borrowed), or o */
static PyObject *
unwrap(PyObject *o)
{
    return o != NULL && le_proxy_check(o) ? proxy_real(PROXY(o)) : o;
}

/*** Read-only operations: on the view ***/

/* whether the view 'v' is an instance of a class (compact instances are
   of heap types), whose special methods written in Python are called
   with the proxy as self */
static bool
is_instance(proxy_t *p, PyObject *v)
{
    return p->real == NULL && (Py_TYPE(v)->tp_flags & Py_TPFLAGS_HEAPTYPE);
}

/* the special method 'name' of v's type, borrowed, where it is written in
   Python; else NULL */
static PyObject *
python_special(PyObject *v, const char *name)
{
    PyObject *s = PyUnicode_InternFromString(name), *d;
    if (s == NULL) {
        PyErr_Clear();
        return NULL;
    }
    d = _PyType_Lookup(Py_TYPE(v), s);
    Py_DECREF(s);
    return d != NULL && PyFunction_Check(d) ? d : NULL;
}

static void *
proxy_id(proxy_t *p, PyObject *v)
{
    uintptr_t a;
    if (p->block != NULL && (a = le_compact_address(p->block)) != 0)
        return (void *)a;
    return v;
}

/* object.__repr__'s text for 'v', with the proxy's id */
static PyObject *
default_repr(proxy_t *p, PyObject *v)
{
    static PyObject *module_name, *qualname_name;
    PyTypeObject *tp = Py_TYPE(v);
    PyObject *mod, *name, *r;
    if (module_name == NULL &&
        ((module_name = PyUnicode_InternFromString("__module__")) == NULL ||
         (qualname_name = PyUnicode_InternFromString("__qualname__")) ==
             NULL)) {
        Py_CLEAR(module_name);
        return NULL;
    }
    mod = PyObject_GetAttr((PyObject *)tp, module_name);
    if (mod == NULL)
        PyErr_Clear();
    else if (!PyUnicode_Check(mod) ||
             PyUnicode_CompareWithASCIIString(mod, "builtins") == 0)
        Py_CLEAR(mod);
    if (mod == NULL)
        return PyUnicode_FromFormat("<%s object at %p>", tp->tp_name,
                                    proxy_id(p, v));
    name = PyObject_GetAttr((PyObject *)tp, qualname_name);
    r = name == NULL ? NULL
                     : PyUnicode_FromFormat("<%U.%U object at %p>", mod, name,
                                            proxy_id(p, v));
    Py_DECREF(mod);
    Py_XDECREF(name);
    return r;
}

static PyObject *
repr_of(proxy_t *p, PyObject *v)
{
    PyObject *d;
    if (p->real == NULL && PyFunction_Check(v))
        return PyUnicode_FromFormat("<function %U at %p>",
                                    ((PyFunctionObject *)v)->func_qualname,
                                    proxy_id(p, v));
    if (!is_instance(p, v))
        return PyObject_Repr(v);
    if ((d = python_special(v, "__repr__")) != NULL)
        return PyObject_CallFunctionObjArgs(d, (PyObject *)p, NULL);
    if (Py_TYPE(v)->tp_repr == PyBaseObject_Type.tp_repr)
        return default_repr(p, v);
    return PyObject_Repr(v);
}

static PyObject *
str_of(proxy_t *p, PyObject *v)
{
    PyObject *d;
    if (!is_instance(p, v))
        return p->real == NULL && PyFunction_Check(v) ? repr_of(p, v)
                                                      : PyObject_Str(v);
    if ((d = python_special(v, "__str__")) != NULL)
        return PyObject_CallFunctionObjArgs(d, (PyObject *)p, NULL);
    if (Py_TYPE(v)->tp_str == PyBaseObject_Type.tp_str)
        return repr_of(p, v);
    return PyObject_Str(v);
}

static PyObject *
proxy_repr(PyObject *self)
{
    PyObject *v = proxy_view(PROXY(self)), *r;
    if (v == NULL)
        return NULL;
    r = repr_of(PROXY(self), v);
    Py_DECREF(v);
    return r;
}

static PyObject *
proxy_str(PyObject *self)
{
    PyObject *v = proxy_view(PROXY(self)), *r;
    if (v == NULL)
        return NULL;
    r = str_of(PROXY(self), v);
    Py_DECREF(v);
    return r;
}

static PyObject *
proxy_format(PyObject *self, PyObject *spec)
{
    proxy_t *p = PROXY(self);
    PyObject *v = proxy_view(p), *d, *r, *real;
    if (v == NULL)
        return NULL;
    if (!is_instance(p, v))
        r = p->real == NULL && PyFunction_Check(v) && PyUnicode_Check(spec) &&
                    PyUnicode_GET_LENGTH(spec) == 0
                ? repr_of(p, v)
                : PyObject_Format(v, spec);
    else if ((d = python_special(v, "__format__")) != NULL)
        r = PyObject_CallFunctionObjArgs(d, self, spec, NULL);
    else if (Py_TYPE(v)->tp_str == PyBaseObject_Type.tp_str &&
             PyUnicode_Check(spec) && PyUnicode_GET_LENGTH(spec) == 0)
        r = str_of(p, v);
    else
        r = (real = proxy_real(p)) == NULL ? NULL
                                           : PyObject_Format(real, spec);
    Py_DECREF(v);
    return r;
}

static PyObject *
proxy_dir(PyObject *self, PyObject *unused)
{
    proxy_t *p = PROXY(self);
    PyObject *v = proxy_view(p), *d, *r;
    (void)unused;
    if (v == NULL)
        return NULL;
    if (is_instance(p, v) && (d = python_special(v, "__dir__")) != NULL)
        r = PyObject_CallFunctionObjArgs(d, self, NULL);
    else
        r = PyObject_Dir(v);
    Py_DECREF(v);
    return r;
}

/* the result of a __len__ written in Python, as len() checks it */
static Py_ssize_t
len_result(PyObject *r)
{
    Py_ssize_t n;
    if (r == NULL)
        return -1;
    n = PyNumber_AsSsize_t(r, PyExc_OverflowError);
    Py_DECREF(r);
    if (n < 0 && !PyErr_Occurred()) {
        PyErr_SetString(PyExc_ValueError, "__len__() should return >= 0");
        return -1;
    }
    return n;
}

static Py_ssize_t
proxy_length(PyObject *self)
{
    proxy_t *p = PROXY(self);
    PyObject *v = proxy_view(p), *d, *real;
    Py_ssize_t n;
    if (v == NULL)
        return -1;
    if (!is_instance(p, v))
        n = PyObject_Size(v);
    else if ((d = python_special(v, "__len__")) != NULL)
        n = len_result(PyObject_CallFunctionObjArgs(d, self, NULL));
    else
        n = (real = proxy_real(p)) == NULL ? -1 : PyObject_Size(real);
    Py_DECREF(v);
    return n;
}

static int
proxy_bool(PyObject *self)
{
    proxy_t *p = PROXY(self);
    PyObject *v = proxy_view(p), *d, *real;
    int r;
    if (v == NULL)
        return -1;
    if (!is_instance(p, v))
        r = PyObject_IsTrue(v);
    else if ((d = python_special(v, "__bool__")) != NULL) {
        PyObject *b = PyObject_CallFunctionObjArgs(d, self, NULL);
        if (b != NULL && !PyBool_Check(b)) {
            PyErr_Format(PyExc_TypeError,
                         "__bool__ should return bool, returned %.200s",
                         Py_TYPE(b)->tp_name);
            Py_CLEAR(b);
        }
        r = b == NULL ? -1 : b == Py_True;
        Py_XDECREF(b);
    }
    else if ((d = python_special(v, "__len__")) != NULL) {
        Py_ssize_t n = len_result(PyObject_CallFunctionObjArgs(d, self, NULL));
        r = n < 0 ? -1 : n > 0;
    }
    else if ((Py_TYPE(v)->tp_as_number != NULL &&
              Py_TYPE(v)->tp_as_number->nb_bool != NULL) ||
             (Py_TYPE(v)->tp_as_mapping != NULL &&
              Py_TYPE(v)->tp_as_mapping->mp_length != NULL) ||
             (Py_TYPE(v)->tp_as_sequence != NULL &&
              Py_TYPE(v)->tp_as_sequence->sq_length != NULL))
        r = (real = proxy_real(p)) == NULL ? -1 : PyObject_IsTrue(real);
    else
        r = 1;
    Py_DECREF(v);
    return r;
}

static PyObject *
proxy_getattr(PyObject *self, PyObject *name)
{
    proxy_t *p = PROXY(self);
    PyObject *v, *d, *dict, *r = NULL, *real;
    PyTypeObject *tp;
    if (p->real != NULL)
        return PyObject_GetAttr(p->real, name);
    if (!p->dead && p->block != NULL && !block_real(p->block) &&
        !(p->block->head & LE_COMPACT_TAG) && PyUnicode_Check(name) &&
        PyUnicode_CompareWithASCIIString(name, "__class__") == 0) {
        /* its class, which even a block with no view knows */
        if (!place_running(p))
            return dead(p);
        tp = ((le_layout_t *)LE_COMPACT_POINTER(p->block->head))->tp;
        Py_INCREF(tp);
        return (PyObject *)tp;
    }
    if ((v = proxy_view(p)) == NULL)
        return NULL;
    tp = Py_TYPE(v);
    if (p->real != NULL)
        ;
    else if (PyUnicode_Check(name) &&
             PyUnicode_CompareWithASCIIString(name, "__class__") == 0) {
        Py_INCREF(tp);
        r = (PyObject *)tp;
    }
    else if (is_instance(p, v) && tp->tp_getattro == PyObject_GenericGetAttr &&
             PyUnicode_Check(name) &&
             PyUnicode_CompareWithASCIIString(name, "__dict__") != 0) {
        /* an attribute the instance holds, or a plain class attribute;
           a descriptor's (a method, a property) runs code, so hands off */
        d = _PyType_Lookup(tp, name);
        if (d == NULL || Py_TYPE(d)->tp_descr_set == NULL) {
            dict = PyObject_GenericGetDict(v, NULL);
            if (dict == NULL)
                PyErr_Clear();
            else {
                r = PyDict_GetItemWithError(dict, name);
                Py_XINCREF(r);
                Py_DECREF(dict);
                if (r == NULL && PyErr_Occurred()) {
                    Py_DECREF(v);
                    return NULL;
                }
            }
            if (r == NULL && d != NULL && Py_TYPE(d)->tp_descr_get == NULL) {
                Py_INCREF(d);
                r = d;
            }
        }
    }
    Py_DECREF(v);
    if (r != NULL)
        return r;
    if ((real = proxy_real(p)) == NULL)
        return NULL;
    return PyObject_GetAttr(real, name);
}

static PyObject *
proxy_subscript(PyObject *self, PyObject *key)
{
    proxy_t *p = PROXY(self);
    PyObject *v, *r, *real;
    if (p->real != NULL)
        return PyObject_GetItem(p->real, key);
    if ((v = proxy_view(p)) == NULL)
        return NULL;
    if (PyTuple_CheckExact(v) || PyList_CheckExact(v) || PyDict_CheckExact(v))
        r = PyObject_GetItem(v, key);
    else
        r = (real = proxy_real(p)) == NULL ? NULL
                                           : PyObject_GetItem(real, key);
    Py_DECREF(v);
    return r;
}

/*** Everything else: on the real object ***/

#define REAL_OR(p, fail)            \
    PyObject *real = proxy_real(p); \
    if (real == NULL)               \
        return fail;

static int
proxy_setattr(PyObject *self, PyObject *name, PyObject *value)
{
    REAL_OR(PROXY(self), -1)
    if (value != NULL && (value = unwrap(value)) == NULL)
        return -1;
    return PyObject_SetAttr(real, name, value);
}

static int
proxy_ass_subscript(PyObject *self, PyObject *key, PyObject *value)
{
    REAL_OR(PROXY(self), -1)
    if ((key = unwrap(key)) == NULL)
        return -1;
    if (value == NULL)
        return PyObject_DelItem(real, key);
    if ((value = unwrap(value)) == NULL)
        return -1;
    return PyObject_SetItem(real, key, value);
}

static int
proxy_contains(PyObject *self, PyObject *value)
{
    REAL_OR(PROXY(self), -1)
    if ((value = unwrap(value)) == NULL)
        return -1;
    return PySequence_Contains(real, value);
}

static PyObject *
proxy_richcompare(PyObject *a, PyObject *b, int op)
{
    if ((a = unwrap(a)) == NULL || (b = unwrap(b)) == NULL)
        return NULL;
    return PyObject_RichCompare(a, b, op);
}

static Py_hash_t
proxy_hash(PyObject *self)
{
    REAL_OR(PROXY(self), -1)
    return PyObject_Hash(real);
}

static PyObject *
proxy_iter(PyObject *self)
{
    REAL_OR(PROXY(self), NULL)
    return PyObject_GetIter(real);
}

static PyObject *
proxy_iternext(PyObject *self)
{
    REAL_OR(PROXY(self), NULL)
    if (!PyIter_Check(real)) {
        PyErr_Format(PyExc_TypeError, "'%.200s' object is not an iterator",
                     Py_TYPE(real)->tp_name);
        return NULL;
    }
    return Py_TYPE(real)->tp_iternext(real);
}

static PyObject *
proxy_call(PyObject *self, PyObject *args, PyObject *kw)
{
    REAL_OR(PROXY(self), NULL)
    return PyObject_Call(real, args, kw);
}

#define UNARY(name, fn)                   \
    static PyObject *name(PyObject *self) \
    {                                     \
        REAL_OR(PROXY(self), NULL)        \
        return fn(real);                  \
    }
#define BINARY(name, fn)                                        \
    static PyObject *name(PyObject *a, PyObject *b)             \
    {                                                           \
        if ((a = unwrap(a)) == NULL || (b = unwrap(b)) == NULL) \
            return NULL;                                        \
        return fn(a, b);                                        \
    }
#define INPLACE(name, fn)                              \
    static PyObject *name(PyObject *self, PyObject *b) \
    {                                                  \
        REAL_OR(PROXY(self), NULL)                     \
        if ((b = unwrap(b)) == NULL)                   \
            return NULL;                               \
        return fn(real, b);                            \
    }

BINARY(proxy_add, PyNumber_Add)
BINARY(proxy_sub, PyNumber_Subtract)
BINARY(proxy_mul, PyNumber_Multiply)
BINARY(proxy_mod, PyNumber_Remainder)
BINARY(proxy_divmod, PyNumber_Divmod)
BINARY(proxy_lshift, PyNumber_Lshift)
BINARY(proxy_rshift, PyNumber_Rshift)
BINARY(proxy_and, PyNumber_And)
BINARY(proxy_xor, PyNumber_Xor)
BINARY(proxy_or, PyNumber_Or)
BINARY(proxy_floordiv, PyNumber_FloorDivide)
BINARY(proxy_truediv, PyNumber_TrueDivide)
BINARY(proxy_matmul, PyNumber_MatrixMultiply)
UNARY(proxy_neg, PyNumber_Negative)
UNARY(proxy_pos, PyNumber_Positive)
UNARY(proxy_abs, PyNumber_Absolute)
UNARY(proxy_invert, PyNumber_Invert)
UNARY(proxy_int, PyNumber_Long)
UNARY(proxy_float, PyNumber_Float)
UNARY(proxy_index, PyNumber_Index)
INPLACE(proxy_iadd, PyNumber_InPlaceAdd)
INPLACE(proxy_isub, PyNumber_InPlaceSubtract)
INPLACE(proxy_imul, PyNumber_InPlaceMultiply)
INPLACE(proxy_imod, PyNumber_InPlaceRemainder)
INPLACE(proxy_ilshift, PyNumber_InPlaceLshift)
INPLACE(proxy_irshift, PyNumber_InPlaceRshift)
INPLACE(proxy_iand, PyNumber_InPlaceAnd)
INPLACE(proxy_ixor, PyNumber_InPlaceXor)
INPLACE(proxy_ior, PyNumber_InPlaceOr)
INPLACE(proxy_ifloordiv, PyNumber_InPlaceFloorDivide)
INPLACE(proxy_itruediv, PyNumber_InPlaceTrueDivide)
INPLACE(proxy_imatmul, PyNumber_InPlaceMatrixMultiply)

static PyObject *
proxy_pow(PyObject *a, PyObject *b, PyObject *c)
{
    if ((a = unwrap(a)) == NULL || (b = unwrap(b)) == NULL ||
        (c = unwrap(c)) == NULL)
        return NULL;
    return PyNumber_Power(a, b, c);
}

static PyObject *
proxy_ipow(PyObject *self, PyObject *b, PyObject *c)
{
    REAL_OR(PROXY(self), NULL)
    if ((b = unwrap(b)) == NULL || (c = unwrap(c)) == NULL)
        return NULL;
    return PyNumber_InPlacePower(real, b, c);
}

static int
proxy_traverse(PyObject *self, visitproc visit, void *arg)
{
    Py_VISIT(PROXY(self)->gen);
    Py_VISIT(PROXY(self)->real);
    return 0;
}

static int
proxy_clear(PyObject *self)
{
    Py_CLEAR(PROXY(self)->gen);
    Py_CLEAR(PROXY(self)->real);
    return 0;
}

static void
proxy_dealloc(PyObject *self)
{
    proxy_t *p = PROXY(self);
    PyObject_GC_UnTrack(self);
    if (p->prev != NULL)
        p->prev->next = p->next;
    else
        proxies = p->next;
    if (p->next != NULL)
        p->next->prev = p->prev;
    block_let_go(p);
    place_let_go(p);
    proxy_clear(self);
    Py_DECREF(p->place.co);
    PyObject_GC_Del(self);
}

/* what 'p' holds once its block is made real, or its frame has ended */
static void
settle(proxy_t *p)
{
    if (p->real != NULL || p->dead ||
        (p->block == NULL && p->gen == NULL && p->gen_block == NULL))
        return; /* holds nothing that waits */
    if (p->gen_block != NULL && block_real(p->gen_block)) {
        /* the generator made real: the collector sees it held */
        p->gen = (PyObject *)LE_COMPACT_POINTER(p->gen_block->head);
        Py_INCREF(p->gen);
        le_compact_drop(p->gen_block);
        p->gen_block = NULL;
    }
    if (p->block != NULL && block_real(p->block)) {
        p->real = (PyObject *)LE_COMPACT_POINTER(p->block->head);
        Py_INCREF(p->real);
        block_let_go(p);
        place_let_go(p);
    }
    else if ((p->block != NULL && (p->block->head & LE_COMPACT_TAG)) ||
             !place_running(p)) {
        p->dead = 1;
        block_let_go(p);
        place_let_go(p);
    }
}

DEFINEFN void
le_proxy_sweep(void)
{
    PyObject **held, *t, *v, *tb;
    proxy_t *p;
    Py_ssize_t n = 0, i;
    if (proxies == NULL)
        return;
    for (p = proxies; p != NULL; p = p->next) n++;
    if ((held = PyMem_Malloc(n * sizeof(PyObject *))) == NULL)
        return;
    for (p = proxies, i = 0; p != NULL; p = p->next, i++) {
        Py_INCREF(p);
        held[i] = (PyObject *)p;
    }
    PyErr_Fetch(&t, &v, &tb);
    for (i = 0; i < n; i++) settle(PROXY(held[i]));
    for (i = 0; i < n; i++) Py_DECREF(held[i]);
    PyMem_Free(held);
    PyErr_Restore(t, v, tb);
}

static PyNumberMethods proxy_as_number = {
    .nb_add = proxy_add,
    .nb_subtract = proxy_sub,
    .nb_multiply = proxy_mul,
    .nb_remainder = proxy_mod,
    .nb_divmod = proxy_divmod,
    .nb_power = proxy_pow,
    .nb_negative = proxy_neg,
    .nb_positive = proxy_pos,
    .nb_absolute = proxy_abs,
    .nb_bool = proxy_bool,
    .nb_invert = proxy_invert,
    .nb_lshift = proxy_lshift,
    .nb_rshift = proxy_rshift,
    .nb_and = proxy_and,
    .nb_xor = proxy_xor,
    .nb_or = proxy_or,
    .nb_int = proxy_int,
    .nb_float = proxy_float,
    .nb_inplace_add = proxy_iadd,
    .nb_inplace_subtract = proxy_isub,
    .nb_inplace_multiply = proxy_imul,
    .nb_inplace_remainder = proxy_imod,
    .nb_inplace_power = proxy_ipow,
    .nb_inplace_lshift = proxy_ilshift,
    .nb_inplace_rshift = proxy_irshift,
    .nb_inplace_and = proxy_iand,
    .nb_inplace_xor = proxy_ixor,
    .nb_inplace_or = proxy_ior,
    .nb_floor_divide = proxy_floordiv,
    .nb_true_divide = proxy_truediv,
    .nb_inplace_floor_divide = proxy_ifloordiv,
    .nb_inplace_true_divide = proxy_itruediv,
    .nb_index = proxy_index,
    .nb_matrix_multiply = proxy_matmul,
    .nb_inplace_matrix_multiply = proxy_imatmul,
};

static PySequenceMethods proxy_as_sequence = {
    .sq_contains = proxy_contains,
};

static PyMappingMethods proxy_as_mapping = {
    .mp_length = proxy_length,
    .mp_subscript = proxy_subscript,
    .mp_ass_subscript = proxy_ass_subscript,
};

static PyMethodDef proxy_methods[] = {
    {"__format__", proxy_format, METH_O, NULL},
    {"__dir__", proxy_dir, METH_NOARGS, NULL},
    {NULL, NULL, 0, NULL},
};

static PyTypeObject ProxyLocal_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit.ProxyLocal",
    .tp_basicsize = sizeof(proxy_t),
    .tp_dealloc = proxy_dealloc,
    .tp_repr = proxy_repr,
    .tp_as_number = &proxy_as_number,
    .tp_as_sequence = &proxy_as_sequence,
    .tp_as_mapping = &proxy_as_mapping,
    .tp_hash = proxy_hash,
    .tp_str = proxy_str,
    .tp_getattro = proxy_getattr,
    .tp_setattro = proxy_setattr,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = proxy_traverse,
    .tp_clear = proxy_clear,
    .tp_richcompare = proxy_richcompare,
    .tp_iter = proxy_iter,
    .tp_iternext = proxy_iternext,
    .tp_methods = proxy_methods,
};

DEFINEFN void
le_proxy_init(void)
{
    ProxyLocalCallable_Type = ProxyLocal_Type;
    ProxyLocalCallable_Type.tp_call = proxy_call;
    if (PyType_Ready(&ProxyLocal_Type) < 0 ||
        PyType_Ready(&ProxyLocalCallable_Type) < 0)
        OUT_OF_MEMORY();
}
