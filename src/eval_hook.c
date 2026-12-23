#include "eval_hook.h"
#include "codemanager.h"

static _PyFrameEvalFunction original_eval_frame = NULL;

bool
enter_compiled_call(PyThreadState *tstate)
{
    /* As ceval does on entry, check that there is C stack left, then count
       the call towards the limit that sys.setrecursionlimit sets */
    if (_Py_EnterRecursiveCallTstate(tstate, "")) {
        return false;
    }
    if (tstate->py_recursion_remaining-- <= 0 &&
        _Py_CheckRecursiveCallPy(tstate)) {
        tstate->py_recursion_remaining++;
        _Py_LeaveRecursiveCallTstate(tstate);
        return false;
    }
    return true;
}

void
leave_compiled_call(PyThreadState *tstate)
{
    tstate->py_recursion_remaining++;
    psyco_trash_object(NULL); /* free any trashed object now */
    _Py_LeaveRecursiveCallTstate(tstate);
}

void
link_frame(_PyInterpreterFrame *frame, _PyInterpreterFrame **link)
{
    frame->previous = *link;
    /* The frame is begun: past the instructions that make cells and copy
       free variables, as ceval's is when it runs anything. CPython skips a
       frame that isn't (_PyFrame_IsIncomplete). Its position after that is
       only in the calls' records, until something reads it
       (framepatch.c:update_frames). */
    if (_PyFrame_IsIncomplete(frame)) {
        frame->instr_ptr = _PyFrame_GetBytecode(frame) +
                           _PyFrame_GetCode(frame)->_co_firsttraceable;
    }
    *link = frame;
}

bool
enter_compiled_frame(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (!enter_compiled_call(tstate)) {
        return false;
    }
    /* the frame is the current one while it runs, as in ceval, for
       tracebacks and for the functions it calls */
    link_frame(frame, &tstate->current_frame);
    return true;
}

void
leave_compiled_frame(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    tstate->current_frame = frame->previous;
    leave_compiled_call(tstate);
}

void
clear_machine_stack_frame(_PyInterpreterFrame *frame)
{
    /* as ceval.c:clear_thread_frame, without popping */
    _PyFrame_ClearExceptCode(frame);
    PyStackRef_CLEAR(frame->f_executable);
}

static PyObject *
LeCode_Run(PyThreadState *tstate, CodeBufferObject *codebuf,
           _PyInterpreterFrame *frame)
{
    int argc = RUN_ARGC(codebuf);
    PyObject *args[argc];
    /* the compiled code borrows its arguments from the frame. They stay
       alive when it stores other values in the frame's slots: the caller
       has its own references, as ceval doesn't hand them to the frame while
       an eval hook is set */
    for (int i = 0; i < argc; i++) {
        args[i] = PyStackRef_AsPyObjectBorrow(frame->localsplus[i]);
    }
    /* Python expects us to clean up the frame, as its own eval function
       does */
    if (!enter_compiled_frame(tstate, frame)) {
        _PyEval_FrameClearAndPop(tstate, frame);
        return NULL;
    }
    PyObject *result = psyco_processor_run(tstate, codebuf, (long *)args);
    leave_compiled_frame(tstate, frame);
    _PyEval_FrameClearAndPop(tstate, frame);
    return result;
}

/* Whether any tool is on for any event */
static bool
has_tools(uint8_t *tools)
{
    for (int event = 0; event < _PY_MONITORING_UNGROUPED_EVENTS; event++) {
        if (tools[event]) {
            return true;
        }
    }
    return false;
}

/* A value eval_breaker never has. While quiet_eval_breaker is this, every
   call takes the slow check: at the start, and once Python shuts down. */
#define NO_QUIET_EVAL_BREAKER UINTPTR_MAX

/* What a thread's eval_breaker holds when compiled code can run: nothing
   waiting, and no tool on for all code.

   eval_breaker holds two things. Its low bits are events waiting, such as
   a signal. The rest is the monitoring version, which CPython changes when
   a tool for all code is turned on or off. So if eval_breaker equals this,
   nothing is waiting, and no tool has been turned on since we last looked. */
static uintptr_t quiet_eval_breaker = NO_QUIET_EVAL_BREAKER;

/* Set when Python starts to shut down, earlier than Py_IsFinalizing() */
static bool shutting_down;

/* Python calls this when it starts to shut down */
static void
python_shuts_down(void *unused)
{
    shutting_down = true;
    quiet_eval_breaker = NO_QUIET_EVAL_BREAKER;
}

/* Is a debugger, profiler or coverage tool watching this code? Compiled code
   doesn't tell them anything, so Python has to run it */
static bool
is_monitored(PyThreadState *tstate, PyCodeObject *co)
{
    uintptr_t version =
        _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) &
        ~_PY_EVAL_EVENTS_MASK;
    if (version != quiet_eval_breaker) {
        if (has_tools(tstate->interp->monitors.tools)) {
            return true;
        }
        quiet_eval_breaker = version;
    }
    /* tools for one code object don't change the version */
    return co->_co_monitoring != NULL &&
           has_tools(co->_co_monitoring->local_monitors.tools);
}

/* The full check, for when the quick one in can_run_compiled fails */
static Py_NO_INLINE bool
can_run_compiled_slowly(PyThreadState *tstate, PyCodeObject *co)
{
    /* Python can still call functions while it shuts down */
    if (shutting_down || Py_IsFinalizing()) {
        return false;
    }
    /* Python runs a waiting signal handler inside the frame */
    return !(_Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) &
             _PY_EVAL_EVENTS_MASK) &&
           !is_monitored(tstate, co);
}

/* The quick check: nothing has changed since all was last clear, and this
   code has never had a tool of its own */
bool
can_run_compiled(PyThreadState *tstate, PyCodeObject *co)
{
    uintptr_t eval_breaker =
        _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker);
    if (eval_breaker == quiet_eval_breaker && co->_co_monitoring == NULL) {
        return true;
    }
    return can_run_compiled_slowly(tstate, co);
}

void
init_function_frame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                    PyFunctionObject *func, PyObject *const *args, int count)
{
    /* as _PyEvalFramePushAndInit makes it, with new references to the
       function and the arguments */
    _PyFrame_Initialize(
        tstate, frame, PyStackRef_FromPyObjectNew((PyObject *)func), NULL,
        (PyCodeObject *)func->func_code, count, tstate->current_frame);
    for (int i = 0; i < count; i++) {
        frame->localsplus[i] = PyStackRef_FromPyObjectNew(args[i]);
    }
}

PyObject *
LeFunction_Run(PyThreadState *tstate, PyFunctionObject *func,
               CodeBufferObject *codebuf, PyObject *const *args, int count)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    _PyInterpreterFrame *frame =
        _PyThreadState_PushFrame(tstate, co->co_framesize);
    if (frame == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    init_function_frame(tstate, frame, func, args, count);
    return LeCode_Run(tstate, codebuf, frame);
}

static PyObject *
LeEval_EvalFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 int throwflag)
{
    PyCodeObject *co = _PyFrame_GetCode(frame);
    /* Only functions, not modules or class bodies. 'throwflag' means that
       Python is raising an exception in a generator. Compiled code reads
       globals and builtins as dicts. */
    if ((co->co_flags & CO_OPTIMIZED) && !throwflag &&
        PyDict_CheckExact(frame->f_globals) &&
        PyDict_CheckExact(frame->f_builtins) && can_run_compiled(tstate, co)) {
        EntryPoint *entry_point =
            get_entry_point(co, frame->f_globals, frame->f_builtins);
        if (entry_point != NULL &&
            compile_entry_point(co, entry_point) != NULL) {
            return LeCode_Run(tstate, entry_point->codebuf, frame);
        }
    }
    return original_eval_frame(tstate, frame, throwflag);
}

int
le_eval_hook_init(void)
{
    PyInterpreterState *interp = PyInterpreterState_Get();
    if (original_eval_frame == NULL) {
        if (PyUnstable_AtExit(interp, python_shuts_down, NULL) < 0) {
            return -1;
        }
        original_eval_frame = _PyInterpreterState_GetEvalFrameFunc(interp);
        _PyInterpreterState_SetEvalFrameFunc(interp, LeEval_EvalFrame);
    }
    return 0;
}
