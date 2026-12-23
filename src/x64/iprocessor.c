#include "../codemanager.h"
#include "../dispatcher.h"
#include "../processor.h"
#include "iencoding.h"
#include "iwalk.h"

typedef PyObject *(*glue_run_code_func)(MachineCode *code_target,
                                        long *stack_end, long *initial_stack,
                                        PyThreadState *tstate);

static glue_run_code_func glue_run_code;

/* The entry from C into compiled code. It pushes the arguments from
   'initial_stack' up to 'stack_end', and calls 'code_target'. */
static void
write_glue_run_code_fn(CompilerState *state)
{
    BEGIN_CODE
    PUSH_R(REG_X64_RBP);
    MOV_R_R(REG_X64_RBP, REG_X64_RSP);
    PUSH_R(REG_X64_RCX); /* at TSTATE_OFFSET from RBP */
    PUSH_R(REG_X64_RBX);
    PUSH_R(REG_X64_R12);
    PUSH_R(REG_X64_R13);
    PUSH_R(REG_X64_R14);
    PUSH_R(REG_X64_R15);
    /* the run before this one, at ENTRY_SAVED_CALL and ENTRY_SAVED_ENTRY */
    PUSH_FS(innermost_call_at);
    PUSH_FS(innermost_entry_at);
    MOV_FS_R(innermost_entry_at, REG_X64_RBP);
    /* this run's frame, the thread's current one, at ENTRY_SAVED_FRAME */
    PUSH_O(REG_X64_RCX, offsetof(PyThreadState, current_frame));
    /* Start the arguments where they end 16-byte aligned, as the call
       needs: rsp = ((rsp - argument bytes) & -16) + argument bytes */
    MOV_R_R(REG_X64_RAX, REG_X64_RSI);
    SUB_R_R(REG_X64_RAX, REG_X64_RDX);
    MOV_R_R(REG_TRANSIENT_1, REG_X64_RSP);
    SUB_R_R(REG_TRANSIENT_1, REG_X64_RAX);
    COMMON_INSTR_IMMED(AND, REG_TRANSIENT_1, -16);
    ADD_R_R(REG_TRANSIENT_1, REG_X64_RAX);
    MOV_R_R(REG_X64_RSP, REG_TRANSIENT_1);
    BEGIN_SHORT_JUMP(0);
    BEGIN_REVERSE_SHORT_JUMP(1);
    SUB_R_I8(REG_X64_RSI, 8);
    PUSH_A(REG_X64_RSI);
    END_SHORT_JUMP(0);
    CMP_R_R(REG_X64_RDX, REG_X64_RSI);
    END_REVERSE_SHORT_COND_JUMP(1, CC_NE);
    CALL_R(REG_X64_RDI);
    entry_return = code;
    /* back to the last slot pushed, whatever the alignment took */
    LEA_R_O(REG_X64_RSP, REG_X64_RBP, ENTRY_SAVED_ENTRY);
    POP_FS(innermost_entry_at);
    POP_FS(innermost_call_at);
    POP_R(REG_X64_R15);
    POP_R(REG_X64_R14);
    POP_R(REG_X64_R13);
    POP_R(REG_X64_R12);
    POP_R(REG_X64_RBX);
    POP_R(REG_X64_RCX);
    POP_R(REG_X64_RBP);
    RET();
    END_CODE
}

PyObject *
psyco_processor_run(PyThreadState *tstate, CodeBufferObject *codebuf,
                    long initial_stack[])
{
    int argc = RUN_ARGC(codebuf);
    return glue_run_code(codebuf->codestart, initial_stack + argc,
                         initial_stack, tstate);
}

typedef char (*psyco_int_mul_ovf_fn)(long a, long b);

psyco_int_mul_ovf_fn psyco_int_mul_ovf;

void
write_psyco_int_mul_ovf(CompilerState *state)
{
    BEGIN_CODE
    IMUL_R_R(REG_X64_RDI, REG_X64_RSI);
    XOR_R_R(REG_X64_RAX, REG_X64_RAX);
    SET_R_CC(REG_X64_RAX, CC_O);
    RET();
    END_CODE
}

/* Once only, even when the tests start LeJIT again (testing.c:test_init):
   runs already going return to the glue they were entered by, and the walk
   knows only one (entry_return). */
void
psyco_processor_init(void)
{
    if (glue_run_code != NULL) {
        return;
    }
    MachineCode *limit;
    CodeBufferObject *codebuf = psyco_new_code_buffer(NULL, NULL, &limit);
    CompilerState *state = CompilerState_New(0);
    walk_init();
    state->code = codebuf->codestart;
    state->codelimit = limit;
    glue_run_code = (glue_run_code_func)state->code;
    write_glue_run_code_fn(state);
    psyco_int_mul_ovf = (psyco_int_mul_ovf_fn)state->code;
    write_psyco_int_mul_ovf(state);
    SHRINK_CODE_BUFFER(codebuf, state->code, "glue");
    CompilerState_Delete(state);
}
