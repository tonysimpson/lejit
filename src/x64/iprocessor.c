/*
 * Entry from C into compiled code. Glue generated at start-up converts the C
 * ABI to the Psyco convention: it saves the callee-saved registers, aligns the
 * stack, keeps the words frame walks read (processor.h:LE_GLUE_*) and pushes
 * the arguments. This file also generates psyco_int_mul_ovf (used for
 * compile-time overflow checks).
 */
#include "../Python/frames.h"
#include "../Python/pyruntime.h"
#include "../Python/threadstate.h"
#include "../codemanager.h"
#include "../dispatcher.h"
#include "../processor.h"
#include "../segments.h"
#include "../generators.h"
#include "iencoding.h"
#include "ipyencoding.h"
#include "../initialize.h"
#include "../mechanisms/recursion.h"
#include "../returns.h"

typedef PyObject *(*glue_run_code_fn)(code_t *code_target, long *stack_end,
                                      long *initial_stack,
                                      struct frame_runtime_s *fr, void *chain,
                                      PyFunctionObject *func);

static glue_run_code_fn glue_run_code_aligned;

static glue_run_code_fn glue_run_code_unaligned;

/* the record of the call to compiled code that glue just wrote, which
   its no-op names */
static code_t *
glue_call_record(PsycoObject *po, code_t *code)
{
    char *at = psyco_code_record(code, &po->codelimit, LE_RECORD_SIZE(1));
    psyco_assert(at != NULL);
    po->call_record = (le_call_record_t *)at;
    return psyco_call_record_nop(po, code);
}

/* the parts of a shape, from their registers into the thread's state
   (Python/threadstate.h: returned), laid out as LE_RETURN_SLOTS. Changes
   R11. */
static code_t *
parts_kept(code_t *code)
{
    int j;
    for (j = 0; j < LE_RETURN_PARTS; j++)
        MOV_FS_R(le_returned_at + (2 + j) * (long)sizeof(long),
                 le_return_regs[j]);
    for (j = 0; j < LE_RETURN_PARTS; j++) {
        MOVQ_QR_XMM(REG_X64_R11, j);
        MOV_FS_R(
            le_returned_at + (2 + LE_RETURN_PARTS + j) * (long)sizeof(long),
            REG_X64_R11);
    }
    return code;
}

/* After glue's call to compiled code, which C called: C gets a real
   object (psyco_processor_run), and a shape returned says so with 1 in
   RAX, its context and parts kept in the thread's state, as does a shape
   in context 0, which puts 1 in RAX; an error gives NULL. Changes R10. */
/* a jump forward, 'cc' or always (-1), its 32-bit target written by
   near_land once the code it goes to is */
static code_t *
near_jump(code_t *code, int cc, code_t **at)
{
    if (cc < 0)
        *code++ = 0xE9;
    else {
        *code++ = 0x0F;
        *code++ = 0x80 | cc;
    }
    code += 4;
    *at = code;
    return code;
}
static void
near_land(code_t *code, code_t *at, bool conditional)
{
    *(int32_t *)(at - 4) = (int32_t)(code - at);
    if (conditional)
        le_trace_jump_cond(at - 6, at, code);
    else
        le_trace_jump(at - 5, code);
}

static code_t *
glue_returned(PsycoObject *po, code_t *code)
{
    code_t *zero, *other, *error_done, *object_done;
    TEST_R_R(REG_X64_R10, REG_X64_R10);
    code = near_jump(code, CC_E, &zero);
    CMP_I8_DR(LE_RETURN_ERROR, REG_X64_R10);
    code = near_jump(code, CC_NE, &other);
    XOR_R_R(REG_X64_RAX, REG_X64_RAX);
    code = near_jump(code, -1, &error_done);
    near_land(code, zero, true);
    CMP_I8_R(1, REG_X64_RAX);
    code = near_jump(code, CC_NE, &object_done);
    MOV_FS_I32(le_returned_at, 0);
    BEGIN_SHORT_JUMP(0);
    near_land(code, other, true);
    MOV_FS_R(le_returned_at, REG_X64_R10);
    MOV_FS_R(le_returned_at + (long)sizeof(long), REG_X64_RAX);
    MOV_R_IABS(REG_X64_RAX, 1);
    END_SHORT_JUMP(0);
    code = parts_kept(code);
    near_land(code, error_done, false);
    near_land(code, object_done, true);
    return code;
}

/* The layout below 'g', the frame base the glue pushes for the code it
   calls, is fixed, for frame walks (frames.c, LE_GLUE_*): the saved R15,
   R14, R13, R12, RBX and RBP, the thread's current_frame as it was
   (Python/threadstate.h), the run's FrameRuntime, the thread's entry as
   it was, the function a frameless run runs, and the chain frame it
   entered from (the run's own, or a frameless run's caller's). The
   thread's entry is 'g' while the code runs; both
   words are put back as the code returns. At 'g' is a copy of the return
   address, then LE_GLUE_PAD if the stack needed aligning, then the return
   address. Where LE_KEEPS_FRAME_POINTERS, RBP stays the glue's frame pointer
   while compiled code runs, which never changes it, so frame-pointer unwinders
   go from compiled code to the copy and on into the C that called it;
   elsewhere compiled code allocates RBP, and the layout stays the same. */

static void
write_glue_run_code_fn(PsycoObject *po, bool aligned)
{
    BEGIN_CODE
    if (!aligned) {
        PUSH_I(LE_GLUE_PAD);
        PUSH_O(REG_X64_RSP, 8);
    }
    else {
        PUSH_O(REG_X64_RSP, 0);
    }
    PUSH_R(REG_X64_RBP);
    MOV_R_R(REG_X64_RBP, REG_X64_RSP);
    PUSH_R(REG_X64_RBX);
    PUSH_R(REG_X64_R12);
    PUSH_R(REG_X64_R13);
    PUSH_R(REG_X64_R14);
    PUSH_R(REG_X64_R15);
    MOV_R_FS(REG_X64_R11, le_current_frame_at);
    PUSH_R(REG_X64_R11);
    PUSH_R(REG_X64_RCX); /* the run */
    MOV_R_FS(REG_X64_R11, le_thread_entry_at);
    PUSH_R(REG_X64_R11);
    LEA_R_O(REG_X64_R11, REG_X64_RBP, sizeof(long));
    MOV_FS_R(le_thread_entry_at, REG_X64_R11);
    PUSH_R(REG_X64_R9); /* the function */
    PUSH_R(REG_X64_R8); /* the chain frame */
    BEGIN_SHORT_JUMP(0);
    BEGIN_REVERSE_SHORT_JUMP(1);
    SUB_R_I8(REG_X64_RSI, 8);
    PUSH_A(REG_X64_RSI);
    END_SHORT_JUMP(0);
    CMP_R_R(REG_X64_RDX, REG_X64_RSI);
    END_REVERSE_SHORT_COND_JUMP(1, CC_NE);
    /* the frame base above the return address, as compiled code's calls
       leave it: here the copy of the glue's own return address */
    LEA_R_O(REG_X64_R11, REG_X64_RBP, sizeof(long));
    PUSH_R(REG_X64_R11);
    CALL_R(REG_X64_RDI);
    le_glue_returns[aligned] = po->call_end;
    code = glue_call_record(po, code);
    code = glue_returned(po, code);
    /* the callee leaves the arguments and the frame base, as many as the
       run has: the stack pointer back from the thread's entry, 'g' */
    MOV_R_FS(REG_X64_R10, le_thread_entry_at);
    LEA_R_O(REG_X64_RSP, REG_X64_R10, -11 * (long)sizeof(long));
    MOV_R_O(REG_X64_R10, REG_X64_RSP, 2 * sizeof(long));
    MOV_FS_R(le_thread_entry_at, REG_X64_R10);
    MOV_R_O(REG_X64_R10, REG_X64_RSP, 4 * sizeof(long));
    MOV_FS_R(le_current_frame_at, REG_X64_R10);
    ADD_R_I8(REG_X64_RSP, 5 * sizeof(long));
    POP_R(REG_X64_R15);
    POP_R(REG_X64_R14);
    POP_R(REG_X64_R13);
    POP_R(REG_X64_R12);
    POP_R(REG_X64_RBX);
    POP_R(REG_X64_RBP);
    ADD_R_I8(REG_X64_RSP, aligned ? 8 : 16);
    RET();
    END_CODE
}

static inline PyObject *
run_glue(CodeBufferObject *codebuf, long initial_stack[],
         struct frame_runtime_s *fr, void *chain, PyFunctionObject *func,
         bool aligned)
{
    int argc = RUN_ARGC(codebuf);
    if (aligned)
        return glue_run_code_aligned(codebuf->codestart, initial_stack + argc,
                                     initial_stack, fr, chain, func);
    return glue_run_code_unaligned(codebuf->codestart, initial_stack + argc,
                                   initial_stack, fr, chain, func);
}

DEFINEFN
PyObject *
psyco_processor_run(CodeBufferObject *codebuf, long initial_stack[],
                    struct frame_runtime_s *fr, void *chain,
                    PyFunctionObject *func)
{
    int argc = RUN_ARGC(codebuf);
    int regs_saved = 6;
    int current_frame_saved = 1;
    int run_pushed = 1;
    int entry_saved = 1;
    int chain_and_function = 2;
    int frame_base = 1;
    int return_address = 2; /* and its copy */
    bool aligned;
    le_thread_state *t;
    uintptr_t released[3];
    PyObject *result;
    /* taken first: ceval may end the frame meanwhile */
    PyCodeObject *co = func != NULL ? (PyCodeObject *)func->func_code
                                    : le_frame_code((le_frame_t *)chain);
    /* we need to work out if the call to psyco code would be made with the
     * stack 16 bytes aligned and adjust accordingly - we assume everything
     * pushed to the stack is 8 bytes wide and the call from C will be aligned
     * before the call (in the call it is off by 8 due to return address), so
     * we only need to know if an odd number of this is pushed to the stack
     * before the call.
     */
    aligned =
        !((argc + regs_saved + current_frame_saved + run_pushed + entry_saved +
           chain_and_function + frame_base + return_address) &
          1);
    le_thread_state_enter();
    t = le_thread_state_get();
    if (t->released_call[1] != 0) {
        /* entered from C that compiled code called with the GIL released
           (a ctypes callback): its copy is kept for after */
        memcpy(released, t->released_call, sizeof(released));
        result = run_glue(codebuf, initial_stack, fr, chain, func, aligned);
        memcpy(t->released_call, released, sizeof(released));
    }
    else
        result = run_glue(codebuf, initial_stack, fr, chain, func, aligned);
    return le_return_from_c(co, result);
}

DEFINEFN PyObject *
le_return_from_c(PyCodeObject *co, PyObject *r)
{
    long *kept = le_thread_state_get()->returned;
    le_returns_t *t;
    long k;
    if (r != (PyObject *)1)
        return r;
    k = kept[0];
    if (k == LE_GEN_AWAIT_PAUSE)
        return (PyObject *)kept[1];
    t = le_code_extra_get(co)->returns;
    psyco_assert(t != NULL && k < t->count);
    if (t->shapes[k] == NULL)
        return (PyObject *)kept[1];
    return le_return_box(t->shapes[k], kept + 2);
}

typedef char (*psyco_int_mul_ovf_fn)(long a, long b);

DEFINEVAR psyco_int_mul_ovf_fn psyco_int_mul_ovf;

static void
write_psyco_int_mul_ovf(PsycoObject *po)
{
    BEGIN_CODE
    IMUL_R_R(REG_X64_RDI, REG_X64_RSI);
    XOR_R_R(REG_X64_RAX, REG_X64_RAX);
    SET_R_CC(REG_X64_RAX, CC_O);
    RET();
    END_CODE
}

/* The shared half of every stub (idispatcher.h:psyco_write_stub). A stub
   loads its record into R11 and jumps here; a 'call' would leave the CPU's
   return-address predictor one entry off, and every later 'ret' would
   mispredict (go lost 8% that way). Entered from compiled code (a
   conditional jump, or a promotion site's miss path), with the stack at any
   alignment: saves RAX (it may hold a result with no tracked location yet),
   calls psyco_stub_enter(record, RSI) on an aligned stack, and jumps to the
   code it returns with RSP as it was. RSI must stay untouched until the
   call: a promotion stub passes its run-time value there.
   Other registers need no saving (only callee-saved ones are allocated,
   and XMM8-XMM14, which are saved here);
   the flags are not saved: promotion spills them first (NEED_CC) and
   psyco_coding_pause asserts none is left. */
static code_t *psyco_stub_trampoline;

/* XMM8-XMM14 below RSP, which must be 16-byte aligned and stays so: C
   code clobbers every XMM register, and compiled code may hold doubles in
   these */
#define XMM_SAVE_AREA (LE_XMM_SAVE_WORDS * (long)sizeof(long))
static code_t *
save_tracked_xmm(code_t *code)
{
    int i;
    SUB_R_I8(REG_X64_RSP, XMM_SAVE_AREA);
    for (i = 0; i < 7; i++) MOVSD_O_XMM(REG_X64_RSP, 8 * i, 8 + i);
    return code;
}
static code_t *
restore_tracked_xmm(code_t *code)
{
    int i;
#if ALL_CHECKS
    code = psyco_clobber_xmm(code); /* as the C code may */
#endif
    for (i = 0; i < 7; i++) MOVSD_XMM_O(8 + i, REG_X64_RSP, 8 * i);
    ADD_R_I8(REG_X64_RSP, XMM_SAVE_AREA);
    return code;
}
/* The same for a respawn's stub, which loads its record's address (just
   after the stub) and comes here to run psyco_respawn_enter. */
static code_t *psyco_respawn_trampoline;

/* the registers a callee's return leaves a shape's parts in (returns.h),
   kept by the code a stub or the hand-off stub runs: the code after a
   call reads them once it is compiled */
static code_t *
push_return_parts(code_t *code)
{
    int i;
    for (i = 0; i < LE_RETURN_PARTS; i++) PUSH_R(le_return_regs[i]);
    return code;
}
static code_t *
pop_return_parts(code_t *code)
{
    int i;
    for (i = LE_RETURN_PARTS; i--;) POP_R(le_return_regs[i]);
    return code;
}
/* and the XMM registers its doubles are in, just below the general ones
   push_return_parts pushed (le_return_slots_kept) */
static code_t *
push_return_doubles(code_t *code)
{
    int i;
    SUB_R_I8(REG_X64_RSP, LE_RETURN_PARTS * 8);
    for (i = 0; i < LE_RETURN_PARTS; i++) MOVSD_O_XMM(REG_X64_RSP, 8 * i, i);
    return code;
}
static code_t *
pop_return_doubles(code_t *code)
{
    int i;
    for (i = 0; i < LE_RETURN_PARTS; i++) MOVSD_XMM_O(i, REG_X64_RSP, 8 * i);
    ADD_R_I8(REG_X64_RSP, LE_RETURN_PARTS * 8);
    return code;
}

DEFINEFN void
le_return_slots_kept(const long *saved, long *slots)
{
    int i;
    for (i = 0; i < LE_RETURN_PARTS; i++) {
        slots[i] = saved[LE_RETURN_PARTS - 1 - i];
        slots[LE_RETURN_PARTS + i] = saved[i - LE_RETURN_PARTS];
    }
}

/* The stack a slow path's C call runs on, aligned, from code on the
   thread's stack at any alignment, with 'word' in the word below the
   stack pointer to go back to. Changes RAX. */
static code_t *
c_stack_take_with(code_t *code, reg_t word)
{
    MOV_R_R(REG_X64_RAX, REG_X64_RSP);
    AND_R_I8(REG_X64_RSP, -16);
    PUSH_R(REG_X64_RAX); /* the stack pointer to go back to */
    PUSH_R(word);
    return code;
}
static code_t *
c_stack_take(code_t *code)
{
    return c_stack_take_with(code, REG_X64_RAX);
}

/* back from either's stack, after the call */
static code_t *
c_stack_give(code_t *code)
{
    LEA_R_O(REG_X64_RSP, REG_X64_RSP, sizeof(long));
    POP_R(REG_X64_RSP);
    return code;
}

DEFINEVAR code_t *le_glue_returns[3];

/*** Generators' stubs and their step from C (generators.h) ***/

DEFINEVAR code_t *le_gen_marker;
DEFINEVAR code_t *le_gen_start_stub;
DEFINEVAR code_t *le_gen_running_stubs;
DEFINEVAR code_t *le_gen_finished_stubs;
DEFINEVAR le_gen_step_fn le_gen_step_glue;

/* A stub's C half, from a resume (generators.h): entered as the code
   after a yield is, the return address at RSP, the value sent in RAX
   (a new reference, or none in the error context), the context in R10,
   the words in R11, 'pushed' words pushed above the return address since.
   'fn' gets the words, the value and the context, and, with 'which', what
   the stub is (generators.c:le_gen_stub_raise); it runs on this stack,
   aligned, the resume's call walkable from the thread's current_frame.
   Changes RDI, RSI, RDX, RCX, R10 and RAX. */
static code_t *
gen_stub_c(PsycoObject *po, code_t *code, void *fn, int pushed)
{
    LEA_R_O(REG_X64_RDI, REG_X64_RSP, sizeof(long) * (1 + pushed));
    MOV_FS_R(le_current_frame_at, REG_X64_RDI);
    MOV_R_R(REG_X64_RDI, REG_X64_R11);
    MOV_R_R(REG_X64_RSI, REG_X64_RAX);
    MOV_R_R(REG_X64_RDX, REG_X64_R10);
    code = c_stack_take(code);
    CALL_I(fn);
    code = c_stack_give(code);
    return code;
}

/* A stub's entries (generators.h): another context's, a jump over the
   value's, which sets the value's context, 0, in R10; the value's entry,
   the stub's address, returned. Each is LE_GEN_THROW_ENTRY bytes. */
static code_t *
gen_stub_entries(code_t *code, code_t **entry)
{
    code_t *jump = code;
    code += LE_GEN_THROW_ENTRY;
    *entry = code;
    RETURN_CONTEXT_SET(0);
    extra_assert(code - *entry <= LE_GEN_THROW_ENTRY);
    {
        code_t *after = code;
        code = jump;
        JUMP_TO(after);
        code = after;
    }
    return code;
}

/* a stub of LE_GEN_STUB_SIZE bytes, from its other context's entry:
   'which' in RCX, on to 'common' */
static code_t *
gen_stub_write(code_t *code, long which, code_t *common)
{
    code_t *start = code, *entry;
    code = gen_stub_entries(code, &entry);
    MOV_R_I(REG_X64_RCX, which);
    JUMP_TO(common);
    psyco_assert(code - start <= LE_GEN_STUB_SIZE);
    while (code - start < LE_GEN_STUB_SIZE) WRITE_1(0xCC);
    return code;
}

#define GEN_TOP_AT(field) \
    (-(long)sizeof(le_gen_top_t) + (long)offsetof(le_gen_top_t, field))
#define CODE_EXTRA_AT(field) ((long)offsetof(le_code_extra_t, field))
/* cmp [rm + o], r; mov r, [base + index * scale + o] and back: offsets
   of any size */
#define CMP_R_O(r, rm, o) \
    OFFSET_ENCODING(false, true, 1, 0x39, 0, 0, 0, 0, r, rm, o)
#define MOV_R_X(r, base, o, index, scale) \
    SIB_ENCODING(false, true, 1, 0x8B, 0, 0, 0, 0, r, base, o, index, scale)
#define MOV_X_R(base, o, index, scale, r) \
    SIB_ENCODING(false, true, 1, 0x89, 0, 0, 0, 0, r, base, o, index, scale)
/* bsr r, rm: the index of rm's highest set bit */
#define BSR_R_R(r, rm) DIRECT_ENCODING(true, 2, 0x0F, 0xBD, 0, 0, r, rm)
_Static_assert(sizeof(((le_code_extra_t *)0)->cold) == 4,
               "LeJIT: the start stub writes le_code_extra_t.cold as 4 bytes");
_Static_assert(LE_GEN_POOL_MIN == 512,
               "LeJIT: the start stub finds a stack's class for 512 bytes");

/* The start stub's common path, entered as the stub is: a block's body
   started with no C where a value's context sends None, its code's
   record says how (psyco.h:le_code_extra_t.body_fast), its entry is
   compiled for its function's globals and builtins, and this thread's
   free list has a stack of the class the body needs. It does what
   le_gen_start_enter does: takes the stack as le_gen_stack_new does,
   fills its top, moves the parameters' words over from the block,
   empties the slots after them, gives each free variable its cell from
   the closure, moves a generator expression's iterator over, and goes
   to the entry on the stack. Anything else goes to 'slow', RAX, R10 and
   R11 as they came. */
static code_t *
gen_start_inline(code_t *code, code_t *slow)
{
    code_t *loop;
    TEST_R_R(REG_X64_R10, REG_X64_R10);
    FAR_COND_JUMP_TO(slow, CC_NE);
    MOV_R_I(REG_X64_RCX, (long)Py_None);
    CMP_R_R(REG_X64_RCX, REG_X64_RAX);
    FAR_COND_JUMP_TO(slow, CC_NE);
    /* a block's: its function after the words, where a real one has its
       own tagged address */
    MOV_R_O(REG_X64_RDX, REG_X64_R11, 2 * (long)sizeof(long));
    TEST_R_I(REG_X64_RDX, LE_COMPACT_TAG);
    FAR_COND_JUMP_TO(slow, CC_NE);
    /* its code's record among the code's weak references
       (psyco.h:le_code_extra_get) */
    MOV_R_O(REG_X64_RCX, REG_X64_RDX, offsetof(PyFunctionObject, func_code));
    MOV_R_O(REG_X64_RSI, REG_X64_RCX, offsetof(PyCodeObject, co_weakreflist));
    MOV_R_I(REG_X64_RCX, (long)&CodeRecord_Type);
    loop = code;
    TEST_R_R(REG_X64_RSI, REG_X64_RSI);
    FAR_COND_JUMP_TO(slow, CC_E);
    CMP_R_O(REG_X64_RCX, REG_X64_RSI, offsetof(PyObject, ob_type));
    BEGIN_SHORT_COND_JUMP(1, CC_E);
    MOV_R_O(REG_X64_RSI, REG_X64_RSI, offsetof(PyWeakReference, wr_next));
    JUMP_TO(loop);
    END_SHORT_JUMP(1);
    LEA_R_O(REG_X64_RSI, REG_X64_RSI, offsetof(code_record_t, x));
    CMP_I8_O(0, REG_X64_RSI, CODE_EXTRA_AT(body_fast));
    FAR_COND_JUMP_TO(slow, CC_E);
    MOV_R_O(REG_X64_RDI, REG_X64_RSI, CODE_EXTRA_AT(body_entry[0]));
    TEST_R_R(REG_X64_RDI, REG_X64_RDI);
    FAR_COND_JUMP_TO(slow, CC_E);
    MOV_R_I(REG_X64_RCX, (long)Py_None);
    CMP_R_R(REG_X64_RCX, REG_X64_RDI);
    FAR_COND_JUMP_TO(slow, CC_E);
    MOV_R_O(REG_X64_RDI, REG_X64_RDI, offsetof(CodeBufferObject, codestart));
    MOV_R_O(REG_X64_RCX, REG_X64_RDX,
            offsetof(PyFunctionObject, func_globals));
    CMP_R_O(REG_X64_RCX, REG_X64_RSI, CODE_EXTRA_AT(body_globals));
    FAR_COND_JUMP_TO(slow, CC_NE);
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    MOV_R_O(REG_X64_RCX, REG_X64_RDX,
            offsetof(PyFunctionObject, func_builtins));
    CMP_R_O(REG_X64_RCX, REG_X64_RSI, CODE_EXTRA_AT(body_builtins));
#else
    /* the globals unchanged since their builtins were found to be the
       entry's */
    MOV_R_O(REG_X64_RCX, REG_X64_RCX, offsetof(PyDictObject, ma_version_tag));
    CMP_R_O(REG_X64_RCX, REG_X64_RSI, CODE_EXTRA_AT(body_globals_version));
#endif
    FAR_COND_JUMP_TO(slow, CC_NE);
    /* the class: the smallest whose memory holds the header, the stack
       the body needs and what it doesn't count (le_gen_stack_new) */
    MOV_R_O(REG_X64_R8, REG_X64_RSI, CODE_EXTRA_AT(body_stack));
    ADD_R_I32(REG_X64_R8, LE_GEN_POOL_HEAD + LE_GEN_STACK_UNCOUNTED - 1);
    BSR_R_R(REG_X64_R8, REG_X64_R8);
    SUB_R_I8(REG_X64_R8, 8);
    BEGIN_SHORT_COND_JUMP(3, CC_NS);
    XOR_R_R(REG_X64_R8, REG_X64_R8);
    END_SHORT_JUMP(3);
    CMP_I8_R(LE_GEN_POOL_CLASSES, REG_X64_R8);
    FAR_COND_JUMP_TO(slow, CC_GE);
    /* a stack of the class off this thread's free list */
    MOV_R_FS(REG_X64_R9, 0);
    MOV_R_X(REG_X64_RCX, REG_X64_R9, le_gen_free_lists_at, REG_X64_R8, 8);
    TEST_R_R(REG_X64_RCX, REG_X64_RCX);
    FAR_COND_JUMP_TO(slow, CC_E);

    /* taken: nothing goes to C from here */
    MOV_R_O(REG_X64_RAX, REG_X64_RCX, offsetof(le_gen_pool_head_t, next));
    MOV_X_R(REG_X64_R9, le_gen_free_lists_at, REG_X64_R8, 8, REG_X64_RAX);
    MOV_R_I(REG_X64_RAX, (long)&le_gen_handed_out);
    MOV_R_O(REG_X64_R10, REG_X64_RAX, offsetof(le_gen_pool_head_t, next));
    MOV_O_R(REG_X64_RCX, offsetof(le_gen_pool_head_t, next), REG_X64_R10);
    MOV_O_R(REG_X64_RCX, offsetof(le_gen_pool_head_t, prev), REG_X64_RAX);
    MOV_O_R(REG_X64_R10, offsetof(le_gen_pool_head_t, prev), REG_X64_RCX);
    MOV_O_R(REG_X64_RAX, offsetof(le_gen_pool_head_t, next), REG_X64_RCX);
    /* the stack's address, R9: its memory plus its class's size, R8 */
    MOV_R_R(REG_X64_R9, REG_X64_RCX);
    MOV_R_R(REG_X64_RCX, REG_X64_R8);
    MOV_R_I(REG_X64_R8, LE_GEN_POOL_MIN);
    SHIFT_BY_RCX_ENCODING(REG_X64_R8, 0x20); /* shl r8, cl */
    ADD_R_R(REG_X64_R9, REG_X64_R8);
    MOV_R_I(REG_X64_RCX, (long)le_gen_marker);
    MOV_O_R(REG_X64_R9, GEN_TOP_AT(marker), REG_X64_RCX);
    MOV_O_R(REG_X64_R9, GEN_TOP_AT(size), REG_X64_R8);
    MOV_O_R(REG_X64_R9, GEN_TOP_AT(owner), REG_X64_R11);
    MOV_R_R(REG_X64_RCX, REG_X64_R9);
    MOV_R_O(REG_X64_R10, REG_X64_RSI, CODE_EXTRA_AT(body_depth));
    SUB_R_R(REG_X64_RCX, REG_X64_R10);
    MOV_O_R(REG_X64_R9, GEN_TOP_AT(sp), REG_X64_RCX);
    MOV_O_I32(REG_X64_R9, GEN_TOP_AT(frame), 0); /* none kept yet */
    /* slot by slot down from slot 0 (LE_GEN_LOCAL): the parameters,
       taken from the block */
    LEA_R_O(REG_X64_RAX, REG_X64_R9, -LE_GEN_FRAME_DEPTH - (long)sizeof(long));
    LEA_R_O(REG_X64_R10, REG_X64_R11, 3 * (long)sizeof(long));
    MOV_R_O(REG_X64_RCX, REG_X64_RSI, CODE_EXTRA_AT(body_nparams));
    loop = code;
    TEST_R_R(REG_X64_RCX, REG_X64_RCX);
    BEGIN_SHORT_COND_JUMP(4, CC_E);
    MOV_R_O(REG_X64_R8, REG_X64_R10, 0);
    MOV_O_R(REG_X64_RAX, 0, REG_X64_R8);
    MOV_O_I32(REG_X64_R10, 0, 0);
    ADD_R_I8(REG_X64_R10, sizeof(long));
    SUB_R_I8(REG_X64_RAX, sizeof(long));
    SUB_R_I8(REG_X64_RCX, 1);
    JUMP_TO(loop);
    END_SHORT_JUMP(4);
    /* the slots that start empty */
    MOV_R_O(REG_X64_RCX, REG_X64_RSI, CODE_EXTRA_AT(body_nempty));
    loop = code;
    TEST_R_R(REG_X64_RCX, REG_X64_RCX);
    BEGIN_SHORT_COND_JUMP(5, CC_E);
    MOV_O_I32(REG_X64_RAX, 0, 0);
    SUB_R_I8(REG_X64_RAX, sizeof(long));
    SUB_R_I8(REG_X64_RCX, 1);
    JUMP_TO(loop);
    END_SHORT_JUMP(5);
    /* the free variables' cells, from the closure */
    MOV_R_O(REG_X64_RCX, REG_X64_RSI, CODE_EXTRA_AT(body_nfrees));
    TEST_R_R(REG_X64_RCX, REG_X64_RCX);
    BEGIN_SHORT_COND_JUMP(6, CC_E);
    MOV_R_O(REG_X64_R10, REG_X64_RDX,
            offsetof(PyFunctionObject, func_closure));
    ADD_R_I8(REG_X64_R10, offsetof(PyTupleObject, ob_item));
    loop = code;
    MOV_R_O(REG_X64_R8, REG_X64_R10, 0);
    INC_A(REG_X64_R8); /* a cell is never immortal */
    MOV_O_R(REG_X64_RAX, 0, REG_X64_R8);
    ADD_R_I8(REG_X64_R10, sizeof(long));
    SUB_R_I8(REG_X64_RAX, sizeof(long));
    SUB_R_I8(REG_X64_RCX, 1);
    FAR_COND_JUMP_TO(loop, CC_NE);
    END_SHORT_JUMP(6);
    /* the iterator a generator expression took at the call, from the
       block to the word below the slots (generators.h:LE_GEN_START_DEPTH) */
    MOV_R_O(REG_X64_RCX, REG_X64_RSI, CODE_EXTRA_AT(body_iter));
    TEST_R_R(REG_X64_RCX, REG_X64_RCX);
    BEGIN_SHORT_COND_JUMP(7, CC_E);
    ADD_R_R(REG_X64_RCX, REG_X64_R11);
    MOV_R_O(REG_X64_R8, REG_X64_RCX, 0);
    MOV_O_R(REG_X64_RAX, 0, REG_X64_R8);
    MOV_O_I32(REG_X64_RCX, 0, 0);
    END_SHORT_JUMP(7);
    /* entered (LE_CODE_ENTERED) */
    OFFSET_ENCODING(false, false, 1, 0xC7, 0, 0, 0, 0, 0, REG_X64_RSI,
                    CODE_EXTRA_AT(cold));
    WRITE_32BIT(0);
    MOV_R_I(REG_X64_RCX, 1);
    MOV_BO_R(REG_X64_RSI, CODE_EXTRA_AT(entered), REG_X64_RCX);
    MOV_O_R(REG_X64_R11, offsetof(le_gen_words_t, stack), REG_X64_R9);
#if !LE_HAS_IMMORTAL_OBJECTS
    /* the None sent */
    MOV_R_I(REG_X64_RCX, (long)Py_None);
    DEC_A(REG_X64_RCX);
#endif
    code = psyco_gen_frame_in(code);
    JMP_R(REG_X64_RDI);
    return code;
}

/* The start stub, but on its common path (gen_start_inline), asks
   le_gen_start_enter for the body's entry and its new tiny stack, whose
   top it gets the words copied to and the entry's stack pointer stored
   in. It then puts the frame base in R12 as a yield's resume point does
   (psyco_gen_frame_in) and goes to the entry; an error returns at
   once in the error context. The running and finished stubs raise their
   error on the resumer's stack (le_gen_stub_raise) and return in the
   error context. */
static void
write_gen_stubs(PsycoObject *po)
{
    code_t *raise, *start_failed, *start_c;
    int k;
    BEGIN_CODE
    le_gen_marker = code;
    WRITE_1(0x0F); /* ud2: never run, only read where a return address is */
    WRITE_1(0x0B);

    raise = code;
    code = gen_stub_c(po, code, le_gen_stub_raise, 0);
    RETURN_CONTEXT_SET(LE_RETURN_ERROR);
    RET();

    start_failed = code;
    RETURN_CONTEXT_SET(LE_RETURN_ERROR);
    RET();

    while ((uintptr_t)code % 16 != 0) WRITE_1(0xCC);
    le_gen_running_stubs = code + LE_GEN_THROW_ENTRY;
    for (k = 0; k < LE_GEN_KINDS; k++) code = gen_stub_write(code, k, raise);
    /* each set of stubs fits in a block, but not all of them together */
    CODE_ROOM_IN_BLOCK();
    le_gen_finished_stubs = code + LE_GEN_THROW_ENTRY;
    for (k = 0; k < LE_GEN_KINDS; k++)
        code = gen_stub_write(code, LE_GEN_KINDS + k, raise);
    CODE_ROOM_IN_BLOCK();

    start_c = code;
    PUSH_R(REG_X64_R11);
    code = gen_stub_c(po, code, le_gen_start_enter, 1);
    POP_R(REG_X64_R11);
    TEST_R_R(REG_X64_RAX, REG_X64_RAX);
    FAR_COND_JUMP_TO(start_failed, CC_E);
    code = psyco_gen_frame_in(code);
    JMP_R(REG_X64_RAX);

    while ((uintptr_t)code % 16 != 0) WRITE_1(0xCC);
    code = gen_stub_entries(code, &le_gen_start_stub);
    code = gen_start_inline(code, start_c);
    END_CODE
}

/* From C (generators.h:le_gen_step_fn): the callee-saved registers kept,
   and the words frame walks read laid out below 'g' as the entry glue's
   (write_glue_run_code_fn), with the run and no function; then a resume as
   compiled code makes one, its return address le_glue_returns[2]. What
   the body yields or ends with comes back as an entry from C gives it:
   an object, NULL for an error, or 1 for a shape, kept in the thread's
   state. */
static void
write_gen_step_glue(PsycoObject *po)
{
    BEGIN_CODE
    le_gen_step_glue = (le_gen_step_fn)code;
    PUSH_R(REG_X64_RBX);
    PUSH_R(REG_X64_RBP);
    PUSH_R(REG_X64_R12);
    PUSH_R(REG_X64_R13);
    PUSH_R(REG_X64_R14);
    PUSH_R(REG_X64_R15);
    MOV_R_FS(REG_X64_R11, le_current_frame_at);
    PUSH_R(REG_X64_R11);
    PUSH_R(REG_X64_R9); /* the run */
    MOV_R_FS(REG_X64_R11, le_thread_entry_at);
    PUSH_R(REG_X64_R11);
    LEA_R_O(REG_X64_R11, REG_X64_RSP, 9 * sizeof(long));
    MOV_FS_R(le_thread_entry_at, REG_X64_R11);
    PUSH_I8(0);          /* no function */
    PUSH_R(REG_X64_RCX); /* LE_GLUE_CHAIN_AT */
    PUSH_R(REG_X64_RDI); /* the words, for a debugger */
    LEA_R_O(REG_X64_R11, REG_X64_RSP, 12 * sizeof(long));
    PUSH_R(REG_X64_R11);
    MOV_R_O(REG_X64_RCX, REG_X64_RDI, offsetof(le_gen_words_t, call));
    MOV_O_R(REG_X64_RDI, offsetof(le_gen_words_t, call), REG_X64_R8);
    MOV_R_R(REG_X64_R11, REG_X64_RDI);
    MOV_R_R(REG_X64_RAX, REG_X64_RSI);
    MOV_R_R(REG_X64_R10, REG_X64_RDX);
    /* another context than a value's: its entry (generators.h) */
    TEST_R_R(REG_X64_R10, REG_X64_R10);
    BEGIN_SHORT_COND_JUMP(0, CC_E);
    SUB_R_I8(REG_X64_RCX, LE_GEN_THROW_ENTRY);
    END_SHORT_JUMP(0);
    CALL_R_HERE(REG_X64_RCX);
    le_glue_returns[2] = po->call_end;
    code = glue_call_record(po, code);
    code = glue_returned(po, code);
    /* the frame base, the words, the chain frame and no function */
    ADD_R_I8(REG_X64_RSP, 4 * sizeof(long));
    POP_R(REG_X64_R10);
    MOV_FS_R(le_thread_entry_at, REG_X64_R10);
    ADD_R_I8(REG_X64_RSP, sizeof(long));
    POP_R(REG_X64_R10);
    MOV_FS_R(le_current_frame_at, REG_X64_R10);
    POP_R(REG_X64_R15);
    POP_R(REG_X64_R14);
    POP_R(REG_X64_R13);
    POP_R(REG_X64_R12);
    POP_R(REG_X64_RBP);
    POP_R(REG_X64_RBX);
    RET();
    END_CODE
}

DEFINEVAR const reg_t le_stub_saved_regs[LE_STUB_SAVED_REGS] = {
    REG_X64_RAX, REG_X64_RCX, REG_X64_RDX, REG_X64_RBX, REG_X64_RBP,
    REG_X64_RSI, REG_X64_RDI, REG_X64_R8,  REG_X64_R9,  REG_X64_R12,
    REG_X64_R13, REG_X64_R14, REG_X64_R15};
DEFINEVAR code_t *le_compile_returns[LE_COMPILE_CALLS];

/* The stubs' trampoline: the stub's record in R11, whose first word is
   the frame base offset where the code jumped to it. Compiling can run a
   collection, which walks: the call to the compiler looks like a
   compiled call, its frame base above its return address and a word
   above that for the record of its frame, which the compile puts there
   once it has the frame's state (dispatcher.c:le_stub_frame_made), in the
   thread's current_frame; every register is where that record says. */
static void
write_stub_trampoline(PsycoObject *po, bool respawn)
{
    int i;
    BEGIN_CODE
    /* a body's code jumps here on the thread's stack at the resume's
       return address (iencoding.h:LE_BODY_STACK), kept in XMM15: the
       compile runs on its tiny stack, at the stack pointer its code is
       written for, R12 less the frame base offset */
    MOVSX_QR_DO(REG_X64_R10, REG_X64_R11, 0);
    TEST_R_R(REG_X64_R10, REG_X64_R10);
    BEGIN_SHORT_COND_JUMP(0, CC_NS);
    ADD_R_I32(REG_X64_R10, LE_BODY_STUB);
    MOVQ_XMM_QR(XMM_SCRATCH, REG_X64_RSP);
    MOV_R_R(REG_X64_RSP, REG_X64_R12);
    SUB_R_R(REG_X64_RSP, REG_X64_R10);
    END_SHORT_JUMP(0);
    for (i = 0; i < LE_STUB_SAVED_REGS; i++) PUSH_R(le_stub_saved_regs[i]);
    SUB_R_I8(REG_X64_RSP, LE_STUB_XMM_AREA);
    for (i = 0; i < 7; i++) MOVSD_O_XMM(REG_X64_RSP, 8 * i, 8 + i);
    for (i = 0; i < LE_RETURN_PARTS; i++)
        MOVSD_O_XMM(REG_X64_RSP, 8 * (7 + i), i);
    /* no record yet in RCX, and the frame base in RDX: the stack pointer
       at the jump plus the offset */
    MOV_R_I(REG_X64_RCX, 0);
    MOV_R_R(REG_X64_RDX, REG_X64_R10);
    ADD_R_R(REG_X64_RDX, REG_X64_RSP);
    LEA_R_O(REG_X64_RDX, REG_X64_RDX,
            LE_STUB_SAVED_REGS * (long)sizeof(long) + LE_STUB_XMM_AREA);
    MOV_R_R(REG_X64_RDI, REG_X64_R11); /* the stub's record */
    /* the C call on the thread's stack, below the resume's return
       address for a body, whose place is in the word below the stack
       pointer to go back to, as walks read it (Python/frames.c:
       walk_out_slot) */
    MOV_R_R(REG_X64_RAX, REG_X64_RSP);
    MOV_R_R(REG_X64_R10, REG_X64_RSP);
    MOV_R_IABS(REG_X64_R11, (long)&le_gen_marker);
    MOV_R_A(REG_X64_R11, REG_X64_R11);
    CMP_R_O8(REG_X64_R11, REG_X64_RDX, 0);
    BEGIN_SHORT_COND_JUMP(5, CC_NE);
    MOVQ_QR_XMM(REG_X64_R10, XMM_SCRATCH);
    MOV_R_R(REG_X64_RSP, REG_X64_R10);
    END_SHORT_JUMP(5);
    AND_R_I8(REG_X64_RSP, -16);
    PUSH_R(REG_X64_RAX); /* the stack pointer to go back to */
    PUSH_R(REG_X64_R10);
    PUSH_R(REG_X64_RCX);
    PUSH_R(REG_X64_RDX);
    STORE_CURRENT_FRAME();
    if (respawn)
        CALL_I(psyco_respawn_enter);
    else
        CALL_I(psyco_stub_enter);
    le_compile_returns[respawn] = code;
    MOV_R_O(REG_X64_R10, REG_X64_RSP, 0); /* the frame base, as moved */
    ADD_R_I8(REG_X64_RSP, 2 * sizeof(long));
    MOV_R_O(REG_X64_RCX, REG_X64_RSP, 0); /* a body's resume's */
    code = c_stack_give(code);
#if ALL_CHECKS
    code = psyco_clobber_xmm(code); /* as the C code may */
#endif
    for (i = 0; i < 7; i++) MOVSD_XMM_O(8 + i, REG_X64_RSP, 8 * i);
    for (i = 0; i < LE_RETURN_PARTS; i++)
        MOVSD_XMM_O(i, REG_X64_RSP, 8 * (7 + i));
    ADD_R_I8(REG_X64_RSP, LE_STUB_XMM_AREA);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    /* a body's: back on the thread's stack where its resume left it, the
       frame base in R12 (the saved R12 replaced); else R10 is 0 */
    MOV_R_IABS(REG_X64_RAX, (long)&le_gen_marker);
    MOV_R_A(REG_X64_RAX, REG_X64_RAX);
    CMP_R_O8(REG_X64_RAX, REG_X64_R10, 0);
    BEGIN_SHORT_COND_JUMP(1, CC_NE);
    MOV_O_R(REG_X64_RSP, 3 * (long)sizeof(long), REG_X64_R10);
    MOV_R_R(REG_X64_R10, REG_X64_RCX);
    BEGIN_SHORT_JUMP(3);
    END_SHORT_JUMP(1);
    XOR_R_R(REG_X64_R10, REG_X64_R10);
    END_SHORT_JUMP(3);
    for (i = LE_STUB_SAVED_REGS; i--;) POP_R(le_stub_saved_regs[i]);
    TEST_R_R(REG_X64_R10, REG_X64_R10);
    BEGIN_SHORT_COND_JUMP(4, CC_E);
    MOV_R_R(REG_X64_RSP, REG_X64_R10);
    END_SHORT_JUMP(4);
    JMP_R(REG_X64_R11);
    END_CODE
}

/* Where a return site's stub goes (returns.h): le_return_site_enter
   gives the code for the context, and it goes on there with every
   register as it came, but RAX where the value was made an object.
   Compiling can run a collection, which walks: the call to the compiler
   looks like a compiled call, as the stub trampoline's does, with the
   frame base the caller pushed last and the return address of its call
   above it (LE_COMPILE_SITE). */
DEFINEVAR code_t *le_return_site_glue;

static void
write_return_site_glue(PsycoObject *po)
{
    BEGIN_CODE
    le_return_site_glue = code;
    PUSH_R(REG_X64_R10);
    PUSH_R(REG_X64_RAX);
    code = push_return_parts(code);
    MOV_R_R(REG_X64_RDI, REG_X64_R11);
    MOV_R_R(REG_X64_RSI, REG_X64_R10);
    MOV_R_R(REG_X64_RDX, REG_X64_RSP);
    MOV_R_O(REG_X64_RCX, REG_X64_RSP, (2 + LE_RETURN_PARTS) * sizeof(long));
    /* the frame base's place, in the word below the stack pointer to go
       back to, for walks out of a body (Python/frames.c:walk_out_slot) */
    LEA_R_O(REG_X64_R9, REG_X64_RSP, (2 + LE_RETURN_PARTS) * sizeof(long));
    MOV_R_O(REG_X64_R8, REG_X64_R11, offsetof(le_return_site_t, ret));
    code = push_return_doubles(code);
    code = c_stack_take_with(code, REG_X64_R9);
    code = save_tracked_xmm(code);
    PUSH_R(REG_X64_R8);
    PUSH_R(REG_X64_RCX);
    STORE_CURRENT_FRAME();
    CALL_I(le_return_site_enter);
    le_compile_returns[LE_COMPILE_SITE] = code;
    ADD_R_I8(REG_X64_RSP, 2 * sizeof(long));
    code = restore_tracked_xmm(code);
    code = c_stack_give(code);
    code = pop_return_doubles(code);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    code = pop_return_parts(code);
    POP_R(REG_X64_RAX);
    POP_R(REG_X64_R10);
    JMP_R(REG_X64_R11);
    END_CODE
}

/* Where an armed direct call or generator entry goes (codemanager.h,
   "Touch stubs"), entered as the call's callee: its return address at
   the stack pointer, with the frame base pushed above it and, for a
   generator's step, the frame above that. Every register the C call may
   change is kept, and it goes on at the code it gives with the stack as
   it came, through a ret into a word kept for it: once per call after
   each mark, so the one mispredicted ret doesn't matter. Nothing compiles
   or walks the frames meanwhile. */
DEFINEVAR code_t *le_touch_call_glue;
static const reg_t touch_saved_regs[] = {
    REG_X64_RAX, REG_X64_RCX, REG_X64_RDX, REG_X64_RSI, REG_X64_RDI,
    REG_X64_R8,  REG_X64_R9,  REG_X64_R10, REG_X64_R11};
#define TOUCH_SAVED (sizeof(touch_saved_regs) / sizeof(reg_t))

static void
write_touch_glue(PsycoObject *po, void *enter, long argument_at)
{
    int i;
    BEGIN_CODE
    LEA_R_O(REG_X64_RSP, REG_X64_RSP, -(long)sizeof(long));
    for (i = 0; i < (int)TOUCH_SAVED; i++) PUSH_R(touch_saved_regs[i]);
    MOV_R_O(REG_X64_RDI, REG_X64_RSP,
            (TOUCH_SAVED + 1) * sizeof(long) + argument_at);
    code = c_stack_take(code);
    CALL_I(enter);
    code = c_stack_give(code);
    MOV_O_R(REG_X64_RSP, TOUCH_SAVED * sizeof(long), REG_X64_RAX);
    for (i = (int)TOUCH_SAVED; i--;) POP_R(touch_saved_regs[i]);
    RET();
    END_CODE
}

DEFINEFN code_t *
le_return_site_stub(le_return_site_t *site)
{
    return site->code;
}

static code_t *
site_chain(le_return_site_t *site)
{
    return site->code + LE_SITE_STUB;
}

DEFINEFN code_t *
le_return_site_jump(le_return_site_t *site, int i)
{
    return site_chain(site) + (i + 1) * LE_SITE_ENTRY;
}

DEFINEFN void
le_return_site_write(le_return_site_t *site)
{
    code_t *code = site->code;
    le_trace_begin_simple_code(code);
    LEA_R_RIP(REG_X64_R11, (code_t *)site - (code + 7));
    JUMP_TO(le_return_site_glue);
    extra_assert(code <= site_chain(site));
    code = site_chain(site);
    JUMP_TO(site->code);
    le_trace_end_simple_code(code);
}

DEFINEFN void
le_return_site_entry(le_return_site_t *site, int i, long k, code_t *target)
{
    code_t *code = le_return_site_jump(site, i);
    /* the chain's end moves on first, then the entry is written over it */
    le_trace_begin_simple_code(code);
    JUMP_TO(site->code);
    le_trace_end_simple_code(code);
    code = le_return_site_jump(site, i) - LE_SITE_ENTRY;
    le_trace_begin_simple_code(code);
    CMP_I8_DR(k, REG_X64_R10);
    FAR_COND_JUMP_TO(target, CC_E);
    le_trace_end_simple_code(code);
    extra_assert(code == le_return_site_jump(site, i));
}

DEFINEFN void
le_return_site_inline(le_return_site_t *site, long k)
{
    /* written once the code after it is, holding the GIL: nothing runs
       the jump meanwhile */
    code_t *code = site->zero;
    le_patch_check(code, LE_SITE_ENTRY);
    le_relocs_forget(code, code + LE_SITE_ENTRY);
    le_trace_begin_simple_code(code);
    CMP_I8_DR(k, REG_X64_R10);
    FAR_COND_JUMP_TO(site->code + LE_SITE_STUB, CC_NE);
    le_trace_end_simple_code(code);
    extra_assert(code == site->zero + LE_SITE_ENTRY);
}

DEFINEFN void
le_return_site_point(le_return_site_t *site, int i, code_t *target)
{
    le_patch_rel32(le_return_site_jump(site, i), target);
}

/* Out-of-line slow paths that compiled code calls with its arguments
   already in the SysV registers and the stack at any alignment (the
   inline attribute store's miss and dealloc paths). Each is a matched
   call and ret, so the return-address predictor stays in step. RBP
   is saved here and holds the unaligned RSP; compiled code keeps its
   values in callee-saved registers, which the C callee preserves, and in
   XMM8-XMM14, which the copy that 'keep_xmm' writes saves too. The dealloc
   path first pushes an exact float or compact int on CPython's free list
   where it can, and returns. */
static void
write_aligned_call(PsycoObject *po, void *fn, bool dealloc_rax, bool keep_xmm)
{
    const le_free_list_t *floats = dealloc_rax ? le_float_free_list() : NULL;
    const le_free_list_t *ints = dealloc_rax ? le_int_free_list() : NULL;
    code_t *float_pushed = NULL, *int_pushed = NULL;
    BEGIN_CODE
    if (floats != NULL)
        code = psyco_box_push(code, floats, REG_X64_RAX, false, &float_pushed);
    if (ints != NULL)
        code = psyco_box_push(code, ints, REG_X64_RAX, false, &int_pushed);
    PUSH_R(REG_X64_RBP);
    MOV_R_R(REG_X64_RBP, REG_X64_RSP);
    AND_R_I8(REG_X64_RSP, -16);
    if (keep_xmm)
        code = save_tracked_xmm(code);
    if (dealloc_rax) { /* deallocates the object in RAX, as DEC_OB_REFCNT */
        MOV_R_R(REG_X64_RDI, REG_X64_RAX);
#if defined(Py_TRACE_REFS)
        CALL_I(_Py_Dealloc);
#elif LE_HAS_DEALLOC_DEFERS_TO_TRASHCAN
        void *tracer = le_ref_tracer_word();
        if (tracer == NULL)
            CALL_I(_Py_Dealloc);
        else
            code = dealloc_testing_margin(code, po, NULL, tracer);
#elif LE_HAS_DEALLOC_HOOKS
        /* _Py_Dealloc while a ref tracer is set */
        void *tracer = le_ref_tracer_word();
        if (tracer == NULL)
            CALL_I(_Py_Dealloc);
        else {
            MOV_R_I(REG_X64_RAX, (long)tracer);
            CMP_I8_A(0, REG_X64_RAX);
            MOV_R_I(REG_X64_RAX, (long)_Py_Dealloc); /* keeps the flags */
            BEGIN_SHORT_COND_JUMP(0, CC_NE);
            MOV_R_O8(REG_X64_RAX, REG_X64_RDI, LE_OFS_PyObject__ob_type);
            MOV_R_O8(REG_X64_RAX, REG_X64_RAX,
                     LE_OFS_PyTypeObject__tp_dealloc);
            END_SHORT_JUMP(0);
            CALL_R(REG_X64_RAX);
        }
#else
        MOV_R_O8(REG_X64_RAX, REG_X64_RDI, LE_OFS_PyObject__ob_type);
        MOV_R_O8(REG_X64_RAX, REG_X64_RAX, LE_OFS_PyTypeObject__tp_dealloc);
        CALL_R(REG_X64_RAX);
#endif
    }
    else {
        CALL_I(fn);
    }
    if (keep_xmm)
        code = restore_tracked_xmm(code);
    MOV_R_R(REG_X64_RSP, REG_X64_RBP);
    POP_R(REG_X64_RBP);
    RET();
    if (float_pushed != NULL || int_pushed != NULL) {
        if (float_pushed != NULL)
            psyco_near_land(code, float_pushed);
        if (int_pushed != NULL)
            psyco_near_land(code, int_pushed);
        RET();
    }
    END_CODE
}

/* the glue, and just before it the word psyco_glue_keeping_xmm reads:
   the address of its copy that keeps XMM8-XMM14 */
static code_t *
new_aligned_call(void *fn, bool dealloc_rax)
{
    PsycoObject *po = PsycoObject_New(0);
    code_t *keeping = po->code = psyco_code_open(&po->codelimit);
    code_t *start;
    write_aligned_call(po, fn, dealloc_rax, true);
    while ((long)po->code % sizeof(code_t *) != 0) *po->code++ = 0xCC;
    *(code_t **)po->code = keeping;
    start = po->code += sizeof(code_t *);
    write_aligned_call(po, fn, dealloc_rax, false);
    CLOSE_CODE("glue", keeping, po->code);
    PsycoObject_Delete(po);
    return start;
}

DEFINEFN code_t *
psyco_glue_keeping_xmm(code_t *glue)
{
    return ((code_t **)glue)[-1];
}

DEFINEVAR code_t *psyco_dealloc_rax_glue;

DEFINEFN code_t *
psyco_aligned_call_glue(void *fn)
{
    return new_aligned_call(fn, false);
}

/* Where a frame handed to ceval returns from the call it waits in
   (Python/frames.c:le_hand_off_thread): entered by the callee's return in
   any context, in R10. Calls le_handoff_returned on an aligned stack,
   which gives where to go on, with the registers and stack pointer it
   leaves in the words the stub pushed and the context in R10: in the
   frame, compiled, or where the frame returns, ceval having run it. */
DEFINEVAR code_t *le_handoff_stub;

static void
write_handoff_stub(PsycoObject *po)
{
    BEGIN_CODE
    code = glue_call_record(po, code);
    MOV_R_R(REG_X64_R11, REG_X64_R10);
    PUSH_R(REG_X64_R11);
    PUSH_R(REG_X64_RAX);
    code = push_return_parts(code);
    LEA_R_O(REG_X64_RDI, REG_X64_RSP, (LE_RETURN_PARTS + 2) * 8);
    MOV_R_R(REG_X64_RSI, REG_X64_RSP);
    MOV_R_R(REG_X64_RDX, REG_X64_R11);
    code = push_return_doubles(code);
    code = c_stack_take(code);
    CALL_I(le_handoff_returned);
    code = c_stack_give(code);
    code = pop_return_doubles(code);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    MOV_R_R(REG_X64_R10, REG_X64_RDX);
    code = pop_return_parts(code);
    POP_R(REG_X64_RAX);
    POP_R(REG_X64_RSP);
    JMP_R(REG_X64_R11);
    END_CODE
}

/* Where a holder switch put a call's return address (Python/frames.c,
   "The holder switch"): as le_handoff_stub, calling le_switch_returned,
   which gives the code to go on in, compiled for the switch, with the
   registers and stack pointer as the call returned. */
DEFINEVAR code_t *le_switch_stub;

static void
write_switch_stub(PsycoObject *po)
{
    BEGIN_CODE
    code = glue_call_record(po, code);
    MOV_R_R(REG_X64_R11, REG_X64_R10);
    PUSH_R(REG_X64_R11);
    PUSH_R(REG_X64_RAX);
    code = push_return_parts(code);
    LEA_R_O(REG_X64_RDI, REG_X64_RSP, (LE_RETURN_PARTS + 2) * 8);
    MOV_R_R(REG_X64_RSI, REG_X64_RSP);
    MOV_R_R(REG_X64_RDX, REG_X64_R11);
    code = push_return_doubles(code);
    code = c_stack_take(code);
    CALL_I(le_switch_returned);
    code = c_stack_give(code);
    code = pop_return_doubles(code);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    MOV_R_R(REG_X64_R10, REG_X64_RDX);
    code = pop_return_parts(code);
    POP_R(REG_X64_RAX);
    POP_R(REG_X64_RSP);
    JMP_R(REG_X64_R11);
    END_CODE
}

DEFINEFN code_t *
psyco_write_stub(code_t *code, void *record)
{
    MOV_R_IABS(REG_X64_R11, (long)record);
    JUMP_TO(psyco_stub_trampoline);
    return code;
}

DEFINEFN code_t *
psyco_write_far_jump(code_t *code, code_t *target)
{
    code[0] = 0xFF; /* jmp qword ptr [rip] */
    code[1] = 0x25;
    *(dword_t *)(code + 2) = 0;
    *(code_t **)(code + 6) = target;
    le_trace_begin_simple_code(code);
    le_trace_jump(code, target);
    le_trace_end_simple_code(code + SIZE_OF_FAR_JUMP_ANYWHERE);
    return code + SIZE_OF_FAR_JUMP_ANYWHERE;
}

#if LE_ENTERS_FUNCTIONS_FRAMELESS
/* Where a patched _PyFunction_Vectorcall jumps (x64/ipatch.c): on to
   'frameless', with the caller's registers, for a function whose code
   object has a record with a frameless entry (le_code_extra_t), else on to
   the original, whose address goes in '*original' once it is known. The
   record is found only as the code object's first weak reference, where
   it is unless something else made one after it; a call missed so is the
   original's. It changes only rax, r11 and the flags, which the original
   changes too, as every call of the eval function it makes through a
   pointer can. */
DEFINEFN void *
le_function_gate_new(void *frameless, void ***original)
{
    code_t *limit, *start = psyco_code_open(&limit), *code = start, *gate;
    code = psyco_write_far_jump(code, NULL);
    *original = (void **)(code - sizeof(void *));
    gate = code;
    MOV_R_O(REG_X64_RAX, REG_X64_RDI, LE_OFS_PyFunctionObject__func_code);
    MOV_R_O(REG_X64_RAX, REG_X64_RAX, offsetof(PyCodeObject, co_weakreflist));
    TEST_R_R(REG_X64_RAX, REG_X64_RAX);
    FAR_COND_JUMP_TO(start, CC_E);
    MOV_R_UI(REG_X64_R11, (long)&CodeRecord_Type);
    CMP_R_O8(REG_X64_R11, REG_X64_RAX, offsetof(PyObject, ob_type));
    FAR_COND_JUMP_TO(start, CC_NE);
    CMP_I8_BO(0, REG_X64_RAX, offsetof(code_record_t, x.frameless));
    FAR_COND_JUMP_TO(start, CC_E);
    JUMP_TO(frameless);
    CLOSE_CODE("glue", start, code);
    return gate;
}
#endif

DEFINEFN code_t *
psyco_write_respawn_stub(code_t *code)
{
    LEA_R_RIP(REG_X64_R11, SIZE_OF_FAR_JUMP); /* the record, after the jump */
    JUMP_TO(psyco_respawn_trampoline);
    return code;
}

DEFINEVAR code_t *le_gen_handoff_stub;
DEFINEVAR code_t *le_gen_handoff_ret;

/* A generator handed to ceval is resumed here, its call address, as a
   resume calls it (call first, generators.h): on the resumer's stack, its
   return address at the stack pointer and its frame base above, the value
   sent in RAX, the context in R10 (returns.h: LE_RETURN_ERROR when thrown
   in) and its words in R11. The body's stack is left as it is.
   frames.c:le_gen_handoff_resumed runs ceval and says where to go on:
   back to the resumer as a yield returns (le_gen_handoff_ret), or into
   the compiled body's yield, as the resume would have, with the stack
   pointer as the call left it. */
static void
write_gen_handoff_stub(PsycoObject *po)
{
    BEGIN_CODE
    code = gen_stub_entries(code, &le_gen_handoff_stub);
    MOV_R_R(REG_X64_RDI, REG_X64_RSP);
    MOV_R_R(REG_X64_RSI, REG_X64_RAX);
    MOV_R_R(REG_X64_RDX, REG_X64_R10);
    MOV_R_R(REG_X64_RCX, REG_X64_R11);
    code = c_stack_take(code);
    SUB_R_I8(REG_X64_RSP, 16); /* out[2] */
    MOV_R_R(REG_X64_R8, REG_X64_RSP);
    CALL_I(le_gen_handoff_resumed);
    MOV_R_R(REG_X64_R8, REG_X64_RAX);
    MOV_R_R(REG_X64_R9, REG_X64_RDX);
    MOV_R_O8(REG_X64_RAX, REG_X64_RSP, 0);
    MOV_R_O8(REG_X64_R11, REG_X64_RSP, 8);
    ADD_R_I8(REG_X64_RSP, 16);
    code = c_stack_give(code);
    MOV_R_R(REG_X64_R10, REG_X64_R9);
    TEST_R_R(REG_X64_R8, REG_X64_R8);
    BEGIN_SHORT_COND_JUMP(0, CC_E);
    JMP_R(REG_X64_R8);
    END_SHORT_JUMP(0);
    le_gen_handoff_ret = code;
    RET();
    END_CODE
}

INITIALIZATIONFN
void
psyco_processor_init(void)
{
    PsycoObject *po = PsycoObject_New(0);
    code_t *start = po->code = psyco_code_open(&po->codelimit);
    write_return_site_glue(po);
    glue_run_code_aligned = (glue_run_code_fn)po->code;
    write_glue_run_code_fn(po, true);
    glue_run_code_unaligned = (glue_run_code_fn)po->code;
    write_glue_run_code_fn(po, false);
    psyco_int_mul_ovf = (psyco_int_mul_ovf_fn)po->code;
    write_psyco_int_mul_ovf(po);
    psyco_stub_trampoline = po->code;
    write_stub_trampoline(po, false);
    psyco_respawn_trampoline = po->code;
    write_stub_trampoline(po, true);
    le_handoff_stub = po->code;
    write_handoff_stub(po);
    le_switch_stub = po->code;
    write_switch_stub(po);
    write_gen_handoff_stub(po);
    write_gen_stubs(po);
    write_gen_step_glue(po);
    le_touch_call_glue = po->code;
    write_touch_glue(po, le_touch_call_enter, 0);
    CLOSE_CODE("glue", start, po->code);
    PsycoObject_Delete(po);
    psyco_dealloc_rax_glue = new_aligned_call(NULL, true);
}
