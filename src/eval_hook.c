#include "eval_hook.h"
#include "Python/frames.h"
#include "Python/genrecord.h"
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
    psyco_frame_start_register(fr);
    le_frame_push(tstate, f);
    le_frame_set_executing(f, 1);
}

/* ceval ran the real frame of the run 'fr' on and popped it (frames.c:
   psyco_resume_run), which left the run with no frame */
static inline bool
run_popped(const FrameRuntime *fr)
{
#if LE_HAS_EVAL_FRAME_POPS
    return fr->popped;
#else
    return false;
#endif
}

/* The run 'fr' ends: if it has a real frame 'f' (it isn't frameless),
   now no longer executing, the frame out of that one is the current one
   again; the depth counted for the run is given back, as 'depth' says. */
static inline void
run_leave(PyThreadState *tstate, FrameRuntime *fr, le_depth_t *depth,
          le_frame_t *f)
{
    if (f != NULL)
        le_frame_set_current(tstate, le_frame_back(f));
    le_depth_leave(tstate, depth);
    psyco_frame_start_unregister(fr);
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
    run_leave(tstate, &fr, &depth, popped ? NULL : f);
    if (popped)
        return result;
#if LE_HAS_EVAL_FRAME_POPS
    /* before le_frame_finish pops it */
    if (le_frame_outlives(f) != NULL)
        psyco_frame_returned(f);
#endif
    return le_frame_finish(tstate, f, result, frame_done);
}

/* A call of 'func' from C run with no real frame: its compiled entry
   'codebuf' (le_function_entry) runs on 'args', every word of its
   arguments, which the run holds a reference to, as a frame does: a
   caller may pass one only the call keeps alive (ceval's
   WITH_EXCEPT_START, the traceback), and the frame has a view only when
   asked (frames.c:kept_frame). It holds 'func' too, as a frame holds its
   code: a caller may lend one only a dict keeps, which the call may
   change (a module's __getattr__ deleting itself). The caller has bound
   the arguments and made the tests a frame would: no tracing, no cells
   or free variables, not a generator's code. As ceval, the depth is
   counted and the eval_breaker tested at the start. */
DEFINEFN PyObject *
le_run_frameless(PyThreadState *tstate, PyObject *codebuf,
                 PyFunctionObject *func, PyObject *const *args,
                 Py_ssize_t nargs)
{
    FrameRuntime fr;
    le_depth_t depth;
    PyObject *result;
    Py_ssize_t i;
    extra_assert(RUN_ARGC(codebuf) == nargs);
    if (le_depth_enter(tstate, &depth, false))
        return NULL;
    Py_INCREF(func);
    for (i = 0; i < nargs; i++) Py_XINCREF(args[i]);
    psyco_frame_start_register(&fr);
    if (le_eval_breaker_at_entry(tstate, (PyCodeObject *)func->func_code, 0) <
        0) {
        PyFrameObject *f = psyco_frameless_frame(func);
        PyTraceBack_Here(f);
        Py_DECREF(f);
        result = NULL;
    }
    else {
        result = psyco_processor_run(
            (CodeBufferObject *)codebuf, (long *)args, &fr,
            psyco_complete_frame(le_frame_current(tstate)), func);
    }
    run_leave(tstate, &fr, &depth, NULL);
    for (i = 0; i < nargs; i++) Py_XDECREF(args[i]);
    Py_DECREF(func);
    return result;
}

#if LE_HAS_EVAL_FRAME_POPS
/* ceval instruments code for sys.monitoring as a frame of it starts
   (RESUME) or has an exception thrown in, so a frame resumed past RESUME
   (frames.c:psyco_resume_run) would run code that gives no events: a frame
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
              PyObject *builtins, co_report_t *mergepoints)
{
    PsycoObject *po;
    CodeBufferObject *volatile codebuf = NULL;
    le_compile_guard_t g;
    LE_COMPILE_BEGIN(LE_ENTER_CALL);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) == 0) {
        LE_PIECE_ENTER(le_piece_begin(x, NULL));
        le_compiler()->piece->entry = 1;
        po = PsycoObject_FromCode(co, globals, builtins, mergepoints,
                                  DEFAULT_RECURSION);
        codebuf = psyco_published_same(
            psyco_compile_code(po, PsycoObject_Ready(po)));
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_CALL);
    return codebuf;
}

#if ALL_CHECKS
/* A test's way onto a stack segment: f(*args) as le_run_frameless runs
   it, from code compiled for a segment, on a fresh one of 'size' bytes
   (segments.h:le_segment_test_call). Its C calls run on this stack. */
static __attribute__((noinline)) CodeBufferObject *
compile_segment_entry(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
                      PyObject *builtins, co_report_t *mergepoints)
{
    PsycoObject *po;
    CodeBufferObject *volatile codebuf = NULL;
    le_compile_guard_t g;
    LE_COMPILE_BEGIN(LE_ENTER_CALL);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) == 0) {
        LE_PIECE_ENTER(le_piece_begin(x, NULL));
        le_compiler()->piece->entry = 1;
        po = PsycoObject_FromCode(co, globals, builtins, mergepoints,
                                  DEFAULT_RECURSION);
        LOC_SEGMENT = vinfo_new(CompileTime_NewSk(sk_new(1, SkFlagFixed)));
        codebuf = psyco_published_same(
            psyco_compile_code(po, PsycoObject_Ready(po)));
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_CALL);
    return codebuf;
}

typedef struct {
    CodeBufferObject *codebuf;
    PyObject *const *args;
    FrameRuntime *fr;
    le_frame_t *chain;
    PyFunctionObject *func;
    PyObject *result;
} segment_run_t;

static void
segment_run(void *arg)
{
    segment_run_t *r = arg;
    r->result = psyco_processor_run(r->codebuf, (long *)r->args, r->fr,
                                    r->chain, r->func);
}

/* the entries compiled for a segment, by code object, each with the
   count of pieces freed when it was compiled: a mark since may have
   freed it */
static PyObject *segment_entries = NULL;

DEFINEFN PyObject *
le_run_on_segment(PyThreadState *tstate, PyFunctionObject *func,
                  PyObject *const *args, Py_ssize_t nargs, size_t size)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyObject *builtins = psy_get_builtins(func->func_globals);
    le_code_extra_t *x;
    co_report_t *mergepoints;
    PyObject *entry;
    segment_run_t r;
    FrameRuntime fr;
    le_depth_t depth;
    long page = sysconf(_SC_PAGESIZE);
    char *seg;
    Py_ssize_t i;
    if (builtins == NULL || (x = le_code_extra(co)) == NULL)
        return NULL;
    mergepoints = x->merge_points;
    if (mergepoints == NULL)
        mergepoints = psyco_analyse_code(co, x);
    if (mergepoints == NULL) {
        PyErr_SetString(PyExc_ValueError, "can't compile this code");
        return NULL;
    }
    if (segment_entries == NULL && (segment_entries = PyDict_New()) == NULL)
        return NULL;
    entry = PyDict_GetItem(segment_entries, (PyObject *)co);
    if (entry != NULL &&
        PyLong_AsLong(PyTuple_GET_ITEM(entry, 1)) == le_stat_marks[1])
        entry = PyTuple_GET_ITEM(entry, 0);
    else {
        PyObject *kept;
        entry = (PyObject *)compile_segment_entry(co, x, func->func_globals,
                                                  builtins, mergepoints);
        if (entry == NULL || entry == Py_None) {
            if (!PyErr_Occurred())
                PyErr_SetString(PyExc_ValueError, "no compiled entry");
            return NULL;
        }
        kept = Py_BuildValue("(Ol)", entry, le_stat_marks[1]);
        if (kept == NULL ||
            PyDict_SetItem(segment_entries, (PyObject *)co, kept) < 0) {
            Py_XDECREF(kept);
            return NULL;
        }
        Py_DECREF(kept);
    }
    seg = mmap(NULL, size + page, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    if (seg == MAP_FAILED)
        return PyErr_NoMemory();
    mprotect(seg, page, PROT_NONE); /* a guard page below */
    if (le_depth_enter(tstate, &depth, false)) {
        munmap(seg, size + page);
        return NULL;
    }
    Py_INCREF(func);
    for (i = 0; i < nargs; i++) Py_XINCREF(args[i]);
    psyco_frame_start_register(&fr);
    r.codebuf = (CodeBufferObject *)entry;
    r.args = args;
    r.fr = &fr;
    r.chain = psyco_complete_frame(le_frame_current(tstate));
    r.func = func;
    le_segment_test_call(segment_run, &r, seg + page, seg + page + size);
    run_leave(tstate, &fr, &depth, NULL);
    for (i = 0; i < nargs; i++) Py_XDECREF(args[i]);
    Py_DECREF(func);
    munmap(seg, size + page);
    return r.result;
}
#endif

/* every step of a generator or coroutine made from C comes through the
   hook: a face's runs compiled (face_step), any other goes on interpreted
   (and their frames have no caller between runs) */
#define LE_GENERATOR_FLAGS (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)

/* f_lasti's bytes, as le_lasti_of's inverse */
static int
lasti_offset(int lasti)
{
    return LE_HAS_LASTI_IN_INSTRUCTIONS && lasti > 0 ? lasti * LE_UNIT : lasti;
}

/* where a frame paused at f_lasti 'lasti' goes on */
static inline int
resume_start(int lasti)
{
#if LE_HAS_FRAME_INSTR_PTR
    /* the frame's place is the instruction it goes on with */
    return lasti_offset(lasti);
#else
    return lasti < 0 ? 0 : lasti_offset(lasti) + LE_UNIT;
#endif
}

/* the entry compiled for resuming 'f' after f_lasti, with 'nstack' stack
   items under the value sent; or, 'thrown', for raising the exception
   set as it is entered at f_lasti; NULL if out of memory */
static __attribute__((noinline)) CodeBufferObject *
compile_resume(le_frame_t *f, le_code_extra_t *x, co_report_t *mergepoints,
               int nstack, int thrown, bool segment)
{
    PyCodeObject *co = le_frame_code(f);
    PsycoObject *po;
    CodeBufferObject *volatile codebuf = NULL;
    le_compile_guard_t g;
    int lasti = le_frame_lasti(f);
#if LE_HAS_INTERPRETER_FRAME
    /* no blocks: handlers are the exception table's */
    int *blocks = NULL, nblocks = 0;
#else
    int blocks[3 * CO_MAXBLOCKS], i, nblocks = f->f_iblock;
    for (i = 0; i < nblocks; i++) {
        blocks[3 * i] = f->f_blockstack[i].b_type;
        blocks[3 * i + 1] = lasti_offset(f->f_blockstack[i].b_handler);
        blocks[3 * i + 2] = f->f_blockstack[i].b_level;
    }
#endif
    LE_COMPILE_BEGIN(LE_ENTER_CALL);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) == 0) {
        LE_PIECE_ENTER(le_piece_begin(x, NULL));
        le_compiler()->piece->entry = 1;
        int start = thrown ? lasti_offset(lasti) : resume_start(lasti);
        vinfo_t *unpushed;
        po = PsycoObject_FromGenFrame(
            co, le_frame_globals(f), le_frame_builtins(f), mergepoints,
            DEFAULT_RECURSION, start, nstack, blocks, nblocks, &unpushed);
        po->pr.thrown = thrown;
        if (segment)
            LOC_SEGMENT = vinfo_new(CompileTime_NewSk(sk_new(1, SkFlagFixed)));
        if (unpushed != NULL)
            codebuf = psyco_compile_code_dropping(po, PsycoObject_Ready(po),
                                                  unpushed);
        else
            codebuf = psyco_compile_code(
                po, start == 0 && !thrown ? PsycoObject_Ready(po) : NULL);
        codebuf = psyco_published_same(codebuf);
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_CALL);
    return codebuf;
}

/* the entries of a table of 'co': one per code unit, and two more
   (le_gen_layout_index) */
DEFINEFN long
le_gen_layout_slots(PyCodeObject *co)
{
    return le_code(co).size / LE_UNIT + 2;
}

DEFINEFN le_gen_layout_t *
le_gen_layout_of(PyCodeObject *co, le_code_extra_t *x)
{
    co_report_t *mergepoints;
    le_gen_layout_t *t;
    long n;
    /* code going cold keeps the table, emptied, for the compiled code
       that reads it, and drops the merge points */
    if (x->layout != NULL && x->merge_points != NULL)
        return x->layout;
    if (x->unresumable || !(co->co_flags & LE_GENERATOR_FLAGS) ||
        le_code_nlocalsplus(co) + co->co_stacksize > LE_FRAME_WORDS_MAX)
        return NULL;
    mergepoints = psyco_get_merge_points(co);
    if (mergepoints == NULL ||
        !(psyco_mp_flags(mergepoints) & MP_FLAGS_RESUMABLE)) {
        x->unresumable = 1;
        return NULL;
    }
    if (x->layout != NULL)
        return x->layout;
    n = le_gen_layout_slots(co);
    t = PyMem_Calloc(
        1, offsetof(le_gen_layout_t, entries) + n * sizeof(code_t *));
    if (t == NULL)
        return NULL;
    if ((t->blocks = PyMem_Calloc(n, sizeof(CodeBufferObject *))) == NULL) {
        PyMem_Free(t);
        return NULL;
    }
    x->layout_slots = n;
    return x->layout = t;
}

DEFINEFN void
le_gen_layout_arm(le_code_extra_t *x)
{
    le_gen_layout_t *t = x->layout;
    long i;
    for (i = 0; i < x->layout_slots; i++)
        if (t->entries[i] != NULL &&
            t->entries[i] == (code_t *)t->blocks[i]->codestart)
            t->entries[i] = le_touch_gen_glue;
}

/* the code of 't''s code object, whose record is 'x', ran: its entries go
   to their code again; the entry at 'i'. Out of line, so that
   le_gen_seg_entry stays small enough to be inlined where each start on a
   segment runs it. */
static __attribute__((noinline, cold)) code_t *
gen_touched(le_code_extra_t *x, le_gen_layout_t *t, long i)
{
    long j;
    for (j = 0; j < x->layout_slots; j++)
        if (t->entries[j] == le_touch_gen_glue)
            t->entries[j] = t->blocks[j]->codestart;
    LE_CODE_ENTERED(x);
    return t->entries[i];
}

/* le_gen_layout_index of the frame of a step from compiled code, which
   has moved its place off the yield (psyfunc.c:gen_send) */
static long
step_layout_index(le_frame_t *f)
{
#if LE_HAS_INTERPRETER_FRAME
    return le_gen_layout_index(f) -
           LE_GEN_RUN_STEP / (long)sizeof(_Py_CODEUNIT);
#else
    return le_gen_layout_index(f);
#endif
}

DEFINEFN code_t *
le_touch_gen_enter(void *frame)
{
    le_frame_t *f = frame;
    le_code_extra_t *x = le_code_extra_get(le_frame_code(f));
    le_gen_layout_t *t = x != NULL ? x->layout : NULL;
    long i = step_layout_index(f);
    if (t == NULL || i < 0 || i >= x->layout_slots ||
        t->entries[i] != le_touch_gen_glue)
        psyco_fatal_msg(
            "a generator entry's touch stub ran for no armed "
            "entry");
    return gen_touched(x, t, i);
}

DEFINEFN void
le_gen_layout_forget(le_code_extra_t *x, le_piece_t *p)
{
    le_gen_layout_t *t = x->layout;
    long i, n = x->layout_slots;
    if (t == NULL)
        return;
    /* the globals and builtins are kept: a generator record made for them
       is stepped without testing its own (psyfunc.c:gen_run_tests) */
#define IN_PIECE(b) \
    ((b) != NULL && (PyObject *)(b) != Py_None && (b)->piece == p)
    for (i = 0; i < n; i++) {
        if (IN_PIECE(t->blocks[i])) {
            t->blocks[i] = NULL;
            t->entries[i] = NULL;
        }
        if (t->throws != NULL && IN_PIECE(t->throws[i]))
            t->throws[i] = NULL;
    }
    if (IN_PIECE(t->seg_start))
        t->seg_start = NULL;
#undef IN_PIECE
}

/* the entry of the table 't' of the frame 'f''s code, whose record is 'x',
   at the frame's place, compiled now if this place has never resumed, for
   a frame with 'nstack' items on its stack; or NULL. 'thrown': the entry
   for a throw() at the place, which only C enters (face_step). */
static CodeBufferObject *
gen_entry(le_frame_t *f, le_code_extra_t *x, le_gen_layout_t *t, int nstack,
          int thrown)
{
    CodeBufferObject **blocks, *codebuf;
    long i;
    if (t->globals != le_frame_globals(f) ||
        t->builtins != le_frame_builtins(f))
        return NULL;
    if (thrown && t->throws == NULL &&
        (t->throws = PyMem_Calloc(le_gen_layout_slots(le_frame_code(f)),
                                  sizeof(CodeBufferObject *))) == NULL)
        return NULL;
    blocks = thrown ? t->throws : t->blocks;
    i = le_gen_layout_index(f);
    if (blocks[i] != NULL)
        return blocks[i] == (CodeBufferObject *)Py_None ? NULL : blocks[i];
#if !LE_HAS_EXCEPTION_TABLE
    /* a coroutine's yield in an exception handler (mergepoints.c:
       handler_yields_kept) resumes in ceval, which has the handler's
       blocks */
    if (psyco_in_handler(le_frame_code(f), resume_start(le_frame_lasti(f)))) {
        blocks[i] = (CodeBufferObject *)Py_None;
        return NULL;
    }
#endif
    /* an entry makes ceval's index words iterators itself
       (pycompiler.c:stack_words_taken); the first is compiled on a frame
       that has none */
    if (!le_frame_iterators_real(f, nstack))
        return NULL;
    codebuf = compile_resume(f, x, x->merge_points, nstack, thrown, false);
    if (codebuf == NULL)
        return NULL; /* out of memory */
    blocks[i] = codebuf;
    if (!thrown) {
        t->entries[i] = codebuf->codestart;
        LE_RELOC_SLOT(&t->entries[i]);
    }
    return codebuf;
}

DEFINEFN code_t *
le_gen_seg_entry(le_frame_t *f, code_t **entry)
{
    PyCodeObject *co = le_frame_code(f);
    le_code_extra_t *x = le_code_extra(co);
    le_gen_layout_t *t;
    CodeBufferObject *codebuf;
    bool takes_iter;
    int nstack;
    *entry = NULL;
    if (x == NULL || (t = x->layout) == NULL) {
        PyErr_Clear();
        return NULL;
    }
#if LE_HAS_INTERPRETER_FRAME
    /* the place the step moved off (psyfunc.c:gen_send), meanwhile */
    LE_FRAME_PLACE(f) =
        (_Py_CODEUNIT *)((char *)LE_FRAME_PLACE(f) - LE_GEN_RUN_STEP);
#endif
    *entry = t->entries[le_gen_layout_index(f)];
    if (*entry == le_touch_gen_glue)
        *entry = gen_touched(x, t, le_gen_layout_index(f));
    if (t->seg_start == NULL && x->merge_points != NULL &&
        t->globals == le_frame_globals(f) &&
        t->builtins == le_frame_builtins(f) &&
        le_gen_record_start_unit(co, &takes_iter) >= 0) {
        nstack = takes_iter ? 1 + LE_HAS_GET_ITER_INDEX : 0;
        codebuf = compile_resume(f, x, x->merge_points, nstack, 0, true);
        t->seg_start = codebuf != NULL ? codebuf : (CodeBufferObject *)Py_None;
    }
#if LE_HAS_INTERPRETER_FRAME
    LE_FRAME_PLACE(f) =
        (_Py_CODEUNIT *)((char *)LE_FRAME_PLACE(f) + LE_GEN_RUN_STEP);
#endif
    if (t->seg_start == NULL || t->seg_start == (CodeBufferObject *)Py_None)
        return NULL;
    return t->seg_start->codestart;
}

/* the value an async generator's yield in compiled code parked in its
   paused frame 'f' (pycompiler.c:yield_resumable), taken */
static inline PyObject *
agen_parked_take(le_frame_t *f)
{
    return le_frame_word_take(
        f, le_code_nlocalsplus(le_frame_code(f)) + le_frame_stack_depth(f));
}

DEFINEFN PyObject *
le_agen_parked_take(PyObject *gen)
{
#if LE_HAS_INTERPRETER_FRAME
    return agen_parked_take((le_frame_t *)((char *)gen + LE_GEN_FRAME_OFS));
#else
    return agen_parked_take(((PyGenObject *)gen)->gi_frame);
#endif
}

/* As LeCode_Run, for a face's frame, whose compiled code is given the
   frame and the value 'sent', which it takes, and reads the frame's words
   itself (vcompiler.c:PsycoObject_FromGenFrame): the 'nstack' items under
   the value, which the frame has again if the run never starts. The frame is
   left paused at a yield, or ended (le_gen_frame_end); gen_send_ex does the
   rest, with le_gen_frame_leave where the evaluator pops frames. A run
   'thrown' into that ends gives a frame object that outlives it the f_back
   ceval's throw would: walking the stack for the compiled caller cost
   contextlib's __exit__ five times the throw on 3.12. */
static inline PyObject *
face_run(PyThreadState *tstate, CodeBufferObject *codebuf, le_frame_t *f,
         PyObject *sent, int nstack, int thrown)
{
    FrameRuntime fr;
    le_depth_t depth;
    PyObject *result;
    bool popped;
    long args[2];
    extra_assert(RUN_ARGC(codebuf) == 2);
    if (le_depth_enter(tstate, &depth, false)) {
        Py_DECREF(sent);
        le_gen_frame_set_depth(f, nstack);
#if LE_HAS_EVAL_FRAME_POPS
        return le_gen_frame_leave(tstate, f, NULL, frame_done, !thrown);
#else
        return NULL;
#endif
    }
    run_enter(tstate, &fr, f);
    args[0] = (long)f;
    args[1] = (long)sent;
    le_gen_frame_run(f);
    result = psyco_processor_run(codebuf, args, &fr, f, NULL);
    if (result == psyco_async_gen_yielded && result != NULL) {
        /* an async generator's yield: its value as CPython's gives it */
        PyObject *v = agen_parked_take(f);
        Py_DECREF(result);
        result = psyco_async_gen_wrap(v);
        Py_DECREF(v);
    }
    /* ceval may have run it on to a yield or its end */
    popped = run_popped(&fr);
    if (!popped)
        le_gen_frame_end(f, result);
    run_leave(tstate, &fr, &depth, popped ? NULL : f);
    if (popped)
        return result;
#if LE_HAS_EVAL_FRAME_POPS
    result = le_gen_frame_leave(tstate, f, result, frame_done, !thrown);
#endif
    return result;
}

/* the entry to step the face's frame 'f' with when its place's entry
   isn't compiled yet, or its code's table can't be read at once: as
   le_code_to_run finds a function's, compiled now; NULL to step it in
   ceval. 'x' is its code's record, if it has one; 'nstack' items are on
   its stack under the value sent; 'thrown' as gen_entry's. */
static __attribute__((noinline)) CodeBufferObject *
face_entry(le_frame_t *f, le_code_extra_t *x, int nstack, int thrown)
{
    PyCodeObject *co = le_frame_code(f);
    le_gen_layout_t *t;
    if (le_code_nlocalsplus(co) + co->co_stacksize > LE_FRAME_WORDS_MAX)
        return NULL;
    if (x == NULL && (x = le_code_extra(co)) == NULL) {
        PyErr_Clear(); /* out of memory */
        return NULL;
    }
    LE_CODE_ENTERED(x);
    t = le_gen_layout_of(co, x);
    if (t == NULL) {
        if (x->unresumable) {
            /* generators stepped in a loop are mostly of one code: the
               last one found not resumable is answered without its
               record */
            le_gen_interpreted = co;
            le_gen_interpreted_x = x;
        }
        return NULL;
    }
    if (t->globals == NULL) {
        t->globals = le_frame_globals(f);
        t->builtins = le_frame_builtins(f);
    }
    return gen_entry(f, x, t, nstack, thrown);
}

/* face_entry for a throw(), whose exception is set aside while the entry
   is found or compiled */
static __attribute__((noinline)) CodeBufferObject *
face_throw_entry(le_frame_t *f, le_code_extra_t *x, int nstack)
{
    CodeBufferObject *entry;
    PyObject *type, *value, *tb;
    PyErr_Fetch(&type, &value, &tb);
    entry = face_entry(f, x, nstack, 1);
    PyErr_Clear(); /* out of memory: ceval raises the thrown one */
    PyErr_Restore(type, value, tb);
    return entry;
}

/* How the hook steps a face: a generator's, coroutine's or async
   generator's frame 'f' that gen_send_ex2 (gen_send_ex before 3.11) runs,
   or, 'thrown', has an exception thrown into (throw(), close()).
   FACE_RAN with what the step gave in '*result': its compiled entry at
   its place ran on it, compiled now on the place's first step, and a
   thrown exception was raised there first. FACE_THROW where a pending
   event raised as it was handled first, as ceval's resume handles it:
   ceval throws that in at the place. FACE_CEVAL where ceval steps it:
   tracing, frame locals made, code that runs interpreted, globals other
   than the table's, or a throw before its first run. */
enum { FACE_CEVAL, FACE_RAN, FACE_THROW };

#if ALL_CHECKS
DEFINEVAR long le_stat_gen_throws;
#endif

static inline int
face_step(PyThreadState *tstate, le_frame_t *f, int thrown, PyObject **result)
{
    PyCodeObject *co = le_frame_code(f);
    int pushed, nstack;
    le_code_extra_t *x;
    le_gen_layout_t *t;
    CodeBufferObject *entry = NULL, **entries;
    PyObject *sent;
    if (co == le_gen_interpreted || !le_frame_is_gen(f) ||
        le_tracing_now(tstate, co) || le_frame_locals(f) != NULL ||
        (thrown && !le_gen_frame_started(f)))
        return FACE_CEVAL;
    pushed = le_gen_frame_sent_pushed(f);
    nstack = le_frame_stack_depth(f) - pushed;
    x = le_code_extra_get(co);
    t = x != NULL ? x->layout : NULL;
    entries = t == NULL ? NULL : thrown ? t->throws : t->blocks;
    if (entries != NULL && t->globals == le_frame_globals(f) &&
        t->builtins == le_frame_builtins(f))
        entry = entries[le_gen_layout_index(f)];
    if (entry == NULL)
        entry = thrown ? face_throw_entry(f, x, nstack)
                       : face_entry(f, x, nstack, 0);
    else if (entry == (CodeBufferObject *)Py_None)
        entry = NULL;
    else
        LE_CODE_ENTERED(x);
    if (entry == NULL)
        return FACE_CEVAL;
    /* ceval's throw goes to the exception at once, with no pending
       events handled; a resume handles them with the frame the thread's
       innermost, as ceval's does: a signal handler is given it */
    if (!thrown && le_eval_breaker_pending(tstate)) {
        int handled;
        le_frame_push(tstate, f);
        handled = le_eval_breaker_at_entry(tstate, co, le_frame_resume_pos(f));
        le_frame_set_current(tstate, le_frame_back(f));
        if (handled < 0)
            return FACE_THROW;
    }
    /* the value sent, as gen_send_ex pushed it, or None */
    if (pushed)
        sent = le_frame_word_take(f, le_code_nlocalsplus(co) + nstack);
    else {
        sent = Py_None;
        Py_INCREF(sent);
    }
    if (thrown)
        LE_STAT(le_stat_gen_throws++);
    *result = face_run(tstate, entry, f, sent, nstack, thrown);
    return FACE_RAN;
}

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
   (le_frameless_vectorcall): 0 if not, as with cells, whose cells would
   have to be made, or a generator, which keeps its frame; 2 where only
   positional arguments are taken, which a call that gives as many needs
   nothing bound for, else 1 */
static char
frameless_suits(PyCodeObject *co)
{
    if ((co->co_flags & (CO_OPTIMIZED | CO_NEWLOCALS)) !=
            (CO_OPTIMIZED | CO_NEWLOCALS) ||
        (co->co_flags & (LE_GENERATOR_FLAGS | CO_ITERABLE_COROUTINE)) ||
        le_code_ncells(co) != 0 || le_code_nfrees(co) != 0 ||
        frameless_words(co) > LE_FRAMELESS_ARGS)
        return 0;
    return frameless_words(co) == co->co_argcount ? 2 : 1;
}
#else
#define frameless_suits(co) 0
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
                    compile_entry(co, x, globals, builtins, mergepoints);
                if (codebuf == NULL)
                    return NULL; /* out of memory: this call runs interpreted
                                  */
                entry_point = (PyObject *)codebuf;
                Py_INCREF(entry_point);
                x->entry_point = entry_point;
                x->entry_globals = globals;
                x->entry_builtins = builtins;
                x->frameless =
                    entry_point != Py_None ? frameless_suits(co) : 0;
            }
            if (entry_point != Py_None && x->entry_globals == globals &&
                x->entry_builtins == builtins) {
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

static PyObject *
le_frameless_vectorcall(PyObject *callable, PyObject *const *args,
                        size_t nargsf, PyObject *kwnames)
{
    PyFunctionObject *func = (PyFunctionObject *)callable;
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    le_code_extra_t *x = le_code_extra_get(co);
    PyThreadState *tstate = PyThreadState_GET();
    Py_ssize_t n = PyVectorcall_NARGS(nargsf);
    PyObject *bound[LE_FRAMELESS_ARGS], *held[LE_FRAMELESS_ARGS], *result;
    int nheld = 0, k;
    if (tstate->interp != frameless_interp || le_tracing_now(tstate, co) ||
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
        le_ex_callee != NULL ||
#endif
        func->func_globals != x->entry_globals ||
        /* the handler sees the frame as Python's innermost, which a
           frameless run has none of until its code runs */
        le_eval_breaker_due_at_entry(tstate, co, 0) ||
        frameless_builtins(tstate, func) != x->entry_builtins)
        goto cpython;
    if (x->frameless != 2 || kwnames != NULL || n != co->co_argcount) {
        nheld = frameless_bind(func, co, bound, args, n, kwnames, held);
        if (nheld < 0)
            goto cpython;
        args = bound;
    }
    LE_CODE_ENTERED(x); /* entered, as through the hook */
    result = le_run_frameless(tstate, x->entry_point, func, args,
                              frameless_words(co));
    for (k = 0; k < nheld; k++) Py_DECREF(held[k]);
    return result;
cpython:
    PyErr_Clear(); /* frameless_builtins' lookup: the original raises it */
    return function_vectorcall(callable, args, nargsf, kwnames);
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
   already, unchanged, is not it. */
static PyObject *
eval_from_callee(PyThreadState *ts, le_frame_t *f, int throwflag)
{
    PyCodeObject *co = le_frame_code(f);
    le_frame_t *caller = le_frame_current(ts);
    PyObject *before = le_gc_youngest(ts), *o, *result;
    int was = psyco_frame_popped_from(before, co, caller);
    PyFrameObject *back;
    result = original_eval_frame(ts, f, throwflag);
    o = le_gc_youngest(ts);
    if ((o == before && was) || !psyco_frame_popped_from(o, co, caller))
        return result;
    back = psyco_frame_callee_back();
    if (back != NULL)
        Py_XSETREF(((PyFrameObject *)o)->f_back, back);
    return result;
}
#endif

#if LE_HAS_INTERPRETER_FRAME
#if !LE_HAS_EVAL_FRAME_POPS
/* A generator's run that ended (returned or raised) in a direct step,
   left for gen_send_ex2 to finish as it finishes any run: the frame, and
   what the run gave, which the hook gives back at once (LeEval_EvalFrame).
   Not per thread: the GIL is held from setting them to the hook. */
static le_frame_t *gen_ending_frame;
static PyObject *gen_ending_result;
#endif

#if !LE_HAS_EVAL_FRAME_POPS
/* A direct step's run of 'gen' that returned, its frame 'f' unlinked,
   ended as gen_send_ex2 ends it, without going back through it: where the
   frame has no object, which _PyFrame_Clear would have to hand its words
   to, 1 with the frame cleared; else 0, for gen_send_ex2 to end it. */
static int
gen_returned_clear(PyGenObject *gen, le_frame_t *f)
{
    int k, n;
    if (f->frame_obj != NULL)
        return 0;
    Py_CLEAR(gen->gi_exc_state.exc_value);
    gen->gi_frame_state = FRAME_CLEARED;
    n = LE_FRAME_CODE(f)->co_nlocalsplus + le_frame_stack_depth(f);
    for (k = 0; k < n; k++) Py_XDECREF(le_frame_word_take(f, k));
    Py_CLEAR(f->f_locals);
#if LE_HAS_FRAME_FUNCOBJ
    Py_DECREF(LE_FRAME_FUNCOBJ(f));
#else
    Py_DECREF(f->f_func);
#endif
    Py_DECREF(LE_FRAME_CODE(f));
    return 1;
}
#endif

/* The rest of a step compiled code made itself (psyfunc.c:psyco_gen_step)
   whose run didn't pause at a yield in compiled code, as gen_send_ex2
   finishes a run: here the frame was never the thread's innermost, and
   the depth is counted back already. Where ceval ran it on
   (psyco_resume_run) and the evaluator pops frames, ceval has left it as
   gen_send_ex2 expects, its exception state unlinked. A record that
   didn't escape is finished by genrecord.c. */
static PyObject *
gen_step_end(PyThreadState *ts, PyObject *self, PyObject *result);

DEFINEFN PyObject *
le_gen_step_end(PyThreadState *ts, PyObject *self, PyObject *result)
{
#if LE_HAS_INTERPRETER_FRAME
    if (Py_TYPE(self) == &le_gen_record_type) {
        PyObject *face = le_gen_record_face(self);
        int paused;
        if (face == NULL && le_gen_record_ran_in_ceval(self)) {
            result = gen_step_end(ts, self, result);
            if (le_gen_record_after_ceval(self) < 0)
                Py_CLEAR(result);
            return result;
        }
        /* a face made at its pause is finished as the record would be */
        result = le_gen_record_finish(ts, face != NULL ? face : self, result,
                                      &paused);
        if (paused || result == NULL)
            return result;
        if (result != Py_None)
            _PyGen_SetStopIterationValue(result);
        Py_DECREF(result);
        return NULL;
    }
#endif
    return gen_step_end(ts, self, result);
}

static PyObject *
gen_step_end(PyThreadState *ts, PyObject *self, PyObject *result)
{
    PyGenObject *gen = (PyGenObject *)self;
    le_frame_t *f =
        (le_frame_t *)((char *)gen + offsetof(PyGenObject, gi_iframe));
#if LE_HAS_EVAL_FRAME_POPS
    if (gen->gi_exc_state.previous_item != NULL) {
        le_gen_frame_end(f, result);
        result = le_gen_frame_leave(ts, f, result, frame_done, 1);
    }
    if (LE_GEN_PAUSED(gen->gi_frame_state) || result == NULL)
        return result;
    if (result != Py_None)
        _PyGen_SetStopIterationValue(result);
    Py_DECREF(result);
    return NULL;
#else
    le_gen_frame_end(f, result);
    ts->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    f->previous = NULL;
    if (LE_GEN_PAUSED(gen->gi_frame_state))
        return result;
    if (result != NULL && gen_returned_clear(gen, f)) {
        if (result != Py_None)
            _PyGen_SetStopIterationValue(result);
        Py_DECREF(result);
        return NULL;
    }
    gen->gi_frame_state = FRAME_SUSPENDED;
    gen_ending_frame = f;
    gen_ending_result = result;
    return PyGen_Type.tp_iternext(self);
#endif
}

/* gen_iternext and gen_send differ only in a return of None, where
   send raises StopIteration */
DEFINEFN PyObject *
le_gen_step_send_end(PyThreadState *ts, PyObject *self, PyObject *result)
{
    result = le_gen_step_end(ts, self, result);
    if (result == NULL && !PyErr_Occurred())
        PyErr_SetNone(PyExc_StopIteration);
    return result;
}

/* le_gen_step_send_status of a generator, not a record */
static __attribute__((noinline)) int
gen_step_send_status(PyThreadState *ts, PyObject *self, PyObject *result,
                     PyObject *out[])
{
    PyGenObject *gen = (PyGenObject *)self;
    le_frame_t *f =
        (le_frame_t *)((char *)gen + offsetof(PyGenObject, gi_iframe));
#if LE_HAS_EVAL_FRAME_POPS
    if (gen->gi_exc_state.previous_item != NULL) {
        le_gen_frame_end(f, result);
        result = le_gen_frame_leave(ts, f, result, frame_done, 1);
    }
    if (result == NULL)
        return -1;
    out[0] = result;
    return LE_GEN_PAUSED(gen->gi_frame_state);
#else
    PySendResult r;
    le_gen_frame_end(f, result);
    ts->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    f->previous = NULL;
    if (LE_GEN_PAUSED(gen->gi_frame_state)) {
        out[0] = result;
        return 1;
    }
    if (result != NULL && gen_returned_clear(gen, f)) {
        out[0] = result;
        return 0;
    }
    /* gen_send_ex2 finishes the run, as for le_gen_step_end, sending
       None as the hook takes it back: through the generator type's
       am_send, which an async generator, laid out as one, lacks */
    gen->gi_frame_state = FRAME_SUSPENDED;
    gen_ending_frame = f;
    gen_ending_result = result;
    r = PyGen_Type.tp_as_async->am_send(self, Py_None, &out[0]);
    if (r == PYGEN_ERROR)
        return -1;
    return r == PYGEN_NEXT;
#endif
}

/* le_gen_step_send_status, inlined into a chain's steps, whose levels are
   records but where one escaped */
static inline int
step_send_status(PyThreadState *ts, PyObject *self, PyObject *result,
                 PyObject *out[])
{
#if LE_HAS_INTERPRETER_FRAME
    if (Py_TYPE(self) == &le_gen_record_type) {
        PyObject *face = le_gen_record_face(self);
        int paused;
        if (face == NULL && le_gen_record_ran_in_ceval(self)) {
            paused = gen_step_send_status(ts, self, result, out);
            if (le_gen_record_after_ceval(self) < 0 && paused >= 0) {
                Py_DECREF(out[0]);
                paused = -1;
            }
            return paused;
        }
        /* a face made at its pause is finished as the record would be */
        result = le_gen_record_finish(ts, face != NULL ? face : self, result,
                                      &paused);
        if (result == NULL)
            return -1;
        out[0] = result;
        return paused;
    }
#endif
    return gen_step_send_status(ts, self, result, out);
}

DEFINEFN int
le_gen_step_send_status(PyThreadState *ts, PyObject *self, PyObject *result,
                        PyObject *out[])
{
    return step_send_status(ts, self, result, out);
}
#endif

/* any other frame */
static __attribute__((noinline)) PyObject *
LeFunc_Eval(PyThreadState *tstate, le_frame_t *frame, int throwflag)
{
    PyObject *result, *entry_point;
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
    else {
        result = original_eval_frame(tstate, frame, throwflag);
#if LE_HAS_EVAL_FRAME_POPS
        /* ceval has popped the frame, giving one that outlives it its
           caller's frame object */
        psyco_frame_back_stands(le_frame_current(tstate));
#endif
    }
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
        PyObject *result;
        int how;
#if LE_HAS_INTERPRETER_FRAME && !LE_HAS_EVAL_FRAME_POPS
        if (frame == gen_ending_frame) {
            /* the value gen_send_ex2 sent */
            LE_FRAME_WORD(frame, --frame->stacktop) = NULL;
            Py_DECREF(Py_None);
            gen_ending_frame = NULL;
            return gen_ending_result;
        }
#endif
#if LE_HAS_INTERPRETER_FRAME
        le_frame_t *back = le_frame_current(tstate);
        if (!throwflag && !le_frame_is_gen(frame)) {
            /* the call of a generator function: LeJIT makes its face */
            bool made;
#if LE_HAS_EVAL_FRAME_POPS
            result = le_face_of_call(tstate, frame, frame_done, &made);
#else
            result = le_face_of_call(tstate, frame, NULL, &made);
#endif
            if (made)
                return result;
        }
        how = face_step(tstate, frame, throwflag, &result);
        if (how != FACE_RAN)
            result = original_eval_frame(tstate, frame,
                                         throwflag || how == FACE_THROW);
        /* a frame object that outlives its generator's ended run has its
           caller's frame object as f_back (the first run, which makes the
           generator, runs on the thread's frame) */
        if (result == NULL || (le_frame_is_gen(frame) &&
                               !LE_GEN_PAUSED(*le_frame_gen_state(frame))))
            psyco_frame_back_stands(back);
        return result;
#else
        /* gen_send_ex unlinks the frame's f_back after each run */
        how = face_step(tstate, frame, throwflag, &result);
        if (how == FACE_RAN)
            return result;
        return original_eval_frame(tstate, frame,
                                   throwflag || how == FACE_THROW);
#endif
    }
    return LeFunc_Eval(tstate, frame, throwflag);
}

/* the eval hook: ceval's count, which frames ceval runs read, given the
   compiled levels of the code that entered C (mechanisms/recursion.h:
   le_depth_count) */
static PyObject *
LeEval_EvalFrame(PyThreadState *tstate, le_frame_t *frame, int throwflag)
{
    le_depth_t d;
    PyObject *result;
    /* a thread is listed when LeJIT first sees it: its first frame */
    le_thread_state_enter();
    le_depth_count(tstate, &d, false);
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
        PyObject *result;
        int how = face_step(PyThreadState_GET(), frame, throwflag, &result);
        if (how == FACE_RAN)
            return result;
        return original_eval_frame(frame, throwflag || how == FACE_THROW);
    }
    return LeFunc_Eval(frame, throwflag);
}

/* the eval hook: ceval's count, which frames ceval runs read, given the
   compiled levels of the code that entered C (mechanisms/recursion.h:
   le_depth_count) */
static PyObject *
LeEval_EvalFrame(PyFrameObject *frame, int throwflag)
{
    PyThreadState *tstate = PyThreadState_GET();
    le_depth_t d;
    PyObject *result;
    /* a thread is listed when LeJIT first sees it: its first frame */
    le_thread_state_enter();
    le_depth_count(tstate, &d, false);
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

#if !LE_HAS_INTERPRETER_FRAME

/* The rest of a step compiled code made itself (psyfunc.c:psyco_gen_step)
   whose run didn't pause at a yield in compiled code, as gen_send_ex
   finishes a run: 1 if it paused after all; else 0, its frame let go
   (one something else holds tracked from now on, as a virtual
   generator's record's is not before), and StopIteration raised by the
   body made RuntimeError. */
static int
gen_direct_finish(PyThreadState *ts, PyGenObject *gen, PyObject *result)
{
    PyFrameObject *f = gen->gi_frame;
    le_gen_frame_end(f, result);
    ts->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
#if !LE_HAS_FRAME_STATE
    gen->gi_running = 0;
#endif
    Py_CLEAR(f->f_back);
    if (result != NULL && le_gen_frame_paused(f))
        return 1;
    if (result == NULL && PyErr_ExceptionMatches(PyExc_StopIteration))
        _PyErr_FormatFromCause(PyExc_RuntimeError, "%s",
                               PyCoro_CheckExact(gen)
                                   ? LE_MSG_CORO_STOP_ITERATION
                                   : LE_MSG_GENERATOR_STOP_ITERATION);
    Py_CLEAR(gen->gi_exc_state.exc_type);
    Py_CLEAR(gen->gi_exc_state.exc_value);
    Py_CLEAR(gen->gi_exc_state.exc_traceback);
    f->f_gen = NULL;
    gen->gi_frame = NULL;
    if (Py_REFCNT(f) > 1 && !LE_GC_IS_TRACKED(f))
        PyObject_GC_Track(f);
    Py_DECREF(f);
    return 0;
}

DEFINEFN PyObject *
le_gen_step_end(PyThreadState *ts, PyObject *self, PyObject *result)
{
    if (gen_direct_finish(ts, (PyGenObject *)self, result) || result == NULL)
        return result;
    if (result != Py_None)
        _PyGen_SetStopIterationValue(result);
    Py_DECREF(result);
    return NULL;
}

DEFINEFN PyObject *
le_gen_step_send_end(PyThreadState *ts, PyObject *self, PyObject *result)
{
    result = le_gen_step_end(ts, self, result);
    if (result == NULL && !PyErr_Occurred())
        PyErr_SetNone(PyExc_StopIteration);
    return result;
}

DEFINEFN int
le_gen_step_send_status(PyThreadState *ts, PyObject *self, PyObject *result,
                        PyObject *out[])
{
    int paused = gen_direct_finish(ts, (PyGenObject *)self, result);
    if (result == NULL)
        return -1;
    out[0] = result;
    return paused;
}
#endif
#if !LE_HAS_INTERPRETER_FRAME
#define step_send_status le_gen_step_send_status
#endif

/* A paused chain of records stepped at its innermost: the levels between
   would only pass the value sent down and the value yielded up, so they
   are skipped. They are counted for recursion as CPython counts them, and
   frames.c lists them while the step runs (frames.c:visit_skipped). A
   level that ends hands its outcome to its parent, which runs on from
   its yield from: one level at a time, as CPython's chain ends. The
   outcome is kept only while the parent's resume goes straight to the
   send that takes it, where nothing else runs. */

PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyObject *);

DEFINEVAR PyObject *le_gen_chain_ended = NULL;
/* the outcome kept, and the function of the level that ended, which its
   cleared frame no longer names (chain_throw) */
static PyObject *chain_value, *chain_exc[3], *chain_func;

DEFINEFN int
le_gen_chain_take(PyObject *out[])
{
    le_gen_chain_ended = NULL;
    Py_CLEAR(chain_func);
    if (chain_value != NULL) {
        out[0] = chain_value;
        chain_value = NULL;
        return 0;
    }
    PyErr_Restore(chain_exc[0], chain_exc[1], chain_exc[2]);
    return -1;
}

/* the outcome 'st' (as le_iter_send's, ended) of the level 'g', whose
   function was 'func' (a reference given, or NULL), kept */
static void
chain_keep(PyGenObject *g, int st, PyObject *out[], PyObject *func)
{
    le_gen_chain_ended = (PyObject *)g;
    chain_func = func;
    if (st == 0)
        chain_value = out[0];
    else
        PyErr_Fetch(&chain_exc[0], &chain_exc[1], &chain_exc[2]);
}

/* an outcome kept that no send took, dropped */
static void
chain_drop_kept(void)
{
    PyObject *out[1];
    if (le_gen_chain_ended == NULL)
        return;
    if (le_gen_chain_take(out) == 0)
        Py_DECREF(out[0]);
    else
        PyErr_Clear();
}

#if LE_HAS_INTERPRETER_FRAME
#define CHAIN_FRAME(g) ((le_frame_t *)((char *)(g) + LE_GEN_FRAME_OFS))
#else
#define CHAIN_FRAME(g) ((g)->gi_frame)
#endif

/* whether level g is a record that still holds its state, not its face */
static inline bool
chain_is_record(PyGenObject *g)
{
    return Py_TYPE(g) == &le_gen_record_type &&
           le_gen_record_face((PyObject *)g) == NULL;
}

#define chain_level le_gen_level

/* How many levels below the top a chain's walk may go. Where ceval's yield
   from resumes a frame without testing the limit, as many as it lists:
   the step of the top made the top's test (psyfunc.c:gen_send). Else no
   more than the thread may enter, the top's own level taken. */
static inline int
chain_room(PyThreadState *ts)
{
#if LE_HAS_SEND_GEN_SKIPS_RECURSION_TEST
    (void)ts;
    return LE_GEN_CHAIN_MAX;
#else
    int room = le_depth_room(ts, LE_GEN_CHAIN_MAX + 1) - 1;
    return room > LE_GEN_CHAIN_MAX ? LE_GEN_CHAIN_MAX : room;
#endif
}

/* The chain whose levels a step last walked: its top, and its levels
   known_lv[0] (the top) to known_lv[known_k], each paused at the yield
   from that steps the next, every one a record of the top's code. A step
   of the same top walks on from known_lv[known_k] only, so that a deep
   chain is walked once, not at each step. Its levels above known_k don't
   run but by the chain's own steps, which keep it as levels end; a step
   of another top's chain replaces it, and a face made or the top closed
   forgets it (genrecord.c). */
DEFINEVAR PyObject *le_gen_chain_known = NULL;
static int known_k;
static PyGenObject *known_lv[LE_GEN_CHAIN_MAX + 1];

/* The levels of the chain from the record 'top' down, in known_lv: k
   returned, known_lv[k] the innermost. A level's word names the next
   while it is paused at that yield from (pycompiler.c:yield_resumable); the
   walk goes on while the next is a record, and, where sys.monitoring has
   tools of a code's own, its code has no monitoring data. No deeper than
   chain_room allows, so that where ceval tests each level RecursionError
   comes from the innermost's own yield from, where CPython raises it.
   '*mixed' is LE_GEN_CHAIN_MIXED where the levels' code is not all the
   top's, else 0; such a chain is not kept. */
static int
chain_known_walk(PyThreadState *ts, PyGenObject *top, uintptr_t *mixed)
{
    int k = 0, room = chain_room(ts);
#if LE_HAS_MONITORING
    PyCodeObject *co = le_frame_code(CHAIN_FRAME(top));
#endif
    PyGenObject *g, *c;
    *mixed = 0;
    if (le_gen_chain_known == (PyObject *)top)
        k = known_k <= room ? known_k : room > 0 ? room : 0;
    else
        known_lv[0] = top;
    /* a record held at a yield from is paused while its holder is, and
       one that a frame object was made for escapes at its pause or the
       step's end: that it is still a record says enough */
    for (g = known_lv[k]; k < room; k++, g = c) {
        c = (PyGenObject *)g->gi_weakreflist;
        if (c == NULL || ((uintptr_t)c & LE_GEN_CHAIN_TOP) ||
            !chain_is_record(c))
            break;
#if LE_HAS_MONITORING
        if (le_frame_code(CHAIN_FRAME(c)) != co) {
            co = le_frame_code(CHAIN_FRAME(c));
            if (co->_co_monitoring != NULL)
                break;
            *mixed = LE_GEN_CHAIN_MIXED;
        }
#endif
        known_lv[k + 1] = c;
    }
    le_gen_chain_known = *mixed ? NULL : (PyObject *)top;
    known_k = k;
    return k;
}

/* the levels of the chain from 'top' down, as chain_known_walk finds
   them, copied into lv: k returned. '*one' is the code of every level, if
   they share one, else NULL. */
static int
chain_walk(PyThreadState *ts, PyGenObject *top, PyGenObject **lv,
           PyCodeObject **one)
{
    uintptr_t mixed;
    int k;
    lv[0] = top;
    *one = NULL;
    if (!chain_is_record(top))
        return 0;
    k = chain_known_walk(ts, top, &mixed);
    memcpy(lv, known_lv, (k + 1) * sizeof(*lv));
    if (!mixed)
        *one = le_frame_code(CHAIN_FRAME(top));
    return k;
}

/* the chain of 'top' kept with lv[k] its innermost, where it is still the
   one known: its levels above k have not run since it was walked */
static inline void
chain_known_at(PyGenObject *top, int k)
{
    if (le_gen_chain_known == (PyObject *)top)
        known_k = k;
}

/* The compiled entry of the paused level whose frame is 'f' at its place
   (gen_entry), compiled now if this place has never resumed, or NULL: its
   globals aren't its table's, it has a locals mapping, or the entry can't
   be compiled. */
static CodeBufferObject *
chain_entry(le_frame_t *f)
{
    le_code_extra_t *x = le_code_extra_get(le_frame_code(f));
    if (x == NULL || x->layout == NULL || x->merge_points == NULL ||
        (LE_CODE_ENTERED(x), 0) || le_frame_locals(f) != NULL)
        return NULL;
    return gen_entry(f, x, x->layout, le_frame_stack_depth(f), 0);
}

/* One step of the paused level 'g' from C, as compiled code makes it
   (psyfunc.c:gen_send), on the compiled entry at its place: sent 'sent'
   (borrowed). Tracing, the eval hook and pending events are the chain
   step's to have tested, and the level is counted as ceval resumes it
   from its parent's yield from or by the return into it. As le_iter_send;
   -2, with nothing done, where it has no entry there (chain_entry). */
static int
chain_run(PyThreadState *ts, PyGenObject *g, PyObject *sent, PyObject *out[])
{
    le_frame_t *f;
    CodeBufferObject *codebuf;
    g = chain_level(g);
    /* a level paused on its segment keeps its words there */
    if (Py_TYPE(g) == &le_gen_record_type &&
        *le_gen_seg_word((le_gen_record_t *)g) != NULL)
        le_gen_seg_spill((PyObject *)g);
    f = CHAIN_FRAME(g);
    codebuf = chain_entry(f);
    FrameRuntime fr;
    le_depth_t depth;
    PyObject *result;
    long args[2];
    if (codebuf == NULL)
        return -2;
    if (le_depth_enter(ts, &depth, LE_HAS_SEND_GEN_SKIPS_RECURSION_TEST))
        return -1;
    /* as gen_send_ex2 starts the run */
#if !LE_HAS_INTERPRETER_FRAME
    Py_XINCREF(ts->frame);
    f->f_back = ts->frame;
#if !LE_HAS_FRAME_STATE
    g->gi_running = 1;
#endif
#endif
    g->gi_exc_state.previous_item = ts->exc_info;
    ts->exc_info = &g->gi_exc_state;
#if LE_HAS_INTERPRETER_FRAME
    g->gi_frame_state = FRAME_EXECUTING;
#endif
    run_enter(ts, &fr, f);
    le_gen_frame_run(f);
    args[0] = (long)f;
    Py_INCREF(sent);
    args[1] = (long)sent;
    result = psyco_processor_run(codebuf, args, &fr, f, NULL);
    run_leave(ts, &fr, &depth, fr.popped ? NULL : f);
    return step_send_status(ts, (PyObject *)g, result, out);
}

/* The level 'p' can't run compiled (chain_run) where the level 'e' its
   yield from steps ended, with 'st' (0 with out[0], -1 with the exception
   set): CPython's throw() hands p's yield from that outcome, as the end
   of its send. e, a record whose function was 'func', is made an ended
   generator first, for p's yield from to throw into. As le_iter_send. */
static int
chain_throw(PyGenObject *p, PyGenObject *e, PyObject *func, int st,
            PyObject *out[])
{
    PyObject *t, *v, *tb, *gen, *res;
    if (st == 0) {
        _PyGen_SetStopIterationValue(out[0]);
        Py_DECREF(out[0]);
    }
    PyErr_Fetch(&t, &v, &tb);
    PyErr_NormalizeException(&t, &v, &tb);
    if (tb != NULL)
        PyException_SetTraceback(v, tb);
    if ((gen = le_gen_record_escape((PyObject *)e, func)) != NULL) {
        Py_DECREF(gen);
        gen = le_gen_record_real((PyObject *)p);
    }
    res = gen == NULL ? NULL : PyObject_CallMethod(gen, "throw", "O", v);
    Py_XDECREF(gen);
    Py_DECREF(t);
    Py_DECREF(v);
    Py_XDECREF(tb);
    if (res != NULL) {
        out[0] = res;
        return 1;
    }
    if (!PyErr_ExceptionMatches(PyExc_StopIteration))
        return -1;
    PyErr_Fetch(&t, &v, &tb);
    PyErr_NormalizeException(&t, &v, &tb);
    out[0] = PyObject_GetAttrString(v, "value");
    Py_DECREF(t);
    Py_DECREF(v);
    Py_XDECREF(tb);
    return out[0] == NULL ? -1 : 0;
}

/* whether a tool may want the yields of the levels above lv[j], which
   share the code 'one' (or NULL) */
static bool
chain_traced(PyThreadState *ts, PyGenObject **lv, int j, PyCodeObject *one)
{
#if LE_HAS_MONITORING
    if (*(const uint64_t *)le_monitoring_version_address() != le_quiet_version)
        return true;
    if (one != NULL)
        return one->_co_monitoring != NULL;
    while (j-- > 0)
        if (le_frame_code(CHAIN_FRAME(chain_level(lv[j])))->_co_monitoring !=
            NULL)
            return true;
    return false;
#else
    (void)lv;
    (void)j;
    (void)one;
    return le_tracing_now(ts, NULL);
#endif
}

/* The skipped level 'g' yields out[0], which the level below it yielded,
   as its yield from would: its yield's events where a tool wants them.
   As le_iter_send, out[0] what it yields. */
static int
chain_yield(PyThreadState *ts, PyGenObject *g, PyObject *out[])
{
    g = chain_level(g);
#if LE_HAS_INTERPRETER_FRAME
    /* ceval runs its yield from the YIELD_VALUE, with the value as the
       send pushes it, as it goes on from SEND: the value's events and
       anything a tool's error starts are CPython's own */
    le_frame_t *f = CHAIN_FRAME(g);
    PyCodeObject *co = le_frame_code(f), *was = le_gen_interpreted;
    PyObject *w = out[0], *gen;
    int st;
    if (!le_tracing_now(ts, co))
        return 1;
    gen = le_gen_record_real((PyObject *)g);
    if (gen == NULL) {
        Py_DECREF(w);
        return -1;
    }
    f = CHAIN_FRAME((PyGenObject *)gen); /* moved to the face */
#if LE_HAS_MONITORING
    if (le_code_instrument(f) < 0) {
        Py_DECREF(gen);
        Py_DECREF(w);
        return -1;
    }
#endif
    LE_FRAME_PLACE(f) -= 1;
    le_gen_interpreted = co; /* ceval's, not a compiled resume */
    st = le_iter_send(gen, w, out);
    le_gen_interpreted = was;
    Py_DECREF(gen);
    Py_DECREF(w);
    return st;
#else
    /* its 'return' events, the frame as ceval's yield from leaves it */
    if (psyco_trace_yield(g->gi_frame, out[0]) < 0) {
        Py_CLEAR(out[0]);
        return -1;
    }
    return 1;
#endif
}

/* the thread's count holds 'n' levels more than the step's own */
static inline void
chain_count(PyThreadState *ts, int *added, int n)
{
    le_depth_levels_add(ts, n - *added);
    *added = n;
}

/* the record 'g' of the chain whose top is 'top' has run: its word's tag
   (chain_steps, le_gen_chain_enter) taken off, if a pause didn't replace
   it, and the levels a frame walk marked meanwhile put back */
static void
chain_ran(PyGenObject *g, PyObject *top)
{
    if (chain_is_record(g) &&
        ((uintptr_t)g->gi_weakreflist & LE_GEN_CHAIN_TOP))
        g->gi_weakreflist = NULL;
    if (psyco_gen_chain_marks)
        psyco_gen_chain_unmark(top, 0);
}

/* lv[j] has not run yet in chain_steps */
#define CHAIN_TO_RUN 2

/* The chain lv[0] (the top) to lv[k] stepped on from lv[j], whose outcome
   is 'st' (as le_iter_send's) where it has run, else CHAIN_TO_RUN, sent
   'sent', or where 'ended' the outcome of lv[j + 1], kept; '*one' as
   chain_walk gives it. 'added' levels above the step's own are counted,
   and 'func' is lv[j]'s function (a reference taken, or NULL). Ends go up
   one level at a time; yields where a tool may want them. */
static int
chain_steps(PyThreadState *ts, PyGenObject **lv, PyCodeObject *one, int j,
            int st, PyObject *sent, int added, PyObject *func, bool ended,
            PyObject *out[])
{
    PyObject *topo = (PyObject *)lv[0];
    int inner = j; /* the innermost: the last level run */
    for (;;) {
        if (st == CHAIN_TO_RUN) {
            PyGenObject *g = lv[j];
            bool record = chain_is_record(g);
            inner = j;
            /* the levels above g; chain_run counts g */
            chain_count(ts, &added, j);
            if (record) {
                /* frames.c finds the levels above from it */
                g->gi_weakreflist =
                    j > 0 ? (PyObject *)((uintptr_t)topo | LE_GEN_CHAIN_TOP)
                          : NULL;
#if LE_HAS_INTERPRETER_FRAME
                Py_XSETREF(
                    func,
                    Py_XNewRef((PyObject *)le_frame_function(CHAIN_FRAME(g))));
#endif
            }
            st = chain_run(ts, g, ended ? Py_None : sent, out);
            if (record)
                chain_ran(g, topo);
            if (st == -2 && ended) {
                /* the outcome goes in through CPython's throw() */
                PyObject *efunc = chain_func;
                chain_func = NULL;
                st = le_gen_chain_take(out);
                st = chain_throw(g, lv[j + 1], efunc, st, out);
                Py_XDECREF(efunc);
            }
            else if (st == -2) {
                if (j == 0) {
                    /* the top through CPython */
                    PyObject *gen = le_gen_record_real(topo);
                    st = gen == NULL ? -1 : le_iter_send(gen, sent, out);
                    Py_XDECREF(gen);
                    break;
                }
                /* its parent's yield from steps it, as CPython's */
                j--;
                st = CHAIN_TO_RUN;
                continue;
            }
        }
        chain_drop_kept();
        ended = false;
        /* yielded: the levels above yield it in turn */
        while (st == 1 && j > 0 && chain_traced(ts, lv, j, one)) {
            j--;
            Py_CLEAR(func); /* lv[j] is real once it runs */
            /* ceval counts the level where it runs its yield */
            chain_count(ts, &added, j + 1 - LE_HAS_INTERPRETER_FRAME);
            st = chain_yield(ts, lv[j], out);
        }
        if (st == 1 || j == 0)
            break;
        /* ended: its parent's yield from takes the outcome */
        chain_keep(lv[j], st, out, func);
        func = NULL;
        ended = true;
        j--;
        st = CHAIN_TO_RUN;
    }
    chain_count(ts, &added, 0);
    Py_XDECREF(func);
    if (psyco_gen_chain_marks)
        psyco_gen_chain_unmark(topo, 1);
    chain_known_at(lv[0], inner);
    return st;
}

DEFINEFN int
le_gen_chain_send_status(PyThreadState *ts, PyObject *top, PyObject *sent,
                         PyObject *out[])
{
    PyGenObject *lv[LE_GEN_CHAIN_MAX + 1];
    PyCodeObject *one;
    int k = chain_walk(ts, (PyGenObject *)top, lv, &one);
    return chain_steps(ts, lv, one, k, CHAIN_TO_RUN, sent, 0, NULL, false,
                       out);
}

/* le_gen_chain_send_status's outcome 'st' as send() (form 1) or next()
   (form 0) gives it */
static PyObject *
chain_object(int st, PyObject *out[], int form)
{
    if (st < 0)
        return NULL;
    if (st == 1)
        return out[0];
    if (out[0] == Py_None) {
        if (form == 1)
            PyErr_SetNone(PyExc_StopIteration);
    }
    else
        _PyGen_SetStopIterationValue(out[0]);
    Py_DECREF(out[0]);
    return NULL;
}

DEFINEFN PyObject *
le_gen_chain_send(PyThreadState *ts, PyObject *top, PyObject *sent)
{
    PyObject *out[1];
    return chain_object(le_gen_chain_send_status(ts, top, sent, out), out, 1);
}

DEFINEFN PyObject *
le_gen_chain_next(PyThreadState *ts, PyObject *top, PyObject *sent)
{
    PyObject *out[1];
    return chain_object(le_gen_chain_send_status(ts, top, sent, out), out, 0);
}

DEFINEFN PyObject *
le_gen_chain_enter(PyThreadState *ts, PyObject *top)
{
    uintptr_t mixed;
    int k = chain_known_walk(ts, (PyGenObject *)top, &mixed);
    PyGenObject *g = known_lv[k];
    le_depth_levels_add(ts, k);
    g->gi_weakreflist =
        k > 0 ? (PyObject *)((uintptr_t)top | LE_GEN_CHAIN_TOP) : NULL;
    return (PyObject *)((uintptr_t)g | mixed);
}

/* the levels from the record 'top' to 'inner', which le_gen_chain_enter
   walked to, in lv as chain_walk lists them: k returned. The known chain's
   where it ends at inner. */
static int
chain_levels_to(PyGenObject *top, PyGenObject *inner, PyGenObject **lv)
{
    int k = 0;
    if (le_gen_chain_known == (PyObject *)top && known_lv[known_k] == inner) {
        memcpy(lv, known_lv, (known_k + 1) * sizeof(*lv));
        return known_k;
    }
    lv[0] = top;
    while (lv[k] != inner) {
        lv[k + 1] = (PyGenObject *)lv[k]->gi_weakreflist;
        k++;
    }
    return k;
}

/* The run of the record 'inner', the levels 'lv' of its chain above it
   (chain_levels_to), ended with 'result': as le_iter_send, with its
   function in '*func' (a reference, or NULL where the frame doesn't name
   it) */
static inline __attribute__((always_inline)) int
chain_inner_ended(PyThreadState *ts, PyGenObject **lv, int k, PyObject *result,
                  PyObject **func, PyObject *out[])
{
    PyObject *inner = (PyObject *)lv[k];
    int st;
#if LE_HAS_INTERPRETER_FRAME
    *func = Py_XNewRef(
        (PyObject *)le_frame_function(CHAIN_FRAME(chain_level(lv[k]))));
#else
    *func = NULL;
#endif
    st = step_send_status(ts, inner, result, out);
    chain_ran(lv[k], (PyObject *)lv[0]);
    return st;
}

DEFINEFN void
le_gen_chain_count_back(PyThreadState *ts, long count)
{
    le_depth_levels_add(
        ts, (int)((count - ts->LE_RECURSION_COUNT) / LE_RECURSION_STEP));
}

DEFINEFN int
le_gen_chain_end_status(PyThreadState *ts, PyObject *top, PyObject *inner,
                        PyObject *result, PyObject *one, PyObject *out[])
{
    PyGenObject *lv[LE_GEN_CHAIN_MAX + 1];
    PyObject *func;
    int k = chain_levels_to((PyGenObject *)top, (PyGenObject *)inner, lv);
    int st = chain_inner_ended(ts, lv, k, result, &func, out);
    return chain_steps(ts, lv, (PyCodeObject *)one, k, st, Py_None, k, func,
                       false, out);
}

DEFINEFN int
le_gen_chain_ended_status(PyThreadState *ts, PyObject *top, PyObject *inner,
                          PyObject *result, PyObject *one, PyObject *out[])
{
    PyGenObject *lv[LE_GEN_CHAIN_MAX + 1], *p;
    PyObject *func;
    int k = chain_levels_to((PyGenObject *)top, (PyGenObject *)inner, lv);
    int st = chain_inner_ended(ts, lv, k, result, &func, out);
    if (k == 0 || st > 0 || !chain_is_record(lv[k - 1]))
        return chain_steps(ts, lv, (PyCodeObject *)one, k, st, Py_None, k,
                           func, false, out);
    /* as chain_steps goes on to the parent, which compiled code runs */
    chain_drop_kept();
    chain_keep(lv[k], st, out, func);
    p = lv[k - 1];
    chain_known_at(lv[0], k - 1);
    p->gi_weakreflist =
        k > 1 ? (PyObject *)((uintptr_t)top | LE_GEN_CHAIN_TOP) : NULL;
    le_depth_levels_add(ts, -1);
    out[0] = (PyObject *)p;
    return LE_GEN_CHAIN_PARENT;
}

DEFINEFN int
le_gen_chain_resume_status(PyThreadState *ts, PyObject *top, PyObject *p,
                           PyObject *one, PyObject *out[])
{
    PyGenObject *lv[LE_GEN_CHAIN_MAX + 1];
    int k = chain_levels_to((PyGenObject *)top, (PyGenObject *)p, lv);
    return chain_steps(ts, lv, (PyCodeObject *)one, k, CHAIN_TO_RUN, Py_None,
                       k, NULL, true, out);
}

DEFINEFN PyObject *
le_gen_chain_resume(PyThreadState *ts, PyObject *top, PyObject *p,
                    PyObject *one, long form)
{
    PyObject *out[1];
    int st = le_gen_chain_resume_status(ts, top, p, one, out);
    return chain_object(st, out, (int)form);
}

DEFINEFN PyObject *
le_gen_chain_outcome(long st, PyObject *value, long form)
{
    PyObject *out[1] = {value};
    return chain_object((int)st, out, (int)form);
}

DEFINEFN PyObject *
le_gen_chain_end(PyThreadState *ts, PyObject *top, PyObject *inner,
                 PyObject *result, PyObject *one, long form)
{
    PyObject *out[1];
    int st = le_gen_chain_end_status(ts, top, inner, result, one, out);
    return chain_object(st, out, (int)form);
}

DEFINEFN int
le_gen_chain_yielded_status(PyThreadState *ts, PyObject *top, PyObject *inner,
                            PyObject *value, PyObject *one, PyObject *out[])
{
    PyGenObject *lv[LE_GEN_CHAIN_MAX + 1];
    int k = chain_levels_to((PyGenObject *)top, (PyGenObject *)inner, lv);
    if (psyco_gen_chain_marks)
        psyco_gen_chain_unmark(top, 0);
    Py_INCREF(value);
    out[0] = value;
    return chain_steps(ts, lv, (PyCodeObject *)one, k, 1, Py_None, 0, NULL,
                       false, out);
}

DEFINEFN PyObject *
le_gen_chain_yielded(PyThreadState *ts, PyObject *top, PyObject *inner,
                     PyObject *value, PyObject *one, long form)
{
    PyObject *out[1];
    int st = le_gen_chain_yielded_status(ts, top, inner, value, one, out);
    return chain_object(st, out, (int)form);
}

/* The type of the object an async generator's yield wraps its value in,
   for asend() to tell it from what an await in the body yields: an object
   head and the value. CPython exports neither the type nor the function
   that makes one, so it is taken once, as LeJIT starts, from what the
   frame evaluator returns for such a yield: a probe of its own, installed
   for the while, runs one async generator to its end. NULL where what it
   returned isn't laid out as expected: async generators then run
   interpreted. */
DEFINEVAR PyTypeObject *psyco_async_gen_wrapper = NULL;
DEFINEVAR PyTypeObject *psyco_async_gen_asend = NULL;
DEFINEVAR PyObject *psyco_async_gen_yielded = NULL;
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

/* The type of what __anext__() of an async generator gives, which CPython
   doesn't export: taken from one of 'w', made by find_async_gen_wrapper,
   and used only if laid out as le_asend_t reads it: its generator held, no
   value to send, its state INIT until sent into and CLOSED once the
   generator has yielded. asend() tests only for those two states, so any
   other value is ITER to it. */
static void
find_async_gen_asend(PyObject *w)
{
    PyObject *gen = PyObject_CallObject(w, NULL), *a = NULL, *got = NULL;
    le_asend_t *s;
    int sent = 0;
    if (gen == NULL || !PyAsyncGen_CheckExact(gen))
        goto done;
    a = Py_TYPE(gen)->tp_as_async->am_anext(gen);
    if (a == NULL || Py_TYPE(a)->tp_basicsize != sizeof(le_asend_t) ||
        Py_TYPE(a)->tp_itemsize != 0)
        goto done;
    s = (le_asend_t *)a;
    if (s->ags_gen != gen || s->ags_sendval != NULL ||
        s->ags_state != LE_ASEND_INIT)
        goto done;
    got = PyObject_CallMethod(a, "send", "O", Py_None);
    sent = 1;
    if (got == NULL && PyErr_ExceptionMatches(PyExc_StopIteration) &&
        s->ags_state == LE_ASEND_CLOSED)
        psyco_async_gen_asend = Py_TYPE(a);
done:
    PyErr_Clear();
    Py_XDECREF(got);
    /* CPython warns of one freed before it was sent into */
    if (a != NULL && !sent) {
        got = PyObject_CallMethod(a, "close", NULL);
        PyErr_Clear();
        Py_XDECREF(got);
    }
    Py_XDECREF(a);
    Py_XDECREF(gen);
}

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
    if (psyco_async_gen_wrapper != NULL) {
        psyco_async_gen_yielded =
            PyObject_CallObject((PyObject *)&PyBaseObject_Type, NULL);
        if (psyco_async_gen_yielded == NULL)
            psyco_async_gen_wrapper = NULL;
        else
            find_async_gen_asend(w);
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
            plain_step[LE_C_CONSUMER] = stack_probe_level(probes, "sum_");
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
        /* each compiled on its first call; LeJIT runs sum_'s level as
           compiled code alone, which is taken as what its steps take */
        long lejit_call = stack_probe_level(probes, "call_");
        long lejit_step = stack_probe_level(probes, "sum_");
        int way;
        if (lejit_call > 0 && plain_call > lejit_call)
            le_c_entry_charge = plain_call - lejit_call;
        for (way = LE_C_CONSUMER; way < LE_C_WAYS; way++)
            if (lejit_step > 0 && plain_step[way] > lejit_step)
                le_c_step_charge[way] = plain_step[way] - lejit_step;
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
        le_settings_changed();
    }
    else if (now != original_eval_frame)
        return -1;
#if LE_ENTERS_FUNCTIONS_FRAMELESS
    if (frameless_interp == PyThreadState_GET()->interp)
        frameless_interp = NULL;
#endif
    return 0;
}
