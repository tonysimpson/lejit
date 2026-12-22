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

#endif /* _EVAL_HOOK_H */
