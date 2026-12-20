/***************************************************************/
/***                 Reading Python bytecode                 ***/
/***************************************************************/

#ifndef _BYTECODE_H
#define _BYTECODE_H

#include "psyco.h"
#include <opcode.h>

#define Py_BUILD_CORE
#include <internal/pycore_opcode_metadata.h>
#undef Py_BUILD_CORE

/* The code unit size in bytes. All positions are in bytes too. */
#define CODE_UNIT 2

/* COMPARE_OP's oparg has the comparison (Py_LT and so on) in its high bits,
   and a flag that asks for the result as a bool */
#define COMPARE_OP_SHIFT 5
#define COMPARE_OP_TO_BOOL 16

typedef struct {
    int opcode;
    int oparg;
    int next; /* position of the next instruction */
} Instruction;

/* The bytecode as it was compiled, not as the interpreter has specialised it.
   PyCode_GetCode() keeps it in the code object, so we don't need a
   reference */
static inline const unsigned char *
get_bytecode(PyCodeObject *co)
{
    PyObject *bytecode = PyCode_GetCode(co);
    if (bytecode == NULL) {
        OUT_OF_MEMORY();
    }
    Py_DECREF(bytecode);
    return (const unsigned char *)PyBytes_AS_STRING(bytecode);
}

static inline int
get_bytecode_size(PyCodeObject *co)
{
    return Py_SIZE(co) * CODE_UNIT;
}

/* Read the instruction at 'pos', including any EXTENDED_ARG before it and
   the interpreter's cache space after it */
static inline Instruction
read_instruction(const unsigned char *bytecode, int pos)
{
    Instruction instr;
    instr.opcode = bytecode[pos];
    instr.oparg = bytecode[pos + 1];
    while (instr.opcode == EXTENDED_ARG) {
        pos += CODE_UNIT;
        instr.opcode = bytecode[pos];
        instr.oparg = instr.oparg << 8 | bytecode[pos + 1];
    }
    instr.next = pos + CODE_UNIT * (1 + _PyOpcode_Caches[instr.opcode]);
    return instr;
}

/* The position a jump instruction jumps to */
static inline int
jump_target(Instruction instr)
{
    int distance = instr.oparg * CODE_UNIT;
    if (instr.opcode == JUMP_BACKWARD) {
        return instr.next - distance;
    }
    return instr.next + distance;
}

#endif /* _BYTECODE_H */
