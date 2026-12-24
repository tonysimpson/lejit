#include "ipyencoding.h"
#include "../Python/pyframe.h"
#include "../pycodegen.h"
#include "../codemanager.h"
#include "../eval_hook.h"

_Static_assert(_PY_EVAL_EVENTS_MASK == 0xff, "only checks the lowest byte");

Condition
eval_breaker_is_set(CompilerState *state)
{
    BEGIN_CODE
    NEED_CC();
    MOV_R_O(REG_TRANSIENT_1, REG_X64_RBP, TSTATE_OFFSET);
    CMP_I8_BO(0, REG_TRANSIENT_1, offsetof(PyThreadState, eval_breaker));
    END_CODE
    return CC_NE;
}

/* Loads in 'reg' the frame this code runs in, as iwalk.c:frame_of finds
   it: the run's frame if the entry glue called the code, else the frame
   just above the arguments of the direct call that called it */
static MachineCode *
load_own_frame(CompilerState *state, MachineCode *code, Register reg)
{
    extra_assert(!is_inlining(state));
    int return_address_at =
        STACK_POS_OFFSET(getstack(RETURN_ADDRESS()->source));
    int arguments_size = state->frame.co->co_argcount * (int)sizeof(long);
    MOV_R_O(reg, REG_X64_RSP, return_address_at);
    MOV_R_I(REG_TRANSIENT_1, (long)entry_return);
    CMP_R_R(REG_TRANSIENT_1, reg);
    BEGIN_SHORT_COND_JUMP(direct, CC_NE);
    MOV_R_O(reg, REG_X64_RBP, ENTRY_SAVED_FRAME);
    BEGIN_SHORT_JUMP(found);
    END_SHORT_JUMP(direct);
    LEA_R_O(reg, REG_X64_RSP,
            return_address_at + (int)sizeof(long) + arguments_size);
    END_SHORT_JUMP(found);
    return code;
}

Condition
frame_object_exists(CompilerState *state)
{
    Register frame;
    BEGIN_CODE
    NEED_CC();
    NEED_FREE_REG(frame);
    code = load_own_frame(state, code, frame);
    /* Only a frame that is set up counts, and it is set up if it is the
       current one. Otherwise its space holds old values. */
    MOV_R_O(REG_TRANSIENT_1, REG_X64_RBP, TSTATE_OFFSET);
    MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
            offsetof(PyThreadState, current_frame));
    CMP_R_R(REG_TRANSIENT_1, frame);
    BEGIN_SHORT_COND_JUMP(not_set_up, CC_NE);
    MOV_R_O(frame, frame, offsetof(_PyInterpreterFrame, frame_obj));
    BEGIN_SHORT_JUMP(found);
    END_SHORT_JUMP(not_set_up);
    XOR_R_R(frame, frame);
    END_SHORT_JUMP(found);
    TEST_R_R(frame, frame);
    END_CODE
    return CC_NE;
}

Condition
frame_is_current(CompilerState *state, int frame_position)
{
    BEGIN_CODE
    NEED_CC();
    MOV_R_O(REG_TRANSIENT_1, REG_X64_RBP, TSTATE_OFFSET);
    MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
            offsetof(PyThreadState, current_frame));
    LEA_R_O(REG_TRANSIENT_2, REG_X64_RSP, STACK_POS_OFFSET(frame_position));
    CMP_R_R(REG_TRANSIENT_1, REG_TRANSIENT_2);
    END_CODE
    return CC_E;
}

_Static_assert(sizeof(((PyThreadState *)NULL)->py_recursion_remaining) == 4,
               "adds to a 32-bit count");

void
count_call_returned(CompilerState *state)
{
    BEGIN_CODE
    NEED_CC();
    MOV_R_O(REG_TRANSIENT_1, REG_X64_RBP, TSTATE_OFFSET);
    LEA_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
            offsetof(PyThreadState, py_recursion_remaining));
    ADD_DA_I8(REG_TRANSIENT_1, 1);
    END_CODE
}

Value *
enter_compiled_inline(CompilerState *state, PyFunctionObject *function,
                      PyCodeObject *co, EntryPoint *entry_point)
{
    Register target;
    Value *result;
    BEGIN_CODE
    NEED_CC();
    NEED_FREE_REG(target);
    MOV_R_O(REG_TRANSIENT_1, REG_X64_RBP, TSTATE_OFFSET);
    /* can_run_compiled's quick check: nothing has changed since all was
       last clear, and the code has never had a tool of its own */
    MOV_R_O(REG_TRANSIENT_2, REG_TRANSIENT_1,
            offsetof(PyThreadState, eval_breaker));
    MOV_R_I(target, (long)&quiet_eval_breaker);
    CMP_R_A(REG_TRANSIENT_2, target);
    BEGIN_SHORT_COND_JUMP(not_quiet, CC_NE);
    MOV_R_I(target, (long)co);
    CMP_I8_O(0, target, offsetof(PyCodeObject, _co_monitoring));
    BEGIN_SHORT_COND_JUMP(monitored, CC_NE);
    /* the function's code is still the one this call was compiled for */
    MOV_R_I(REG_TRANSIENT_2, (long)function);
    MOV_R_O(REG_TRANSIENT_2, REG_TRANSIENT_2,
            offsetof(PyFunctionObject, func_code));
    CMP_R_R(target, REG_TRANSIENT_2);
    BEGIN_SHORT_COND_JUMP(other_code, CC_NE);
    /* C stack left, as _Py_EnterRecursiveCallTstate checks, so this
       stack pointer must be above the soft limit */
    MOV_R_O(REG_TRANSIENT_2, REG_TRANSIENT_1,
            offsetof(_PyThreadStateImpl, c_stack_soft_limit));
    CMP_R_R(REG_TRANSIENT_2, REG_X64_RSP);
    BEGIN_SHORT_COND_JUMP(no_stack, CC_B);
    /* the limit sys.setrecursionlimit sets isn't reached yet */
    LEA_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
            offsetof(PyThreadState, py_recursion_remaining));
    CMP_I8_DA(0, REG_TRANSIENT_1);
    BEGIN_SHORT_COND_JUMP(too_deep, CC_LE);
    /* the code is compiled */
    MOV_R_I(target, (long)entry_point);
    MOV_R_O(target, target, offsetof(EntryPoint, codebuf));
    TEST_R_R(target, target);
    BEGIN_SHORT_COND_JUMP(not_compiled, CC_E);
    /* then the call is entered, so it counts */
    MOV_R_O(target, target, offsetof(CodeBufferObject, codestart));
    SUB_DA_I8(REG_TRANSIENT_1, 1);
    BEGIN_SHORT_JUMP(entered);
    END_SHORT_JUMP(not_quiet);
    END_SHORT_JUMP(monitored);
    END_SHORT_JUMP(other_code);
    END_SHORT_JUMP(no_stack);
    END_SHORT_JUMP(too_deep);
    END_SHORT_JUMP(not_compiled);
    XOR_R_R(target, target);
    END_SHORT_JUMP(entered);
    END_CODE
    result = Value_New(RunTime_New(target, false, false));
    REG_NUMBER(state, target) = result;
    return result;
}

Value *
thread_exc_info(CompilerState *state)
{
    Register reg;
    Value *exc_info;
    BEGIN_CODE
    NEED_FREE_REG(reg);
    MOV_R_O(reg, REG_X64_RBP, TSTATE_OFFSET);
    MOV_R_O(reg, reg, offsetof(PyThreadState, exc_info));
    END_CODE
    exc_info = Value_New(RunTime_New(reg, false, false));
    REG_NUMBER(state, reg) = exc_info;
    return exc_info;
}

Value *
thread_state(CompilerState *state)
{
    Register reg;
    Value *tstate;
    BEGIN_CODE
    NEED_FREE_REG(reg);
    MOV_R_O(reg, REG_X64_RBP, TSTATE_OFFSET);
    END_CODE
    tstate = Value_New(RunTime_New(reg, false, false));
    REG_NUMBER(state, reg) = tstate;
    return tstate;
}

Condition
PsycoErr_Occurred(CompilerState *state)
{
    BEGIN_CODE
    NEED_CC();
    MOV_R_O(REG_TRANSIENT_1, REG_X64_RBP, TSTATE_OFFSET);
    CMP_I8_O(0, REG_TRANSIENT_1, offsetof(PyThreadState, current_exception));
    END_CODE
    return CC_NE;
}

void
function_return(CompilerState *state, Source retval, long retpos)
{
    int post_return_stack_depth = 0;
    int pre_return_stack_correction = 0;
    BEGIN_CODE
    if (retval != SOURCE_DUMMY) {
        LOAD_REG_FROM(retval, REG_FUNCTIONS_RETURN);
    }

    pre_return_stack_correction = retpos - state->stack_depth;
    STACK_CORRECTION(pre_return_stack_correction);
    state->stack_depth += pre_return_stack_correction;
    post_return_stack_depth = state->stack_depth - sizeof(long);
    if (post_return_stack_depth >= 0x8000) {
        POP_R(REG_TRANSIENT_1);
        STACK_CORRECTION(-post_return_stack_depth);
        PUSH_R(REG_TRANSIENT_1);
        state->stack_depth = sizeof(long);
        RET();
    }
    else {
        RET_N(post_return_stack_depth);
    }
    state->stack_depth = 0;

    END_CODE
}

MachineCode *
decref_dealloc_calling(MachineCode *code, CompilerState *state, Register reg)
{
    NEED_CC_REG(reg);
    CMP_I8_DA(0, reg);
    BEGIN_SHORT_COND_JUMP(immortal, CC_S); /* as _Py_IsImmortal() */
    SUB_DA_I8(reg, 1);
    BEGIN_SHORT_COND_JUMP(still_used, CC_NE); /* NE is the not zero flag */
    /* The free may run Python, which may read the locals. This path is
       taken only at run time, so the compiler's state stays as it is: the
       values held only in registers are pushed for the call's record, and
       dropped after. */
    RegisterCopies copies;
    int pushed = 0;
    for (int i = 0; i < REG_TOTAL; i++) {
        Value *content = REG_NUMBER(state, i);
        copies.at[i] = RUNTIME_STACK_NONE;
        if (content != NULL && i != reg &&
            RUNTIME_STACK(content) == RUNTIME_STACK_NONE) {
            PUSH_R(i);
            psyco_inc_stackdepth(state);
            copies.at[i] = state->stack_depth;
            pushed++;
        }
    }
    BEGIN_CALL(1);
    CALL_SET_ARG_FROM_REG(reg, 0);
    END_CALL_I_COPIES(_Py_Dealloc, &copies);
    STACK_CORRECTION(-pushed * (int)sizeof(long));
    state->stack_depth -= pushed * (int)sizeof(long);
    END_SHORT_JUMP(still_used);
    END_SHORT_JUMP(immortal);
    return code;
}

void
decref_create_new_ref(CompilerState *state, Value *w)
{
    /* we must Py_INCREF() the object */
    BEGIN_CODE
    if (is_compiletime(w->source)) {
        INC_KNOWN_OB_REFCNT((PyObject *)CompileTime_Get(w->source)->value);
    }
    else {
        /* 'w' is in a register because of write_array_item() */
        extra_assert(!RUNTIME_REG_IS_NONE(w));
        INC_OB_REFCNT(RUNTIME_REG(w));
    }
    END_CODE
}

bool
decref_create_new_lastref(CompilerState *state, Value *w)
{
    bool could_eat = eat_reference(w);
    if (!could_eat) {
        /* in this case we must Py_INCREF() the object */
        BEGIN_CODE
        if (is_compiletime(w->source)) {
            INC_KNOWN_OB_REFCNT((PyObject *)CompileTime_Get(w->source)->value);
        }
        else {
            /* 'w' is in a register because of write_array_item() */
            extra_assert(!RUNTIME_REG_IS_NONE(w));
            INC_OB_REFCNT(RUNTIME_REG(w));
        }
        END_CODE
    }
    return could_eat;
}
