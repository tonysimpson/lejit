/***************************************************************/
/***            Processor-specific code generation             ***/
/***************************************************************/

#ifndef _CODEGEN_H
#define _CODEGEN_H

#include "vcompiler.h"
#include <iencoding.h>

/***************************************************************/
/*** Condition Codes (a.k.a. the processor 'flags' register) ***/

/* return a new vinfo_t* meaning `in the processor flags, true if <cc>',
   as an integer 0 or 1.  The source of the vinfo_t* is compile-time
   if cc is CC_ALWAYS_TRUE/FALSE, and virtual-time otherwise. */
EXTERNFN vinfo_t *
psyco_vinfo_condition(PsycoObject *po, condition_code_t cc);

/* if 'source' comes from psyco_vinfo_condition(), return its <cc>;
   otherwise return CC_ALWAYS_FALSE. */
EXTERNFN condition_code_t
psyco_vsource_cc(Source source);
EXTERNFN void
psyco_resolved_cc(PsycoObject *po, condition_code_t cc_known_true);
/* the <cc> of a source from psyco_vinfo_condition (iencoding.c, NEED_CC) */
EXTERNFN condition_code_t
cc_from_vsource(Source source);

/*****************************************************************/
/***   Calling C functions                                     ***/

/* A generic way of emitting the call to a C function.
   For maximal performance you can also directly use the macros
   CALL_C_FUNCTION()&co. in encoding.h.

   'arguments' is a string describing the following arguments
   of psyco_generic_call(). Each argument to the C function to call
   comes from a 'vinfo_t*' structure, excepted when it is known to be
   compile-time, in which case a 'long' or 'PyObject*' can be passed
   instead. In 'arguments' the characters are interpreted as follows:

      l      an immediate 'long' or 'PyObject*' value
      v      a 'vinfo_t*' value
      r      a run-time 'vinfo_t*' value passed as a reference
      a      a 'vinfo_array_t*' used by the C function as output buffer
      A      same as 'a', but the C function creates new references
      i      a 'vinfo_array_t*' of values the C function reads

   'r' means that the C function wants to get a reference to a
   single-word value (typically it is an output argument). The
   run-time value is pushed in the stack if it is just in a
   register. Incompatible with CfPure.

   'a' means that the C function gets a pointer to a buffer capable of
   containing as many words as specified by the array count.
   psyco_generic_call() fills the array with run-time vinfo_ts
   representing the output values.

   'i' means that the C function gets a pointer to as many words as the
   array count, filled before the call with the items' values, run-time or
   compile-time, in the caller's frame; a NULL item's word is left unset.
   The words are borrowed: the items keep their references. The call is
   always made at run time (no CfPure).
*/
EXTERNFN vinfo_t *
psyco_generic_call(PsycoObject *po, void *c_function, int flags,
                   const char *arguments, ...);

/* the same for a C function whose address is the run-time value
   'vtarget', which is never called at compile time. The arguments are
   'v' or 'd' (vinfo_t *), at most six integers and eight doubles. */
EXTERNFN vinfo_t *
psyco_call_address(PsycoObject *po, vinfo_t *vtarget, int flags,
                   const char *arguments, ...);

/* the stack an 'i' array of 'count' words takes: whole 16-byte units, so
   that the depth after the call keeps the parity it would have without
   the array, and the calls after it stay aligned from the
   return-address slot (dispatcher.c:compare_return_address). */
#define INPUT_ARRAY_BYTES(count) ((((count) + 1) & ~1) * (int)sizeof(long))

/* compile_time_call's result for a fresh object (psyco_shared_constant):
   psyco_generic_call then emits the call */
#define VINFO_FRESH ((vinfo_t *)2)

/* psyco_generic_call reads every argument with va_arg(long), but a vararg
   narrower than a word (an int, an enum, 0) arrives with its upper 32 bits
   unspecified. This wrapper makes such an argument a compile
   error ("size of unnamed array is negative"): cast it to (long). _Generic
   and sizeof don't evaluate 'x', so each argument is still evaluated once. */
#define LE_WORD_VARG(x)                        \
    ((void)sizeof(char[_Generic((x),           \
                           _Bool: -1,          \
                           char: -1,           \
                           signed char: -1,    \
                           unsigned char: -1,  \
                           short: -1,          \
                           unsigned short: -1, \
                           int: -1,            \
                           unsigned int: -1,   \
                           float: -1,          \
                           double: -1,         \
                           default: 1)]),      \
     (x))
#define LE_WORD_VARGS1(a) LE_WORD_VARG(a)
#define LE_WORD_VARGS2(a, ...) LE_WORD_VARG(a), LE_WORD_VARGS1(__VA_ARGS__)
#define LE_WORD_VARGS3(a, ...) LE_WORD_VARG(a), LE_WORD_VARGS2(__VA_ARGS__)
#define LE_WORD_VARGS4(a, ...) LE_WORD_VARG(a), LE_WORD_VARGS3(__VA_ARGS__)
#define LE_WORD_VARGS5(a, ...) LE_WORD_VARG(a), LE_WORD_VARGS4(__VA_ARGS__)
#define LE_WORD_VARGS6(a, ...) LE_WORD_VARG(a), LE_WORD_VARGS5(__VA_ARGS__)
#define LE_WORD_VARGS7(a, ...) LE_WORD_VARG(a), LE_WORD_VARGS6(__VA_ARGS__)
#define LE_WORD_VARGS8(a, ...) LE_WORD_VARG(a), LE_WORD_VARGS7(__VA_ARGS__)
#define LE_GC_FIXED(po, fn, fl, args) po, fn, fl, args
#define LE_GC4(...) LE_GC_FIXED(__VA_ARGS__)
#define LE_GC5(po, fn, fl, args, ...) \
    po, fn, fl, args, LE_WORD_VARGS1(__VA_ARGS__)
#define LE_GC6(po, fn, fl, args, ...) \
    po, fn, fl, args, LE_WORD_VARGS2(__VA_ARGS__)
#define LE_GC7(po, fn, fl, args, ...) \
    po, fn, fl, args, LE_WORD_VARGS3(__VA_ARGS__)
#define LE_GC8(po, fn, fl, args, ...) \
    po, fn, fl, args, LE_WORD_VARGS4(__VA_ARGS__)
#define LE_GC9(po, fn, fl, args, ...) \
    po, fn, fl, args, LE_WORD_VARGS5(__VA_ARGS__)
#define LE_GC10(po, fn, fl, args, ...) \
    po, fn, fl, args, LE_WORD_VARGS6(__VA_ARGS__)
#define LE_GC11(po, fn, fl, args, ...) \
    po, fn, fl, args, LE_WORD_VARGS7(__VA_ARGS__)
#define LE_GC12(po, fn, fl, args, ...) \
    po, fn, fl, args, LE_WORD_VARGS8(__VA_ARGS__)
#define LE_GC_PICK(_1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, N, ...) N
#define psyco_generic_call(...)                                             \
    (psyco_generic_call)(LE_GC_PICK(__VA_ARGS__, LE_GC12, LE_GC11, LE_GC10, \
                                    LE_GC9, LE_GC8, LE_GC7, LE_GC6, LE_GC5, \
                                    LE_GC4, , , )(__VA_ARGS__))

#include "cf_flags.h"

/* To emit the call to other code blocks emitted by Psyco. 'argsources' gives
   the run-time sources for the arguments, as specified by
   psyco_build_frame(). */
/* How CPython runs a frame that compiled code calls: from Python, with no
   C between, or from C, as a consumer such as sum() runs a generator, as
   next() or a generator's send() steps one, or as PyObject_Call runs the
   bound method of an f(*a, **kw) call */
enum le_through_c {
    LE_C_NONE,
    LE_C_CONSUMER,
    LE_C_NEXT,
    LE_C_SEND,
    LE_C_EX_METHOD,
    LE_C_WAYS
};
/* after a compiled call (psyfunc.c): where 'through_c' isn't LE_C_NONE,
   the C count it took for a frame CPython runs from C given back; false
   with an exception set */
EXTERNFN bool
psyco_c_level_leave(PsycoObject *po, int through_c);
/* the condition under which 'levels' Py_EnterRecursiveCall tests, each
   inside the last, made by C called here could pass the recursion
   limit (psyco_depth_low); nothing is counted */
EXTERNFN condition_code_t
psyco_recursion_levels_over(PsycoObject *po, int levels);
/* tests the 32-bit int at 'address' at run time: CC_NE if it isn't 0 */
EXTERNFN condition_code_t
psyco_int32_nonzero_at(PsycoObject *po, void *address);
/* compares the words at 'a' and 'b' at run time: CC_NE if they differ */
EXTERNFN condition_code_t
psyco_words_differ_at(PsycoObject *po, const void *a, const void *b);
/* tests the 32-bit int at 'offset' in the run-time pointer 'vbase': CC_NE
   if it isn't 0 */
EXTERNFN condition_code_t
psyco_int32_nonzero_in(PsycoObject *po, vinfo_t *vbase, long offset);
/* the same for the 16-bit int there */
EXTERNFN condition_code_t
psyco_int16_nonzero_in(PsycoObject *po, vinfo_t *vbase, long offset);
/* compares the signed 32-bit int at 'offset' in the run-time pointer
   'vbase' with 'value': CC_L if it is below */
EXTERNFN condition_code_t
psyco_int32_below_in(PsycoObject *po, vinfo_t *vbase, long offset, long value);
/* adds 'delta' (-128 to 127) to the signed 32-bit int at 'offset' in the
   run-time pointer 'vbase', in place: CC_L if the sum is below 0 */
EXTERNFN condition_code_t
psyco_int32_add_in(PsycoObject *po, vinfo_t *vbase, long offset, long delta);
/* sets 'bits' in the 32-bit int at 'offset' in the run-time pointer
   'vbase' */
EXTERNFN void
psyco_int32_or_in(PsycoObject *po, vinfo_t *vbase, long offset, long bits);
/* clears the bits not in 'bits' in the 32-bit int at 'offset' in the
   run-time pointer 'vbase' */
EXTERNFN void
psyco_int32_and_in(PsycoObject *po, vinfo_t *vbase, long offset, long bits);
/* the condition that the 32-bit int at 'offset' in the run-time pointer
   'vbase' is not 'value' */
EXTERNFN condition_code_t
psyco_int32_differs_in(PsycoObject *po, vinfo_t *vbase, long offset,
                       long value);
/* the double at 'offset' in the run-time pointer 'vbase', a new run-time
   value in an XMM register */
EXTERNFN vinfo_t *
psyco_double_in(PsycoObject *po, vinfo_t *vbase, long offset);
/* ceval's eval_breaker test at a loop head or after a call (psyfunc.c);
   false with an exception set */
EXTERNFN bool
psyco_check_eval_breaker(PsycoObject *po, int at);
/* whether a C function is one after which a call needs no eval_breaker
   test (psyfunc.c) */
EXTERNFN bool
psyco_cannot_block(void *c_function);
/* whether a call of a C function with these arguments runs no Python code
   (psyfunc.c): NO_PYTHON_CHANGES_LIST if it may change a list given to it,
   so pieces lists are made first */
#define NO_PYTHON_NOT 0
#define NO_PYTHON 1
#define NO_PYTHON_CHANGES_LIST 2
/* the table's kind for NO_PYTHON while every argument is an exact str or
   int, or None */
#define NO_PYTHON_EXACT_ARGS 3
EXTERNFN int
psyco_runs_no_python(void *c_function, const char *arguments, va_list vargs);
struct le_returns_s;
/* A call of the compiled code at 'codebuf', whose code object's return
   contexts are 'returns' (returns.h). 'through_c' as
   psyco_c_level_leave's; 'vfunc' is the function called, or NULL, which
   the call's record keeps (frames.h:le_call_record_t) */
EXTERNFN vinfo_t *
psyco_call_psyco(PsycoObject *po, CodeBufferObject *codebuf,
                 struct le_returns_s *returns, Source argsources[],
                 int argcount, int through_c, vinfo_t *vfunc);
/* A return of 'retval' (x64/iencoding.c): its context in the code
   object's table (returns.h), numbered if new, and what goes in RAX in
   *retsource. A shape's parts are loaded into their registers, each
   object part owned by the caller, and a compact instance's block goes
   with the count the frame owned; an object is computed and its
   reference given. -1 on an error. */
EXTERNFN int
psyco_return_context(PsycoObject *po, vinfo_t *retval, Source *retsource);
/* fills a compiled call's return site (returns.h) as the call is
   compiled: 'ret' its return address, 'zero' the code for context 0
   after the test, and the respawn at the call (dispatcher.c) */
struct le_return_site_s;
EXTERNFN void
psyco_return_site_init(PsycoObject *po, struct le_return_site_s *site,
                       struct le_returns_s *returns, code_t *ret,
                       code_t *zero);
/* a respawn's stub reached by an unconditional jump written here; the
   code that follows is never reached (dispatcher.c) */
EXTERNFN void
psyco_respawn_jump(PsycoObject *po);
/* As psyco_call_psyco, to the compiled code at 'ventry' (run time or a
   constant), running a generator's body on its frame 'vframe' (run time).
   The callee's result as it is, with no reference and not checked; the
   depth is left to the caller. With 'returns', the callee's return
   contexts, the call has a return site (returns.h) and '*context' says
   which this code is compiled for: other than 0, the value received in
   it, as psyco_call_psyco gives it; for LE_RETURN_ERROR, NULL. */
EXTERNFN vinfo_t *
psyco_call_psyco_on_frame(PsycoObject *po, vinfo_t *ventry,
                          Source argsources[], int argcount, vinfo_t *vframe,
                          struct le_returns_s *returns, int *context);
/* The same, resuming the generator whose words are 'argsources[1]'
   (generators.h) with 'argsources[0]', an object sent as a new reference
   in context 0, or nothing in context 'k' (LE_RETURN_ERROR, or
   LE_GEN_THROW_IN) with the exception set: 'running' stored as its call
   address, and the call made here, to the call address it had. */
EXTERNFN vinfo_t *
psyco_gen_resume_call(PsycoObject *po, Source argsources[2], vinfo_t *vwords,
                      code_t *running, int k, struct le_returns_s *returns,
                      int *context);

/* A generator's yield from its body on its tiny stack (generators.h):
   every register kept, 'vvalue' in its return context (returns.h), with
   a reference of its own, returned to the resumer, and back when a
   resume calls the code after it. 1 with what was sent then in '*sent',
   a reference of its own; 2 where it is resumed in the error context, to
   raise the exception set; -1 with an exception set in 'po'. An async
   generator's await pausing ('await_pause') returns 'vvalue' as an object
   in LE_GEN_AWAIT_PAUSE instead (generators.h), its record saying so. */
EXTERNFN int
psyco_gen_yield(PsycoObject *po, vinfo_t *vvalue, vinfo_t **sent,
                bool await_pause);
/* the body's frame base, its top's 'marker' (generators.h), in a register */
EXTERNFN vinfo_t *
psyco_gen_frame_base(PsycoObject *po);
/* the body's end: 'retval' in its context 'context' returned to the
   resumer, from the stack pointer at its top; as psyco_finish_return */
EXTERNFN code_t *
psyco_gen_body_return(PsycoObject *po, Source retval, int context);
/* the body's call address set to 'stub' (generators.h), from its top */
EXTERNFN void
psyco_gen_finished_store(PsycoObject *po, code_t *stub);

PSY_INLINE int
get_arguments_count(vinfo_array_t *vlocals)
{
    int retpos = getstack(vlocals->items[INDEX_LOC_CONTINUATION]->source);
    extra_assert(retpos != RunTime_StackNone);
    /* the words above the return address: the frame base and the
       arguments */
    return (retpos - (INITIAL_STACK_DEPTH + 2 * sizeof(long))) / sizeof(long);
}

/*****************************************************************/
/***   Emit common instructions                                ***/

/* Returns a condition code for: "'vi' is not null". Warning, when a
   function returns a condition code it must be used immediately, before
   there is any chance for new code to be emitted. If you are unsure, use
   psyco_vinfo_condition() to turn the condition code into a 0 or 1 integer. */
EXTERNFN condition_code_t
integer_non_null(PsycoObject *po, vinfo_t *vi);

/* Same as above, but consumes the reference on 'vi'. Also checks if
   'vi==NULL' and returns CC_ERROR in this case. */
EXTERNFN condition_code_t
integer_NON_NULL(PsycoObject *po, vinfo_t *vi);

/* Instructions with an 'ovf' parameter will check for overflow
   if 'ovf' is true. They return NULL if an overflow is detected. */
EXTERNFN
vinfo_t *
integer_add(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, bool ovf);
EXTERNFN /* 'unsafe': optimize by silently assuming no overflow is possible */
    vinfo_t *
    integer_add_i(PsycoObject *po, vinfo_t *v1, long value2, bool unsafe);
EXTERNFN
vinfo_t *
integer_sub(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, bool ovf);
EXTERNFN
vinfo_t *
integer_mul(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, bool ovf);
EXTERNFN
vinfo_t *
integer_or(PsycoObject *po, vinfo_t *v1, vinfo_t *v2);
EXTERNFN
vinfo_t *
integer_xor(PsycoObject *po, vinfo_t *v1, vinfo_t *v2);
EXTERNFN
vinfo_t *
integer_and(PsycoObject *po, vinfo_t *v1, vinfo_t *v2);
EXTERNFN
vinfo_t *
integer_lshift(PsycoObject *po, vinfo_t *v1, vinfo_t *v2);
EXTERNFN /* signed */
    vinfo_t *
    integer_rshift(PsycoObject *po, vinfo_t *v1, vinfo_t *v2);
EXTERNFN /* signed */
    vinfo_t *
    integer_rshift_i(PsycoObject *po, vinfo_t *v1, long counter);
EXTERNFN /* unsigned */
    vinfo_t *
    integer_urshift_i(PsycoObject *po, vinfo_t *v1, long counter);
/* the low 'size' bytes of word v, sign- or zero-extended, as libffi passes
   and returns them */
EXTERNFN
vinfo_t *
integer_extend(PsycoObject *po, vinfo_t *v, int size, bool is_signed);
EXTERNFN
vinfo_t *
integer_neg(PsycoObject *po, vinfo_t *v1, bool ovf);
/* Comparison: 'py_op' is one of Python's rich comparison numbers
   Py_LT, Py_LE, Py_EQ, Py_NE, Py_GT, Py_GE
   optionally together with COMPARE_UNSIGNED, CHEAT_MAXINT. */
EXTERNFN condition_code_t
integer_cmp(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, int py_op);
EXTERNFN condition_code_t
integer_cmp_i(PsycoObject *po, vinfo_t *v1, long value2, int py_op);
#define COMPARE_UNSIGNED 8
#define CHEAT_MAXINT                            \
    16 /* assume only a constant can be exactly \
          LONG_MIN or LONG_MAX */
#define COMPARE_BASE_MASK 7
#define COMPARE_OP_MASK 15

/* make a run-time copy of a vinfo_t */
EXTERNFN vinfo_t *
make_runtime_copy(PsycoObject *po, vinfo_t *v);
/* CC_uL if the stack pointer is below this thread's call threshold
   (Python/threadstate.h:c_stack_soft_limit) */
EXTERNFN condition_code_t
psyco_call_threshold(PsycoObject *po);
/* CC_uL if 'levels' new Python levels inside po's innermost could pass
   the recursion limit: the stack pointer, less LE_FRAME_STACK for each
   LE_FRAME_LEVELS of them past the first, below this thread's depth_low
   (Python/threadstate.h). From code on a generator's segment, the
   thread's stack pointer, where its calls run (x64/iencoding.c:
   call_stack_compare). */
EXTERNFN condition_code_t
psyco_depth_low(PsycoObject *po, int levels);
#if LE_STACK_SEGMENTS
/* CC_uL if the stack is below this thread's low mark (segments.c), and a
   Python call should be made on a segment */
EXTERNFN condition_code_t
psyco_stack_low(PsycoObject *po);
#endif
#if LE_HAS_C_STACK_SOFT_LIMIT
/* the machine's stack pointer, at run time */
EXTERNFN vinfo_t *
psyco_stack_pointer(PsycoObject *po);
#endif

/* store 'v' in the local '*slot', releasing what it held */
EXTERNFN void
psyco_rebind_local(PsycoObject *po, vinfo_t **slot, vinfo_t *v);

PSY_INLINE int
intlog2(long value)
{
    int counter = 0;
    while ((1 << counter) < value) counter++;
    return counter;
}

/*****************************************************************/
/***   code termination                                        ***/

/* Give the machine frame its frame_obj word (Python/frames.c,
   le_frame_rec_t), the first word below its return address, b - 8 from
   its frame base b. Nothing is emitted: the word is unset, a compile-time
   NULL, and its slot is reserved by the frame's first stack adjustment
   (psyco_frame_word_fold). The compiler stores NULL there, and the word is
   run-time from then on (set), before the first call that can run Python
   on each path (psyco_frame_obj_word_set); exits test it only where it is
   set. */
EXTERNFN void
psyco_emit_header(PsycoObject *po);
/* the header of a machine frame that has none yet, given before any code
   that could leave a value where the word goes */
EXTERNFN void
psyco_frame_header(PsycoObject *po);
/* the frame_obj word of the machine frame po's level is in: a
   compile-time NULL where unset, else its run-time stack slot; NULL before
   the header */
EXTERNFN vinfo_t *
psyco_frame_obj_word(PsycoObject *po);
/* the same, set first, emitting the store of NULL where it is unset: for
   a call that can run Python, or code giving the word to C */
EXTERNFN vinfo_t *
psyco_frame_obj_word_set(PsycoObject *po);
/* the code compiled from a stub reached with the word unset, which the
   stub's C entry stored NULL in: the store as its first instruction, then
   the slot reserved; the stub's first entry goes on after the store
   (le_frame_word_store_size) */
EXTERNFN void
psyco_frame_obj_word_set_first(PsycoObject *po);

/* write a return in return context 'context' (returns.h), clearing the
   stack as necessary, and releases 'po'. 'retval' goes in RAX unless it
   is SOURCE_DUMMY; it may not be virtual-time. */
EXTERNFN code_t *
psyco_finish_return(PsycoObject *po, Source retval, int context);

/*****************************************************************/
/***   run-time switches                                       ***/

typedef struct c_promotion_s {
    source_virtual_t header;
    int pflags;
} c_promotion_t;

#define PFlagPyObj 1
#define PFlagMegamorphic 2
#define PFlagStaticType 4 /* with PFlagPyObj|PFlagMegamorphic */
#define PFlagInterpret 8  /* with PFlagPyObj|PFlagMegamorphic */
#define PFlagFused 16     /* with PFlagPyObj */
#define PFlagLayout 32    /* with PFlagMegamorphic */

/* The pseudo-exceptions meaning 'promote me' but against no particular
   fixed_switch_t. The second one has the SkFlagPyObj flag. */
EXTERNVAR c_promotion_t psyco_nonfixed_promotion;
EXTERNVAR c_promotion_t psyco_nonfixed_pyobj_promotion;

/* The same, but detecting megamorphic sites, where many different run-time
   values keep showing up.  Promotion stop after MEGAMORPHIC_MAX different
   values. */
EXTERNVAR c_promotion_t psyco_nonfixed_promotion_mega;
EXTERNVAR c_promotion_t psyco_nonfixed_pyobj_promotion_mega;

/* The same, but a value that is not a static (non-heap) type is never made
   a constant: it goes to the site's megamorphic version at once, and that
   version is not one of the MEGAMORPHIC_MAX values. A constant is
   referenced by the compiled code for good, which is free for a static type
   and keeps anything else alive. */
EXTERNVAR c_promotion_t psyco_static_type_promotion;

/* The same, but the megamorphic version has no generic path: from the
   instruction that promotes, the frame goes on in ceval
   (pycompiler.c:psyco_go_interpreted). Psyco_NeedType's, whose callers
   need a type. */
EXTERNVAR c_promotion_t psyco_interp_pyobj_promotion;

/* Psyco_NeedType's in a generator expression's fused code, which can't go
   on in ceval: every value gets its version, but past MEGAMORPHIC_MAX
   values the generator expression stops being fused (mergepoints.h:
   psyco_fuse_stopped), so calls after this one run it as a generator. */
EXTERNVAR c_promotion_t psyco_fused_pyobj_promotion;

/* A compact block's layout (compact.h:le_layout_t), as
   psyco_nonfixed_promotion_mega, but a deprecated layout's version is not
   counted towards MEGAMORPHIC_MAX, and is dropped from the site as a
   current layout's is added: the site's case for a layout is replaced as
   its class widens, not added to. */
EXTERNVAR c_promotion_t psyco_layout_promotion;

#define MEGAMORPHIC_MAX 5

/* Check if the given virtual source is a promotion exception */
EXTERNFN bool
psyco_vsource_is_promotion(VirtualTimeSource source);

#endif /* _CODEGEN_H */
