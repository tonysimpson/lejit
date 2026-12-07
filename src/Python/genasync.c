/* Async generators' hooks, "already running", and LeJIT's own asend and
   athrow awaitables (generators.h).

   What __anext__(), asend(), athrow() and aclose() of a real async
   generator of ours give: CPython's async_gen_asend and async_gen_athrow
   (genobject.c) transcribed, one implementation with a mode, on two type
   objects of CPython's names, stepping the generator by our switch where
   CPython calls gen_send and _gen_throw. No value is wrapped: after a step
   that yields, the yield's record says whether the body yielded the
   value itself or an await in it paused (le_agen_running). A real one's
   ag_running_async is what says it is running, as CPython's is, written
   here where CPython's awaitables write it and nowhere else. */
#include "../generators.h"
#include "pycinternal.h"
#include "pyruntime.h"
#include <structmember.h>

/* exported by CPython, declared in its internal headers where it has them */
PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyObject *);

DEFINEFN bool
le_agen_running(le_gen_words_t *w)
{
    code_t *call = w->call;
    int state;
    if (LE_GEN_IS_RUNNING(call))
        return true;
    state = le_gen_state(call);
    return (state == LE_GEN_SUSPENDED || state == LE_GEN_HANDED_OFF) &&
           le_gen_awaits(w);
}

DEFINEFN int
le_agen_first_step(PyObject *agen)
{
    PyAsyncGenObject *o = (PyAsyncGenObject *)agen;
    PyThreadState *ts;
    PyObject *finalizer, *firstiter, *res;
    if (o->ag_hooks_inited)
        return 0;
    o->ag_hooks_inited = 1;
    ts = PyThreadState_GET();
    finalizer = ts->async_gen_finalizer;
    if (finalizer != NULL) {
        Py_INCREF(finalizer);
#if LE_HAS_AGEN_ORIGIN_OR_FINALIZER
        o->ag_origin_or_finalizer = finalizer;
#else
        o->ag_finalizer = finalizer;
#endif
    }
    firstiter = ts->async_gen_firstiter;
    if (firstiter != NULL) {
        Py_INCREF(firstiter);
        res = PyObject_CallFunctionObjArgs(firstiter, agen, NULL);
        Py_DECREF(firstiter);
        if (res == NULL)
            return -1;
        Py_DECREF(res);
    }
    return 0;
}

/*** stepping the generator ***/

/* its words, or NULL once it is CPython's own finished generator (where
   a finished one's frame is dropped) */
static le_gen_words_t *
words_of(PyObject *gen)
{
    return le_gen_is_ours(gen) ? le_gen_real_words(gen) : NULL;
}

static bool
gen_finished(PyObject *gen)
{
    le_gen_words_t *w = words_of(gen);
    return w == NULL || LE_GEN_IS_FINISHED(w->call);
}

#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
static bool
gen_running(PyObject *gen)
{
    return ((PyAsyncGenObject *)gen)->ag_running_async;
}

static void
not_running(PyObject *gen)
{
    ((PyAsyncGenObject *)gen)->ag_running_async = 0;
}

static void
set_running(PyObject *gen)
{
    ((PyAsyncGenObject *)gen)->ag_running_async = 1;
}
#else
#define not_running(gen) ((void)0)
#endif

/* CPython's gen_send: a send of 'arg' */
static le_send_t
gen_send(PyObject *gen, PyObject *arg, PyObject **out)
{
    le_gen_words_t *w = words_of(gen);
    le_send_t r;
    if (arg == NULL)
        arg = Py_None;
    if (w == NULL) {
        /* finished, as gen_send_ex2 answers a send */
        Py_INCREF(Py_None);
        *out = Py_None;
        return LE_SEND_RETURN;
    }
    le_gen_publish_running(gen);
    r = le_gen_send_c(w, arg, out);
    le_gen_publish(gen);
    return r;
}

/* As gen_send and gen_throw give their result: what an async generator
   that returns raises. 'r' LE_SEND_NEXT: '*out' returned. */
static PyObject *
result_of(le_send_t r, PyObject *out)
{
    if (r == LE_SEND_NEXT)
        return out;
    if (r == LE_SEND_RETURN) {
        Py_DECREF(out);
        PyErr_SetNone(PyExc_StopAsyncIteration);
    }
    return NULL;
}

/* whether a step that gave LE_SEND_NEXT stopped at a yield of the body's
   own, not at an await in it */
static bool
value_yielded(PyObject *gen)
{
    le_gen_words_t *w = words_of(gen);
    return w == NULL || !le_agen_running(w);
}

/* CPython's async_gen_unwrap_value of the step's result */
static PyObject *
unwrap(PyObject *gen, le_send_t r, PyObject *out)
{
    if (r == LE_SEND_NEXT) {
        if (!value_yielded(gen))
            return out;
        _PyGen_SetStopIterationValue(out);
        Py_DECREF(out);
        not_running(gen);
        return NULL;
    }
    not_running(gen);
    result_of(r, out);
    if (!PyErr_Occurred())
        PyErr_SetNone(PyExc_StopAsyncIteration);
    if (PyErr_ExceptionMatches(PyExc_StopAsyncIteration) ||
        PyErr_ExceptionMatches(PyExc_GeneratorExit))
        ((PyAsyncGenObject *)gen)->ag_closed = 1;
    return NULL;
}

/*** the awaitables ***/

enum { AW_ASEND, AW_ATHROW, AW_ACLOSE };
enum { AW_INIT, AW_ITER, AW_CLOSED };

typedef struct {
    PyObject_HEAD PyObject *gen;
    PyObject *sendval; /* asend's */
    /* athrow's arguments: as given, or unpacked where CPython unpacks them
       as it makes the awaitable (LE_HAS_ATHROW_ARGS_AT_CREATION) */
    PyObject *args;
    PyObject *typ, *val, *tb;
    int mode;
    int state;
} le_agen_await_t;

#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
static const char *const running_msg[] = {
    "anext(): asynchronous generator is already running",
    "athrow(): asynchronous generator is already running",
    "aclose(): asynchronous generator is already running"};
#endif
static const char ignored_msg[] = "async generator ignored GeneratorExit";

static PyObject *
aw_new(PyTypeObject *tp, PyObject *gen, int mode, PyObject *arg)
{
    le_agen_await_t *o;
    PyObject *typ = NULL, *val = NULL, *tb = NULL;
#if LE_HAS_ATHROW_ARGS_AT_CREATION
    if (mode == AW_ATHROW &&
        !PyArg_UnpackTuple(arg, "athrow", 1, 3, &typ, &val, &tb))
        return NULL;
#endif
    o = PyObject_GC_New(le_agen_await_t, tp);
    if (o == NULL)
        return NULL;
    Py_INCREF(gen);
    o->gen = gen;
    o->sendval = NULL;
    o->args = NULL;
    if (mode == AW_ASEND) {
        Py_XINCREF(arg);
        o->sendval = arg;
    }
    else if (!LE_HAS_ATHROW_ARGS_AT_CREATION) {
        Py_XINCREF(arg);
        o->args = arg;
    }
    Py_XINCREF(typ);
    Py_XINCREF(val);
    Py_XINCREF(tb);
    o->typ = typ;
    o->val = val;
    o->tb = tb;
    o->mode = mode;
    o->state = AW_INIT;
    PyObject_GC_Track(o);
    return (PyObject *)o;
}

static int
aw_traverse(PyObject *self, visitproc visit, void *arg)
{
    le_agen_await_t *o = (le_agen_await_t *)self;
    Py_VISIT(o->gen);
    Py_VISIT(o->sendval);
    Py_VISIT(o->args);
    Py_VISIT(o->typ);
    Py_VISIT(o->val);
    Py_VISIT(o->tb);
    return 0;
}

static void
aw_dealloc(PyObject *self)
{
    le_agen_await_t *o = (le_agen_await_t *)self;
#if LE_HAS_AGEN_AWAITABLE_UNAWAITED
    if (PyObject_CallFinalizerFromDealloc(self))
        return;
#endif
    PyObject_GC_UnTrack(self);
    Py_CLEAR(o->gen);
    Py_CLEAR(o->sendval);
    Py_CLEAR(o->args);
    Py_CLEAR(o->typ);
    Py_CLEAR(o->val);
    Py_CLEAR(o->tb);
    PyObject_GC_Del(self);
}

#if LE_HAS_AGEN_AWAITABLE_UNAWAITED
/* _PyErr_WarnFormat, which CPython doesn't export: a RuntimeWarning
   'msg' from the running frame, with 'source' */
static int
warn_with_source(PyObject *source, PyObject *msg)
{
    PyObject *mod, *res = NULL;
    if (msg == NULL)
        return -1;
    mod = PyImport_ImportModule("_warnings");
    if (mod != NULL) {
        res = PyObject_CallMethod(mod, "warn", "OOiO", msg,
                                  PyExc_RuntimeWarning, 1, source);
        Py_DECREF(mod);
    }
    Py_DECREF(msg);
    if (res == NULL)
        return -1;
    Py_DECREF(res);
    return 0;
}

/* _PyErr_WarnUnawaitedAgenMethod, which CPython doesn't export */
static void
aw_finalize(PyObject *self)
{
    static const char *const method[] = {"asend", "athrow", "aclose"};
    le_agen_await_t *o = (le_agen_await_t *)self;
    PyObject *t, *v, *tb, *name;
    if (o->state != AW_INIT)
        return;
    PyErr_Fetch(&t, &v, &tb);
    name = PyUnicode_FromString(method[o->mode]);
    if (name == NULL ||
        warn_with_source(
            o->gen, PyUnicode_FromFormat(
                        "coroutine method %R of %R was never awaited", name,
                        ((PyAsyncGenObject *)o->gen)->ag_qualname)) < 0) {
#if LE_HAS_GEN_CLOSE_ERROR_MESSAGE
        PyErr_FormatUnraisable(
            "Exception ignored while finalizing async generator %R", o->gen);
#else
        PyErr_WriteUnraisable(o->gen);
#endif
    }
    Py_XDECREF(name);
    PyErr_Restore(t, v, tb);
}
#endif

/* async_gen_asend_send */
static PyObject *
asend_send(le_agen_await_t *o, PyObject *arg)
{
    PyObject *out;
    le_send_t r;
    if (o->state == AW_CLOSED) {
        PyErr_SetString(PyExc_RuntimeError,
                        "cannot reuse already awaited __anext__()/asend()");
        return NULL;
    }
    if (o->state == AW_INIT) {
#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
        if (gen_running(o->gen)) {
            if (LE_HAS_AGEN_THROW_CHECKS_RUNNING)
                o->state = AW_CLOSED;
            PyErr_SetString(PyExc_RuntimeError, running_msg[AW_ASEND]);
            return NULL;
        }
#endif
        if (arg == NULL || arg == Py_None)
            arg = o->sendval;
        o->state = AW_ITER;
#if LE_HAS_AGEN_AWAITABLE_CLAIMS_RUNNING
        set_running(o->gen);
#endif
    }
#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC && !LE_HAS_AGEN_AWAITABLE_CLAIMS_RUNNING
    set_running(o->gen);
#endif
    r = gen_send(o->gen, arg, &out);
    out = unwrap(o->gen, r, out);
    if (out == NULL)
        o->state = AW_CLOSED;
    return out;
}

/* async_gen_athrow_send */
static PyObject *
athrow_send(le_agen_await_t *o, PyObject *arg)
{
    PyObject *gen = o->gen, *out;
    le_send_t r;
    if (o->state == AW_CLOSED) {
        PyErr_SetString(PyExc_RuntimeError,
                        "cannot reuse already awaited aclose()/athrow()");
        return NULL;
    }
    if (gen_finished(gen)) {
        o->state = AW_CLOSED;
        PyErr_SetNone(PyExc_StopIteration);
        return NULL;
    }
    if (o->state == AW_INIT) {
#if LE_HAS_AGEN_AWAITABLE_CLAIMS_RUNNING
        if (arg != Py_None) {
            PyErr_SetString(PyExc_RuntimeError,
                            "can't send non-None value to a just-started "
                            "coroutine");
            return NULL;
        }
#endif
#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
        if (gen_running(gen)) {
            o->state = AW_CLOSED;
            PyErr_SetString(PyExc_RuntimeError, running_msg[o->mode]);
            return NULL;
        }
        if (((PyAsyncGenObject *)gen)->ag_closed) {
            o->state = AW_CLOSED;
            PyErr_SetNone(PyExc_StopAsyncIteration);
            return NULL;
        }
#else
        if (((PyAsyncGenObject *)gen)->ag_closed) {
            PyErr_SetNone(PyExc_StopIteration);
            return NULL;
        }
#endif
#if !LE_HAS_AGEN_AWAITABLE_CLAIMS_RUNNING
        if (arg != Py_None) {
            PyErr_SetString(PyExc_RuntimeError,
                            "can't send non-None value to a just-started "
                            "coroutine");
            return NULL;
        }
#endif
        o->state = AW_ITER;
#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
        set_running(gen);
#endif
        if (o->mode == AW_ACLOSE) {
            ((PyAsyncGenObject *)gen)->ag_closed = 1;
            r = le_gen_throw(gen, words_of(gen), 0, PyExc_GeneratorExit, NULL,
                             NULL, &out);
            if (r == LE_SEND_NEXT && value_yielded(gen)) {
                Py_DECREF(out);
                goto yield_close;
            }
            out = result_of(r, out);
        }
        else {
            PyObject *typ = o->typ, *val = o->val, *tb = o->tb;
#if !LE_HAS_ATHROW_ARGS_AT_CREATION
            if (!PyArg_UnpackTuple(o->args, "athrow", 1, 3, &typ, &val, &tb))
                return NULL;
#endif
            r = le_gen_throw(gen, words_of(gen), 0, typ, val, tb, &out);
            out = unwrap(gen, r, out);
        }
        if (out == NULL)
            goto check_error;
        return out;
    }
    r = gen_send(gen, arg, &out);
    if (o->mode == AW_ATHROW) {
        out = unwrap(gen, r, out);
        if (LE_HAS_AGEN_AWAITABLE_CLAIMS_RUNNING && out == NULL)
            o->state = AW_CLOSED;
        return out;
    }
    if (r == LE_SEND_NEXT) {
        if (!value_yielded(gen))
            return out;
        Py_DECREF(out);
        goto yield_close;
    }
    result_of(r, out);
    goto check_error;

yield_close:
    not_running(gen);
    o->state = AW_CLOSED;
    PyErr_SetString(PyExc_RuntimeError, ignored_msg);
    return NULL;

check_error:
    if (LE_HAS_ASYNC_GEN_RUNNING_ASYNC) {
        not_running(gen);
        o->state = AW_CLOSED;
    }
    if (PyErr_ExceptionMatches(PyExc_StopAsyncIteration) ||
        PyErr_ExceptionMatches(PyExc_GeneratorExit)) {
        o->state = AW_CLOSED;
        if (o->mode == AW_ACLOSE) {
            /* aclose()'s await is done: StopIteration, not what ended it */
            PyErr_Clear();
            PyErr_SetNone(PyExc_StopIteration);
        }
    }
    return NULL;
}

static PyObject *
aw_send(PyObject *self, PyObject *arg)
{
    le_agen_await_t *o = (le_agen_await_t *)self;
    return o->mode == AW_ASEND ? asend_send(o, arg) : athrow_send(o, arg);
}

static PyObject *
aw_iternext(PyObject *self)
{
    le_agen_await_t *o = (le_agen_await_t *)self;
    return o->mode == AW_ASEND ? asend_send(o, NULL) : athrow_send(o, Py_None);
}

/* async_gen_asend_throw and async_gen_athrow_throw */
static PyObject *
aw_throw(PyObject *self, PyObject *const *args, Py_ssize_t nargs)
{
    le_agen_await_t *o = (le_agen_await_t *)self;
    PyObject *gen = o->gen, *out;
    le_send_t r;
    if (o->state == AW_CLOSED) {
        PyErr_SetString(
            PyExc_RuntimeError,
            o->mode == AW_ASEND
                ? "cannot reuse already awaited __anext__()/asend()"
                : "cannot reuse already awaited aclose()/athrow()");
        return NULL;
    }
#if LE_HAS_AGEN_THROW_CHECKS_RUNNING
    if (o->state == AW_INIT) {
        if (gen_running(gen)) {
            o->state = AW_CLOSED;
            PyErr_SetString(PyExc_RuntimeError, running_msg[o->mode]);
            return NULL;
        }
        o->state = AW_ITER;
        set_running(gen);
    }
#endif
    r = le_gen_throw_args(gen, words_of(gen), args, nargs, &out);
    if (o->mode != AW_ACLOSE) {
        out = unwrap(gen, r, out);
        if (out == NULL &&
            (o->mode == AW_ASEND || LE_HAS_AGEN_THROW_CHECKS_RUNNING))
            o->state = AW_CLOSED;
        return out;
    }
    if (r == LE_SEND_NEXT && value_yielded(gen)) {
        not_running(gen);
        o->state = AW_CLOSED;
        Py_DECREF(out);
        PyErr_SetString(PyExc_RuntimeError, ignored_msg);
        return NULL;
    }
    out = result_of(r, out);
    if (out == NULL && LE_HAS_AGEN_THROW_CHECKS_RUNNING) {
        not_running(gen);
        o->state = AW_CLOSED;
    }
    if (PyErr_ExceptionMatches(PyExc_StopAsyncIteration) ||
        PyErr_ExceptionMatches(PyExc_GeneratorExit)) {
        PyErr_Clear();
        PyErr_SetNone(PyExc_StopIteration);
    }
    return out;
}

/* async_gen_asend_close and async_gen_athrow_close */
static PyObject *
aw_close(PyObject *self, PyObject *unused)
{
    le_agen_await_t *o = (le_agen_await_t *)self;
    (void)unused;
#if LE_HAS_AGEN_AWAITABLE_CLOSE_THROWS
    PyObject *r;
    if (o->state == AW_CLOSED)
        Py_RETURN_NONE;
    r = aw_throw(self, &PyExc_GeneratorExit, 1);
    if (r == NULL) {
        if (PyErr_ExceptionMatches(PyExc_StopIteration) ||
            PyErr_ExceptionMatches(PyExc_StopAsyncIteration) ||
            PyErr_ExceptionMatches(PyExc_GeneratorExit)) {
            PyErr_Clear();
            Py_RETURN_NONE;
        }
        return NULL;
    }
    Py_DECREF(r);
    PyErr_SetString(PyExc_RuntimeError, "coroutine ignored GeneratorExit");
    return NULL;
#else
    o->state = AW_CLOSED;
    Py_RETURN_NONE;
#endif
}

static PyMethodDef aw_methods[] = {
    {"send", (PyCFunction)aw_send, METH_O, NULL},
    {"throw", (PyCFunction)(void (*)(void))aw_throw, METH_FASTCALL, NULL},
    {"close", (PyCFunction)aw_close, METH_NOARGS, NULL},
    {NULL, NULL}};

#if LE_HAS_AGEN_AWAITABLE_GEN_MEMBER
static PyMemberDef aw_members[] = {
    {"aga_gen", Py_T_OBJECT_EX, offsetof(le_agen_await_t, gen), Py_READONLY},
    {NULL}};
#else
#define aw_members NULL
#endif

static PyAsyncMethods aw_as_async = {
    PyObject_SelfIter, /* am_await */
};

#if LE_HAS_AGEN_AWAITABLE_UNAWAITED
#define AW_FINALIZE aw_finalize
#else
#define AW_FINALIZE NULL
#endif

#define AW_TYPE(name)                                          \
    {                                                          \
        PyVarObject_HEAD_INIT(&PyType_Type, 0).tp_name = name, \
        .tp_basicsize = sizeof(le_agen_await_t),               \
        .tp_dealloc = aw_dealloc,                              \
        .tp_as_async = &aw_as_async,                           \
        .tp_getattro = PyObject_GenericGetAttr,                \
        .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,   \
        .tp_traverse = aw_traverse,                            \
        .tp_iter = PyObject_SelfIter,                          \
        .tp_iternext = aw_iternext,                            \
        .tp_methods = aw_methods,                              \
        .tp_members = aw_members,                              \
        .tp_finalize = AW_FINALIZE,                            \
    }
DEFINEVAR PyTypeObject le_asend_type = AW_TYPE("async_generator_asend");
DEFINEVAR PyTypeObject le_athrow_type = AW_TYPE("async_generator_athrow");

DEFINEFN int
le_agen_types_init(void)
{
    if (PyType_Ready(&le_asend_type) < 0 || PyType_Ready(&le_athrow_type) < 0)
        return -1;
    return 0;
}

/*** the async generator's methods ***/

DEFINEFN PyObject *
le_agen_anext(PyObject *agen)
{
    if (le_agen_first_step(agen) < 0)
        return NULL;
    return aw_new(&le_asend_type, agen, AW_ASEND, NULL);
}

DEFINEFN PyObject *
le_agen_anext_made(PyObject *agen, long iter)
{
    PyObject *o = aw_new(&le_asend_type, agen, AW_ASEND, NULL);
    /* its hooks are seen to as it was made (psyco_get_anext) */
    ((PyAsyncGenObject *)agen)->ag_hooks_inited = 1;
    if (o != NULL && iter)
        ((le_agen_await_t *)o)->state = AW_ITER;
    return o;
}

DEFINEFN PyObject *
le_agen_asend(PyObject *agen, PyObject *v)
{
    if (le_agen_first_step(agen) < 0)
        return NULL;
    return aw_new(&le_asend_type, agen, AW_ASEND, v);
}

DEFINEFN PyObject *
le_agen_aclose(PyObject *agen)
{
    if (le_agen_first_step(agen) < 0)
        return NULL;
    return aw_new(&le_athrow_type, agen, AW_ACLOSE, NULL);
}

DEFINEFN PyObject *
le_agen_athrow(PyObject *agen, PyObject *args)
{
#if LE_HAS_ATHROW_ARGS_DEPRECATED
    if (PyTuple_GET_SIZE(args) > 1 &&
        PyErr_WarnEx(PyExc_DeprecationWarning,
                     "the (type, exc, tb) signature of athrow() is "
                     "deprecated, use the single-arg signature instead.",
                     1) < 0)
        return NULL;
#endif
    if (le_agen_first_step(agen) < 0)
        return NULL;
    return aw_new(&le_athrow_type, agen, AW_ATHROW, args);
}
