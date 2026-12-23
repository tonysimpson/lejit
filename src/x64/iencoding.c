
#include "iencoding.h"
#include <ffi.h>
#include "../Python/pycompiler.h"
#include "../cf_flags.h"
#include "../codegen.h"
#include "../codemanager.h"
#include "../dispatcher.h"
#include "../vcompiler.h"
#include "ipyencoding.h"
#include "../Objects/ptupleobject.h"

Register RegistersLoop[REG_TOTAL] = {
    /* RAX > */ REG_NONE,
    /* RCX > */ REG_NONE,
    /* RDX > */ REG_NONE,
    /* RBX > */ REG_X64_R12,
    /* RSP > */ REG_NONE,
    /* RBP > */ REG_NONE,
    /* RSI > */ REG_NONE,
    /* RDI > */ REG_NONE,
    /* R8  > */ REG_NONE,
    /* R9  > */ REG_NONE,
    /* R10 > */ REG_NONE,
    /* R11 > */ REG_NONE,
    /* R12 > */ REG_LOOP_START,
    /* R13 > */ REG_X64_R14,
    /* R14 > */ REG_X64_R15,
    /* R15 > */ REG_X64_RBX};

void *
psyco_call_code_builder(CompilerState *state, void *fn, int restore,
                        RunTimeSource extraarg, size_t block_size)
{
    MachineCode *block_start;

    BEGIN_CODE
    BEGIN_SHORT_JUMP(0);
    block_start = (MachineCode *)(((long)code + 7) & (~7)); /* alignment */
    code = block_start;
    code += block_size;
    END_SHORT_JUMP(0);
    PUSH_R(REG_FUNCTIONS_RETURN);
    /* XXX tony: Need to preserve RAX because we can be here from
    run_time_result_check and we don't decided to put RAX in a compiler
    tracked location until run_time_result. */
    psyco_inc_stackdepth(state);
    BEGIN_CALL(extraarg != SOURCE_DUMMY ? 2 : 1);
    if (extraarg != SOURCE_DUMMY) {
        CALL_SET_ARG_FROM_RT(extraarg, 1);
    }
    CALL_SET_ARG_IMMED(block_start, 0);
    END_CALL_I(fn);
    MOV_R_R(REG_TRANSIENT_1, REG_FUNCTIONS_RETURN);
    POP_R(REG_FUNCTIONS_RETURN); /* Restore RAX */
    psyco_dec_stackdepth(state);
    JMP_R(REG_TRANSIENT_1);
    END_CODE
    return (void *)block_start;
}

/* the bits a result of -1 has in RAX */
static long
minus_1_bits(int flags)
{
    union {
        double d;
        long l;
    } result;
    if ((flags & CfReturnTypeMask) == CfReturnTypeDouble) {
        result.d = -1.0;
    }
    else {
        result.l = -1;
    }
    return result.l;
}

static Value *
compile_time_check(CompilerState *state, long result, int flags)
{
    switch (flags & CfPyErrMask) {
    case CfPyErrDontCheck:
        break;
    case CfPyErrIfNull:
        if (result == 0) {
            goto error;
        }
        break;
    case CfPyErrIfNonNull:
        if (result != 0) {
            goto error;
        }
        break;
    case CfPyErrIfNeg:
        if (result < 0) {
            goto error;
        }
        break;
    case CfPyErrIfMinus1:
        if (result == -1) {
            goto error;
        }
        break;
    case CfPyErrCheckMinus1:
        if (result == minus_1_bits(flags) && PyErr_Occurred()) {
            goto error;
        }
        break;
    case CfPyErrCheckNeg:
        if (result < 0 && PyErr_Occurred()) {
            goto error;
        }
        break;
    case CfPyErrNotImplemented:
        if ((PyObject *)result == Py_NotImplemented) {
            Py_DECREF(Py_NotImplemented);
            return Value_NotImplemented();
        }
        if (result == 0) {
            goto error;
        }
        break;
    case CfPyErrIterNext:
        abort(); /* How can an iterator be pure */
    case CfPyErrAlways:
        goto error;
    default:
        abort(); /* Unhandled */
    }
    return VALUE_OK;
error:
    psyco_virtualize_exception(state);
    return NULL;
}

static long
var_call(void *c_function, int flags, int arg_count, char argtags[],
         long args[])
{
    ffi_type *call_args[arg_count];
    ffi_type *rtype;
    void *call_values[arg_count];
    long result;
    ffi_cif cif;
    int i;
    for (i = 0; i < arg_count; i++) {
        switch (argtags[i]) {
        case 'l':
            call_args[i] = &ffi_type_slong;
            call_values[i] = &args[i];
            break;
        case 'D':
            call_args[i] = &ffi_type_double;
            call_values[i] = &args[i];
            break;
        default:
            printf("var_call: unsupported '%c'\n", argtags[i]);
            abort();
        }
    }
    if (flags & CfReturnUnsigned) {
        if ((flags & CfReturnTypeMask) == CfReturnTypeInt) {
            rtype = &ffi_type_uint;
        }
        else if ((flags & CfReturnTypeMask) == CfReturnTypeLong) {
            rtype = &ffi_type_ulong;
        }
        else {
            printf("var_call: unsupported unsigned return type\n");
            abort();
        }
    }
    else {
        if ((flags & CfReturnTypeMask) == CfReturnTypeInt) {
            rtype = &ffi_type_sint;
        }
        else if ((flags & CfReturnTypeMask) == CfReturnTypeLong) {
            rtype = &ffi_type_slong;
        }
        else if ((flags & CfReturnTypeMask) == CfReturnTypeDouble) {
            rtype = &ffi_type_double;
        }
        else if ((flags & CfReturnTypeMask) == CfReturnTypeNative) {
            rtype = &ffi_type_slong;
        }
        else if ((flags & CfReturnTypeMask) == CfReturnTypePtr) {
            rtype = &ffi_type_pointer;
        }
        else if ((flags & CfReturnTypeMask) == CfReturnTypeVoid) {
            rtype = &ffi_type_void;
        }
        else {
            printf("var_call: unsupported signed return type\n");
            abort();
        }
    }
    if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, arg_count, rtype, call_args) ==
        FFI_OK) {
        ffi_call(&cif, c_function, &result, call_values);
    }
    else {
        printf("var_call: ffi error\n");
        abort();
    }
    return result;
}

Value *
compile_time_call(CompilerState *state, void *c_function, int flags,
                  int arg_count, char argtags[], long args[])
{
    Value *vresult;
    long result;

    result = var_call(c_function, flags, arg_count, argtags, args);
    vresult = compile_time_check(state, result, flags);
    if (vresult != VALUE_OK) {
        /* error */
        return vresult;
    }
    if (flags & CfNoReturnValue) {
        if (flags & CfNewRef) {
            Py_DECREF((PyObject *)result);
        }
        return VALUE_OK;
    }
    else if (flags & CfNewRef) {
        return Value_New(CompileTime_NewSk(sk_new(result, SkFlagPyObj)));
    }
    else {
        return Value_New(CompileTime_New(result));
    }
}

static Value *
run_time_result_check(CompilerState *state, int flags)
{
    Condition error_condition;
#define CMP_RETURN_MINUS_1()                                                  \
    do {                                                                      \
        BEGIN_CODE                                                            \
        if ((flags & CfReturnTypeMask) == CfReturnTypeInt) {                  \
            CMP_I8_DR(-1, REG_X64_RAX);                                       \
        }                                                                     \
        else {                                                                \
            CMP_I_R(minus_1_bits(flags), REG_X64_RAX);                        \
        }                                                                     \
        END_CODE                                                              \
    } while (0)
#define TEST_RETURN()                                                         \
    do {                                                                      \
        BEGIN_CODE                                                            \
        if ((flags & CfReturnTypeMask) == CfReturnTypeInt) {                  \
            TEST_DR_DR(REG_X64_RAX, REG_X64_RAX);                             \
        }                                                                     \
        else {                                                                \
            TEST_R_R(REG_X64_RAX, REG_X64_RAX);                               \
        }                                                                     \
        END_CODE                                                              \
    } while (0)
    switch (flags & CfPyErrMask) {
    case CfPyErrDontCheck:
        break;
    case CfPyErrIfNull: /* a return == 0 (or NULL) means an error */
        TEST_RETURN();
        error_condition = CC_E;
        goto test_condition;
    case CfPyErrIfNonNull: /* a return != 0 means an error */
        TEST_RETURN();
        error_condition = CC_NE;
        goto test_condition;
    case CfPyErrIfNeg: /* a return < 0 means an error */
        TEST_RETURN();
        error_condition = CC_S;
        goto test_condition;
    case CfPyErrIfMinus1: /* only -1 means an error */
        CMP_RETURN_MINUS_1();
        error_condition = CC_E;
        goto test_condition;
    case CfPyErrCheckMinus1: /* use PyErr_Occurred() if return is -1 */
        CMP_RETURN_MINUS_1();
        error_condition = CC_E;
        goto test_condition_and_pyerr_occured;
    case CfPyErrCheckNeg: /* use PyErr_Occurred() if return is < 0 */
        TEST_RETURN();
        error_condition = CC_S;
        goto test_condition_and_pyerr_occured;
    case CfPyErrNotImplemented: /* test for a Py_NotImplemented result */
        BEGIN_CODE
        CMP_I_R((long)Py_NotImplemented, REG_FUNCTIONS_RETURN);
        END_CODE
        if (runtime_condition_f(state, CC_E)) {
            BEGIN_CODE
            DEC_OB_REFCNT(REG_FUNCTIONS_RETURN);
            END_CODE
            return Value_NotImplemented();
        }
        TEST_RETURN();
        error_condition = CC_E;
        goto test_condition;
    case CfPyErrIterNext: /* specially for tp_iternext slots */
        TEST_RETURN();
        error_condition = CC_E;
        if (!runtime_condition_f(state, error_condition)) {
            break; /* PyObject* not NULL so OK */
        }
        if (runtime_condition_f(state, PsycoErr_Occurred(state))) {
            goto error;
        }
        /* NULL result with no error set; it is the end of the
           iteration. Raise a virtual StopIteration. */
        Exception_SetArgs(state, PyExc_StopIteration, PsycoTuple_New(0, NULL));
        return NULL;
    case CfPyErrAlways: /* always set an exception */
        goto error;
    default:
        abort(); /* unhandled */
    }
    return VALUE_OK;
test_condition_and_pyerr_occured:
    if (!runtime_condition_f(state, error_condition)) {
        return VALUE_OK;
    }
    error_condition = PsycoErr_Occurred(state);
test_condition:
    if (!runtime_condition_f(state, error_condition)) {
        return VALUE_OK;
    }
error:
    Exception_Raise(state, Value_New(VirtualTime_New(&ERtPython)), NULL);
    return NULL;
}
#undef FORGET_REF

/* run-time Value creation */
static inline Value *
new_runtime_value(CompilerState *state, Register reg, bool ref, bool nonneg)
{
    Value *value = Value_New(RunTime_New(reg, ref, nonneg));
    REG_NUMBER(state, reg) = value;
    return value;
}

static Value *
run_time_result(CompilerState *state, int flags)
{
    Register reg;
    BEGIN_CODE
    NEED_FREE_REG(reg);
    if ((flags & CfReturnTypeMask) == CfReturnTypeInt) {
        if (flags & CfReturnUnsigned) {
            MOVZX_QR_DR(reg, REG_X64_RAX); /* mov unsigned (zero extended) from
                                              EAX to reg */
        }
        else {
            MOVSX_QR_DR(
                reg,
                REG_X64_RAX); /* mov signed (sign extended) from EAX to reg */
        }
    }
    else {
        MOV_R_R(reg, REG_X64_RAX);
    }
    END_CODE
    return new_runtime_value(state, reg, flags & CfNewRef,
                             flags & CfNotNegative);
}

/* writes the value of 'source', run-time or compile-time, at 'position' in
   the stack */
static MachineCode *
write_to_stack(CompilerState *state, MachineCode *code, Source source,
               int position)
{
    if (is_compiletime(source)) {
        MOV_O_I(REG_X64_RSP, STACK_POS_OFFSET(position),
                CompileTime_Get(source)->value);
    }
    else if (RSOURCE_REG_IS_NONE(source)) {
        MOV_R_O(REG_TRANSIENT_1, REG_X64_RSP,
                STACK_POS_OFFSET(RSOURCE_STACK(source)));
        MOV_O_R(REG_X64_RSP, STACK_POS_OFFSET(position), REG_TRANSIENT_1);
    }
    else {
        MOV_O_R(REG_X64_RSP, STACK_POS_OFFSET(position), getreg(source));
    }
    return code;
}

/* makes room in the code buffer partway through an instruction's code, for
   code that can be long: a long input array writes a word for each item.
   What's left of the instruction gets BUFFER_MARGIN, as each instruction
   does at its start (pycompiler.c). */
static MachineCode *
code_room(CompilerState *state, MachineCode *code)
{
    if (state->codelimit - code < BUFFER_MARGIN) {
        state->code = code;
        le_trace_end_code(state);
        CompilerState_EmergencyCodeRoom(state);
        le_trace_begin_code(state);
        code = state->code;
    }
    return code;
}

Value *
run_time_call(CompilerState *state, void *c_function, int flags, int arg_count,
              char argtags[], long args[], int total_output_array_size)
{
    int stackbase, i, double_arg_count, double_arg_i, int_arg_i;
    int input_array_position[arg_count];
    Value *vresult;
    BEGIN_CODE
    NEED_CC();
    code = store_register_locals(state, code);
    stackbase = state->stack_depth;
    state->stack_depth += total_output_array_size;
    STACK_CORRECTION(total_output_array_size);
    /* write the input arrays, while all the registers still hold their
       values */
    for (i = 0; i < arg_count; i++) {
        if (argtags[i] == 'i') {
            ValueArray *array = (ValueArray *)args[i];
            int j = array->count;
            while (j > 0) {
                stackbase += sizeof(long);
                code = write_to_stack(state, code, array->items[--j]->source,
                                      stackbase);
                code = code_room(state, code);
            }
            /* now the position of the first item */
            input_array_position[i] = stackbase;
        }
    }
    for (i = 0, double_arg_count = 0; i < arg_count; i++) {
        if (argtags[i] == 'd' || argtags[i] == 'D') {
            double_arg_count++;
        }
    }
    extra_assert(double_arg_count <= arg_count);
    extra_assert(double_arg_count <= 8); /* XMM0 to XMM7 */
    BEGIN_CALL(arg_count - double_arg_count);
    /* doubles and other arguments are numbered separately */
    double_arg_i = double_arg_count - 1;
    int_arg_i = arg_count - double_arg_count - 1;
    for (i = arg_count; i--;) {
        switch (argtags[i]) {
        case 'v':
            CALL_SET_ARG_FROM_RT(((Value *)args[i])->source, int_arg_i);
            int_arg_i--;
            break;
        case 'r':
            CALL_SET_ARG_FROM_STACK_REF(args[i], int_arg_i);
            int_arg_i--;
            break;
        case 'o':
        case 'O': {
            ValueArray *array = (ValueArray *)args[i];
            bool with_reference = (argtags[i] == 'O');
            int j = array->count;
            while (j > 0) {
                stackbase += sizeof(long);
                array->items[--j] = Value_New(
                    RunTime_NewStack(stackbase, with_reference, false));
            }
            if (array->count == 0) {
                CALL_SET_ARG_IMMED(0, int_arg_i);
            }
            else {
                CALL_SET_ARG_FROM_STACK_REF(array->items[0]->source,
                                            int_arg_i);
            }
            int_arg_i--;
            break;
        }
        case 'i':
            if (((ValueArray *)args[i])->count == 0) {
                CALL_SET_ARG_IMMED(0, int_arg_i);
            }
            else {
                CALL_SET_ARG_FROM_STACK_REF(
                    RunTime_NewStack(input_array_position[i], false, false),
                    int_arg_i);
            }
            int_arg_i--;
            break;
        case 'd':
            CALL_SET_ARG_FROM_RT_DOUBLE(((Value *)args[i])->source,
                                        double_arg_i);
            double_arg_i--;
            break;
        case 'D':
            CALL_SET_ARG_IMMED_DOUBLE(args[i], double_arg_i);
            double_arg_i--;
            break;
        case 'l':
            CALL_SET_ARG_IMMED(args[i], int_arg_i);
            int_arg_i--;
            break;
        default:
            printf("var_call: unsupported '%c'\n", argtags[i]);
            abort();
        }
    }
    END_CALL_I(c_function);
    if ((flags & CfReturnTypeMask) == CfReturnTypeDouble) {
        /* RAX is preserved by run_time_result_check, XMM0 isn't */
        MOVQ_QR_XMM(REG_X64_RAX, REG_X64_XMM0);
    }
    END_CODE
    vresult = run_time_result_check(state, flags);
    if (vresult != VALUE_OK) {
        return vresult;
    }
    if (flags & CfNoReturnValue) {
        if (flags & CfNewRef) {
            BEGIN_CODE
            DEC_OB_REFCNT(REG_X64_RAX);
            END_CODE
        }
        return VALUE_OK;
    }
    return run_time_result(state, flags);
}

Value *
psyco_call_psyco(CompilerState *state, CodeBufferObject *codebuf,
                 Source argsources[], int argcount)
{
    /* this is a simplified version of psyco_generic_call() which
        assumes Psyco's calling convention instead of the C's. */
    int i;
    bool ccflags;
    int initial_stack_depth;
    int stack_correction;
    Value *vresult;

    BEGIN_CODE
    /* cannot use NEED_CC(): it might clobber one of the registers
       mentioned in argsources */
    ccflags = HAS_CCREG(state);
    if (ccflags) {
        PUSH_CC();
    }

    /* PUSH RTs with reg set, where the call's record finds them */
    RegisterCopies copies;
    for (i = 0; i < REG_TOTAL; i++) {
        Value *content = REG_NUMBER(state, i);
        copies.at[i] = RUNTIME_STACK_NONE;
        if (content != NULL) {
            PUSH_R(i);
            psyco_inc_stackdepth(state);
            copies.at[i] = state->stack_depth;
        }
    }

    /* add 16 byte aligned stack */
    do {
        stack_correction = alignment_padding(argcount * (int)sizeof(long) +
                                             STACK_DEPTH_SINCE_CALL());
        STACK_CORRECTION(stack_correction);
        state->stack_depth += stack_correction;
    } while (0);

    initial_stack_depth = state->stack_depth;
    /* We assume that compiler register state is not changed by the call macros
     */
    /* note that we are not using C calling convention here */
    for (i = 0; i < argcount; i++) {
        Source source = argsources[i];
        if (RSOURCE_REG_IS_NONE(source)) {
            extra_assert(getstack(source) != RUNTIME_STACK_NONE);
            PUSH_O(REG_X64_RSP, STACK_POS_OFFSET(RSOURCE_STACK(source)));
        }
        else {
            PUSH_R(getreg(source));
        }
        psyco_inc_stackdepth(state);
    }
    state->stack_depth += stack_correction;

    CALL_I(codebuf->codestart);
    code = write_call_record(state, code,
                             STACK_DEPTH_SINCE_CALL() - (int)sizeof(long),
                             &copies, NULL);
    /* psyco callees remove args :| */
    state->stack_depth = initial_stack_depth;
    /* remove stack correction */
    STACK_CORRECTION(-stack_correction);
    state->stack_depth -= stack_correction;
    /* POP RTs with reg set */
    for (i = REG_TOTAL - 1; i >= 0; i--) {
        Value *content = REG_NUMBER(state, i);
        if (content != NULL) {
            POP_R(i);
            psyco_dec_stackdepth(state);
        }
    }

    if (ccflags) {
        POP_CC();
    }

    END_CODE
    vresult = run_time_result_check(state, CfCommonNewRefPyObject);
    if (vresult != VALUE_OK) {
        return vresult;
    }
    return run_time_result(state, CfCommonNewRefPyObject);
}

Value *
machine_call_compiled(CompilerState *state, Value *target, Value **args,
                      int count, Value *callee_frame)
{
    BEGIN_CODE
    NEED_CC();
    for (Register reg = 0; reg < REG_TOTAL; reg++) {
        NEED_REGISTER(reg);
    }
    /* the arguments end 16-byte aligned, as the entry glue leaves them */
    int alignment = alignment_padding(STACK_DEPTH_SINCE_CALL() +
                                      count * (int)sizeof(long));
    STACK_CORRECTION(alignment);
    state->stack_depth += alignment;
    int depth_before_arguments = state->stack_depth;
    for (int i = count; i--;) {
        Source source = args[i]->source;
        if (is_compiletime(source)) {
            MOV_R_I(REG_TRANSIENT_1, CompileTime_Get(source)->value);
            PUSH_R(REG_TRANSIENT_1);
        }
        else {
            extra_assert(is_runtime(source));
            PUSH_O(REG_X64_RSP, STACK_POS_OFFSET(getstack(source)));
        }
        psyco_inc_stackdepth(state);
    }
    MOV_R_O(REG_TRANSIENT_1, REG_X64_RSP,
            STACK_POS_OFFSET(getstack(target->source)));
    CALL_R(REG_TRANSIENT_1);
    code = write_call_record(state, code,
                             STACK_DEPTH_SINCE_CALL() - (int)sizeof(long),
                             NULL, callee_frame);
    state->stack_depth = depth_before_arguments;
    STACK_CORRECTION(-alignment);
    state->stack_depth -= alignment;
    END_CODE
    return run_time_result(state, CfReturnTypePtr);
}

/* internal, see NEED_CC() */
Condition cc_from_vsource(Source source); /* in codegen.c */

MachineCode *
psyco_compute_cc(CompilerState *state, MachineCode *code, Register reserved)
{
    int i;
    Value *v;
    Condition condition;
    Register reg;
    for (i = 0; i < 2; i++) {
        v = state->ccregs[i];
        if (v == NULL) {
            continue;
        }
        condition = cc_from_vsource(v->source);

        NEED_FREE_BYTE_REG(reg, reserved, REG_NONE);
        LOAD_REG_FROM_CONDITION(reg, condition);

        v->source = RunTime_New(reg, false, true);
        REG_NUMBER(state, reg) = v;
        state->ccregs[i] = NULL;
    }
    return code;
}

/*****************************************************************/
/***   Emit common instructions                                ***/

Value *
bininstrgrp(CompilerState *state, int group, bool ovf, bool nonneg, Value *v1,
            Value *v2)
{
    Register reg;
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(v1, reg);                      /* MOV reg, (v1) */
    COMMON_INSTR_FROM(group, reg, v2->source); /* XXX reg, (v2) */
    END_CODE
    if (ovf && runtime_condition_f(state, CC_O)) {
        return NULL; /* if overflow */
    }
    return new_runtime_value(state, reg, false, nonneg);
}

Value *
bint_add_i(CompilerState *state, Value *rt1, long value2, bool unsafe)
{
    Register reg, dst;
    extra_assert(is_runtime(rt1->source));
    BEGIN_CODE
    NEED_FREE_REG(dst);
    reg = getreg(rt1->source);
    if (reg == REG_NONE) {
        reg = dst;
        LOAD_REG_FROM(rt1->source, reg);
    }
    if ((value2 < -2147483648) || (value2 > 2147483647)) {
        MOV_R_I(REG_TRANSIENT_1, value2);
        ADD_R_R(REG_TRANSIENT_1, reg);
        MOV_R_R(dst, REG_TRANSIENT_1);
    }
    else {
        LOAD_REG_FROM_REG_PLUS_IMMED(dst, reg, value2);
    }
    END_CODE
    return new_runtime_value(
        state, dst, false, unsafe && value2 >= 0 && is_rtnonneg(rt1->source));
}

#define GENERIC_SHIFT_BY(rtmacro, nonneg)                                     \
    Register reg;                                                             \
    extra_assert(0 < counter && counter < LONG_BIT);                          \
    BEGIN_CODE                                                                \
    NEED_CC();                                                                \
    COPY_IN_REG(v1, reg);                                                     \
    rtmacro(reg, counter);                                                    \
    END_CODE                                                                  \
    return new_runtime_value(state, reg, false, nonneg)

Value *
bininstrshift(CompilerState *state, int group, bool nonneg, Value *v1,
              Value *v2)
{
    Register reg;
    BEGIN_CODE
    if (RSOURCE_REG(v2->source) != SHIFT_COUNTER) {
        NEED_REGISTER(SHIFT_COUNTER);
        LOAD_REG_FROM(v2->source, SHIFT_COUNTER);
    }
    NEED_CC_REG(SHIFT_COUNTER);
    DELAY_USE_OF(SHIFT_COUNTER);
    COPY_IN_REG(v1, reg);
    SHIFT_GENERICCL(reg, group); /* SHx reg, CL */
    END_CODE
    return new_runtime_value(state, reg, false, nonneg);
}

Value *
bint_lshift_i(CompilerState *state, Value *v1, int counter)
{
    GENERIC_SHIFT_BY(SHIFT_LEFT_BY, false);
}

Value *
bint_rshift_i(CompilerState *state, Value *v1, int counter)
{
    GENERIC_SHIFT_BY(SHIFT_SIGNED_RIGHT_BY, is_nonneg(v1->source));
}

Value *
bint_urshift_i(CompilerState *state, Value *v1, int counter)
{
    GENERIC_SHIFT_BY(SHIFT_RIGHT_BY, true);
}

Value *
bint_mul_i(CompilerState *state, Value *v1, long value2, bool ovf)
{
    Register reg;
    BEGIN_CODE
    NEED_CC();
    NEED_FREE_REG(reg);
    IMUL_IMMED_FROM_RT(v1->source, value2, reg);
    END_CODE
    if (ovf && runtime_condition_f(state, CC_O)) {
        return NULL;
    }
    return new_runtime_value(state, reg, false,
                             ovf && value2 >= 0 && is_rtnonneg(v1->source));
}

Value *
bininstrmul(CompilerState *state, bool ovf, bool nonneg, Value *v1, Value *v2)
{
    Register reg;
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(v1, reg);              /* MOV reg, (v1) */
    IMUL_REG_FROM_RT(v2->source, reg); /* IMUL reg, (v2) */
    END_CODE
    if (ovf && runtime_condition_f(state, CC_O)) {
        return NULL; /* if overflow */
    }
    return new_runtime_value(state, reg, false, nonneg);
}

Value *
unaryinstrgrp(CompilerState *state, int group, bool ovf, bool nonneg,
              Value *v1)
{
    Register reg;
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(v1, reg);           /* MOV reg, (v1) */
    UNARY_INSTR_ON_REG(group, reg); /* XXX reg       */
    END_CODE
    if (ovf && runtime_condition_f(state, CC_O)) {
        return NULL; /* if overflow */
    }
    return new_runtime_value(state, reg, false, nonneg);
}

/* XXX assumes RAX is free to trash */
Value *
unaryinstrabs(CompilerState *state, bool ovf, bool nonneg, Value *v1)
{
    Register reg;
    BEGIN_CODE
    NEED_CC();
    if (getreg(v1->source) == REG_NONE) {
        LOAD_REG_FROM_EBP_BASE(REG_X64_RAX, RUNTIME_STACK(v1));
    }
    else {
        MOV_R_R(REG_X64_RAX, getreg(v1->source));
    }
    NEED_FREE_REG_COND(reg, (reg != REG_X64_RAX && reg != REG_X64_RDX &&
                             reg != getreg(v1->source)));
    if (REG_NUMBER(state, REG_X64_RDX) != NULL) {
        MOV_R_R(reg, REG_X64_RDX);
    }
    /* ABS RAX */
    CQO();
    ADD_R_R(REG_X64_RAX, REG_X64_RDX);
    XOR_R_R(REG_X64_RAX, REG_X64_RDX);
    /*     */
    if (REG_NUMBER(state, REG_X64_RDX) != NULL) {
        MOV_R_R(REG_X64_RDX, reg);
    }
    MOV_R_R(reg, REG_X64_RAX);
    END_CODE
    /* if number is negative we overflowed */
    if (ovf && runtime_condition_f(state, CC_S)) {
        return NULL;
    }
    return new_runtime_value(state, reg, false, nonneg);
}

static const Condition direct_results[16] = {
    /*****   signed comparison      **/
    /* Py_LT: */ CC_L,
    /* Py_LE: */ CC_LE,
    /* Py_EQ: */ CC_E,
    /* Py_NE: */ CC_NE,
    /* Py_GT: */ CC_G,
    /* Py_GE: */ CC_GE,
    /* (6)    */ CC_ERROR,
    /* (7)    */ CC_ERROR,
    /*****  unsigned comparison     **/
    /* Py_LT: */ CC_uL,
    /* Py_LE: */ CC_uLE,
    /* Py_EQ: */ CC_E,
    /* Py_NE: */ CC_NE,
    /* Py_GT: */ CC_uG,
    /* Py_GE: */ CC_uGE,
    /* (14)   */ CC_ERROR,
    /* (15)   */ CC_ERROR};

Condition
bint_cmp_i(CompilerState *state, int base_py_op, Value *rt1, long immed2)
{
    BEGIN_CODE
    NEED_CC();
    COMPARE_IMMED_FROM_RT(rt1->source, immed2);
    END_CODE
    return direct_results[base_py_op];
}

Condition
bininstrcmp(CompilerState *state, int base_py_op, Value *v1, Value *v2)
{
    BEGIN_CODE
    NEED_CC();
    RUNTIME_VALUE_IN_REG(v1); /* CMP v1, v2 */
    COMMON_INSTR_FROM_RT(7, getreg(v1->source), v2->source);
    END_CODE
    return direct_results[base_py_op];
}

Value *
bininstrcond(CompilerState *state, Condition condition, long immed_true,
             long immed_false)
{
    Register reg;
    BEGIN_CODE
    NEED_FREE_REG(reg);
    LOAD_REG_FROM_IMMED(reg, immed_true);
    BEGIN_SHORT_COND_JUMP(1, condition);
    LOAD_REG_FROM_IMMED(reg, immed_false);
    END_SHORT_JUMP(1);
    END_CODE
    return new_runtime_value(state, reg, false,
                             immed_true >= 0 && immed_false >= 0);
}

Value *
make_runtime_copy(CompilerState *state, Value *v)
{
    Register reg;
    if (!Value_Compute(v, state)) {
        return NULL;
    }
    BEGIN_CODE
    NEED_FREE_REG(reg);
    LOAD_REG_FROM(v->source, reg);
    END_CODE
    return new_runtime_value(state, reg, false, is_nonneg(v->source));
}

#if 0
-- unused --
Value* integer_and_i(CompilerState* state, Value* v1, long value2)
     GENERIC_BINARY_INSTR_2(4, a & b,    /* AND */
			    value2>=0 || is_rtnonneg(v1->source))
#define GENERIC_BINARY_INSTR_2(group, c_code, nonneg)                         \
    {                                                                         \
        if (!Value_Compute(v1, state))                                        \
            return NULL;                                                      \
        if (is_compiletime(v1->source)) {                                     \
            long a = CompileTime_Get(v1->source)->value;                      \
            long b = value2;                                                  \
            long c = (c_code);                                                \
            return Value_New(CompileTime_New(c));                             \
        }                                                                     \
        else {                                                                \
            Register reg;                                                     \
            BEGIN_CODE                                                        \
            NEED_CC();                                                        \
            COPY_IN_REG(v1, reg);                   /* MOV reg, (v1) */       \
            COMMON_INSTR_IMMED(group, reg, value2); /* XXX reg, value2 */     \
            END_CODE                                                          \
            return new_runtime_value(state, reg, false, nonneg);              \
        }                                                                     \
    }
#endif
