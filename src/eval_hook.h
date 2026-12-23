/***************************************************************/
/***            Running compiled code in a frame             ***/
/***************************************************************/

#ifndef _EVAL_HOOK_H
#define _EVAL_HOOK_H

#include "entrypoint.h"
#include "Python/pyframe.h"

/* Whether compiled code of 'co' can run now, rather than ceval: no tool is
   watching it, nothing is waiting for the eval breaker, and Python isn't
   shutting down */
bool can_run_compiled(PyThreadState *tstate, PyCodeObject *co);

/* Calls 'func' with its 'count' positional arguments by its compiled code
   'codebuf', in a frame of its own, as ceval would call it. The caller has
   checked that the code can run, and takes the arguments in the order of
   the function's parameters. */
PyObject *LeFunction_Run(PyThreadState *tstate, PyFunctionObject *func,
                         CodeBufferObject *codebuf, PyObject *const *args,
                         int count);

/* A frame for 'func' with its 'count' positional arguments, pushed on the
   thread's frame stack but not running yet, or NULL with an exception */
_PyInterpreterFrame *push_function_frame(PyThreadState *tstate,
                                         PyFunctionObject *func,
                                         PyObject *const *args, int count);

/* Makes 'frame' the running one for its compiled code, as ceval does on
   entry. Gives false with an exception, and the frame popped, where there
   isn't stack left for it. */
bool enter_compiled_frame(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* After its compiled code has returned 'result': pops 'frame', as ceval
   does on return, and gives 'result' */
PyObject *leave_compiled_frame(PyThreadState *tstate,
                               _PyInterpreterFrame *frame, PyObject *result);

#endif /* _EVAL_HOOK_H */
