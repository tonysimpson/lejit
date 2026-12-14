/* What Python/pyruntime.c gives the rest of LeJIT, and the few things it
   takes from it. pyruntime.c is built with Py_BUILD_CORE, so it can't
   include psyco.h: this header uses only CPython's public headers. */
#ifndef _PYRUNTIME_H
#define _PYRUNTIME_H

#include <Python.h>
#include <frameobject.h>
#include <stdbool.h>
#include <stdint.h>
#include "le_features_gen.h"

#if LE_HAS_CTYPES_CALL_AUDITED
/* the two words PySys_Audit tests for a hook (Modules/pctypes.c) */
extern bool
le_audit_hook_words(void **runtime_head, void **interp_hooks);
#endif

#if LE_HAS_THREAD_LOCAL_TSTATE
/* the running thread's state's offset from the thread pointer, where it is
   one for every thread (mechanisms/tstate.h) */
extern bool
le_tstate_thread_offset(long *offset);
/* that offset once le_tstate_thread_offset has found it, else 0 */
extern long le_tstate_at;
/* the running thread's state, in one move from the thread pointer where
   le_tstate_at is known: PyThreadState_GET() is a call of libpython's,
   which reaches its own thread-local through __tls_get_addr */
static inline PyThreadState *
le_tstate_here(void)
{
    PyThreadState *ts;
    if (__builtin_expect(le_tstate_at == 0, 0))
        return PyThreadState_GET();
    __asm__("mov %%fs:(%1), %0" : "=r"(ts) : "r"(le_tstate_at));
    return ts;
}
#else
#define le_tstate_here() PyThreadState_GET()
/* the word that holds the running thread's state (mechanisms/tstate.h) */
extern void *
le_tstate_current_address(void);
#endif

#if LE_HAS_MONITORING
/* sys.monitoring's state, as compiled code tests it (mechanisms/tracing.h) */
extern uint64_t le_quiet_version;
extern const void *
le_monitoring_version_address(void);
extern const long le_monitors_tools_at, le_monitors_tools_size;
extern int
le_monitoring_on(PyThreadState *ts);
extern int
le_code_monitored(PyCodeObject *co);
extern int
le_tracing_recheck(PyCodeObject *co);
/* the callables sys.monitoring.register_callback keeps in the running
   interpreter, a row of *nevents for each of the *ntools tools a user can
   have */
extern PyObject **
le_monitoring_callables(int *ntools, int *nevents);
#if ALL_CHECKS
extern long le_stat_tracing_rechecks;
#endif
#endif

#if LE_HAS_OPCODE_LOAD_COMMON_CONSTANT
extern PyObject *
le_common_constant(int i);
#endif

/* whether something sees what CPython's collector finds: gc.callbacks,
   or a debug flag (gc.DEBUG_SAVEALL keeps it, the others print it) */
extern bool
le_gc_seen(void);
/* while the collector looks at an object it collects: whether it
   collects every generation */
extern bool
le_gc_collecting_all(void);
#if !LE_HAS_TSTATE_EVAL_BREAKER && !LE_HAS_EVAL_BREAKER_GC
/* the flag CPython's collector sets while it collects, which keeps the
   collections an allocation would start from starting */
extern int *
le_gc_collecting(void);
#endif

#if LE_HAS_EVAL_FRAME_POPS
/* the object the GC tracked last, or NULL */
extern PyObject *
le_gc_youngest(PyThreadState *ts);
#endif
/* PyFrame_New, with no function watcher told of the function it makes */
extern PyFrameObject *
le_pyframe_new_by_cpython(PyThreadState *ts, PyCodeObject *co,
                          PyObject *globals);

/* Py_AddPendingCall, but -1 with nothing printed where CPython refuses
   new calls at shutdown, printing an error, before Py_IsFinalizing is
   true */
extern int
le_pending_call_add(int (*func)(void *), void *arg);

/* ceval's eval_breaker: the handler compiled code calls when it is set,
   the same where no event flagged may raise, the test at a frame's entry, and
   where it is when that is fixed for the process */
extern int
le_eval_breaker_handler(void);
extern int
le_eval_breaker_handle_quiet(void);
/* whether le_eval_breaker_at_entry would run the handler */
extern bool
le_eval_breaker_due_at_entry(PyThreadState *ts, PyCodeObject *co, int pos);
extern int
le_eval_breaker_at_entry(PyThreadState *ts, PyCodeObject *co, int pos);
/* whether ceval tests no eval_breaker where a frame of 'co' starts or
   resumes at 'pos' */
extern bool
le_breaker_skipped_at(PyCodeObject *co, int pos);
#if !LE_HAS_TSTATE_EVAL_BREAKER
extern void *
le_eval_breaker_address(void);
#endif

#if LE_HAS_INTERP_RECURSION_LIMIT
extern int *
le_recursion_limit_address(void);
#endif

/* the interpreter's frame-evaluation function, PEP 523's hook */
extern const long le_interp_eval_frame_at;
extern void *
le_interp_eval_frame(void);
extern void
le_set_interp_eval_frame(void *fn);

#if LE_HAS_DEALLOC_HOOKS
extern void *
le_ref_tracer_word(void);
#endif

#if LE_HAS_C_STACK_SOFT_LIMIT
extern const long le_c_stack_soft_limit_at;
extern const long le_c_stack_top_at;
extern void
le_c_stack_limits_set(PyThreadState *ts, uintptr_t base, uintptr_t top,
                      long room, uintptr_t saved[3]);
extern void
le_c_stack_limits_put_back(PyThreadState *ts, const uintptr_t saved[3]);
#endif

#if LE_HAS_DEALLOC_DEFERS_TO_TRASHCAN
extern bool
le_trashcan_words(long *tstate_at, long *soft_at, long *chain_at, long *room);
#endif

/* A free list of CPython's that compiled code pops and pushes as CPython
   does: floats as PyFloat_FromDouble and _PyFloat_ExactDealloc, compact
   ints as _PyLong_FromMedium and _PyLong_ExactDealloc
   (x64/ipyencoding.c:psyco_float_from_double, psyco_long_from_word,
   psyco_box_push): where the running interpreter's list is, from the
   thread pointer, and what those functions test besides */
typedef struct {
    long tstate_at;     /* the thread state, from the thread pointer, */
    void *tstate_word;  /* or in this word, where it is not NULL */
    long interp_at;     /* the interpreter, in the thread state */
    long head_at;       /* the first free object, in the interpreter */
    long count_at;      /* how many are free, in the interpreter */
    bool count_is_int;  /* that count is an int, else a Py_ssize_t */
    int most;           /* the most the list keeps */
    long link_at;       /* where a free object holds the next one */
    PyTypeObject *type; /* the exact type of its objects */
    long tag_at; /* an int's lv_tag, pushed only below 16 (compact), or -1 */
    const int *tracing; /* tracemalloc's flag a pop tests, or NULL */
    void *tracer; /* the ref tracer's word a pop and push test, or NULL */
} le_free_list_t;

/* What making an object's first reference tells besides its count, for
   compiled code that does it itself: tracemalloc's flag in *tracing and
   the ref tracer's word in *tracer, each NULL where CPython has none (as
   le_free_list_t's); false where compiled code can't test them, or CPython
   counts or lists every object (a debug build) */
extern bool
le_new_reference_watchers(const int **tracing, void **tracer);

/* whether C code may write a new value into float o (or NULL), which it
   is about to replace, as compiled code does
   (x64/ipyencoding.c:psyco_float_from_double): an exact float nothing
   else holds, while nothing watches new references */
extern bool
le_float_reusable(PyObject *o);

/* the float list, or NULL where compiled code calls CPython */
extern const le_free_list_t *
le_float_free_list(void);

/* the int list, or NULL where compiled code calls CPython (CPython has
   none, or it doesn't match) */
extern const le_free_list_t *
le_int_free_list(void);

/* the functions compiled code calls to release the GIL and take it back
   (mechanisms/gil.h) */
extern void
le_gil_calls(void **release, void **take);
/* the GIL released by compiled code's call of the first, which
   current_frame finds: a copy of the call kept for walks from other
   threads (threadstate.h:released_call), as the call returns before the
   GIL is taken back; and taken back by this thread (threadstate.c) */
extern void
le_thread_gil_released(void);
extern void
le_thread_gil_taken(void);

/* what _PyObject_GC_NewVar(tp, nitems) asks PyObject_Malloc for, and in
 *presize how far into it the object starts */
extern size_t
le_gc_alloc_size(PyTypeObject *tp, Py_ssize_t nitems, size_t *presize);

/* 'size' bytes from PyMem_Malloc for a GC object that is never tracked,
   after a PyGC_Head that says so; NULL if out of memory */
extern void *
le_untracked_gc_alloc(size_t size);
extern void
le_untracked_gc_free(void *op);

/* what tp_alloc(tp, 0) asks PyObject_Malloc for, for a GC type with no
   items, and in *presize how far into it the object starts */
extern size_t
le_instance_alloc_size(PyTypeObject *tp, size_t *presize);

/* What pyruntime.c takes from the rest of LeJIT. */
#ifdef PyFrameLocalsProxy_Check
/* how many compiled frames' locals are their frame objects' now
   (frames.c:expose); compiled code tests it with tracing */
extern int psyco_frames_exposed;
#endif
/* fn(arg) with the thread's frames as Python sees them linked and current
   (frames.c), for signal handlers, which are given the current frame */
extern int
le_with_frames_linked(int (*fn)(void *), void *arg);
/* whether a pending call is one LeJIT queued itself (codemanager.c) */
extern bool
le_pending_is_own(int (*func)(void *));

#endif /* _PYRUNTIME_H */
