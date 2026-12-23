/***************************************************************/
/***            Processor-specific code generation             ***/
/***************************************************************/

#ifndef _CODEGEN_H
#define _CODEGEN_H

#include "vcompiler.h"
#include <iencoding.h>

#if SIZEOF_LONG == 4
#define SIZE_OF_LONG_BITS 2
#else
#define SIZE_OF_LONG_BITS 2
#endif

/***************************************************************/
/*** Condition Codes (a.k.a. the processor 'flags' register) ***/

/* return a new Value* meaning `in the processor flags, true if <condition>',
   as an integer 0 or 1.  The source of the Value* is compile-time
   if condition is CC_ALWAYS_TRUE/FALSE, and virtual-time otherwise. */
Value *Value_FromCondition(CompilerState *state, Condition condition);
VirtualTimeSource psyco_source_condition(Condition condition);

/* if 'source' comes from Value_FromCondition(), return its <condition>;
   otherwise return CC_ALWAYS_FALSE. */
#if HAVE_CCREG
Condition psyco_vsource_cc(Source source);
void psyco_resolved_cc(CompilerState *state, Condition known_true);
#else
#define psyco_vsource_cc(src) CC_ALWAYS_FALSE
#endif

#if 0
/* XXX to do: references from the code buffers. This is tricky because
   we can have quite indirect references, or references to a subobject of
   a Python object, or to a field only of a Python object, etc... */
static inline long reference_from_code(CompilerState* state, CompileTimeSource source)
{
	--- DISABLED ---
	KnownSource* sk = CompileTime_Get(source);
	if ((sk->refcount1_flags & SkFlagPyObj) != 0) {
		/* XXX we get a reference from the code.
		   Implement freeing such references
		   together with code buffers. */
		sk_incref(sk);
	}
	return sk->value;
}
#endif

/*****************************************************************/
/***   Calling C functions                                     ***/

/* A generic way of emitting the call to a C function.
   For maximal performance you can also directly use the macros
   CALL_C_FUNCTION()&co. in encoding.h.

   'arguments' is a string describing the following arguments
   of psyco_generic_call(). Each argument to the C function to call
   comes from a 'Value*' structure, excepted when it is known to be
   compile-time, in which case a 'long' or 'PyObject*' can be passed
   instead. In 'arguments' the characters are interpreted as follows:

      l      an immediate 'long' or 'PyObject*' value
      v      a 'Value*' value
      r      a run-time 'Value*' value passed as a reference
      i      a 'ValueArray*' of input values, passed as a pointer to them
      o      a 'ValueArray*' used by the C function as output buffer
      O      same as 'o', but the C function creates new references

   'r' means that the C function wants to get a reference to a
   single-word value (typically it is an output argument). The
   run-time value is pushed in the stack if it is just in a
   register.

   'i': the values in the array are written to the stack, one word each,
   and the C function gets a pointer to the first, or NULL if there are
   none. It borrows them, as with 'v'.

   'o' means that the C function gets a pointer to a buffer in the stack
   capable of containing as many words as specified by the array count, or
   NULL if there are none.
   psyco_generic_call() fills the array with run-time Values
   representing the output values.

   A call with 'r', 'i', 'o' or 'O' is always made at run time, even with
   CfPure.
*/
Value *psyco_generic_call(CompilerState *state, void *c_function, int flags,
                          const char *arguments, ...);

#include "cf_flags.h"

/* The stack a direct call of compiled code takes
   (push_direct_call_stack), by stack position */
typedef struct {
    int base;      /* the stack depth before it */
    int frame;     /* the callee's frame */
    int arguments; /* the first argument, at the top */
} DirectCallStack;

/* Makes the stack for a direct call of compiled code with its 'count'
   arguments, and 'frame_size' bytes for the frame it runs in. From the top
   down: the arguments, last first, as the entry glue pushes them, then the
   frame, then padding to keep the call 16-byte aligned. The callee finds
   its frame just above its arguments (iwalk.c:frame_of).

   Nothing may be pushed after this until the call. The call may change any
   register, so the value of each is kept in the stack first. */
DirectCallStack push_direct_call_stack(CompilerState *state, Value **args,
                                       int count, int frame_size);

/* Calls the compiled code of 'function' at run-time address 'target', with
   the stack 'call' made. The code pops its arguments. Gives its result as
   it is: a new reference, or NULL for an error, not checked. */
Value *machine_call_compiled(CompilerState *state, Value *target,
                             const DirectCallStack *call,
                             PyFunctionObject *function);

/* Gives back the stack 'call' made, with the arguments if the code wasn't
   called. Anything pushed since keeps it, until the code next joins code
   compiled earlier. */
void pop_direct_call_stack(CompilerState *state, const DirectCallStack *call);

/*****************************************************************/
/***   Emit common instructions                                ***/

/* Returns a condition code for: "'value' is not null". Warning, when a
   function returns a condition code it must be used immediately, before
   there is any chance for new code to be emitted. If you are unsure, use
   Value_FromCondition() to turn the condition code into a 0 or 1 integer. */
Condition integer_non_null(CompilerState *state, Value *value);

/* Same as above, but consumes the reference on 'value'. Also checks if
   'value==NULL' and returns CC_ERROR in this case. */
Condition integer_NON_NULL(CompilerState *state, Value *value);

/* Instructions with an 'ovf' parameter will check for overflow
   if 'ovf' is true. They return NULL if an overflow is detected. */
Value *integer_add(CompilerState *state, Value *v1, Value *v2, bool ovf);
/* 'unsafe': optimize by silently assuming no overflow is possible */
Value *integer_add_i(CompilerState *state, Value *v1, long value2,
                     bool unsafe);
Value *integer_sub(CompilerState *state, Value *v1, Value *v2, bool ovf);
/*XXX implement me
  Value* integer_sub_i(CompilerState* state, Value* v1, long value2);*/
Value *integer_mul(CompilerState *state, Value *v1, Value *v2, bool ovf);
Value *integer_mul_i(CompilerState *state, Value *v1, long value2);
Value *integer_or(CompilerState *state, Value *v1, Value *v2);
Value *integer_xor(CompilerState *state, Value *v1, Value *v2);
Value *integer_and(CompilerState *state, Value *v1, Value *v2);
/*
  Value* integer_and_i(CompilerState* state, Value* v1, long value2);*/
Value *integer_lshift(CompilerState *state, Value *v1, Value *v2);
/* signed */
Value *integer_rshift(CompilerState *state, Value *v1, Value *v2);
/*unsigned
  Value* integer_urshift  (CompilerState* state, Value* v1, Value* v2);*/
Value *integer_lshift_i(CompilerState *state, Value *v1, long counter);
/* signed */
Value *integer_rshift_i(CompilerState *state, Value *v1, long counter);
/* unsigned */
Value *integer_urshift_i(CompilerState *state, Value *v1, long counter);
Value *integer_inv(CompilerState *state, Value *v1);
Value *integer_neg(CompilerState *state, Value *v1, bool ovf);
Value *integer_abs(CompilerState *state, Value *v1, bool ovf);
/* Comparison: 'py_op' is one of Python's rich comparison numbers
   Py_LT, Py_LE, Py_EQ, Py_NE, Py_GT, Py_GE
   optionally together with COMPARE_UNSIGNED, CHEAT_MAXINT. */
Condition integer_cmp(CompilerState *state, Value *v1, Value *v2, int py_op);
Condition integer_cmp_i(CompilerState *state, Value *v1, long value2,
                        int py_op);
#define COMPARE_UNSIGNED 8
#define CHEAT_MAXINT                                                          \
    16 /* assume only a constant can be exactly                               \
          LONG_MIN or LONG_MAX */
#define COMPARE_BASE_MASK 7
#define COMPARE_OP_MASK 15

/* Return one of two constants, depending on the condition code */
Value *integer_conditional(CompilerState *state, Condition condition,
                           long immed_true, long immed_false);

/* make a run-time copy of a Value */
Value *make_runtime_copy(CompilerState *state, Value *v);

static inline int
intlog2(long value)
{
    int counter = 0;
    while ((1 << counter) < value) {
        counter++;
    }
    return counter;
}

/*****************************************************************/
/***   code termination                                        ***/

/* write a return, clearing the stack as necessary, and releases 'state'.
   'retval' may not be virtual-time in the current implementation. */
MachineCode *psyco_finish_return(CompilerState *state, Source retval);

/* write codes that calls the C function 'fn' and jumps to its
   return value.
   Set 'restore' to 1 to save and restore all used registers across call,
   or 0 to just unload the used registers into the stack.
   This function returns a pointer to the end of the jumping code, where
   you can store closure data for 'fn'.
   The arguments that will be passed to 'fn' are:
   1) the same pointer to the closure data
   2) the run-time value described by 'extraarg' if != SOURCE_DUMMY. */
void *psyco_call_code_builder(CompilerState *state, void *fn, int restore,
                              RunTimeSource extraarg, size_t block_size);

#if 0 /* disabled */
/* emergency code for out-of-memory conditions in which do not
   have a code buffer available for psyco_finish_err_xxx().
   A temporary buffer of the size EMERGENCY_PROXY_SIZE is enough. */
#define EMERGENCY_PROXY_SIZE 11
MachineCode* psyco_emergency_jump(CompilerState* state, MachineCode* code);
#endif

/*****************************************************************/
/***   run-time switches                                       ***/

typedef struct Promotion_s {
    VirtualSource header;
    int pflags;
} Promotion;

#define PFlagPyObj 1
#define PFlagMegamorphic 2

/* The exceptions meaning 'promote me'. The second one has the
   SkFlagPyObj flag. */
extern Promotion psyco_nonfixed_promotion;
extern Promotion psyco_nonfixed_pyobj_promotion;

/* The same, but detecting megamorphic sites, where many different run-time
   values keep showing up.  Promotion stop after MEGAMORPHIC_MAX different
   values. */
/*extern Promotion psyco_nonfixed_promotion_mega;*/
extern Promotion psyco_nonfixed_pyobj_promotion_mega;

#define MEGAMORPHIC_MAX 5

/* Check if the given virtual source is a promotion exception */
bool psyco_vsource_is_promotion(VirtualTimeSource source);

#endif /* _CODEGEN_H */
