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
   (Python/threadstate.h: returned) */
static code_t *
parts_kept(code_t *code)
{
    int j;
    for (j = 0; j < LE_RETURN_PARTS; j++)
        MOV_FS_R(le_returned_at + (2 + j) * (long)sizeof(long),
                 le_return_regs[j]);
    return code;
}

/* After glue's call to compiled code, which C called: C gets a real
   object (psyco_processor_run), and a shape returned says so with 1 in
   RAX, its context and parts kept in the thread's state, as does a shape
   in context 0, which puts 1 in RAX; an error gives NULL. Changes R10. */
static code_t *
glue_returned(PsycoObject *po, code_t *code)
{
    TEST_R_R(REG_X64_R10, REG_X64_R10);
    BEGIN_SHORT_COND_JUMP(0, CC_E);
    CMP_I8_DR(LE_RETURN_ERROR, REG_X64_R10);
    BEGIN_SHORT_COND_JUMP(1, CC_NE);
    XOR_R_R(REG_X64_RAX, REG_X64_RAX);
    BEGIN_SHORT_JUMP(2);
    END_SHORT_JUMP(1);
    MOV_FS_R(le_returned_at, REG_X64_R10);
    MOV_FS_R(le_returned_at + (long)sizeof(long), REG_X64_RAX);
    MOV_R_IABS(REG_X64_RAX, 1);
    BEGIN_SHORT_JUMP(3);
    END_SHORT_JUMP(0);
    CMP_I8_R(1, REG_X64_RAX);
    BEGIN_SHORT_COND_JUMP(4, CC_NE);
    MOV_FS_I32(le_returned_at, 0);
    END_SHORT_JUMP(3);
    code = parts_kept(code);
    END_SHORT_JUMP(2);
    END_SHORT_JUMP(4);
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
#if ALL_CHECKS
    le_compile_thread_check("run compiled code");
#endif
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
    t = le_code_extra_get(co)->returns;
    k = kept[0];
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
#define XMM_SAVE_AREA 64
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

/* The stack a slow path's C call runs on, aligned, from compiled code at
   any alignment: the thread's own where that code runs on a segment
   (iencoding.h:LE_SWITCHES_C), else this one. Changes RAX and R10. */
static code_t *
c_stack_take(code_t *code)
{
    MOV_R_R(REG_X64_RAX, REG_X64_RSP);
    MOV_R_FS(REG_X64_R10, le_seg_c_sp_at);
    TEST_R_R(REG_X64_R10, REG_X64_R10);
    BEGIN_SHORT_COND_JUMP(0, CC_E);
    MOV_R_R(REG_X64_RSP, REG_X64_R10);
    END_SHORT_JUMP(0);
    AND_R_I8(REG_X64_RSP, -16);
    PUSH_R(REG_X64_RAX); /* the stack pointer to go back to */
    PUSH_R(REG_X64_R10);
    MOV_FS_I32(le_seg_c_sp_at, 0);
    return code;
}

/* back from c_stack_take's stack, after the call; changes R10 */
static code_t *
c_stack_give(code_t *code)
{
    POP_R(REG_X64_R10);
    MOV_FS_R(le_seg_c_sp_at, REG_X64_R10);
    POP_R(REG_X64_RSP);
    return code;
}

DEFINEVAR code_t *le_gen_seg_start_code, *le_gen_seg_exit_code;
DEFINEVAR code_t *le_gen_seg_start, *le_gen_seg_running, *le_gen_seg_finished;
DEFINEVAR PyObject *(*le_gen_seg_spill_c)(le_gen_seg_t *seg,
                                          le_frame_t *chain);
DEFINEVAR PyObject *(*le_gen_seg_throw_c)(le_gen_seg_t *seg,
                                          le_frame_t *chain);
#define SEG(field) ((long)offsetof(le_gen_seg_t, field))

/* the address of slot k of the record after the return address in R10,
   in R11 */
static code_t *
slot_of_return(PsycoObject *po, code_t *code, int k)
{
    MOVSX_QR_DO(REG_X64_R11, REG_X64_R10, 3);
    ADD_R_R(REG_X64_R11, REG_X64_R10);
    MOV_R_O(REG_X64_R11, REG_X64_R11,
            CALL_RECORD_NOP_SIZE - (long)sizeof(le_return_slots_t) +
                (k - 1) * (long)sizeof(code_t *));
    return code;
}

/* The switch to the segment in R11, the value sent in RAX, from a glue
   entered as the stepping code's call (RSP at its return address), as
   x64/iencoding.c:
   psyco_gen_seg_resume makes it where it is compiled: the body resumed in
   context 'k' (segments.h), at its call address, or through slot k of the
   record after it, with its stack pointer. Changes R10, R11 and RCX. */
static code_t *
seg_switch_in(PsycoObject *po, code_t *code, int k)
{
    MOV_O_R(REG_X64_R11, SEG(consumer_sp), REG_X64_RSP);
    MOV_R_R(REG_X64_R10, REG_X64_RSP);
    AND_R_I8(REG_X64_R10, -16);
    MOV_FS_R(le_seg_c_sp_at, REG_X64_R10);
    MOV_R_O(REG_X64_R10, REG_X64_R11, SEG(call));
    MOV_R_I(REG_X64_RCX, (long)le_gen_seg_running);
    MOV_O_R(REG_X64_R11, SEG(call), REG_X64_RCX);
    MOV_R_O(REG_X64_RSP, REG_X64_R11, SEG(sp));
    if (k > 0) {
        /* as a return through a slot: the call address stays in R10 */
        code = slot_of_return(po, code, k);
        JMP_R(REG_X64_R11);
    }
    else
        JMP_R(REG_X64_R10);
    return code;
}

/* the segment the stack pointer is on, in R10 (segments.h:
   LE_GEN_SEG_STAGGER). Changes R11. */
static code_t *
seg_here(PsycoObject *po, code_t *code)
{
    int size_bits = __builtin_ctzl(LE_GEN_SEG_SIZE);
    MOV_R_R(REG_X64_R10, REG_X64_RSP);
    SHIFT_RIGHT_BY(REG_X64_R10, size_bits);
    MOV_R_R(REG_X64_R11, REG_X64_R10);
    AND_R_I8(REG_X64_R11, LE_GEN_SEG_STAGGERS - 1);
    SHIFT_LEFT_BY(REG_X64_R10, size_bits);
    SHIFT_LEFT_BY(REG_X64_R11, 6);
    SUB_R_R(REG_X64_R10, REG_X64_R11);
    ADD_R_I32(REG_X64_R10, LE_GEN_SEG_SIZE - (long)LE_GEN_SEG_HEAD);
    return code;
}

/* back from the segment in R10 to the stepping code on the thread's
   stack, returning from its call (RSP at its return address) in the
   context in 'context' (returns.h), as x64/ipyencoding.c:function_return
   does: RAX kept. The stepping code removes its arguments. */
static code_t *
seg_switch_out(PsycoObject *po, code_t *code, reg_t context)
{
    MOV_FS_I32(le_seg_c_sp_at, 0);
    MOV_R_O(REG_X64_RSP, REG_X64_R10, SEG(consumer_sp));
    MOV_R_R(REG_X64_R10, context);
    RET();
    return code;
}

/* the body on the segment in R10 has ended: its record no longer names
   it, and it is free, at the finished stub. Changes R11. */
static code_t *
seg_free(PsycoObject *po, code_t *code)
{
    MOV_R_O(REG_X64_R11, REG_X64_R10, SEG(owner));
    MOV_O_I32(REG_X64_R11, 0, 0);
    MOV_R_I(REG_X64_R11, (long)le_gen_seg_finished);
    MOV_O_R(REG_X64_R10, SEG(call), REG_X64_R11);
    MOV_R_FS(REG_X64_R11, le_gen_seg_free_at);
    MOV_O_R(REG_X64_R10, SEG(next_free), REG_X64_R11);
    MOV_FS_R(le_gen_seg_free_at, REG_X64_R10);
    return code;
}

/* From C: the callee-saved registers kept, and the thread's current_frame
   and entry (Python/threadstate.h), laid out below 'g', its return
   address's place, as the entry glue's (write_glue_run_code_fn) with no
   run, and the call as the stepping code's, with 'g' as its frame base:
   the body on the segment in RDI resumed at 'in'. What it yields or ends
   with comes back as an entry from C gives it: an object, NULL for an
   error, or 1 for a shape, kept in the thread's state. */
DEFINEVAR code_t *le_glue_returns[4];
static code_t *thrown_in;

static code_t *
write_resume_from_c(PsycoObject *po, code_t *code, code_t *in)
{
    PUSH_R(REG_X64_RBX);
    PUSH_R(REG_X64_RBP);
    PUSH_R(REG_X64_R12);
    PUSH_R(REG_X64_R13);
    PUSH_R(REG_X64_R14);
    PUSH_R(REG_X64_R15);
    MOV_R_FS(REG_X64_R11, le_current_frame_at);
    PUSH_R(REG_X64_R11);
    PUSH_I8(0); /* no run */
    MOV_R_FS(REG_X64_R11, le_thread_entry_at);
    PUSH_R(REG_X64_R11);
    LEA_R_O(REG_X64_R11, REG_X64_RSP, 9 * sizeof(long));
    MOV_FS_R(le_thread_entry_at, REG_X64_R11);
    PUSH_I8(0);          /* no function */
    PUSH_R(REG_X64_RSI); /* LE_GLUE_CHAIN_AT, as no value is sent */
    PUSH_R(REG_X64_RDI);
    LEA_R_O(REG_X64_R11, REG_X64_RSP, 12 * sizeof(long));
    PUSH_R(REG_X64_R11);
    CALL_I_HERE(in);
    le_glue_returns[in == thrown_in ? 3 : 2] = po->call_end;
    code = glue_call_record(po, code);
    code = glue_returned(po, code);
    /* the two arguments and the frame base, left by the callee, and no
       function */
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
    return code;
}

static void
write_gen_seg_glue(PsycoObject *po)
{
    code_t *spill, *thrown;
    BEGIN_CODE
    /* never called (segments.h) */
    le_gen_seg_finished = code;
    WRITE_1(0x0F); /* ud2 */
    WRITE_1(0x0B);
    le_gen_seg_running = code;
    WRITE_1(0x0F); /* ud2 */
    WRITE_1(0x0B);

    /* on to the body's entry, in the top word */
    le_gen_seg_start = code;
    MOV_R_O(REG_X64_RSP, REG_X64_R11, SEG(sp));
    MOV_R_O(REG_X64_R10, REG_X64_RSP, 6 * sizeof(long));
    JMP_R(REG_X64_R10);

    /* from C, to store its words (segments.c:le_gen_seg_spill), or to
       raise the exception set (le_gen_seg_throw) */
    spill = code;
    MOV_R_O(REG_X64_R11, REG_X64_RSP, 2 * sizeof(long));
    code = seg_switch_in(po, code, LE_GEN_SEG_SPILL);
    thrown = thrown_in = code;
    MOV_R_O(REG_X64_R11, REG_X64_RSP, 2 * sizeof(long));
    code = seg_switch_in(po, code, LE_RETURN_ERROR);

    le_gen_seg_start_code = code;
    MOV_R_O(REG_X64_RDI, REG_X64_RSP, 2 * sizeof(long));
    MOV_R_O(REG_X64_RSI, REG_X64_RSP, 3 * sizeof(long));
    code = c_stack_take(code);
    CALL_I(le_gen_seg_begin);
    code = c_stack_give(code);
    TEST_R_R(REG_X64_RAX, REG_X64_RAX);
    BEGIN_SHORT_COND_JUMP(0, CC_NE);
    JMP_R(REG_X64_RDX); /* the start's own entry, as if called */
    END_SHORT_JUMP(0);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    MOV_R_O(REG_X64_RAX, REG_X64_RSP, 3 * sizeof(long));
    code = seg_switch_in(po, code, 0);
    END_CODE
    BEGIN_CODE
    /* the body's return address: an end returns an object here, or an
       error, in its context, kept in RCX, as no parts come with them */
    le_gen_seg_exit_code = code;
    code = glue_call_record(po, code);
    MOV_R_R(REG_X64_RCX, REG_X64_R10);
    code = seg_here(po, code);
    code = seg_free(po, code);
    code = seg_switch_out(po, code, REG_X64_RCX);
    END_CODE
    BEGIN_CODE
    le_gen_seg_spill_c = (PyObject * (*)(le_gen_seg_t *, le_frame_t *)) code;
    code = write_resume_from_c(po, code, spill);
    END_CODE
    BEGIN_CODE
    le_gen_seg_throw_c = (PyObject * (*)(le_gen_seg_t *, le_frame_t *)) code;
    code = write_resume_from_c(po, code, thrown);
    END_CODE
}
#undef SEG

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
    /* the word below the stack pointer is left as it is: it is the
       frame_obj word's slot of a frame that hasn't reserved it yet
       (codegen.h:psyco_emit_header), which the compile's C entry stores
       in where it is unset (dispatcher.c:stub_word_enter) */
    LEA_R_O(REG_X64_RSP, REG_X64_RSP, -(long)sizeof(long));
    for (i = 0; i < LE_STUB_SAVED_REGS; i++) PUSH_R(le_stub_saved_regs[i]);
    SUB_R_I8(REG_X64_RSP, LE_STUB_XMM_AREA);
    for (i = 0; i < 7; i++) MOVSD_O_XMM(REG_X64_RSP, 8 * i, 8 + i);
    /* no record yet in RCX, and the frame base in RDX: the stack pointer
       at the jump plus the offset */
    MOV_R_I(REG_X64_RCX, 0);
    MOVSX_QR_DO(REG_X64_RDX, REG_X64_R11, 0);
    ADD_R_R(REG_X64_RDX, REG_X64_RSP);
    LEA_R_O(REG_X64_RDX, REG_X64_RDX,
            (LE_STUB_SAVED_REGS + 1) * (long)sizeof(long) + LE_STUB_XMM_AREA);
    MOV_R_R(REG_X64_RDI, REG_X64_R11); /* the stub's record */
    code = c_stack_take(code);
    PUSH_R(REG_X64_RCX);
    PUSH_R(REG_X64_RDX);
    STORE_CURRENT_FRAME();
    if (respawn)
        CALL_I(psyco_respawn_enter);
    else
        CALL_I(psyco_stub_enter);
    le_compile_returns[respawn] = code;
    ADD_R_I8(REG_X64_RSP, 2 * sizeof(long));
    code = c_stack_give(code);
#if ALL_CHECKS
    code = psyco_clobber_xmm(code); /* as the C code may */
#endif
    for (i = 0; i < 7; i++) MOVSD_XMM_O(8 + i, REG_X64_RSP, 8 * i);
    ADD_R_I8(REG_X64_RSP, LE_STUB_XMM_AREA);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    for (i = LE_STUB_SAVED_REGS; i--;) POP_R(le_stub_saved_regs[i]);
    LEA_R_O(REG_X64_RSP, REG_X64_RSP, sizeof(long));
    JMP_R(REG_X64_R11);
    END_CODE
}

/* Where each return slot starts (returns.h): entered by a callee's ret,
   the return address it replaced in R10, the value in RAX and the part
   registers; le_return_slot_enter compiles the code for the context and
   puts it in the slot, and it goes on there with every register as it
   came. Compiling can run a collection, which walks: the call to the
   compiler looks like a compiled call, as the stub trampoline's does,
   with the frame base where the slots' landing_base says and the return
   address above it (LE_COMPILE_SLOT). */
DEFINEVAR code_t *le_return_slot_stubs[LE_RETURN_SLOTS];

static void
write_return_slot_stubs(PsycoObject *po)
{
    code_t *common;
    int k;
    long landed = (2 + LE_RETURN_PARTS) * (long)sizeof(long);
    BEGIN_CODE
    common = code;
    PUSH_R(REG_X64_R10);
    PUSH_R(REG_X64_RAX);
    code = push_return_parts(code);
    MOV_R_R(REG_X64_RDI, REG_X64_R10);
    MOV_R_R(REG_X64_RSI, REG_X64_R11);
    /* the frame base in RDX, from the stack pointer where the callee
       returned in R8 */
    MOVSX_QR_DO(REG_X64_RCX, REG_X64_R10, 3);
    ADD_R_R(REG_X64_RCX, REG_X64_R10);
    MOV_R_O(REG_X64_RDX, REG_X64_RCX,
            CALL_RECORD_NOP_SIZE - (long)sizeof(le_return_slots_t) +
                (long)offsetof(le_return_slots_t, landing_base));
    LEA_R_O(REG_X64_R8, REG_X64_RSP, landed);
    TEST_R_R(REG_X64_RDX, REG_X64_RDX);
    BEGIN_SHORT_COND_JUMP(0, CC_NS);
    SUB_R_R(REG_X64_R8, REG_X64_RDX);
    MOV_R_A(REG_X64_R8, REG_X64_R8);
    XOR_R_R(REG_X64_RDX, REG_X64_RDX);
    END_SHORT_JUMP(0);
    ADD_R_R(REG_X64_RDX, REG_X64_R8);
    code = c_stack_take(code);
    code = save_tracked_xmm(code);
    PUSH_R(REG_X64_RDI);
    PUSH_R(REG_X64_RDX);
    STORE_CURRENT_FRAME();
    CALL_I(le_return_slot_enter);
    le_compile_returns[LE_COMPILE_SLOT] = code;
    ADD_R_I8(REG_X64_RSP, 2 * sizeof(long));
    code = restore_tracked_xmm(code);
    code = c_stack_give(code);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    code = pop_return_parts(code);
    POP_R(REG_X64_RAX);
    POP_R(REG_X64_R10);
    JMP_R(REG_X64_R11);
    for (k = 1; k <= LE_RETURN_SLOTS; k++) {
        le_return_slot_stubs[k - 1] = code;
        MOV_R_IABS(REG_X64_R11, k);
        JUMP_TO(common);
    }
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
    MOV_R_O(REG_X64_R8, REG_X64_R11, offsetof(le_return_site_t, ret));
    code = c_stack_take(code);
    code = save_tracked_xmm(code);
    PUSH_R(REG_X64_R8);
    PUSH_R(REG_X64_RCX);
    STORE_CURRENT_FRAME();
    CALL_I(le_return_site_enter);
    le_compile_returns[LE_COMPILE_SITE] = code;
    ADD_R_I8(REG_X64_RSP, 2 * sizeof(long));
    code = restore_tracked_xmm(code);
    code = c_stack_give(code);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    code = pop_return_parts(code);
    POP_R(REG_X64_RAX);
    POP_R(REG_X64_R10);
    JMP_R(REG_X64_R11);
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
le_return_site_point(le_return_site_t *site, int i, code_t *target)
{
    le_patch_rel32(le_return_site_jump(site, i), target);
}

/* Makes the real object of a shape (in R11) whose parts are in their
   registers, and returns it in RAX, or NULL with an exception set. Called
   with the stack at any alignment, the frame base pushed below the
   return address of the call that returned; keeps the callee-saved
   registers, as C does. */
static code_t *le_return_box_glue;

static void
write_return_box_glue(PsycoObject *po)
{
    int i;
    BEGIN_CODE
    PUSH_R(REG_X64_RBP);
    MOV_R_R(REG_X64_RBP, REG_X64_RSP);
    /* the parts' array, part 0 lowest */
    for (i = LE_RETURN_PARTS; i--;) PUSH_R(le_return_regs[i]);
    MOV_R_R(REG_X64_RSI, REG_X64_RSP);
    MOV_R_R(REG_X64_RDI, REG_X64_R11);
    /* making it can run Python: on the thread's stack, the frame base and
       the return address its caller pushed above the call
       (LE_COMPILE_BOX) */
    code = c_stack_take(code);
    PUSH_O(REG_X64_RBP, 3 * sizeof(long));
    PUSH_O(REG_X64_RBP, 2 * sizeof(long));
    STORE_CURRENT_FRAME();
    CALL_I(le_return_box);
    le_compile_returns[LE_COMPILE_BOX] = code;
    ADD_R_I8(REG_X64_RSP, 2 * sizeof(long));
    code = c_stack_give(code);
    MOV_R_R(REG_X64_RSP, REG_X64_RBP);
    POP_R(REG_X64_RBP);
    RET();
    END_CODE
}

DEFINEFN code_t *
le_return_conversion_new(le_return_shape_t *shape, code_t *merged,
                         code_t **error_slot, long landing_base)
{
    PsycoObject *po = PsycoObject_New(0);
    code_t *start = po->code = psyco_code_open(&po->codelimit), *end;
    BEGIN_CODE
    /* the return address, which the error slot's stub reads in R10, and
       again for the glue, with the frame base below it */
    PUSH_R(REG_X64_R10);
    PUSH_R(REG_X64_R10);
    if (landing_base >= 0)
        LEA_R_O(REG_X64_R10, REG_X64_RSP, landing_base + 2 * sizeof(long));
    else
        MOV_R_O(REG_X64_R10, REG_X64_RSP, -landing_base + 2 * sizeof(long));
    PUSH_R(REG_X64_R10);
    MOV_R_IABS(REG_X64_R11, (long)shape);
    CALL_I_HERE(le_return_box_glue);
    LEA_R_O(REG_X64_RSP, REG_X64_RSP, 2 * sizeof(long));
    POP_R(REG_X64_R10);
    TEST_R_R(REG_X64_RAX, REG_X64_RAX);
    BEGIN_SHORT_COND_JUMP(0, CC_E);
    code = psyco_write_far_jump(code, merged);
    END_SHORT_JUMP(0);
    MOV_R_IABS(REG_X64_R11, (long)error_slot);
    MOV_R_A(REG_X64_R11, REG_X64_R11);
    JMP_R(REG_X64_R11);
    END_CODE
    end = po->code;
    CLOSE_CODE("return conversion", start, end);
    PsycoObject_Delete(po);
    return start;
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
    code = c_stack_take(code);
    CALL_I(le_handoff_returned);
    code = c_stack_give(code);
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

INITIALIZATIONFN
void
psyco_processor_init(void)
{
    PsycoObject *po = PsycoObject_New(0);
    code_t *start = po->code = psyco_code_open(&po->codelimit);
    le_return_box_glue = po->code; /* before the glue that calls it */
    write_return_box_glue(po);
    write_return_slot_stubs(po);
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
    write_gen_seg_glue(po);
    CLOSE_CODE("glue", start, po->code);
    PsycoObject_Delete(po);
    psyco_dealloc_rax_glue = new_aligned_call(NULL, true);
}
