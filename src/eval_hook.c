#include "codemanager.h"
#include "entrypoints.h"
#include "mergepoints.h"
#include "Python/pyframe.h"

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
    if (Py_EnterRecursiveCall("")) {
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
    Py_LeaveRecursiveCall();
    return result;
}

/* Is a debugger, profiler or coverage tool watching this code? Compiled code
   doesn't tell them anything, so Python has to run it */
static bool
is_monitored(PyThreadState *tstate, PyCodeObject *co)
{
    uint8_t *global_tools = tstate->interp->monitors.tools;
    for (int event = 0; event < _PY_MONITORING_UNGROUPED_EVENTS; event++) {
        if (global_tools[event] ||
            (co->_co_monitoring &&
             co->_co_monitoring->local_monitors.tools[event])) {
            return true;
        }
    }
    return false;
}

#define DEFAULT_RECURSION 10

static PyObject *
LeEval_EvalFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                 int throwflag)
{
    PyCodeObject *co = _PyFrame_GetCode(frame);
    /* Only functions, not modules or class bodies. 'throwflag' means that
       Python is raising an exception in a generator. Python can still call
       functions while it shuts down, after it has freed our module. If a
       signal handler is waiting to run, Python runs it inside this
       function. Compiled code reads globals and builtins as dicts. */
    if ((co->co_flags & CO_OPTIMIZED) && !throwflag &&
        PyDict_CheckExact(frame->f_globals) &&
        PyDict_CheckExact(frame->f_builtins) &&
        !(tstate->eval_breaker & _PY_EVAL_EVENTS_MASK) &&
        !is_monitored(tstate, co) && !Py_IsFinalizing()) {
        EntryPoints *entry_points = get_entry_points(co);
        PyObject *merge_points = psyco_get_merge_points(co, 0);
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
