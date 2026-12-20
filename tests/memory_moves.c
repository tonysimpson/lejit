#include "codegen.h"
#include "vcompiler.h"
#include "v_mem_mov.h"

#define NO_INDEX -2

static const reg_t callee_saved[] = {REG_X64_RBX, REG_X64_RBP, REG_X64_R12,
                                     REG_X64_R13, REG_X64_R14, REG_X64_R15};

/* Use REG_NONE for a value that is known when compiling */
static vinfo_t *new_vinfo(PsycoObject *po, reg_t rg, long value) {
  vinfo_t *result;
  if (rg == REG_NONE)
    return vinfo_new(CompileTime_New(value));
  BEGIN_CODE
  MOV_R_I(rg, value);
  END_CODE
  result = vinfo_new(RunTime_New(rg, false, false));
  REG_NUMBER(po, rg) = result;
  return result;
}

/* Write a function to 'start' that does one v_mem_mov(), then call it */
static long run(code_t *start, int scale, bool is_signed, int base_reg,
                long base, int index_reg, long index, long offset, bool store,
                int value_reg, long value) {
  PsycoObject *po = PsycoObject_New(0);
  vinfo_t *vbase, *vindex = NULL, *vvalue = NULL;
  INIT_PROCESSOR_PSYCOOBJECT(po);
  po->code = start;
  po->codelimit = start + 4096;

  BEGIN_CODE
  for (int i = 0; i < 6; i++)
    PUSH_R(callee_saved[i]);
  END_CODE

  vbase = new_vinfo(po, base_reg, base);
  if (index_reg != NO_INDEX)
    vindex = new_vinfo(po, index_reg, index);
  if (store)
    vvalue = new_vinfo(po, value_reg, value);
  vvalue = v_mem_mov(po, vvalue, vbase, vindex, offset, scale, is_signed);

  BEGIN_CODE
  if (!store)
    MOV_R_R(REG_X64_RAX, getreg(vvalue->source));
  for (int i = 5; i >= 0; i--)
    POP_R(callee_saved[i]);
  RET();
  END_CODE
  PyMem_Free(po);
  return ((long (*)(void))start)();
}

long load(code_t *start, int scale, int is_signed, int base_reg, long base,
          int index_reg, long index, long offset) {
  return run(start, scale, is_signed, base_reg, base, index_reg, index, offset,
             false, REG_NONE, 0);
}

void store(code_t *start, int scale, int is_signed, int base_reg, long base,
           int index_reg, long index, long offset, int value_reg, long value) {
  run(start, scale, is_signed, base_reg, base, index_reg, index, offset, true,
      value_reg, value);
}
