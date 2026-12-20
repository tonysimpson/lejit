/***************************************************************/
/***                 Global Psyco definitions                ***/
/***************************************************************/

#ifndef _PSYCO_H
#define _PSYCO_H

#include <Python.h>
#include <structmember.h> /* for offsetof() */
#include <stdint.h>
#include <stdbool.h>

typedef intptr_t StackItem;

/*****************************************************************/
/***   Various customizable parameters (use your compilers'    ***/
/***   option to override them, e.g. -DXXX=value in gcc)       ***/
/* set to 0 to disable all debugging checks and output */
#ifndef LE_TRACE
#define LE_TRACE 0
#endif

/* define to 1 for extra assert()'s */
#ifndef ALL_CHECKS
#define ALL_CHECKS 0
#endif

/*****************************************************************/
/* Size of buffer to allocate when emitting code.
   Can be as large as you like (most OSes will not actually allocate
   RAM pages before they are actually used). We no longer perform
   any realloc() on this; a single allocated code region is reused
   for all code buffers until it is exhausted. There are BUFFER_MARGIN
   unused bytes at the end, so BIG_BUFFER_SIZE has better be large to
   minimize this effect.
   Linux note: I've seen in my version of glibc's malloc() that it
   uses mmap for sizes >= 128k, and that it will refuse the use mmap
   more than 1024 times, which means that if you allocate blocks of
   128k you cannot allocate more than 128M in total.
   Note that Psyco will usually allocate and fill two buffers in
   parallel, by the way vcompiler.c works. However, it occasionally
   needs more; codemanager.c can handle any number of parallely-growing
   buffers. There is a safeguard in vcompiler.c to put an upper bound
   on this number (currently should not exceed 4).
   In debugging mode, we use a small size to stress the buffer-
   continuation coding routines. */
#ifndef BIG_BUFFER_SIZE
#define BIG_BUFFER_SIZE 0x100000
#endif

/* A safety margin for occasional overflows: we might write a few
   instructions too much before we realize we wrote past 'codelimit'.
   XXX carefully check that it is impossible to overflow by more
   We need more than 128 bytes because of the way conditional jumps
   are emitted; see pycompiler.c.
   The END_CODE macro triggers a silent buffer change if space is
   getting very low -- less than GUARANTEED_MINIMUM */
#ifndef BUFFER_MARGIN
#define BUFFER_MARGIN 1024
#endif

/* When emitting code, all called functions can assume that they
   have at least this amount of room to write their code. If they
   might need more, they have to allocate new buffers and write a
   jump to these from the original code (jumps can be done in less
   than GUARANTEED_MINIMUM bytes). */
#ifndef GUARANTEED_MINIMUM
#define GUARANTEED_MINIMUM 64
#endif

#define psyco_assert(x) ((void)((x) || psyco_fatal_msg("assertion failed")))
#define psyco_fatal_msg(msg) psyco_fatal_error(msg, __FILE__, __LINE__)
int psyco_fatal_error(char *msg, char *filename, int lineno);

#if ALL_CHECKS
#define MALLOC_CHECK_ 2 /* GCC malloc() checks */
#define extra_assert(x) psyco_assert(x)
#else
#define extra_assert(x) (void)0 /* nothing */
#endif

typedef unsigned char MachineCode;

typedef struct Value_s Value;                       /* defined in compiler.h */
typedef struct ValueArray_s ValueArray;             /* defined in compiler.h */
typedef struct CompilerState_s CompilerState;       /* defined in compiler.h */
typedef struct CompilerSnapshot_s CompilerSnapshot; /* def in dispatcher.h */
typedef struct CodeBufferObject_s CodeBufferObject; /* def in codemanager.h */
typedef struct CompiledVersions_s CompiledVersions; /* def in dispatcher.h */
typedef struct MergePoint_s MergePoint; /* defined in mergepoint.h */

/* moved here from vcompiler.h because needed by numerous header files.
   See vcompiler.h for comments */
typedef bool (*compute_func)(CompilerState *state, Value *value);
typedef PyObject *(*direct_compute_func)(Value *value, char *data);
typedef struct {
    compute_func compute_fn;
    direct_compute_func direct_compute_fn;
    long pyobject_mask;
    signed char nested_weight[2];
} VirtualSource;

#define psyco_inc_stackdepth(state)                                           \
    do {                                                                      \
        state->stack_depth += sizeof(StackItem);                              \
    } while (0)

#define psyco_dec_stackdepth(state)                                           \
    do {                                                                      \
        state->stack_depth -= sizeof(StackItem);                              \
    } while (0)

/* to display code object names */
#define PyCodeObject_NAME(co)                                                 \
    (co->co_name ? PyUnicode_AsUTF8(co->co_name) : "<anonymous code object>")

/* defined in pycompiler.c */
#define GLOBAL_ENTRY_POINT psyco_pycompiler_mainloop
MachineCode *psyco_pycompiler_mainloop(CompilerState *state);

/* XXX no handling of out-of-memory conditions. We have to define precisely
   what should occur in various cases, like when we run out of memory in the
   middle of writing code, when the beginning is already executing. When
   should we report the exception? */
void psyco_out_of_memory(char *filename, int lineno);
#define OUT_OF_MEMORY() psyco_out_of_memory(__FILE__, __LINE__)

/* defined in dispatcher.c */
void CompilerState_EmergencyCodeRoom(CompilerState *state);

#if LE_TRACE
/* Calls hooked by tools/analyser to collect compiler behaviour */
void le_trace_begin_simple_code(MachineCode *code);
void le_trace_end_simple_code(MachineCode *code);
void le_trace_begin_code(CompilerState *state);
void le_trace_end_code(CompilerState *state);
void le_trace_jump(MachineCode *location, MachineCode *target);
void le_trace_jump_update(MachineCode *location, MachineCode *target);
void le_trace_jump_reg(MachineCode *location, int reg_target);
void le_trace_jump_cond(MachineCode *location, MachineCode *not_taken,
                        MachineCode *taken);
void le_trace_jump_cond_update(MachineCode *location, MachineCode *not_taken,
                               MachineCode *taken);
void le_trace_jump_cond_reg(MachineCode *location, MachineCode *not_taken,
                            int reg_taken);
void le_trace_call(MachineCode *location, MachineCode *call_target);
void le_trace_call_reg(MachineCode *location, int reg_call_target);
void le_trace_return(MachineCode *location, int stack_adjust);
void le_trace_unsupported_opcode(PyCodeObject *co, int bytecode_index);
void le_trace_run_fail(PyCodeObject *co, char *reason);
void le_trace_unify(CompilerState *state, CodeBufferObject *match);
#else
#define le_trace_begin_simple_code(code)                                      \
    do {                                                                      \
    } while (0)
#define le_trace_end_simple_code(code)                                        \
    do {                                                                      \
    } while (0)
#define le_trace_begin_code(state)                                            \
    do {                                                                      \
    } while (0)
#define le_trace_end_code(state)                                              \
    do {                                                                      \
    } while (0)
#define le_trace_jump(location, target)                                       \
    do {                                                                      \
    } while (0)
#define le_trace_jump_update(location, target)                                \
    do {                                                                      \
    } while (0)
#define le_trace_jump_reg(location, target)                                   \
    do {                                                                      \
    } while (0)
#define le_trace_jump_cond(location, not_taken, taken)                        \
    do {                                                                      \
    } while (0)
#define le_trace_jump_cond_update(location, not_taken, taken)                 \
    do {                                                                      \
    } while (0)
#define le_trace_jump_cond_reg(location, not_taken, taken)                    \
    do {                                                                      \
    } while (0)
#define le_trace_call(location, call_target)                                  \
    do {                                                                      \
    } while (0)
#define le_trace_call_reg(location, reg_call_target)                          \
    do {                                                                      \
    } while (0)
#define le_trace_return(location, stack_adjust)                               \
    do {                                                                      \
    } while (0)
#define le_trace_unsupported_opcode(co, bytecode_index)                       \
    do {                                                                      \
    } while (0)
#define le_trace_run_fail(co, reason)                                         \
    do {                                                                      \
    } while (0)
#define le_trace_unify(state, match)                                          \
    do {                                                                      \
    } while (0)
#endif

#define BEGIN_CODE                                                            \
    do {                                                                      \
        MachineCode *code = state->code;                                      \
        le_trace_begin_code(state);
#define END_CODE                                                              \
    state->code = code;                                                       \
    le_trace_end_code(state);                                                 \
    if (code >= state->codelimit) {                                           \
        CompilerState_EmergencyCodeRoom(state);                               \
    }                                                                         \
    }                                                                         \
    while (0)                                                                 \
        ;

#endif /* _PSYCO_H */
