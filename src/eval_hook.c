#include "codemanager.h"
#include "mergepoints.h"
#include "Python/pyframe.h"

static _PyFrameEvalFunction original_eval_frame = NULL;

static PyObject *LeCode_Run(PyThreadState *tstate, CodeBufferObject *codebuf,
                            _PyInterpreterFrame *frame) {
  int argc = RUN_ARGC(codebuf);
  PyObject *args[argc];
  PyObject *result;
  /* the frame keeps its references, the compiled code borrows them */
  for (int i = 0; i < argc; i++)
    args[i] = PyStackRef_AsPyObjectBorrow(frame->localsplus[i]);
  result = psyco_processor_run(codebuf, (long *)args);
  psyco_trash_object(NULL); /* free any trashed object now */
  /* Python expects us to clean up the frame, as its own eval function does */
  _PyEval_FrameClearAndPop(tstate, frame);
  return result;
}

/* Is a debugger, profiler or coverage tool watching this code? Compiled code
   doesn't tell them anything, so Python has to run it */
static bool is_monitored(PyThreadState *tstate, PyCodeObject *co) {
  uint8_t *global_tools = tstate->interp->monitors.tools;
  for (int event = 0; event < _PY_MONITORING_UNGROUPED_EVENTS; event++) {
    if (global_tools[event] ||
        (co->_co_monitoring && co->_co_monitoring->local_monitors.tools[event]))
      return true;
  }
  return false;
}

#define DEFAULT_RECURSION 10

static PyObject *LeEval_EvalFrame(PyThreadState *tstate,
                                  _PyInterpreterFrame *frame, int throwflag) {
  PyCodeObject *co = _PyFrame_GetCode(frame);
  /* only functions, not modules or class bodies. Python can still call some
     while it shuts down, after it has freed our module and what we compiled */
  if ((co->co_flags & CO_OPTIMIZED) && !is_monitored(tstate, co) &&
      !Py_IsFinalizing()) {
    PyObject *mergepoints;
    mergepoints = psyco_get_merge_points(co, 0);
    if (mergepoints != Py_None) {
      PyObject *entry_point;
      entry_point = PyDict_GetItem(co_to_entry_point, (PyObject *)co);
      if (entry_point == NULL) {
        /* Not compiled yet */
        PsycoObject *po;
        CodeBufferObject *codebuf;
        po = PsycoObject_FromCode(co, frame->f_globals, mergepoints,
                                  DEFAULT_RECURSION);
        codebuf = psyco_compile_code(po, PsycoObject_Ready(po));
        entry_point = PyTuple_New(2);
        PyTuple_SET_ITEM(entry_point, 0, (PyObject *)codebuf);
        Py_INCREF(frame->f_globals);
        PyTuple_SET_ITEM(entry_point, 1, frame->f_globals);
        PyDict_SetItem(co_to_entry_point, (PyObject *)co, entry_point);
      }
      if (entry_point != Py_None &&
          PyTuple_GET_ITEM(entry_point, 1) == frame->f_globals) {
        return LeCode_Run(
            tstate, (CodeBufferObject *)PyTuple_GET_ITEM(entry_point, 0),
            frame);
      }
    }
  }
  return original_eval_frame(tstate, frame, throwflag);
}

INITIALIZATIONFN
int le_eval_hook_init(void) {
  PyInterpreterState *interp = PyInterpreterState_Get();
  if (original_eval_frame == NULL) {
    original_eval_frame = _PyInterpreterState_GetEvalFrameFunc(interp);
    _PyInterpreterState_SetEvalFrameFunc(interp, LeEval_EvalFrame);
  }
  return 0;
}
