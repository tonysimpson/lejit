/***************************************************************/
/***       Processor-specific code-producing macros            ***/
/***************************************************************/

#ifndef _IENCODING_H
#define _IENCODING_H

#include "../Python/pycheader.h"
#include "../psyco.h"
#include <string.h>
#define MACHINE_CODE_FORMAT "86x64"
/* XXX hack remove float support - add back by fixing
   c/Object/pfloatobject.* */
#define HAVE_FP_FN_CALLS 1

/* set to 0 to emit code that runs on 386 and 486 */
#ifndef PENTIUM_INSNS
#define PENTIUM_INSNS 1
#endif

#define COMPACT_ENCODING 1

/* Set to 0 to limit registers to RAX>RDI */

#define REG_TOTAL 16
#include "iwalk.h"

/* Compiled code never changes rbp. The entry glue sets it once per run.
   Three things rely on that:
   - compiled code reads tstate through it (TSTATE_OFFSET);
   - the glue resets rsp from it after the call;
   - the walk finds each run's saved slots from it (iwalk.h). */
typedef enum {
    REG_X64_RAX = 0,  /* reserved for return values */
    REG_X64_RCX = 1,  /* 4th ARG */
    REG_X64_RDX = 2,  /* 3rd ARG */
    REG_X64_RBX = 3,  /* CALLEE Saved */
    REG_X64_RSP = 4,  /* stack pointer */
    REG_X64_RBP = 5,  /* the entry glue's frame base, never changed */
    REG_X64_RSI = 6,  /* 2nd ARG */
    REG_X64_RDI = 7,  /* 1st ARG */
    REG_X64_R8 = 8,   /* 5th ARG */
    REG_X64_R9 = 9,   /* 6th ARG */
    REG_X64_R10 = 10, /* CALLER Saved */
    REG_X64_R11 = 11, /* CALLER Saved */
    REG_X64_R12 = 12, /* CALLEE Saved */
    REG_X64_R13 = 13, /* CALLEE Saved */
    REG_X64_R14 = 14, /* CALLEE Saved */
    REG_X64_R15 = 15, /* CALLEE Saved */

    /* Float registers */
    REG_X64_XMM0 = 0,
    REG_X64_XMM1 = 1,
    REG_X64_XMM2 = 2,
    REG_X64_XMM3 = 3,
    REG_X64_XMM4 = 4,
    REG_X64_XMM5 = 5,
    REG_X64_XMM6 = 6,
    REG_X64_XMM7 = 7,

    REG_NONE = -1
} Register;

#define REG_LOOP_START REG_X64_R13

#define REG_FUNCTIONS_RETURN REG_X64_RAX
#define REG_TRANSIENT_1 REG_X64_R10
#define REG_TRANSIENT_2 REG_X64_R11

/* the registers we want Psyco to use in compiled code,
 *    as a circular linked list */
extern Register RegistersLoop[REG_TOTAL];

/* returns the next register that should be used */
#define next_free_reg(state)                                                  \
    ((state)->last_used_reg = RegistersLoop[(int)((state)->last_used_reg)])

typedef enum {
    CC_O = 0, /* overflow */
    CC_NO = 1,
    CC_B = 2, /* below (unsigned) */
    CC_NB = 3,
    CC_E = 4, /* equal */
    CC_NE = 5,
    CC_BE = 6, /* below or equal (unsigned) */
    CC_NBE = 7,
    CC_S = 8, /* sign (i.e. negative) */
    CC_NS = 9,
    CC_L = 12, /* lower than */
    CC_NL = 13,
    CC_LE = 14, /* lower or equal */
    CC_NLE = 15,
#define CC_TOTAL 16
    /* synonyms */
    CC_NGE = CC_L,        /* not greater or equal */
    CC_GE = CC_NL,        /* greater or equal */
    CC_NG = CC_LE,        /* not greater than */
    CC_G = CC_NLE,        /* greater than */
    CC_uL = CC_B,         /* unsigned test */
    CC_uNL = CC_NB,       /* unsigned test */
    CC_uLE = CC_BE,       /* unsigned test */
    CC_uNLE = CC_NBE,     /* unsigned test */
    CC_uNGE = CC_uL,      /* unsigned test */
    CC_uGE = CC_uNL,      /* unsigned test */
    CC_uNG = CC_uLE,      /* unsigned test */
    CC_uG = CC_uNLE,      /* unsigned test */
    CC_ALWAYS_FALSE = 16, /* pseudo condition codes for known outcomes */
    CC_ALWAYS_TRUE = 17,
    CC_ERROR = -1
} Condition;

#define INVERT_CC(condition) ((Condition)((int)(condition) ^ 1))
#define HAVE_CCREG 2
#define INDEX_CC(condition) ((int)(condition) & 1)
#define HAS_CCREG(state)                                                      \
    ((state)->ccregs[0] != NULL || (state)->ccregs[1] != NULL)

/* processor-depend part of CompilerState */
#define PROCESSOR_STATE_FIELDS                                                \
    int stack_depth; /* the size of data currently pushed in the stack */     \
    Value *reg_array[REG_TOTAL]; /* the 'Value' currently stored in regs */   \
    Value *ccregs[2];            /* processor condition codes (aka flags)  */ \
                                 /* ccregs[0] is for "positive" conditions */ \
                                 /* and ccregs[1] for "negative" ones      */ \
    Register last_used_reg;      /* the most recently used register        */
#define INIT_PROCESSOR_STATE(state) (state->last_used_reg = REG_LOOP_START)

#define PROCESSOR_SNAPSHOT_FIELDS short last_used_reg;
#define SAVE_PROCESSOR_SNAPSHOT(snapshot, state)                              \
    (snapshot->last_used_reg = (int)state->last_used_reg)
#define RESTORE_PROCESSOR_SNAPSHOT(snapshot, state)                           \
    (state->last_used_reg = (Register)snapshot->last_used_reg)

#define INIT_CODE_EMISSION(code)                                              \
    do { /* nothing */                                                        \
    } while (0)
#define POST_CODEBUFFER_SIZE 0
#define insn_code_label(code) ((MachineCode *)(code))

#define CHECK_STACK_SPACE()                                                   \
    do { /* nothing */                                                        \
    } while (0)

/*****************************************************************/
/***   Production of code (common instruction encodings)       ***/

/* Most of the following macros implicitely use and update the
 * local variable 'code'. Some also use 'state'. No macro outside the
 * present header file must implicitely use or modify 'code'.
 */

/* Written as a large set of macro. */

#define RSOURCE_REG(src) getreg(src)
#define RSOURCE_REG_IS_NONE(src) is_reg_none(src)
#define RSOURCE_STACK(src) getstack(src)

#define RUNTIME_STACK_MAX RunTime_StackMax
#define RUNTIME_STACK_NONE RunTime_StackNone
#define RUNTIME_REG(value) RSOURCE_REG(((Value *)(value))->source)
#define RUNTIME_REG_IS_NONE(value)                                            \
    RSOURCE_REG_IS_NONE(((Value *)(value))->source)
#define RUNTIME_STACK(value) RSOURCE_STACK(((Value *)(value))->source)

#define SET_RUNTIME_REG_TO(value, reg)                                        \
    (((Value *)(value))->source =                                             \
         set_rtreg_to(((Value *)(value))->source, reg))
#define SET_RUNTIME_REG_TO_NONE(value)                                        \
    (((Value *)(value))->source =                                             \
         set_rtreg_to_none(((Value *)(value))->source))
#define SET_RUNTIME_STACK_TO(value, s)                                        \
    (((Value *)(value))->source =                                             \
         set_rtstack_to(((Value *)(value))->source, (s)))
#define SET_RUNTIME_STACK_TO_NONE(value)                                      \
    (((Value *)(value))->source =                                             \
         set_rtstack_to_none(((Value *)(value))->source))

#define KSOURCE_SOURCE(src) CompileTime_Get(src)
#define KNOWN_SOURCE(value) KSOURCE_SOURCE(((Value *)(value))->source)

#define NEXT_FREE_REG() next_free_reg(state)
#define REG_NUMBER(state, reg) ((state)->reg_array[(int)(reg)])

/* release a run-time Value */
#define RUNTIME_VALUE_RELEASE(rtsource)                                       \
    do {                                                                      \
        if (!RSOURCE_REG_IS_NONE(rtsource))                                   \
            REG_NUMBER(state, RSOURCE_REG(rtsource)) = NULL;                  \
    } while (0)

/* move a run-time Value */
#define RUNTIME_VALUE_MOVE(rtsource, vtarget)                                 \
    do {                                                                      \
        if (!RSOURCE_REG_IS_NONE(rtsource))                                   \
            REG_NUMBER(state, RSOURCE_REG(rtsource)) = (vtarget);             \
    } while (0)

/* for CompilerState_Duplicate() */
#define DUPLICATE_PROCESSOR(result, state)                                    \
    do {                                                                      \
        int i;                                                                \
        for (i = 0; i < REG_TOTAL; i++)                                       \
            if (REG_NUMBER(state, i) != NULL)                                 \
                REG_NUMBER(result, i) = REG_NUMBER(state, i)->tmp;            \
        for (i = 0; i < 2; i++)                                               \
            if (state->ccregs[i] != NULL)                                     \
                result->ccregs[i] = state->ccregs[i]->tmp;                    \
                                                                              \
        result->stack_depth = state->stack_depth;                             \
        result->last_used_reg = state->last_used_reg;                         \
    } while (0)

#define RUNTIME_VALUE_CHECK(state, vsource, found)                            \
    do {                                                                      \
        RunTimeSource _src = (vsource)->source;                               \
        if (!RSOURCE_REG_IS_NONE(_src)) {                                     \
            extra_assert(REG_NUMBER(state, RSOURCE_REG(_src)) == (vsource));  \
            found[(int)RSOURCE_REG(_src)] = 1;                                \
        }                                                                     \
    } while (0)
#define RUNTIME_VALUE_CHECKED(state, found)                                   \
    do {                                                                      \
        int i;                                                                \
        for (i = 0; i < REG_TOTAL; i++)                                       \
            if (!found[i])                                                    \
                extra_assert(REG_NUMBER(state, i) == NULL);                   \
    } while (0)

/*****************************************************************
 * Low level code producing macros
 *
 * All codegen should be done via these
 *
 * REX will include the REX byte before opcode
 * MODRM will include the MODRM byte after opcode
 * U   - Prefix for updatable (use #define UPDATE_CODE ... #undef UPDATE_CODE
 * REG - MODRM REG or just reg encoded in opcode (REX.R)
 * RM  - MODRM RM or just reg encoded in opcode (REX.B)
 * A   - MODRM RM with indirect addressing (reg is pointer to address)
 * O8  - MODRM RM with indirect addressing and 8bit offset
 * O32 - MODRM RM with indirect addressing and 32bit offset
 * I8  - Immediate 8bit
 * I32 - Immediate 32bit
 * I64 - Immediate 64bit
 */
#define FITS_IN_8BITS(v) (((long)(v) < 128 && (long)(v) >= -128))
#define FITS_IN_32BITS(v)                                                     \
    (((long)(v) < 2147483648 && (long)(v) >= -2147483648))
#define ONLY_UPDATING 0 /* redefine to 1 when updating code */
#define REX_64 0x48
#define REX_64_REG(reg) (REX_64 | (reg > 7 ? 4 : 0))
#define REX_64_RM(rm) (REX_64 | (rm > 7 ? 1 : 0))
#define REX_64_REG_RM(reg, rm) (0x48 | (reg > 7 ? 4 : 0) | (rm > 7 ? 1 : 0))
#define REX_64_REG_X_B(reg, index, base)                                      \
    (REX_64_REG_RM(reg, base) | (index > 7 ? 2 : 0))
#define REG_IN_OPCODE(opcode, reg) (opcode | (reg & 0x7))
#define MODRM_GENERAL(type_code, reg, rm)                                     \
    (type_code | ((reg & 0x7) << 3) | (rm & 0x7))
#define MODRM_REG_A(reg, rm) MODRM_GENERAL(0x0, reg, rm)
#define MODRM_REG_O8(reg, rm) MODRM_GENERAL(0x40, reg, rm)
#define MODRM_REG_O32(reg, rm) MODRM_GENERAL(0x80, reg, rm)
#define MODRM_REG_RM(reg, rm) MODRM_GENERAL(0xC0, reg, rm)
#define WRITE_8BIT(immed)                                                     \
    do {                                                                      \
        if (((long)(immed) < -128) || ((long)(immed) > 127)) {                \
            fprintf(stderr, "Bad value for 8bit %ld %s:%d\n", (long)immed,    \
                    __FILE__, __LINE__);                                      \
        }                                                                     \
        if (!ONLY_UPDATING) {                                                 \
            *code = (MachineCode)immed;                                       \
        }                                                                     \
        code += 1;                                                            \
    } while (0)
#define WRITE_16BIT(immed)                                                    \
    do {                                                                      \
        if (((long)(immed) < -32768) || ((long)(immed) > 32767)) {            \
            fprintf(stderr, "Bad value for 16bit %ld %s:%d\n", (long)immed,   \
                    __FILE__, __LINE__);                                      \
        }                                                                     \
        if (!ONLY_UPDATING) {                                                 \
            memcpy(code, &(int16_t){(int16_t)(immed)}, sizeof(int16_t));      \
        }                                                                     \
        code += sizeof(int16_t);                                              \
    } while (0)
#define WRITE_32BIT(immed)                                                    \
    do {                                                                      \
        if (((long)(immed) < -2147483648) || ((long)(immed) > 2147483647)) {  \
            fprintf(stderr, "Bad value for 32bit %ld %s:%d\n", (long)immed,   \
                    __FILE__, __LINE__);                                      \
        }                                                                     \
        if (!ONLY_UPDATING) {                                                 \
            memcpy(code, &(int32_t){(int32_t)(immed)}, sizeof(int32_t));      \
        }                                                                     \
        code += sizeof(int32_t);                                              \
    } while (0)
#define WRITE_64BIT(immed)                                                    \
    do {                                                                      \
        if (!ONLY_UPDATING) {                                                 \
            memcpy(code, &(int64_t){(int64_t)(immed)}, sizeof(int64_t));      \
        }                                                                     \
        code += sizeof(int64_t);                                              \
    } while (0)
#define UPDATABLE_WRITE_8BIT(immed)                                           \
    do {                                                                      \
        *code = (MachineCode)immed;                                           \
        code += 1;                                                            \
    } while (0)
#define UPDATABLE_WRITE_16BIT(immed)                                          \
    do {                                                                      \
        memcpy(code, &(int16_t){(int16_t)(immed)}, sizeof(int16_t));          \
        code += sizeof(int16_t);                                              \
    } while (0)
#define UPDATABLE_WRITE_32BIT(immed)                                          \
    do {                                                                      \
        memcpy(code, &(int32_t){(int32_t)(immed)}, sizeof(int32_t));          \
        code += sizeof(int32_t);                                              \
    } while (0)
#define UPDATABLE_WRITE_64BIT(immed)                                          \
    do {                                                                      \
        memcpy(code, &(int64_t){(int64_t)(immed)}, sizeof(int64_t));          \
        code += sizeof(int64_t);                                              \
    } while (0)
#define WRITE_1(b1)                                                           \
    do {                                                                      \
        if (!ONLY_UPDATING) {                                                 \
            code[0] = b1;                                                     \
        }                                                                     \
        code += 1;                                                            \
    } while (0)
#define WRITE_2(b1, b2)                                                       \
    do {                                                                      \
        if (!ONLY_UPDATING) {                                                 \
            code[0] = b1;                                                     \
            code[1] = b2;                                                     \
        }                                                                     \
        code += 2;                                                            \
    } while (0)
#define WRITE_3(b1, b2, b3)                                                   \
    do {                                                                      \
        if (!ONLY_UPDATING) {                                                 \
            code[0] = b1;                                                     \
            code[1] = b2;                                                     \
            code[2] = b3;                                                     \
        }                                                                     \
        code += 3;                                                            \
    } while (0)
#define WRITE_4(b1, b2, b3, b4)                                               \
    do {                                                                      \
        if (!ONLY_UPDATING) {                                                 \
            code[0] = b1;                                                     \
            code[1] = b2;                                                     \
            code[2] = b3;                                                     \
            code[3] = b4;                                                     \
        }                                                                     \
        code += 4;                                                            \
    } while (0)
#define WRITE_5(b1, b2, b3, b4, b5)                                           \
    do {                                                                      \
        if (!ONLY_UPDATING) {                                                 \
            code[0] = b1;                                                     \
            code[1] = b2;                                                     \
            code[2] = b3;                                                     \
            code[3] = b4;                                                     \
            code[4] = b5;                                                     \
        }                                                                     \
        code += 5;                                                            \
    } while (0)
#define OP_REX_64_RM(opcode, reg)                                             \
    WRITE_2(REX_64_RM(reg), REG_IN_OPCODE(opcode, reg))
#define OP_REX_64_RM_I64(opcode, reg, immed)                                  \
    do {                                                                      \
        WRITE_2(REX_64_RM(reg), REG_IN_OPCODE(opcode, reg));                  \
        WRITE_64BIT(immed);                                                   \
    } while (0)
#define OP_REX_64_RM_UI64(opcode, reg, immed)                                 \
    do {                                                                      \
        WRITE_2(REX_64_RM(reg), REG_IN_OPCODE(opcode, reg));                  \
        UPDATABLE_WRITE_64BIT(immed);                                         \
    } while (0)
#define OP_REX_64_MODRM_REG_RM(opcode, reg, rm)                               \
    WRITE_3(REX_64_REG_RM(reg, rm), opcode, MODRM_REG_RM(reg, rm))
#define OP_REX_64_MODRM_REG_A(opcode, reg, rm)                                \
    WRITE_3(REX_64_REG_RM(reg, rm), opcode, MODRM_REG_A(reg, rm))
#define OP_REX_64_MODRM_REG_O8(opcode, reg, rm, offset)                       \
    WRITE_4(REX_64_REG_RM(reg, rm), opcode, MODRM_REG_O8(reg, rm), offset)
#define OP_REX_64_MODRM_REG_O32(opcode, reg, rm, offset)                      \
    do {                                                                      \
        WRITE_3(REX_64_REG_RM(reg, rm), opcode, MODRM_REG_O32(reg, rm));      \
        WRITE_32BIT(offset);                                                  \
    } while (0)
#define OP_REX_64_MODRM_REG_UO32(opcode, reg, rm, offset)                     \
    do {                                                                      \
        WRITE_3(REX_64_REG_RM(reg, rm), opcode, MODRM_REG_O32(reg, rm));      \
        UPDATABLE_WRITE_32BIT(offset);                                        \
    } while (0)
/* Common Instructions:
 * U - Prefix for updatable fields
 * R - Register direct
 * A - Address in register
 * O8 - Address is register + 8 bit offset
 * O32 - Address is register + 32 bit offset
 * I - Immediat
 * X - base + (index * scale) + offset
 */
#define REX_ENCODING(rex_w, r, i, rm)                                         \
    do {                                                                      \
        if ((rex_w) || (r) > 7 || (i) > 7 || (rm) > 7) {                      \
            WRITE_1(0x40 | ((rex_w) ? 8 : 0) | ((r) > 7 ? 4 : 0) |            \
                    ((i) > 7 ? 2 : 0) | ((rm) > 7 ? 1 : 0));                  \
        }                                                                     \
    } while (0)
#define MODRM_ENCODING(mod, r, rm)                                            \
    do {                                                                      \
        WRITE_1(mod | ((r & 7) << 3) | (rm & 7));                             \
    } while (0)
#define DECODE_SIZE(size, offset)                                             \
    (((size) == 0) ? (FITS_IN_8BITS(offset) ? 8 : 32) : (size))
#define ENCODE_OFFSET(updatable, size, value)                                 \
    do {                                                                      \
        if (updatable) {                                                      \
            if (size == 8) {                                                  \
                UPDATABLE_WRITE_8BIT(value);                                  \
            }                                                                 \
            else {                                                            \
                UPDATABLE_WRITE_32BIT(value);                                 \
            }                                                                 \
        }                                                                     \
        else {                                                                \
            if (size == 8) {                                                  \
                WRITE_8BIT(value);                                            \
            }                                                                 \
            else {                                                            \
                WRITE_32BIT(value);                                           \
            }                                                                 \
        }                                                                     \
    } while (0)
#define WRITE_OPCODES(op_len, b1, b2, b3)                                     \
    do {                                                                      \
        if (op_len > 0) {                                                     \
            WRITE_1(b1);                                                      \
        }                                                                     \
        if (op_len > 1) {                                                     \
            WRITE_1(b2);                                                      \
        }                                                                     \
        if (op_len > 2) {                                                     \
            WRITE_1(b3);                                                      \
        }                                                                     \
    } while (0)
#define REQUIRES_OFFSET(rm) ((((rm) & 7) == 4 || ((rm) & 7) == 5))
#define SIB_ENCODING(updatable, rex_w, op_len, b1, b2, b3, mod, size, r,      \
                     base, offset, index, scale)                              \
    do {                                                                      \
        REX_ENCODING(rex_w, r, index, base);                                  \
        WRITE_OPCODES(op_len, b1, b2, b3);                                    \
        MODRM_ENCODING(                                                       \
            mod | ((offset == 0 && !REQUIRES_OFFSET(base))                    \
                       ? 0x04                                                 \
                       : (DECODE_SIZE(size, offset) == 8 ? 0x44 : 0x84)),     \
            r, 0);                                                            \
        WRITE_1((scale == 8   ? 0xC0                                          \
                 : scale == 4 ? 0x80                                          \
                 : scale == 2 ? 0x40                                          \
                              : 0x00) |                                       \
                (base & 7) | ((index & 7) << 3));                             \
        if (offset != 0 || REQUIRES_OFFSET(base)) {                           \
            ENCODE_OFFSET(updatable, DECODE_SIZE(size, offset), offset);      \
        }                                                                     \
    } while (0)
#define OFFSET_ENCODING(updatable, rex_w, op_len, b1, b2, b3, mod, size, r,   \
                        rm, offset)                                           \
    do {                                                                      \
        if ((rm & 7) == 4) {                                                  \
            /* RSP as the index means there isn't one */                      \
            SIB_ENCODING(updatable, rex_w, op_len, b1, b2, b3, mod, size, r,  \
                         rm, offset, REG_X64_RSP, 0);                         \
        }                                                                     \
        else {                                                                \
            REX_ENCODING(rex_w, r, 0, rm);                                    \
            WRITE_OPCODES(op_len, b1, b2, b3);                                \
            MODRM_ENCODING(                                                   \
                mod | (DECODE_SIZE(size, offset) == 8 ? 0x40 : 0x80), r, rm); \
            ENCODE_OFFSET(updatable, DECODE_SIZE(size, offset), offset);      \
        }                                                                     \
    } while (0)
#define INDIRECT_ENCODING(rex_w, op_len, b1, b2, b3, mod, r, rm)              \
    do {                                                                      \
        if ((rm & 7) == 4 || (rm & 7) == 5) {                                 \
            OFFSET_ENCODING(false, rex_w, op_len, b1, b2, b3, mod, 8, r, rm,  \
                            0);                                               \
        }                                                                     \
        else {                                                                \
            REX_ENCODING(rex_w, r, 0, rm);                                    \
            WRITE_OPCODES(op_len, b1, b2, b3);                                \
            MODRM_ENCODING(mod, r, rm);                                       \
        }                                                                     \
    } while (0)
#define REX_ENCODING2(rex, rex_w, r, i, rm)                                   \
    do {                                                                      \
        if (rex || rex_w || r > 7 || rm > 7) {                                \
            WRITE_1(0x40 | (rex_w ? 8 : 0) | (r > 7 ? 4 : 0) |                \
                    (i > 7 ? 2 : 0) | (rm > 7 ? 1 : 0));                      \
        }                                                                     \
    } while (0)
#define DIRECT_ENCODING2(rex, rex_w, op_len, b1, b2, b3, mod, r, rm)          \
    do {                                                                      \
        REX_ENCODING2(rex, rex_w, r, 0, rm);                                  \
        WRITE_OPCODES(op_len, b1, b2, b3);                                    \
        MODRM_ENCODING(mod | 0xC0, r, rm);                                    \
    } while (0)
#define DIRECT_ENCODING(rex_w, op_len, b1, b2, b3, mod, r, rm)                \
    do {                                                                      \
        REX_ENCODING(rex_w, r, 0, rm);                                        \
        WRITE_OPCODES(op_len, b1, b2, b3);                                    \
        MODRM_ENCODING(mod | 0xC0, r, rm);                                    \
    } while (0)
#define BASE_ENCODING(rex_w, op_len, b1, b2, b3, mod, r, rm)                  \
    do {                                                                      \
        REX_ENCODING(rex_w, r, 0, rm);                                        \
        WRITE_OPCODES(op_len, b1, b2, b3);                                    \
        MODRM_ENCODING(mod, r, rm);                                           \
    } while (0)
#define ADDRESS_ENCODING(rex_w, op_len, b1, b2, b3, mod, r, address)          \
    do {                                                                      \
        long rip_offset;                                                      \
        rip_offset = (long)address -                                          \
                     ((long)code + 5 + op_len + ((rex_w || r > 7) ? 1 : 0));  \
        if (FITS_IN_32BITS(rip_offset)) {                                     \
            REX_ENCODING(rex_w, r, 0, 0);                                     \
            WRITE_OPCODES(op_len, b1, b2, b3);                                \
            MODRM_ENCODING(mod, r, 5);                                        \
            WRITE_32BIT(rip_offset);                                          \
        }                                                                     \
        else {                                                                \
            MOV_R_I(REG_TRANSIENT_2, address);                                \
            INDIRECT_ENCODING(rex_w, op_len, b1, b2, b3, mod, r,              \
                              REG_TRANSIENT_2);                               \
        }                                                                     \
    } while (0)
#define BRKP() WRITE_1(0xCC)
/* @asm: mov {r}, {rm} */
#define MOV_R_R(r, rm) DIRECT_ENCODING(true, 1, 0x8B, 0, 0, 0, r, rm)
/* @asm: mov {r:r32}, {rm:r32} */
#define MOVZX_QR_DR(r, rm) DIRECT_ENCODING(false, 1, 0x8B, 0, 0, 0, r, rm)
/* @asm: movsxd {r}, {rm:r32} */
#define MOVSX_QR_DR(r, rm) DIRECT_ENCODING(true, 1, 0x63, 0, 0, 0, r, rm)
/* @asm: mov {r}, qword ptr [{rm}] */
#define MOV_R_A(r, rm) INDIRECT_ENCODING(true, 1, 0x8B, 0, 0, 0, r, rm)
/* @asm: mov qword ptr [{rm}], {r} */
#define MOV_A_R(rm, r) INDIRECT_ENCODING(true, 1, 0x89, 0, 0, 0, r, rm)
/* @asm: movabs {rm}, {i:i64} */
#define MOV_R_I(rm, i)                                                        \
    BASE_ENCODING(true, 0, 0, 0, 0, 0xB8, 0, rm);                             \
    WRITE_64BIT(i)
/* @asm: movabs {rm}, {i:i64} */
#define MOV_R_UI(rm, i)                                                       \
    BASE_ENCODING(true, 0, 0, 0, 0, 0xB8, 0, rm);                             \
    UPDATABLE_WRITE_64BIT(i)
/* @asm: mov {r}, qword ptr [{rm}{o:offset8}] */
#define MOV_R_O8(r, rm, o)                                                    \
    OFFSET_ENCODING(false, true, 1, 0x8B, 0, 0, 0, 8, r, rm, o)
/* @asm: mov {r}, qword ptr [{rm}{o:offset32}] */
#define MOV_R_O32(r, rm, o)                                                   \
    OFFSET_ENCODING(false, true, 1, 0x8B, 0, 0, 0, 32, r, rm, o)
/* @asm: mov {r}, qword ptr [{rm}{o:offset}] */
#define MOV_R_O(r, rm, o)                                                     \
    OFFSET_ENCODING(false, true, 1, 0x8B, 0, 0, 0, 0, r, rm, o)
/* @asm: mov qword ptr [{rm}{o:offset}], {r} */
#define MOV_O_R(rm, o, r)                                                     \
    OFFSET_ENCODING(false, true, 1, 0x89, 0, 0, 0, 0, r, rm, o)
/* @asm: lea {r}, [{rm}{o:offset8}] */
#define LEA_R_O8(r, rm, o)                                                    \
    OFFSET_ENCODING(false, true, 1, 0x8D, 0, 0, 0, 8, r, rm, o)
/* @asm: lea {r}, [{rm}{o:offset}] */
#define LEA_R_O(r, rm, o)                                                     \
    OFFSET_ENCODING(false, true, 1, 0x8D, 0, 0, 0, 0, r, rm, o)
/* @asm: mov {r}, qword ptr [{base}+{index:index}*{scale:scale}{offset:offset8}] */
#define MOV_R_X8(r, base, offset, index, scale)                               \
    SIB_ENCODING(false, true, 1, 0x8B, 0, 0, 0, 8, r, base, offset, index,    \
                 scale)
/* @asm: mov {r}, qword ptr [{base}+{index:index}*{scale:scale}{offset:offset32}] */
#define MOV_R_X32(r, base, offset, index, scale)                              \
    SIB_ENCODING(false, true, 1, 0x8B, 0, 0, 0, 32, r, base, offset, index,   \
                 scale)
/* @asm: movabs r10, {i:i64}; mov qword ptr [{rm}{o:offset}], r10 */
#define MOV_O_I(rm, o, i)                                                     \
    do {                                                                      \
        MOV_R_I(REG_TRANSIENT_1, i);                                          \
        MOV_O_R(rm, o, REG_TRANSIENT_1);                                      \
    } while (0)
/* @asm: xchg {reg2}, {reg1} */
#define XCHG_R_R(reg1, reg2)                                                  \
    do {                                                                      \
        if (reg1 == REG_X64_RAX) {                                            \
            BASE_ENCODING(true, 0, 0, 0, 0, 0x90, 0, reg2);                   \
        }                                                                     \
        else if (reg2 == REG_X64_RAX) {                                       \
            BASE_ENCODING(true, 0, 0, 0, 0, 0x90, 0, reg1);                   \
        }                                                                     \
        else {                                                                \
            DIRECT_ENCODING(true, 1, 0x87, 0, 0, 0, reg1, reg2);              \
        }                                                                     \
    } while (0)
/* @asm: xchg qword ptr [{rm}{o:offset}], {r} */
#define XCHG_R_O(r, rm, o)                                                    \
    OFFSET_ENCODING(false, true, 1, 0x87, 0, 0, 0, 0, r, rm, o)
/* @asm: test {rm}, {r} */
#define TEST_R_R(r, rm) DIRECT_ENCODING(true, 1, 0x85, 0, 0, 0, r, rm)
/* @asm: test {rm:r32}, {r:r32} */
#define TEST_DR_DR(r, rm) DIRECT_ENCODING(false, 1, 0x85, 0, 0, 0, r, rm)
/* @asm: test {r}, {i:i32} */
#define TEST_R_I(r, i)                                                        \
    DIRECT_ENCODING(true, 1, 0xF7, 0, 0, 0, 0, r);                            \
    WRITE_32BIT(i)
/* @asm: cmp {rm}, {r} */
#define CMP_R_R(r, rm) DIRECT_ENCODING(true, 1, 0x39, 0, 0, 0, r, rm)
/* @asm: cmp qword ptr [{rm}], {r} */
#define CMP_R_A(r, rm) INDIRECT_ENCODING(true, 1, 0x39, 0, 0, 0, r, rm)
/* @asm: cmp qword ptr [{rm}{o:offset8}], {r} */
#define CMP_R_O8(r, rm, o)                                                    \
    OFFSET_ENCODING(false, true, 1, 0x39, 0, 0, 0, 8, r, rm, o)
/* @asm: cmp qword ptr [{rm}{o:offset}], {i:i8} */
#define CMP_I8_O(i, rm, o)                                                    \
    OFFSET_ENCODING(false, true, 1, 0x83, 0, 0, 0x38, 0, 0, rm, o);           \
    WRITE_8BIT(i)
/* @asm: cmp byte ptr [{rm}{o:offset}], {i:i8} */
#define CMP_I8_BO(i, rm, o)                                                   \
    OFFSET_ENCODING(false, false, 1, 0x80, 0, 0, 0x38, 0, 0, rm, o);          \
    WRITE_8BIT(i)
/* @asm: cmp dword ptr [{rm}], {i:i8} */
#define CMP_I8_DA(i, rm)                                                      \
    INDIRECT_ENCODING(false, 1, 0x83, 0, 0, 0x38, 0, rm);                     \
    WRITE_8BIT(i)
/* @asm: cmp dword ptr [{rm}], {i:i32} */
#define CMP_I32_DA(i, rm)                                                     \
    INDIRECT_ENCODING(false, 1, 0x81, 0, 0, 0x38, 0, rm);                     \
    WRITE_32BIT(i)
/* @asm: cmp {rm}, {i:i8} */
#define CMP_I8_R(i, rm)                                                       \
    DIRECT_ENCODING(true, 1, 0x83, 0, 0, 0xF8, 0, rm);                        \
    WRITE_8BIT(i)
/* @asm: cmp {rm:r32}, {i:i8} */
#define CMP_I8_DR(i, rm)                                                      \
    DIRECT_ENCODING(false, 1, 0x83, 0, 0, 0xF8, 0, rm);                       \
    WRITE_8BIT(i)
/* @asm: cmp qword ptr [{rm}{o:offset32}], {r} */
#define CMP_R_UO32(r, rm, o)                                                  \
    OFFSET_ENCODING(true, true, 1, 0x39, 0, 0, 0, 32, r, rm, o)
/* @asm: cmp {r2}, {i1:i8} */
#define CMP_I_R(i1, r2)                                                       \
    do {                                                                      \
        if (FITS_IN_8BITS(i1)) {                                              \
            DIRECT_ENCODING(true, 1, 0x83, 0, 0, 0xF8, 0, r2);                \
            WRITE_8BIT(i1);                                                   \
        }                                                                     \
        else {                                                                \
            MOV_R_I(REG_TRANSIENT_1, (i1));                                   \
            CMP_R_R(REG_TRANSIENT_1, (r2));                                   \
        }                                                                     \
    } while (0)
/* @asm: jmp {r} */
#define JMP_R(r)                                                              \
    do {                                                                      \
        le_trace_jump_reg((MachineCode *)(code), (int)(r));                   \
        DIRECT_ENCODING(false, 1, 0xFF, 0, 0, 0xE0, 0, r);                    \
    } while (0)
#if LE_TRACE
#define CAPTURE_CODE_LOCATION MachineCode *location = code;
#else
#define CAPTURE_CODE_LOCATION /* Nothing */
#endif
#define JMP_CC_UI32(condition, address)                                       \
    do {                                                                      \
        CAPTURE_CODE_LOCATION                                                 \
        BASE_ENCODING(false, 1, 0x0F, 0, 0, 0x80 | (condition), 0, 0);        \
        le_trace_jump_cond((MachineCode *)(location), (MachineCode *)(code),  \
                           (MachineCode *)(address));                         \
        UPDATABLE_WRITE_32BIT((address) - ((long)code + 4));                  \
    } while (0)
/* @asm: call {r} */
#define CALL_R(r)                                                             \
    do {                                                                      \
        le_trace_call_reg((MachineCode *)(code), r);                          \
        DIRECT_ENCODING(false, 1, 0xFF, 0, 0, 0xD0, 0, r);                    \
    } while (0)
#define CALL_I(i)                                                             \
    do {                                                                      \
        long jump_amount;                                                     \
        le_trace_call((MachineCode *)(code), (MachineCode *)(i));             \
        jump_amount = (long)(i) - ((long)code + 5);                           \
        if (FITS_IN_32BITS(jump_amount)) {                                    \
            WRITE_1(0xE8);                                                    \
            WRITE_32BIT(jump_amount);                                         \
        }                                                                     \
        else {                                                                \
            MOV_R_I(REG_TRANSIENT_1, i);                                      \
            CALL_R(REG_TRANSIENT_1);                                          \
        }                                                                     \
    } while (0)
/* @asm: add dword ptr [{rm}], {i:i8} */
#define ADD_DA_I8(rm, i)                                                      \
    INDIRECT_ENCODING(false, 1, 0x83, 0, 0, 0, 0, rm);                        \
    WRITE_8BIT(i)
/* @asm: sub dword ptr [{rm}], {i:i8} */
#define SUB_DA_I8(rm, i)                                                      \
    INDIRECT_ENCODING(false, 1, 0x83, 0, 0, 0x28, 0, rm);                     \
    WRITE_8BIT(i)
/* @asm: add {r}, {rm} */
#define ADD_R_R(r, rm) DIRECT_ENCODING(true, 1, 0x03, 0, 0, 0, r, rm);
/* @asm: sub {r}, {rm} */
#define SUB_R_R(r, rm) DIRECT_ENCODING(true, 1, 0x2B, 0, 0, 0, r, rm);
/* @asm: xor {r}, {rm} */
#define XOR_R_R(r, rm) DIRECT_ENCODING(true, 1, 0x33, 0, 0, 0, r, rm);

/* @asm: sub {rm}, {i:i8} */
#define SUB_R_I8(rm, i)                                                       \
    DIRECT_ENCODING(true, 1, 0x83, 0, 0, 0x28, 0, rm);                        \
    WRITE_8BIT(i)
/* @asm: sub {rm}, {i:i32} */
#define SUB_R_I32(rm, i)                                                      \
    DIRECT_ENCODING(true, 1, 0x81, 0, 0, 0x28, 0, rm);                        \
    WRITE_32BIT(i)
/* @asm: add {rm}, {i:i8} */
#define ADD_R_I8(rm, i)                                                       \
    DIRECT_ENCODING(true, 1, 0x83, 0, 0, 0x0, 0, rm);                         \
    WRITE_8BIT(i)
/* @asm: add {rm}, {i:i32} */
#define ADD_R_I32(rm, i)                                                      \
    DIRECT_ENCODING(true, 1, 0x81, 0, 0, 0x0, 0, rm);                         \
    WRITE_32BIT(i)
/* @asm: imul {r1}, {r2} */
#define IMUL_R_R(r1, r2)                                                      \
    WRITE_4(REX_64_REG_RM(r1, r2), 0x0F, 0xAF, MODRM_REG_RM(r1, r2))
/* @asm: set{condition:condition} {r:r8} */
#define SET_R_CC(r, condition)                                                \
    DIRECT_ENCODING2((r > 3), false, 2, 0x0F, 0x90 | condition, 0, 0, 0, r)
/* @asm: mov qword ptr fs:{o:i32}, {r} */
#define MOV_FS_R(o, r)                                                        \
    do {                                                                      \
        WRITE_1(0x64);                                                        \
        WRITE_1((r) >= 8 ? 0x4C : 0x48);                                      \
        WRITE_1(0x89);                                                        \
        WRITE_1(0x04 | (((r) & 7) << 3));                                     \
        WRITE_1(0x25);                                                        \
        WRITE_32BIT(o);                                                       \
    } while (0)
/* @asm: push qword ptr fs:{o:i32} */
#define PUSH_FS(o)                                                            \
    do {                                                                      \
        WRITE_1(0x64);                                                        \
        WRITE_1(0xFF);                                                        \
        WRITE_1(0x34);                                                        \
        WRITE_1(0x25);                                                        \
        WRITE_32BIT(o);                                                       \
    } while (0)
/* @asm: pop qword ptr fs:{o:i32} */
#define POP_FS(o)                                                             \
    do {                                                                      \
        WRITE_1(0x64);                                                        \
        WRITE_1(0x8F);                                                        \
        WRITE_1(0x04);                                                        \
        WRITE_1(0x25);                                                        \
        WRITE_32BIT(o);                                                       \
    } while (0)
/* @asm: nop dword ptr [rip{d:offset32}] */
#define NOP_RIP(d)                                                            \
    do {                                                                      \
        WRITE_1(0x0F);                                                        \
        WRITE_1(0x1F);                                                        \
        WRITE_1(0x05);                                                        \
        WRITE_32BIT(d);                                                       \
    } while (0)
/* @asm: push qword ptr [{rm}] */
#define PUSH_A(rm) INDIRECT_ENCODING(false, 1, 0xFF, 0, 0, 0x30, 0, rm)
/* @asm: push {r} */
#define PUSH_R(r) BASE_ENCODING(false, 0, 0, 0, 0, 0x50, 0, r);
/* @asm: movabs r10, {immed:i64}; push r10 */
#define PUSH_I(immed)                                                         \
    do {                                                                      \
        MOV_R_I(REG_TRANSIENT_1, immed);                                      \
        PUSH_R(REG_TRANSIENT_1);                                              \
    } while (0)
/* @asm: push qword ptr [{rm}{o:offset}] */
#define PUSH_O(rm, o)                                                         \
    OFFSET_ENCODING(false, false, 1, 0xFF, 0, 0, 0x30, 0, 0, rm, o)
/* @asm: pop {r} */
#define POP_R(r) BASE_ENCODING(false, 0, 0, 0, 0, 0x58, 0, r);
/* @asm: pop qword ptr [{rm}{o:offset}] */
#define POP_O(rm, o)                                                          \
    OFFSET_ENCODING(false, false, 1, 0x8F, 0, 0, 0, 0, 0, rm, o)
/* @asm: ret */
#define RET()                                                                 \
    do {                                                                      \
        le_trace_return((MachineCode *)(code), 0);                            \
        WRITE_1(0xC3);                                                        \
    } while (0)
/* @asm: ret {n:u16} */
#define RET_N(n)                                                              \
    do {                                                                      \
        if (n == 0) {                                                         \
            RET();                                                            \
        }                                                                     \
        else {                                                                \
            le_trace_return((MachineCode *)(code), n);                        \
            WRITE_1(0xC2);                                                    \
            WRITE_16BIT(n);                                                   \
        }                                                                     \
    } while (0)
/* @asm: pushfq */
#define PUSH_CC()                                                             \
    do {                                                                      \
        WRITE_1(0x9C);                                                        \
        psyco_inc_stackdepth(state);                                          \
    } while (0)
/* @asm: popfq */
#define POP_CC()                                                              \
    do {                                                                      \
        WRITE_1(0x9D);                                                        \
        psyco_dec_stackdepth(state);                                          \
    } while (0)
#define SHIFT_BY_COUNT_ENCODING(r, mod, count)                                \
    do {                                                                      \
        if (count == 1) {                                                     \
            DIRECT_ENCODING(true, 1, 0xD1, 0, 0, mod, 0, r);                  \
        }                                                                     \
        else {                                                                \
            DIRECT_ENCODING(true, 1, 0xC1, 0, 0, mod, 0, r);                  \
            WRITE_8BIT(count);                                                \
        }                                                                     \
    } while (0)
/* @asm: cqo */
#define CQO()                                                                 \
    do {                                                                      \
        WRITE_2(REX_64, 0x99);                                                \
    } while (0)
#define SHIFT_COUNTER REG_X64_RCX
#define SHIFT_BY_RCX_ENCODING(r, mod)                                         \
    DIRECT_ENCODING(true, 1, 0xD3, 0, 0, mod, 0, r)

/* @asm: shl {reg}, {cnt:shift} */
#define SHIFT_LEFT_BY(reg, cnt) SHIFT_BY_COUNT_ENCODING(reg, 0x20, cnt)
/* @asm: shl {reg}, cl */
#define SHIFT_LEFT_CL(reg) SHIFT_BY_RCX_ENCODING(reg, 0x20)
/* @asm: shr {reg}, {cnt:shift} */
#define SHIFT_RIGHT_BY(reg, cnt) SHIFT_BY_COUNT_ENCODING(reg, 0x28, cnt)
/* @asm: shr {reg}, cl */
#define SHIFT_RIGHT_CL(reg) SHIFT_BY_RCX_ENCODING(reg, 0x28)
/* @asm: sar {reg}, {cnt:shift} */
#define SHIFT_SIGNED_RIGHT_BY(reg, cnt) SHIFT_BY_COUNT_ENCODING(reg, 0x38, cnt)
/* @asm: sar {reg}, cl */
#define SHIFT_SIGNED_RIGHT_CL(reg) SHIFT_BY_RCX_ENCODING(reg, 0x38)

/* XXX get rid of this ?? */
#define SHIFT_GENERICCL(reg, group) SHIFT_BY_RCX_ENCODING(reg, (group << 3))

#define STACK_POS_OFFSET(stack_pos) (state->stack_depth - (stack_pos))

typedef enum {
    ADD = 0,
    OR = 1,
    ADC = 2,
    SBB = 3,
    AND = 4,
    SUB = 5,
    XOR = 6,
    CMP = 7
} common_instr;

/* The "common instructions" groups: there are 8 arithmetic instructions
   whose encodings are identical. Here they are, with their 'group' value:
     ADD    (group 0)
     OR     (group 1)
     ADC    (group 2)
     SBB    (group 3)
     AND    (group 4)
     SUB    (group 5)
     XOR    (group 6)
     CMP    (group 7)  */

#define _ENCODE_COMMON_INSTR(instr) ((instr) << 3)
/* The following macro encodes  "INSTR register, immediate"  */

/* @asm: {instr:arithmetic} {rm}, {i:i32} */
#define COMMON_INSTR_IMMED(instr, rm, i)                                      \
    do {                                                                      \
        if (FITS_IN_8BITS(i)) {                                               \
            DIRECT_ENCODING(true, 1, 0x83, 0, 0, _ENCODE_COMMON_INSTR(instr), \
                            0, rm);                                           \
            WRITE_8BIT(i);                                                    \
        }                                                                     \
        else if (FITS_IN_32BITS(i)) {                                         \
            DIRECT_ENCODING(true, 1, 0x81, 0, 0, _ENCODE_COMMON_INSTR(instr), \
                            0, rm);                                           \
            WRITE_32BIT(i);                                                   \
        }                                                                     \
        else {                                                                \
            MOV_R_I(REG_TRANSIENT_1, i);                                      \
            DIRECT_ENCODING(true, 1, 0x01 | _ENCODE_COMMON_INSTR(instr), 0,   \
                            0, 0, REG_TRANSIENT_1, rm);                       \
        }                                                                     \
    } while (0)

#define DIRECT_OR_RSP_OFFSET_ENCODING(rex_w, op_len, b1, b2, b3, mod, r,      \
                                      source)                                 \
    do {                                                                      \
        if (getreg(source) == REG_NONE) {                                     \
            long offset = STACK_POS_OFFSET(getstack(source));                 \
            OFFSET_ENCODING(false, rex_w, op_len, b1, b2, b3, mod, 0, r,      \
                            REG_X64_RSP, offset);                             \
        }                                                                     \
        else {                                                                \
            DIRECT_ENCODING(rex_w, op_len, b1, b2, b3, mod, r,                \
                            getreg(source));                                  \
        }                                                                     \
    } while (0)

#define COMMON_INSTR_FROM_RT(instr, r, source)                                \
    DIRECT_OR_RSP_OFFSET_ENCODING(                                            \
        true, 1, 0x03 | _ENCODE_COMMON_INSTR(instr), 0, 0, 0, r, source)
#define COMMON_INSTR_IMMED_FROM_RT(instr, source, i)                          \
    do {                                                                      \
        if (FITS_IN_8BITS(i)) {                                               \
            DIRECT_OR_RSP_OFFSET_ENCODING(                                    \
                true, 1, 0x83, 0, 0, _ENCODE_COMMON_INSTR(instr), 0, source); \
            WRITE_8BIT(i);                                                    \
        }                                                                     \
        else if (FITS_IN_32BITS(i)) {                                         \
            DIRECT_OR_RSP_OFFSET_ENCODING(                                    \
                true, 1, 0x81, 0, 0, _ENCODE_COMMON_INSTR(instr), 0, source); \
            WRITE_32BIT(i);                                                   \
        }                                                                     \
        else {                                                                \
            MOV_R_I(REG_TRANSIENT_1, i);                                      \
            DIRECT_OR_RSP_OFFSET_ENCODING(true, 1,                            \
                                          0x01 | _ENCODE_COMMON_INSTR(instr), \
                                          0, 0, 0, REG_TRANSIENT_1, source);  \
        }                                                                     \
    } while (0)

/* Encodes  "INSTR register, source"  for a run-time or compile-time Value */
#define COMMON_INSTR_FROM(group, reg, source)                                 \
    do {                                                                      \
        if (((source) & TimeMask) == RunTime)                                 \
            COMMON_INSTR_FROM_RT(group, reg, source);                         \
        else                                                                  \
            COMMON_INSTR_IMMED(group, reg, KSOURCE_SOURCE(source)->value);    \
    } while (0)

/* Encodes "INSTR reg" for the following instructions:
     NOT    (group 2)
     NEG    (group 3)
*/
/* @asm: {instr:unary} {rm} */
#define UNARY_INSTR_ON_REG(instr, rm)                                         \
    DIRECT_ENCODING(true, 1, 0xF7, 0, 0, _ENCODE_COMMON_INSTR(instr), 0, rm)

/* Encodes "INSTR source" for the same instructions as above */
#define UNARY_INSTR_FROM_RT(instr, source)                                    \
    DIRECT_OR_RSP_OFFSET_ENCODING(true, 1, 0xF7, 0, 0,                        \
                                  _ENCODE_COMMON_INSTR(instr), 0, source)

/* Encodes "INC reg" and "DEC reg" */
#define INCREASE_REG(reg) ADD_R_I8(reg, 1)
#define DECREASE_REG(reg) SUB_R_I8(reg, 1)

/* Encodes a check (zero/non-zero) on the given 'source' */
#define CHECK_NONZERO_FROM_RT(source, result_condition)                       \
    do {                                                                      \
        NEED_CC_SRC(source);                                                  \
        if (RSOURCE_REG_IS_NONE(source)) {                                    \
            CMP_I8_O(0, REG_X64_RSP,                                          \
                     STACK_POS_OFFSET(RSOURCE_STACK(source)));                \
        }                                                                     \
        else {                                                                \
            CHECK_NONZERO_REG(RSOURCE_REG(source));                           \
        }                                                                     \
        result_condition = CC_NE; /* a.k.a. NZ flag */                        \
    } while (0)
#define CHECK_NONZERO_REG(reg) TEST_R_R(reg, reg)

#define COMPARE_IMMED_FROM_RT(source, immed)                                  \
    COMMON_INSTR_IMMED_FROM_RT(CMP, source, immed)

/* Signed integer multiplications */
#define IMUL_REG_FROM_RT(source, reg)                                         \
    DIRECT_OR_RSP_OFFSET_ENCODING(true, 2, 0x0F, 0xAF, 0, 0, reg, source)

#define IMUL_IMMED_FROM_RT(source, immed, dst_reg)                            \
    do {                                                                      \
        if (FITS_IN_8BITS(immed)) {                                           \
            DIRECT_OR_RSP_OFFSET_ENCODING(true, 1, 0x6B, 0, 0, 0, dst_reg,    \
                                          source);                            \
            WRITE_8BIT(immed);                                                \
        }                                                                     \
        else if (FITS_IN_32BITS(immed)) {                                     \
            DIRECT_OR_RSP_OFFSET_ENCODING(true, 1, 0x69, 0, 0, 0, dst_reg,    \
                                          source);                            \
            WRITE_32BIT(immed);                                               \
        }                                                                     \
        else {                                                                \
            MOV_R_I(REG_TRANSIENT_1, immed);                                  \
            IMUL_REG_FROM_RT(source, REG_TRANSIENT_1);                        \
            MOV_R_R(dst_reg, REG_TRANSIENT_1);                                \
        }                                                                     \
    } while (0)

Value *bininstrgrp(CompilerState *state, int group, bool ovf, bool nonneg,
                   Value *v1, Value *v2);
Value *bininstrmul(CompilerState *state, bool ovf, bool nonneg, Value *v1,
                   Value *v2);
Value *bininstrshift(CompilerState *state, int group, bool nonneg, Value *v1,
                     Value *v2);
Condition bininstrcmp(CompilerState *state, int base_py_op, Value *v1,
                      Value *v2);
Value *bininstrcond(CompilerState *state, Condition condition, long immed_true,
                    long immed_false);
Value *unaryinstrgrp(CompilerState *state, int group, bool ovf, bool nonneg,
                     Value *v1);
Value *unaryinstrabs(CompilerState *state, bool ovf, bool nonneg, Value *v1);

#define BINARY_INSTR_ADD(ovf, nonneg)                                         \
    bininstrgrp(state, 0, ovf, nonneg, v1, v2)
#define BINARY_INSTR_OR(ovf, nonneg) bininstrgrp(state, 1, ovf, nonneg, v1, v2)
#define BINARY_INSTR_AND(ovf, nonneg)                                         \
    bininstrgrp(state, 4, ovf, nonneg, v1, v2)
#define BINARY_INSTR_SUB(ovf, nonneg)                                         \
    bininstrgrp(state, 5, ovf, nonneg, v1, v2)
#define BINARY_INSTR_XOR(ovf, nonneg)                                         \
    bininstrgrp(state, 6, ovf, nonneg, v1, v2)
#define BINARY_INSTR_MUL(ovf, nonneg) bininstrmul(state, ovf, nonneg, v1, v2)
#define BINARY_INSTR_LSHIFT(nonneg) bininstrshift(state, 4, nonneg, v1, v2)
#define BINARY_INSTR_RSHIFT(nonneg) bininstrshift(state, 7, nonneg, v1, v2)
#define BINARY_INSTR_CMP(base_py_op) bininstrcmp(state, base_py_op, v1, v2)
#define BINARY_INSTR_COND(condition, i1, i2)                                  \
    bininstrcond(state, condition, i1, i2)
#define UNARY_INSTR_INV(ovf, nonneg) unaryinstrgrp(state, 2, ovf, nonneg, v1)
#define UNARY_INSTR_NEG(ovf, nonneg) unaryinstrgrp(state, 3, ovf, nonneg, v1)
#define UNARY_INSTR_ABS(ovf, nonneg) unaryinstrabs(state, ovf, nonneg, v1)

Value *bint_add_i(CompilerState *state, Value *rt1, long value2, bool unsafe);
Value *bint_mul_i(CompilerState *state, Value *v1, long value2, bool ovf);
Value *bint_lshift_i(CompilerState *state, Value *v1, int counter);
Value *bint_rshift_i(CompilerState *state, Value *v1, int counter);
Value *bint_urshift_i(CompilerState *state, Value *v1, int counter);
Condition bint_cmp_i(CompilerState *state, int base_py_op, Value *rt1,
                     long immed2);
Value *bfunction_result(CompilerState *state, bool ref);

#define PUSH_FROM_RT(source)                                                  \
    do {                                                                      \
        if (RSOURCE_REG_IS_NONE(source))                                      \
            PUSH_EBP_BASE(RSOURCE_STACK(source));                             \
        else                                                                  \
            PUSH_R(RSOURCE_REG(source));                                      \
    } while (0)

#define PUSH_FROM(source)                                                     \
    do {                                                                      \
        if (((source) & TimeMask) == RunTime)                                 \
            PUSH_FROM_RT(source);                                             \
        else                                                                  \
            PUSH_IMMED(KSOURCE_SOURCE(source)->value);                        \
    } while (0)

/*****************************************************************/
/***   Some basic management instructions...                   ***/

#define LOAD_REG_FROM_IMMED(dst, immed) MOV_R_I(dst, immed)
#define LOAD_REG_FROM_EBP_BASE(dst, stack_pos)                                \
    MOV_R_O(dst, REG_X64_RSP, STACK_POS_OFFSET(stack_pos))
#define LOAD_REG_FROM_RT(source, dst)                                         \
    DIRECT_OR_RSP_OFFSET_ENCODING(true, 1, 0x8B, 0, 0, 0, dst, source)
#define SAVE_REG_TO_EBP_BASE(src, stack_pos)                                  \
    MOV_O_R(REG_X64_RSP, STACK_POS_OFFSET(stack_pos), src)
#define XCHG_REG_AND_EBP_BASE(src, stack_pos)                                 \
    XCHG_R_O(src, REG_X64_RSP, STACK_POS_OFFSET(stack_pos))
#define SAVE_IMMED_TO_EBP_BASE(immed, stack_pos)                              \
    MOV_O_I(REG_X64_RSP, (STACK_POS_OFFSET(stack_pos)), immed)
#define SAVE_IMM8_TO_EBP_BASE(imm8, stack_pos)                                \
    MOV_O_I(REG_X64_RSP, (STACK_POS_OFFSET(stack_pos)), imm8)
#define SAVE_REG_TO_RT(source, src)                                           \
    DIRECT_OR_RSP_OFFSET_ENCODING(true, 1, 0x89, 0, 0, 0, src, source)
#define PUSH_EBP_BASE(ofs) PUSH_O(REG_X64_RSP, STACK_POS_OFFSET(ofs))
#define POP_EBP_BASE(ofs) POP_O(REG_X64_RSP, STACK_POS_OFFSET(ofs))
#define PUSH_IMMED(immed) PUSH_I(immed)

/******************************************************************/
/*** Double Percision Floating Point                            ***/

/* XXX should refactor SIB_ENCODING and OFFSET_ENCODING too       */
#define SIB_ENCODING2(updatable, pre_rex, rex_w, post_rex, mod, size, r,      \
                      base, offset, index, scale)                             \
    do {                                                                      \
        pre_rex;                                                              \
        REX_ENCODING(rex_w, r, index, base);                                  \
        post_rex;                                                             \
        MODRM_ENCODING(                                                       \
            mod | ((offset == 0 && !REQUIRES_OFFSET(base))                    \
                       ? 0x04                                                 \
                       : (DECODE_SIZE(size, offset) == 8 ? 0x44 : 0x84)),     \
            r, 0);                                                            \
        WRITE_1((scale == 8   ? 0xC0                                          \
                 : scale == 4 ? 0x80                                          \
                 : scale == 2 ? 0x40                                          \
                              : 0x00) |                                       \
                (base & 7) | ((index & 7) << 3));                             \
        if (offset != 0 || REQUIRES_OFFSET(base)) {                           \
            ENCODE_OFFSET(updatable, DECODE_SIZE(size, offset), offset);      \
        }                                                                     \
    } while (0)
#define OFFSET_ENCODING2(updatable, pre_rex, rex_w, post_rex, mod, size, r,   \
                         rm, offset)                                          \
    do {                                                                      \
        if ((rm & 7) == 4) {                                                  \
            /* RSP as the index means there isn't one */                      \
            SIB_ENCODING2(updatable, pre_rex, rex_w, post_rex, mod, size, r,  \
                          rm, offset, REG_X64_RSP, 0);                        \
        }                                                                     \
        else {                                                                \
            pre_rex;                                                          \
            REX_ENCODING(rex_w, r, 0, rm);                                    \
            post_rex;                                                         \
            MODRM_ENCODING(                                                   \
                mod | (DECODE_SIZE(size, offset) == 8 ? 0x40 : 0x80), r, rm); \
            ENCODE_OFFSET(updatable, DECODE_SIZE(size, offset), offset);      \
        }                                                                     \
    } while (0)

/* @asm: movq {r1}, {r2:xmm} */
#define MOVQ_QR_XMM(r1, r2)                                                   \
    WRITE_5(0x66, REX_64_REG_RM(r2, r1), 0x0F, 0x7E, MODRM_REG_RM(r2, r1))
/* @asm: movq {r1:xmm}, {r2} */
#define MOVQ_XMM_QR(r1, r2)                                                   \
    WRITE_5(0x66, REX_64_REG_RM(r1, r2), 0x0F, 0x6E, MODRM_REG_RM(r1, r2))
/* @asm: movq {r1:xmm}, qword ptr [{r2}{offset:offset}] */
#define MOVQ_XMM_O(r1, r2, offset)                                            \
    OFFSET_ENCODING2(false, WRITE_1(0x66), true, WRITE_2(0x0F, 0x6E), 0, 0,   \
                     r1, r2, offset)

/*******************************************************************
 * Call a C function.
 * Use BEGIN_CALL() then CALL_SET_ARG_* in reverse arg order
 * then END_CALL_R(r) or END_CALL_I(immediate)
 *******************************************************************/
static const int argument_reg_table_len = 6;
static const Register argument_reg_table[] = {
    REG_X64_RDI, /* First ARG in RDI etc. */
    REG_X64_RSI, REG_X64_RDX, REG_X64_RCX, REG_X64_R8, REG_X64_R9};

static const bool callee_saved_reg_table[REG_TOTAL] = {
    false, /* RAX */
    false, /* RCX */
    false, /* RDX */
    true,  /* RBX */
    false, /* RSP*/
    true,  /* RBP */
    false, /* RSI */
    false, /* RDI */
    false, /* R8 */
    false, /* R9 */
    false, /* R10 */
    false, /* R11 */
    true,  /* R12 */
    true,  /* R13 */
    true,  /* R14 */
    true,  /* R15 */
};

/*
 * Return the stack depth after and including the return address pushed by the
 * call to this function when inlining the return address is saved in a funny
 * place
 */
#define STACK_DEPTH_SINCE_CALL()                                              \
    (is_inlining(state)                                                       \
         ? (INLINE_STATE() == NULL                                            \
                ? (RETURN_ADDRESS() == NULL                                   \
                       ? -1                                                   \
                       : ((state->stack_depth -                               \
                           getstack(RETURN_ADDRESS()->source)) +              \
                          (int)sizeof(long)))                                 \
                : ((state->stack_depth -                                      \
                    getstack(INLINE_STATE()                                   \
                                 ->array                                      \
                                 ->items[INLINE_VALUES_INDEX +                \
                                         RETURN_ADDRESS_INDEX]                \
                                 ->source)) +                                 \
                   (int)sizeof(long)))                                        \
         : ((state->stack_depth - getstack(RETURN_ADDRESS()->source)) +       \
            (int)sizeof(long)))

/* The padding that makes 'depth' bytes of stack, counted from the frame's
   return address, end 16-byte aligned, as a call needs */
static inline int
alignment_padding(int depth)
{
    return (16 - depth % 16) % 16;
}

/* In the trace build, stops the program at a call whose stack isn't
   16-byte aligned. The compiler keeps it aligned by counting the stack it
   uses: this checks that count against the real stack. */
#define CHECK_CALL_ALIGNMENT()                                                \
    do {                                                                      \
        if (ALL_CHECKS) {                                                     \
            TEST_R_I(REG_X64_RSP, 15);                                        \
            BEGIN_SHORT_COND_JUMP(aligned, CC_E);                             \
            BRKP();                                                           \
            END_SHORT_JUMP(aligned);                                          \
        }                                                                     \
    } while (0)

#define BEGIN_CALL(_num_args)                                                 \
    do {                                                                      \
        int _args_left = (_num_args);                                         \
        int _initial_stack_depth = state->stack_depth;                        \
        /* align stack to 16 byte */                                          \
        int _stack_correction = 0;                                            \
        int _args_depth = 0;                                                  \
        if ((_num_args) > argument_reg_table_len) {                           \
            _args_depth =                                                     \
                (((int)(_num_args) - (int)(argument_reg_table_len)) *         \
                 (int)sizeof(long));                                          \
        }                                                                     \
        _stack_correction =                                                   \
            alignment_padding(STACK_DEPTH_SINCE_CALL() + _args_depth);        \
        STACK_CORRECTION(_stack_correction);                                  \
        state->stack_depth += _stack_correction;                              \
        do {                                                                  \
    } while (0)
#define _CHECK_IS_NEXT_ARG(index)                                             \
    do {                                                                      \
        /* last argument first, 0 indexed */                                  \
        _args_left--;                                                         \
        extra_assert((index) == _args_left);                                  \
    } while (0)
#define END_CALL_R(r)                                                         \
    do {                                                                      \
        extra_assert(_args_left == 0);                                        \
        MOV_FS_R(innermost_call_at, REG_X64_RSP);                             \
        CHECK_CALL_ALIGNMENT();                                               \
        CALL_R(r);                                                            \
        code = write_call_record(                                             \
            state, code, STACK_DEPTH_SINCE_CALL() - (int)sizeof(long), NULL,  \
            RUNTIME_STACK_NONE);                                              \
        STACK_CORRECTION(_initial_stack_depth - state->stack_depth);          \
        state->stack_depth = _initial_stack_depth;                            \
    } while (0);                                                              \
    }                                                                         \
    while (0)
#define END_CALL_I(immed) END_CALL_I_COPIES(immed, NULL)
/* the same, where the call pushed registers for its record */
#define END_CALL_I_COPIES(immed, copies)                                      \
    do {                                                                      \
        extra_assert(_args_left == 0);                                        \
        MOV_FS_R(innermost_call_at, REG_X64_RSP);                             \
        CHECK_CALL_ALIGNMENT();                                               \
        CALL_I(immed);                                                        \
        code = write_call_record(                                             \
            state, code, STACK_DEPTH_SINCE_CALL() - (int)sizeof(long),        \
            (copies), RUNTIME_STACK_NONE);                                    \
        STACK_CORRECTION(_initial_stack_depth - state->stack_depth);          \
        state->stack_depth = _initial_stack_depth;                            \
    } while (0);                                                              \
    }                                                                         \
    while (0)
#define CHECK_AND_UPDATE_TARGET_REG(reg)                                      \
    do {                                                                      \
        Value *value = REG_NUMBER(state, reg);                                \
        if (value != NULL) {                                                  \
            extra_assert(RUNTIME_STACK(value) != RUNTIME_STACK_NONE);         \
            SET_RUNTIME_REG_TO_NONE(value);                                   \
            REG_NUMBER(state, (reg)) = NULL;                                  \
        }                                                                     \
    } while (0)
#define CALL_SET_ARG_IMMED(immed, arg_index)                                  \
    do {                                                                      \
        _CHECK_IS_NEXT_ARG(arg_index);                                        \
        if (arg_index < argument_reg_table_len) {                             \
            Register dst_reg = argument_reg_table[arg_index];                 \
            CHECK_AND_UPDATE_TARGET_REG(dst_reg);                             \
            MOV_R_I(dst_reg, immed);                                          \
        }                                                                     \
        else {                                                                \
            PUSH_I(immed);                                                    \
            psyco_inc_stackdepth(state);                                      \
        }                                                                     \
    } while (0)
#define CHECK_AND_UPDATE_SOURCE_REG(reg)                                      \
    do {                                                                      \
        Value *value = REG_NUMBER(state, reg);                                \
        if (value != NULL) {                                                  \
            if (!callee_saved_reg_table[RUNTIME_REG(value)]) {                \
                extra_assert(RUNTIME_STACK(value) != RUNTIME_STACK_NONE);     \
                SET_RUNTIME_REG_TO_NONE(value);                               \
                REG_NUMBER(state, (reg)) = NULL;                              \
            }                                                                 \
        }                                                                     \
    } while (0)
#define CALL_SET_ARG_FROM_REG(src_reg, arg_index)                             \
    do {                                                                      \
        _CHECK_IS_NEXT_ARG(arg_index);                                        \
        if (arg_index < argument_reg_table_len) {                             \
            Register dst_reg = argument_reg_table[arg_index];                 \
            if (dst_reg != src_reg) {                                         \
                CHECK_AND_UPDATE_TARGET_REG(dst_reg);                         \
                MOV_R_R(dst_reg, src_reg);                                    \
            }                                                                 \
            CHECK_AND_UPDATE_SOURCE_REG(src_reg);                             \
        }                                                                     \
        else {                                                                \
            PUSH_R(src_reg);                                                  \
            psyco_inc_stackdepth(state);                                      \
        }                                                                     \
    } while (0)
#define CALL_SET_ARG_FROM_RT(source, arg_index)                               \
    do {                                                                      \
        if (RSOURCE_REG_IS_NONE(source)) {                                    \
            _CHECK_IS_NEXT_ARG(arg_index);                                    \
            extra_assert(RSOURCE_STACK(source) != RUNTIME_STACK_NONE);        \
            if (arg_index < argument_reg_table_len) {                         \
                Register dst_reg = argument_reg_table[arg_index];             \
                CHECK_AND_UPDATE_TARGET_REG(dst_reg);                         \
                MOV_R_O(dst_reg, REG_X64_RSP,                                 \
                        STACK_POS_OFFSET(RSOURCE_STACK(source)));             \
            }                                                                 \
            else {                                                            \
                PUSH_O(REG_X64_RSP, STACK_POS_OFFSET(RSOURCE_STACK(source))); \
                psyco_inc_stackdepth(state);                                  \
            }                                                                 \
        }                                                                     \
        else {                                                                \
            CALL_SET_ARG_FROM_REG(getreg(source), arg_index);                 \
        }                                                                     \
    } while (0)
#define CALL_SET_ARG_FROM_RT_DOUBLE(source, double_arg_index)                 \
    do {                                                                      \
        if (RSOURCE_REG_IS_NONE(source)) {                                    \
            extra_assert(RSOURCE_STACK(source) != RUNTIME_STACK_NONE);        \
            /* we assume all doubles are passed in xmm registers */           \
            MOVQ_XMM_O(double_arg_index, REG_X64_RSP,                         \
                       STACK_POS_OFFSET(RSOURCE_STACK(source)));              \
        }                                                                     \
        else {                                                                \
            MOVQ_XMM_QR(double_arg_index, getreg(source));                    \
        }                                                                     \
    } while (0)
#define CALL_SET_ARG_IMMED_DOUBLE(immed, double_arg_index)                    \
    do {                                                                      \
        /* we assume all doubles are passed in xmm registers */               \
        MOV_R_I(REG_TRANSIENT_1, immed);                                      \
        MOVQ_XMM_QR(double_arg_index, REG_TRANSIENT_1);                       \
    } while (0)
#define CALL_SET_ARG_FROM_STACK_REF(source, arg_index)                        \
    do {                                                                      \
        _CHECK_IS_NEXT_ARG(arg_index);                                        \
        extra_assert(RSOURCE_REG_IS_NONE(source));                            \
        extra_assert(RSOURCE_STACK(source) != RUNTIME_STACK_NONE);            \
        if (arg_index < argument_reg_table_len) {                             \
            Register dst_reg = argument_reg_table[arg_index];                 \
            CHECK_AND_UPDATE_TARGET_REG(dst_reg);                             \
            LEA_R_O(dst_reg, REG_X64_RSP,                                     \
                    STACK_POS_OFFSET(RSOURCE_STACK(source)));                 \
        }                                                                     \
        else {                                                                \
            LEA_R_O(REG_TRANSIENT_1, REG_X64_RSP,                             \
                    STACK_POS_OFFSET(RSOURCE_STACK(source)));                 \
            PUSH_R(REG_TRANSIENT_1);                                          \
            psyco_inc_stackdepth(state);                                      \
        }                                                                     \
    } while (0)

/***************************************************************/
/***************************************************************/
#define LOAD_REG_FROM_REG_PLUS_IMMED(dst, reg1, immed)                        \
    LEA_R_O(dst, reg1, immed)

/*****************************************************************/
/***   Value saving                                          ***/

/* save 'value', which is currently in register 'reg'. */
#define SAVE_REG_VALUE(value, reg)                                            \
    do {                                                                      \
        PUSH_R(reg);                                                          \
        psyco_inc_stackdepth(state);                                          \
        SET_RUNTIME_STACK_TO(value, state->stack_depth);                      \
    } while (0)

/* ensure that the register 'reg' is free */
#define NEED_REGISTER(reg)                                                    \
    do {                                                                      \
        Value *_content = REG_NUMBER(state, (reg));                           \
        if (_content != NULL) {                                               \
            if (RUNTIME_STACK(_content) == RUNTIME_STACK_NONE)                \
                SAVE_REG_VALUE(_content, reg);                                \
            SET_RUNTIME_REG_TO_NONE(_content);                                \
            REG_NUMBER(state, (reg)) = NULL;                                  \
        }                                                                     \
    } while (0)

/* ensure that the condition code flags of the processor no
   longer contain any useful information */

#define NEED_CC() NEED_CC_REG(REG_NONE)
/* same as NEED_CC() but don't overwrite reg */
#define NEED_CC_REG(reg)                                                      \
    do {                                                                      \
        if (HAS_CCREG(state))                                                 \
            code = psyco_compute_cc(state, code, (reg));                      \
    } while (0)
/* same as NEED_CC() but don't overwrite the given source */
#define NEED_CC_SRC(src)                                                      \
    NEED_CC_REG(is_runtime(src) ? RSOURCE_REG(src) : REG_NONE)
/* internal */
MachineCode *psyco_compute_cc(CompilerState *state, MachineCode *code,
                              Register reserved);

#define LOAD_REG_FROM_CONDITION(reg, condition) SET_R_CC(reg, condition)

#define NEED_FREE_REG_COND(targ, cond)                                        \
    do {                                                                      \
        targ = state->last_used_reg;                                          \
        if (!(cond) || REG_NUMBER(state, targ) != NULL) {                     \
            do {                                                              \
                targ = NEXT_FREE_REG();                                       \
            } while (!(cond));                                                \
            NEED_REGISTER(targ);                                              \
        }                                                                     \
    } while (0)

/* like NEED_REGISTER but 'targ' is an output argument which will
   receive the number of a now-free register */
#define NEED_FREE_REG(targ) NEED_FREE_REG_COND(targ, 1)
#define IS_BYTE_REG(reg) (1) /* all registers are byte registers */
#define NEED_FREE_BYTE_REG(targ, resrv1, resrv2)                              \
    do {                                                                      \
        NEED_FREE_REG_COND(targ, targ != (resrv1) && targ != (resrv2));       \
        PUSH_CC();                                                            \
        XOR_R_R(targ, targ); /* need to zero before use */                    \
        POP_CC();                                                             \
    } while (0)

/* make sure that the register 'reg' will not
   be returned by the next call to NEED_FREE_REG() */
#define DELAY_USE_OF(reg)                                                     \
    do {                                                                      \
        if (RegistersLoop[(int)state->last_used_reg] == (reg))                \
            state->last_used_reg = (reg);                                     \
        if (state->last_used_reg == (reg))                                    \
            NEXT_FREE_REG();                                                  \
    } while (0)

/* the same for two registers */
#define DELAY_USE_OF_2(reg1, reg2)                                            \
    do {                                                                      \
        DELAY_USE_OF(reg1);                                                   \
        DELAY_USE_OF(reg2);                                                   \
        DELAY_USE_OF(reg1);                                                   \
    } while (0)

/* the same if the given source is run-time and in a register */
#define DONT_OVERWRITE_SOURCE(src)                                            \
    do {                                                                      \
        if (is_runtime_with_reg(src))                                         \
            DELAY_USE_OF(RSOURCE_REG(src));                                   \
    } while (0)

/*****************************************************************/
/***   Value restoring                                       ***/

#define RUNTIME_VALUE_FROM_STACK_TO_REG(v, r)                                 \
    do {                                                                      \
        LOAD_REG_FROM_EBP_BASE(r, RUNTIME_STACK(v));                          \
        REG_NUMBER(state, r) = (v);                                           \
        SET_RUNTIME_REG_TO(v, r);                                             \
    } while (0)

/* ensure that a run-time value is in a register */
#define RUNTIME_VALUE_IN_REG(value)                                           \
    do {                                                                      \
        if (RUNTIME_REG_IS_NONE(value)) {                                     \
            /* reload the value from the stack */                             \
            Register _reg;                                                    \
            long _stack;                                                      \
            NEED_FREE_REG(_reg);                                              \
            REG_NUMBER(state, _reg) = (value);                                \
            _stack = RUNTIME_STACK(value);                                    \
            SET_RUNTIME_REG_TO(value, _reg);                                  \
            LOAD_REG_FROM_EBP_BASE(_reg, _stack);                             \
        }                                                                     \
    } while (0)

#define RUNTIME_VALUE_IN_BYTE_REG(value, resrv1, resrv2)                      \
    do {                                                                      \
        Register _current_reg = RUNTIME_REG(value);                           \
        if (!IS_BYTE_REG(_current_reg)) {                                     \
            Register _reg;                                                    \
            NEED_FREE_BYTE_REG(_reg, resrv1, resrv2);                         \
            if (_current_reg != REG_NONE)                                     \
                REG_NUMBER(state, _current_reg) = NULL;                       \
            REG_NUMBER(state, _reg) = (value);                                \
            LOAD_REG_FROM_RT((value)->source, _reg);                          \
            SET_RUNTIME_REG_TO(value, _reg);                                  \
        }                                                                     \
    } while (0)

/* load register 'dst' from the given non-virtual source value */
#define LOAD_REG_FROM(source, dst)                                            \
    do {                                                                      \
        if (((source) & CompileTime) != 0) {                                  \
            LOAD_REG_FROM_IMMED(dst, KSOURCE_SOURCE(source)->value);          \
        }                                                                     \
        else if (RSOURCE_REG(source) != dst) {                                \
            LOAD_REG_FROM_RT(source, dst);                                    \
        }                                                                     \
    } while (0)

/*****************************************************************/
/***   conditional jumps                                       ***/

#define JUMP_TO(addr)                                                         \
    do {                                                                      \
        le_trace_jump((MachineCode *)(code), (MachineCode *)(addr));          \
        *code++ = 0xE9; /* JMP rel32 */                                       \
        memcpy(code, &(int32_t){(int32_t)((addr) - (code + 4))},              \
               sizeof(int32_t));                                              \
        code += 4;                                                            \
    } while (0)

/* the int32 at 'at', which needn't be aligned */
static inline int32_t
read_int32(const MachineCode *at)
{
    int32_t value;
    memcpy(&value, at, sizeof(value));
    return value;
}

#define IS_A_JUMP(code, targetaddr)                                           \
    (code[0] == (MachineCode)0xE9 &&                                          \
     (targetaddr = code + 5 + read_int32(code + 1), 1))

#define IS_A_SINGLE_JUMP(code, codeend, targetaddr)                           \
    ((codeend) - (code) == SIZE_OF_FAR_JUMP && IS_A_JUMP(code, targetaddr))

#define FAR_COND_JUMP_TO(addr, condition)                                     \
    do {                                                                      \
        CAPTURE_CODE_LOCATION                                                 \
        *code++ = 0x0F;                                                       \
        *code++ = 0x80 | (MachineCode)(condition);                            \
        memcpy(code, &(int32_t){(int32_t)((addr) - (code + 4))},              \
               sizeof(int32_t));                                              \
        code += 4;                                                            \
        le_trace_jump_cond((MachineCode *)(location), (MachineCode *)(code),  \
                           (MachineCode *)(addr));                            \
    } while (0)

#define CHANGE_JUMP_TO(addr)                                                  \
    do {                                                                      \
        le_trace_jump_cond_update((MachineCode *)(code - 6),                  \
                                  (MachineCode *)(code),                      \
                                  (MachineCode *)(addr));                     \
        memcpy(code - 4, &(int32_t){(int32_t)((addr) - code)},                \
               sizeof(int32_t));                                              \
    } while (0)

#define SIZE_OF_FAR_JUMP 5
#define MAXIMUM_SIZE_OF_FAR_JUMP SIZE_OF_FAR_JUMP
#define SIZE_OF_SHORT_CONDITIONAL_JUMP 2    /* Jcond rel8 */
#define RANGE_OF_SHORT_CONDITIONAL_JUMP 127 /* max. positive offset */

#define BEGIN_SHORT_JUMP(id)                                                  \
    code[0] = 0xEB;                                                           \
    code += 2;                                                                \
    MachineCode *_short_jump_op_end_##id = code;                              \
    int _conditional_##id = 0;                                                \
    do {                                                                      \
    } while (0)
#define BEGIN_SHORT_COND_JUMP(id, condition)                                  \
    code[0] = 0x70 | (condition);                                             \
    code += SIZE_OF_SHORT_CONDITIONAL_JUMP;                                   \
    MachineCode *_short_jump_op_end_##id = code;                              \
    int _conditional_##id = 1;                                                \
    do {                                                                      \
    } while (0)
#define END_SHORT_JUMP(id)                                                    \
    do {                                                                      \
        long _jump_amount = (long)code - (long)_short_jump_op_end_##id;       \
        extra_assert(-128 <= _jump_amount && _jump_amount < 128);             \
        if (_conditional_##id) {                                              \
            le_trace_jump_cond((MachineCode *)(_short_jump_op_end_##id - 2),  \
                               (MachineCode *)(_short_jump_op_end_##id),      \
                               (MachineCode *)(code));                        \
        }                                                                     \
        else {                                                                \
            le_trace_jump((MachineCode *)(_short_jump_op_end_##id - 2),       \
                          (MachineCode *)(code));                             \
        }                                                                     \
        *(_short_jump_op_end_##id - 1) = (MachineCode)_jump_amount;           \
    } while (0)

#define BEGIN_REVERSE_SHORT_JUMP(id)                                          \
    MachineCode *_reverse_short_jump_target_##id = code;
#define END_REVERSE_SHORT_COND_JUMP(id, cond)                                 \
    do {                                                                      \
        long _jump_amount =                                                   \
            (long)_reverse_short_jump_target_##id - (long)code - 2;           \
        extra_assert(-128 <= _jump_amount && _jump_amount < 128);             \
        code[0] = 0x70 | (cond);                                              \
        code[1] = _jump_amount;                                               \
        le_trace_jump_cond((MachineCode *)(code), (MachineCode *)(code + 2),  \
                           (MachineCode *)(_reverse_short_jump_target_##id)); \
        code += 2;                                                            \
    } while (0)

#define SHORT_COND_JUMP_TO(addr, condition)                                   \
    do {                                                                      \
        long _ofs = (addr) - (code + 2);                                      \
        extra_assert(-128 <= _ofs && _ofs < 128);                             \
        code[0] = 0x70 | (MachineCode)(condition);                            \
        code[1] = (MachineCode)_ofs;                                          \
        le_trace_jump_cond((MachineCode *)(code), (MachineCode *)(code + 2),  \
                           (MachineCode *)(addr));                            \
        code += 2;                                                            \
    } while (0)

/* correct the stack pointer */
#define STACK_CORRECTION(stack_correction)                                    \
    do {                                                                      \
        if ((stack_correction) != 0) {                                        \
            if (FITS_IN_8BITS(stack_correction)) {                            \
                SUB_R_I8(REG_X64_RSP, (stack_correction));                    \
            }                                                                 \
            else {                                                            \
                SUB_R_I32(REG_X64_RSP, (stack_correction));                   \
            }                                                                 \
        }                                                                     \
    } while (0)

/* convenience macros */
#define COPY_IN_REG(value, reg)                                               \
    do {                                                                      \
        NEED_FREE_REG(reg);                                                   \
        if (((value)->source & (TimeMask | RunTime_StackMask)) ==             \
            (RunTime | RunTime_StackNone)) {                                  \
            Register _reg2 = reg;                                             \
            reg = RUNTIME_REG(value);                                         \
            extra_assert(reg != _reg2);                                       \
            MOV_R_R(_reg2, reg);                                              \
            SET_RUNTIME_REG_TO(value, _reg2);                                 \
            REG_NUMBER(state, _reg2) = value;                                 \
            REG_NUMBER(state, reg) = NULL;                                    \
        }                                                                     \
        else {                                                                \
            LOAD_REG_FROM(value->source, reg);                                \
        }                                                                     \
    } while (0)

#define ALIGN_PAD_CODE_PTR()                                                  \
    do {                                                                      \
        if ((((long)code) & 15) > 8) /* directive .p2align 4,,7 of 'as' */    \
            code = (MachineCode *)((((long)code) & ~15) + 16);                \
    } while (0)

#define ALIGN_WITH_BYTE(byte)                                                 \
    do {                                                                      \
        if ((((long)code) & 15) > 8) /* directive .p2align 4,,7 of 'as' */    \
            do {                                                              \
                *code++ = byte;                                               \
            } while ((((long)code) & 15) != 0);                               \
    } while (0)

/* XXX in the GNU 'as' padding is more subtle: it inserts only one or two
     instructions that do nothing but take more space than a single NOP */
#define ALIGN_WITH_NOP() ALIGN_WITH_BYTE(0x90)

#if ALL_CHECKS
#define ALIGN_NO_FILL() ALIGN_WITH_BYTE(0xCC) /* INT 03  (debugging) */
#else
#define ALIGN_NO_FILL() ALIGN_PAD_CODE_PTR()
#endif

#endif /* _IENCODING_H */
