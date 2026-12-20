#include "../codemanager.h"
#include "../dispatcher.h"
#include "../processor.h"
#include "iencoding.h"

typedef PyObject *(*glue_run_code_fn)(code_t *code_target, long *stack_end,
                                      long *initial_stack,
                                      PyThreadState *tstate);

static glue_run_code_fn glue_run_code_aligned;

static glue_run_code_fn glue_run_code_unaligned;

static void write_glue_run_code_fn(CompilerState *po, bool aligned) {
  BEGIN_CODE
  PUSH_R(REG_X64_RBP);
  MOV_R_R(REG_X64_RBP, REG_X64_RSP);
  PUSH_R(REG_X64_RCX); /* at TSTATE_OFFSET from RBP */
  PUSH_R(REG_X64_RBX);
  PUSH_R(REG_X64_R12);
  PUSH_R(REG_X64_R13);
  PUSH_R(REG_X64_R14);
  PUSH_R(REG_X64_R15);
  if (!aligned) {
    SUB_R_I8(REG_X64_RSP, 8);
  }
  BEGIN_SHORT_JUMP(0);
  BEGIN_REVERSE_SHORT_JUMP(1);
  SUB_R_I8(REG_X64_RSI, 8);
  PUSH_A(REG_X64_RSI);
  END_SHORT_JUMP(0);
  CMP_R_R(REG_X64_RDX, REG_X64_RSI);
  END_REVERSE_SHORT_COND_JUMP(1, CC_NE);
  CALL_R(REG_X64_RDI);
  if (!aligned) {
    ADD_R_I8(REG_X64_RSP, 8);
  }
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

DEFINEFN
PyObject *psyco_processor_run(PyThreadState *tstate, CodeBufferObject *codebuf,
                              long initial_stack[]) {
  int argc = RUN_ARGC(codebuf);
  int regs_saved = 7;
  int return_address = 1;
  /* we need to work out if the call to psyco code would be made with the stack
   * 16 bytes aligned and adjust accordingly - we assume everything pushed to
   * the stack is 8 bytes wide and the call from C will be aligned before the
   * call (in the call it is off by 8 due to return address), so we only need to
   * know if an odd number of this is pushed to the stack before the call.
   */
  if ((argc + regs_saved + return_address) & 1) {
    return glue_run_code_unaligned(codebuf->codestart, initial_stack + argc,
                                   initial_stack, tstate);
  } else {
    return glue_run_code_aligned(codebuf->codestart, initial_stack + argc,
                                 initial_stack, tstate);
  }
}

typedef char (*psyco_int_mul_ovf_fn)(long a, long b);

psyco_int_mul_ovf_fn psyco_int_mul_ovf;

void write_psyco_int_mul_ovf(CompilerState *po) {
  BEGIN_CODE
  IMUL_R_R(REG_X64_RDI, REG_X64_RSI);
  XOR_R_R(REG_X64_RAX, REG_X64_RAX);
  SET_R_CC(REG_X64_RAX, CC_O);
  RET();
  END_CODE
}

INITIALIZATIONFN
void psyco_processor_init(void) {
  code_t *limit;
  CodeBufferObject *codebuf = psyco_new_code_buffer(NULL, NULL, &limit);
  CompilerState *po = CompilerState_New(0);
  po->code = codebuf->codestart;
  po->codelimit = limit;
  glue_run_code_aligned = (glue_run_code_fn)po->code;
  write_glue_run_code_fn(po, true);
  glue_run_code_unaligned = (glue_run_code_fn)po->code;
  write_glue_run_code_fn(po, false);
  psyco_int_mul_ovf = (psyco_int_mul_ovf_fn)po->code;
  write_psyco_int_mul_ovf(po);
  SHRINK_CODE_BUFFER(codebuf, po->code, "glue");
  CompilerState_Delete(po);
}
