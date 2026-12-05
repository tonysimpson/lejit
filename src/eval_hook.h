/* What eval_hook.c gives the rest of LeJIT besides start-up
   (initialize.h) and the generator entries (psyco.h). */

#ifndef LE_EVAL_HOOK_H
#define LE_EVAL_HOOK_H

#include "psyco.h"
/* le_frame_t */
#include "mechanisms/frames.h"

/* ceval evaluating a frame itself, past the hook */
EXTERNFN PyObject *
le_eval_frame_default(le_frame_t *f, int throwflag);
#if LE_HAS_EVAL_FRAME_POPS
/* ceval instruments the code of frame 'f' for sys.monitoring now; -1 with
   an exception set if it can't */
EXTERNFN int
le_code_instrument(le_frame_t *f);
#endif

/* the compiled entry for a call of func, or NULL, and a run of it with no
   real frame */
EXTERNFN PyObject *
le_function_entry(PyFunctionObject *func);
EXTERNFN PyObject *
le_run_frameless(PyThreadState *tstate, PyObject *codebuf,
                 PyFunctionObject *func, PyObject *const *args,
                 Py_ssize_t nargs);
#if LE_GEN_SEGMENTS
/* the entry at its start of the paused record whose frame is 'f',
   compiled for a segment (segments.h), or NULL; '*entry' the start's own
   entry, which the caller has seen compiled */
EXTERNFN code_t *
le_gen_seg_entry(le_frame_t *f, code_t **entry);
#endif
#if ALL_CHECKS
EXTERNFN PyObject *
le_run_on_segment(PyThreadState *tstate, PyFunctionObject *func,
                  PyObject *const *args, Py_ssize_t nargs, size_t size);
#endif

#if ALL_CHECKS
/* exceptions thrown into a face (throw(), close()) that its compiled
   entry raised (lejit._core._stats) */
EXTERNVAR long le_stat_gen_throws;
#endif

#endif /* LE_EVAL_HOOK_H */
