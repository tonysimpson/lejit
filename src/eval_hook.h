/* What eval_hook.c gives the rest of LeJIT besides start-up
   (initialize.h) and the generator entries (psyco.h). */

#ifndef LE_EVAL_HOOK_H
#define LE_EVAL_HOOK_H

#include "psyco.h"
#include "compact.h"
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
/* the entry of a generator's body at its start on its tiny stack
   (generators.h), 'thrown' raising the exception set there: a codebuf
   for 'x''s piece, Py_None where it can't be compiled; NULL out of
   memory */
EXTERNFN PyObject *
le_gen_body_compile(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
                    PyObject *builtins, int thrown);

/* __del__ 'func' run with dying compact block 'block', of 'layout', as
   self, on code compiled for it (vcompiler.c:PsycoObject_FromDel), the
   caller holding the block: 1, *result the call's result, or NULL with
   its exception; 0 where it can't run so (tracing, an event due, a code
   other than one of self alone) and the real object is to be made for
   CPython's finaliser. le_del_entries_clear: the record's entries for it
   let go. */
EXTERNFN int
le_del_call(PyFunctionObject *func, le_compact_t *block, le_layout_t *layout,
            PyObject **result);
/* As le_del_call, the __del__ of the class of 'layout' found as CPython's
   finaliser finds it, or as last found while the class is unchanged:
   where 1, *del that function, a new reference, for the error's message */
EXTERNFN int
le_del_layout_call(le_layout_t *layout, le_compact_t *block, PyObject **del,
                   PyObject **result);
EXTERNFN void
le_del_entries_clear(le_code_extra_t *x);

#if ALL_CHECKS
/* exceptions thrown into a paused generator of LeJIT's that its compiled
   body was given (lejit._core._stats) */
EXTERNVAR long le_stat_gen_throws;
#endif

#endif /* LE_EVAL_HOOK_H */
