#ifndef _V_MEM_MOV_H
#define _V_MEM_MOV_H

#include "../psyco.h"
#include "iencoding.h"
#define V_IS_RUNTIME(v) ((v) != NULL && is_runtime(((Value *)(v))->source))
#define V_GET_REG(v)                                                          \
    (V_IS_RUNTIME(v) ? getreg(((Value *)(v))->source) : REG_NONE)
#define V_MEM_MOV_SCALE_BYTE 0
#define V_MEM_MOV_SCALE_WORD 1
#define V_MEM_MOV_SCALE_DWORD 2
#define V_MEM_MOV_SCALE_QWORD 3
#define V_MEM_MOV_SCALE_POINTER V_MEM_MOV_SCALE_QWORD
#define V_MEM_MOV_SCALE_TO_BYTES(scale) (1 << (scale))
#define V_CT_GET_VALUE(v) CompileTime_Get(((Value *)(v))->source)->value

/* Loads a value from base + (index << scale) + offset and returns it, or
   stores 'v' there if it isn't NULL. 'index' can be NULL. */
Value *v_mem_mov(CompilerState *state, Value *v, Value *base, Value *index,
                 long offset, unsigned char scale, bool signed_);

#endif /* _V_MEM_MOV_H */
