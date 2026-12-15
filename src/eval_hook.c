#include "eval_hook.h"
#include "generators.h"
#include "Python/frames.h"
#include "Python/genreal.h"
#include "psyfunc.h"
#include "Python/pyruntime.h"
#include "bytecode.h"
#include "processor.h"
#include "codegen.h"
#include "codemanager.h"
#include "mergepoints.h"
#include "Python/pycompiler.h"
#include "Objects/punicodeobject.h"
#include "x64/ipatch.h"
#include "segments.h"
#include "Python/settings.h"
#include <sys/mman.h>
#include <unistd.h>
#include <Python.h>
/* how CPython's frames, tracing flag and recursion count are reached */
#include "mechanisms/frames.h"
#include "mechanisms/tracing.h"
#include "mechanisms/recursion.h"
#include "mechanisms/store_gc.h"
#include "initialize.h"

/* exported by CPython, declared in its internal headers where it has them */
PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyObject *);

#if LE_HAS_TSTATE_EVAL_BREAKER
/* whether an event is flagged for the thread: its eval_breaker's low byte
   (pyruntime.c:le_eval_breaker_handler) */
static inline int
le_eval_breaker_pending(PyThreadState *ts)
{
    return (_Py_atomic_load_uintptr_relaxed(&ts->eval_breaker) & 0xff) != 0;
}
#else
#define le_eval_breaker_pending(ts) (*(int *)le_eval_breaker_address() != 0)
#endif

#if LE_HAS_EVAL_FRAME_POPS
/* the exception le_frame_finish ends a frame with when it has a result
   (le_entry_install makes it) */
static PyObject *frame_done;
#endif

#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
DEFINEVAR PyObject *le_ex_callee = NULL;
#endif

#if LE_HAS_FRAME_STACKREFS
/* compiled code runs on the words as objects, which the frame holds: a
   tagged word is the object less its tag bit. Up to this many are copied
   into a fixed array (the glue copies them on to the machine stack), more
   into one sized for them, out of line. */
#define LE_RUN_FEW_WORDS 16

static __attribute__((noinline)) PyObject *
run_on_many_words(CodeBufferObject *codebuf, le_frame_t *f, int n,
                  FrameRuntime *fr)
{
    PyObject *args[n];
    int k;
    for (k = 0; k < n; k++) args[k] = LE_FRAME_WORD(f, k);
    return psyco_processor_run(codebuf, (long *)args, fr, f, NULL);
}

static inline PyObject *
run_on_words(CodeBufferObject *codebuf, le_frame_t *f, FrameRuntime *fr)
{
    PyObject *args[LE_RUN_FEW_WORDS];
    int k, n = RUN_ARGC(codebuf);
    if (n > LE_RUN_FEW_WORDS)
        return run_on_many_words(codebuf, f, n, fr);
    for (k = 0; k < n; k++) args[k] = LE_FRAME_WORD(f, k);
    return psyco_processor_run(codebuf, (long *)args, fr, f, NULL);
}
#else
#define run_on_words(codebuf, f, fr) \
    psyco_processor_run(codebuf, (long *)le_frame_args(f), fr, f, NULL)
#endif

/* A run of compiled code from C on the real frame 'f' starts: as ceval, the
   frame is the current one while its code runs, so that sys._getframe, frames
   made by calls from here (their f_back) and pvisitframes() see it, and it is
   executing, so that frame.clear() (traceback.clear_frames, unittest's
   assertRaises) refuses to clear it, since the compiled code borrows the cells
   and arguments in f_localsplus. The depth is counted already. */
static inline void
run_enter(PyThreadState *tstate, FrameRuntime *fr, le_frame_t *f)
{
    psyco_frame_start_register(fr, tstate);
    le_frame_push(tstate, f);
    le_frame_set_executing(f, 1);
}

/* ceval ran the real frame of the run 'fr' on and popped it (frames.c:
   resume_eval), which left the run with no frame */
static inline bool
run_popped(const FrameRuntime *fr)
{
#if LE_HAS_EVAL_FRAME_POPS
    return fr->popped;
#else
    return false;
#endif
}

/* A run ends: if it has a real frame 'f' (it isn't frameless),
   now no longer executing, the frame out of that one is the current one
   again; the depth counted for the run is given back, as 'depth' says. */
static inline void
run_leave(PyThreadState *tstate, le_depth_t *depth, le_frame_t *f)
{
    if (f != NULL)
        le_frame_set_current(tstate, le_frame_back(f));
    le_depth_leave(tstate, depth);
}

/* 'tstate' is the thread's, which the hook is given */
static PyObject *
LeCode_Run(PyThreadState *tstate, PyObject *codebuf, le_frame_t *f)
{
    /* the run's compiled frames are found from its entry glue once the
       code starts (frames.c, "Walks") */
    FrameRuntime fr;
    le_depth_t depth;
    PyObject *result;
    bool popped, untested = false;

    /* ceval counts the depth on entering every frame */
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
    if (le_ex_callee != NULL && le_ex_callee == LE_FRAME_FUNCOBJ(f)) {
        le_ex_callee = NULL;
        untested = true;
    }
#endif
    if (le_depth_enter(tstate, &depth, untested))
        return le_frame_finish(tstate, f, NULL, frame_done);
    run_enter(tstate, &fr, f);
    /* ceval's eval_breaker test at the start */
    if (le_frame_start(f) < 0 ||
        le_eval_breaker_at_entry(tstate, le_frame_code(f), 0) < 0) {
        PyTraceBack_Here(le_frame_object(f));
        result = NULL;
    }
    else {
        result = run_on_words((CodeBufferObject *)codebuf, f, &fr);
    }
    /* ceval may have run it on to its end */
    popped = run_popped(&fr);
    if (!popped)
        le_frame_set_executing(f, 0);
    run_leave(tstate, &depth, popped ? NULL : f);
    if (popped)
        return result;
    if (result == NULL)
        psyco_traceback_left(tstate, le_frame_code(f), le_frame_back(f));
#if LE_HAS_EVAL_FRAME_POPS
    /* before le_frame_finish pops it */
    if (le_frame_outlives(f) != NULL)
        psyco_frame_returned(f);
#endif
    return le_frame_finish(tstate, f, result, frame_done);
}

/* A call of 'func' from C run with no real frame: its compiled entry
   'codebuf' (le_function_entry), whose code's record is 'x', runs on
   'args', its 'nwords' words (RUN_ARGC), which the run holds a reference
   to, as a frame does: a caller may pass one only the call keeps alive
   (ceval's WITH_EXCEPT_START, the traceback), and the frame has a view
   only when asked (frames.c:kept_frame). Where 'owned', the caller gives
   the run its references to them instead; where not 'objects', they are
   words the caller keeps that are no objects (a block's address), which
   it neither holds nor lets go of. It holds 'func' too, as a
   frame holds its code: a caller may lend one only a dict keeps, which
   the call may change (a module's __getattr__ deleting itself). The
   caller has bound the arguments, made the cells and copied the free
   variables' (frameless_cells_run), and made the tests a frame would: no
   tracing, not a generator's code, and, unless 'breaker', no event
   flagged for the eval_breaker. As ceval, the
   depth is counted at the start. The glue is called here, but for a
   thread not yet listed or a call made with the GIL released, which
   psyco_processor_run handles. */
static inline __attribute__((always_inline)) PyObject *
frameless_run(PyThreadState *tstate, CodeBufferObject *codebuf,
              le_code_extra_t *x, PyFunctionObject *func,
              PyObject *const *args, int nwords, bool breaker, bool owned,
              bool objects)
{
    FrameRuntime fr;
    le_depth_t depth;
    le_thread_state *t;
    PyObject *result;
    le_frame_t *chain;
    int i;
    extra_assert(RUN_ARGC(codebuf) == nwords);
    if (le_depth_enter(tstate, &depth, false)) {
        if (owned && objects)
            for (i = 0; i < nwords; i++) Py_XDECREF(args[i]);
        return NULL;
    }
    Py_INCREF(func);
    if (!owned && objects)
        for (i = 0; i < nwords; i++) Py_XINCREF(args[i]);
    psyco_frame_start_register(&fr, tstate);
    if (breaker && le_eval_breaker_at_entry(
                       tstate, (PyCodeObject *)func->func_code, 0) < 0) {
        PyFrameObject *f = psyco_frameless_frame(func);
        PyTraceBack_Here(f);
        Py_DECREF(f);
        result = NULL;
    }
    else {
        chain = psyco_complete_frame(le_frame_current(tstate));
        t = le_thread_state_get();
        if (__builtin_expect(t->tstate != tstate || t->released_call[1] != 0,
                             0))
            result =
                psyco_processor_run(codebuf, (long *)args, &fr, chain, func);
        else {
            result = le_glue_run_words(codebuf, (long *)args, nwords, &fr,
                                       chain, func);
            if (result == (PyObject *)1)
                result = le_return_from_c(x, result);
        }
    }
    run_leave(tstate, &depth, NULL);
    if (result == NULL)
        psyco_traceback_left(tstate, (PyCodeObject *)func->func_code,
                             le_frame_current(tstate));
    if (objects)
        for (i = 0; i < nwords; i++) Py_XDECREF(args[i]);
    Py_DECREF(func);
    return result;
}

/* frameless_run, the eval_breaker tested at the start, as ceval does */
DEFINEFN PyObject *
le_run_frameless(PyThreadState *tstate, PyObject *codebuf,
                 PyFunctionObject *func, PyObject *const *args,
                 Py_ssize_t nargs)
{
    return frameless_run(tstate, (CodeBufferObject *)codebuf,
                         le_code_extra_get((PyCodeObject *)func->func_code),
                         func, args, (int)nargs, true, false, true);
}

#if LE_HAS_EVAL_FRAME_POPS
/* ceval instruments code for sys.monitoring as a frame of it starts
   (RESUME) or has an exception thrown in, so a frame resumed past RESUME
   (frames.c:le_handoff_returned) would run code that gives no events: a frame
   of the same code is ended before its first instruction by a throw
   (le_frame_throw_out), which instruments the code. 'f' is a frame of
   it. */
DEFINEFN int
le_code_instrument(le_frame_t *f)
{
    PyThreadState *ts = PyThreadState_GET();
    PyCodeObject *co = le_frame_code(f);
    le_frame_t *t = le_frame_push_room(ts, co->co_framesize);
    PyObject *e;
    if (t == NULL) {
        PyErr_NoMemory();
        return -1;
    }
#if LE_HAS_FRAME_INITIALIZE_TSTATE
    _PyFrame_Initialize(ts, t, PyStackRef_FromPyObjectNew(LE_FRAME_FUNCOBJ(f)),
                        NULL, co, 0, NULL);
#else
    _PyFrame_Initialize(t, (PyFunctionObject *)Py_NewRef(f->f_funcobj), NULL,
                        co, 0);
#endif
    PyErr_SetRaisedException(Py_NewRef(frame_done));
    le_frame_throw_out(ts, t);
    e = PyErr_GetRaisedException();
    if (e == frame_done) {
        Py_DECREF(e);
        return 0;
    }
    PyErr_SetRaisedException(e);
    return -1;
}
#endif

#define DEFAULT_RECURSION 10

/* out of line: a function that calls sigsetjmp is compiled with its
   locals in memory, and le_code_to_run runs for every frame */
static __attribute__((noinline)) CodeBufferObject *
compile_entry(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
              PyObject *builtins, co_report_t *mergepoints, void **held)
{
    PsycoObject *po;
    CodeBufferObject *volatile codebuf = NULL;
    void *volatile globals_held = NULL;
    le_compile_guard_t g;
    LE_COMPILE_BEGIN(LE_ENTER_CALL);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) == 0) {
        LE_PIECE_ENTER(le_piece_begin(x, NULL));
        le_compiler()->piece->entry = 1;
        po = PsycoObject_FromCode(co, globals, builtins, mergepoints,
                                  DEFAULT_RECURSION);
        globals_held = psyco_entry_globals_fix(po);
        codebuf = psyco_published_same(
            psyco_compile_code(po, PsycoObject_Ready(po)));
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_CALL);
    if (codebuf == NULL)
        psyco_entry_globals_release(globals_held, false);
    else
        *held = globals_held;
    return codebuf;
}

DEFINEFN PyObject *
le_gen_body_compile(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
                    PyObject *builtins, int thrown)
{
    PsycoObject *po;
    CodeBufferObject *volatile codebuf = NULL;
    co_report_t *mergepoints = x->merge_points;
    le_compile_guard_t g;
    if (mergepoints == NULL &&
        (mergepoints = psyco_analyse_code(co, x)) == NULL) {
        Py_INCREF(Py_None);
        return Py_None;
    }
    LE_COMPILE_BEGIN(LE_ENTER_CALL);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) == 0) {
        LE_PIECE_ENTER(le_piece_begin(x, NULL));
        le_compiler()->piece->entry = 1;
        po = PsycoObject_FromBody(co, globals, builtins, mergepoints,
                                  DEFAULT_RECURSION, &x->body_stack);
        po->pr.thrown = thrown ? LE_THROWN_UNSTARTED : 0;
        po->pr.params_words = !thrown;
        /* one that starts past its first instruction has no merge point
           there (le_gen_iter_start) */
        codebuf = psyco_compile_code(po, thrown || po->pr.next_instr != 0
                                             ? NULL
                                             : PsycoObject_Ready(po));
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_CALL);
    if (codebuf == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    /* its piece holds it: the caller's reference is a new one */
    Py_INCREF(codebuf);
    return (PyObject *)codebuf;
}

DEFINEFN PyObject *
le_gen_pause_compile(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
                     PyObject *builtins, le_gen_pause_t *p, code_t **at)
{
    PsycoObject *po;
    CodeBufferObject *volatile codebuf = NULL;
    co_report_t *mergepoints = x->merge_points;
    le_compile_guard_t g;
    if (mergepoints == NULL &&
        (mergepoints = psyco_analyse_code(co, x)) == NULL) {
        Py_INCREF(Py_None);
        return Py_None;
    }
    psyco_gen_resume_only_at = NULL;
    LE_COMPILE_BEGIN(LE_ENTER_CALL);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) == 0) {
        LE_PIECE_ENTER(le_piece_begin(x, NULL));
        le_compiler()->piece->entry = 1;
        po = PsycoObject_FromBodyPause(co, globals, builtins, mergepoints,
                                       DEFAULT_RECURSION, &x->body_stack, p);
        codebuf = psyco_compile_code(po, NULL);
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_CALL);
    if (codebuf == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    if (psyco_gen_resume_only_at == NULL) {
        Py_INCREF(Py_None);
        return Py_None;
    }
    *at = *psyco_gen_resume_only_at;
    /* its piece holds it: the caller's reference is a new one */
    Py_INCREF(codebuf);
    return (PyObject *)codebuf;
}

#if ALL_CHECKS
DEFINEVAR long le_stat_gen_throws;
#endif

/* the hook meets a generator function's call (3.11+), and the steps of a
   real generator CPython's own code makes through gen_send_ex2: one of ours
   runs compiled (le_gen_hook), any other interpreted */
#define LE_GENERATOR_FLAGS (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)

#if LE_ENTERS_FUNCTIONS_FRAMELESS
/* the most words a frameless call binds */
#define LE_FRAMELESS_ARGS 16

/* the words a frameless entry of 'co' is given: its arguments, then
   its *args tuple and **kwargs dict if it has them */
static inline int
frameless_words(PyCodeObject *co)
{
    return co->co_argcount + co->co_kwonlyargcount +
           !!(co->co_flags & CO_VARARGS) + !!(co->co_flags & CO_VARKEYWORDS);
}

/* whether a call of a function of 'co' from C can be run frameless
   (le_frameless_vectorcall): 0 if not, as with a generator, which keeps
   its frame; 3 where it has cells or free variables, which the call makes
   or copies (frameless_cells_run); 2 where only positional arguments are
   taken, which a call that gives as many needs nothing bound for, else
   1 */
static char
frameless_suits(PyCodeObject *co)
{
    if ((co->co_flags & (CO_OPTIMIZED | CO_NEWLOCALS)) !=
            (CO_OPTIMIZED | CO_NEWLOCALS) ||
        (co->co_flags & (LE_GENERATOR_FLAGS | CO_ITERABLE_COROUTINE)) ||
        frameless_words(co) > LE_FRAMELESS_ARGS)
        return 0;
    if (le_code_ncells(co) != 0 || le_code_nfrees(co) != 0)
        return 3;
    return frameless_words(co) == co->co_argcount ? 2 : 1;
}
#else
#define frameless_suits(co) 0
#endif

#if LE_HAS_DICT_WATCHERS
/* whether 'globals' is the dict of the module sys.modules has under its
   __name__: one that lives as long as that module, not one made for a
   while (exec's namespaces, a function given a dict of its own), which
   would compile its code for each */
static bool
module_globals(PyObject *globals)
{
    static PyObject *name_str;
    PyObject *modules = le_modules_dict(), *name, *module;
    if (name_str == NULL &&
        (name_str = PyUnicode_InternFromString("__name__")) == NULL) {
        PyErr_Clear();
        return false;
    }
    if (modules == NULL || !PyDict_CheckExact(modules))
        return false;
    name = PyDict_GetItem(globals, name_str);
    if (name == NULL || !PyUnicode_CheckExact(name))
        return false;
    module = PyDict_GetItem(modules, name);
    return module != NULL && PyModule_Check(module) &&
           PyModule_GetDict(module) == globals;
}

/* the entry of 'co' compiled for 'globals', which aren't its first
   entry's (a module's code run again in a new module, and the functions
   it makes), compiled now on their first run; Py_None if it can't be, if
   it was compiled for other builtins, or if they aren't a module's
   (module_globals); NULL if out of memory. Only where
   a dict's freeing is seen, which drops its entries
   (lejit.c:le_code_globals_freed): elsewhere each new dict would add
   one for good. */
static PyObject *
more_entry(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
           PyObject *builtins, co_report_t *mergepoints)
{
    le_more_entry_t *e;
    CodeBufferObject *codebuf;
    for (e = x->more_entries; e != NULL; e = e->next)
        if (e->globals == globals)
            return e->builtins == builtins ? e->codebuf : Py_None;
    if (!module_globals(globals))
        return Py_None;
    if ((e = PyMem_Malloc(sizeof *e)) == NULL)
        return NULL;
    codebuf =
        compile_entry(co, x, globals, builtins, mergepoints, &e->globals_held);
    if (codebuf == NULL) {
        PyMem_Free(e);
        return NULL;
    }
    e->codebuf = (PyObject *)codebuf;
    Py_INCREF(e->codebuf);
    /* no root: its code is freed at a mark that finds it neither running
       nor reached, and compiled again if called again */
    if (e->codebuf != Py_None)
        codebuf->piece->entry = 0;
    e->globals = globals;
    e->builtins = builtins;
    e->next = x->more_entries;
    x->more_entries = e;
    le_dict_watch((PyDictObject *)globals);
    return e->codebuf;
}
#endif

/* The compiled code to run for 'co' with these globals and builtins,
   compiled now on its first call, or NULL to run it interpreted. 'locals'
   is the frame's locals mapping (NULL for a function). */
static PyObject *
le_code_to_run(PyThreadState *tstate, PyCodeObject *co, PyObject *globals,
               PyObject *locals, PyObject *builtins)
{
    /* run interpreted while a trace or profile function is set: compiled
       code is invisible to them */
    if (le_tracing_now(tstate, co))
        return NULL;
    /* function frames, whose f_locals is NULL at entry, and module code
       (or exec's) whose locals mapping is its globals, an exact dict: its
       names are compiled as globals. Class bodies, and exec or eval with
       locals of their own, run interpreted. The test is made on every
       entry, as the same code may run with other locals. */
    if ((co->co_flags & CO_OPTIMIZED)
            ? locals == NULL
            : locals == globals && PyDict_CheckExact(globals)) {
        co_report_t *mergepoints;
        le_code_extra_t *x = le_code_extra(co);
        if (x == NULL) {
            PyErr_Clear(); /* out of memory: this call runs interpreted */
            return NULL;
        }
        mergepoints = x->merge_points;
        if (mergepoints == NULL)
            mergepoints = psyco_analyse_code(co, x);
        if (mergepoints != NULL) {
            PyObject *entry_point;
            entry_point = x->entry_point;
            if (entry_point == NULL) {
                /* Not compiled yet */
                CodeBufferObject *codebuf =
                    compile_entry(co, x, globals, builtins, mergepoints,
                                  &x->entry_globals_held);
                if (codebuf == NULL)
                    return NULL; /* out of memory: this call runs interpreted
                                  */
                entry_point = (PyObject *)codebuf;
                Py_INCREF(entry_point);
                x->entry_point = entry_point;
                x->entry_globals = globals;
                x->entry_builtins = builtins;
#if LE_HAS_DICT_WATCHERS
                /* its freeing is seen (lejit.c:le_code_globals_freed) */
                le_dict_watch((PyDictObject *)globals);
#endif
                x->frameless =
                    entry_point != Py_None ? frameless_suits(co) : 0;
            }
            if (entry_point == Py_None)
                return NULL;
            if (x->entry_globals != globals)
#if LE_HAS_DICT_WATCHERS
                entry_point =
                    more_entry(co, x, globals, builtins, mergepoints);
#else
                return NULL;
#endif
            else if (x->entry_builtins != builtins)
                return NULL;
            if (entry_point != NULL && entry_point != Py_None) {
                LE_CODE_ENTERED(x);
                return entry_point;
            }
        }
    }
    return NULL;
}

#if LE_ENTERS_FUNCTIONS_FRAMELESS
/* A call from C of a function whose code has a frameless entry
   (frameless_suits) comes here from the patched _PyFunction_Vectorcall
   (x64/iprocessor.c:le_function_gate_new), and runs its compiled code
   with no frame where the frame CPython would make would run the same
   code as the hook would: the hook is in, nothing traces, the globals and
   builtins are the entry's, and the arguments bind with no error and
   every keyword is a parameter's name, or an exact str equal to one.
   Anything else is the original's,
   which raises CPython's errors. The arguments are the caller's; the
   defaults filled in, and the *args tuple and **kwargs dict made, are
   held for the run, as a frame would hold them. */
static PyObject *(*function_vectorcall)(PyObject *, PyObject *const *, size_t,
                                        PyObject *);
/* the interpreter LeJIT's hook was last put in: compiled code runs only
   in it, as the hook runs only there */
static PyInterpreterState *frameless_interp = NULL;
#if !LE_HAS_FRAME_BUILTINS_OF_FUNCTION
static PyObject *str_builtins;
#endif

/* the builtins of the frame CPython would make for 'func', or NULL */
static inline PyObject *
frameless_builtins(PyThreadState *tstate, PyFunctionObject *func)
{
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    (void)tstate;
    return func->func_builtins;
#else
    /* as frameobject.c:_PyFrame_New_NoTrack */
    PyFrameObject *back = tstate->frame;
    PyObject *b;
    if (back != NULL && back->f_globals == func->func_globals)
        return back->f_builtins;
    b = PyDict_GetItemWithError(func->func_globals, str_builtins);
    if (b != NULL && PyModule_Check(b))
        b = PyModule_GetDict(b);
    return b;
#endif
}

/* binds the call's 'n' positional arguments, keywords and the defaults
   it leaves to the words of a frame of 'func' (frameless_words) in
   'into': the number of objects made or taken for them, each a new
   reference in 'held', or -1 where CPython must bind them: an error, or a
   keyword that isn't a parameter's name (for **kwargs) or is a str
   subclass equal to none by identity */
static int
frameless_bind(PyFunctionObject *func, PyCodeObject *co, PyObject **into,
               PyObject *const *args, Py_ssize_t n, PyObject *kwnames,
               PyObject **held)
{
    int argc = co->co_argcount, total = argc + co->co_kwonlyargcount;
    int i, k, nheld = 0, npos = n < argc ? (int)n : argc;
    if (n > argc && !(co->co_flags & CO_VARARGS))
        return -1;
    for (i = 0; i < npos; i++) into[i] = args[i];
    for (; i < total; i++) into[i] = NULL;
    if (kwnames != NULL)
        for (k = 0; k < PyTuple_GET_SIZE(kwnames); k++) {
            PyObject *name = PyTuple_GET_ITEM(kwnames, k);
            for (i = co->co_posonlyargcount; i < total; i++)
                if (le_code_local_name(co, i) == name)
                    break;
            /* as CPython, then by equality: an exact str's has no side
               effects (C callers often name keywords with strings of
               their own). Equal strings have equal hashes, and a hash
               held is one cached. */
            if (i == total && PyUnicode_CheckExact(name)) {
                Py_hash_t hash = ((PyASCIIObject *)name)->hash;
                if (hash == -1 && (hash = PyObject_Hash(name)) == -1)
                    return -1;
                for (i = co->co_posonlyargcount; i < total; i++) {
                    PyObject *param = le_code_local_name(co, i);
                    Py_hash_t h = ((PyASCIIObject *)param)->hash;
                    if (h == -1 ? PyUnicode_Compare(param, name) == 0
                                : h == hash && le_unicode_eq(param, name))
                        break;
                }
            }
            if (i == total || into[i] != NULL)
                return -1;
            into[i] = args[n + k];
        }
    for (i = npos; i < total; i++) {
        PyObject *d;
        if (into[i] != NULL)
            continue;
        if (i < argc) {
            PyObject *defs = func->func_defaults;
            Py_ssize_t first =
                argc - (defs != NULL ? PyTuple_GET_SIZE(defs) : 0);
            if (i < first)
                goto unbound;
            d = PyTuple_GET_ITEM(defs, i - first);
        }
        else if (func->func_kwdefaults == NULL ||
                 (d = PyDict_GetItem(func->func_kwdefaults,
                                     le_code_local_name(co, i))) == NULL)
            goto unbound;
        Py_INCREF(d);
        into[i] = held[nheld++] = d;
    }
    if (co->co_flags & CO_VARARGS) {
        PyObject *t = PyTuple_New(n - npos);
        if (t == NULL)
            goto unbound;
        for (k = npos; k < n; k++) {
            Py_INCREF(args[k]);
            PyTuple_SET_ITEM(t, k - npos, args[k]);
        }
        into[i++] = held[nheld++] = t;
    }
    if (co->co_flags & CO_VARKEYWORDS) {
        PyObject *d = PyDict_New();
        if (d == NULL)
            goto unbound;
        into[i++] = held[nheld++] = d;
    }
    return nheld;
unbound:
    while (nheld > 0) Py_DECREF(held[--nheld]);
    return -1;
}

/* a call frameless_bind binds, run as le_frameless_vectorcall's */
static __attribute__((noinline)) PyObject *
frameless_bound_run(PyThreadState *tstate, le_code_extra_t *x,
                    PyFunctionObject *func, PyObject *const *args,
                    size_t nargsf, PyObject *kwnames)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyObject *bound[LE_FRAMELESS_ARGS], *held[LE_FRAMELESS_ARGS], *result;
    int k, nheld = frameless_bind(func, co, bound, args,
                                  PyVectorcall_NARGS(nargsf), kwnames, held);
    if (nheld < 0) {
        PyErr_Clear();
        return function_vectorcall((PyObject *)func, args, nargsf, kwnames);
    }
    LE_CODE_ENTERED(x); /* entered, as through the hook */
    result = frameless_run(tstate, (CodeBufferObject *)x->entry_point, x, func,
                           bound, frameless_words(co), false, false, true);
    for (k = 0; k < nheld; k++) Py_DECREF(held[k]);
    return result;
}

/* A call of a function with cells or free variables, run as
   le_frameless_vectorcall's on the words its frame would start its code
   with: the arguments bound, the frame's own cells made and its free
   variables' cells taken from func_closure, as the frame's start does
   (mechanisms/code.h:le_code_cells_make), and the locals in between
   unbound, as many words as the compiled entry takes (RUN_ARGC: just the
   arguments where it has no other cells). */
static __attribute__((noinline)) PyObject *
frameless_cells_run(PyThreadState *tstate, le_code_extra_t *x,
                    PyFunctionObject *func, PyObject *const *args,
                    size_t nargsf, PyObject *kwnames)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    CodeBufferObject *codebuf = (CodeBufferObject *)x->entry_point;
    int nwords = RUN_ARGC(codebuf), nparams = frameless_words(co);
    PyObject *words[nwords > nparams ? nwords : nparams];
    Py_ssize_t n = PyVectorcall_NARGS(nargsf);
    int k;
    if (kwnames == NULL && n == co->co_argcount && nparams == n) {
        for (k = 0; k < nparams; k++) {
            Py_INCREF(args[k]);
            words[k] = args[k];
        }
    }
    else {
        PyObject *held[LE_FRAMELESS_ARGS];
        int nheld = frameless_bind(func, co, words, args, n, kwnames, held);
        if (nheld < 0) {
            PyErr_Clear();
            return function_vectorcall((PyObject *)func, args, nargsf,
                                       kwnames);
        }
        /* the defaults and the *args and **kwargs made are held already */
        for (k = 0; k < nparams; k++) Py_INCREF(words[k]);
        for (k = 0; k < nheld; k++) Py_DECREF(held[k]);
    }
    for (k = nparams; k < nwords; k++) words[k] = NULL;
    if (le_code_cells_make(co, func->func_closure, words, nwords) < 0) {
        for (k = 0; k < nwords; k++) Py_XDECREF(words[k]);
        return NULL;
    }
    LE_CODE_ENTERED(x); /* entered, as through the hook */
    return frameless_run(tstate, codebuf, x, func, words, nwords, false, true,
                         true);
}

/* 'x' is the record of the function's code, which the gate found */
static PyObject *
le_frameless_vectorcall(PyObject *callable, PyObject *const *args,
                        size_t nargsf, PyObject *kwnames, le_code_extra_t *x)
{
    PyFunctionObject *func = (PyFunctionObject *)callable;
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyThreadState *tstate = le_tstate_here();
    Py_ssize_t n = PyVectorcall_NARGS(nargsf);
    if (tstate->interp != frameless_interp || le_tracing_now(tstate, co) ||
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
        le_ex_callee != NULL ||
#endif
        func->func_globals != x->entry_globals ||
        /* the handler sees the frame as Python's innermost, which a
           frameless run has none of until its code runs: the run tests
           no more */
        le_eval_breaker_due_at_entry(tstate, co, 0) ||
        frameless_builtins(tstate, func) != x->entry_builtins) {
        PyErr_Clear(); /* frameless_builtins' lookup: the original raises it */
        return function_vectorcall(callable, args, nargsf, kwnames);
    }
    if (x->frameless != 2 || kwnames != NULL || n != co->co_argcount) {
        if (x->frameless == 3)
            return frameless_cells_run(tstate, x, func, args, nargsf, kwnames);
        return frameless_bound_run(tstate, x, func, args, nargsf, kwnames);
    }
    LE_CODE_ENTERED(x); /* entered, as through the hook */
    return frameless_run(tstate, (CodeBufferObject *)x->entry_point, x, func,
                         args, (int)n, false, false, true);
}

/* patches _PyFunction_Vectorcall, the first time: a failure leaves every
   call CPython's */
static void
frameless_install(void)
{
    static int tried = 0;
    void *fn, *gate, **original;
    if (tried)
        return;
    tried = 1;
#if !LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    if ((str_builtins = PyUnicode_InternFromString("__builtins__")) == NULL) {
        PyErr_Clear();
        return;
    }
#endif
    /* a function's own: libpython need not export it */
    {
        PyObject *co = Py_CompileString("0", "<lejit>", Py_eval_input);
        PyObject *g = PyDict_New(), *func = NULL;
        if (co != NULL && g != NULL)
            func = PyFunction_New(co, g);
        fn = func != NULL ? (void *)((PyFunctionObject *)func)->vectorcall
                          : NULL;
        Py_XDECREF(func);
        Py_XDECREF(g);
        Py_XDECREF(co);
        if (fn == NULL) {
            PyErr_Clear();
            return;
        }
    }
    gate = le_function_gate_new((void *)le_frameless_vectorcall, &original);
    /* no other thread runs Python before the address goes in, the GIL
       being held */
    if ((*original = le_patch_entry_jump(fn, gate)) != NULL)
        function_vectorcall = *original;
}
#endif

/* the compiled entry to run a call of 'func' on, compiled now if need
   be, or NULL to run it interpreted */
DEFINEFN PyObject *
le_function_entry(PyFunctionObject *func)
{
    PyObject *globals = func->func_globals;
    PyObject *builtins = psy_get_builtins(globals);
    if (builtins == NULL)
        return NULL;
    return le_code_to_run(PyThreadState_GET(), (PyCodeObject *)func->func_code,
                          globals, NULL, builtins);
}

/* how CPython hands calls to LeJIT: LeEval_EvalFrame and le_entry_install */
#if LE_HAS_EVAL_HOOK_TSTATE
/* Entry by the PEP 523 frame-evaluation hook, which is given the thread
   state and a frame (le_frame_t). Every frame CPython evaluates comes here
   first: one whose code LeJIT has compiled (eval_hook.c:le_code_to_run) runs
   on the frame's argument words (eval_hook.c:LeCode_Run), anything else
   goes to the evaluator installed before. The hook is read and set
   through the interpreter state's API functions. */
typedef PyObject *(*le_eval_frame_fn)(PyThreadState *, le_frame_t *, int);

static le_eval_frame_fn original_eval_frame = NULL;

#if LE_HAS_EVAL_FRAME_POPS
/* ceval runs a frame called from a compiled callee or inlined frame and
   pops it. A frame object made for it that outlives it gets from the pop
   the frame it was called from as f_back: the real frame LeCode_Run runs,
   which skips the callee. It is given the callee instead, emulated. The
   pop gives the frame object to the GC (frame.c:take_ownership) last:
   ceval tracks nothing more before it returns, and the GC doesn't collect
   in between, so it is the youngest object then. One that was youngest
   already, unchanged, is not it. A generator's frame may have its frame
   object before it runs, which the GC may track already: that one is it,
   once the pop has given it its own frame. */
static PyObject *
eval_from_callee(PyThreadState *ts, le_frame_t *f, int throwflag)
{
    PyCodeObject *co = le_frame_code(f);
    le_frame_t *caller = le_frame_current(ts);
    PyObject *before = le_gc_youngest(ts), *o, *result;
    PyFrameObject *had = f->frame_obj, *back;
    int was = psyco_frame_popped_from(before, co, caller);
    Py_XINCREF(had);
    result = original_eval_frame(ts, f, throwflag);
    if (had != NULL) {
        o = had->f_frame != f ? (PyObject *)had : NULL;
        was = 0;
    }
    else
        o = le_gc_youngest(ts);
    if ((o == before && was) || !psyco_frame_popped_from(o, co, caller)) {
        Py_XDECREF(had);
        return result;
    }
    back = psyco_frame_callee_back();
    if (back != NULL)
        Py_XSETREF(((PyFrameObject *)o)->f_back, back);
    Py_XDECREF(had);
    return result;
}
#endif

/* any other frame */
static __attribute__((noinline)) PyObject *
LeFunc_Eval(PyThreadState *tstate, le_frame_t *frame, int throwflag)
{
    PyObject *result, *entry_point;
    if (le_stack_refused((uintptr_t)__builtin_frame_address(0)))
        return le_frame_finish(tstate, frame, NULL, frame_done);
    entry_point =
        le_code_to_run(tstate, le_frame_code(frame), le_frame_globals(frame),
                       le_frame_locals(frame), le_frame_builtins(frame));
    if (entry_point != NULL)
        result = LeCode_Run(tstate, entry_point, frame);
#if LE_HAS_EVAL_FRAME_POPS
    /* ceval links the frame to its caller, the current frame */
    else if (psyco_frame_called_from_callee(le_frame_current(tstate)))
        result = eval_from_callee(tstate, frame, throwflag);
#endif
    else
        result = original_eval_frame(tstate, frame, throwflag);
#if !LE_HAS_EVAL_FRAME_POPS
    /* where the frame is popped by now, LeCode_Run did this before */
    if (le_frame_outlives(frame) != NULL)
        psyco_frame_returned(frame);
#endif
    return result;
}

/* the eval hook, past the count: kept apart from both paths, so that
   neither pays for the other's frame */
static PyObject *
eval_frame(PyThreadState *tstate, le_frame_t *frame, int throwflag)
{
    if (le_frame_code(frame)->co_flags & LE_GENERATOR_FLAGS) {
#if LE_HAS_INTERPRETER_FRAME
        PyObject *result;
        bool made;
        if (frame->owner == FRAME_OWNED_BY_GENERATOR) {
            if (le_gen_is_ours((PyObject *)le_frame_gen(frame)) ||
                (!throwflag && le_gen_adopt(tstate, frame)))
                return le_gen_hook(tstate, frame, throwflag);
#if LE_HAS_EVAL_FRAME_POPS
            /* a frame object of a body that ends links to its caller */
            if (psyco_frame_called_from_callee(le_frame_current(tstate)))
                return eval_from_callee(tstate, frame, throwflag);
#endif
            return original_eval_frame(tstate, frame, throwflag);
        }
        /* the call of a generator function: LeJIT makes the generator */
        if (!throwflag) {
#if LE_HAS_EVAL_FRAME_POPS
            result = le_gen_of_call(tstate, frame, frame_done, &made);
#else
            result = le_gen_of_call(tstate, frame, NULL, &made);
#endif
            if (made)
                return result;
        }
#else
        if (frame->f_gen != NULL &&
            (le_gen_is_ours(frame->f_gen) ||
             (!throwflag && le_gen_adopt(tstate, frame))))
            return le_gen_hook(tstate, frame, throwflag);
#endif
        return original_eval_frame(tstate, frame, throwflag);
    }
    return LeFunc_Eval(tstate, frame, throwflag);
}

/* the eval hook, an entry from C (mechanisms/recursion.h:
   le_depth_count) */
static PyObject *
LeEval_EvalFrame(PyThreadState *tstate, le_frame_t *frame, int throwflag)
{
    le_depth_t d;
    PyObject *result;
    /* a thread is listed when LeJIT first sees it: its first frame */
    le_thread_state_enter();
    le_depth_count(tstate, &d);
    result = eval_frame(tstate, frame, throwflag);
    le_depth_uncount(tstate, &d);
    return result;
}

static le_eval_frame_fn
get_eval_frame(void)
{
    return _PyInterpreterState_GetEvalFrameFunc(PyThreadState_Get()->interp);
}

static void
set_eval_frame(le_eval_frame_fn fn)
{
    _PyInterpreterState_SetEvalFrameFunc(PyThreadState_Get()->interp, fn);
}

/* ceval's own evaluation of a frame, past the hook (frames.c) */
DEFINEFN PyObject *
le_eval_frame_default(le_frame_t *f, int throwflag)
{
    return _PyEval_EvalFrameDefault(PyThreadState_GET(), f, throwflag);
}
#else
/* Entry by the PEP 523 frame-evaluation hook, which is given a
   PyFrameObject. Every frame CPython evaluates comes here first: one
   whose code LeJIT has compiled (eval_hook.c:le_code_to_run) runs on the
   frame's argument words (eval_hook.c:LeCode_Run), anything else goes to
   the evaluator installed before. The interpreter state that holds the
   hook is internal from 3.8, so Python/pyruntime.c (Py_BUILD_CORE) reads
   and writes it. */
typedef PyObject *(*le_eval_frame_fn)(PyFrameObject *, int);

static le_eval_frame_fn original_eval_frame = NULL;

/* any other frame */
static __attribute__((noinline)) PyObject *
LeFunc_Eval(PyFrameObject *frame, int throwflag)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyObject *result, *entry_point;
    if (le_stack_refused((uintptr_t)__builtin_frame_address(0)))
        return NULL;
    entry_point = le_code_to_run(tstate, frame->f_code, frame->f_globals,
                                 frame->f_locals, frame->f_builtins);
    if (entry_point != NULL)
        result = LeCode_Run(tstate, entry_point, frame);
    else
        result = original_eval_frame(frame, throwflag);
    if (le_frame_outlives(frame) != NULL)
        psyco_frame_returned(frame);
    return result;
}

/* the eval hook, past the count: kept apart from both paths, so that
   neither pays for the other's frame */
static PyObject *
eval_frame(PyFrameObject *frame, int throwflag)
{
    if (frame->f_code->co_flags & LE_GENERATOR_FLAGS) {
        PyThreadState *tstate = PyThreadState_GET();
        if (frame->f_gen != NULL &&
            (le_gen_is_ours(frame->f_gen) ||
             (!throwflag && le_gen_adopt(tstate, frame))))
            return le_gen_hook(tstate, frame, throwflag);
        return original_eval_frame(frame, throwflag);
    }
    return LeFunc_Eval(frame, throwflag);
}

/* the eval hook, an entry from C (mechanisms/recursion.h:
   le_depth_count) */
static PyObject *
LeEval_EvalFrame(PyFrameObject *frame, int throwflag)
{
    PyThreadState *tstate = PyThreadState_GET();
    le_depth_t d;
    PyObject *result;
    /* a thread is listed when LeJIT first sees it: its first frame */
    le_thread_state_enter();
    le_depth_count(tstate, &d);
    result = eval_frame(frame, throwflag);
    le_depth_uncount(tstate, &d);
    return result;
}

static le_eval_frame_fn
get_eval_frame(void)
{
    return (le_eval_frame_fn)le_interp_eval_frame();
}

static void
set_eval_frame(le_eval_frame_fn fn)
{
    le_set_interp_eval_frame((void *)fn);
}

DEFINEFN PyObject *
le_eval_frame_default(le_frame_t *f, int throwflag)
{
    return _PyEval_EvalFrameDefault(f, throwflag);
}
#endif

/* The type of the object an async generator's yield wraps its value in,
   which a body handed to ceval yields and the hand-off unwraps
   (Python/frames.c): an object head and the value. CPython exports
   neither the type nor the function
   that makes one, so it is taken once, as LeJIT starts, from what the
   frame evaluator returns for such a yield: a probe of its own, installed
   for the while, runs one async generator to its end. NULL where what it
   returned isn't laid out as expected: async generators then run
   interpreted. */
DEFINEVAR PyTypeObject *psyco_async_gen_wrapper = NULL;
static PyCodeObject *wrap_code;
static PyObject *wrap_value, *wrap_seen;
static le_eval_frame_fn wrap_next;

/* the first object other than the value, and other than the generator
   itself, which the call returns where the frame runs to make it */
static void
wrap_saw(PyCodeObject *co, PyObject *r)
{
    if (co == wrap_code && r != NULL && wrap_seen == NULL && r != wrap_value &&
        !PyAsyncGen_CheckExact(r)) {
        Py_INCREF(r);
        wrap_seen = r;
    }
}

#if LE_HAS_EVAL_HOOK_TSTATE
static PyObject *
wrap_probe(PyThreadState *ts, le_frame_t *f, int throwflag)
{
    PyObject *r = wrap_next(ts, f, throwflag);
    wrap_saw(le_frame_code(f), r);
    return r;
}
#else
static PyObject *
wrap_probe(PyFrameObject *f, int throwflag)
{
    PyObject *r = wrap_next(f, throwflag);
    wrap_saw(f->f_code, r);
    return r;
}
#endif

static void
find_async_gen_wrapper(void)
{
    static int done = 0;
    PyObject *g, *w, *r;
    if (done)
        return;
    done = 1;
    g = PyDict_New();
    wrap_value = PyObject_CallObject((PyObject *)&PyBaseObject_Type, NULL);
    if (g == NULL || wrap_value == NULL ||
        PyDict_SetItemString(g, "__builtins__", PyEval_GetBuiltins()) < 0 ||
        PyDict_SetItemString(g, "v", wrap_value) < 0)
        goto done;
    r = PyRun_String("async def w():\n    yield v\n", Py_file_input, g, g);
    if (r == NULL)
        goto done;
    Py_DECREF(r);
    w = PyDict_GetItemString(g, "w");
    if (w == NULL || !PyFunction_Check(w))
        goto done;
    wrap_code = (PyCodeObject *)PyFunction_GET_CODE(w);
    wrap_next = get_eval_frame();
    set_eval_frame(wrap_probe);
    r = PyRun_String(
        "g = w()\n"
        "for _ in 0, 1:\n"
        "    try:\n"
        "        g.asend(None).send(None)\n"
        "    except (StopIteration, StopAsyncIteration):\n"
        "        pass\n",
        Py_file_input, g, g);
    set_eval_frame(wrap_next);
    Py_XDECREF(r);
    if (wrap_seen != NULL) {
        PyTypeObject *t = Py_TYPE(wrap_seen);
        if (t->tp_basicsize == sizeof(PyObject) + sizeof(PyObject *) &&
            t->tp_itemsize == 0 && PyType_HasFeature(t, Py_TPFLAGS_HAVE_GC) &&
            t->tp_dealloc != NULL &&
            *(PyObject **)(wrap_seen + 1) == wrap_value)
            psyco_async_gen_wrapper = t;
    }
done:
    PyErr_Clear();
    if (g != NULL)
        PyDict_Clear(g);
    Py_XDECREF(g);
    Py_CLEAR(wrap_seen);
    Py_CLEAR(wrap_value);
    wrap_code = NULL;
}

/* lejit.start: CPython hands every frame to LeJIT from now on. The evaluator
   that was there is kept, since LeJIT passes it the frames it doesn't
   compile, and it stays kept after lejit.stop for any call already on its
   way through LeJIT's. -1 with an exception set if it can't. */
#if LE_KEEPS_RECURSION_LIMIT
int *le_recursion_limit;
#endif

#if LE_HAS_C_STACK_SOFT_LIMIT
long le_c_entry_charge, le_c_step_charge[LE_C_WAYS];

/* The C stack a level of recursion through C takes, measured once with
   small recursions for mechanisms/recursion.h's charges, as it depends on
   how CPython and LeJIT were built: in CPython's evaluator through a C
   call, sum(), next() and send(), then in LeJIT through a C call. */
static PyObject *
stack_probe_sp(PyObject *self, PyObject *unused)
{
    return PyLong_FromVoidPtr(__builtin_frame_address(0));
}

static PyObject *
stack_probe_call(PyObject *self, PyObject *const *args, Py_ssize_t nargs)
{
    if (nargs != 2) {
        PyErr_SetString(PyExc_TypeError, "two arguments");
        return NULL;
    }
    return PyObject_CallOneArg(args[0], args[1]);
}

static PyMethodDef stack_probes[] = {
    {"sp", stack_probe_sp, METH_NOARGS, NULL},
    {"call", (PyCFunction)(void (*)(void))stack_probe_call, METH_FASTCALL,
     NULL},
    {NULL, NULL, 0, NULL}};

static const char stack_probe_source[] =
    "def call_(n):\n"
    "    return sp() if n == 0 else call(call_, n - 1)\n"
    "def sum_(n):\n"
    "    yield sp() if n == 0 else sum(sum_(n - 1))\n"
    "def next_(n):\n"
    "    yield sp() if n == 0 else next(next_(n - 1))\n"
    "def send_(n):\n"
    "    yield sp() if n == 0 else send_(n - 1).send(None)\n"
    "class Ex_:\n"
    "    def m(self, n):\n"
    "        return sp() if n == 0 else self.m(*(n - 1,))\n"
    "def ex_(n):\n"
    "    return Ex_().m(n)\n";

/* the C stack pointer at the bottom of 'fn'(depth), a generator stepped
   once if 'gen'; 0 with an exception set */
static __attribute__((noinline)) uintptr_t
stack_probe_bottom(PyObject *fn, long depth, int gen)
{
    uintptr_t sp = 0;
    PyObject *n = PyLong_FromLong(depth), *r, *v;
    if (n == NULL)
        return 0;
    r = PyObject_CallOneArg(fn, n);
    Py_DECREF(n);
    if (r == NULL)
        return 0;
    v = gen ? PyIter_Next(r) : (Py_INCREF(r), r);
    Py_DECREF(r);
    if (v != NULL) {
        sp = (uintptr_t)PyLong_AsVoidPtr(v);
        Py_DECREF(v);
    }
    return sp;
}

/* the C stack one level of the probe 'name' takes, warm; 0 if it fails */
static long
stack_probe_level(PyObject *ns, const char *name)
{
    PyObject *fn = PyDict_GetItemString(ns, name);
    uintptr_t one = 0, two = 0;
    int gen = strcmp(name, "call_") != 0 && strcmp(name, "ex_") != 0, round;
    if (fn == NULL)
        return 0;
    for (round = 0; round < 3; round++) {
        one = stack_probe_bottom(fn, 1, gen);
        two = stack_probe_bottom(fn, 2, gen);
        if (one == 0 || two == 0 || two >= one) {
            PyErr_Clear();
            return 0;
        }
    }
    return (long)(one - two);
}

/* the probes' namespace, or NULL */
static PyObject *
stack_probes_load(void)
{
    PyObject *ns, *code, *r;
    PyMethodDef *m;
    ns = PyDict_New();
    if (ns == NULL)
        goto error;
    if (PyDict_SetItemString(ns, "__builtins__", PyEval_GetBuiltins()) < 0)
        goto error;
    for (m = stack_probes; m->ml_name != NULL; m++) {
        PyObject *f = PyCFunction_New(m, NULL);
        if (f == NULL || PyDict_SetItemString(ns, m->ml_name, f) < 0) {
            Py_XDECREF(f);
            goto error;
        }
        Py_DECREF(f);
    }
    code = Py_CompileString(stack_probe_source, "<lejit stack probe>",
                            Py_file_input);
    if (code == NULL)
        goto error;
    r = PyEval_EvalCode(code, ns, ns);
    Py_DECREF(code);
    if (r == NULL)
        goto error;
    Py_DECREF(r);
    return ns;
error:
    PyErr_Clear();
    Py_XDECREF(ns);
    return NULL;
}
#endif

DEFINEFN int
le_entry_install(void)
{
    le_eval_frame_fn now = get_eval_frame();
#if LE_HAS_C_STACK_SOFT_LIMIT
    /* the first time only, when no LeJIT level is running to hold a
       charge, and before LeJIT's hook goes in */
    static int charges_measured = 0;
    PyObject *probes = NULL;
    long plain_call = 0, plain_step[LE_C_WAYS] = {0};
    if (!charges_measured && now != LeEval_EvalFrame) {
        charges_measured = 1;
        probes = stack_probes_load();
        if (probes != NULL) {
            plain_call = stack_probe_level(probes, "call_");
            plain_step[LE_C_NEXT] = stack_probe_level(probes, "next_");
            plain_step[LE_C_SEND] = stack_probe_level(probes, "send_");
            plain_step[LE_C_EX_METHOD] = stack_probe_level(probes, "ex_");
        }
    }
#endif
#if LE_KEEPS_RECURSION_LIMIT
    le_recursion_limit = le_recursion_limit_address();
#endif
#if LE_HAS_EVAL_FRAME_POPS
    if (frame_done == NULL &&
        (frame_done = PyObject_CallNoArgs(PyExc_Exception)) == NULL)
        return -1;
#endif
    find_async_gen_wrapper();
#if LE_ENTERS_FUNCTIONS_FRAMELESS
    frameless_install();
    frameless_interp = PyThreadState_GET()->interp;
#endif
    if (now != LeEval_EvalFrame) {
        original_eval_frame = now;
        set_eval_frame(LeEval_EvalFrame);
    }
#if LE_HAS_C_STACK_SOFT_LIMIT
    if (probes != NULL) {
        /* each compiled on its first call; sum_'s level is taken as what
           LeJIT's other steps take, but for next() and send(), which
           compiled code resumes directly, on its own stack */
        long lejit_call = stack_probe_level(probes, "call_");
        long lejit_step[LE_C_WAYS];
        int way;
        lejit_step[LE_C_EX_METHOD] = stack_probe_level(probes, "sum_");
        lejit_step[LE_C_NEXT] = stack_probe_level(probes, "next_");
        lejit_step[LE_C_SEND] = stack_probe_level(probes, "send_");
        if (lejit_call > 0 && plain_call > lejit_call)
            le_c_entry_charge = plain_call - lejit_call;
        for (way = LE_C_NEXT; way < LE_C_WAYS; way++)
            if (lejit_step[way] > 0 && plain_step[way] > lejit_step[way])
                le_c_step_charge[way] = plain_step[way] - lejit_step[way];
        /* probes is held for good: its functions and class are in
           reference cycles, which freeing it would leave to the user's
           next gc.collect() */
    }
#endif
    return 0;
}

/* LeJIT's hook, which compiled code tests is still installed before it
   calls compiled code directly (mechanisms/tracing.h:le_direct_call_refused)
 */
DEFINEFN void *
le_eval_hook(void)
{
    return (void *)LeEval_EvalFrame;
}

/*** __del__ entered with a dying compact block as self ***/

/* the code le_del_call last ran and its record */
static PyCodeObject *del_last_code;
static le_code_extra_t *del_last_x;

/* What a layout's blocks last ran (le_del_layout_call), found again
   while its class's version tag is the same, so its __del__ is too (its
   dict holds the function), and no record's entries were let go since
   ('epoch'). The function and entry are borrowed: the class holds one,
   the record the other. */
typedef struct {
    le_layout_t *layout;
    unsigned int tag;
    unsigned long epoch;
    PyFunctionObject *func;
    PyCodeObject *co;
    PyObject *builtins;
    le_code_extra_t *x;
    PyObject *entry;
} del_cached_t;
#define DEL_CACHED 16
static del_cached_t del_cached[DEL_CACHED];
static unsigned long del_epoch = 1;

DEFINEFN void
le_del_entries_clear(le_code_extra_t *x)
{
    del_epoch++;
    if (x == del_last_x)
        del_last_code = NULL, del_last_x = NULL;
    Py_CLEAR(x->del_entries);
    x->del_globals = x->del_builtins = NULL;
    x->del_last_layout = NULL;
    x->del_last_entry = NULL;
}

/* whether a __del__ of 'co' can be entered with a block: a function's
   code, not a generator's, of the one parameter self, which no closure
   reads (a cell would hold it), and no free variable */
static bool
del_suits(PyCodeObject *co)
{
    return (co->co_flags &
            (CO_OPTIMIZED | CO_NEWLOCALS | CO_VARARGS | CO_VARKEYWORDS |
             LE_GENERATOR_FLAGS | CO_ITERABLE_COROUTINE)) ==
               (CO_OPTIMIZED | CO_NEWLOCALS) &&
           co->co_argcount == 1 && co->co_kwonlyargcount == 0 &&
           le_code_ncells(co) == 0 && le_code_nfrees(co) == 0;
}

/* out of line, as compile_entry */
static __attribute__((noinline)) CodeBufferObject *
compile_del_entry(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
                  PyObject *builtins, co_report_t *mergepoints,
                  le_layout_t *layout)
{
    PsycoObject *po;
    CodeBufferObject *volatile codebuf = NULL;
    le_compile_guard_t g;
    LE_COMPILE_BEGIN(LE_ENTER_CALL);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) == 0) {
        LE_PIECE_ENTER(le_piece_begin(x, NULL));
        le_compiler()->piece->entry = 1;
        po = PsycoObject_FromDel(co, globals, builtins, mergepoints,
                                 DEFAULT_RECURSION, layout);
        codebuf = psyco_published_same(psyco_compile_code(po, NULL));
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_CALL);
    return codebuf;
}

/* the entry of 'co' for a block of 'layout', compiled the first time:
   a codebuf, Py_None where it can't be compiled, borrowed from the
   record 'x'; NULL with an exception */
static PyObject *
del_entry(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
          PyObject *builtins, le_layout_t *layout)
{
    co_report_t *mergepoints = x->merge_points;
    PyObject *key, *entry;
    if (x->del_entries == NULL) {
        if ((x->del_entries = PyDict_New()) == NULL)
            return NULL;
        x->del_globals = globals;
        x->del_builtins = builtins;
    }
    key = PyLong_FromVoidPtr(layout);
    if (key == NULL)
        return NULL;
    entry = PyDict_GetItemWithError(x->del_entries, key);
    if (entry == NULL && !PyErr_Occurred()) {
        if (mergepoints == NULL)
            mergepoints = psyco_analyse_code(co, x);
        entry = mergepoints == NULL
                    ? NULL
                    : (PyObject *)compile_del_entry(co, x, globals, builtins,
                                                    mergepoints, layout);
        if (entry == NULL)
            entry = Py_None;
        if (PyDict_SetItem(x->del_entries, key, entry) < 0)
            entry = NULL;
    }
    Py_DECREF(key);
    if (entry != NULL) {
        x->del_last_layout = layout;
        x->del_last_entry = entry;
    }
    return entry;
}

/* whether a run of 'co' with no frame can start now */
static inline bool
del_can_run(PyThreadState *tstate, PyCodeObject *co)
{
    return get_eval_frame() == LeEval_EvalFrame &&
           !le_tracing_now(tstate, co) &&
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
           le_ex_callee == NULL &&
#endif
           /* the handler sees the frame as Python's innermost, which a run
              with no frame has none of until its code runs */
           !le_eval_breaker_due_at_entry(tstate, co, 0);
}

static inline PyObject *
func_builtins(PyFunctionObject *func)
{
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    return func->func_builtins;
#else
    return psy_get_builtins(func->func_globals);
#endif
}

static PyObject *del_name;

DEFINEFN int
le_del_layout_call(le_layout_t *layout, le_compact_t *block, PyObject **del,
                   PyObject **result)
{
    del_cached_t *d =
        &del_cached[((uintptr_t)layout / sizeof(le_layout_t)) % DEL_CACHED];
    PyTypeObject *tp = layout->tp;
    PyThreadState *tstate;
    PyFunctionObject *func;
    long word = (long)block;
    if (d->layout == layout && d->epoch == del_epoch &&
        d->tag == tp->tp_version_tag && d->tag != 0 &&
        d->func->func_code == (PyObject *)d->co &&
        d->builtins == func_builtins(d->func)) {
        tstate = PyThreadState_GET();
        if (!del_can_run(tstate, d->co))
            return 0;
        func = d->func;
        Py_INCREF(func);
        *del = (PyObject *)func;
        LE_CODE_ENTERED(d->x);
        *result =
            frameless_run(tstate, (CodeBufferObject *)d->entry, d->x, func,
                          (PyObject *const *)&word, 1, false, false, false);
        return 1;
    }
    if (del_name == NULL &&
        (del_name = PyUnicode_InternFromString("__del__")) == NULL) {
        PyErr_Clear();
        return 0;
    }
    func = (PyFunctionObject *)_PyType_Lookup(tp, del_name);
    if (func == NULL || !PyFunction_Check(func))
        return 0;
    Py_INCREF(func);
    *del = (PyObject *)func;
    if (!le_del_call(func, block, layout, result)) {
        Py_DECREF(func);
        return 0;
    }
    /* found again from here while nothing changed */
    if (del_last_x != NULL &&
        del_last_code == (PyCodeObject *)func->func_code &&
        del_last_x->del_last_layout == layout) {
        d->layout = layout;
        d->tag = tp->tp_version_tag;
        d->epoch = del_epoch;
        d->func = func;
        d->co = del_last_code;
        d->builtins = func_builtins(func);
        d->x = del_last_x;
        d->entry = del_last_x->del_last_entry;
    }
    return 1;
}

DEFINEFN int
le_del_call(PyFunctionObject *func, le_compact_t *block, le_layout_t *layout,
            PyObject **result)
{
    PyThreadState *tstate = PyThreadState_GET();
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyObject *globals = func->func_globals, *builtins, *entry;
    le_code_extra_t *x;
    long word = (long)block;
    if (!del_suits(co) || !del_can_run(tstate, co))
        return 0;
    builtins = func_builtins(func);
    if (co == del_last_code)
        x = del_last_x;
    else if ((x = le_code_extra(co)) == NULL) {
        PyErr_Clear(); /* out of memory: the real object's way */
        return 0;
    }
    if (x->del_entries != NULL &&
        (x->del_globals != globals || x->del_builtins != builtins))
        le_del_entries_clear(x);
    entry = x->del_last_layout == layout
                ? x->del_last_entry
                : del_entry(co, x, globals, builtins, layout);
    if (entry == NULL) {
        PyErr_Clear();
        return 0;
    }
    if (entry == Py_None)
        return 0;
    del_last_code = co;
    del_last_x = x;
    LE_CODE_ENTERED(x);
    *result = frameless_run(tstate, (CodeBufferObject *)entry, x, func,
                            (PyObject *const *)&word, 1, false, false, false);
    return 1;
}

/* lejit.stop: new frames go to the evaluator that was there before; frames
   already running compiled code go on to their end compiled. Returns -1
   if another evaluator has been installed over LeJIT's: it would still pass
   frames on to LeJIT, and can't be taken out from here. */
DEFINEFN int
le_entry_remove(void)
{
    le_eval_frame_fn now = get_eval_frame();
    if (now == LeEval_EvalFrame) {
        set_eval_frame(original_eval_frame);
        if (le_settings_changed() < 0)
            PyErr_Clear(); /* tried again at the next eval breaker */
    }
    else if (now != original_eval_frame)
        return -1;
#if LE_ENTERS_FUNCTIONS_FRAMELESS
    if (frameless_interp == PyThreadState_GET()->interp)
        frameless_interp = NULL;
#endif
    return 0;
}
