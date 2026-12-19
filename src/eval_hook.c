#include "codemanager.h"
#include "mergepoints.h"
#include <Python.h>
#include <frameobject.h>

static _PyFrameEvalFunction original_eval_frame = NULL;

static PyObject *LeCode_Run(PyObject *codebuf, PyFrameObject *f) {
  PyObject *result;

  result = psyco_processor_run((CodeBufferObject *)codebuf,
                               (long *)f->f_localsplus);
  psyco_trash_object(NULL); /* free any trashed object now */
  return result;
}

#define DEFAULT_RECURSION 10

static PyObject *LeEval_EvalFrame(PyFrameObject *frame, int throwflag) {
  /* Don't compile modules - buggy */
  if (frame->f_globals != frame->f_locals) {
    PyCodeObject *co;
    PyObject *mergepoints;
    co = frame->f_code;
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
        return LeCode_Run(PyTuple_GET_ITEM(entry_point, 0), frame);
      }
    }
  }
  return original_eval_frame(frame, throwflag);
}

INITIALIZATIONFN
int le_eval_hook_init(void) {
  PyThreadState *tstate = PyThreadState_Get();
  if (original_eval_frame == NULL) {
    original_eval_frame = tstate->interp->eval_frame;
    tstate->interp->eval_frame = LeEval_EvalFrame;
  }
  return 0;
}
