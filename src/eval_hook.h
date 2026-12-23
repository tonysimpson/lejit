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

/* Sets up 'frame' for 'func' with its 'count' positional arguments, in
   memory of co_framesize words, as ceval does. It isn't running yet. */
void init_function_frame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyFunctionObject *func, PyObject *const *args,
                         int count);

/* Makes 'frame' the running one for its compiled code, as ceval does on
   entry. Gives false with an exception where there isn't stack left for
   it: the caller clears the frame then. */
bool enter_compiled_frame(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* After its compiled code has returned: 'frame' stops running, as in ceval
   on return. The caller clears the frame then. */
void leave_compiled_frame(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* Clears 'frame', which is in compiled code's machine stack, as
   _PyEval_FrameClearAndPop clears one on CPython's frame stack. A frame
   object of it takes its own copy. */
void clear_machine_stack_frame(_PyInterpreterFrame *frame);

#endif /* _EVAL_HOOK_H */
