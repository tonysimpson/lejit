#include "eval_hook.h"
#include "codemanager.h"
#include "mergepoints.h"

static _PyFrameEvalFunction original_eval_frame = NULL;

static PyObject *
LeCode_Run(PyThreadState *tstate, CodeBufferObject *codebuf,
           _PyInterpreterFrame *frame)
{
    int argc = RUN_ARGC(codebuf);
    PyObject *args[argc];
    PyObject *result;
    /* the compiled code borrows its arguments from the frame. They stay
       alive when it stores other values in the frame's slots: the caller
       has its own references, as ceval doesn't hand them to the frame while
       an eval hook is set */
    for (int i = 0; i < argc; i++) {
        args[i] = PyStackRef_AsPyObjectBorrow(frame->localsplus[i]);
    }
    /* As ceval does on entry, check that there is C stack left, then count
       the frame towards the limit that sys.setrecursionlimit sets */
    if (_Py_EnterRecursiveCallTstate(tstate, "")) {
        _PyEval_FrameClearAndPop(tstate, frame);
        return NULL;
    }
    if (tstate->py_recursion_remaining-- <= 0 &&
        _Py_CheckRecursiveCallPy(tstate)) {
        result = NULL;
    }
    else {
        /* the frame is the current one while it runs, as in ceval, for
           tracebacks and for the functions it calls */
        frame->previous = tstate->current_frame;
        tstate->current_frame = frame;
        result = psyco_processor_run(tstate, codebuf, (long *)args);
        tstate->current_frame = frame->previous;
    }
    tstate->py_recursion_remaining++;
    psyco_trash_object(NULL); /* free any trashed object now */
    /* Python expects us to clean up the frame, as its own eval function
       does */
    _PyEval_FrameClearAndPop(tstate, frame);
    _Py_LeaveRecursiveCallTstate(tstate);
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

/* The monitoring version at which no tool was on for all code. CPython
   changes the version whenever such a tool is turned on or off, and keeps
   it in each thread's eval_breaker. It starts as no version: versions have
   the event bits clear. */
static uintptr_t version_with_no_tools = _PY_EVAL_EVENTS_MASK;

/* Is a debugger, profiler or coverage tool watching this code? Compiled code
   doesn't tell them anything, so Python has to run it */
static bool
is_monitored(PyThreadState *tstate, PyCodeObject *co)
{
    uintptr_t version = tstate->eval_breaker & ~_PY_EVAL_EVENTS_MASK;
    if (version != version_with_no_tools) {
        if (has_tools(tstate->interp->monitors.tools)) {
            return true;
        }
        version_with_no_tools = version;
    }
    /* tools for one code object don't change the version */
    return co->_co_monitoring != NULL &&
           has_tools(co->_co_monitoring->local_monitors.tools);
}

bool
LeCode_CanRun(PyThreadState *tstate, PyCodeObject *co)
{
    /* If a signal handler is waiting to run, Python runs it inside the
       frame. Python can still call functions while it shuts down, after it
       has freed our module. */
    return !(tstate->eval_breaker & _PY_EVAL_EVENTS_MASK) &&
           !is_monitored(tstate, co) && !Py_IsFinalizing();
}

PyObject *
LeFunction_Run(PyThreadState *tstate, PyFunctionObject *func,
               CodeBufferObject *entry, PyObject *const *args, int count)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    _PyInterpreterFrame *frame =
        _PyThreadState_PushFrame(tstate, co->co_framesize);
    if (frame == NULL) {
        return PyErr_NoMemory();
    }
    /* as _PyEvalFramePushAndInit makes it, with new references to the
       function and the arguments */
    _PyFrame_Initialize(tstate, frame,
                        PyStackRef_FromPyObjectNew((PyObject *)func), NULL, co,
                        count, tstate->current_frame);
    for (int i = 0; i < count; i++) {
        frame->localsplus[i] = PyStackRef_FromPyObjectNew(args[i]);
    }
    return LeCode_Run(tstate, entry, frame);
}

#define DEFAULT_RECURSION 10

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
        PyDict_CheckExact(frame->f_builtins) && LeCode_CanRun(tstate, co)) {
        EntryPoints *entry_points = get_entry_points(co);
        PyObject *merge_points = entry_points->merge_points;
        if (merge_points == NULL) {
            merge_points = psyco_get_merge_points(co, 0);
        }
        if (merge_points != Py_None) {
            if (entry_points->entry == NULL) {
                CompilerState *state = CompilerState_FromCode(
                    co, frame->f_globals, frame->f_builtins, merge_points,
                    DEFAULT_RECURSION);
                entry_points->globals = frame->f_globals;
                entry_points->builtins = frame->f_builtins;
                entry_points->entry =
                    psyco_compile_code(state, CompilerState_Ready(state));
            }
            if (entry_points->globals == frame->f_globals &&
                entry_points->builtins == frame->f_builtins) {
                return LeCode_Run(tstate, entry_points->entry, frame);
            }
        }
    }
    return original_eval_frame(tstate, frame, throwflag);
}

int
le_eval_hook_init(void)
{
    PyInterpreterState *interp = PyInterpreterState_Get();
    if (original_eval_frame == NULL) {
        original_eval_frame = _PyInterpreterState_GetEvalFrameFunc(interp);
        _PyInterpreterState_SetEvalFrameFunc(interp, LeEval_EvalFrame);
    }
    return 0;
}
