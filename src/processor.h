/***************************************************************/
/***             Processor-specific execution                  ***/
/***************************************************************/

#ifndef _PROCESSOR_H
#define _PROCESSOR_H

#include "psyco.h"

/***************************************************************/
/*** Execution                                               ***/

/* executes a block of code. A new stack frame is created and
   the 'initial_stack' values are PUSHed into it. The number
   of values pushed are determined by the saved arguments_count of
   the 'codebuf'. The run 'fr' is entered from the CPython frame 'chain'
   (a le_frame_t, or NULL), which is its own real frame where 'func' is
   NULL; else the run is frameless, of the function 'func'.
*/
struct frame_runtime_s;
EXTERNFN PyObject *
psyco_processor_run(CodeBufferObject *codebuf, long initial_stack[],
                    struct frame_runtime_s *fr, void *chain,
                    PyFunctionObject *func);
/* the entry glue psyco_processor_run calls, for an even number of words
   and an odd ([0], [1]): it pushes the words from 'stack_end' down to
   'initial_stack' and calls 'code_target'. With the return address and
   the glue's own thirteen words, an even number leaves the compiled code
   an aligned stack, and an odd one needs a word of padding. */
typedef PyObject *(*le_glue_run_fn)(code_t *code_target, long *stack_end,
                                    long *initial_stack,
                                    struct frame_runtime_s *fr, void *chain,
                                    PyFunctionObject *func);
EXTERNVAR le_glue_run_fn le_glue_run[2];
/* psyco_processor_run's glue call for 'argc' words (a macro: the code
   buffer's type is complete only where codemanager.h is included) */
#define le_glue_run_words(codebuf, initial_stack, argc, fr, chain, func)     \
    (le_glue_run[(argc) & 1]((codebuf)->codestart, (initial_stack) + (argc), \
                             (initial_stack), (fr), (chain), (func)))
/* The glues that enter compiled code from C (x64/iprocessor.c): the
   entry glue, and the one that resumes a generator's segment from C.
   Their frame base 'g', the thread's entry
   (Python/threadstate.h) while their code runs, has below it, at these
   offsets, the thread's current_frame as it was before the glue, the run
   (a FrameRuntime, or NULL from the resuming glue), the thread's entry as
   it was, the function a frameless run runs (the entry glue's; 0 in the
   resuming glue's), and the CPython frame it was entered from. */
#define LE_GLUE_CF_AT (-7 * (long)sizeof(long))
#define LE_GLUE_RUN_AT (-8 * (long)sizeof(long))
#define LE_GLUE_ENTRY_AT (-9 * (long)sizeof(long))
#define LE_GLUE_FUNC_AT (-10 * (long)sizeof(long))
#define LE_GLUE_CHAIN_AT (-11 * (long)sizeof(long))
/* the return addresses of the glues' calls of compiled code: the entry
   glue's, aligned and not ([1], [0]), whose callee is a run's own frame,
   and the generator step glue's ([2], x64/iprocessor.c:
   write_gen_step_glue) */
EXTERNVAR code_t *le_glue_returns[3];
/* where an armed direct call goes (codemanager.h, "Touch stubs") */
EXTERNVAR code_t *le_touch_call_glue;
/* the record of the call that returns to 'ip' (frames.h), found from
   the no-op after it (x64/iencoding.h:CALL_RECORD_HERE), or NULL if it
   has none */
EXTERNFN le_call_record_t *
psyco_call_record_at(code_t *ip);

#if LE_ENTERS_FUNCTIONS_FRAMELESS
/* the code a patched _PyFunction_Vectorcall jumps to (x64/iprocessor.c) */
EXTERNFN void *
le_function_gate_new(void *frameless, void ***original);
#endif

#define RUN_ARGC(codebuf)                                                 \
    ((int)((get_stack_depth(&((CodeBufferObject *)(codebuf))->snapshot) - \
            INITIAL_STACK_DEPTH - 2 * sizeof(long)) /                     \
           sizeof(long)))

/* check for signed integer multiplication overflow */
EXTERNVAR char (*psyco_int_mul_ovf)(long a, long b);

/* code that compiled code may 'call' with arguments in the SysV
   registers and the stack at any alignment: it aligns the stack and calls
   'fn' (made once, at start-up); the dealloc glue deallocates the
   object in RAX (x64/iprocessor.c) */
EXTERNFN code_t *
psyco_aligned_call_glue(void *fn);
EXTERNVAR code_t *psyco_dealloc_rax_glue;
/* the copy of a glue that also keeps XMM8-XMM14, for a call made while
   doubles are live in them */
EXTERNFN code_t *
psyco_glue_keeping_xmm(code_t *glue);

#endif /* _PROCESSOR_H */
