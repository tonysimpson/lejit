/* Generators closed, thrown into, finalised and dropped (generators.h).

   Each works on a generator's two words: those of a compact block (the
   real object NULL) or of a real one of ours, 'g', whose CPython view is
   written before and after each step it makes (le_gen_publish). The state
   is read from the call address first, as CPython reads its frame state;
   only a paused generator is resumed, in the error context, with
   GeneratorExit for close(). */
#include "../generators.h"
#include "genreal.h"
#include "pycinternal.h"
#include "pyruntime.h"
#include "../bytecode.h"

static const char *const running_msg[LE_GEN_KINDS] = {
    "generator already executing", "coroutine already executing",
    "async generator already executing"};
static const char *const ignored_msg[LE_GEN_KINDS] = {
    "generator ignored GeneratorExit", "coroutine ignored GeneratorExit",
    "async generator ignored GeneratorExit"};

static le_gen_kind_t
real_kind(PyObject *g)
{
    if (PyCoro_CheckExact(g))
        return LE_GEN_COROUTINE;
    if (PyAsyncGen_CheckExact(g))
        return LE_GEN_ASYNC;
    return LE_GEN_GENERATOR;
}

/* the kind of the generator of words 'w', started and not finished */
static le_gen_kind_t
kind_of(PyObject *g, le_gen_words_t *w)
{
    if (g != NULL)
        return real_kind(g);
    return le_gen_kind_of(le_gen_record(w)->frame[0].f_code);
}

/* the block whose words 'w' are */
static le_compact_t *
block_of(le_gen_words_t *w)
{
    return (le_compact_t *)((char *)w - offsetof(le_compact_t, slots));
}

/* One step of the generator of words 'w': a send of 'sent', or with NULL
   a throw of the exception set, in LE_GEN_THROW_IN where 'throw_in'. */
static le_send_t
step(PyObject *g, le_gen_words_t *w, PyObject *sent, bool throw_in,
     PyObject **out)
{
    le_send_t r;
    /* a finished one's stub only answers: its view stays as it is, which
       may be cleared by CPython already */
    if (le_gen_state(w->call) == LE_GEN_FINISHED)
        g = NULL;
    if (g != NULL)
        le_gen_publish_running(g);
    if (sent != NULL)
        r = le_gen_send_c(w, sent, out);
    else
        r = throw_in ? le_gen_throw_in_c(w, out) : le_gen_throw_c(w, out);
    if (g != NULL)
        le_gen_publish(g);
    return r;
}

/* The references a paused body holds, collected by le_gen_refs (which
   runs no Python) and let go only once the generator reads finished, so
   that any __del__ they run sees it so. */
typedef struct {
    PyObject **items;
    Py_ssize_t n, cap;
    PyObject *inline_items[16];
} refs_t;
static refs_t *refs_collecting;

static void
refs_give(PyObject *o)
{
    refs_t *r = refs_collecting;
    if (r->n == r->cap) {
        Py_ssize_t cap = r->cap * 2;
        PyObject **items =
            r->items == r->inline_items
                ? PyMem_Malloc(cap * sizeof(PyObject *))
                : PyMem_Realloc(r->items, cap * sizeof(PyObject *));
        if (items == NULL)
            return; /* out of memory: the rest are kept for good */
        if (r->items == r->inline_items)
            memcpy(items, r->inline_items, r->n * sizeof(PyObject *));
        r->items = items;
        r->cap = cap;
    }
    r->items[r->n++] = o;
}

/* A paused generator ended without running, as CPython clears a frame:
   its frame object, if one was made, given the final locals (none where
   'cleared', as close() at a plain yield releases them where it releases
   only the locals), then what it held let go. */
static void
paused_end(PyObject *g, le_gen_words_t *w, le_gen_kind_t kind, bool publish,
           bool cleared)
{
    refs_t refs, *outer = refs_collecting;
    char *stack = w->stack;
    Py_ssize_t k;
    refs.items = refs.inline_items;
    refs.n = 0;
    refs.cap = Py_ARRAY_LENGTH(refs.inline_items);
    le_gen_frames_end(w, cleared);
    refs_collecting = &refs;
    le_gen_refs(w, refs_give);
    refs_collecting = outer;
    w->call = LE_GEN_FINISHED_STUB(kind);
    w->stack = le_gen_no_stack;
    le_gen_stack_free(stack);
    if (g != NULL && publish)
        le_gen_publish(g);
    /* in the order CPython's frame clear lets go of them */
    for (k = 0; k < refs.n; k++) {
        uintptr_t word =
            (uintptr_t)refs
                .items[LE_HAS_FRAME_CLEARED_LAST_FIRST ? refs.n - 1 - k : k];
        if (word & LE_COMPACT_TAG)
            Le_DECREF(word); /* a block the frame held */
        else
            Py_DECREF((PyObject *)word);
    }
    if (refs.items != refs.inline_items)
        PyMem_Free(refs.items);
}

/* An unstarted generator ended, as CPython's close() ends one: what it
   was called with let go. A real one's are in CPython's view, which
   publish clears as CPython's close does. */
static void
unstarted_end(PyObject *g, le_gen_words_t *w, le_gen_kind_t kind, bool publish)
{
    le_gen_unstarted_frame_drop(w);
    w->call = LE_GEN_FINISHED_STUB(kind);
    if (g != NULL) {
        if (publish)
            le_gen_publish(g);
    }
    else {
        /* the function and the call's arguments, after the words */
        le_compact_t *c = block_of(w);
        Py_ssize_t k, n = ((le_layout_t *)LE_COMPACT_POINTER(c->head))->nslots;
        for (k = 2; k < n; k++) {
            uintptr_t word = c->slots[k];
            c->slots[k] = 0;
            if (word & LE_COMPACT_TAG)
                Le_DECREF(word); /* a block passed as an argument */
            else
                Py_XDECREF((PyObject *)word);
        }
    }
}

/* the kind of an unstarted block's generator, by its function's code */
static le_gen_kind_t
unstarted_kind(le_gen_words_t *w)
{
    PyFunctionObject *f = (PyFunctionObject *)block_of(w)->slots[2];
    return le_gen_kind_of((PyCodeObject *)f->func_code);
}

#if LE_HAS_GEN_CLOSE_UNRUN
/* CPython closes a generator paused at a yield in no try block of its
   body's own (the one around the body is PEP 479's) without running it,
   where it does even so, unless a tool would see the unwinding
   (gen_close) */
static bool
closes_unrun(le_gen_words_t *w)
{
    PyCodeObject *co;
    int lasti = le_gen_paused_lasti(w, &co);
    le_instr_t in;
    if (lasti < 0 ||
        (LE_HAS_GEN_CLOSE_UNRUN_SEES_TOOLS &&
         (le_monitoring_on(PyThreadState_GET()) || le_code_monitored(co))))
        return false;
    in = le_instr(le_code(co), lasti + LE_UNIT);
    return in.op == RESUME && (in.arg & RESUME_OPARG_DEPTH1_MASK) != 0;
}
#endif

DEFINEFN void
le_gen_end_unrun(PyObject *g, le_gen_words_t *w)
{
    if (w->call == le_gen_start_stub)
        unstarted_end(g, w, g != NULL ? real_kind(g) : unstarted_kind(w),
                      false);
    else
        paused_end(g, w, kind_of(g, w), false, false);
}

DEFINEFN PyObject *
le_gen_close(PyObject *g, le_gen_words_t *w)
{
    code_t *call = w->call;
    le_gen_kind_t kind;
    PyObject *out;
    if (call == le_gen_start_stub) {
        unstarted_end(g, w, g != NULL ? real_kind(g) : unstarted_kind(w),
                      true);
        Py_RETURN_NONE;
    }
    if (LE_GEN_IS_FINISHED(call))
        Py_RETURN_NONE;
    if (LE_GEN_IS_RUNNING(call)) {
        kind =
            (le_gen_kind_t)((call - le_gen_running_stubs) / LE_GEN_STUB_SIZE);
        PyErr_SetString(PyExc_ValueError, running_msg[kind]);
        return NULL;
    }
    kind = kind_of(g, w);
#if LE_HAS_GEN_CLOSE_UNRUN
    if (closes_unrun(w)) {
        paused_end(g, w, kind, true, LE_HAS_GEN_CLOSE_LOCALS_ONLY);
        Py_RETURN_NONE;
    }
#endif
    PyErr_SetNone(PyExc_GeneratorExit);
    switch (step(g, w, NULL, false, &out)) {
        case LE_SEND_NEXT:
            Py_DECREF(out);
            PyErr_SetString(PyExc_RuntimeError, ignored_msg[kind]);
            return NULL;
        case LE_SEND_RETURN:
            /* where close() resumes through gen_send_ex, a return is made
               StopIteration, which it clears, or for an async generator
               StopAsyncIteration, which it doesn't */
            if (kind == LE_GEN_ASYNC && !LE_HAS_GEN_CLOSE_SEND_EX2) {
                Py_DECREF(out);
                PyErr_SetNone(PyExc_StopAsyncIteration);
                return NULL;
            }
            if (LE_HAS_GEN_CLOSE_RETURNS_VALUE)
                return out;
            Py_DECREF(out);
            Py_RETURN_NONE;
        default:
            if (PyErr_ExceptionMatches(PyExc_GeneratorExit)) {
                PyErr_Clear();
                Py_RETURN_NONE;
            }
            return NULL;
    }
}

/* CPython's gen_set_exception (_gen_throw's throw_here before 3.13): the
   thrown exception set, normalised; -1 with an error about the arguments */
static int
throw_set(PyObject *typ, PyObject *val, PyObject *tb)
{
    if (tb == Py_None)
        tb = NULL;
    else if (tb != NULL && !PyTraceBack_Check(tb)) {
        PyErr_SetString(PyExc_TypeError,
                        "throw() third argument must be a traceback object");
        return -1;
    }
    Py_INCREF(typ);
    Py_XINCREF(val);
    Py_XINCREF(tb);
    if (PyExceptionClass_Check(typ))
        PyErr_NormalizeException(&typ, &val, &tb);
    else if (PyExceptionInstance_Check(typ)) {
        /* an instance: the value must be a dummy */
        if (val != NULL && val != Py_None) {
            PyErr_SetString(
                PyExc_TypeError,
                "instance exception may not have a separate value");
            goto failed;
        }
        Py_XDECREF(val);
        val = typ;
        typ = (PyObject *)Py_TYPE(val);
        Py_INCREF(typ);
        if (tb == NULL)
            tb = PyException_GetTraceback(val);
    }
    else {
        PyErr_Format(PyExc_TypeError,
                     "exceptions must be classes or instances "
                     "deriving from BaseException, not %s",
                     Py_TYPE(typ)->tp_name);
        goto failed;
    }
    PyErr_Restore(typ, val, tb);
    return 0;
failed:
    Py_DECREF(typ);
    Py_XDECREF(val);
    Py_XDECREF(tb);
    return -1;
}

DEFINEFN le_send_t
le_gen_throw(PyObject *g, le_gen_words_t *w, int close_on_genexit,
             PyObject *typ, PyObject *val, PyObject *tb, PyObject **out)
{
    bool throw_in;
#if LE_HAS_GEN_THROW_STATE_FIRST
    /* the error of the state comes before any about what is thrown */
    code_t *call = w != NULL ? w->call : NULL;
    if (LE_GEN_IS_RUNNING(call)) {
        PyErr_SetString(
            PyExc_ValueError,
            running_msg[(call - le_gen_running_stubs) / LE_GEN_STUB_SIZE]);
        return LE_SEND_ERROR;
    }
    if (call == LE_GEN_FINISHED_STUB(LE_GEN_COROUTINE)) {
        PyErr_SetString(PyExc_RuntimeError,
                        "cannot reuse already awaited coroutine");
        return LE_SEND_ERROR;
    }
#endif
    throw_in = !close_on_genexit &&
               PyErr_GivenExceptionMatches(typ, PyExc_GeneratorExit);
    if (throw_set(typ, val, tb) < 0 || w == NULL)
        return LE_SEND_ERROR; /* no words: CPython's own, finished */
    return step(g, w, NULL, throw_in, out);
}

DEFINEFN le_send_t
le_gen_throw_args(PyObject *g, le_gen_words_t *w, PyObject *const *args,
                  Py_ssize_t nargs, PyObject **out)
{
    if (nargs < 1 || nargs > 3) {
        /* CPython's own message for the count, from a tuple of them */
        PyObject *t = PyTuple_New(nargs), *a, *b, *c;
        Py_ssize_t k;
        if (t != NULL) {
            for (k = 0; k < nargs; k++) {
                Py_INCREF(args[k]);
                PyTuple_SET_ITEM(t, k, args[k]);
            }
            PyArg_UnpackTuple(t, "throw", 1, 3, &a, &b, &c);
            Py_DECREF(t);
        }
        return LE_SEND_ERROR;
    }
#if LE_HAS_GEN_THROW_ARGS_DEPRECATED
    if (nargs > 1 &&
        PyErr_WarnEx(PyExc_DeprecationWarning,
                     "the (type, exc, tb) signature of throw() is deprecated, "
                     "use the single-arg signature instead.",
                     1) < 0)
        return LE_SEND_ERROR;
#endif
    return le_gen_throw(g, w, 1, args[0], nargs > 1 ? args[1] : NULL,
                        nargs > 2 ? args[2] : NULL, out);
}

/* the error set written as CPython's finaliser writes one, 'what' the
   finaliser's word for where it came from */
static void
unraisable(PyObject *g, const char *what)
{
#if LE_HAS_GEN_CLOSE_ERROR_MESSAGE
    PyErr_FormatUnraisable("Exception ignored while %s %R", what, g);
#else
    (void)what;
    PyErr_WriteUnraisable(g);
#endif
}

/* the warnings module's 'name', or NULL, as CPython's finaliser finds it
   (_warnings.c:get_warnings_attr): imported, but only looked up once the
   interpreter is finalising. The module's name and 'name' are interned
   once and kept, as CPython's are; 'name' in '*interned'. */
static PyObject *
warnings_attr(const char *name, PyObject **interned)
{
    static PyObject *warnings;
    PyObject *mod, *fn;
    if (warnings == NULL &&
        (warnings = PyUnicode_InternFromString("warnings")) == NULL)
        return NULL;
    if (*interned == NULL &&
        (*interned = PyUnicode_InternFromString(name)) == NULL)
        return NULL;
    if (!le_is_finalizing()) {
        mod = PyImport_Import(warnings);
        if (mod == NULL) {
            if (PyErr_ExceptionMatches(PyExc_ImportError))
                PyErr_Clear();
            return NULL;
        }
    }
    else {
        /* the modules may be gone this late, which PyImport_GetModuleDict
           can't say without a fatal error */
        PyObject *modules = PySys_GetObject("modules");
        if (modules == NULL || !PyDict_Check(modules))
            return NULL;
        mod = PyDict_GetItemWithError(modules, warnings);
        if (mod == NULL)
            return NULL;
        Py_INCREF(mod);
    }
    /* one missing raises nothing, as CPython looks it up */
    (void)le_lookup_attr(mod, *interned, &fn);
    Py_DECREF(mod);
    return fn;
}

DEFINEFN int
le_warn_with_source(PyObject *source, PyObject *msg)
{
    /* by names interned once: one made each time would stay alive in
       the type cache, at a new address each time */
    static PyObject *warn, *warnings;
    PyObject *mod, *res = NULL, *level;
    if (msg == NULL)
        return -1;
    if ((warn == NULL &&
         (warn = PyUnicode_InternFromString("warn")) == NULL) ||
        (warnings == NULL &&
         (warnings = PyUnicode_InternFromString("_warnings")) == NULL)) {
        Py_DECREF(msg);
        return -1;
    }
    mod = PyImport_GetModule(warnings);
    if (mod == NULL && !PyErr_Occurred())
        mod = PyImport_Import(warnings);
    if (mod != NULL && (level = PyLong_FromLong(1)) != NULL) {
        res = PyObject_CallMethodObjArgs(mod, warn, msg, PyExc_RuntimeWarning,
                                         level, source, NULL);
        Py_DECREF(level);
    }
    Py_XDECREF(mod);
    Py_DECREF(msg);
    if (res == NULL)
        return -1;
    Py_DECREF(res);
    return 0;
}

/* "coroutine ... was never awaited", as _PyErr_WarnUnawaitedCoroutine
   gives it (CPython hides that function from 3.13) */

static void
warn_unawaited(PyObject *coro)
{
    int warned = 0;
    static PyObject *name;
    PyObject *fn = warnings_attr("_warn_unawaited_coroutine", &name), *res;
    if (fn != NULL) {
        res = PyObject_CallFunctionObjArgs(fn, coro, NULL);
        Py_DECREF(fn);
        if (res != NULL || PyErr_ExceptionMatches(PyExc_RuntimeWarning))
            warned = 1;
        Py_XDECREF(res);
    }
    if (PyErr_Occurred())
        unraisable(coro, "finalizing coroutine");
    if (warned)
        return;
#if LE_HAS_UNAWAITED_WARNING_SOURCE
    if (le_warn_with_source(
            coro, PyUnicode_FromFormat("coroutine '%S' was never awaited",
                                       ((PyCoroObject *)coro)->cr_qualname)) <
        0)
#else
    if (PyErr_WarnFormat(PyExc_RuntimeWarning, 1,
                         "coroutine '%.50S' was never awaited",
                         ((PyCoroObject *)coro)->cr_qualname) < 0)
#endif
        unraisable(coro, "finalizing coroutine");
}

DEFINEFN void
le_gen_unstarted_clear(PyObject *g)
{
    le_gen_words_t *w = le_gen_real_words(g);
    if (w->call != le_gen_start_stub)
        return;
    if (PyCoro_CheckExact(g))
        warn_unawaited(g);
    unstarted_end(g, w, real_kind(g), true);
}

DEFINEFN void
le_gen_finalize(PyObject *g)
{
    le_gen_words_t *w = le_gen_real_words(g);
    PyObject *t, *v, *tb, *res;
    if (LE_GEN_IS_FINISHED(w->call))
        return;
    if (PyAsyncGen_CheckExact(g)) {
        PyAsyncGenObject *ag = (PyAsyncGenObject *)g;
#if LE_HAS_AGEN_ORIGIN_OR_FINALIZER
        PyObject *finalizer = ag->ag_origin_or_finalizer;
#else
        PyObject *finalizer = ag->ag_finalizer;
#endif
        if (finalizer != NULL && !ag->ag_closed) {
            PyErr_Fetch(&t, &v, &tb);
            res = PyObject_CallFunctionObjArgs(finalizer, g, NULL);
            if (res == NULL)
                unraisable(g, "finalizing generator");
            else
                Py_DECREF(res);
            PyErr_Restore(t, v, tb);
            return;
        }
    }
    PyErr_Fetch(&t, &v, &tb);
    if (PyCoro_CheckExact(g) && w->call == le_gen_start_stub)
        warn_unawaited(g);
    else {
        res = le_gen_close(g, w);
        if (res == NULL) {
            if (PyErr_Occurred())
                unraisable(g, "closing generator");
        }
        else
            Py_DECREF(res);
    }
    PyErr_Restore(t, v, tb);
}

/* A block's count has reached zero: closed as CPython's finaliser and
   dealloc close a generator whose last reference goes. Where the real
   object is needed (the warning of a coroutine never awaited, an error
   written with the generator), the block is made real on this cold path
   and the real one's finaliser and dealloc do the rest. */
DEFINEFN void
le_gen_drop(le_compact_t *c)
{
    le_gen_words_t *w = LE_GEN_BLOCK_WORDS(c);
    PyObject *t, *v, *tb, *res, *real;
    if (LE_GEN_IS_FINISHED(w->call))
        return;
    PyErr_Fetch(&t, &v, &tb);
    if (w->call == le_gen_start_stub) {
        if (unstarted_kind(w) != LE_GEN_COROUTINE)
            unstarted_end(NULL, w, unstarted_kind(w), true);
        else if ((real = le_compact_real(c)) != NULL)
            Py_DECREF(real); /* its finaliser warns as the block lets go */
        else {
            PyErr_WriteUnraisable(Py_None);
            unstarted_end(NULL, w, LE_GEN_COROUTINE, true);
        }
        PyErr_Restore(t, v, tb);
        return;
    }
    res = le_gen_close(NULL, w);
    if (res != NULL)
        Py_DECREF(res);
    else if (PyErr_Occurred()) {
        PyObject *et, *ev, *etb;
        le_gen_kind_t kind =
            LE_GEN_IS_FINISHED(w->call) ? LE_GEN_KINDS : kind_of(NULL, w);
        PyErr_Fetch(&et, &ev, &etb);
        real = le_compact_real(c);
        PyErr_Restore(et, ev, etb);
        if (real == NULL) {
            PyErr_WriteUnraisable(Py_None);
            if (kind != LE_GEN_KINDS)
                paused_end(NULL, w, kind, true, false);
        }
        else {
            unraisable(real, "closing generator");
            /* still paused at a yield, as dealloc leaves one: cleared */
            if (kind != LE_GEN_KINDS)
                paused_end(real, le_gen_real_words(real), kind, true, false);
            Py_DECREF(real);
        }
    }
    PyErr_Restore(t, v, tb);
}
