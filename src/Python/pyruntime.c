/* Built with Py_BUILD_CORE, for what the runtime and
   interpreter states (_PyRuntime, PyInterpreterState, in the internal
   headers) hold, which the extension headers don't describe. Which header
   that is, where the current thread state and eval_breaker are, and the
   copy of what ceval does when eval_breaker is set, depend on the target's
   source (the LE_HAS_ features below). */
#define Py_BUILD_CORE
#include <Python.h>
#include <stddef.h>
#include "le_features_gen.h"
/* internal/pystate.h, or where the source declares _PyRuntime */
#if LE_HAS_PYCORE_INTERP_H
/* The runtime state (_PyRuntime) in its own internal header, which does
   not include the interpreter state's (struct _is); pycore_pystate.h
   for the thread tests ceval's eval_breaker uses. */
#include "internal/pycore_runtime.h"
#include "internal/pycore_interp.h"
#include "internal/pycore_pystate.h"
#elif LE_HAS_PYCORE_PYSTATE_H
/* The runtime state (_PyRuntime) and the interpreter state, internal
   from 3.8. */
#include "internal/pycore_pystate.h"
#else
/* The runtime state (_PyRuntime) as 3.7 describes it. */
#include "internal/pystate.h"
#endif
#if LE_HAS_TSTATE_EVAL_BREAKER
/* _Py_HandlePending, _PY_EVAL_EVENTS_MASK */
#include "internal/pycore_ceval.h"
#endif
#include "frameobject.h"
#if LE_HAS_INTERPRETER_FRAME
#include "internal/pycore_frame.h"
#if LE_HAS_PYCORE_INTERPFRAME_H
#include "internal/pycore_interpframe.h"
#endif
#endif
#ifdef Py_TPFLAGS_MANAGED_DICT
/* _PyType_PreHeaderSize */
#include "internal/pycore_object.h"
#endif
#ifdef Py_TPFLAGS_INLINE_VALUES
/* _PyInlineValuesSize */
#include "internal/pycore_dict.h"
#endif
#include "opcode.h"
#include "../bytecode.h"
#include "pyruntime.h"

#if LE_HAS_CTYPES_CALL_AUDITED
/* the two words PySys_Audit's should_audit (Python/sysmodule.c) tests
   for a hook: the runtime's list and the main interpreter's. False where a
   dtrace probe can also want the event, which only PySys_Audit can tell
   (Modules/pctypes.c) */
bool
le_audit_hook_words(void **runtime_head, void **interp_hooks)
{
#ifdef WITH_DTRACE
    return false;
#else
    _Static_assert(
        sizeof(_PyRuntime.audit_hooks.head) == sizeof(void *) &&
            sizeof(((PyInterpreterState *)0)->audit_hooks) == sizeof(void *),
        "LeJIT: the audit hook lists are loaded as pointers");
    *runtime_head = &_PyRuntime.audit_hooks.head;
    *interp_hooks = &PyInterpreterState_Main()->audit_hooks;
    return true;
#endif
}
#endif

/* le_tstate_current_address, where the thread state isn't a thread-local
   (mechanisms/tstate.h) */
#if !LE_HAS_THREAD_LOCAL_TSTATE
/* The running thread's state is the word _PyRuntime.gilstate.tstate_current
   (an _Py_atomic_address, which a plain load reads), at an address fixed
   for the process: what PyThreadState_GET() reads. Compiled code's load
   is src/mechanisms/tstate.h's. */
_Static_assert(
    __builtin_types_compatible_p(
        __typeof__(_PyRuntime.gilstate.tstate_current), _Py_atomic_address) &&
        sizeof(_PyRuntime.gilstate.tstate_current) == 8,
    "LeJIT: _PyRuntime.gilstate.tstate_current is loaded as a pointer");

void *
le_tstate_current_address(void)
{
    return &_PyRuntime.gilstate.tstate_current;
}
#endif
#if LE_HAS_THREAD_LOCAL_TSTATE
/* The running thread's state is the thread-local _Py_tss_tstate of the
   object that defines PyThreadState_Get (libpython, or the executable),
   a local symbol no other object can name. Where that object's TLS is
   static, the variable is at one offset from every thread's thread
   pointer (%fs:0 on x86-64), which compiled code loads in one move. The
   offset is found at start-up: the word of the object's TLS block that
   holds PyThreadState_Get() while the thread is attached and not while
   it is detached (PyEval_SaveThread), which tells it from a word that
   keeps the thread's state bound for PyGILState_Ensure, and only if it
   is the only one; and a thread started for the test must find the
   object's block at the same offset from its own thread pointer, which
   dynamic TLS doesn't give. */
#include <link.h>
#include <pthread.h>

typedef struct {
    const void *in; /* an address in the object */
    void *block;    /* its TLS block in the calling thread, or NULL */
    size_t size;
} tls_find_t;

static int
tls_find_one(struct dl_phdr_info *info, size_t size, void *arg)
{
    tls_find_t *f = arg;
    const ElfW(Phdr) *tls = NULL;
    bool here = false;
    int i;
    (void)size;
    for (i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        uintptr_t lo = info->dlpi_addr + ph->p_vaddr;
        if (ph->p_type == PT_TLS)
            tls = ph;
        else if (ph->p_type == PT_LOAD && (uintptr_t)f->in >= lo &&
                 (uintptr_t)f->in < lo + ph->p_memsz)
            here = true;
    }
    if (!here)
        return 0;
    f->block = tls != NULL ? info->dlpi_tls_data : NULL;
    f->size = tls != NULL ? tls->p_memsz : 0;
    return 1;
}

static char *
thread_pointer(void)
{
    char *tp;
    __asm__("mov %%fs:0, %0" : "=r"(tp));
    return tp;
}

/* the calling thread's block, as an offset from its thread pointer */
static bool
tls_block_offset(tls_find_t *f, long *off)
{
    f->in = (const void *)PyThreadState_Get;
    f->block = NULL;
    if (dl_iterate_phdr(tls_find_one, f) != 1 || f->block == NULL)
        return false;
    *off = (char *)f->block - thread_pointer();
    return true;
}

static void *
tls_test_thread(void *arg)
{
    tls_find_t f;
    long *off = arg;
    if (!tls_block_offset(&f, off))
        *off = 1; /* never a block's offset: blocks are aligned */
    return NULL;
}

/* Where CPython also keeps the running thread's interpreter in a
   thread-local (_Py_tss_interp), set on attach and cleared on detach with
   the thread state: its offset from the thread pointer, 0 if there is no
   such word, -1 if more than one word could be it */
static long le_interp_tls_offset;

static bool
tstate_tls_find(long *offset)
{
    tls_find_t f;
    long block, other;
    PyThreadState *ts = PyThreadState_Get();
    PyThreadState **attached, **words;
    size_t i, n, found = 0, at = 0, ifound = 0, iat = 0;
    pthread_t t;
    if (!tls_block_offset(&f, &block))
        return false;
    n = f.size / sizeof(void *);
    words = f.block;
    attached = PyMem_RawMalloc(n * sizeof(void *));
    if (attached == NULL)
        return false;
    memcpy(attached, words, n * sizeof(void *));
    PyEval_SaveThread();
    for (i = 0; i < n; i++) {
        if (attached[i] == ts && words[i] != ts) {
            found++;
            at = i * sizeof(void *);
        }
        if ((void *)attached[i] == (void *)ts->interp &&
            (void *)words[i] != (void *)ts->interp) {
            ifound++;
            iat = i * sizeof(void *);
        }
    }
    PyEval_RestoreThread(ts);
    PyMem_RawFree(attached);
    if (found != 1 || pthread_create(&t, NULL, tls_test_thread, &other) != 0)
        return false;
    pthread_join(t, NULL);
    if (other != block)
        return false;
    *offset = block + (long)at;
    le_interp_tls_offset = ifound == 0   ? 0
                           : ifound == 1 ? block + (long)iat
                                         : -1;
    return true;
}

long le_tstate_at = 0;

/* the offset of the running thread's state from the thread pointer, or
   false where it isn't one offset for every thread; found once */
bool
le_tstate_thread_offset(long *offset)
{
    static int found = 0; /* 1 found, -1 not */
    static long at;
    if (found == 0) {
        found = tstate_tls_find(&at) ? 1 : -1;
        if (found > 0)
            le_tstate_at = at;
    }
    *offset = at;
    return found > 0;
}
#endif
#if LE_HAS_MONITORING
_Static_assert(8 < sizeof(((PyInterpreterState *)0)->monitors.tools) &&
                   sizeof(((PyInterpreterState *)0)->monitors.tools) <= 16,
               "LeJIT: sys.monitoring's tools are read as two words");
/* The interpreter's monitoring version, which CPython changes with every
   change to its tools table, and the last one seen in the main interpreter
   while no tool was set and no frame's locals were exposed, or -1. While
   they are equal, no tool is set (mechanisms/tracing.h:le_tracing_test). */
#if LE_HAS_INTERP_MONITORING_VERSION
#define LE_MONITORING_VERSION(i) ((i)->monitoring_version)
#else
#define LE_MONITORING_VERSION(i) ((i)->ceval.instrumentation_version)
#endif
_Static_assert(sizeof(LE_MONITORING_VERSION((PyInterpreterState *)0)) == 8,
               "LeJIT: the monitoring version is read as one word");
uint64_t le_quiet_version = (uint64_t)-1;
#ifdef PyFrameLocalsProxy_Check
#define LE_FRAMES_EXPOSED psyco_frames_exposed
#else
#define LE_FRAMES_EXPOSED 0
#endif

const void *
le_monitoring_version_address(void)
{
    return &LE_MONITORING_VERSION(PyInterpreterState_Main());
}

/* where the interpreter's tools table is (mechanisms/tracing.h) */
const long le_monitors_tools_at = offsetof(PyInterpreterState, monitors.tools);
const long le_monitors_tools_size =
    sizeof(((PyInterpreterState *)0)->monitors.tools);

/* sys.monitoring has an event on, for any tool, in the interpreter: its
   global monitors (sys.settrace and sys.setprofile are tools too) */
int
le_monitoring_on(PyThreadState *ts)
{
    const uint8_t *t = ts->interp->monitors.tools;
    uint64_t a, b;
    memcpy(&a, t, 8);
    memcpy(&b, t + sizeof(ts->interp->monitors.tools) - 8, 8);
    return (a | b) != 0;
}

_Static_assert(8 < sizeof(((_PyCoMonitoringData *)0)->local_monitors.tools) &&
                   sizeof(((_PyCoMonitoringData *)0)->local_monitors.tools) <=
                       16,
               "LeJIT: a code object's own tools are read as two words");
/* sys.monitoring has an event on, for any tool, for code co alone
   (set_local_events) */
int
le_code_monitored(PyCodeObject *co)
{
    const _PyCoMonitoringData *m = co->_co_monitoring;
    const uint8_t *t;
    uint64_t a, b;
    if (m == NULL)
        return 0;
    t = m->local_monitors.tools;
    memcpy(&a, t, 8);
    memcpy(&b, t + sizeof(m->local_monitors.tools) - 8, 8);
    return (a | b) != 0;
}

PyObject **
le_monitoring_callables(int *ntools, int *nevents)
{
    PyInterpreterState *interp = PyInterpreterState_Get();
    *ntools = PY_MONITORING_SYS_PROFILE_ID;
    *nevents = _PY_MONITORING_EVENTS;
    return &interp->monitoring_callables[0][0];
}

#if ALL_CHECKS
long le_stat_tracing_rechecks = 0; /* read by lejit._core._stats */
#endif

/* compiled code's exact test for code co (NULL for none), once the
   version has moved, which brings le_quiet_version up to date */
int
le_tracing_recheck(PyCodeObject *co)
{
    PyThreadState *ts = PyThreadState_GET();
#if ALL_CHECKS
    le_stat_tracing_rechecks++;
#endif
    if (le_monitoring_on(ts))
        return 1;
    if (LE_FRAMES_EXPOSED)
        return 1;
    if (ts->interp == PyInterpreterState_Main())
        le_quiet_version = LE_MONITORING_VERSION(ts->interp);
    return co != NULL && le_code_monitored(co);
}
#endif
#if LE_HAS_OPCODE_LOAD_COMMON_CONSTANT
/* LOAD_COMMON_CONSTANT's object: AssertionError, tuple, all and the rest,
   held by the interpreter */
PyObject *
le_common_constant(int i)
{
#if LE_HAS_COMMON_CONSTS_STACKREFS
    return PyStackRef_AsPyObjectBorrow(
        PyInterpreterState_Get()->common_consts[i]);
#else
    return PyInterpreterState_Get()->common_consts[i];
#endif
}
#endif
#if LE_HAS_INTERPRETER_FRAME
/* PyFrame_New makes the frame object a function of its own, which
   CPython's frames for a call don't have. Its code is made an empty one,
   so that gc.get_referrers(code) finds only the code's real functions
   (trace names a caller's class by them): the frame keeps its own code,
   and these frames run in ceval only past their first instruction, so
   the function's code isn't read. */
static void
function_without_code(PyFrameObject *f)
{
    static PyCodeObject *empty = NULL;
#if LE_HAS_FRAME_STACKREFS
    PyFunctionObject *func =
        (PyFunctionObject *)PyStackRef_AsPyObjectBorrow(f->f_frame->f_funcobj);
#elif LE_HAS_FRAME_FUNCOBJ
    PyFunctionObject *func = (PyFunctionObject *)f->f_frame->f_funcobj;
#else
    PyFunctionObject *func = f->f_frame->f_func;
#endif
    if (empty == NULL && (empty = PyCode_NewEmpty("", "", 0)) == NULL) {
        PyErr_Clear();
        return;
    }
    Py_INCREF(empty);
    Py_SETREF(func->func_code, (PyObject *)empty);
}
#endif

/* the collector's state */
static struct _gc_runtime_state *
gc_state(void)
{
#if LE_HAS_GC_STATE_IN_INTERP
    return &PyThreadState_GET()->interp->gc;
#else
    return &_PyRuntime.gc;
#endif
}

bool
le_gc_seen(void)
{
    struct _gc_runtime_state *gc = gc_state();
    return gc->debug != 0 ||
           (gc->callbacks != NULL && PyList_GET_SIZE(gc->callbacks) != 0);
}

/* whether list 'head' is empty: its first word, the next, is itself */
static inline bool
gc_list_empty(PyGC_Head *head)
{
    return (*(uintptr_t *)head & ~(uintptr_t)7) == (uintptr_t)head;
}

/* The collector merges the generations it collects into the oldest of
   them before it looks at any object, so at a full collection the younger
   lists are empty; at any other, the list the object is on is one of them.
   The incremental collector's equivalent is the increment that takes the
   last of the old objects not yet visited, the young merged into it. */
bool
le_gc_collecting_all(void)
{
    struct _gc_runtime_state *gc = gc_state();
#if LE_HAS_GC_GENERATION0
    return gc_list_empty(&gc->generations[0].head) &&
           gc_list_empty(&gc->generations[1].head);
#else
    return gc_list_empty(&gc->young.head) &&
           gc_list_empty(&gc->old[gc->visited_space ^ 1].head);
#endif
}

#if !LE_HAS_TSTATE_EVAL_BREAKER && !LE_HAS_EVAL_BREAKER_GC
int *
le_gc_collecting(void)
{
    return &gc_state()->collecting;
}
#endif

#if LE_HAS_EVAL_FRAME_POPS
/* the object the GC tracked last, or NULL: the youngest generation's
   last, which follows its GC header */
PyObject *
le_gc_youngest(PyThreadState *ts)
{
#if LE_HAS_GC_GENERATION0
    PyGC_Head *gen0 = ts->interp->gc.generation0;
#else
    PyGC_Head *gen0 = &ts->interp->gc.young.head;
#endif
    return gen0->_gc_prev == (uintptr_t)gen0
               ? NULL
               : (PyObject *)((PyGC_Head *)gen0->_gc_prev + 1);
}
#endif

/* no function watcher is told of the function PyFrame_New makes, as a
   watcher called here would run Python code while compiled code's
   exception is set */
PyFrameObject *
le_pyframe_new_by_cpython(PyThreadState *ts, PyCodeObject *co,
                          PyObject *globals)
{
    PyFrameObject *f;
#ifdef PY_FOREACH_FUNC_EVENT
    uint8_t watchers = ts->interp->active_func_watchers;
    ts->interp->active_func_watchers = 0;
    f = PyFrame_New(ts, co, globals, NULL);
    ts->interp->active_func_watchers = watchers;
#else
    f = PyFrame_New(ts, co, globals, NULL);
#endif
#if LE_HAS_INTERPRETER_FRAME
    if (f != NULL)
        function_without_code(f);
#endif
    return f;
}
#if !LE_HAS_TSTATE_EVAL_BREAKER && !LE_HAS_EVAL_BREAKER_GC
static int
le_pending_calls(void *ignored)
{
    (void)ignored;
    return Py_MakePendingCalls();
}
#endif

/* le_eval_breaker_address, le_eval_breaker_handler,
   le_eval_breaker_at_entry */

/* whether ceval's loop tests no eval_breaker before the instruction at
   'pos' of 'co', where a frame starts or resumes: one that sets up a block
   (before 3.11), or the resume of a yield from or an await, so that a
   chain of them is resumed to its innermost frame first */
bool
le_breaker_skipped_at(PyCodeObject *co, int pos)
{
    le_code_t c = le_code(co);
    if (pos < 0 || pos >= c.size)
        return false;
#if LE_HAS_OPCODE_SETUP_FINALLY
    {
        int op = le_op(c, pos);
        return op == SETUP_FINALLY || op == SETUP_WITH ||
               op == BEFORE_ASYNC_WITH || op == YIELD_FROM;
    }
#else
    {
        /* RESUME's low bits say where: 2 after a yield from, 3 an await */
        le_instr_t in = le_instr(c, pos);
        return in.op == RESUME && (in.arg & 3) >= 2;
    }
#endif
}

/* whether the queue of pending calls 'p' holds one not LeJIT's own, which
   may raise: LeJIT's own never do. Read without its lock: one queued
   meanwhile by another thread is run by the handler all the same. */
#ifdef PENDINGCALLSARRAYSIZE
#define LE_PENDING_END(p) ((p)->next)
#define LE_PENDING_SIZE PENDINGCALLSARRAYSIZE
#else
#define LE_PENDING_END(p) ((p)->last)
#define LE_PENDING_SIZE NPENDINGCALLS
#endif
static bool
le_foreign_call_queued(const struct _pending_calls *p)
{
    int i;
    for (i = p->first; i != LE_PENDING_END(p); i = (i + 1) % LE_PENDING_SIZE)
        if (!le_pending_is_own(p->calls[i].func))
            return true;
    return false;
}

#if LE_HAS_TSTATE_EVAL_BREAKER
/* Each thread has its own eval_breaker, in its state: the bits under
   _PY_EVAL_EVENTS_MASK are the events (signals, pending calls, a GIL drop,
   an async exception, the GC), the bits above them the instrumentation
   version, which is not an event. ceval handles the events with
   _Py_HandlePending, which libpython exports. Compiled code loads the
   thread state and tests the events' byte (psyfunc.c:le_eval_breaker_test);
   there is no address fixed for the process. */
#if !LE_HAS_HANDLE_PENDING_LINKABLE
#error "LeJIT: a per-thread eval_breaker, but _Py_HandlePending is hidden"
#endif
/* the events above the low byte are the free-threaded build's alone */
#ifdef _PY_EVAL_PROCESS_DELAYED_BIT
#define LE_EVENTS_FREE_THREADED_ONLY _PY_EVAL_PROCESS_DELAYED_BIT
#else
#define LE_EVENTS_FREE_THREADED_ONLY 0
#endif
_Static_assert((_PY_EVAL_EVENTS_MASK & ~LE_EVENTS_FREE_THREADED_ONLY) == 0xff,
               "LeJIT: the eval_breaker's events are tested as its low byte");

/* -1 with an exception set */
static int
le_handle_pending(void *ts)
{
    return _Py_HandlePending((PyThreadState *)ts);
}

int
le_eval_breaker_handler(void)
{
    PyThreadState *ts = PyThreadState_GET();
    if (_Py_atomic_load_uintptr_relaxed(&ts->eval_breaker) &
        _PY_SIGNALS_PENDING_BIT)
        return le_with_frames_linked(le_handle_pending, ts);
    return _Py_HandlePending(ts);
}

/* The same test before the instruction at 'pos' a frame starts or
   resumes at (0 for a new one), for compiled code entered through the eval
   hook (eval_hook.c:LeCode_Run, face_step), but where ceval tests none
   there (le_breaker_skipped_at). A direct call from compiled code tests
   before it (psyfunc.c:psyco_call_pyfunc). -1 with the exception set, for
   the caller to give the frame a traceback entry, as ceval's error path
   would. */
bool
le_eval_breaker_due_at_entry(PyThreadState *ts, PyCodeObject *co, int pos)
{
    return (_Py_atomic_load_uintptr_relaxed(&ts->eval_breaker) &
            _PY_EVAL_EVENTS_MASK) &&
           !le_breaker_skipped_at(co, pos);
}

int
le_eval_breaker_at_entry(PyThreadState *ts, PyCodeObject *co, int pos)
{
    if (!le_eval_breaker_due_at_entry(ts, co, pos))
        return 0;
    return _Py_HandlePending(ts);
}

/* whether an event flagged may raise: a signal, an asynchronous
   exception or a pending call not LeJIT's own (a GC run or a GIL drop
   can't) */
static bool
le_events_may_raise(void)
{
    PyThreadState *ts = PyThreadState_GET();
    uintptr_t events = _Py_atomic_load_uintptr_relaxed(&ts->eval_breaker);
    if (events & (_PY_SIGNALS_PENDING_BIT | _PY_ASYNC_EXCEPTION_BIT))
        return true;
    return (events & _PY_CALLS_TO_DO_BIT) &&
           (le_foreign_call_queued(&ts->interp->ceval.pending) ||
            le_foreign_call_queued(&_PyRuntime.ceval.pending_mainthread));
}
#elif LE_HAS_EVAL_BREAKER_GC
/* eval_breaker in the interpreter's ceval state, and what ceval does when
   it is set: the hidden _Py_HandlePending (3.12 Python/ceval_gil.c), which
   also runs the cyclic GC when the interpreter's gc_scheduled asks.
   le_eval_breaker_handler does the same with exported functions:
   _PyEval_MakePendingCalls handles the signals (in the main thread) and
   runs the pending calls, as ceval does when either is flagged;
   PyErr_CheckSignals runs the GC; PyEval_SaveThread and
   PyEval_RestoreThread are the GIL drop and take sequence; and eval_breaker
   is recomputed at the end, as ceval does (le_compute_eval_breaker, its
   COMPUTE_EVAL_BREAKER). The word's address is the compiling thread's
   interpreter's, fixed for the process as long as LeJIT runs in one
   interpreter. */
_Static_assert(
    __builtin_types_compatible_p(
        __typeof__(((PyInterpreterState *)0)->ceval.eval_breaker),
        _Py_atomic_int) &&
        sizeof(((PyInterpreterState *)0)->ceval.eval_breaker) == 4,
    "LeJIT: the interpreter's ceval.eval_breaker is tested as a 32-bit int");

static struct _ceval_state *
le_ceval2(void)
{
    return &PyThreadState_GET()->interp->ceval;
}

/* compiled code compares it with 0 as a 32-bit int, at loop heads and
   after calls */
void *
le_eval_breaker_address(void)
{
    return &le_ceval2()->eval_breaker;
}

static void
le_compute_eval_breaker(PyInterpreterState *interp)
{
    struct _ceval_runtime_state *ceval = &_PyRuntime.ceval;
    struct _ceval_state *ceval2 = &interp->ceval;
    _Py_atomic_store_relaxed(
        &ceval2->eval_breaker,
        _Py_atomic_load_relaxed(&ceval2->gil_drop_request) |
            (_Py_atomic_load_relaxed(&ceval->signals_pending) &&
             _Py_ThreadCanHandleSignals(interp)) |
            _Py_atomic_load_relaxed(&ceval2->pending.calls_to_do) |
            (_Py_IsMainThread() && _Py_IsMainInterpreter(interp) &&
             _Py_atomic_load_relaxed(&ceval->pending_mainthread.calls_to_do)) |
            ceval2->pending.async_exc |
            _Py_atomic_load_relaxed(&ceval2->gc_scheduled));
}

static int
le_make_pending_calls(void *ts)
{
    return _PyEval_MakePendingCalls((PyThreadState *)ts);
}

/* -1 with an exception set */
int
le_eval_breaker_handler(void)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyInterpreterState *interp = tstate->interp;
    struct _ceval_runtime_state *ceval = &_PyRuntime.ceval;
    struct _ceval_state *ceval2 = &interp->ceval;
    if (_Py_atomic_load_relaxed(&ceval->signals_pending) ||
        _Py_atomic_load_relaxed(&ceval2->pending.calls_to_do) ||
        (_Py_IsMainThread() && _Py_IsMainInterpreter(interp) &&
         _Py_atomic_load_relaxed(&ceval->pending_mainthread.calls_to_do))) {
        if ((_Py_atomic_load_relaxed(&ceval->signals_pending)
                 ? le_with_frames_linked(le_make_pending_calls, tstate)
                 : _PyEval_MakePendingCalls(tstate)) < 0)
            return -1;
    }
    if (_Py_atomic_load_relaxed(&ceval2->gc_scheduled)) {
        if (PyErr_CheckSignals() < 0)
            return -1;
    }
    if (_Py_atomic_load_relaxed(&ceval2->gil_drop_request))
        PyEval_RestoreThread(PyEval_SaveThread());
    if (tstate->async_exc != NULL) {
        PyObject *exc = tstate->async_exc;
        tstate->async_exc = NULL;
        /* UNSIGNAL_ASYNC_EXC */
        ceval2->pending.async_exc = 0;
        le_compute_eval_breaker(interp);
        PyErr_SetNone(exc);
        Py_DECREF(exc);
        return -1;
    }
    le_compute_eval_breaker(interp);
    return 0;
}

static bool
le_events_may_raise(void)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyInterpreterState *interp = tstate->interp;
    return _Py_atomic_load_relaxed(&_PyRuntime.ceval.signals_pending) ||
           tstate->async_exc != NULL ||
           le_foreign_call_queued(&interp->ceval.pending) ||
           le_foreign_call_queued(&_PyRuntime.ceval.pending_mainthread);
}
#elif LE_HAS_EVAL_FRAME_HANDLE_PENDING
/* eval_breaker in the interpreter's ceval state, and what ceval does when
   it is set: the static ceval.c:eval_frame_handle_pending, with signals
   flagged in the runtime's ceval state (signals_pending).
   le_eval_breaker_handler is a copy of that function (3.9
   Python/ceval.c): handle_signals and make_pending_calls, each when
   flagged, are what Py_MakePendingCalls runs (each returns at once in a
   thread that may not handle it); PyEval_SaveThread and
   PyEval_RestoreThread are the GIL drop and take sequence. The word's
   address is the compiling thread's interpreter's, fixed for the process
   as long as LeJIT runs in one interpreter. */
_Static_assert(
    __builtin_types_compatible_p(
        __typeof__(((PyInterpreterState *)0)->ceval.eval_breaker),
        _Py_atomic_int) &&
        sizeof(((PyInterpreterState *)0)->ceval.eval_breaker) == 4,
    "LeJIT: the interpreter's ceval.eval_breaker is tested as a 32-bit int");

static struct _ceval_state *
le_ceval2(void)
{
    return &PyThreadState_GET()->interp->ceval;
}

/* compiled code compares it with 0 as a 32-bit int, at loop heads and
   after calls */
void *
le_eval_breaker_address(void)
{
    return &le_ceval2()->eval_breaker;
}

/* COMPUTE_EVAL_BREAKER */
static void
le_compute_eval_breaker(PyInterpreterState *interp)
{
    struct _ceval_runtime_state *ceval = &_PyRuntime.ceval;
    struct _ceval_state *ceval2 = &interp->ceval;
    _Py_atomic_store_relaxed(
        &ceval2->eval_breaker,
        _Py_atomic_load_relaxed(&ceval2->gil_drop_request) |
            (_Py_atomic_load_relaxed(&ceval->signals_pending) &&
             _Py_ThreadCanHandleSignals(interp)) |
            (_Py_atomic_load_relaxed(&ceval2->pending.calls_to_do) &&
             _Py_ThreadCanHandlePendingCalls()) |
            ceval2->pending.async_exc);
}

/* -1 with an exception set */
int
le_eval_breaker_handler(void)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyInterpreterState *interp = tstate->interp;
    struct _ceval_runtime_state *ceval = &_PyRuntime.ceval;
    struct _ceval_state *ceval2 = &interp->ceval;
    if (_Py_atomic_load_relaxed(&ceval->signals_pending) ||
        _Py_atomic_load_relaxed(&ceval2->pending.calls_to_do)) {
        if ((_Py_atomic_load_relaxed(&ceval->signals_pending)
                 ? le_with_frames_linked(le_pending_calls, NULL)
                 : Py_MakePendingCalls()) < 0)
            return -1;
        /* Py_MakePendingCalls also runs make_pending_calls, which ceval
           runs only when a call is queued: it recomputes eval_breaker
           from the flags, so a signal arriving between its load and its
           store would wait for the next one. Set it again while a signal
           is pending. */
        if (_Py_atomic_load_relaxed(&ceval->signals_pending) &&
            _Py_ThreadCanHandleSignals(interp))
            _Py_atomic_store_relaxed(&ceval2->eval_breaker, 1);
    }
    if (_Py_atomic_load_relaxed(&ceval2->gil_drop_request))
        PyEval_RestoreThread(PyEval_SaveThread());
    if (tstate->async_exc != NULL) {
        PyObject *exc = tstate->async_exc;
        tstate->async_exc = NULL;
        /* UNSIGNAL_ASYNC_EXC(interp) */
        ceval2->pending.async_exc = 0;
        le_compute_eval_breaker(interp);
        PyErr_SetNone(exc);
        Py_DECREF(exc);
        return -1;
    }
    return 0;
}

static bool
le_events_may_raise(void)
{
    PyThreadState *tstate = PyThreadState_GET();
    return _Py_atomic_load_relaxed(&_PyRuntime.ceval.signals_pending) ||
           tstate->async_exc != NULL ||
           le_foreign_call_queued(&tstate->interp->ceval.pending);
}
#elif LE_HAS_SIGNALS_PENDING
/* eval_breaker in _PyRuntime.ceval, and what ceval does when it is set:
   inline at the top of _PyEval_EvalFrameDefault's loop, a signal flagged
   apart from the pending calls (signals_pending).
   le_eval_breaker_handler is a copy of that loop top (3.8 Python/ceval.c):
   handle_signals and make_pending_calls, each when flagged, are what
   Py_MakePendingCalls runs (both are no-ops when nothing is flagged);
   PyEval_SaveThread and PyEval_RestoreThread are the GIL drop and take
   sequence, with its exit when another thread is finalising. */
_Static_assert(
    __builtin_types_compatible_p(__typeof__(_PyRuntime.ceval.eval_breaker),
                                 _Py_atomic_int) &&
        sizeof(_PyRuntime.ceval.eval_breaker) == 4,
    "LeJIT: _PyRuntime.ceval.eval_breaker is tested as a 32-bit int");

/* compiled code compares it with 0 as a 32-bit int, at loop heads and
   after calls */
void *
le_eval_breaker_address(void)
{
    return &_PyRuntime.ceval.eval_breaker;
}

/* COMPUTE_EVAL_BREAKER */
static void
le_compute_eval_breaker(PyInterpreterState *interp)
{
    struct _ceval_runtime_state *ceval = &_PyRuntime.ceval;
    (void)interp;
    _Py_atomic_store_relaxed(
        &ceval->eval_breaker,
        _Py_atomic_load_relaxed(&ceval->gil_drop_request) |
            _Py_atomic_load_relaxed(&ceval->signals_pending) |
            _Py_atomic_load_relaxed(&ceval->pending.calls_to_do) |
            ceval->pending.async_exc);
}

/* -1 with an exception set */
int
le_eval_breaker_handler(void)
{
    PyThreadState *tstate = PyThreadState_GET();
    struct _ceval_runtime_state *ceval = &_PyRuntime.ceval;
    if (_Py_atomic_load_relaxed(&ceval->signals_pending) ||
        _Py_atomic_load_relaxed(&ceval->pending.calls_to_do)) {
        /* handle_signals runs only in the main thread of the main
           interpreter, though eval_breaker is set in every thread */
        if ((_Py_atomic_load_relaxed(&ceval->signals_pending) &&
                     PyThread_get_thread_ident() == _PyRuntime.main_thread &&
                     tstate->interp == _PyRuntime.interpreters.main
                 ? le_with_frames_linked(le_pending_calls, NULL)
                 : Py_MakePendingCalls()) < 0)
            return -1;
        /* Py_MakePendingCalls also runs make_pending_calls, which ceval
           runs only when a call is queued: it recomputes eval_breaker
           from the flags, so a signal arriving between its load and its
           store would wait for the next one. Set it again while a signal
           is pending. */
        if (_Py_atomic_load_relaxed(&ceval->signals_pending) &&
            PyThread_get_thread_ident() == _PyRuntime.main_thread &&
            tstate->interp == _PyRuntime.interpreters.main)
            _Py_atomic_store_relaxed(&ceval->eval_breaker, 1);
    }
    if (_Py_atomic_load_relaxed(&ceval->gil_drop_request))
        PyEval_RestoreThread(PyEval_SaveThread());
    if (tstate->async_exc != NULL) {
        PyObject *exc = tstate->async_exc;
        tstate->async_exc = NULL;
        /* UNSIGNAL_ASYNC_EXC(ceval) */
        ceval->pending.async_exc = 0;
        le_compute_eval_breaker(tstate->interp);
        PyErr_SetNone(exc);
        Py_DECREF(exc);
        return -1;
    }
    return 0;
}

static bool
le_events_may_raise(void)
{
    return _Py_atomic_load_relaxed(&_PyRuntime.ceval.signals_pending) ||
           PyThreadState_GET()->async_exc != NULL ||
           le_foreign_call_queued(&_PyRuntime.ceval.pending);
}
#else
/* eval_breaker in _PyRuntime.ceval, and what ceval does when it is set:
   inline at the top of _PyEval_EvalFrameDefault's loop, a signal coming as
   a pending call.
   le_eval_breaker_handler is a copy of that loop top (3.7 Python/ceval.c):
   PyEval_SaveThread and PyEval_RestoreThread are its GIL drop and take
   sequence, with its exit when another thread is finalising. */
_Static_assert(
    __builtin_types_compatible_p(__typeof__(_PyRuntime.ceval.eval_breaker),
                                 _Py_atomic_int) &&
        sizeof(_PyRuntime.ceval.eval_breaker) == 4,
    "LeJIT: _PyRuntime.ceval.eval_breaker is tested as a 32-bit int");

/* compiled code compares it with 0 as a 32-bit int, at loop heads and
   after calls */
void *
le_eval_breaker_address(void)
{
    return &_PyRuntime.ceval.eval_breaker;
}

/* COMPUTE_EVAL_BREAKER() */
static void
le_compute_eval_breaker(PyInterpreterState *interp)
{
    (void)interp;
    _Py_atomic_store_relaxed(
        &_PyRuntime.ceval.eval_breaker,
        _Py_atomic_load_relaxed(&_PyRuntime.ceval.gil_drop_request) |
            _Py_atomic_load_relaxed(&_PyRuntime.ceval.pending.calls_to_do) |
            _PyRuntime.ceval.pending.async_exc);
}

/* -1 with an exception set */
int
le_eval_breaker_handler(void)
{
    PyThreadState *tstate = PyThreadState_GET();
    /* a signal is a pending call: its handler is given the frame. The
       calls run only in the main thread (once there are threads), though
       eval_breaker is set in every thread */
    if (_Py_atomic_load_relaxed(&_PyRuntime.ceval.pending.calls_to_do)) {
        unsigned long main = _PyRuntime.ceval.pending.main_thread;
        if (((main == 0 || PyThread_get_thread_ident() == main) &&
                     le_foreign_call_queued(&_PyRuntime.ceval.pending)
                 ? le_with_frames_linked(le_pending_calls, NULL)
                 : Py_MakePendingCalls()) < 0)
            return -1;
    }
    if (_Py_atomic_load_relaxed(&_PyRuntime.ceval.gil_drop_request))
        PyEval_RestoreThread(PyEval_SaveThread());
    if (tstate->async_exc != NULL) {
        PyObject *exc = tstate->async_exc;
        tstate->async_exc = NULL;
        /* UNSIGNAL_ASYNC_EXC() */
        _PyRuntime.ceval.pending.async_exc = 0;
        le_compute_eval_breaker(tstate->interp);
        PyErr_SetNone(exc);
        Py_DECREF(exc);
        return -1;
    }
    return 0;
}

/* a signal flags the pending calls with none queued for it */
static bool
le_events_may_raise(void)
{
    const struct _pending_calls *p = &_PyRuntime.ceval.pending;
    return PyThreadState_GET()->async_exc != NULL ||
           (_Py_atomic_load_relaxed(&p->calls_to_do) &&
            (p->first == LE_PENDING_END(p) || le_foreign_call_queued(p)));
}
#endif

/* What le_eval_breaker_handler does, where no event flagged may raise:
   1 once done, 0 where one may, which is left for ceval to handle where
   it would; -1 with an exception set. */
int
le_eval_breaker_handle_quiet(void)
{
    if (le_events_may_raise())
        return 0;
    return le_eval_breaker_handler() < 0 ? -1 : 1;
}
#if !LE_HAS_TSTATE_EVAL_BREAKER
/* The same test before the instruction at 'pos' a frame starts or
   resumes at (0 for a new one), for compiled code entered through the eval
   hook (eval_hook.c:LeCode_Run, face_step), but where ceval tests none
   there (le_breaker_skipped_at). A direct call from compiled code tests
   before it (psyfunc.c:psyco_call_pyfunc). -1 with the exception set, for
   the caller to give the frame a traceback entry, as ceval's error path
   would. */
bool
le_eval_breaker_due_at_entry(PyThreadState *ts, PyCodeObject *co, int pos)
{
    (void)ts;
    return _Py_atomic_load_relaxed(
               (_Py_atomic_int *)le_eval_breaker_address()) &&
           !le_breaker_skipped_at(co, pos);
}

int
le_eval_breaker_at_entry(PyThreadState *ts, PyCodeObject *co, int pos)
{
    if (!le_eval_breaker_due_at_entry(ts, co, pos))
        return 0;
    return le_eval_breaker_handler();
}
#endif
/* le_recursion_limit_address, where the limit is internal */
#if LE_HAS_INTERP_RECURSION_LIMIT
/* The recursion limit is the interpreter's ceval.recursion_limit, which
   sys.setrecursionlimit sets. Compiled code compares the depth with it in
   place; its address is the compiling thread's interpreter's, fixed for
   the process as long as LeJIT runs in one interpreter. */
_Static_assert(
    __builtin_types_compatible_p(
        __typeof__(((PyInterpreterState *)0)->ceval.recursion_limit), int),
    "LeJIT: the interpreter's ceval.recursion_limit is read as an int");

int *
le_recursion_limit_address(void)
{
    return &PyThreadState_GET()->interp->ceval.recursion_limit;
}
#else
/* The recursion limit is where LeJIT's build sees it: nothing to give
   here. */
#endif

/* where the interpreter's frame-evaluation function is, which compiled
   code compares with LeJIT's before a direct call
   (mechanisms/tracing.h:le_direct_call_refused) */
_Static_assert(sizeof(((PyInterpreterState *)0)->eval_frame) == 8,
               "LeJIT: the interpreter's eval_frame is read as a word");
const long le_interp_eval_frame_at = offsetof(PyInterpreterState, eval_frame);

/* the interpreter's frame-evaluation function, PEP 523's hook
   (eval_hook.c) */
void *
le_interp_eval_frame(void)
{
    return (void *)PyThreadState_Get()->interp->eval_frame;
}

void
le_set_interp_eval_frame(void *fn)
{
    PyThreadState_Get()->interp->eval_frame = (_PyFrameEvalFunction)fn;
}

#if LE_HAS_DEALLOC_HOOKS
/* The ref tracer's function, where _Py_Dealloc reads it, or NULL. Where
   none is set, _Py_Dealloc only calls tp_dealloc (where it can defer a free
   to the trashcan, for a type the GC doesn't track), which compiled code
   then calls itself (x64/ipyencoding.c:decref_dealloc_calling). The word is
   checked once against PyRefTracer_SetTracer, the old tracer put back
   straight after. */
static int
le_tracer_probe(PyObject *op, PyRefTracerEvent event, void *data)
{
    (void)op;
    (void)event;
    (void)data;
    return 0;
}

void *
le_ref_tracer_word(void)
{
    static int found = 0; /* 1 found, -1 not */
    PyRefTracer *word = &_PyRuntime.ref_tracer.tracer_func;
    if (found == 0) {
        void *data;
        PyRefTracer old = PyRefTracer_GetTracer(&data);
        found = -1;
        if (*word == old &&
            PyRefTracer_SetTracer(le_tracer_probe, NULL) == 0) {
            if (*word == le_tracer_probe)
                found = 1;
            PyRefTracer_SetTracer(old, data);
        }
    }
    return found > 0 ? (void *)word : NULL;
}
#endif

#if LE_HAS_C_STACK_SOFT_LIMIT
#include "internal/pycore_tstate.h"
/* where a thread's C stack limit is (mechanisms/recursion.h) */
const long le_c_stack_soft_limit_at =
    offsetof(_PyThreadStateImpl, c_stack_soft_limit);
/* the top of the stack it measures from (mechanisms/recursion.h:
   le_stack_refused) */
const long le_c_stack_top_at = offsetof(_PyThreadStateImpl, c_stack_top);

#include "internal/pycore_pythonrun.h"
/* A thread's C stack limits set for the stack from 'base' up to 'top', as
   CPython sets them for a thread's own (_Py_InitializeRecursionLimits),
   but with no more than 'room' above the soft limit, with the old ones kept
   in 'saved'; and put back from there (segments.c) */
void
le_c_stack_limits_set(PyThreadState *ts, uintptr_t base, uintptr_t top,
                      long room, uintptr_t saved[3])
{
    _PyThreadStateImpl *t = (_PyThreadStateImpl *)ts;
    uintptr_t soft = base + _PyOS_STACK_MARGIN_BYTES * 2;
    saved[0] = t->c_stack_top;
    saved[1] = t->c_stack_soft_limit;
    saved[2] = t->c_stack_hard_limit;
    if (room < 0)
        room = 0;
    if ((uintptr_t)room < top - soft)
        soft = top - room;
    t->c_stack_top = top;
    t->c_stack_soft_limit = soft;
    t->c_stack_hard_limit = soft - _PyOS_STACK_MARGIN_BYTES;
}

void
le_c_stack_limits_put_back(PyThreadState *ts, const uintptr_t saved[3])
{
    _PyThreadStateImpl *t = (_PyThreadStateImpl *)ts;
    t->c_stack_top = saved[0];
    t->c_stack_soft_limit = saved[1];
    t->c_stack_hard_limit = saved[2];
}
#endif

#if LE_HAS_DEALLOC_DEFERS_TO_TRASHCAN
/* _Py_Dealloc's trashcan test, which compiled code makes itself before it
   frees an object of a type the GC tracks
   (x64/ipyencoding.c:dealloc_testing_margin). The thread's margin is the C
   stack left above its soft limit, in units of 1 << _PyOS_STACK_MARGIN_SHIFT
   bytes: below 2 _Py_Dealloc puts the object on the thread's delete_later
   chain instead of freeing it, and after a free at 4 or more it empties a
   chain left. Compiled code calls _Py_Dealloc below 4, else tp_dealloc,
   then empties a chain left. That is checked once, on first use at
   start-up, against _Py_Dealloc itself: empty lists are freed
   with the soft limit moved to give margins of 1 to 4 (half a unit more,
   as _Py_Dealloc's frame is a little below this one's), then put back.
   Where it doesn't match, or the thread state isn't one move from the
   thread pointer, compiled code calls _Py_Dealloc. */
#if LE_HAS_THREAD_LOCAL_TSTATE && LE_HAS_C_STACK_SOFT_LIMIT
static bool
trashcan_margin_matches(void)
{
    PyThreadState *ts = PyThreadState_Get();
    uintptr_t *soft = (uintptr_t *)((char *)ts + le_c_stack_soft_limit_at);
    uintptr_t saved = *soft, here = (uintptr_t)__builtin_frame_address(0);
    uintptr_t unit = (uintptr_t)1 << _PyOS_STACK_MARGIN_SHIFT;
    PyObject *first = NULL, *list;
    bool ok = ts->delete_later == NULL;
    int margin;
    for (margin = 1; ok && margin <= 4; margin++) {
        list = PyList_New(0);
        if (list == NULL) {
            PyErr_Clear();
            ok = false;
            break;
        }
        if (first == NULL)
            first = list;
        *soft = here - margin * unit - unit / 2;
        Py_DECREF(list);
        *soft = saved;
        /* the first list stays on the chain until the free at 4 */
        ok = ts->delete_later == (margin < 4 ? first : NULL);
    }
    if (ts->delete_later != NULL && first != NULL)
        _PyTrash_thread_destroy_chain(ts);
    return ok;
}
#endif

/* whether compiled code makes the test, and the words it reads: the thread
   state's offset from the thread pointer, its soft limit's and its
   delete_later chain's offsets in it, and the stack above the soft limit
   that is a margin of 4 */
bool
le_trashcan_words(long *tstate_at, long *soft_at, long *chain_at, long *room)
{
#if LE_HAS_THREAD_LOCAL_TSTATE && LE_HAS_C_STACK_SOFT_LIMIT
    static int found = 0; /* 1 matches, -1 not */
    if (found == 0)
        found = le_tstate_thread_offset(tstate_at) && trashcan_margin_matches()
                    ? 1
                    : -1;
    if (found > 0 && le_tstate_thread_offset(tstate_at)) {
        *soft_at = le_c_stack_soft_limit_at;
        *chain_at = offsetof(PyThreadState, delete_later);
        *room = 4L << _PyOS_STACK_MARGIN_SHIFT;
        return true;
    }
#endif
    (void)tstate_at;
    (void)soft_at;
    (void)chain_at;
    (void)room;
    return false;
}
#endif

/* le_gil_release, le_gil_take: what Py_BEGIN_ALLOW_THREADS and
   Py_END_ALLOW_THREADS do (PyEval_SaveThread, PyEval_RestoreThread), for
   compiled code, which has the running thread's state already
   (mechanisms/gil.h). The common case is CPython's own code, copied: the
   thread state's detach and attach (Python/pystate.c), drop_gil and
   take_gil (Python/ceval_gil.c, or ceval_gil.h) and the eval_breaker
   update take_gil ends with. Where each word is comes from features of the
   GIL's layout (tools/features/features.py:gil_per_interpreter and the
   detectors after it) and of eval_breaker's. Everything else is left to
   CPython's own function: the GIL held by another thread, a finalising
   runtime or interpreter, a thread state not as the copy expects it, and
   the builds whose versions of these functions differ (debug,
   free-threaded, statistics, isolated subinterpreters).

   One saving beyond the copy, with the same behaviour: when the GIL is
   free and this thread was its last holder, no thread waits on
   switch_cond (drop_gil waits there only while it is itself the last
   holder, and the take that ended that signalled it), so the switch mutex
   and its signal are skipped. */
#include <errno.h>
#include <pthread.h>
#if defined(Py_DEBUG) || defined(Py_GIL_DISABLED) || defined(Py_STATS) || \
    defined(EXPERIMENTAL_ISOLATED_SUBINTERPRETERS) ||                     \
    !defined(FORCE_SWITCHING)
#define LE_GIL_COPY 0
#else
#define LE_GIL_COPY 1
#endif

#if LE_GIL_COPY
/* relaxed atomics, as CPython's _Py_atomic_*_relaxed: the GIL's words are
   a _Py_atomic_int or _Py_atomic_address (the value alone in a struct), or
   a plain int and pointer */
#define LE_LOAD(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define LE_STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#define LE_INT(field) ((int *)&(field))
#define LE_TSTATE(field) ((PyThreadState **)&(field))
_Static_assert(
    sizeof(((struct _gil_runtime_state *)0)->locked) == sizeof(int) &&
        sizeof(((struct _gil_runtime_state *)0)->last_holder) ==
            sizeof(void *) &&
        __builtin_types_compatible_p(
            __typeof__(((struct _gil_runtime_state *)0)->mutex),
            pthread_mutex_t) &&
        __builtin_types_compatible_p(
            __typeof__(((struct _gil_runtime_state *)0)->cond),
            pthread_cond_t),
    "LeJIT: the GIL is an int, a pointer and pthread's mutex and cond");

#define LE_MUTEX_LOCK(m)                                  \
    do {                                                  \
        if (pthread_mutex_lock(&(m)))                     \
            Py_FatalError("PyMUTEX_LOCK(" #m ") failed"); \
    } while (0)
#define LE_MUTEX_UNLOCK(m)                                  \
    do {                                                    \
        if (pthread_mutex_unlock(&(m)))                     \
            Py_FatalError("PyMUTEX_UNLOCK(" #m ") failed"); \
    } while (0)
#define LE_COND_SIGNAL(c)                                  \
    do {                                                   \
        if (pthread_cond_signal(&(c)))                     \
            Py_FatalError("PyCOND_SIGNAL(" #c ") failed"); \
    } while (0)

#if LE_HAS_GIL_PER_INTERPRETER
#define LE_GIL(ts) ((ts)->interp->ceval.gil)
#else
#define LE_GIL(ts) (&_PyRuntime.ceval.gil)
#endif

/* the word that holds the running thread's state */
#if LE_HAS_THREAD_LOCAL_TSTATE
static long le_gil_tls_offset;
#define LE_CURRENT() ((PyThreadState **)(thread_pointer() + le_gil_tls_offset))
#define LE_INTERP_CURRENT() \
    ((PyInterpreterState **)(thread_pointer() + le_interp_tls_offset))
#else
#define LE_CURRENT() LE_TSTATE(_PyRuntime.gilstate.tstate_current)
#endif

/* tstate_must_exit or _PyThreadState_MustExit can be true: CPython's
   take_gil then ends the thread. Read before the thread state, which can
   be freed memory then where the runtime's finalising thread is the test
   (a daemon thread after Py_Finalize). */
#if LE_HAS_GET_FINALIZING
#define LE_RUNTIME_FINALIZING() \
    (_PyRuntimeState_GetFinalizing(&_PyRuntime) != NULL)
#else
#define LE_RUNTIME_FINALIZING() (_PyRuntime.finalizing != NULL)
#endif
#if LE_HAS_INTERP_GET_FINALIZING
#define LE_FINALIZING(ts)       \
    (LE_RUNTIME_FINALIZING() || \
     _PyInterpreterState_GetFinalizing((ts)->interp))
#else
#define LE_FINALIZING(ts) LE_RUNTIME_FINALIZING()
#endif

/* a GIL drop request, which drop_gil waits on and take_gil resets */
#if LE_HAS_TSTATE_EVAL_BREAKER
#if LE_HAS_TSTATE_HOLDS_GIL
#define LE_HOLDS_GIL(ts) ((ts)->holds_gil)
#else
#define LE_HOLDS_GIL(ts) ((ts)->_status.holds_gil)
#endif
#define le_drop_requested(ts) \
    _Py_eval_breaker_bit_is_set(ts, _PY_GIL_DROP_REQUEST_BIT)
#define le_reset_drop_request(ts) \
    _Py_unset_eval_breaker_bit(ts, _PY_GIL_DROP_REQUEST_BIT)

/* the end of take_gil, update_eval_breaker_for_thread and
   copy_eval_breaker_bits; the main-thread test is _Py_IsMainThread's
   (PyThread_get_thread_ident is pthread_self) */
static inline void
le_gil_taken(PyThreadState *ts)
{
    PyInterpreterState *interp = ts->interp;
    const uintptr_t mask = ~(uintptr_t)_PY_EVAL_EVENTS_MASK;
    uintptr_t from, old;
#if LE_HAS_TSTATE_GIL_REQUESTED
    ts->gil_requested = 0;
#endif
    LE_HOLDS_GIL(ts) = 1;
    le_reset_drop_request(ts);
    if (_Py_atomic_load_int32_relaxed(&interp->ceval.pending.npending))
        _Py_set_eval_breaker_bit(ts, _PY_CALLS_TO_DO_BIT);
    else if ((unsigned long)pthread_self() == _PyRuntime.main_thread &&
             _Py_atomic_load_int32_relaxed(
                 &_PyRuntime.ceval.pending_mainthread.npending))
        _Py_set_eval_breaker_bit(ts, _PY_CALLS_TO_DO_BIT);
    from = _Py_atomic_load_uintptr_relaxed(
               &interp->ceval.instrumentation_version) &
           mask;
    old = _Py_atomic_load_uintptr_relaxed(&ts->eval_breaker);
    if (from != (old & mask)) {
        uintptr_t new_value;
        do {
            new_value = (old & ~mask) | from;
        } while (!_Py_atomic_compare_exchange_uintptr(&ts->eval_breaker, &old,
                                                      new_value));
    }
}
#else
#if LE_HAS_EVAL_BREAKER_GC || LE_HAS_EVAL_FRAME_HANDLE_PENDING
#define LE_CEVAL(ts) (&(ts)->interp->ceval)
#else
#define LE_CEVAL(ts) (&_PyRuntime.ceval)
#endif
#define le_drop_requested(ts) LE_LOAD(LE_INT(LE_CEVAL(ts)->gil_drop_request))

/* RESET_GIL_DROP_REQUEST */
static inline void
le_reset_drop_request(PyThreadState *ts)
{
    LE_STORE(LE_INT(LE_CEVAL(ts)->gil_drop_request), 0);
    le_compute_eval_breaker(ts->interp);
}

/* the end of take_gil */
static inline void
le_gil_taken(PyThreadState *ts)
{
    if (le_drop_requested(ts))
        le_reset_drop_request(ts);
#if LE_HAS_EVAL_BREAKER_GC || LE_HAS_EVAL_FRAME_HANDLE_PENDING
    /* where eval_breaker is the interpreter's, take_gil recomputes it
       always, for a signal another thread couldn't handle */
    else
        le_compute_eval_breaker(ts->interp);
#endif
    if (ts->async_exc != NULL) {
        /* SIGNAL_ASYNC_EXC */
        LE_CEVAL(ts)->pending.async_exc = 1;
        LE_STORE(LE_INT(LE_CEVAL(ts)->eval_breaker), 1);
    }
}
#endif

/* PyEval_SaveThread, for the running thread's state */
static void
le_gil_release(PyThreadState *ts)
{
    struct _gil_runtime_state *gil = LE_GIL(ts);
    le_thread_gil_released();
#if LE_HAS_TSTATE_ATTACH
    if (ts->critical_section != 0) {
        PyEval_SaveThread();
        return;
    }
#endif
    /* the detach: tstate_deactivate, tstate_set_detached,
       current_fast_clear, or _PyThreadState_Swap(NULL) */
#if LE_HAS_TSTATE_STATUS
    ts->_status.active = 0;
#endif
#if LE_HAS_TSTATE_ATTACH
    ts->state = _Py_THREAD_DETACHED;
#endif
    LE_STORE(LE_CURRENT(), NULL);
#if LE_HAS_THREAD_LOCAL_TSTATE
    if (le_interp_tls_offset != 0)
        LE_STORE(LE_INTERP_CURRENT(), NULL);
#endif
    /* drop_gil */
    if (!LE_LOAD(LE_INT(gil->locked)))
        Py_FatalError("drop_gil: GIL is not locked");
    LE_STORE(LE_TSTATE(gil->last_holder), ts);
    LE_MUTEX_LOCK(gil->mutex);
    LE_STORE(LE_INT(gil->locked), 0);
#if LE_HAS_TSTATE_EVAL_BREAKER
    LE_HOLDS_GIL(ts) = 0;
#endif
#if LE_HAS_TSTATE_GIL_REQUESTED
    ts->gil_requested = 0;
#endif
    LE_COND_SIGNAL(gil->cond);
    LE_MUTEX_UNLOCK(gil->mutex);
    if (le_drop_requested(ts)) {
        LE_MUTEX_LOCK(gil->switch_mutex);
        if (LE_LOAD(LE_TSTATE(gil->last_holder)) == ts) {
            le_reset_drop_request(ts);
            if (pthread_cond_wait(&gil->switch_cond, &gil->switch_mutex))
                Py_FatalError("PyCOND_WAIT(gil->switch_cond) failed");
        }
        LE_MUTEX_UNLOCK(gil->switch_mutex);
    }
}

/* PyEval_RestoreThread of the running thread's state */
static void
le_gil_take(PyThreadState *ts)
{
    int err = errno;
    struct _gil_runtime_state *gil;
    if (LE_FINALIZING(ts) || LE_LOAD(LE_CURRENT()) != NULL)
        goto cpython;
#if LE_HAS_TSTATE_STATUS
    if (!ts->_status.bound_gilstate)
        goto cpython;
#endif
#if LE_HAS_TSTATE_ATTACH
    if (LE_LOAD(&ts->state) != _Py_THREAD_DETACHED ||
        ts->critical_section != 0)
        goto cpython;
#endif
#if LE_HAS_C_STACK_SOFT_LIMIT
    /* _PyThreadState_Attach sets the limits up the first time */
    if (((_PyThreadStateImpl *)ts)->c_stack_hard_limit == 0)
        goto cpython;
#endif
    /* take_gil, when the GIL is free */
    gil = LE_GIL(ts);
    LE_MUTEX_LOCK(gil->mutex);
    if (LE_LOAD(LE_INT(gil->locked))) {
        LE_MUTEX_UNLOCK(gil->mutex);
        goto cpython;
    }
#if LE_HAS_TSTATE_GIL_REQUESTED
    ts->gil_requested = 1;
#endif
    /* the GIL is free and its mutex held, so last_holder is stable */
    if (LE_LOAD(LE_TSTATE(gil->last_holder)) == ts)
        LE_STORE(LE_INT(gil->locked), 1);
    else {
        LE_MUTEX_LOCK(gil->switch_mutex);
        LE_STORE(LE_INT(gil->locked), 1);
        LE_STORE(LE_TSTATE(gil->last_holder), ts);
        ++gil->switch_number;
        LE_COND_SIGNAL(gil->switch_cond);
        LE_MUTEX_UNLOCK(gil->switch_mutex);
    }
    if (LE_FINALIZING(ts)) {
        /* finalisation began meanwhile: the GIL given back, CPython's
           take_gil ends the thread */
        LE_STORE(LE_INT(gil->locked), 0);
#if LE_HAS_TSTATE_GIL_REQUESTED
        ts->gil_requested = 0;
#endif
        LE_COND_SIGNAL(gil->cond);
        LE_MUTEX_UNLOCK(gil->mutex);
        goto cpython;
    }
    le_gil_taken(ts);
    LE_MUTEX_UNLOCK(gil->mutex);
    errno = err;
    /* the attach: current_fast_set, tstate_activate, tstate_try_attach, or
       _PyThreadState_Swap(ts) */
    LE_STORE(LE_CURRENT(), ts);
#if LE_HAS_THREAD_LOCAL_TSTATE
    if (le_interp_tls_offset != 0)
        LE_STORE(LE_INTERP_CURRENT(), ts->interp);
#endif
#if LE_HAS_TSTATE_STATUS
    ts->_status.active = 1;
#endif
#if LE_HAS_TSTATE_ATTACH
    ts->state = _Py_THREAD_ATTACHED;
#endif
    le_thread_gil_taken();
    return;
cpython:
    errno = err;
    PyEval_RestoreThread(ts);
    le_thread_gil_taken();
}
#endif

static void
le_gil_release_cpython(PyThreadState *ts)
{
    (void)ts;
    le_thread_gil_released();
    PyEval_SaveThread();
}

static void
le_gil_take_cpython(PyThreadState *ts)
{
    PyEval_RestoreThread(ts);
    le_thread_gil_taken();
}

/* the functions compiled code calls to release the GIL and take it back,
   each given the running thread's state (mechanisms/gil.h) */
void
le_gil_calls(void **release, void **take)
{
#if LE_GIL_COPY
#if LE_HAS_THREAD_LOCAL_TSTATE
    if (le_tstate_thread_offset(&le_gil_tls_offset) &&
        le_interp_tls_offset != -1)
#endif
    {
        *release = (void *)le_gil_release;
        *take = (void *)le_gil_take;
        return;
    }
#endif
    *release = (void *)le_gil_release_cpython;
    *take = (void *)le_gil_take_cpython;
}

/* le_float_free_list, le_int_free_list. The description is read from the
   struct that holds the list (the LE_HAS_ features below), then checked
   once against CPython's own functions: every object popped while the list
   is emptied is its head, with a refcount word of 1, its type and (an int)
   its tag; every object freed while it fills is pushed, linked to the head
   before, until a free leaves it alone, which gives the most it keeps; the
   next object made is the last pushed. While a tracer is set, which would
   see those objects, the check waits for a later call, and compiled code
   calls CPython. A debug, statistics or free-threaded build, a list no
   header describes, or any mismatch, and compiled code calls CPython. */
#if LE_HAS_NEW_REFERENCE_TRACEMALLOC
#include "internal/pycore_pymem.h" /* _Py_tracemalloc_config */
#endif

bool
le_new_reference_watchers(const int **tracing, void **tracer)
{
#if defined(Py_REF_DEBUG) || defined(Py_TRACE_REFS)
    (void)tracing;
    (void)tracer;
    return false;
#else
#if LE_HAS_NEW_REFERENCE_TRACEMALLOC
    *tracing = &_Py_tracemalloc_config.tracing;
#elif LE_HAS_NEW_REFERENCE_TRACEMALLOC_RUNTIME
    *tracing = &_PyRuntime.tracemalloc.config.tracing;
#else
    *tracing = NULL;
#endif
    *tracer = NULL;
#if LE_HAS_NEW_REFERENCE_TRACED
#if LE_HAS_DEALLOC_HOOKS
    *tracer = le_ref_tracer_word();
#endif
    if (*tracer == NULL)
        return false;
#endif
    return true;
#endif
}

bool
le_float_reusable(PyObject *o)
{
    const int *tracing;
    void *tracer;
    return o != NULL && Py_TYPE(o) == &PyFloat_Type &&
           *(Py_ssize_t *)o == 1 &&
           le_new_reference_watchers(&tracing, &tracer) &&
           (tracing == NULL || *tracing == 0) &&
           (tracer == NULL || *(void **)tracer == NULL);
}

#if (LE_HAS_FLOAT_STATE || LE_HAS_FLOAT_FREELIST_ITEMS || \
     LE_HAS_FREELIST_GENERIC) &&                          \
    !defined(Py_REF_DEBUG) && !defined(Py_TRACE_REFS) &&  \
    !defined(Py_STATS) && !defined(Py_GIL_DISABLED)
#define FREE_LIST_CHECKED 512 /* objects, more than any list keeps */

static Py_ssize_t
free_list_count(const le_free_list_t *fl, char *interp)
{
    if (fl->count_is_int)
        return *(int *)(interp + fl->count_at);
    return *(Py_ssize_t *)(interp + fl->count_at);
}

/* what an object just made by 'make' must be: refcount word 1, the list's
   type, and an int's tag that of one positive digit */
static bool
free_list_made(const le_free_list_t *fl, PyObject *made)
{
    return *(Py_ssize_t *)made == 1 && Py_TYPE(made) == fl->type &&
           (fl->tag_at < 0 || *(uintptr_t *)((char *)made + fl->tag_at) == 8);
}

static bool
free_list_matches(le_free_list_t *fl, PyObject *(*make)(void))
{
    char *interp = (char *)PyThreadState_Get()->interp;
    void **head = (void **)(interp + fl->head_at);
    PyObject *made[FREE_LIST_CHECKED];
    void *before;
    Py_ssize_t count;
    int n = 0, most = -1;
    bool ok = true;
    while (ok && n < FREE_LIST_CHECKED) {
        before = *head;
        count = free_list_count(fl, interp);
        made[n] = make();
        if (made[n] == NULL) {
            PyErr_Clear();
            ok = false;
            break;
        }
        if (before != NULL)
            ok = made[n] == before && free_list_count(fl, interp) == count - 1;
        ok = ok && free_list_made(fl, made[n]);
        n++;
    }
    while (n > 0) {
        PyObject *f = made[--n];
        before = *head;
        count = free_list_count(fl, interp);
        Py_DECREF(f);
        if (most < 0 && free_list_count(fl, interp) == count + 1)
            ok = ok && *head == (void *)f &&
                 *(void **)((char *)f + fl->link_at) == before;
        else if (free_list_count(fl, interp) == count && *head == before) {
            if (most < 0)
                most = (int)count;
        }
        else
            ok = false;
    }
    if (ok && most > 0) {
        PyObject *f;
        before = *head;
        f = make();
        ok = f != NULL && (void *)f == before && free_list_made(fl, f);
        Py_XDECREF(f);
        PyErr_Clear();
    }
    fl->most = most;
    return ok && 0 < most && most < 128;
}

/* where every list's thread state, interpreter and tracers are; false
   where compiled code can't find them */
static bool
free_list_reached(le_free_list_t *fl)
{
#if LE_HAS_THREAD_LOCAL_TSTATE
    if (!le_tstate_thread_offset(&fl->tstate_at))
        return false;
    fl->tstate_word = NULL;
#else
    fl->tstate_at = 0;
    fl->tstate_word = le_tstate_current_address();
#endif
    fl->interp_at = offsetof(PyThreadState, interp);
    return le_new_reference_watchers(&fl->tracing, &fl->tracer);
}

/* 1 where the list matches, -1 where not, 0 while a tracer is set (the
   check waits for a later call) */
static int
free_list_found(le_free_list_t *fl, PyObject *(*make)(void))
{
    if ((fl->tracing != NULL && *fl->tracing) ||
        (fl->tracer != NULL && *(void **)fl->tracer != NULL))
        return 0;
    return free_list_matches(fl, make) ? 1 : -1;
}

static PyObject *
float_made(void)
{
    return PyFloat_FromDouble(0.5);
}

const le_free_list_t *
le_float_free_list(void)
{
    static le_free_list_t fl;
    static int found = 0; /* 1 matches, -1 not */
    if (found != 0)
        return found > 0 ? &fl : NULL;
    if (!free_list_reached(&fl)) {
        found = -1;
        return NULL;
    }
#if LE_HAS_FREELIST_GENERIC
    fl.head_at =
        offsetof(PyInterpreterState, object_state.freelists.floats.freelist);
    fl.count_at =
        offsetof(PyInterpreterState, object_state.freelists.floats.size);
    fl.count_is_int = false;
    fl.link_at = 0;
#elif LE_HAS_FLOAT_FREELIST_ITEMS
    fl.head_at =
        offsetof(PyInterpreterState, object_state.freelists.floats.items);
    fl.count_at =
        offsetof(PyInterpreterState, object_state.freelists.floats.numfree);
    fl.count_is_int = true;
    fl.link_at = offsetof(PyObject, ob_type);
#else
    fl.head_at = offsetof(PyInterpreterState, float_state.free_list);
    fl.count_at = offsetof(PyInterpreterState, float_state.numfree);
    fl.count_is_int = true;
    fl.link_at = offsetof(PyObject, ob_type);
#endif
    fl.type = &PyFloat_Type;
    fl.tag_at = -1;
    found = free_list_found(&fl, float_made);
    return found > 0 ? &fl : NULL;
}

#if LE_HAS_INT_FREE_LIST
/* a medium int, past any small-int cache (3.15's ends at 1024) */
static PyObject *
int_made(void)
{
    return PyLong_FromLong(1 << 20);
}

const le_free_list_t *
le_int_free_list(void)
{
    static le_free_list_t fl;
    static int found = 0; /* 1 matches, -1 not */
    if (found != 0)
        return found > 0 ? &fl : NULL;
    if (!free_list_reached(&fl)) {
        found = -1;
        return NULL;
    }
    fl.head_at =
        offsetof(PyInterpreterState, object_state.freelists.ints.freelist);
    fl.count_at =
        offsetof(PyInterpreterState, object_state.freelists.ints.size);
    fl.count_is_int = false;
    fl.link_at = 0;
    fl.type = &PyLong_Type;
    fl.tag_at = offsetof(PyLongObject, long_value.lv_tag);
    found = free_list_found(&fl, int_made);
    return found > 0 ? &fl : NULL;
}
#else
const le_free_list_t *
le_int_free_list(void)
{
    return NULL;
}
#endif
#else
const le_free_list_t *
le_float_free_list(void)
{
    return NULL;
}

const le_free_list_t *
le_int_free_list(void)
{
    return NULL;
}
#endif

/* what _PyObject_GC_NewVar(tp, nitems) (or _PyObject_GC_New(tp), for no
   items) asks PyObject_Malloc for, and in *presize how far into that
   memory the object starts */
size_t
le_gc_alloc_size(PyTypeObject *tp, Py_ssize_t nitems, size_t *presize)
{
#ifdef Py_TPFLAGS_MANAGED_DICT
    *presize = _PyType_PreHeaderSize(tp);
#else
    *presize = sizeof(PyGC_Head);
#endif
    return *presize + _PyObject_VAR_SIZE(tp, nitems);
}

void *
le_untracked_gc_alloc(size_t size)
{
    PyGC_Head *gc = PyMem_Malloc(sizeof(PyGC_Head) + size);
    if (gc == NULL)
        return NULL;
    memset(gc, 0, sizeof(PyGC_Head));
#ifdef _PyGC_REFS_UNTRACKED
    _PyGCHead_SET_REFS(gc, _PyGC_REFS_UNTRACKED);
#endif
    return gc + 1;
}

void
le_untracked_gc_free(void *op)
{
    PyMem_Free((PyGC_Head *)op - 1);
}

/* what tp_alloc(tp, 0) asks PyObject_Malloc for, as PyType_GenericAlloc
   works it out for a GC type with no items, and in *presize how far into
   that memory the object starts */
size_t
le_instance_alloc_size(PyTypeObject *tp, size_t *presize)
{
    size_t size = _PyObject_VAR_SIZE(tp, 1);
#ifdef Py_TPFLAGS_MANAGED_DICT
    *presize = _PyType_PreHeaderSize(tp);
#else
    *presize = sizeof(PyGC_Head);
#endif
#ifdef Py_TPFLAGS_INLINE_VALUES
    if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES)
        size += _PyInlineValuesSize(tp);
#endif
    return *presize + size;
}

int
le_pending_call_add(int (*func)(void *), void *arg)
{
#if LE_HAS_PENDING_FINISHING
    if (_PyRuntime.ceval.pending.finishing)
        return -1;
#endif
    return Py_AddPendingCall(func, arg);
}
