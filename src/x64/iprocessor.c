/*
 * Entry from C into compiled code. Glue generated at start-up converts the C
 * ABI to the Psyco convention: it saves the callee-saved registers, aligns the
 * stack, pushes the arguments and records RSP in the finfo. This file also
 * generates psyco_int_mul_ovf (used for compile-time overflow checks) and
 * walks machine-stack frames for frames.c.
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

typedef PyObject *(*glue_run_code_fn)(code_t *code_target, long *stack_end,
                                      long *initial_stack,
                                      struct frame_runtime_s *fr);

static glue_run_code_fn glue_run_code_aligned;

static glue_run_code_fn glue_run_code_unaligned;

DEFINEVAR long psyco_run_end_word = -1;

/* The layout below 'g', the frame base the glue pushes for the code it
   calls, is fixed, for frame walks (frames.c, LE_GLUE_*): the saved R15,
   R14, R13, R12, RBX and RBP, the thread's current_frame as it was
   (Python/threadstate.h), the run's FrameRuntime, the thread's entry as
   it was, then the run's root slot, whose address the glue writes into
   the run's 'root'. The thread's entry is 'g' while the code runs; both
   words are put back as the code returns. At 'g' is a copy of the return
   address, then LE_GLUE_PAD if the stack needed aligning, then the return
   address. Where LE_KEEPS_FRAME_POINTERS, RBP stays the glue's frame pointer
   while compiled code runs, which never changes it, so frame-pointer unwinders
   go from compiled code to the copy and on into the C that called it;
   elsewhere compiled code allocates RBP, and the layout stays the same. */
DEFINEVAR struct stack_frame_info_s *psyco_no_frames =
    (struct stack_frame_info_s *)-1;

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
    PUSH_I8(-1); /* the run's root slot */
    MOV_A_R(REG_X64_RCX, REG_X64_RSP);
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
    MOV_R_O(REG_X64_R11, REG_X64_RSP, 0);
    MOV_R_IABS(REG_X64_R10, &psyco_run_end_word);
    MOV_A_R(REG_X64_R10, REG_X64_R11);
    /* the run's code is off the stack, before anything can walk */
    MOV_R_O(REG_X64_R11, REG_X64_RSP, 2 * sizeof(long));
    MOV_R_IABS(REG_X64_R10, &psyco_no_frames);
    MOV_A_R(REG_X64_R11, REG_X64_R10);
    MOV_R_O(REG_X64_R10, REG_X64_RSP, sizeof(long));
    MOV_FS_R(le_thread_entry_at, REG_X64_R10);
    MOV_R_O(REG_X64_R10, REG_X64_RSP, 3 * sizeof(long));
    MOV_FS_R(le_current_frame_at, REG_X64_R10);
    /* C gets a real object: a virtual return is made one here */
    CMP_I32_R(LE_VRET_LIMIT, REG_X64_RAX);
    BEGIN_SHORT_COND_JUMP(2, CC_uGE);
    CALL_I(psyco_vret_box_glue);
    END_SHORT_JUMP(2);
    ADD_R_I8(REG_X64_RSP, 4 * sizeof(long));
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

DEFINEFN
PyObject *
psyco_processor_run(CodeBufferObject *codebuf, long initial_stack[],
                    struct frame_runtime_s *fr)
{
    int argc = RUN_ARGC(codebuf);
    int regs_saved = 6;
    int current_frame_saved = 1;
    int run_pushed = 1;
    int entry_saved = 1;
    int finfo_pushed = 1;
    int frame_base = 1;
    int return_address = 2; /* and its copy */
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
    le_thread_state_enter();
    if ((argc + regs_saved + current_frame_saved + run_pushed + entry_saved +
         finfo_pushed + frame_base + return_address) &
        1) {
        return glue_run_code_unaligned(
            codebuf->codestart, initial_stack + argc, initial_stack, fr);
    }
    else {
        return glue_run_code_aligned(codebuf->codestart, initial_stack + argc,
                                     initial_stack, fr);
    }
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

/* the registers a callee's virtual return leaves its parts in
   (codegen.h:psyco_vret_prepare), kept by the code a stub or the return
   barrier runs: the code after a call reads them once it is compiled */
static code_t *
push_vret_parts(code_t *code)
{
    int i;
    for (i = 0; i < LE_VRET_PARTS; i++) PUSH_R(psyco_vret_regs[i]);
    return code;
}
static code_t *
pop_vret_parts(code_t *code)
{
    int i;
    for (i = LE_VRET_PARTS; i--;) POP_R(psyco_vret_regs[i]);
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

#if LE_GEN_SEGMENTS
DEFINEVAR code_t *le_gen_seg_start_code, *le_gen_seg_resume_code,
    *le_gen_seg_yield_code, *le_gen_seg_exit_code, *le_gen_seg_call_code;
DEFINEVAR PyObject *(*le_gen_seg_resume_c)(le_gen_seg_t *seg, PyObject *sent);
#define SEG(field) ((long)offsetof(le_gen_seg_t, field))

/* the thread's state in 'r', on the thread's stack; changes RCX, RDX,
   RSI, RDI, R8 to R10 too, and keeps RAX and R11 */
static code_t *
seg_tstate(PsycoObject *po, code_t *code, reg_t r)
{
#if LE_HAS_THREAD_LOCAL_TSTATE
    long offset;
    if (le_tstate_thread_offset(&offset)) {
        MOV_R_FS(r, offset);
        return code;
    }
    PUSH_R(REG_X64_RAX);
    PUSH_R(REG_X64_R11);
    PUSH_R(REG_X64_RBP);
    MOV_R_R(REG_X64_RBP, REG_X64_RSP);
    AND_R_I8(REG_X64_RSP, -16);
    CALL_I(PyThreadState_Get);
    MOV_R_R(REG_X64_RSP, REG_X64_RBP);
    POP_R(REG_X64_RBP);
    MOV_R_R(r, REG_X64_RAX);
    POP_R(REG_X64_R11);
    POP_R(REG_X64_RAX);
#else
    MOV_R_IABS(r, (long)le_tstate_current_address());
    MOV_R_A(r, r);
#endif
    return code;
}

/* the levels a yield from called on the segment in R11 (le_gen_seg_call_
   code), as the stepping code leaves the thread's state for its top: its
   recursion count as the top's step leaves it, then (where 'resuming' and
   the top's own slot says it is in a call) counting the levels again,
   with the innermost's exception state linked and the top running, as a
   yield left them */
static code_t *
seg_levels_in(PsycoObject *po, code_t *code, bool resuming)
{
    code = seg_tstate(po, code, REG_X64_RCX);
    MOV_DR_O(REG_X64_RDX, REG_X64_RCX,
             (long)offsetof(PyThreadState, LE_RECURSION_COUNT));
    MOV_O_R(REG_X64_R11, SEG(depth_in), REG_X64_RDX);
    if (resuming) {
        MOV_R_O(REG_X64_RSI, REG_X64_R11, SEG(body_slot));
        CMP_I8_A(-1, REG_X64_RSI);
        BEGIN_SHORT_COND_JUMP(1, CC_E);
        MOV_R_O(REG_X64_RSI, REG_X64_R11, SEG(depth_extra));
        ADD_R_R(REG_X64_RDX, REG_X64_RSI);
        MOV_DO_R(REG_X64_RCX,
                 (long)offsetof(PyThreadState, LE_RECURSION_COUNT),
                 REG_X64_RDX);
        MOV_R_O(REG_X64_RDX, REG_X64_R11, SEG(exc_inner));
        MOV_O_R(REG_X64_RCX, (long)offsetof(PyThreadState, exc_info),
                REG_X64_RDX);
        MOV_R_O(REG_X64_RDX, REG_X64_R11, SEG(owner));
        MOV_R_IABS(REG_X64_RSI, FRAME_EXECUTING);
        MOV_BO_R(REG_X64_RDX,
                 (long)offsetof(PyGenObject, gi_frame_state) -
                     (long)offsetof(PyGenObject, gi_origin_or_finalizer),
                 REG_X64_RSI);
        END_SHORT_JUMP(1);
    }
    return code;
}

/* what the levels inlined in the stepping frame could take, at
   LE_LEVEL_STACK each, more than the words the segment's top holds above
   the body's frame (seg_switch_in) */
#define SEG_DEPTH_MARGIN ((LE_INLINE_DEPTH + 1) * LE_LEVEL_STACK)

/* the switch to the segment in R11, the value sent in RAX, from the
   stepping code's call (RSP at its return address, its frame base above
   it, which goes to the top of the segment, above the body's return
   address: segments.c:le_gen_seg_begin; the callee's slot four words
   above, which is tagged to say the callee's frame is on the segment:
   psyco_next_stack_frame). Changes R10. */
static code_t *
seg_switch_in(PsycoObject *po, code_t *code, bool resuming)
{
    code = seg_levels_in(po, code, resuming);
    MOV_O_R(REG_X64_R11, SEG(consumer_sp), REG_X64_RSP);
    MOV_R_O(REG_X64_R10, REG_X64_RSP, sizeof(long));
    MOV_O_R(REG_X64_R11, LE_GEN_SEG_BASE_AT, REG_X64_R10);
    MOV_R_O(REG_X64_R10, REG_X64_R11, SEG(body_slot));
    ADD_R_I8(REG_X64_R10, 2);
    MOV_O_R(REG_X64_RSP, 4 * sizeof(long), REG_X64_R10);
    /* C calls on the stepping code's stack: the thread's */
    MOV_R_FS(REG_X64_R10, le_seg_c_sp_at);
    MOV_O_R(REG_X64_R11, SEG(saved_c_sp), REG_X64_R10);
    TEST_R_R(REG_X64_R10, REG_X64_R10);
    BEGIN_SHORT_COND_JUMP(0, CC_NE);
    MOV_R_R(REG_X64_R10, REG_X64_RSP);
    AND_R_I8(REG_X64_R10, -16);
    MOV_FS_R(le_seg_c_sp_at, REG_X64_R10);
    END_SHORT_JUMP(0);
    MOV_R_FS(REG_X64_R10, le_seg_low_at);
    MOV_O_R(REG_X64_R11, SEG(saved_low), REG_X64_R10);
    MOV_R_O(REG_X64_R10, REG_X64_R11, SEG(low));
    /* The low mark also carries the recursion limit's (threadstate.h:
       depth_low): the stepping code's room above its mark, the thread's
       depth_low where it runs on the thread's stack, or that of the
       segment it runs on, is placed below the top of this one, less what
       the levels inlined in the stepping frame might take
       (SEG_DEPTH_MARGIN). None where there is no mark. */
    MOV_R_FS(REG_X64_RSI, le_thread_depth_low_at);
    MOV_R_O(REG_X64_RDX, REG_X64_R11, SEG(saved_c_sp));
    TEST_R_R(REG_X64_RDX, REG_X64_RDX);
    BEGIN_SHORT_COND_JUMP(2, CC_E);
    MOV_R_FS(REG_X64_RDX, le_gen_seg_cur_at);
    MOV_R_O(REG_X64_RSI, REG_X64_RDX, SEG(depth_low));
    END_SHORT_JUMP(2);
    TEST_R_R(REG_X64_RSI, REG_X64_RSI);
    BEGIN_SHORT_COND_JUMP(3, CC_E);
    ADD_R_R(REG_X64_RSI, REG_X64_R11);
    SUB_R_R(REG_X64_RSI, REG_X64_RSP);
    ADD_R_I32(REG_X64_RSI, SEG_DEPTH_MARGIN);
    CMP_R_R(REG_X64_RSI, REG_X64_R10);
    BEGIN_SHORT_COND_JUMP(4, CC_uGE);
    MOV_R_R(REG_X64_R10, REG_X64_RSI);
    END_SHORT_JUMP(4);
    END_SHORT_JUMP(3);
    MOV_O_R(REG_X64_R11, SEG(depth_low), REG_X64_RSI);
    MOV_FS_R(le_seg_low_at, REG_X64_R10);
    MOV_R_FS(REG_X64_R10, le_gen_seg_cur_at);
    MOV_O_R(REG_X64_R11, SEG(saved_cur), REG_X64_R10);
    MOV_FS_R(le_gen_seg_cur_at, REG_X64_R11);
    MOV_R_O(REG_X64_RSP, REG_X64_R11, SEG(sp));
    /* none while it runs (segments.c:gen_segs_push) */
    MOV_O_I(REG_X64_R11, SEG(sp), 0);
    MOV_R_O(REG_X64_R10, REG_X64_R11, SEG(resume));
    JMP_R(REG_X64_R10);
    return code;
}

/* back from the segment in R10 to the stepping code, returning RAX from
   its call. Changes R11. */
static code_t *
seg_switch_out(PsycoObject *po, code_t *code, bool yielding)
{
    MOV_R_O(REG_X64_R11, REG_X64_R10, SEG(saved_c_sp));
    MOV_FS_R(le_seg_c_sp_at, REG_X64_R11);
    MOV_R_O(REG_X64_R11, REG_X64_R10, SEG(saved_low));
    MOV_FS_R(le_seg_low_at, REG_X64_R11);
    MOV_R_O(REG_X64_R11, REG_X64_R10, SEG(saved_cur));
    MOV_FS_R(le_gen_seg_cur_at, REG_X64_R11);
    MOV_R_O(REG_X64_RSP, REG_X64_R10, SEG(consumer_sp));
    if (yielding) {
        /* the levels below the top, where the top is in a call, as they
           would be with each paused: the top paused, uncounted, unlinked
           by the stepping code */
        MOV_R_O(REG_X64_RDX, REG_X64_R10, SEG(body_slot));
        CMP_I8_A(-1, REG_X64_RDX);
        BEGIN_SHORT_COND_JUMP(1, CC_E);
        MOV_R_R(REG_X64_R11, REG_X64_R10);
        code = seg_tstate(po, code, REG_X64_RCX);
        MOV_R_R(REG_X64_R10, REG_X64_R11);
        MOV_R_O(REG_X64_RDX, REG_X64_RCX,
                (long)offsetof(PyThreadState, exc_info));
        MOV_O_R(REG_X64_R10, SEG(exc_inner), REG_X64_RDX);
        MOV_DR_O(REG_X64_RDX, REG_X64_RCX,
                 (long)offsetof(PyThreadState, LE_RECURSION_COUNT));
        MOV_R_O(REG_X64_RSI, REG_X64_R10, SEG(depth_in));
        MOV_DO_R(REG_X64_RCX,
                 (long)offsetof(PyThreadState, LE_RECURSION_COUNT),
                 REG_X64_RSI);
        SUB_R_R(REG_X64_RDX, REG_X64_RSI);
        MOV_O_R(REG_X64_R10, SEG(depth_extra), REG_X64_RDX);
        MOV_R_O(REG_X64_RDX, REG_X64_R10, SEG(owner));
        MOV_R_IABS(REG_X64_R8, FRAME_SUSPENDED);
        MOV_BO_R(REG_X64_RDX,
                 (long)offsetof(PyGenObject, gi_frame_state) -
                     (long)offsetof(PyGenObject, gi_origin_or_finalizer),
                 REG_X64_R8);
        END_SHORT_JUMP(1);
    }
    RET_N(3 * sizeof(long)); /* the two arguments and the frame base */
    return code;
}

static void
write_gen_seg_glue(PsycoObject *po)
{
    BEGIN_CODE
    /* the arguments are above the frame base */
    le_gen_seg_resume_code = code;
    MOV_R_O(REG_X64_R11, REG_X64_RSP, 2 * sizeof(long));
    MOV_R_O(REG_X64_RAX, REG_X64_RSP, 3 * sizeof(long));
    code = seg_switch_in(po, code, true);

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
    code = seg_switch_in(po, code, false);

    le_gen_seg_call_code = code;
    MOV_R_O(REG_X64_RDI, REG_X64_RSP, 2 * sizeof(long));
    code = c_stack_take(code);
    CALL_I(le_gen_seg_call_entry);
    code = c_stack_give(code);
    JMP_R(REG_X64_RAX);

    le_gen_seg_yield_code = code;
    MOV_R_FS(REG_X64_R10, le_gen_seg_cur_at);
    MOV_O_R(REG_X64_R10, SEG(resume), REG_X64_R11);
    MOV_O_R(REG_X64_R10, SEG(sp), REG_X64_RSP);
    code = seg_switch_out(po, code, true);

    le_gen_seg_exit_code = code;
    MOV_R_FS(REG_X64_R10, le_gen_seg_cur_at);
    MOV_R_O(REG_X64_R11, REG_X64_R10, SEG(owner));
    MOV_O_I32(REG_X64_R11, 0, 0);
    MOV_O_I32(REG_X64_R10, SEG(in_use), 0);
    MOV_R_FS(REG_X64_R11, le_gen_seg_free_at);
    MOV_O_R(REG_X64_R10, SEG(next_free), REG_X64_R11);
    MOV_FS_R(le_gen_seg_free_at, REG_X64_R10);
    code = seg_switch_out(po, code, false);

    /* from C: the callee-saved registers kept, and the thread's
       current_frame and entry (Python/threadstate.h), laid out below 'g',
       its return address's place, as the entry glue's
       (write_glue_run_code_fn) with no run, and the call as the stepping
       code's, with 'g' as its frame base */
    le_gen_seg_resume_c = (PyObject * (*)(le_gen_seg_t *, PyObject *)) code;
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
    PUSH_I8(-1);
    PUSH_R(REG_X64_RSI);
    PUSH_R(REG_X64_RDI);
    LEA_R_O(REG_X64_R11, REG_X64_RSP, 12 * sizeof(long));
    PUSH_R(REG_X64_R11);
    CALL_I_HERE(le_gen_seg_resume_code);
    ADD_R_I8(REG_X64_RSP, sizeof(long));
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
#undef SEG
#endif

static void
write_stub_trampoline(PsycoObject *po, bool respawn)
{
    BEGIN_CODE
    PUSH_R(REG_X64_RAX);
    code = push_vret_parts(code);
    /* RAX as the last argument: a respawn after a call reads it
       (dispatcher.c:psyco_stub_rax) */
    if (respawn)
        MOV_R_R(REG_X64_RSI, REG_X64_RAX);
    else
        MOV_R_R(REG_X64_RDX, REG_X64_RAX);
    MOV_R_R(REG_X64_RDI, REG_X64_R11); /* the record */
    /* the thread's current_frame says the innermost compiled frame is in
       no known call (Python/frames.c:entry_at): compiling can run a
       collection, which walks */
    MOV_FS_I32(le_current_frame_at, 0);
    code = c_stack_take(code);
    code = save_tracked_xmm(code);
    if (respawn)
        CALL_I(psyco_respawn_enter);
    else
        CALL_I(psyco_stub_enter);
    code = restore_tracked_xmm(code);
    code = c_stack_give(code);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    code = pop_vret_parts(code);
    POP_R(REG_X64_RAX);
    JMP_R(REG_X64_R11);
    END_CODE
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
            MOV_R_O8(REG_X64_RAX, REG_X64_RDI, CPY_OFFSET(PyObject, ob_type));
            MOV_R_O8(REG_X64_RAX, REG_X64_RAX,
                     CPY_OFFSET(PyTypeObject, tp_dealloc));
            END_SHORT_JUMP(0);
            CALL_R(REG_X64_RAX);
        }
#else
        MOV_R_O8(REG_X64_RAX, REG_X64_RDI, CPY_OFFSET(PyObject, ob_type));
        MOV_R_O8(REG_X64_RAX, REG_X64_RAX,
                 CPY_OFFSET(PyTypeObject, tp_dealloc));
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

/* Where a compiled callee whose frame object was asked for returns: its
   return address is replaced by this (frames.c:psyco_activation), so the
   frame is let go when the call ends and costs nothing before. Entered by
   the callee's RET, with RSP at its own finfo slot and the result in RAX,
   the only register live there (the caller pushed the others); calls
   psyco_activation_returned(RSP - 8) on an aligned stack and jumps to the
   return address it gives back. */
DEFINEVAR code_t *psyco_return_barrier;

static void
write_return_barrier(PsycoObject *po)
{
    BEGIN_CODE
    PUSH_R(REG_X64_RAX);
    code = push_vret_parts(code);
    LEA_R_O(REG_X64_RDI, REG_X64_RSP, LE_VRET_PARTS * 8);
    code = c_stack_take(code);
    CALL_I(psyco_activation_returned);
    code = c_stack_give(code);
    MOV_R_R(REG_X64_R11, REG_X64_RAX);
    code = pop_vret_parts(code);
    POP_R(REG_X64_RAX);
    JMP_R(REG_X64_R11);
    END_CODE
}

/* Makes the real object of a virtual return (RAX the pattern, the parts
   in their registers: psyco_vret_regs) and returns it in RAX, or NULL
   with an exception set; RAX 0 (an error) stays 0. Called with the
   stack at any alignment; keeps the callee-saved registers, as C does. */
DEFINEVAR code_t *psyco_vret_box_glue;

static void
write_vret_box_glue(PsycoObject *po)
{
    BEGIN_CODE
    PUSH_R(REG_X64_RBP);
    MOV_R_R(REG_X64_RBP, REG_X64_RSP);
    {
        int i; /* the parts' array, part 0 lowest */
        for (i = LE_VRET_PARTS; i--;) PUSH_R(psyco_vret_regs[i]);
    }
    MOV_R_R(REG_X64_RSI, REG_X64_RSP);
    MOV_R_R(REG_X64_RDI, REG_X64_RAX);
    AND_R_I8(REG_X64_RSP, -16);
    CALL_I(psyco_vret_box);
    MOV_R_R(REG_X64_RSP, REG_X64_RBP);
    POP_R(REG_X64_RBP);
    RET();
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
    MOV_R_O(REG_X64_RAX, REG_X64_RDI, CPY_OFFSET(PyFunctionObject, func_code));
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

DEFINEFN struct stack_frame_info_s **
psyco_next_stack_frame(struct stack_frame_info_s **finfo)
{
    /* Hack to pick directly from the machine stack the stored
       "stack_frame_info_t*" pointers */
    long *callee =
        (long *)((char *)finfo - finfo_last(*finfo)->link_stack_depth);
#if LE_GEN_SEGMENTS
    /* the callee's frame runs on a generator's segment */
    if ((*callee & 3) == 2)
        return (struct stack_frame_info_s **)(*callee - 2);
#endif
    return (struct stack_frame_info_s **)callee;
}

INITIALIZATIONFN
void
psyco_processor_init(void)
{
    PsycoObject *po = PsycoObject_New(0);
    code_t *start = po->code = psyco_code_open(&po->codelimit);
    psyco_vret_box_glue = po->code; /* before the glue that calls it */
    write_vret_box_glue(po);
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
    psyco_return_barrier = po->code;
    write_return_barrier(po);
#if LE_GEN_SEGMENTS
    write_gen_seg_glue(po);
#endif
    CLOSE_CODE("glue", start, po->code);
    PsycoObject_Delete(po);
    psyco_dealloc_rax_glue = new_aligned_call(NULL, true);
}
