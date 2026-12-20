#include "codegen.h"
#include <iencoding.h>
#include "Python/pycompiler.h"
#include "codemanager.h"
#include "pycodegen.h"

/*** The processor-independent part of the code generator. ***/

MachineCode *
psyco_finish_return(CompilerState *state, Source retval)
{
    MachineCode *code;
    int retpos = getstack(RETURN_ADDRESS()->source);
    extra_assert(retpos != RunTime_StackNone);
    function_return(state, retval, retpos);
    code = state->code;
    CompilerState_Delete(state);
    return code;
}

/***************************************************************/
/*** Condition Codes (a.k.a. the processor 'flags' register) ***/

#if HAVE_CCREG
static VirtualSource cc_functions_table[CC_TOTAL];

Condition
cc_from_vsource(Source source)
{
    VirtualSource *sv = VirtualTime_Get(source);
    return (Condition)(sv - cc_functions_table);
}

static bool
generic_computed_cc(CompilerState *state, Value *v)
{
    /* also upon forking, because the condition codes cannot be
       sent as arguments (function calls typically require adds
       and subs to adjust the stack). */
    /* 'v' should be one of the state->ccregs[_] here */
    BEGIN_CODE
    code = psyco_compute_cc(state, code
#if REG_TOTAL > 0
                            ,
                            REG_NONE
#endif
    );
    END_CODE
    return true;
}

Value *
Value_FromCondition(CompilerState *state, Condition condition)
{
    Value *result;
    if ((int)condition < CC_TOTAL) {
        int index = INDEX_CC(condition);
        if (state->ccregs[index] != NULL) {
            /* there is already a value in the processor flags register */
            Condition previous_condition =
                psyco_vsource_cc(state->ccregs[index]->source);
            extra_assert(previous_condition != CC_ALWAYS_FALSE);

            if (previous_condition == condition) {
                /* it is the same condition, so reuse it */
                result = state->ccregs[index];
                Value_Incref(result);
                return result;
            }
            else {
                /* it is not the same condition at all, save the old one and
                   make a new one (should never occur with the ivm backend) */
                BEGIN_CODE
                NEED_CC();
                END_CODE
            }
        }
        extra_assert(state->ccregs[index] == NULL);
        result =
            Value_New(VirtualTime_New(cc_functions_table + (int)condition));
        state->ccregs[index] = result;
    }
    else {
        result = Value_New(CompileTime_New(condition == CC_ALWAYS_TRUE));
    }
    return result;
}

VirtualTimeSource
psyco_source_condition(Condition condition)
{
    return VirtualTime_New(cc_functions_table + (int)condition);
}

Condition
psyco_vsource_cc(Source source)
{
    if (is_virtualtime(source)) {
        VirtualSource *sv = VirtualTime_Get(source);
        if (cc_functions_table <= sv && sv < cc_functions_table + CC_TOTAL) {
            /* 'sv' points within the cc_functions_table */
            return (Condition)(sv - cc_functions_table);
        }
    }
    return CC_ALWAYS_FALSE;
}

void
psyco_resolved_cc(CompilerState *state, Condition known_true)
{
    if ((int)known_true < CC_TOTAL) {
        Value *v;
        int index;

        index = INDEX_CC(known_true);
        v = state->ccregs[index];
        if (v != NULL && psyco_vsource_cc(v->source) == known_true) {
            sk_incref(&psyco_skOne);
            v->source = CompileTime_NewSk(&psyco_skOne);
            state->ccregs[index] = NULL;
        }

        index = INDEX_CC(INVERT_CC(known_true));
        v = state->ccregs[index];
        if (v != NULL &&
            psyco_vsource_cc(v->source) == INVERT_CC(known_true)) {
            sk_incref(&psyco_skZero);
            v->source = CompileTime_NewSk(&psyco_skZero);
            state->ccregs[index] = NULL;
        }
    }
}

#else /* if !HAVE_CCREG */

#error "this was meant for ivm, but now ivm also defines HAVE_CCREG."

#endif /* HAVE_CCREG */

/*****************************************************************/
/***   run-time switches                                       ***/

static bool
computed_promotion(CompilerState *state, Value *v)
{
    /* uncomputable, but still use the address of computed_promotion() as a
       tag to figure out if a virtual source is a Promotion_s structure. */
    return psyco_vsource_not_important.compute_fn(state, v);
}

Promotion psyco_nonfixed_promotion;
Promotion psyco_nonfixed_pyobj_promotion;
/*Promotion psyco_nonfixed_promotion_mega;*/
Promotion psyco_nonfixed_pyobj_promotion_mega;

bool
psyco_vsource_is_promotion(VirtualTimeSource source)
{
    return VirtualTime_Get(source)->compute_fn == &computed_promotion;
}

/*****************************************************************/
/***   Calling C functions                                     ***/

/* implemented in iencoding.c */
Value *compile_time_call(CompilerState *state, void *c_function, int flags,
                         int arg_count, char argtags[], long args[]);
Value *run_time_call(CompilerState *state, void *c_function, int flags,
                     int arg_count, char argtags[], long args[],
                     int total_output_array_size);

#define MAX_ARGUMENTS_COUNT 7

Value *
psyco_generic_call(CompilerState *state, void *c_function, int flags,
                   const char *arguments, ...)
{
    char argtags[MAX_ARGUMENTS_COUNT];
    long raw_args[MAX_ARGUMENTS_COUNT], args[MAX_ARGUMENTS_COUNT];
    int count, i, j, totalstackspace = 0;
    Value *vresult;
    bool has_refs = false;

    va_list vargs;

    va_start(vargs, arguments);
    extra_assert(c_function != NULL);

    for (count = 0; arguments[count]; count++) {
        long arg;
        char tag;
        Value *value;

        extra_assert(count <= MAX_ARGUMENTS_COUNT);
        raw_args[count] = arg = va_arg(vargs, long);
        tag = arguments[count];

        switch (tag) {
        case 'l':
            break;
        case 'd':
            value = (Value *)arg;
            if (!Value_Compute(value, state)) {
                return NULL;
            }
            if (!is_compiletime(value->source)) {
                flags &= ~CfPure;
            }
            else {
                /* compile-time: get the value */
                arg = CompileTime_Get(value->source)->value;
                tag = 'D';
            }
            break;
        case 'v':
            /* Compute all values first */
            value = (Value *)arg;
            if (!Value_Compute(value, state)) {
                return NULL;
            }
            if (!is_compiletime(value->source)) {
                flags &= ~CfPure;
            }
            else {
                /* compile-time: get the value */
                arg = CompileTime_Get(value->source)->value;
                tag = 'l';
            }
            break;
        case 'r':
            /* Push by-reference values in the stack now */
            value = (Value *)arg;
            extra_assert(is_runtime(value->source));
            if (getstack(value->source) == RunTime_StackNone) {
                Register reg = getreg(value->source);
                if (reg == REG_NONE) {
                    /* for undefined sources, pushing
                       just any register will be fine */
                    reg = REG_TRANSIENT_1;
                }
                BEGIN_CODE
                SAVE_REG_VALUE(value, reg);
                END_CODE
            }
            arg = RunTime_NewStack(getstack(value->source), false, false);
            has_refs = true;
            flags &= ~CfPure;
            break;
        case 'a':
        case 'A':
            has_refs = true;
            totalstackspace += sizeof(long) * ((ValueArray *)arg)->count;
            break;
        default:
            Py_FatalError(
                "unknown character argument in"
                " psyco_generic_call()");
        }
        args[count] = arg;
        argtags[count] = tag;
    }
    va_end(vargs);
    if (flags & CfPure) {
        /* calling a pure function with no run-time argument now at compile
         * time */
        if (has_refs) {
            for (i = 0; i < count; i++) {
                if (argtags[i] == 'a' || argtags[i] == 'A') {
                    int cnt = ((ValueArray *)args[i])->count;
                    args[i] = (long)malloc(cnt * sizeof(long));
                }
            }
        }
        vresult =
            compile_time_call(state, c_function, flags, count, argtags, args);
        if (has_refs) {
            if (vresult == NULL) {
                for (i = 0; i < count; i++) {
                    if (argtags[i] == 'a' || argtags[i] == 'A') {
                        free((void *)args[i]);
                    }
                }
            }
            else {
                for (i = 0; i < count; i++) {
                    if (argtags[i] == 'a' || argtags[i] == 'A') {
                        ValueArray *array = (ValueArray *)raw_args[i];
                        long sk_flag = (argtags[i] == 'a') ? 0 : SkFlagPyObj;
                        for (j = 0; j < array->count; j++) {
                            array->items[j] = Value_New(CompileTime_NewSk(
                                sk_new(((long *)args[i])[j], sk_flag)));
                        }
                        free((void *)args[i]);
                    }
                }
            }
        }
    }
    else {
        /* compile the run time call */
        vresult = run_time_call(state, c_function, flags, count, argtags, args,
                                totalstackspace);
        if (vresult == NULL && has_refs) {
            /* error - we should free the Values we created */
            for (i = 0; i < count; i++) {
                if (argtags[i] == 'a' || argtags[i] == 'A') {
                    ValueArray *array = (ValueArray *)args[i];
                    int j = array->count;
                    while (j--) {
                        Value *v = array->items[j];
                        array->items[j] = NULL;
                        v->source = remove_rtref(v->source);
                        Value_Decref(v, state);
                    }
                }
            }
        }
    }
    return vresult;
}

/*****************************************************************/
/***   Emit common instructions                                ***/

/* forward */
static Condition int_cmp_i(CompilerState *state, Value *rt1, long immed2,
                           int py_op);

Condition
integer_non_null(CompilerState *state, Value *value)
{
    Condition result;

    if (is_virtualtime(value->source)) {
        result = psyco_vsource_cc(value->source);
        if (result != CC_ALWAYS_FALSE) {
            return result;
        }
        if (!Value_Compute(value, state)) {
            return CC_ERROR;
        }
    }
    if (is_compiletime(value->source)) {
        if (CompileTime_Get(value->source)->value != 0) {
            return CC_ALWAYS_TRUE;
        }
        else {
            return CC_ALWAYS_FALSE;
        }
    }
    BEGIN_CODE
    CHECK_NONZERO_FROM_RT(value->source, result);
    END_CODE
    return result;
}

Condition
integer_NON_NULL(CompilerState *state, Value *value)
{
    Condition result;

    if (value == NULL) {
        return CC_ERROR;
    }

    result = integer_non_null(state, value);

    /* 'value' cannot be a reference to a Python object if we are
       asking ourselves if it is NULL or not. So the following
       Value_Decref() will not emit a Py_DECREF() that would
       clobber the condition code. We check all this. */
#if ALL_CHECKS
    extra_assert(!has_rtref(value->source));
    {
        MachineCode *code1 = state->code;
#endif
        Value_Decref(value, state);
#if ALL_CHECKS
        extra_assert(state->code == code1);
    }
#endif
    return result;
}

#define GENERIC_BINARY_HEADER                                                 \
    if (!Value_Compute(v2, state) || !Value_Compute(v1, state))               \
    return NULL

#define GENERIC_BINARY_HEADER_i                                               \
    if (!Value_Compute(v1, state))                                            \
    return NULL

#define GENERIC_BINARY_CT_CT(c_code)                                          \
    if (is_compiletime(v1->source) && is_compiletime(v2->source)) {           \
        long a = CompileTime_Get(v1->source)->value;                          \
        long b = CompileTime_Get(v2->source)->value;                          \
        long c = (c_code);                                                    \
        return Value_New(CompileTime_New(c));                                 \
    }

Value *
integer_add(CompilerState *state, Value *v1, Value *v2, bool ovf)
{
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v1->source)) {
        long a = CompileTime_Get(v1->source)->value;
        if (a == 0) {
            /* adding zero to v2 */
            Value_Incref(v2);
            return v2;
        }
        if (is_compiletime(v2->source)) {
            long b = CompileTime_Get(v2->source)->value;
            long c = a + b;
            if (ovf && (c ^ a) < 0 && (c ^ b) < 0) {
                return NULL; /* overflow */
            }
            return Value_New(CompileTime_New(c));
        }
        if (!ovf) {
            return bint_add_i(state, v2, a, false);
        }
    }
    else if (is_compiletime(v2->source)) {
        long b = CompileTime_Get(v2->source)->value;
        if (b == 0) {
            /* adding zero to v1 */
            Value_Incref(v1);
            return v1;
        }
        if (!ovf) {
            return bint_add_i(state, v1, b, false);
        }
    }
    return BINARY_INSTR_ADD(
        ovf, ovf && is_nonneg(v1->source) && is_nonneg(v2->source));
}

Value *
integer_add_i(CompilerState *state, Value *v1, long value2, bool unsafe)
{
    if (value2 == 0) {
        /* adding zero to v1 */
        Value_Incref(v1);
        return v1;
    }
    else {
        GENERIC_BINARY_HEADER_i;
        if (is_compiletime(v1->source)) {
            long c = CompileTime_Get(v1->source)->value + value2;
            return Value_New(CompileTime_New(c));
        }
        return bint_add_i(state, v1, value2, unsafe);
    }
}

Value *
integer_sub(CompilerState *state, Value *v1, Value *v2, bool ovf)
{
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v1->source)) {
        long a = CompileTime_Get(v1->source)->value;
        if (is_compiletime(v2->source)) {
            long b = CompileTime_Get(v2->source)->value;
            long c = a - b;
            if (ovf && (c ^ a) < 0 && (c ^ ~b) < 0) {
                return NULL; /* overflow */
            }
            return Value_New(CompileTime_New(c));
        }
    }
    else if (is_compiletime(v2->source)) {
        long b = CompileTime_Get(v2->source)->value;
        if (b == 0) {
            /* subtracting zero from v1 */
            Value_Incref(v1);
            return v1;
        }
        if (!ovf) {
            return bint_add_i(state, v1, -b, false);
        }
    }
    return BINARY_INSTR_SUB(ovf, false);
}

Value *
integer_or(CompilerState *state, Value *v1, Value *v2)
{
    GENERIC_BINARY_HEADER;
    GENERIC_BINARY_CT_CT(a | b);
    return BINARY_INSTR_OR(false,
                           is_nonneg(v1->source) && is_nonneg(v2->source));
}

Value *
integer_xor(CompilerState *state, Value *v1, Value *v2)
{
    GENERIC_BINARY_HEADER;
    GENERIC_BINARY_CT_CT(a ^ b);
    return BINARY_INSTR_XOR(false,
                            is_nonneg(v1->source) && is_nonneg(v2->source));
}

Value *
integer_and(CompilerState *state, Value *v1, Value *v2)
{
    GENERIC_BINARY_HEADER;
    GENERIC_BINARY_CT_CT(a & b);
    return BINARY_INSTR_AND(false,
                            is_nonneg(v1->source) || is_nonneg(v2->source));
}

static Value *
int_mul_i(CompilerState *state, Value *v1, long value2, bool ovf)
{
    switch (value2) {
    case 0:
        return Value_New(CompileTime_New(0));
    case 1:
        Value_Incref(v1);
        return v1;
    }
    if (((value2 - 1) & value2) == 0 && value2 >= 0 && !ovf) {
        /* value2 is a power of two */
        return bint_lshift_i(state, v1, intlog2(value2));
    }
    else {
        return bint_mul_i(state, v1, value2, ovf);
    }
}

Value *
integer_mul(CompilerState *state, Value *v1, Value *v2, bool ovf)
{
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v1->source)) {
        long a = CompileTime_Get(v1->source)->value;
        if (is_compiletime(v2->source)) {
            long b = CompileTime_Get(v2->source)->value;
            /* unlike Python, we use a function written in assembly
               to perform the product overflow checking */
            if (ovf && psyco_int_mul_ovf(a, b)) {
                return NULL; /* overflow */
            }
            return Value_New(CompileTime_New(a * b));
        }
        return int_mul_i(state, v2, a, ovf);
    }
    else if (is_compiletime(v2->source)) {
        long b = CompileTime_Get(v2->source)->value;
        return int_mul_i(state, v1, b, ovf);
    }
    return BINARY_INSTR_MUL(
        ovf, ovf && is_rtnonneg(v1->source) && is_rtnonneg(v2->source));
}

Value *
integer_mul_i(CompilerState *state, Value *v1, long value2)
{
    GENERIC_BINARY_HEADER_i;
    if (is_compiletime(v1->source)) {
        long c = CompileTime_Get(v1->source)->value * value2;
        return Value_New(CompileTime_New(c));
    }
    return int_mul_i(state, v1, value2, false);
}

Value *
integer_lshift(CompilerState *state, Value *v1, Value *v2)
{
    Condition condition;
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v2->source)) {
        return integer_lshift_i(state, v1, CompileTime_Get(v2->source)->value);
    }

    condition = int_cmp_i(state, v2, LONG_BIT, Py_GE | COMPARE_UNSIGNED);
    if (condition == CC_ERROR) {
        return NULL;
    }

    if (runtime_condition_f(state, condition)) {
        condition = int_cmp_i(state, v2, 0, Py_LT);
        if (condition == CC_ERROR) {
            return NULL;
        }
        if (runtime_condition_f(state, condition)) {
            PycException_SetString(state, PyExc_ValueError,
                                   "negative shift count");
            return NULL;
        }
        return Value_New(CompileTime_New(0));
    }
    return BINARY_INSTR_LSHIFT(false);
}

Value *
integer_lshift_i(CompilerState *state, Value *v1, long counter)
{
    GENERIC_BINARY_HEADER_i;
    if (0 < counter && counter < LONG_BIT) {
        if (is_compiletime(v1->source)) {
            long c = CompileTime_Get(v1->source)->value << counter;
            return Value_New(CompileTime_New(c));
        }
        else {
            return bint_lshift_i(state, v1, counter);
        }
    }
    else if (counter == 0) {
        Value_Incref(v1);
        return v1;
    }
    else if (counter >= LONG_BIT) {
        return Value_New(CompileTime_New(0));
    }
    else {
        PycException_SetString(state, PyExc_ValueError,
                               "negative shift count");
        return NULL;
    }
}

/* signed */
Value *
integer_rshift(CompilerState *state, Value *v1, Value *v2)
{
    Condition condition;
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v2->source)) {
        return integer_rshift_i(state, v1, CompileTime_Get(v2->source)->value);
    }

    condition = int_cmp_i(state, v2, LONG_BIT, Py_GE | COMPARE_UNSIGNED);
    if (condition == CC_ERROR) {
        return NULL;
    }

    if (runtime_condition_f(state, condition)) {
        condition = int_cmp_i(state, v2, 0, Py_LT);
        if (condition == CC_ERROR) {
            return NULL;
        }
        if (runtime_condition_f(state, condition)) {
            PycException_SetString(state, PyExc_ValueError,
                                   "negative shift count");
            return NULL;
        }
        return integer_rshift_i(state, v1, LONG_BIT - 1);
    }
    return BINARY_INSTR_RSHIFT(is_nonneg(v1->source));
}

/* signed */
Value *
integer_rshift_i(CompilerState *state, Value *v1, long counter)
{
    GENERIC_BINARY_HEADER_i;
    if (counter >= LONG_BIT - 1) {
        if (is_nonneg(v1->source)) {
            return Value_New(CompileTime_New(0));
        }
        counter = LONG_BIT - 1;
    }
    if (counter > 0) {
        if (is_compiletime(v1->source)) {
            long c = ((long)(CompileTime_Get(v1->source)->value)) >> counter;
            return Value_New(CompileTime_New(c));
        }
        else {
            return bint_rshift_i(state, v1, counter);
        }
    }
    else if (counter == 0) {
        Value_Incref(v1);
        return v1;
    }
    else {
        PycException_SetString(state, PyExc_ValueError,
                               "negative shift count");
        return NULL;
    }
}

Value *
integer_urshift_i(CompilerState *state, Value *v1, long counter)
{
    GENERIC_BINARY_HEADER_i;
    if (0 < counter && counter < LONG_BIT) {
        if (is_compiletime(v1->source)) {
            long c = ((unsigned long)(CompileTime_Get(v1->source)->value)) >>
                     counter;
            return Value_New(CompileTime_New(c));
        }
        else {
            return bint_urshift_i(state, v1, counter);
        }
    }
    else if (counter == 0) {
        Value_Incref(v1);
        return v1;
    }
    else if (counter >= LONG_BIT) {
        return Value_New(CompileTime_New(0));
    }
    else {
        PycException_SetString(state, PyExc_ValueError,
                               "negative shift count");
        return NULL;
    }
}

/* Value* integer_lshift(CompilerState* state, Value* v1, Value* v2) */
/* { */
/*   NonVirtualSource v1s, v2s; */
/*   v2s = Value_Compute(v2, state); */
/*   if (v2s == SOURCE_ERROR) return NULL; */
/*   if (is_compiletime(v2s)) */
/*     return integer_lshift_i(state, v1, CompileTime_Get(v2s)->value); */

/*   v1s = Value_Compute(v1, state); */
/*   if (v1s == SOURCE_ERROR) return NULL; */
/*   XXX implement me */
/* } */

#define GENERIC_UNARY_HEADER                                                  \
    if (!Value_Compute(v1, state))                                            \
        return NULL;

#define GENERIC_UNARY_CT(c_code, ovf, c_ovf)                                  \
    if (is_compiletime(v1->source)) {                                         \
        long a = CompileTime_Get(v1->source)->value;                          \
        long c = (c_code);                                                    \
        if ((ovf) && (c_ovf))                                                 \
            return NULL;                                                      \
        return Value_New(CompileTime_New(c));                                 \
    }

Value *
integer_inv(CompilerState *state, Value *v1)
{
    GENERIC_UNARY_HEADER;
    GENERIC_UNARY_CT(~a, false, false);
    return UNARY_INSTR_INV(false, false);
}

Value *
integer_neg(CompilerState *state, Value *v1, bool ovf)
{
    GENERIC_UNARY_HEADER;
    GENERIC_UNARY_CT(-a, ovf, c == (-LONG_MAX - 1));
    return UNARY_INSTR_NEG(ovf, false);
}

Value *
integer_abs(CompilerState *state, Value *v1, bool ovf)
{
    GENERIC_UNARY_HEADER;
    if (is_nonneg(v1->source)) {
        Value_Incref(v1);
        return v1;
    }
    GENERIC_UNARY_CT(a < 0 ? -a : a, ovf, c == (-LONG_MAX - 1));
    return UNARY_INSTR_ABS(ovf, true); /* nb. result assumed to be positive,
                                          which is false in case of overflow */
}

static Condition
immediate_compare(long a, long b, int base_py_op)
{
    switch (base_py_op) {
    case Py_LT:
        return a < b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
    case Py_LE:
        return a <= b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
    case Py_EQ | COMPARE_UNSIGNED:
    case Py_EQ:
        return a == b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
    case Py_NE | COMPARE_UNSIGNED:
    case Py_NE:
        return a != b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
    case Py_GT:
        return a > b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
    case Py_GE:
        return a >= b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;

    case Py_LT | COMPARE_UNSIGNED:
        return ((unsigned long)a) < ((unsigned long)b) ? CC_ALWAYS_TRUE
                                                       : CC_ALWAYS_FALSE;
    case Py_LE | COMPARE_UNSIGNED:
        return ((unsigned long)a) <= ((unsigned long)b) ? CC_ALWAYS_TRUE
                                                        : CC_ALWAYS_FALSE;
    case Py_GT | COMPARE_UNSIGNED:
        return ((unsigned long)a) > ((unsigned long)b) ? CC_ALWAYS_TRUE
                                                       : CC_ALWAYS_FALSE;
    case Py_GE | COMPARE_UNSIGNED:
        return ((unsigned long)a) >= ((unsigned long)b) ? CC_ALWAYS_TRUE
                                                        : CC_ALWAYS_FALSE;
    default:
        Py_FatalError("immediate_compare(): bad py_op");
        return CC_ERROR;
    }
}

static Condition
int_cmp_i(CompilerState *state, Value *rt1, long immed2, int py_op)
{
    int base_py_op = py_op & COMPARE_OP_MASK;
    extra_assert(is_runtime(rt1->source));
    /* detect easy cases */
    if (immed2 == 0) {
        if (is_rtnonneg(rt1->source)) { /* if we know that rt1>=0 */
            switch (base_py_op) {
            case Py_LT: /* rt1 < 0 */
                return CC_ALWAYS_FALSE;
            case Py_GE: /* rt1 >= 0 */
                return CC_ALWAYS_TRUE;
            default:; /* pass */
            }
        }
        switch (base_py_op) {
        case Py_LT | COMPARE_UNSIGNED: /* (unsigned) rt1 < 0 */
            return CC_ALWAYS_FALSE;
        case Py_GE | COMPARE_UNSIGNED: /* (unsigned) rt1 >= 0 */
            return CC_ALWAYS_TRUE;
        default:; /* pass */
        }
    }
    else if (immed2 < 0) {
        if (is_rtnonneg(rt1->source)) /* rt1>=0 && immed2<0 */
        {
            switch (base_py_op) {
            case Py_EQ:                    /* rt1 == immed2 */
            case Py_LT:                    /* rt1 <  immed2 */
            case Py_LE:                    /* rt1 <= immed2 */
            case Py_GT | COMPARE_UNSIGNED: /* (unsigned) rt1 >  immed2 */
            case Py_GE | COMPARE_UNSIGNED: /* (unsigned) rt1 >= immed2 */
                return CC_ALWAYS_FALSE;
            case Py_NE:                    /* rt1 != immed2 */
            case Py_GE:                    /* rt1 >= immed2 */
            case Py_GT:                    /* rt1 >  immed2 */
            case Py_LE | COMPARE_UNSIGNED: /* (unsigned) rt1 <= immed2 */
            case Py_LT | COMPARE_UNSIGNED: /* (unsigned) rt1 <  immed2 */
                return CC_ALWAYS_TRUE;
            default:; /* pass */
            }
        }
        if (immed2 == LONG_MIN) {
            switch (base_py_op) {
            case Py_LT: /* rt1 <  LONG_MIN */
                return CC_ALWAYS_FALSE;
            case Py_GE: /* rt1 >= LONG_MIN */
                return CC_ALWAYS_TRUE;
            case Py_EQ: /* rt1 == LONG_MIN */
            case Py_LE: /* rt1 <= LONG_MIN */
                if (py_op & CHEAT_MAXINT) {
                    return CC_ALWAYS_FALSE;
                }
                break;
            case Py_NE: /* rt1 != LONG_MIN */
            case Py_GT: /* rt1 >  LONG_MIN */
                if (py_op & CHEAT_MAXINT) {
                    return CC_ALWAYS_TRUE;
                }
                break;
            default:; /* pass */
            }
        }
    }
    else if (immed2 == LONG_MAX) {
        if (is_rtnonneg(rt1->source)) /* if we know that rt1>=0 */
        {
            switch (base_py_op) {
            case Py_GT | COMPARE_UNSIGNED: /* (unsigned) rt1 >  LONG_MAX */
                return CC_ALWAYS_FALSE;
            case Py_LE | COMPARE_UNSIGNED: /* (unsigned) rt1 <= LONG_MAX */
                return CC_ALWAYS_TRUE;
            case Py_GE | COMPARE_UNSIGNED: /* (unsigned) rt1 >= LONG_MAX */
                if (py_op & CHEAT_MAXINT) {
                    return CC_ALWAYS_FALSE;
                }
                break;
            case Py_LT | COMPARE_UNSIGNED: /* (unsigned) rt1 <  LONG_MAX */
                if (py_op & CHEAT_MAXINT) {
                    return CC_ALWAYS_TRUE;
                }
                break;
            default:; /* pass */
            }
        }
        switch (base_py_op) {
        case Py_LE: /* rt1 <= LONG_MAX */
            return CC_ALWAYS_TRUE;
        case Py_GT: /* rt1 >  LONG_MAX */
            return CC_ALWAYS_FALSE;
        case Py_EQ: /* rt1 == LONG_MAX */
        case Py_GE: /* rt1 >= LONG_MAX */
            if (py_op & CHEAT_MAXINT) {
                return CC_ALWAYS_FALSE;
            }
            break;
        case Py_NE: /* rt1 != LONG_MAX */
        case Py_LT: /* rt1 <  LONG_MAX */
            if (py_op & CHEAT_MAXINT) {
                return CC_ALWAYS_TRUE;
            }
            break;
        default:; /* pass */
        }
    }
    /* end of easy cases */
    return bint_cmp_i(state, base_py_op, rt1, immed2);
}

static const int inverted_py_op[8] = {
    /* Py_LT: */ Py_GT,
    /* Py_LE: */ Py_GE,
    /* Py_EQ: */ Py_EQ,
    /* Py_NE: */ Py_NE,
    /* Py_GT: */ Py_LT,
    /* Py_GE: */ Py_LE,
    /* (6)    */ -1,
    /* (7)    */ -1};

Condition
integer_cmp(CompilerState *state, Value *v1, Value *v2, int py_op)
{
    int base_py_op = py_op & COMPARE_OP_MASK;

    if (Value_KnownEqual(v1, v2)) {
        goto same_source;
    }

    if (!Value_Compute(v1, state) || !Value_Compute(v2, state)) {
        return CC_ERROR;
    }

    if (Value_KnownEqual(v1, v2)) {
    same_source:
        /* comparing equal sources */
        switch (base_py_op) {
        case Py_LE:
        case Py_EQ:
        case Py_GE:
            return CC_ALWAYS_TRUE;
        default:
            return CC_ALWAYS_FALSE;
        }
    }
    if (is_compiletime(v1->source)) {
        if (is_compiletime(v2->source)) {
            long a = CompileTime_Get(v1->source)->value;
            long b = CompileTime_Get(v2->source)->value;
            return immediate_compare(a, b, base_py_op);
        }
        else {
            /* invert the two operands because (assumedly) the processor has
               only CMP xxx,immed and not CMP immed,xxx */
            py_op = inverted_py_op[py_op & COMPARE_BASE_MASK] |
                    (py_op & ~COMPARE_BASE_MASK);
            return int_cmp_i(state, v2, CompileTime_Get(v1->source)->value,
                             py_op);
        }
    }
    else if (is_compiletime(v2->source)) {
        return int_cmp_i(state, v1, CompileTime_Get(v2->source)->value, py_op);
    }
    else {
        return BINARY_INSTR_CMP(base_py_op);
    }
}

Condition
integer_cmp_i(CompilerState *state, Value *v1, long value2, int py_op)
{
    if (!Value_Compute(v1, state)) {
        return CC_ERROR;
    }

    if (is_compiletime(v1->source)) {
        long a = CompileTime_Get(v1->source)->value;
        return immediate_compare(a, value2, py_op);
    }
    else {
        return int_cmp_i(state, v1, value2, py_op);
    }
}

Value *
integer_conditional(CompilerState *state, Condition condition, long immed_true,
                    long immed_false)
{
    switch ((int)condition) {
    case (int)CC_ALWAYS_FALSE:
        return Value_New(CompileTime_New(immed_false));

    case (int)CC_ALWAYS_TRUE:
        return Value_New(CompileTime_New(immed_true));

    default:
        return BINARY_INSTR_COND(condition, immed_true, immed_false);
    }
}

void
psyco_codegen_init(void)
{
#if HAVE_CCREG
    int i;
    for (i = 0; i < CC_TOTAL; i++) {
        /* the condition codes cannot be passed across function calls */
        INIT_SVIRTUAL_NOCALL(cc_functions_table[i], generic_computed_cc, 0);
    }
#endif

    psyco_nonfixed_promotion.header.compute_fn = &computed_promotion;
    psyco_nonfixed_promotion.pflags = 0;

    psyco_nonfixed_pyobj_promotion.header.compute_fn = &computed_promotion;
    psyco_nonfixed_pyobj_promotion.pflags = PFlagPyObj;

    /*psyco_nonfixed_promotion_mega.header.compute_fn = &computed_promotion;
      psyco_nonfixed_promotion_mega.pflags = PFlagMegamorphic;*/

    psyco_nonfixed_pyobj_promotion_mega.header.compute_fn =
        &computed_promotion;
    psyco_nonfixed_pyobj_promotion_mega.pflags = PFlagPyObj | PFlagMegamorphic;
}
