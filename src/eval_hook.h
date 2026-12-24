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

/* What a thread's eval_breaker holds when compiled code can run, which
   compiled code checks inline (ipyencoding.c:enter_compiled_inline) */
extern uintptr_t quiet_eval_breaker;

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

/* Counts a call of compiled code towards the recursion limits, as ceval
   does on entry. Gives false, with an exception, if there isn't stack
   left. */
bool enter_compiled_call(PyThreadState *tstate);

/* After the call has returned, it no longer counts */
void leave_compiled_call(PyThreadState *tstate);

/* Links 'frame' into the frame chain where 'link' points, and marks it as
   begun */
void link_frame(_PyInterpreterFrame *frame, _PyInterpreterFrame **link);

/* Makes 'frame' the running one for its compiled code, as ceval does on
   entry, and counts the call (enter_compiled_call). Gives false, with an
   exception, if there isn't stack left, and the caller then clears the
   frame. */
bool enter_compiled_frame(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* After its compiled code has returned: 'frame' stops running, as in ceval
   on return. The caller clears the frame then. */
void leave_compiled_frame(PyThreadState *tstate, _PyInterpreterFrame *frame);

/* Clears 'frame', which is in compiled code's machine stack, as
   _PyEval_FrameClearAndPop clears one on CPython's frame stack. A frame
   object of it takes its own copy. */
void clear_machine_stack_frame(_PyInterpreterFrame *frame);

#endif /* _EVAL_HOOK_H */
