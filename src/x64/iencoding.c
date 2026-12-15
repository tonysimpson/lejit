/*
 * Backend functions:
 *  - C calls at run time (run_time_call: SysV registers and 16-byte alignment,
 *    then run_time_result_check applies the CfPyErr* convention);
 *  - C calls at compile time (compile_time_call: libffi, for CfPure folding);
 *  - Psyco-to-Psyco calls (psyco_call_psyco: the caller pushes the arguments
 * and the frame base, the callee pops them, and the result is a new
 * reference in RAX);
 *  - condition-code materialisation and the integer ALU emitters.
 */

#include "iencoding.h"
#include <ffi.h>
#include "../Python/frames.h"
#include "../Python/pyruntime.h"
#include "../Python/pycompiler.h"
#include "../Python/threadstate.h"
#include "../cf_flags.h"
#include "../codegen.h"
#include "../codemanager.h"
#include "../dispatcher.h"
#include "../segments.h"
#include "../compact.h"
#include "../Objects/pobject.h"
#include "../vcompiler.h"
#include "ipyencoding.h"
#include "../pycodegen.h"
#include "../Objects/pfloatobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/ptupleobject.h"
#include "../Objects/pboolobject.h"
#include "../returns.h"
#include "../generators.h"

/* RBP is allocated only where CPython's C doesn't keep it as the frame
   pointer (LE_KEEPS_FRAME_POINTERS, from setup.py); R12 only outside a
   generator's body, whose frame base it holds (LE_NEXT_REG) */
DEFINEVAR reg_t RegistersLoop[REG_TOTAL] = {
    /* RAX > */ REG_NONE,
    /* RCX > */ REG_NONE,
    /* RDX > */ REG_NONE,
    /* RBX > */ LE_KEEPS_FRAME_POINTERS ? REG_X64_R12 : REG_X64_RBP,
    /* RSP > */ REG_NONE,
    /* RBP > */ LE_KEEPS_FRAME_POINTERS ? REG_NONE : REG_X64_R12,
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

static vinfo_t *
compile_time_check(PsycoObject *po, long result, int flags)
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
        case CfPyErrCheck:
            if (PyErr_Occurred()) {
                goto error;
            }
            break;
        case CfPyErrCheckMinus1:
            if (result == -1 && PyErr_Occurred()) {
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
                return psyco_vi_NotImplemented();
            }
            if (result == 0) {
                goto error;
            }
            break;
        case CfPyErrCheckNull:
            if (result == 0) {
                if (PyErr_Occurred()) {
                    goto error;
                }
                return psyco_vi_Zero();
            }
            break;
        case CfPyErrIterNext:
            abort(); /* How can an iterator be pure */
        case CfPyErrAlways:
            goto error;
        default:
            abort(); /* Unhandled */
    }
    return VINFO_OK;
error:
    psyco_virtualize_exception(po);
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

DEFINEFN vinfo_t *
compile_time_call(PsycoObject *po, void *c_function, int flags, int arg_count,
                  char argtags[], long args[])
{
    vinfo_t *vresult;
    long result;

    result = var_call(c_function, flags, arg_count, argtags, args);
    vresult = compile_time_check(po, result, flags);
    if (vresult != VINFO_OK) {
        /* error */
        return vresult;
    }
    if (flags & CfNoReturnValue) {
        if (flags & CfNewRef) {
            Py_DECREF((PyObject *)result);
        }
        return VINFO_OK;
    }
    else if (flags & CfNewRef) {
        if (result == 0)
            return vinfo_new(CompileTime_New(0));
        vresult = psyco_shared_constant((PyObject *)result);
        return vresult != NULL ? vresult : VINFO_FRESH;
    }
    else {
        return vinfo_new(CompileTime_New(result));
    }
}

static vinfo_t *
run_time_result_check(PsycoObject *po, int flags)
{
    condition_code_t error_cc;
#define CMP_RETURN_MINUS_1()                                 \
    do {                                                     \
        BEGIN_CODE                                           \
        if ((flags & CfReturnTypeMask) == CfReturnTypeInt) { \
            CMP_I8_DR(-1, REG_X64_RAX);                      \
        }                                                    \
        else {                                               \
            CMP_I8_R(-1, REG_X64_RAX);                       \
        }                                                    \
        END_CODE                                             \
    } while (0)
#define TEST_RETURN()                                        \
    do {                                                     \
        BEGIN_CODE                                           \
        if ((flags & CfReturnTypeMask) == CfReturnTypeInt) { \
            TEST_DR_DR(REG_X64_RAX, REG_X64_RAX);            \
        }                                                    \
        else {                                               \
            TEST_R_R(REG_X64_RAX, REG_X64_RAX);              \
        }                                                    \
        END_CODE                                             \
    } while (0)
    switch (flags & CfPyErrMask) {
        case CfPyErrDontCheck:
            break;
        case CfPyErrIfNull: /* a return == 0 (or NULL) means an error */
            TEST_RETURN();
            error_cc = CC_E;
            goto test_condition;
        case CfPyErrIfNonNull: /* a return != 0 means an error */
            TEST_RETURN();
            error_cc = CC_NE;
            goto test_condition;
        case CfPyErrIfNeg: /* a return < 0 means an error */
            TEST_RETURN();
            error_cc = CC_S;
            goto test_condition;
        case CfPyErrIfMinus1: /* only -1 means an error */
            CMP_RETURN_MINUS_1();
            error_cc = CC_E;
            goto test_condition;
        case CfPyErrCheck: /* always check with PyErr_Occurred() */
            error_cc = integer_NON_NULL(po, psyco_PyErr_Occurred(po));
            goto test_condition;
        case CfPyErrCheckMinus1: /* use PyErr_Occurred() if return is -1 */
            CMP_RETURN_MINUS_1();
            error_cc = CC_E;
            goto test_condition_and_pyerr_occured;
        case CfPyErrCheckNeg: /* use PyErr_Occurred() if return is < 0 */
            TEST_RETURN();
            error_cc = CC_S;
            goto test_condition_and_pyerr_occured;
        case CfPyErrNotImplemented: /* test for a Py_NotImplemented result */
            BEGIN_CODE
            CMP_I_R((long)Py_NotImplemented, REG_FUNCTIONS_RETURN);
            END_CODE
            if (runtime_condition_f(po, CC_E)) {
                /* never freed, so no free that may run Python */
                BEGIN_CODE
                DEC_KNOWN_OB_REFCNT_NZ(Py_NotImplemented);
                END_CODE
                return psyco_vi_NotImplemented();
            }
            TEST_RETURN();
            error_cc = CC_E;
            goto test_condition;
        case CfPyErrIterNext: /* specially for tp_iternext slots */
            TEST_RETURN();
            error_cc = CC_E;
            if (!runtime_condition_f(po, error_cc)) {
                break; /* PyObject* not NULL so OK */
            }
            error_cc = integer_NON_NULL(po, psyco_PyErr_Occurred(po));
            if (error_cc == CC_ERROR || runtime_condition_f(po, error_cc)) {
                goto error;
            }
            /* NULL result with no error set; it is the end of the
               iteration. Raise a pseudo PyErr_StopIteration. */
            PycException_SetVInfo(po, PyExc_StopIteration, psyco_vi_None());
            return NULL;
        case CfPyErrCheckNull: /* NULL: an error if PyErr_Occurred() */
            TEST_RETURN();
            if (!runtime_condition_f(po, CC_E)) {
                break; /* not NULL */
            }
            error_cc = integer_NON_NULL(po, psyco_PyErr_Occurred(po));
            if (error_cc == CC_ERROR || runtime_condition_f(po, error_cc)) {
                goto error;
            }
            /* NULL with no error: nothing to hold a reference to */
            return psyco_vi_Zero();
        case CfPyErrAlways: /* always set an exception */
            goto error;
        default:
            abort(); /* unhandled */
    }
    return VINFO_OK;
test_condition_and_pyerr_occured:
    if (!runtime_condition_f(po, error_cc)) {
        return VINFO_OK;
    }
    /* PyErr_Occurred() while the result is still only in RAX: the thread
       state and its exception word (LE_EXC_OCCURRED_OFFSET) are read into
       the scratch register. Where the state is only had from a call to
       PyThreadState_Get, RAX is saved around it, and nothing between the
       PUSH and the POP may go through the register allocator, which can
       spill with a PUSH of its own, so that the POP restores the wrong
       value and the spilled vinfo is left above the top of the stack. */
    BEGIN_CODE
    NEED_CC(); /* before the PUSH: it may take a register */
#if LE_HAS_THREAD_LOCAL_TSTATE
    {
        long tstate_offset;
        if (le_tstate_thread_offset(&tstate_offset)) {
            MOV_R_FS(REG_TRANSIENT_1, tstate_offset);
        }
        else {
            int mark;
            /* counted: the call's alignment and RSP-relative addressing
               use it */
            TEMP_PUSH_R(REG_FUNCTIONS_RETURN, mark);
            BEGIN_CALL(0);
            END_CALL_I(PyThreadState_Get);
            MOV_R_R(REG_TRANSIENT_1, REG_FUNCTIONS_RETURN);
            TEMP_POP_R(REG_FUNCTIONS_RETURN, mark);
        }
    }
#else
    MOV_R_I(REG_TRANSIENT_1, (long)le_tstate_current_address());
    MOV_R_A(REG_TRANSIENT_1, REG_TRANSIENT_1);
#endif
    MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1, LE_EXC_OCCURRED_OFFSET);
    TEST_R_R(REG_TRANSIENT_1, REG_TRANSIENT_1);
    END_CODE
    error_cc = CC_NE;
test_condition:
    if (!runtime_condition_f(po, error_cc)) {
        return VINFO_OK;
    }
error:
    PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
    return NULL;
}
#undef FORGET_REF

/* run-time vinfo_t creation */
PSY_INLINE vinfo_t *
new_rtvinfo(PsycoObject *po, reg_t reg, bool ref, bool nonneg)
{
    vinfo_t *vi = vinfo_new(RunTime_New(reg, ref, nonneg));
    REG_NUMBER(po, reg) = vi;
    return vi;
}

/*****************************************************************/
/***   XMM registers                                           ***/

/* the next tracked XMM register round XMM8-XMM14 */
static reg_t
next_xmm(PsycoObject *po)
{
    po->last_used_xmm = po->last_used_xmm == REG_X64_XMM14
                            ? REG_X64_XMM8
                            : po->last_used_xmm + 1;
    return po->last_used_xmm;
}

/* the run-time float object in 'array' (searched in depth) whose double
   is 'fval', if it owns a reference to it, so it stays alive */
static vinfo_t *
fval_owner(vinfo_array_t *array, vinfo_t *fval)
{
    int i;
    for (i = array->count; i--;) {
        vinfo_t *vi = array->items[i];
        vinfo_t *found;
        if (vi == NULL || vi->array == NullArray)
            continue;
        if (is_runtime(vi->source) && has_rtref(vi->source) &&
            vinfo_getitem(vi, iFLOAT_OB_FVAL) == fval) {
            vinfo_t *tp = vinfo_getitem(vi, iOB_TYPE);
            if (tp != NULL && is_compiletime(tp->source) &&
                PyType_IsSubtype(
                    (PyTypeObject *)CompileTime_Get(tp->source)->value,
                    &PyFloat_Type))
                return vi;
        }
        found = fval_owner(vi->array, fval);
        if (found != NULL)
            return found;
    }
    return NULL;
}

/* drop from its object a double in XMM register 'rg' that
   psyco_float_fval read: the object is kept, and nothing else holds the
   double, nor used it in this instruction. Returns whether it did. */
static bool
xmm_drop_fval(PsycoObject *po, reg_t rg)
{
    vinfo_t *fval = REG_NUMBER(po, rg);
    vinfo_t *owner;
    if (fval == NULL || XMM_FVAL(po, rg) != fval || fval->refcount != 1 ||
        XMM_FVAL_USED(po, rg) == po->insn_serial ||
        RUNTIME_STACK(fval) != RUNTIME_STACK_NONE)
        return false;
    owner = fval_owner(&po->vlocals, fval);
    if (owner == NULL)
        return false;
    XMM_FVAL(po, rg) = NULL;
    psyco_forget_field(po, owner, FLOAT_ob_fval); /* frees the register */
    extra_assert(REG_NUMBER(po, rg) == NULL);
    return true;
}

DEFINEFN
code_t *
psyco_need_free_xmm(PsycoObject *po, code_t *code, reg_t *targ)
{
    reg_t rg;
    int i;
    for (i = REG_X64_XMM8; i <= REG_X64_XMM14; i++) {
        rg = next_xmm(po);
        if (REG_NUMBER(po, rg) == NULL)
            goto found;
    }
    for (i = REG_X64_XMM8; i <= REG_X64_XMM14; i++) {
        rg = next_xmm(po);
        if (xmm_drop_fval(po, rg))
            goto found;
    }
    rg = next_xmm(po);
    NEED_REGISTER(rg);
found:
    XMM_FVAL(po, rg) = NULL;
    *targ = rg;
    return code;
}

/* load run-time double 'vi' into XMM register 'hw' (an encoder number)
   from its general register or its stack slot */
static code_t *
xmm_load(PsycoObject *po, code_t *code, int hw, vinfo_t *vi)
{
    if (!RUNTIME_REG_IS_NONE(vi))
        MOVQ_XMM_QR(hw, RUNTIME_REG(vi));
    else
        MOVSD_XMM_O(hw, REG_X64_RSP, STACK_POS_OFFSET(RUNTIME_STACK(vi)));
    return code;
}

/* the encoder number of an XMM register holding 'vi' (run-time, or a
   known double): its own, or else 'scratch', loaded */
static code_t *
xmm_operand_in(PsycoObject *po, code_t *code, vinfo_t *vi, int scratch,
               int *hw)
{
    if (is_compiletime(vi->source)) {
        MOV_R_I(REG_TRANSIENT_1, CompileTime_Get(vi->source)->value);
        MOVQ_XMM_QR(scratch, REG_TRANSIENT_1);
        *hw = scratch;
    }
    else if (!RUNTIME_REG_IS_NONE(vi) && REG_IS_XMM(RUNTIME_REG(vi)))
        *hw = XMM_HW(RUNTIME_REG(vi));
    else {
        code = xmm_load(po, code, scratch, vi);
        *hw = scratch;
    }
    return code;
}
#define xmm_operand(po, code, vi, hw) \
    xmm_operand_in(po, code, vi, XMM_SCRATCH, hw)

DEFINEFN
code_t *
psyco_xmm_to_reg(PsycoObject *po, code_t *code, vinfo_t *vi)
{
    reg_t xmm = RUNTIME_REG(vi), rg;
    REG_NUMBER(po, xmm) = NULL;
    SET_RUNTIME_REG_TO_NONE(vi);
    NEED_FREE_REG(rg);
    MOVQ_QR_XMM(rg, XMM_HW(xmm));
    REG_NUMBER(po, rg) = vi;
    SET_RUNTIME_REG_TO(vi, rg);
    return code;
}

DEFINEFN
code_t *
psyco_xmm_store(PsycoObject *po, code_t *code)
{
    reg_t rg;
    for (rg = REG_X64_XMM8; rg <= REG_X64_XMM14; rg++) {
        vinfo_t *vi = REG_NUMBER(po, rg);
        if (vi != NULL && RUNTIME_STACK(vi) == RUNTIME_STACK_NONE)
            SAVE_REG_VINFO(vi, rg);
    }
    po->xmm_call = XMM_CALL_STORED;
    return code;
}

DEFINEFN
void
psyco_xmm_forget(PsycoObject *po)
{
    reg_t rg;
    for (rg = REG_X64_XMM8; rg <= REG_X64_XMM14; rg++) {
        vinfo_t *vi = REG_NUMBER(po, rg);
        if (vi != NULL) {
            extra_assert(RUNTIME_STACK(vi) != RUNTIME_STACK_NONE);
            SET_RUNTIME_REG_TO_NONE(vi);
            REG_NUMBER(po, rg) = NULL;
        }
    }
    po->xmm_call = XMM_CALL_NONE;
}

DEFINEFN
bool
psyco_xmm_live(PsycoObject *po)
{
    reg_t rg;
    for (rg = REG_X64_XMM8; rg <= REG_X64_XMM14; rg++)
        if (REG_NUMBER(po, rg) != NULL)
            return true;
    return false;
}

#if ALL_CHECKS
DEFINEFN
code_t *
psyco_clobber_xmm(code_t *code)
{
    int hw;
    MOV_R_I(REG_TRANSIENT_2, 0x7FF0BAD0BAD0BAD0L);
    for (hw = XMM_HW(REG_X64_XMM8); hw <= XMM_HW(REG_X64_XMM14); hw++)
        MOVQ_XMM_QR(hw, REG_TRANSIENT_2);
    return code;
}

DEFINEFN
bool
psyco_xmm_may_call(PsycoObject *po)
{
    return po->xmm_call != XMM_CALL_NONE || !psyco_xmm_live(po);
}
#endif

/* load 'vi', run-time or a known double, into XMM register 'hw' */
static code_t *
xmm_load_any(PsycoObject *po, code_t *code, int hw, vinfo_t *vi)
{
    if (is_compiletime(vi->source)) {
        MOV_R_I(REG_TRANSIENT_1, CompileTime_Get(vi->source)->value);
        MOVQ_XMM_QR(hw, REG_TRANSIENT_1);
    }
    else if (!RUNTIME_REG_IS_NONE(vi) && REG_IS_XMM(RUNTIME_REG(vi)))
        MOVAPD_XMM_XMM(hw, XMM_HW(RUNTIME_REG(vi)));
    else
        code = xmm_load(po, code, hw, vi);
    return code;
}

DEFINEFN
vinfo_t *
psyco_float_op(PsycoObject *po, int op, vinfo_t *a, vinfo_t *b)
{
    reg_t rg;
    int hw_b;
    BEGIN_CODE
    NEED_FREE_XMM(rg); /* first: it may move a or b to the stack */
    code = xmm_load_any(po, code, XMM_HW(rg), a);
    code = xmm_operand(po, code, b, &hw_b);
    switch (op) {
        case FLOAT_OP_ADD:
            ADDSD_XMM_XMM(XMM_HW(rg), hw_b);
            break;
        case FLOAT_OP_SUB:
            SUBSD_XMM_XMM(XMM_HW(rg), hw_b);
            break;
        case FLOAT_OP_MUL:
            MULSD_XMM_XMM(XMM_HW(rg), hw_b);
            break;
        default:
            DIVSD_XMM_XMM(XMM_HW(rg), hw_b);
            break;
    }
    END_CODE
    return new_rtvinfo(po, rg, false, false);
}

DEFINEFN
vinfo_t *
psyco_float_neg_abs(PsycoObject *po, bool neg, vinfo_t *a)
{
    reg_t rg;
    BEGIN_CODE
    NEED_FREE_XMM(rg);
    code = xmm_load_any(po, code, XMM_HW(rg), a);
    MOV_R_I(REG_TRANSIENT_1,
            neg ? (long)0x8000000000000000UL : (long)0x7FFFFFFFFFFFFFFFUL);
    MOVQ_XMM_QR(XMM_SCRATCH, REG_TRANSIENT_1);
    if (neg)
        XORPD_XMM_XMM(XMM_HW(rg), XMM_SCRATCH);
    else
        ANDPD_XMM_XMM(XMM_HW(rg), XMM_SCRATCH);
    END_CODE
    return new_rtvinfo(po, rg, false, false);
}

DEFINEFN
condition_code_t
psyco_float_cmp(PsycoObject *po, int py_op, vinfo_t *a, vinfo_t *b)
{
    int hw1, hw2;
    condition_code_t cc;
    BEGIN_CODE
    NEED_CC();
    if (py_op == Py_EQ || py_op == Py_NE) {
        /* equal needs ZF set and PF clear after ucomisd: cmpsd makes the
           answer one test instead (predicate 0 is false for a NaN, 4 true)
         */
        code = xmm_load_any(po, code, XMM_SCRATCH, a);
        code = xmm_operand_in(po, code, b, XMM_SCRATCH_2, &hw2);
        CMPSD_XMM_XMM_U8(XMM_SCRATCH, hw2, py_op == Py_EQ ? 0 : 4);
        MOVQ_QR_XMM(REG_TRANSIENT_1, XMM_SCRATCH);
        TEST_R_R(REG_TRANSIENT_1, REG_TRANSIENT_1);
        cc = CC_NE;
    }
    else {
        /* ucomisd x1, x2 sets CF if x1 < x2, ZF if equal, and all of
           CF, ZF and PF if unordered: "above" and "above or equal" are
           false for a NaN. a < b is b above a */
        bool swap = py_op == Py_LT || py_op == Py_LE;
        code = xmm_operand_in(po, code, swap ? b : a, XMM_SCRATCH_2, &hw1);
        code = xmm_operand_in(po, code, swap ? a : b, XMM_SCRATCH, &hw2);
        UCOMISD_XMM_XMM(hw1, hw2);
        cc = py_op == Py_LT || py_op == Py_GT ? CC_uG : CC_uGE;
    }
    END_CODE
    return cc;
}

/* the bits of run-time double 'vi' into REG_TRANSIENT_1 */
static code_t *
float_bits(PsycoObject *po, code_t *code, vinfo_t *vi)
{
    if (!RUNTIME_REG_IS_NONE(vi) && REG_IS_XMM(RUNTIME_REG(vi)))
        MOVQ_QR_XMM(REG_TRANSIENT_1, XMM_HW(RUNTIME_REG(vi)));
    else if (!RUNTIME_REG_IS_NONE(vi))
        MOV_R_R(REG_TRANSIENT_1, RUNTIME_REG(vi));
    else
        MOV_R_O(REG_TRANSIENT_1, REG_X64_RSP,
                STACK_POS_OFFSET(RUNTIME_STACK(vi)));
    return code;
}

DEFINEFN
condition_code_t
psyco_float_is_zero(PsycoObject *po, vinfo_t *vi)
{
    BEGIN_CODE
    NEED_CC();
    code = float_bits(po, code, vi);
    /* the bits shifted out of the sign: zero for +0.0 and -0.0 only */
    ADD_R_R(REG_TRANSIENT_1, REG_TRANSIENT_1);
    END_CODE
    return CC_E;
}

DEFINEFN
condition_code_t
psyco_float_is_normal(PsycoObject *po, vinfo_t *vi)
{
    BEGIN_CODE
    NEED_CC();
    code = float_bits(po, code, vi);
    /* the exponent field, 1 to 0x7FE for a normal double */
    ADD_R_R(REG_TRANSIENT_1, REG_TRANSIENT_1);
    SHIFT_RIGHT_BY(REG_TRANSIENT_1, 53);
    SUB_R_I8(REG_TRANSIENT_1, 1);
    CMP_I32_R(0x7FE, REG_TRANSIENT_1);
    END_CODE
    return CC_uL;
}

DEFINEFN
condition_code_t
psyco_float_is_positive_finite(PsycoObject *po, vinfo_t *vi)
{
    BEGIN_CODE
    NEED_CC();
    code = float_bits(po, code, vi);
    /* the bits of the doubles above zero and finite are 1 to those of
       DBL_MAX */
    SUB_R_I8(REG_TRANSIENT_1, 1);
    MOV_R_I(REG_TRANSIENT_2, 0x7FEFFFFFFFFFFFFFL);
    CMP_R_R(REG_TRANSIENT_2, REG_TRANSIENT_1);
    END_CODE
    return CC_uL;
}

DEFINEFN
vinfo_t *
psyco_float_sqrt(PsycoObject *po, vinfo_t *a)
{
    reg_t rg;
    int hw_a;
    BEGIN_CODE
    NEED_FREE_XMM(rg);
    code = xmm_operand(po, code, a, &hw_a);
    /* sqrtsd writes only the low half */
    XORPD_XMM_XMM(XMM_HW(rg), XMM_HW(rg));
    SQRTSD_XMM_XMM(XMM_HW(rg), hw_a);
    END_CODE
    return new_rtvinfo(po, rg, false, false);
}

DEFINEFN
vinfo_t *
psyco_float_xor_sign(PsycoObject *po, vinfo_t *a, vinfo_t *sign)
{
    reg_t rg;
    BEGIN_CODE
    NEED_FREE_XMM(rg);
    code = xmm_load_any(po, code, XMM_HW(rg), a);
    code = xmm_load_any(po, code, XMM_SCRATCH, sign);
    MOV_R_I(REG_TRANSIENT_1, (long)0x8000000000000000UL);
    MOVQ_XMM_QR(XMM_SCRATCH_2, REG_TRANSIENT_1);
    ANDPD_XMM_XMM(XMM_SCRATCH, XMM_SCRATCH_2);
    XORPD_XMM_XMM(XMM_HW(rg), XMM_SCRATCH);
    END_CODE
    return new_rtvinfo(po, rg, false, false);
}

DEFINEFN
vinfo_t *
psyco_float_from_word(PsycoObject *po, vinfo_t *w)
{
    reg_t rg;
    BEGIN_CODE
    NEED_FREE_XMM(rg);
    XORPD_XMM_XMM(XMM_HW(rg), XMM_HW(rg));
    if (RUNTIME_REG_IS_NONE(w)) {
        MOV_R_O(REG_TRANSIENT_1, REG_X64_RSP,
                STACK_POS_OFFSET(RUNTIME_STACK(w)));
        CVTSI2SD_XMM_QR(XMM_HW(rg), REG_TRANSIENT_1);
    }
    else
        CVTSI2SD_XMM_QR(XMM_HW(rg), RUNTIME_REG(w));
    END_CODE
    return new_rtvinfo(po, rg, false, false);
}

DEFINEFN
vinfo_t *
psyco_float_fval(PsycoObject *po, vinfo_t *floatobj)
{
    reg_t rg;
    vinfo_t *fval = vinfo_getitem(floatobj, iFLOAT_OB_FVAL);
    if (fval != NULL) {
        if (is_runtime(fval->source) && !RUNTIME_REG_IS_NONE(fval) &&
            REG_IS_XMM(RUNTIME_REG(fval)) &&
            XMM_FVAL(po, RUNTIME_REG(fval)) == fval)
            XMM_FVAL_USED(po, RUNTIME_REG(fval)) = po->insn_serial;
        return fval;
    }
    BEGIN_CODE
    NEED_FREE_XMM(rg);
    RTVINFO_IN_REG(floatobj);
    MOVSD_XMM_O(XMM_HW(rg), RUNTIME_REG(floatobj),
                offsetof(PyFloatObject, ob_fval));
    END_CODE
    fval = new_rtvinfo(po, rg, false, false);
    vinfo_setitem(po, floatobj, iFLOAT_OB_FVAL, fval);
    XMM_FVAL(po, rg) = fval;
    XMM_FVAL_USED(po, rg) = po->insn_serial;
    return fval;
}

/* Before a call or a switch that keeps the registers: each value in a
   register that also has its stack slot keeps only the slot, read back
   where it is next used, so only the others are pushed */
static void
regs_with_slots_dropped(PsycoObject *po)
{
    int i;
    for (i = 0; i < REG_TOTAL; i++) {
        vinfo_t *content = REG_NUMBER(po, i);
        if (content != NULL && RUNTIME_STACK(content) != RUNTIME_STACK_NONE) {
            SET_RUNTIME_REG_TO_NONE(content);
            REG_NUMBER(po, i) = NULL;
        }
    }
}

DEFINEFN void
le_body_push_r(PsycoObject *po, code_t **pcode, reg_t r)
{
    code_t *code = *pcode;
    if (r == REG_X64_RSP) {
        LEA_R_O(REG_TRANSIENT_1, REG_X64_RSP, 0);
        r = REG_TRANSIENT_1;
    }
    MOV_O_R(REG_X64_RSP, -8, r);
    *pcode = code;
}

/* In a body (LE_BODY_STACK), the stack pointer is at the return address
   of the resume's call, 8 more than a multiple of 16 (generators.h). A
   C call pushes the frame base, then its 'nwords' stack arguments,
   copied from the body's frame, 'base' below its frame base in R12;
   with none, the thread's current_frame is set. */
DEFINEFN code_t *
psyco_body_call_enter(PsycoObject *po, code_t *code, int nwords, long base)
{
    int k;
    po->real_stack++;
    PUSH_R(REG_X64_R12);
    if (nwords == 0)
        STORE_CURRENT_FRAME();
    else {
        if (nwords & 1)
            LEA_R_O(REG_X64_RSP, REG_X64_RSP, -8);
        for (k = nwords; k--;)
            PUSH_O(REG_X64_R12, k * (int)sizeof(long) - base);
    }
    po->real_stack--;
    po->body_words = nwords + (nwords & 1) + 1;
    return code;
}

/* back from that call: R12 is kept by C */
DEFINEFN code_t *
psyco_body_call_leave(code_t *code, int nwords)
{
    LEA_R_O(REG_X64_RSP, REG_X64_RSP,
            (nwords + (nwords & 1) + 1) * (long)sizeof(long));
    return code;
}

/* A call of compiled code from a body pushes its 'nwords' words, its
   arguments and the frame base last, on the thread's stack, aligned:
   the padding first. Into R10, the frame base to push. */
static long
body_call_pad(int nwords)
{
    return (nwords & 1) ? 0 : (long)sizeof(long);
}
static code_t *
body_call_words(PsycoObject *po, code_t *code, int nwords)
{
    if (body_call_pad(nwords))
        LEA_R_O(REG_X64_RSP, REG_X64_RSP, -body_call_pad(nwords));
    MOV_R_R(REG_X64_R10, REG_X64_R12);
    po->body_words = nwords + (int)(body_call_pad(nwords) / sizeof(long));
    return code;
}

/* the word at source 'src' loaded into 'reg', from the body's frame,
   where the stack pointer as written, at the depth the words were counted
   from, is 'seg_at' above R12 */
#define LOAD_SEG_SOURCE(src, reg, seg_at)                                   \
    do {                                                                    \
        if (is_compiletime(src))                                            \
            MOV_R_I(reg, CompileTime_Get(src)->value);                      \
        else if (RSOURCE_REG_IS_NONE(src))                                  \
            MOV_R_O(reg, REG_X64_R12, (seg_at) - (long)RSOURCE_STACK(src)); \
        else                                                                \
            MOV_R_R(reg, getreg(src));                                      \
    } while (0)

/* the word at run-time source 'src' pushed on the thread's stack, from
   the body's frame as LOAD_SEG_SOURCE (po->real_stack set) */
#define PUSH_SEG_SOURCE(src, seg_at)                                  \
    do {                                                              \
        if (RSOURCE_REG_IS_NONE(src)) {                               \
            extra_assert(getstack(src) != RUNTIME_STACK_NONE);        \
            PUSH_O(REG_X64_R12, (seg_at) - (long)RSOURCE_STACK(src)); \
        }                                                             \
        else {                                                        \
            PUSH_R(getreg(src));                                      \
        }                                                             \
    } while (0)

/* back in the body after that call, its words and padding still pushed:
   its frame base from the word above the return address, which a callee
   that resumes another body, or a compile that moves this one's frame,
   may have changed R12 from, and the stack pointer back. Changes R12 only,
   so that a return keeps its registers (returns.h). */
static code_t *
compiled_call_back(code_t *code, int nwords)
{
    MOV_R_O(REG_X64_R12, REG_X64_RSP, 0);
    LEA_R_O(REG_X64_RSP, REG_X64_RSP,
            nwords * (long)sizeof(long) + body_call_pad(nwords));
    return code;
}

/* the stack pointer, less 'below', compared with the thread's word at
   'limit_at'. Changes R10 where it isn't the stack pointer itself. */
static code_t *
call_stack_compare(PsycoObject *po, code_t *code, long below, long limit_at)
{
    if (below != 0 && LE_BODY_CODE(po)) {
        /* copied first: an address from the stack pointer is one in the
           body's frame (LE_BODY_ADDRESS) */
        MOV_R_R(REG_TRANSIENT_1, REG_X64_RSP);
        LEA_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1, -below);
        CMP_R_FS(REG_TRANSIENT_1, limit_at);
    }
    else if (below != 0) {
        LEA_R_O(REG_TRANSIENT_1, REG_X64_RSP, -below);
        CMP_R_FS(REG_TRANSIENT_1, limit_at);
    }
    else
        CMP_R_FS(REG_X64_RSP, limit_at);
    return code;
}

DEFINEFN code_t *
psyco_call_record_nop(PsycoObject *po, code_t *code)
{
    long distance = (code_t *)po->call_record - (code + CALL_RECORD_NOP_SIZE);
    /* set for each call a body makes, so never 0 there */
    if (LE_BODY_CODE(po))
        ((le_call_record_t *)po->call_record)->body_above = po->body_words;
    po->body_words = 0;
    po->call_record = NULL;
    po->pr.call_noted = 0;
    WRITE_1(0x0F); /* nopl disp32(%rip) */
    WRITE_1(0x1F);
    WRITE_1(0x05);
    WRITE_32BIT(distance);
    le_reloc_note(code - 4, LE_RELOC_DATA, 4);
    return code;
}

DEFINEFN code_t *
psyco_call_replay_here(PsycoObject *po, code_t *code)
{
    le_call_record_t *record = po->call_record;
    po->call_replay = 0;
    if (record != NULL)
        code = psyco_call_record_nop(po, code);
    po->code = code;
    psyco_handoff_point(po, record);
    return po->code;
}

DEFINEFN le_call_record_t *
psyco_call_record_at(code_t *ip)
{
    int32_t distance;
    if (ip[0] != 0x0F || ip[1] != 0x1F || ip[2] != 0x05)
        return NULL;
    memcpy(&distance, ip + 3, sizeof distance);
    return (le_call_record_t *)(ip + CALL_RECORD_NOP_SIZE + distance);
}

static vinfo_t *
run_time_result(PsycoObject *po, int flags)
{
    reg_t rg;
    BEGIN_CODE
    if ((flags & CfReturnTypeMask) == CfReturnTypeDouble) {
        NEED_FREE_XMM(rg);
        MOVAPD_XMM_XMM(XMM_HW(rg), REG_X64_XMM0);
    }
    else if ((flags & CfReturnTypeMask) == CfReturnTypeInt) {
        NEED_FREE_REG(rg);
        if (flags & CfReturnUnsigned) {
            MOVZX_QR_DR(
                rg,
                REG_X64_RAX); /* mov unsigned (zero extended) from EAX to rg */
        }
        else {
            MOVSX_QR_DR(
                rg,
                REG_X64_RAX); /* mov signed (sign extended) from EAX to rg */
        }
    }

    else {
        NEED_FREE_REG(rg);
        MOV_R_R(rg, REG_X64_RAX);
    }
    END_CODE
    return new_rtvinfo(po, rg, flags & CfNewRef, flags & CfNotNegative);
}

DEFINEFN vinfo_t *
run_time_call(PsycoObject *po, void *c_function, vinfo_t *vtarget, int flags,
              int arg_count, char argtags[], long args[],
              int total_output_array_size)
{
    int stackbase, i, double_arg_count, double_arg_i, int_arg_i;
    bool handoff;
    le_call_record_t *record;
    vinfo_t *vresult;
    BEGIN_CODE
    NEED_CC();
    code = psyco_xmm_store(po, code);
    stackbase = po->stack_depth;
    po->stack_depth += total_output_array_size;
    psyco_stack_seen(po);
    /* every word of the arrays is written before it is read: an output
       array's by the callee, an input array's below */
    STACK_CORRECTION(total_output_array_size);
    /* input arrays are filled now, before any argument register is set,
       their first words deepest; args[i] becomes the run-time source of
       the first. Empty items and the pad word are zeros, as nothing else
       writes them. */
    for (i = 0; i < arg_count; i++) {
        vinfo_array_t *array;
        int j;
        if (argtags[i] != 'i')
            continue;
        array = (vinfo_array_t *)args[i];
        stackbase += INPUT_ARRAY_BYTES(array->count);
        if (array->count & 1)
            SAVE_IMMED_TO_EBP_BASE(0, stackbase - array->count * sizeof(long));
        for (j = 0; j < array->count; j++) {
            vinfo_t *v = array->items[j];
            long at = stackbase - j * sizeof(long);
            Source src;
            if (v == NULL) {
                SAVE_IMMED_TO_EBP_BASE(0, at);
                continue;
            }
            src = v->source;
            if (is_compiletime(src))
                SAVE_IMMED_TO_EBP_BASE(CompileTime_Get(src)->value, at);
            else if (RSOURCE_REG_IS_NONE(src) || REG_IS_XMM(getreg(src))) {
                /* an XMM register's value is in its slot (psyco_xmm_store) */
                LOAD_REG_FROM_EBP_BASE(REG_TRANSIENT_1, getstack(src));
                SAVE_REG_TO_EBP_BASE(REG_TRANSIENT_1, at);
            }
            else
                SAVE_REG_TO_EBP_BASE(getreg(src), at);
            CODE_ROOM_IN_BLOCK();
        }
        args[i] = (long)RunTime_NewStack(stackbase, false, false);
    }
    for (i = 0, double_arg_count = 0; i < arg_count; i++) {
        if (argtags[i] == 'd' || argtags[i] == 'D') {
            double_arg_count++;
        }
    }
    extra_assert(double_arg_count <= arg_count);
    /* a call that can be walked over (one that may run Python, walk, or
       collect inside an allocation) has the frame base above its return
       address, where stack arguments would go */
    extra_assert(
        ((flags & CfNoPython) && !(flags & CfWalks) && !po->pr.call_noted) ||
        arg_count - double_arg_count <= argument_reg_table_len);
    extra_assert(double_arg_count <= 8); /* xmm0-xmm7 */
    /* the padding that aligns the call stays after it, as an unused slot,
       so the calls after it at the same depth need none; the next merge
       point or return drops it. A call with stack arguments pads and pops
       with them (BEGIN_CALL), as do the calls on a conditional path
       (decref_dealloc_calling), which must leave the depth as it was;
       this one is only reached from straight-line code. */
    if (arg_count - double_arg_count <= argument_reg_table_len) {
        /* with room for the frame base BEGIN_CALL pushes */
        int base = LE_BODY_CODE(po) ? 0 : sizeof(long);
        int pad = (16 - ((STACK_DEPTH_SINCE_CALL() + base) % 16)) % 16;
        STACK_CORRECTION(pad);
        po->stack_depth += pad;
        psyco_stack_seen(po);
    }
    /* a call that runs no Python is noted where a collection can run in
       it, whose finalisers can walk the frames: the thread's
       current_frame is set for it too, as for one that walks */
    handoff = po->pr.call_noted && po->pr.co != NULL;
    record = po->call_record; /* the marker after the call takes it */
    BEGIN_CALL_STORING(arg_count - double_arg_count, !(flags & CfNoPython) ||
                                                         (flags & CfWalks) ||
                                                         po->pr.call_noted);
    /* SysV numbers integer and floating-point arguments separately: an
       integer argument's register is chosen by its position among the
       integer arguments only (int_arg_i), not by its overall position */
    for (i = arg_count, double_arg_i = double_arg_count - 1,
        int_arg_i = arg_count - double_arg_count;
         i--;) {
        if (argtags[i] != 'd' && argtags[i] != 'D')
            int_arg_i--;
        switch (argtags[i]) {
            case 'v':
                CALL_SET_ARG_FROM_RT(((vinfo_t *)args[i])->source, int_arg_i);
                break;
            case 'r':
            case 'i':
                CALL_SET_ARG_FROM_STACK_REF(args[i], int_arg_i);
                break;
            case 'a':
            case 'A': {
                vinfo_array_t *array = (vinfo_array_t *)args[i];
                bool with_reference = (argtags[i] == 'A');
                int j = array->count;
                while (j > 0) {
                    stackbase += sizeof(long);
                    array->items[--j] = vinfo_new(
                        RunTime_NewStack(stackbase, with_reference, false));
                }
                if (array->count == 0)
                    /* nothing to point at (an empty array is NullArray,
                       whose items[0] isn't a vinfo) */
                    CALL_SET_ARG_IMMED(0, int_arg_i);
                else
                    CALL_SET_ARG_FROM_STACK_REF(array->items[0]->source,
                                                int_arg_i);
                break;
            }
            case 'd':
                CALL_SET_ARG_FROM_RT_DOUBLE(((vinfo_t *)args[i])->source,
                                            double_arg_i);
                double_arg_i--;
                break;
            case 'D':
                CALL_SET_ARG_IMMED_DOUBLE(args[i], double_arg_i);
                double_arg_i--;
                break;
            case 'l':
                CALL_SET_ARG_IMMED(args[i], int_arg_i);
                break;
            default:
                printf("var_call: unsupported '%c'\n", argtags[i]);
                abort();
        }
    }
    if (vtarget != NULL) {
        /* the arguments are set, and the address is in a callee-saved
           register or the stack (iencoding.h) */
        Source s = vtarget->source;
        if (RSOURCE_REG_IS_NONE(s))
            MOV_R_O(REG_TRANSIENT_2, REG_X64_RSP,
                    STACK_POS_OFFSET(RSOURCE_STACK(s)));
        else
            MOV_R_R(REG_TRANSIENT_2, getreg(s));
    }
    /* a call with a record can hand the frame to ceval: the code
       after it is compiled again by a replay to here, going on in ceval
       from the next instruction (dispatcher.c:psyco_handoff_point) */
    END_CALL_I_OR_R_THEN(
        c_function, REG_TRANSIENT_2, if (handoff) {
            po->code = code;
            psyco_handoff_point(po, record);
            code = po->code;
        });
    END_CODE
    psyco_xmm_forget(po);
    po->pr.call_noted = 0;
    vresult = run_time_result_check(po, flags);
    if (vresult != VINFO_OK) {
        return vresult;
    }
    if (flags & CfNoReturnValue) {
        if (flags & CfNewRef) {
            BEGIN_CODE
            DEC_OB_REFCNT(REG_X64_RAX);
            END_CODE
        }
        return VINFO_OK;
    }
    if (flags & CfReturnPair) {
        reg_t rg;
        BEGIN_CODE
        NEED_FREE_REG_COND(rg, rg != REG_X64_RAX);
        MOV_R_R(rg, REG_X64_RDX);
        END_CODE
        po->call_second = new_rtvinfo(po, rg, false, false);
    }
    return run_time_result(po, flags);
}

/* the callee clobbers the XMM registers: spill them, and update the
   copies in 'argsources' of the sources of values that were in one */
static code_t *
xmm_spill_args(PsycoObject *po, code_t *code, Source argsources[],
               int argcount)
{
    vinfo_t *live[REG_X64_XMM14 - REG_X64_XMM8 + 1];
    Source before[REG_X64_XMM14 - REG_X64_XMM8 + 1];
    int i, k, n = 0;
    reg_t rg;
    for (rg = REG_X64_XMM8; rg <= REG_X64_XMM14; rg++)
        if (REG_NUMBER(po, rg) != NULL) {
            live[n] = REG_NUMBER(po, rg);
            before[n] = live[n]->source;
            n++;
        }
    XMM_SPILL();
    for (i = 0; i < argcount; i++)
        for (k = 0; k < n; k++)
            if (argsources[i] == before[k])
                argsources[i] = live[k]->source;
    return code;
}

static vinfo_t *
return_received(PsycoObject *po, le_returns_t *t, int k,
                vinfo_t *const *shared, int nshared, vinfo_t **writes);
static int
return_context(PsycoObject *po, vinfo_t *retval, Source *retsource, bool lives,
               bool instances);
DEFINEFN
vinfo_t *
psyco_call_psyco(PsycoObject *po, CodeBufferObject *codebuf,
                 le_returns_t *returns, Source argsources[], int argcount,
                 int through_c, vinfo_t *vfunc, vinfo_t *const *shared,
                 int nshared, vinfo_t **writes)
{
    vinfo_t *written = NULL;
    /* this is a simplified version of psyco_generic_call() which
        assumes Psyco's calling convention instead of the C's. */
    int i;
    bool ccflags;
    int initial_stack_depth;
    int stack_correction;
    long reg_pos[REG_TOTAL];
    vinfo_t *vresult;
    le_return_site_t *site;
    code_t *ret, *zero, *call_at;
    int context = 0;
    bool body;

    po->pr.python_call = 1;
    LE_TYPES_MAY_CHANGE(po);
    BEGIN_CODE
    /* cannot use NEED_CC(): it might clobber one of the registers
       mentioned in argsources */
    ccflags = HAS_CCREG(po);
    if (ccflags)
        PUSH_CC();
    code = xmm_spill_args(po, code, argsources, argcount);

    /* PUSH RTs with reg set */
    regs_with_slots_dropped(po);
    for (i = 0; i < REG_TOTAL; i++) {
        vinfo_t *content = REG_NUMBER(po, i);
        reg_pos[i] = RUNTIME_STACK_NONE;
        if (content != NULL) {
            PUSH_R(i);
            psyco_inc_stackdepth(po);
            reg_pos[i] = po->stack_depth;
        }
    }
    END_CODE
    po->call_callee = vfunc;
    psyco_call_record_new(po, true, true,
                          psyco_call_lasti(po->pr.co, po->pr.next_instr),
                          reg_pos);
    po->call_callee = NULL;
    site = po->call_record != NULL ? LE_RETURN_SITE_OF(po->call_record) : NULL;
    BEGIN_CODE

    /* add 16 byte aligned stack: the arguments and the frame base are
       pushed */
    do {
        stack_correction =
            (16 - ((((argcount + 1) * sizeof(long)) +
                    STACK_DEPTH_SINCE_CALL() + INITIAL_STACK_DEPTH) %
                   16)) %
            16;
    } while (0);
    body = LE_BODY_CODE(po);
    if (body) {
        /* the same words, on the thread's stack */
        long seg_depth = po->stack_depth;
        long seg_at = seg_depth - FRAME_BASE_OFFSET();
        po->real_stack++;
        code = body_call_words(po, code, argcount + 1);
        for (i = 0; i < argcount; i++) {
            PUSH_SEG_SOURCE(argsources[i], seg_at);
            CODE_ROOM_IN_BLOCK();
        }
        PUSH_R(REG_X64_R10);
        po->real_stack--;
        po->stack_depth = seg_depth + stack_correction;
        initial_stack_depth = po->stack_depth;
        po->stack_depth += (argcount + 1) * sizeof(long);
        goto call;
    }
    STACK_CORRECTION(stack_correction);
    po->stack_depth += stack_correction;
    psyco_stack_seen(po);
    initial_stack_depth = po->stack_depth;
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
        psyco_inc_stackdepth(po);
        CODE_ROOM_IN_BLOCK();
    }
    PUSH_FRAME_BASE();

call:
    call_at = code;
    CALL_I_HERE(codebuf->codestart);
    /* the callee returns with a plain ret: its arguments and the frame
       base are still pushed, and go below */
    ret = po->call_end;
    zero = code;
    /* the block ends at the call, with a jump to its site's chain, over
       which the inline context's test and code are written when it first
       returns (returns.h); while respawning, nothing written here stays */
    if (site != NULL)
        JUMP_TO(site->code + LE_SITE_STUB);
    END_CODE

    /* A version for a context, compiled by a respawn from here, starts
       here, with the context in respawn_value (returns.h) */
    if (detect_respawn(po))
        context = psyco_respawn_context(po);
    else {
        extra_assert(site != NULL && !is_respawning(po));
        psyco_return_site_init(po, site, returns, ret, zero, -1);
        /* touched at marks (codemanager.h): a rel32 call, or a 10-byte
           mov of the address into R10 and a 3-byte call of R10 */
        if (ret - call_at == 5 || ret - call_at == 13)
            le_touch_add_call(ret, ret - call_at == 13, codebuf->piece);
        le_return_site_wants_room(site, po->code);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&EStop)), NULL);
        return NULL;
    }
    BEGIN_CODE
    if (body)
        code = compiled_call_back(code, argcount + 1);
    /* the caller removes the arguments, the frame base and the padding */
    STACK_CORRECTION(initial_stack_depth - stack_correction - po->stack_depth);
    po->stack_depth = initial_stack_depth - stack_correction;
    /* POP RTs with reg set */
    for (i = REG_TOTAL - 1; i >= 0; i--) {
        vinfo_t *content = REG_NUMBER(po, i);
        if (content != NULL) {
            POP_R(i);
            psyco_dec_stackdepth(po);
        }
    }

    if (ccflags)
        POP_CC();
    END_CODE

    if (context == LE_RETURN_ERROR) {
        /* the exception path, the error's version */
        if (psyco_c_level_leave(po, through_c))
            PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)),
                               NULL);
        return NULL;
    }
    /* leave the depth counted by the caller (psyco_call_pyfunc), with the
       result received */
    vresult = return_received(po, returns, context, shared, nshared, &written);
    if (!psyco_c_level_leave(po, through_c)) {
        vinfo_decref(vresult, po);
        vinfo_xdecref(written, po);
        return NULL;
    }
    /* only a call that shares instances is given writes */
    psyco_assert(written == NULL || writes != NULL);
    if (writes != NULL)
        *writes = written;
    return vresult;
}

/* the ways a resume goes on at a yield (generators.h): a value sent, an
   object. The error context raises the exception set. */
static le_returns_t gen_resumes = {.count = 1};

#define TOP_AT(field) \
    (-(long)sizeof(le_gen_top_t) + (long)offsetof(le_gen_top_t, field))

/* a short forward jump on 'cc' over what follows, landed by
   SHORT_LAND */
#define SHORT_OVER(cc, at)    \
    do {                      \
        WRITE_1(0x70 | (cc)); \
        WRITE_1(0);           \
        (at) = code;          \
    } while (0)
#define SHORT_LAND(at) ((at)[-1] = (code_t)(code - (at)))

DEFINEFN code_t *
psyco_gen_frame_in(code_t *code)
{
    MOV_R_O(REG_X64_R12, REG_X64_R11, offsetof(le_gen_words_t, stack));
    LEA_R_O(REG_X64_R12, REG_X64_R12, -(long)sizeof(le_gen_top_t));
    return code;
}

DEFINEFN vinfo_t *
psyco_gen_frame_base(PsycoObject *po)
{
    reg_t rg;
    vinfo_t *v;
    BEGIN_CODE
    NEED_FREE_REG(rg);
    LOAD_FRAME_BASE(rg);
    v = new_rtvinfo(po, rg, false, true);
    END_CODE
    return v;
}

/* The tiny stack whose top is at R12 back to this thread's free list of
   its class, as le_gen_stack_free gives it back, its words naming no
   stack (le_gen_no_stack). Its memory stays as it is until this thread
   takes a stack again, so the body's frame is still read until it
   returns. The words returned are kept: the scratch registers and RAX,
   pushed. */
static code_t *
gen_stack_free(code_t *code, PsycoObject *po)
{
    reg_t head = REG_TRANSIENT_1, other = REG_TRANSIENT_2,
          cls = REG_FUNCTIONS_RETURN;
    PUSH_R(cls);
    psyco_inc_stackdepth(po);
    /* its header, the class's size below its address */
    LEA_R_O(head, REG_X64_R12, sizeof(le_gen_top_t));
    MOV_R_O(other, REG_X64_R12, offsetof(le_gen_top_t, size));
    SUB_R_R(head, other);
    /* off the ring of stacks handed out */
    MOV_R_O(other, head, offsetof(le_gen_pool_head_t, next));
    MOV_R_O(cls, head, offsetof(le_gen_pool_head_t, prev));
    MOV_O_R(cls, offsetof(le_gen_pool_head_t, next), other);
    MOV_O_R(other, offsetof(le_gen_pool_head_t, prev), cls);
    /* onto its class's free list, at the thread pointer's offset */
    MOVSX_QR_DO(cls, head, offsetof(le_gen_pool_head_t, cls));
    SHIFT_LEFT_BY(cls, 3);
    MOV_R_FS(other, 0);
    ADD_R_R(other, cls);
    MOV_R_O(cls, other, le_gen_free_lists_at);
    MOV_O_R(head, offsetof(le_gen_pool_head_t, next), cls);
    MOV_O_I32(head, offsetof(le_gen_pool_head_t, prev), 0);
    MOV_O_R(other, le_gen_free_lists_at, head);
    MOV_R_O(other, REG_X64_R12, offsetof(le_gen_top_t, owner));
    MOV_R_I(head, (long)le_gen_no_stack);
    MOV_O_R(other, offsetof(le_gen_words_t, stack), head);
    POP_R(cls);
    psyco_dec_stackdepth(po);
    return code;
}

DEFINEFN code_t *
psyco_gen_body_return(PsycoObject *po, Source retval, int context)
{
    code_t *code;
    BEGIN_CODE
    if (retval != SOURCE_DUMMY)
        LOAD_REG_FROM(retval, REG_FUNCTIONS_RETURN);
    code = gen_stack_free(code, po);
    RETURN_CONTEXT_SET(context);
    RET();
    po->stack_depth = 0;
    END_CODE
    code = po->code;
    PsycoObject_Delete(po);
    return code;
}

/* The code a resume calls, at 'code': onto the body's stack, then the
   context's code, as after a call; '*zero' where the value's goes on */
static code_t *
gen_resume_point(PsycoObject *po, code_t *code, le_return_site_t *site,
                 code_t **ret, code_t **zero)
{
    /* a resume in another context, from LE_GEN_THROW_ENTRY bytes before:
       on the body's stack, with its frame base pushed as after a call for
       the site's chain and the versions it reaches (returns.h) */
    code_t *other = code;
    code = psyco_gen_frame_in(code);
    REAL_PUSH_R(REG_X64_R12);
    JUMP_TO(site != NULL ? site->code + LE_SITE_STUB : code);
    JUMP_TO(other);
    *ret = code;
    /* the frame base pushed there is the only word above the resume's
       return address */
    po->body_words = 1;
    CALL_RECORD_HERE();
    code = psyco_gen_frame_in(code);
    *zero = code;
    return code;
}

DEFINEFN int
psyco_gen_yield(PsycoObject *po, vinfo_t *vvalue, vinfo_t **sent,
                bool await_pause)
{
    int i, k, context = 0;
    bool ccflags = false, pushed = false;
    code_t *lea_end;
    long reg_pos[REG_TOTAL];
    le_return_site_t *site;
    code_t *ret, *zero;
    long base;
    Source s;
    /* an entry made for a paused body (generators.h:le_gen_pause_t): only
       the resume is compiled, its frame laid out as after the yield, with
       nothing in registers */
    bool resume_only = po->pr.resume_only;
    if (resume_only) {
        extra_assert(!HAS_CCREG(po));
        for (i = 0; i < REG_TOTAL; i++) {
            extra_assert(REG_NUMBER(po, i) == NULL);
            reg_pos[i] = RUNTIME_STACK_NONE;
        }
    }
    else {
        /* the value in its return context, its parts in their registers,
           before any register is kept: making it may call */
        if (await_pause) {
            /* an object, a reference of its own for the resumer */
            if (!compute_vinfo(vvalue, po))
                return -1;
            psyco_incref_v(po, vvalue);
            s = vvalue->source;
            k = LE_GEN_AWAIT_PAUSE;
        }
        else
            k = return_context(po, vvalue, &s, true, false);
        if (k < 0)
            return -1;
        /* context 0 is an object, made there (le_returns_of) */
        extra_assert(k > 0 || s != SOURCE_DUMMY);
        BEGIN_CODE
        ccflags = HAS_CCREG(po);
        if (ccflags)
            PUSH_CC();
        XMM_SPILL();
        /* RAX brings the value sent: not kept, so the pops after don't
           undo it */
        NEED_REGISTER(REG_X64_RAX);
        /* each value only in a register stored in a slot of its own, in
           the body's frame, where the resume leaves it until it is used */
        regs_with_slots_dropped(po);
        for (i = 0; i < REG_TOTAL; i++) {
            reg_pos[i] = RUNTIME_STACK_NONE;
            NEED_REGISTER(i);
        }
        END_CODE
    }
    /* the call address is a return address: the yield's record follows
       it, with the site each way to resume goes through */
    psyco_yield_record_new(po, psyco_call_lasti(po->pr.co, po->pr.next_instr),
                           reg_pos);
    if (po->call_record != NULL) {
        le_call_record_t *r = po->call_record;
        r->await_pause = await_pause;
        r->yield_from =
            le_yield_is_from(r->frame[0].f_code, r->frame[0].f_lasti);
    }
    site = po->call_record != NULL ? LE_RETURN_SITE_OF(po->call_record) : NULL;
    if (resume_only) {
        BEGIN_CODE
        code = gen_resume_point(po, code, site, &ret, &zero);
        /* kept where a move of the code finds it */
        psyco_gen_resume_only_at = le_piece_alloc(sizeof(code_t *));
        *psyco_gen_resume_only_at = ret;
        LE_RELOC_SLOT(psyco_gen_resume_only_at);
        END_CODE
    }
    else {
        BEGIN_CODE
        if (s != SOURCE_DUMMY)
            LOAD_REG_FROM(s, REG_X64_RAX);
        /* where it goes on and its stack pointer stored, from the top at
           its frame base (generators.h:le_gen_top_t), the resumer's stack
           pointer loaded, and the return of the resume's call in context
           k */
        base = FRAME_BASE_OFFSET();
        LEA_R_O(REG_X64_R10, REG_X64_R12, -base);
        MOV_O_R(REG_X64_R12, offsetof(le_gen_top_t, sp), REG_X64_R10);
        MOV_R_O(REG_X64_R11, REG_X64_R12, offsetof(le_gen_top_t, owner));
        /* lea r10, [rip + to the place after the return]: within this
           code, which moves only as a whole */
        REX_ENCODING(true, REG_X64_R10, 0, 0);
        WRITE_1(0x8D);
        MODRM_ENCODING(0, REG_X64_R10, 5);
        WRITE_32BIT(0);
        lea_end = code;
        MOV_O_R(REG_X64_R11, offsetof(le_gen_words_t, call), REG_X64_R10);
        RETURN_CONTEXT_SET(k);
        RET(); /* the resumer removes what it pushed */
        /* resumed by a call at 'ret', with the words in R11 */
        code = gen_resume_point(po, code, site, &ret, &zero);
        *(int32_t *)(lea_end - 4) = (int32_t)(ret - lea_end);
        END_CODE
    }
    if (detect_respawn(po)) {
        /* a hand-off's replay enters from the site's stub, in any context,
           as another context's entry does (dispatcher.c:
           le_return_site_enter) */
        pushed = (po->respawn_value & LE_RESPAWN_HANDOFF) != 0;
        context = psyco_respawn_context(po);
    }
    else if (!is_respawning(po)) {
        extra_assert(site != NULL);
        psyco_return_site_init(po, site, &gen_resumes, ret, zero, 0);
    }
    BEGIN_CODE
    /* the frame base another context's entry pushed, on the thread's
       stack */
    if (context != 0 || pushed) {
        po->real_stack++;
        MOV_R_O(REG_X64_R12, REG_X64_RSP, 0);
        LEA_R_O(REG_X64_RSP, REG_X64_RSP, sizeof(long));
        po->real_stack--;
    }
    for (i = REG_TOTAL - 1; i >= 0; i--)
        if (REG_NUMBER(po, i) != NULL) {
            POP_R(i);
            psyco_dec_stackdepth(po);
        }
    if (ccflags)
        POP_CC();
    END_CODE
    if (context == LE_RETURN_ERROR)
        return 2;
    if (context == LE_GEN_THROW_IN)
        return 3;
    /* the resumer gives a new reference */
    *sent = run_time_result(po, CfReturnTypePtr | CfNewRef);
    return 1;
}

DEFINEFN void
psyco_gen_finished_store(PsycoObject *po, code_t *stub)
{
    BEGIN_CODE
    LEA_R_O(REG_X64_R10, REG_X64_RSP, FRAME_BASE_OFFSET());
    MOV_R_O(REG_X64_R10, REG_X64_R10, offsetof(le_gen_top_t, owner));
    MOV_R_I(REG_X64_R11, (long)stub);
    MOV_O_R(REG_X64_R10, offsetof(le_gen_words_t, call), REG_X64_R11);
    END_CODE
}
#undef TOP_AT
#undef SHORT_OVER
#undef SHORT_LAND

/* the word at run-time source 'src' pushed */
#define PUSH_SOURCE(src)                                               \
    do {                                                               \
        if (RSOURCE_REG_IS_NONE(src)) {                                \
            extra_assert(getstack(src) != RUNTIME_STACK_NONE);         \
            PUSH_O(REG_X64_RSP, STACK_POS_OFFSET(RSOURCE_STACK(src))); \
        }                                                              \
        else {                                                         \
            PUSH_R(getreg(src));                                       \
        }                                                              \
        psyco_inc_stackdepth(po);                                      \
    } while (0)

/* psyco_gen_resume_call, 'ventry' NULL: a call to the compiled code at
   'ventry' otherwise */
static vinfo_t *
call_on_frame(PsycoObject *po, vinfo_t *ventry, Source argsources[],
              int argcount, vinfo_t *vframe, le_returns_t *returns,
              int *context, code_t *running, int k)
{
    int i;
    bool ccflags;
    int initial_stack_depth;
    int stack_correction;
    long reg_pos[REG_TOTAL];
    /* a resume's two arguments go in registers, not on the stack */
    int npushed = ventry == NULL ? 0 : argcount;
    bool body;
    le_return_site_t *site;
    code_t *ret, *zero;
    Source sentry = ventry != NULL ? ventry->source : SOURCE_DUMMY;
    extra_assert(
        (ventry == NULL || is_runtime(sentry) || is_compiletime(sentry)) &&
        is_runtime(vframe->source));

    po->pr.python_call = 1;
    LE_TYPES_MAY_CHANGE(po);
    BEGIN_CODE
    ccflags = HAS_CCREG(po);
    if (ccflags)
        PUSH_CC();
    code = xmm_spill_args(po, code, argsources, argcount);
    regs_with_slots_dropped(po);
    for (i = 0; i < REG_TOTAL; i++) {
        vinfo_t *content = REG_NUMBER(po, i);
        reg_pos[i] = RUNTIME_STACK_NONE;
        if (content == NULL)
            continue;
        if (LE_BODY_CODE(po)) {
            /* in a body, to a slot of its own, where it stays until used */
            NEED_REGISTER(i);
            continue;
        }
        PUSH_R(i);
        psyco_inc_stackdepth(po);
        reg_pos[i] = po->stack_depth;
    }
    END_CODE
    psyco_call_record_new(po, returns != NULL, false,
                          psyco_call_lasti(po->pr.co, po->pr.next_instr),
                          reg_pos);
    site = returns != NULL && po->call_record != NULL
               ? LE_RETURN_SITE_OF(po->call_record)
               : NULL;
    *context = 0;
    BEGIN_CODE
    /* aligned as psyco_call_psyco's */
    stack_correction =
        (16 - ((((npushed + 1) * sizeof(long)) + STACK_DEPTH_SINCE_CALL() +
                INITIAL_STACK_DEPTH) %
               16)) %
        16;
    body = LE_BODY_CODE(po);
    if (body) {
        /* the same words, on the thread's stack (psyco_call_psyco) */
        long seg_depth = po->stack_depth;
        long seg_at = seg_depth - FRAME_BASE_OFFSET();
        po->real_stack++;
        code = body_call_words(po, code, npushed + 1);
        for (i = 0; i < npushed; i++) {
            PUSH_SEG_SOURCE(argsources[i], seg_at);
            CODE_ROOM_IN_BLOCK();
        }
        PUSH_R(REG_X64_R10);
        if (ventry == NULL) {
            LOAD_SEG_SOURCE(argsources[1], REG_X64_R11, seg_at);
            LOAD_SEG_SOURCE(argsources[0], REG_X64_RAX, seg_at);
        }
        else if (!is_compiletime(sentry))
            LOAD_SEG_SOURCE(sentry, REG_X64_RAX, seg_at);
        po->real_stack--;
        po->stack_depth = seg_depth + stack_correction;
        initial_stack_depth = po->stack_depth;
        po->stack_depth += (npushed + 1) * sizeof(long);
        goto call;
    }
    STACK_CORRECTION(stack_correction);
    po->stack_depth += stack_correction;
    psyco_stack_seen(po);
    initial_stack_depth = po->stack_depth;
    for (i = 0; i < npushed; i++) {
        PUSH_SOURCE(argsources[i]);
        CODE_ROOM_IN_BLOCK();
    }
    PUSH_FRAME_BASE();
    /* every register is saved and still holds what it did */
    if (ventry == NULL) {
        /* R11 first: no value is kept in it */
        LOAD_REG_FROM(argsources[1], REG_X64_R11);
        LOAD_REG_FROM(argsources[0], REG_X64_RAX);
    }
    else if (!is_compiletime(sentry)) {
        if (RSOURCE_REG_IS_NONE(sentry))
            MOV_R_O(REG_X64_RAX, REG_X64_RSP,
                    STACK_POS_OFFSET(RSOURCE_STACK(sentry)));
        else
            MOV_R_R(REG_X64_RAX, getreg(sentry));
    }

call:
    if (ventry == NULL) {
        /* the value sent in RAX and the words in R11; the call address
           loaded, 'running' stored in its place, and the call made as any
           compiled call, the context in R10: the code it reaches puts
           the body's frame base in R12 (psyco_gen_frame_in) */
        MOV_R_O(REG_X64_RCX, REG_X64_R11, offsetof(le_gen_words_t, call));
        MOV_R_I(REG_X64_RDX, (long)running);
        MOV_O_R(REG_X64_R11, offsetof(le_gen_words_t, call), REG_X64_RDX);
        if (k != 0) {
            /* another context's entry (generators.h) */
            LEA_R_O(REG_X64_RCX, REG_X64_RCX, -LE_GEN_THROW_ENTRY);
            RETURN_CONTEXT_SET(k);
        }
        CALL_R_HERE(REG_X64_RCX);
    }
    else if (is_compiletime(sentry)) {
        CALL_I_HERE(CompileTime_Get(sentry)->value);
    }
    else {
        CALL_R_HERE(REG_X64_RAX);
    }
    /* the arguments stay pushed until the callee has returned */
    ret = po->call_end;
    zero = code;
    /* as psyco_call_psyco's: the block ends at the call, the context it
       first returns in compiled into the room after it (returns.h) */
    if (site != NULL)
        JUMP_TO(site->code + LE_SITE_STUB);
    END_CODE
    if (returns != NULL) {
        if (detect_respawn(po))
            *context = psyco_respawn_context(po);
        else {
            extra_assert(site != NULL && !is_respawning(po));
            psyco_return_site_init(po, site, returns, ret, zero, -1);
            le_return_site_wants_room(site, po->code);
            PycException_Raise(po, vinfo_new(VirtualTime_New(&EStop)), NULL);
            return NULL;
        }
    }
    BEGIN_CODE
    if (body)
        code = compiled_call_back(code, npushed + 1);
    STACK_CORRECTION(initial_stack_depth - stack_correction - po->stack_depth);
    po->stack_depth = initial_stack_depth - stack_correction;
    for (i = REG_TOTAL - 1; i >= 0; i--) {
        vinfo_t *content = REG_NUMBER(po, i);
        if (content != NULL) {
            POP_R(i);
            psyco_dec_stackdepth(po);
        }
    }
    if (ccflags)
        POP_CC();
    END_CODE
    /* an error ends the step: NULL, with the exception set */
    if (*context == LE_RETURN_ERROR)
        return vinfo_new(CompileTime_New(0));
    if (*context == LE_GEN_AWAIT_PAUSE)
        return run_time_result(po, CfReturnTypePtr);
    if (*context != 0)
        return return_received(po, returns, *context, NULL, 0, NULL);
    return run_time_result(po, CfReturnTypePtr);
}

DEFINEFN
vinfo_t *
psyco_gen_resume_call(PsycoObject *po, Source argsources[2], vinfo_t *vwords,
                      code_t *running, int k, le_returns_t *returns,
                      int *context)
{
    return call_on_frame(po, NULL, argsources, 2, vwords, returns, context,
                         running, k);
}
#undef PUSH_SOURCE

DEFINEFN
code_t *
psyco_compute_cc(PsycoObject *po, code_t *code, reg_t reserved)
{
    int i;
    vinfo_t *v;
    condition_code_t cc;
    reg_t rg;
    for (i = 0; i < 2; i++) {
        v = po->ccregs[i];
        if (v == NULL)
            continue;
        cc = cc_from_vsource(v->source);

        NEED_FREE_BYTE_REG(rg, reserved, REG_NONE);
        LOAD_REG_FROM_CONDITION(rg, cc);

        v->source = RunTime_New(rg, false, true);
        REG_NUMBER(po, rg) = v;
        po->ccregs[i] = NULL;
    }
    return code;
}

/*****************************************************************/
/***   Emit common instructions                                ***/

DEFINEFN
vinfo_t *
bininstrgrp(PsycoObject *po, int group, bool ovf, bool nonneg, vinfo_t *v1,
            vinfo_t *v2)
{
    reg_t rg;
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(v1, rg);                      /* MOV rg, (v1) */
    COMMON_INSTR_FROM(group, rg, v2->source); /* XXX rg, (v2) */
    END_CODE
    if (ovf && runtime_condition_f(po, CC_O))
        return NULL; /* if overflow */
    return new_rtvinfo(po, rg, false, nonneg);
}

DEFINEFN
vinfo_t *
bint_add_i(PsycoObject *po, vinfo_t *rt1, long value2, bool unsafe)
{
    reg_t rg, dst;
    extra_assert(is_runtime(rt1->source));
    BEGIN_CODE
    if (!FITS_IN_32BITS(value2))
        NEED_CC(); /* the ADD below clobbers the flags (the LEA doesn't);
                      first, as it may take a free register */
    NEED_FREE_REG(dst);
    rg = getreg(rt1->source);
    if (rg == REG_NONE) {
        rg = dst;
        LOAD_REG_FROM(rt1->source, rg);
    }
    if ((value2 < -2147483648) || (value2 > 2147483647)) {
        MOV_R_I(REG_TRANSIENT_1, value2);
        ADD_R_R(REG_TRANSIENT_1, rg);
        MOV_R_R(dst, REG_TRANSIENT_1);
    }
    else {
        LOAD_REG_FROM_REG_PLUS_IMMED(dst, rg, value2);
    }
    END_CODE
    return new_rtvinfo(po, dst, false,
                       unsafe && value2 >= 0 && is_rtnonneg(rt1->source));
}

#define GENERIC_SHIFT_BY(rtmacro, nonneg)                \
    {                                                    \
        reg_t rg;                                        \
        extra_assert(0 < counter && counter < LONG_BIT); \
        BEGIN_CODE                                       \
        NEED_CC();                                       \
        COPY_IN_REG(v1, rg);                             \
        rtmacro(rg, counter);                            \
        END_CODE                                         \
        return new_rtvinfo(po, rg, false, nonneg);       \
    }

DEFINEFN
vinfo_t *
bininstrshift(PsycoObject *po, int group, bool nonneg, vinfo_t *v1,
              vinfo_t *v2)
{
    reg_t rg;
    BEGIN_CODE
    if (RSOURCE_REG(v2->source) != SHIFT_COUNTER) {
        NEED_REGISTER(SHIFT_COUNTER);
        LOAD_REG_FROM(v2->source, SHIFT_COUNTER);
    }
    NEED_CC_REG(SHIFT_COUNTER);
    DELAY_USE_OF(SHIFT_COUNTER);
    COPY_IN_REG(v1, rg);
    SHIFT_GENERICCL(rg, group); /* SHx rg, CL */
    END_CODE
    return new_rtvinfo(po, rg, false, nonneg);
}

DEFINEFN
vinfo_t *
bint_lshift_i(PsycoObject *po, vinfo_t *v1,
              int counter) GENERIC_SHIFT_BY(SHIFT_LEFT_BY, false)

    DEFINEFN vinfo_t *bint_rshift_i(PsycoObject *po, vinfo_t *v1, int counter)
        GENERIC_SHIFT_BY(SHIFT_SIGNED_RIGHT_BY, is_nonneg(v1->source))

            DEFINEFN vinfo_t *bint_urshift_i(PsycoObject *po, vinfo_t *v1,
                                             int counter)
                GENERIC_SHIFT_BY(SHIFT_RIGHT_BY, true)

                    DEFINEFN vinfo_t *bint_mul_i(PsycoObject *po, vinfo_t *v1,
                                                 long value2, bool ovf)
{
    reg_t rg;
    BEGIN_CODE
    NEED_CC();
    NEED_FREE_REG(rg);
    IMUL_IMMED_FROM_RT(v1->source, value2, rg);
    END_CODE
    if (ovf && runtime_condition_f(po, CC_O))
        return NULL;
    return new_rtvinfo(po, rg, false,
                       ovf && value2 >= 0 && is_rtnonneg(v1->source));
}

DEFINEFN
vinfo_t *
bininstrmul(PsycoObject *po, bool ovf, bool nonneg, vinfo_t *v1, vinfo_t *v2)
{
    reg_t rg;
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(v1, rg);              /* MOV rg, (v1) */
    IMUL_REG_FROM_RT(v2->source, rg); /* IMUL rg, (v2) */
    END_CODE
    if (ovf && runtime_condition_f(po, CC_O))
        return NULL; /* if overflow */
    return new_rtvinfo(po, rg, false, nonneg);
}

DEFINEFN
void
psyco_int_floor_divmod(PsycoObject *po, vinfo_t *a, vinfo_t *b, vinfo_t **pq,
                       vinfo_t **pm)
{
    reg_t rg;
    bool known = is_compiletime(b->source);
    long d = known ? CompileTime_Get(b->source)->value : 0;
    /* floor rounding gives the remainder the divisor's sign */
    bool m_nonneg = known ? d > 0 : is_nonneg(b->source);
    bool q_nonneg = m_nonneg && is_nonneg(a->source);
    extra_assert(!(known && is_compiletime(a->source)));
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RDX);
    LOAD_REG_FROM(a->source, REG_X64_RAX);
    CQO();
    if (known) {
        /* idiv truncates; the remainder needs the divisor added (and the
           quotient one taken) where it is non-zero and of the other sign */
        MOV_R_I(REG_TRANSIENT_1, d);
        IDIV_R(REG_TRANSIENT_1);
        TEST_R_R(REG_X64_RDX, REG_X64_RDX);
        BEGIN_SHORT_COND_JUMP(0, d > 0 ? CC_NS : CC_LE);
        if (pq != NULL)
            COMMON_INSTR_IMMED(0, REG_X64_RAX, -1); /* ADD rax, -1 */
        if (pm != NULL)
            ADD_R_R(REG_X64_RDX, REG_TRANSIENT_1);
        END_SHORT_JUMP(0);
    }
    else {
        IDIV_FROM_RT(b->source);
        TEST_R_R(REG_X64_RDX, REG_X64_RDX);
        BEGIN_SHORT_COND_JUMP(1, CC_E);
        MOV_R_R(REG_TRANSIENT_1, REG_X64_RDX);
        COMMON_INSTR_FROM_RT(6, REG_TRANSIENT_1, b->source); /* XOR */
        BEGIN_SHORT_COND_JUMP(2, CC_NS);
        if (pq != NULL)
            COMMON_INSTR_IMMED(0, REG_X64_RAX, -1);
        if (pm != NULL)
            COMMON_INSTR_FROM_RT(0, REG_X64_RDX, b->source); /* ADD */
        END_SHORT_JUMP(1);
        END_SHORT_JUMP(2);
    }
    /* rax and rdx are not allocated: the results move to registers that
       are */
    if (pq != NULL) {
        NEED_FREE_REG(rg);
        MOV_R_R(rg, REG_X64_RAX);
        *pq = new_rtvinfo(po, rg, false, q_nonneg);
    }
    if (pm != NULL) {
        NEED_FREE_REG(rg);
        MOV_R_R(rg, REG_X64_RDX);
        *pm = new_rtvinfo(po, rg, false, m_nonneg);
    }
    END_CODE
}

DEFINEFN
vinfo_t *
unaryinstrgrp(PsycoObject *po, int group, bool ovf, bool nonneg, vinfo_t *v1)
{
    reg_t rg;
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(v1, rg);           /* MOV rg, (v1) */
    UNARY_INSTR_ON_REG(group, rg); /* XXX rg       */
    END_CODE
    if (ovf && runtime_condition_f(po, CC_O))
        return NULL; /* if overflow */
    return new_rtvinfo(po, rg, false, nonneg);
}

static const condition_code_t direct_results[16] = {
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

DEFINEFN
condition_code_t
bint_cmp_i(PsycoObject *po, int base_py_op, vinfo_t *rt1, long immed2)
{
    BEGIN_CODE
    NEED_CC();
    COMPARE_IMMED_FROM_RT(rt1->source, immed2);
    END_CODE
    return direct_results[base_py_op];
}

DEFINEFN
condition_code_t
bininstrcmp(PsycoObject *po, int base_py_op, vinfo_t *v1, vinfo_t *v2)
{
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(v1); /* CMP v1, v2 */
    COMMON_INSTR_FROM_RT(7, getreg(v1->source), v2->source);
    END_CODE
    return direct_results[base_py_op];
}

DEFINEFN
vinfo_t *
make_runtime_copy(PsycoObject *po, vinfo_t *v)
{
    reg_t rg;
    if (!compute_vinfo(v, po))
        return NULL;
    BEGIN_CODE
    NEED_FREE_REG(rg);
    LOAD_REG_FROM(v->source, rg);
    END_CODE
    return new_rtvinfo(po, rg, false, is_nonneg(v->source));
}

/* CC_uL if the stack pointer less 'below' bytes is below the thread's
   word at 'at' */
static condition_code_t
sp_below(PsycoObject *po, long below, long at)
{
    BEGIN_CODE
    NEED_CC();
    code = call_stack_compare(po, code, below, at);
    END_CODE
    return CC_uL;
}

DEFINEFN
condition_code_t
psyco_call_threshold(PsycoObject *po)
{
    return sp_below(po, 0, le_thread_soft_limit_at);
}

DEFINEFN
condition_code_t
psyco_depth_low(PsycoObject *po, int levels)
{
    long frames = (levels - 1 + LE_FRAME_LEVELS - 1) / LE_FRAME_LEVELS;
    return sp_below(po, frames * LE_FRAME_STACK, le_thread_depth_low_at);
}

#if LE_STACK_SEGMENTS
DEFINEFN
condition_code_t
psyco_stack_low(PsycoObject *po)
{
    BEGIN_CODE
    NEED_CC();
    code = call_stack_compare(po, code, 0, le_stack_low_at);
    END_CODE
    return CC_uL;
}
#endif

#if LE_HAS_C_STACK_SOFT_LIMIT
DEFINEFN
vinfo_t *
psyco_stack_pointer(PsycoObject *po)
{
    reg_t rg;
    BEGIN_CODE
    NEED_FREE_REG(rg);
    MOV_R_R(rg, REG_X64_RSP);
    END_CODE
    return new_rtvinfo(po, rg, false, true);
}
#endif

/* A local rebound while it alone holds its old value: each run-time part of
   the new value that is only in a register takes the stack slot of the
   matching part of the old one, which the release frees. Spilling would
   push it to a new slot instead, so a loop rebinding a local would leave it
   where its head doesn't have it, and every back edge would move it back:
   dead locals keep their values, so this is most locals of a loop body.
   Parts match by position in values of the same virtual kind. */
#define REBIND_MAX 8
struct rebind_s {
    vinfo_t *v[REBIND_MAX];
    vinfo_t *old[REBIND_MAX];
    int stack[REBIND_MAX];
    int n;
};

static void
rebind_pairs(struct rebind_s *r, vinfo_t *old, vinfo_t *v)
{
    int i, n;
    if (old == NULL || old == v || old->refcount != 1)
        return;
    if (is_runtime(old->source)) {
        if (is_runtime(v->source) &&
            RUNTIME_STACK(old) != RUNTIME_STACK_NONE &&
            RUNTIME_STACK(v) == RUNTIME_STACK_NONE &&
            !RUNTIME_REG_IS_NONE(v) && r->n < REBIND_MAX) {
            r->v[r->n] = v;
            vinfo_incref(old);
            r->old[r->n] = old;
            r->stack[r->n] = RUNTIME_STACK(old);
            r->n++;
        }
        return;
    }
    if (!is_virtualtime(old->source) || old->source != v->source)
        return;
    n = old->array->count < v->array->count ? old->array->count
                                            : v->array->count;
    for (i = 0; i < n; i++)
        if (old->array->items[i] != NULL && v->array->items[i] != NULL)
            rebind_pairs(r, old->array->items[i], v->array->items[i]);
}

/* w, only in a register, takes stack slot 'at' */
static code_t *
rebind_take_slot(PsycoObject *po, code_t *code, vinfo_t *w, int at)
{
    /* moving or releasing the old part may have spilled it */
    if (RUNTIME_STACK(w) != RUNTIME_STACK_NONE || RUNTIME_REG_IS_NONE(w) ||
        at > po->stack_depth)
        return code;
    SAVE_REG_TO_EBP_BASE(RUNTIME_REG(w), at);
    SET_RUNTIME_STACK_TO(w, at);
    return code;
}

DEFINEFN
void
psyco_rebind_local(PsycoObject *po, vinfo_t **slot, vinfo_t *v)
{
    struct rebind_s r;
    vinfo_t *old_value;
    int i;
    r.n = 0;
    rebind_pairs(&r, *slot, v);
    /* an old part holding a reference moves to a register and gives up its
       slot now, so that the release drops it in its order, as CPython
       frees a list's or tuple's items last first */
    BEGIN_CODE
    for (i = 0; i < r.n; i++) {
        vinfo_t *old = r.old[i];
        if (!has_rtref(old->source))
            continue;
        RTVINFO_IN_REG(old);
        SET_RUNTIME_STACK_TO_NONE(old);
        code = rebind_take_slot(po, code, r.v[i], r.stack[i]);
        r.old[i] = r.v[i] = NULL;
        vinfo_decref(old, po);
    }
    END_CODE
    /* as ceval, the local is the new value before the old is dropped: a
       finaliser the drop runs sees the new one */
    old_value = *slot;
    *slot = v;
    vinfo_xdecref(old_value, po);
    /* an old part kept past the release moves to a register; the others
       go as the release would have let them */
    for (i = 0; i < r.n; i++)
        if (r.old[i] != NULL && r.old[i]->refcount == 1) {
            vinfo_decref(r.old[i], po);
            r.old[i] = NULL;
        }
    BEGIN_CODE
    for (i = 0; i < r.n; i++) {
        vinfo_t *old = r.old[i];
        if (r.v[i] == NULL)
            continue;
        if (old != NULL && RUNTIME_STACK(old) == r.stack[i]) {
            RTVINFO_IN_REG(old);
            SET_RUNTIME_STACK_TO_NONE(old);
        }
        code = rebind_take_slot(po, code, r.v[i], r.stack[i]);
    }
    END_CODE
    for (i = 0; i < r.n; i++) vinfo_xdecref(r.old[i], po);
}

DEFINEFN
condition_code_t
psyco_int32_nonzero_at(PsycoObject *po, void *address)
{
    BEGIN_CODE
    NEED_CC();
    CMP_I8_DABS(0, address);
    END_CODE
    return CC_NE;
}

/* RIP-relative when in reach, else through REG_TRANSIENT_2, so that the
   compiler's state doesn't depend on where the code is */
DEFINEFN
condition_code_t
psyco_words_differ_at(PsycoObject *po, const void *a, const void *b)
{
    long off;
    BEGIN_CODE
    NEED_CC();
    off = (long)a - ((long)code + 7);
    if (FITS_IN_32BITS(off))
        MOV_R_RIP(REG_TRANSIENT_1, off);
    else {
        MOV_R_I(REG_TRANSIENT_1, (long)a);
        MOV_R_A(REG_TRANSIENT_1, REG_TRANSIENT_1);
    }
    off = (long)b - ((long)code + 7);
    if (FITS_IN_32BITS(off))
        CMP_R_RIP(REG_TRANSIENT_1, off);
    else {
        MOV_R_I(REG_TRANSIENT_2, (long)b);
        CMP_R_A(REG_TRANSIENT_1, REG_TRANSIENT_2);
    }
    END_CODE
    return CC_NE;
}

DEFINEFN
condition_code_t
psyco_int32_add_in(PsycoObject *po, vinfo_t *vbase, long offset, long delta)
{
    extra_assert(FITS_IN_8BITS(delta));
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(vbase);
    ADD_DO_I8(getreg(vbase->source), offset, delta);
    END_CODE
    return CC_L;
}

DEFINEFN
void
psyco_int32_or_in(PsycoObject *po, vinfo_t *vbase, long offset, long bits)
{
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(vbase);
    OR_DO_I32(getreg(vbase->source), offset, bits);
    END_CODE
}

DEFINEFN
void
psyco_int32_and_in(PsycoObject *po, vinfo_t *vbase, long offset, long bits)
{
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(vbase);
    AND_DO_I32(getreg(vbase->source), offset, bits);
    END_CODE
}

DEFINEFN
condition_code_t
psyco_int32_differs_in(PsycoObject *po, vinfo_t *vbase, long offset,
                       long value)
{
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(vbase);
    if (FITS_IN_8BITS(value)) {
        CMP_I8_DO(value, getreg(vbase->source), offset);
    }
    else
        CMP_I32_DO(value, getreg(vbase->source), offset);
    END_CODE
    return CC_NE;
}

/* the double at 'offset' in the run-time pointer 'vbase', read into an XMM
   register */
DEFINEFN
vinfo_t *
psyco_double_in(PsycoObject *po, vinfo_t *vbase, long offset)
{
    reg_t rg;
    BEGIN_CODE
    NEED_FREE_XMM(rg);
    RTVINFO_IN_REG(vbase);
    MOVSD_XMM_O(XMM_HW(rg), RUNTIME_REG(vbase), offset);
    END_CODE
    return new_rtvinfo(po, rg, false, false);
}

DEFINEFN
condition_code_t
psyco_int8_nonzero_in(PsycoObject *po, vinfo_t *vbase, long offset)
{
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(vbase);
    CMP_I8_BO(0, getreg(vbase->source), offset);
    END_CODE
    return CC_NE;
}

DEFINEFN
condition_code_t
psyco_int16_nonzero_in(PsycoObject *po, vinfo_t *vbase, long offset)
{
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(vbase);
    CMP_I16_WO(0, getreg(vbase->source), offset);
    END_CODE
    return CC_NE;
}

DEFINEFN
condition_code_t
psyco_int32_nonzero_in(PsycoObject *po, vinfo_t *vbase, long offset)
{
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(vbase);
    CMP_I8_DO(0, getreg(vbase->source), offset);
    END_CODE
    return CC_NE;
}

DEFINEFN
condition_code_t
psyco_int32_below_in(PsycoObject *po, vinfo_t *vbase, long offset, long value)
{
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(vbase);
    if (FITS_IN_8BITS(value)) {
        CMP_I8_DO(value, getreg(vbase->source), offset);
    }
    else
        CMP_I32_DO(value, getreg(vbase->source), offset);
    END_CODE
    return CC_L;
}

/*****************************************************************/
/***   Return contexts                                         ***/

/* A shape (returns.h) is what a returned value is made of, down to its
   run-time words, the parts, which go in le_return_regs: a callee that
   returns a value still virtual returns it unmade, as nothing has seen it,
   and the caller's code after the call is compiled for its shape. A
   virtual met twice in one value is refused, as making it once is what
   shows its identity. A shape names no object but static ones, a compact
   or virtual instance's class and lasting constants, which the code
   returning it and each caller's code compiled for it hold. A part that
   is a float's double goes in an XMM register, as C returns doubles: the
   parts in order, the general ones in le_return_regs and the doubles in
   XMM0 on (iencoding.h:LE_RETURN_SLOTS). */
DEFINEVAR const reg_t le_return_regs[LE_RETURN_PARTS] = {
    REG_X64_RDX, REG_X64_RCX, REG_X64_RSI,
    REG_X64_RDI, REG_X64_R8,  REG_X64_R9};

#define VR_NODES 64
/* how deep virtuals may nest in a returned value */
#define VR_DEPTH 3
#define VR_NONE 0
#define VR_CONST 1   /* value, and the constant's SkFlag... */
#define VR_PART 2    /* part number, VR_OBJ | VR_NONNEG */
#define VR_VIRTUAL 3 /* source_virtual_t, item count */
/* a virtual instance the call shares, returned as itself: its index
   among them (pobject.h:PsycoInstance_SharedIndex) */
#define VR_SHARED 5
#define VR_OBJ 1 /* the part is an object; the caller owns it */
#define VR_NONNEG 2
/* with VR_OBJ: the part is a compact block's word, whose count the
   caller owns (compact.h:le_block_type) */
#define VR_BLOCK 4
/* a float's double, in an XMM register */
#define VR_DOUBLE 8

struct le_return_shape_s {
    int nitems; /* the items are triples, as VR_... */
    int nparts;
    long *items;
    /* the value with its parts on a stack, made by the first
       le_return_box that needs it: a shape no caller boxes holds none */
    vinfo_t *made;
    unsigned char pflags[LE_RETURN_PARTS];
    /* each part's place among the registers' (LE_RETURN_SLOTS) */
    unsigned char slot[LE_RETURN_PARTS];
    /* a shape le_return_box makes without 'made': VRF_..., and for a
       tuple its items, each a part number or ~ a static object */
    int fast, nfast;
    long fastitems[LE_RETURN_PARTS];
    bool compact; /* it holds a compact or virtual instance */
};
#define VRF_NONE 0
#define VRF_LONG 1 /* fastitems[0] the part holding the value */
#define VRF_BOOL 2
#define VRF_FLOAT 3
#define VRF_TUPLE 4
/* the block context's (returns.h): its one part a compact block, whose
   layout and class its caller reads at run time */
#define VRF_BLOCK 5

struct vr_walk {
    long items[3 * VR_NODES];
    int count;
    vinfo_t *parts[LE_RETURN_PARTS];
    unsigned char pflags[LE_RETURN_PARTS];
    int nparts;
    vinfo_t *virtuals[VR_NODES];
    int nvirtuals;
    bool compact;
    /* virtual instances may go in their parts: a function's return */
    bool instances;
    /* the value holds one (returns_shape) */
    bool instance;
    /* the value is or holds a tuple or view the call shares */
    bool shares;
};

/* an object a shape may name: one that lives for good */
static bool
vr_static_object(PyObject *o)
{
    if (o == NULL || o == Py_None || o == Py_True || o == Py_False ||
        o == Py_Ellipsis || o == Py_NotImplemented)
        return true;
    if (LE_TYPE_CHECK(o))
        return !(((PyTypeObject *)o)->tp_flags & Py_TPFLAGS_HEAPTYPE);
    return false;
}

/* A constant tuple returned as a shape of its own, which a compiled
   caller then knows, instead of reading and counting its items at run
   time: one whose items are numbers, objects that live for good or such
   tuples, none of whose lives anything can see (no weak reference, no
   finaliser). The code that returns it holds it, as does each caller's
   code compiled for it. An object that lives for good, such as None, is
   returned as a shape too (psyco_return_context); other constants cost
   the caller little as objects, and a context of their own would only
   compile a second copy of the code after the call. */
static bool
vr_lasting_constant(PyObject *o, int level)
{
    Py_ssize_t i;
    if (level > 0 && (vr_static_object(o) || PyLong_CheckExact(o) ||
                      PyFloat_CheckExact(o) || PyComplex_CheckExact(o)))
        return true;
    if (!PyTuple_CheckExact(o) || PyTuple_GET_SIZE(o) == 0 ||
        level >= VR_DEPTH)
        return false;
    for (i = 0; i < PyTuple_GET_SIZE(o); i++)
        if (!vr_lasting_constant(PyTuple_GET_ITEM(o, i), level + 1))
            return false;
    return true;
}

static bool
vr_add(struct vr_walk *w, long kind, long value, long extra)
{
    if (w->count + 3 > 3 * VR_NODES)
        return false;
    w->items[w->count++] = kind;
    w->items[w->count++] = value;
    w->items[w->count++] = extra;
    return true;
}

static bool
vr_part(struct vr_walk *w, vinfo_t *vi, unsigned char flags)
{
    int j;
    for (j = 0; j < w->nparts; j++)
        if (w->parts[j] == vi)
            break;
    if (j == w->nparts) {
        if (j == LE_RETURN_PARTS)
            return false;
        w->parts[j] = vi;
        w->pflags[j] = flags;
        w->nparts++;
    }
    else if (w->pflags[j] != flags)
        return false;
    return vr_add(w, VR_PART, j, flags);
}

/* a known value of an int, bool or float, as a part of its own, so that
   returns differing only in the numbers they know share a shape */
static bool
vr_known_number(struct vr_walk *w, vinfo_t *vi, unsigned char flags)
{
    int j = w->nparts;
    if (j == LE_RETURN_PARTS)
        return false;
    w->parts[j] = vi;
    w->pflags[j] = flags;
    w->nparts++;
    return vr_add(w, VR_PART, j, flags);
}

/* where part 'j' of parts flagged 'pflags' goes: the general parts in
   order in le_return_regs, the doubles in order from XMM0 */
static int
vr_slot(const unsigned char *pflags, int j)
{
    int i, n = 0;
    bool dbl = (pflags[j] & VR_DOUBLE) != 0;
    for (i = 0; i < j; i++) n += ((pflags[i] & VR_DOUBLE) != 0) == dbl;
    return dbl ? LE_RETURN_PARTS + n : n;
}

static bool
vr_walk(struct vr_walk *w, vinfo_t *vi, bool obj, int level)
{
    if (vi == NULL)
        return vr_add(w, VR_NONE, 0, 0);
    switch (gettime(vi->source)) {
        case RunTime:
            if (vi->source & (RunTime_MaybeNull | RunTime_Megamorphic))
                return false;
            if (!obj && has_rtref(vi->source))
                return false;
            return vr_part(w, vi,
                           (obj ? VR_OBJ : 0) |
                               (is_rtnonneg(vi->source) ? VR_NONNEG : 0));
        case CompileTime: {
            source_known_t *sk = CompileTime_Get(vi->source);
            long flags = sk->refcount1_flags & SkFlagMask;
            if (obj || (flags & SkFlagPyObj)) {
                if (!vr_static_object((PyObject *)sk->value)) {
                    /* code relies on the value being known: as a part
                       the caller would have it at run time */
                    if (flags & SkFlagFixed)
                        return false;
                    return vr_part(w, vi, VR_OBJ | VR_NONNEG);
                }
                /* the caller marks what its own code relies on, so
                   returns that differ only in that share a shape */
                flags &= ~(SkFlagBorrowed | SkFlagFixed);
            }
            return vr_add(w, VR_CONST, sk->value, flags);
        }
        default: {
            source_virtual_t *sv = VirtualTime_Get(vi->source);
            int i, n = vi->array->count;
            bool compact = PsycoInstance_IsCompact(vi);
            bool instance = PsycoInstance_IsVirtual(vi);
            if (instance) {
                int shared;
                if (!w->instances)
                    return false;
                /* the caller's own object, which it takes after the call
                   with what the callee wrote into it */
                w->instance = true;
                shared = PsycoInstance_SharedIndex(vi);
                if (shared >= 0) {
                    w->compact = true;
                    return vr_add(w, VR_SHARED, shared, 0);
                }
                if (!PsycoInstance_Shareable(vi))
                    return false;
            }
            /* a tuple or view the call shares: the caller's own, named by
               its index (pobject.h:psyco_vshare) */
            if (psyco_vshared(vi)) {
                int shared = psyco_vshared_index(vi);
                if (!w->instances || shared < 0)
                    return false;
                w->shares = true;
                return vr_add(w, VR_SHARED, shared, 0);
            }
            if (sv->direct_compute_fn == NULL ||
                (sv->direct_hands_off && !instance) || level >= VR_DEPTH ||
                psyco_vsource_cc(vi->source) != CC_ALWAYS_FALSE ||
                psyco_frame_word_index(vi) >= 0)
                return false;
            for (i = 0; i < w->nvirtuals; i++)
                if (w->virtuals[i] == vi)
                    return false; /* shared: its identity is seen twice */
            if (w->nvirtuals == VR_NODES)
                return false;
            w->virtuals[w->nvirtuals++] = vi;
            if (!vr_add(w, VR_VIRTUAL, (long)sv, n))
                return false;
            w->compact |= compact || instance;
            for (i = 0; i < n; i++) {
                long mask = sv->pyobject_mask;
                bool o = i < LONG_BIT - 1 ? (mask >> i) & 1 : mask < 0;
                vinfo_t *item = vi->array->items[i];
                if (instance) {
                    int how = PsycoInstance_ReturnedItem(i);
                    if (how == LE_INSTANCE_ITEM_NONE) {
                        if (!vr_add(w, VR_NONE, 0, 0))
                            return false;
                        continue;
                    }
                    if (how == LE_INSTANCE_ITEM_KNOWN) {
                        source_known_t *sk = CompileTime_Get(item->source);
                        psyco_assert(is_compiletime(item->source));
                        if (!vr_add(w, VR_CONST, sk->value,
                                    sk->refcount1_flags & SkFlagMask))
                            return false;
                        continue;
                    }
                    o = true;
                }
                if (compact && i == iCOMPACT_BLOCK) {
                    if (!is_runtime(item->source))
                        return false;
                    if (!vr_part(
                            w, item,
                            VR_OBJ | VR_BLOCK |
                                (is_rtnonneg(item->source) ? VR_NONNEG : 0)))
                        return false;
                    continue;
                }
                /* a borrowed block is owned before it is returned */
                if (compact && i == iCOMPACT_LENDER && item != NULL)
                    return false;
                /* a compact instance's known class, a heap type: the
                   callee's code keeps it alive while it returns it, and
                   the caller's code its own reference */
                if (compact && i == iOB_TYPE && is_compiletime(item->source)) {
                    if (!vr_add(w, VR_CONST,
                                CompileTime_Get(item->source)->value,
                                SkFlagPyObj))
                        return false;
                    continue;
                }
                if (item != NULL && is_compiletime(item->source) &&
                    (((sv == &psyco_computed_long ||
                       sv == &psyco_computed_bool) &&
                      i == iLONG_VALUE) ||
                     (sv == &psyco_computed_float && i == iFLOAT_OB_FVAL))) {
                    if (!vr_known_number(
                            w, item,
                            sv == &psyco_computed_float ? VR_DOUBLE : 0))
                        return false;
                    continue;
                }
                /* an id int's cell, a block's word, owned as the
                   source's pyobject_mask says */
                if (sv == &psyco_computed_id && i == iID_CELL) {
                    if (item == NULL || !is_runtime(item->source) ||
                        !vr_part(
                            w, item,
                            VR_OBJ | VR_BLOCK |
                                (is_rtnonneg(item->source) ? VR_NONNEG : 0)))
                        return false;
                    continue;
                }
                if (item != NULL && is_runtime(item->source) &&
                    sv == &psyco_computed_float && i == iFLOAT_OB_FVAL) {
                    if (!vr_part(w, item, VR_DOUBLE))
                        return false;
                    continue;
                }
                if (!vr_walk(w, item, o, level + 1))
                    return false;
            }
            return true;
        }
    }
}

/* After a returned value's items, what the frame wrote into the
   instances its caller shares with it (pobject.h:PsycoInstance_Writes),
   which the caller takes after the call (return_received): an item
   per shared instance, VR_NONE where it wasn't written, else one per
   slot, VR_NONE where that wasn't, else the value written, a part or a
   shape as a returned value's are. */
static bool
vr_writes(struct vr_walk *w, vinfo_t *writes)
{
    int i, s;
    if (!vr_add(w, VR_VIRTUAL, (long)&psyco_vsource_not_important,
                writes->array->count))
        return false;
    for (i = 0; i < writes->array->count; i++) {
        vinfo_t *fs = writes->array->items[i];
        if (fs == NULL) {
            if (!vr_add(w, VR_NONE, 0, 0))
                return false;
            continue;
        }
        if (!vr_add(w, VR_VIRTUAL, (long)&psyco_vsource_not_important,
                    fs->array->count))
            return false;
        for (s = 0; s < fs->array->count; s++)
            if (!vr_walk(w, fs->array->items[s], true, 1))
                return false;
    }
    return true;
}

/* whether shape sh holds an instance the call shares (VR_SHARED) or
   carries writes after its value (vr_writes) */
static bool
shape_shares(const le_return_shape_t *sh)
{
    int k = 0, pending = 1;
    /* past the value's items */
    while (pending > 0 && k < sh->nitems) {
        pending--;
        if (sh->items[k] == VR_VIRTUAL)
            pending += (int)sh->items[k + 2];
        else if (sh->items[k] == VR_SHARED)
            return true;
        k += 3;
    }
    return k < sh->nitems;
}

/* the shapes C entries see most, made without direct_xobj_vinfo: an
   int, bool or float from its value's part, a tuple of parts and static
   objects */
static void
vr_fast(le_return_shape_t *sh)
{
    const long *it = sh->items;
    source_virtual_t *sv = (source_virtual_t *)it[1];
    long n = it[2];
    int i, field = -1;
    sh->fast = VRF_NONE;
    if (it[0] != VR_VIRTUAL || sh->nitems != 3 * (n + 1))
        return; /* nested */
    if (sv == &psyco_computed_long)
        sh->fast = VRF_LONG, field = iLONG_VALUE;
    else if (sv == &psyco_computed_bool)
        sh->fast = VRF_BOOL, field = iLONG_VALUE;
    else if (sv == &psyco_computed_float)
        sh->fast = VRF_FLOAT, field = iFLOAT_OB_FVAL;
    if (field >= 0) {
        const long *f = it + 3 * (field + 1);
        if (field >= n || sh->nparts != 1 || f[0] != VR_PART ||
            (f[2] & VR_OBJ))
            sh->fast = VRF_NONE;
        else
            sh->fastitems[0] = f[1];
        return;
    }
    if (sv != &psyco_computed_tuple || n - iTUPLE_OB_ITEM > LE_RETURN_PARTS)
        return;
    for (i = iTUPLE_OB_ITEM; i < n; i++) {
        const long *f = it + 3 * (i + 1);
        if (f[0] == VR_PART && (f[2] & VR_OBJ))
            sh->fastitems[i - iTUPLE_OB_ITEM] = f[1];
        else if (f[0] == VR_CONST && f[1] != 0 && (f[2] & SkFlagPyObj))
            sh->fastitems[i - iTUPLE_OB_ITEM] = ~f[1];
        else
            return;
    }
    sh->nfast = n - iTUPLE_OB_ITEM;
    sh->fast = VRF_TUPLE;
}

/* the value of 'items' from '*k' on, with its parts on a stack, for
   direct_compute (le_return_box): part j at 8 * (j + 1) */
static vinfo_t *
vr_made(const long *items, int *k, vinfo_t **parts)
{
    long kind = items[*k], value = items[*k + 1], extra = items[*k + 2];
    vinfo_t *v;
    int i;
    *k += 3;
    switch (kind) {
        case VR_CONST:
            return vinfo_new(
                CompileTime_NewSk(sk_new(value, extra & ~SkFlagPyObj)));
        case VR_PART:
            if (parts[value] == NULL)
                parts[value] = vinfo_new(RunTime_NewStack(
                    8 * (value + 1), false, (extra & VR_NONNEG) != 0));
            vinfo_incref(parts[value]);
            return parts[value];
        case VR_VIRTUAL:
            v = vinfo_new(VirtualTime_New((source_virtual_t *)value));
            v->array = array_new(extra);
            for (i = 0; i < extra; i++)
                v->array->items[i] = vr_made(items, k, parts);
            return v;
        default:
            /* an instance the call shares is made compact before
               anything outside compiled code could take its return
               (le_return_shape_shares) */
            psyco_assert(kind != VR_SHARED);
            return NULL;
    }
}

/* sh->made, from its items */
static void
shape_made(le_return_shape_t *sh)
{
    vinfo_t *parts[LE_RETURN_PARTS] = {NULL};
    int k = 0, j;
    sh->made = vr_made(sh->items, &k, parts);
    for (j = 0; j < LE_RETURN_PARTS; j++) vinfo_xdecref(parts[j], NULL);
}

static le_return_shape_t *
shape_new(struct vr_walk *w)
{
    le_return_shape_t *sh = PyMem_Malloc(sizeof(le_return_shape_t));
    int j;
    if (sh == NULL ||
        (sh->items = PyMem_Malloc(w->count * sizeof(long))) == NULL)
        OUT_OF_MEMORY();
    sh->nitems = w->count;
    sh->nparts = w->nparts;
    memcpy(sh->items, w->items, w->count * sizeof(long));
    memcpy(sh->pflags, w->pflags, sizeof(sh->pflags));
    for (j = 0; j < w->nparts; j++)
        sh->slot[j] = (unsigned char)vr_slot(w->pflags, j);
    sh->made = NULL;
    sh->compact = w->compact;
    vr_fast(sh);
    return sh;
}

static int
returns_object_new(le_returns_t *t);

DEFINEFN le_returns_t *
le_returns_of(PyCodeObject *co)
{
    le_code_extra_t *x = le_code_extra_get(co);
    psyco_assert(x != NULL); /* made with the merge points */
    if (x->returns == NULL) {
        if ((x->returns = PyMem_Calloc(1, sizeof(le_returns_t))) == NULL)
            OUT_OF_MEMORY();
        /* a generator's steps return objects in context 0, and its end
           in another of its own */
        if (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                            CO_ITERABLE_COROUTINE)) {
            le_returns_object(x->returns);
            x->returns->ends = 1u << returns_object_new(x->returns);
        }
    }
    return x->returns;
}

DEFINEFN void
le_returns_free(le_returns_t *t)
{
    int k;
    if (t == NULL)
        return;
    for (k = 0; k < t->count; k++) {
        le_return_shape_t *sh = t->shapes[k];
        if (sh == NULL)
            continue;
        vinfo_xdecref(sh->made, NULL);
        PyMem_Free(sh->items);
        PyMem_Free(sh);
    }
    PyMem_Free(t);
}

/* a new object context */
static int
returns_object_new(le_returns_t *t)
{
    psyco_assert(t->count < LE_RETURN_CONTEXTS);
    t->shapes[t->count] = NULL;
    return t->count++;
}

/* the object context, the end's or not, numbered if it has none */
static int
returns_object(le_returns_t *t, bool end)
{
    int k;
    for (k = 0; k < t->count; k++)
        if (t->shapes[k] == NULL && LE_RETURNS_IS_END(t, k) == end)
            return k;
    return returns_object_new(t);
}

DEFINEFN int
le_returns_object(le_returns_t *t)
{
    return returns_object(t, false);
}

DEFINEFN int
le_returns_end_object(le_returns_t *t)
{
    return returns_object(t, t->ends != 0);
}

/* the context of the walked shape, the end's or not, numbered if it is
   new and there is room for it beside the object's and the block
   context's; -1 if not. A shape holding a virtual instance leaves the last
   room for the instances made compact where no context is left for theirs
   (return_context), whose layouts join there into one context
   (returns_join): else each further shape would go as a block. */
static int
returns_shape(le_returns_t *t, struct vr_walk *w, bool end)
{
    int k;
    bool object = false, block = false;
    for (k = 0; k < t->count; k++) {
        le_return_shape_t *sh = t->shapes[k];
        if (sh != NULL && sh->fast == VRF_BLOCK)
            block = true;
        else if (LE_RETURNS_IS_END(t, k) != end)
            continue;
        else if (sh == NULL)
            object = true;
        else if (sh->nitems == w->count &&
                 memcmp(sh->items, w->items, w->count * sizeof(long)) == 0)
            return k;
    }
    if (t->count >= LE_RETURN_CONTEXTS - !object - !block - w->instance)
        return -1;
    t->shapes[t->count] = shape_new(w);
    if (end)
        t->ends |= 1u << t->count;
    return t->count++;
}

/* the block context (returns.h), numbered if it has none: the walk 'w'
   holds the block as its one part */
static int
returns_block(le_returns_t *t, struct vr_walk *w)
{
    int k;
    for (k = 0; k < t->count; k++)
        if (t->shapes[k] != NULL && t->shapes[k]->fast == VRF_BLOCK)
            return k;
    psyco_assert(t->count < LE_RETURN_CONTEXTS);
    t->shapes[t->count] = shape_new(w);
    t->shapes[t->count]->fast = VRF_BLOCK;
    return t->count++;
}

/* a constant bool, or an int CPython shares, as a virtual whose word is a
   part: True and False are one context, and the small ints another */
static vinfo_t *
constant_as_virtual(vinfo_t *retval)
{
    PyObject *o = (PyObject *)CompileTime_Get(retval->source)->value;
    if (PyBool_Check(o))
        return PsycoBool_FROM_WORD(vinfo_new(CompileTime_New(o == Py_True)));
    if (PyLong_CheckExact(o)) {
        int overflow;
        long value = PyLong_AsLongAndOverflow(o, &overflow);
        if (!overflow && PsycoLong_Shared(value) == o)
            return PsycoLong_FROM_WORD(vinfo_new(CompileTime_New(value)));
    }
    return NULL;
}

/* a word of a returned virtual that is a condition, made a run-time 0 or
   1, which a part can be */
static bool
settle_conditions(PsycoObject *po, vinfo_t *vi, int level)
{
    int i;
    if (vi == NULL || !is_virtualtime(vi->source))
        return true;
    if (psyco_vsource_cc(vi->source) != CC_ALWAYS_FALSE)
        return compute_vinfo(vi, po);
    if (level >= VR_DEPTH)
        return true;
    for (i = 0; i < vi->array->count; i++)
        if (!settle_conditions(po, vi->array->items[i], level + 1))
            return false;
    return true;
}

/* the fields of each virtual instance in vi that goes back in its parts
   given their numbers (pobject.h:PsycoInstance_ReturnFields) */
static bool
settle_fields(PsycoObject *po, vinfo_t *vi, int level)
{
    int i;
    if (vi == NULL || !is_virtualtime(vi->source) || level >= VR_DEPTH)
        return true;
    if (PsycoInstance_Shareable(vi) && !PsycoInstance_ReturnFields(po, vi))
        return false;
    for (i = 0; i < vi->array->count; i++)
        if (!settle_fields(po, vi->array->items[i], level + 1))
            return false;
    return true;
}

/* the layout of the compact instance shape sh returns, one of a class's;
   NULL where it returns none */
static le_layout_t *
shape_layout(le_return_shape_t *sh)
{
    const long *f;
    if (sh == NULL || sh->items[0] != VR_VIRTUAL ||
        (source_virtual_t *)sh->items[1] != &psyco_compact_instance ||
        sh->items[2] <= iCOMPACT_LAYOUT)
        return NULL;
    f = sh->items + 3 * (iCOMPACT_LAYOUT + 1);
    if (f[0] != VR_CONST || ((le_layout_t *)f[1])->formats == NULL)
        return NULL;
    return (le_layout_t *)f[1];
}

static le_layout_t *
layout_now(le_layout_t *l)
{
    if (l != NULL && (l = le_layout_current(l)) == NULL)
        OUT_OF_MEMORY();
    return l;
}

/* A code's returns are where its paths meet: a compact instance returned
   joins one returned before, as at a merge point
   (compact.h:le_layouts_join), and goes in its class's current layout.
   It returns in the context of one returned before whose layout that has
   replaced: the caller's code checks the head before it reads a slot, and
   finds the current layout there, as when other code has moved the block.
   false on an error. */
static bool
returns_join(PsycoObject *po, le_returns_t *t, vinfo_t *retval)
{
    le_layout_t *l = PsycoCompact_KnownLayout(retval), *before = NULL;
    int k;
    if (l == NULL)
        return true;
    for (k = 0; k < t->count; k++)
        if (le_layouts_join(l, layout_now(shape_layout(t->shapes[k]))))
            break;
    if (!PsycoCompact_Current(po, retval))
        return false;
    l = PsycoCompact_KnownLayout(retval);
    for (k = 0; k < t->count && before == NULL; k++) {
        before = shape_layout(t->shapes[k]);
        if (before == l || layout_now(before) != l)
            before = NULL;
    }
    /* a replay finds more shapes */
    LE_LOG_READ(po, before, 0);
    if (before != NULL)
        vinfo_setitem(
            po, retval, iCOMPACT_LAYOUT,
            vinfo_new(CompileTime_NewSk(sk_new((long)before, SkFlagFixed))));
    return true;
}

/* psyco_return_context, or with 'lives' a yield's (psyco_gen_seg_yield),
   after which the frame goes on holding what it held: each object part
   gets a reference of its own for the caller, and a value holding a
   compact block goes as an object. A return of a generator's code is
   its end, in a context of the end's. With 'instances', a virtual
   instance returned goes in its parts where the context can carry it,
   else every one in the value is made compact first. */
static int
return_context(PsycoObject *po, vinfo_t *retval, Source *retsource, bool lives,
               bool instances)
{
    le_returns_t *t = le_returns_of(po->pr.co);
    bool end = !lives && t->ends != 0, shaped = false, compacted = false,
         blocks = false;
    struct vr_walk w;
    vinfo_t *v = retval, *made = NULL, *writes = NULL;
    vinfo_t *holder = !lives && po->vlocals.count > INDEX_LOC_SHARED
                          ? po->vlocals.items[INDEX_LOC_SHARED]
                          : NULL;
    int k = -1, j;
    if (!returns_join(po, t, retval))
        return -1;
    /* before the writes are taken, which a shared instance made compact
       here would change */
    if (instances && is_virtualtime(retval->source)) {
        if (!settle_conditions(po, retval, 0) || !settle_fields(po, retval, 0))
            return -1;
        w.count = w.nparts = w.nvirtuals = 0;
        w.compact = w.instance = w.shares = false;
        w.instances = true;
        compacted = !vr_walk(&w, retval, true, 0);
        if (compacted && (PsycoInstance_ReturnCompact(po, retval) < 0 ||
                          !returns_join(po, t, retval)))
            return -1;
    }
    /* what the frame wrote into the instances its caller shares with it */
    if (PsycoInstance_Writes(po, holder, &writes) < 0)
        return -1;
again:
    w.count = w.nparts = w.nvirtuals = 0;
    w.compact = w.instance = w.shares = false;
    w.instances = instances;
    if (is_compiletime(retval->source)) {
        long value = CompileTime_Get(retval->source)->value;
        made = constant_as_virtual(retval);
        if (made != NULL)
            v = made;
        else if ((vr_static_object((PyObject *)value) ||
                  vr_lasting_constant((PyObject *)value, 0)) &&
                 vr_add(&w, VR_CONST, value, SkFlagPyObj))
            shaped = true;
    }
    if (is_virtualtime(v->source)) {
        if (!settle_conditions(po, v, 0)) {
            vinfo_xdecref(made, po);
            vinfo_xdecref(writes, po);
            return -1;
        }
        /* an instance the call shares is no virtual of this value's */
        blocks = false;
        if (vr_walk(&w, v, true, 0) &&
            (w.nvirtuals > 0 || w.compact || w.shares)) {
            blocks = w.compact;
            for (j = 0; j < w.nparts; j++)
                blocks = blocks || (w.pflags[j] & VR_BLOCK);
            shaped = !lives || !blocks;
        }
    }
    if (shaped && (writes == NULL || vr_writes(&w, writes)))
        k = returns_shape(t, &w, end);
    if (writes != NULL && k < 0) {
        /* the writes can't go in the context: the instances go compact
           through their words, for the caller to take, and the value
           goes as it would without them */
        vinfo_xdecref(made, po);
        made = NULL;
        v = retval;
        shaped = false;
        vinfo_decref(writes, po);
        writes = NULL;
        if (!PsycoInstance_WritesCompact(po, holder))
            return -1;
        goto again;
    }
    if (k < 0 && shaped && w.compact && instances && !compacted) {
        /* no context is left for this shape: its instances go compact,
           whose shape may have one */
        compacted = true;
        v = retval;
        shaped = false;
        if (PsycoInstance_ReturnCompact(po, retval) < 0 ||
            !returns_join(po, t, retval))
            return -1;
        goto again;
    }
    if (k < 0 && shaped && blocks && !end && !lives && instances &&
        !w.shares) {
        /* no context is left for a value holding compact blocks: it goes
           compact itself, a block in the block context, whose caller reads
           its layout, rather than real */
        vinfo_t *block;
        if (!PsycoCompact_Ready(po, retval))
            return -1;
        block = PsycoCompact_Given(retval)
                    ? retval->array->items[iCOMPACT_BLOCK]
                    : NULL;
        if (block != NULL && is_runtime(block->source)) {
            w.count = w.nparts = w.nvirtuals = 0;
            if (vr_part(&w, block,
                        VR_OBJ | VR_BLOCK |
                            (is_rtnonneg(block->source) ? VR_NONNEG : 0)))
                k = returns_block(t, &w);
        }
    }
    /* the frame's hold on them goes as its locals' did; 'writes' keeps
       what it gives back */
    if (holder != NULL) {
        po->vlocals.items[INDEX_LOC_SHARED] = NULL;
        vinfo_decref(holder, po);
    }
    if (k < 0) {
        /* an object, a new reference */
        vinfo_xdecref(made, po);
        psyco_assert(writes == NULL);
        if (!compute_vinfo(retval, po))
            return -1;
        consume_reference(po, retval);
        if (!lives && retval->array->count > 0) {
            array_delete(retval->array, po);
            retval->array = NullArray;
        }
        *retsource = retval->source;
        return returns_object(t, end);
    }
    /* a yield's frame goes on holding its doubles, which no register
       keeps until the resume */
    BEGIN_CODE
    if (lives && psyco_xmm_live(po))
        XMM_SPILL();
    END_CODE
    /* the caller owns each object part */
    for (j = 0; j < w.nparts; j++) {
        vinfo_t *p = w.parts[j];
        if (!(w.pflags[j] & VR_OBJ))
            continue;
        if (is_compiletime(p->source)) {
            PyObject *o = (PyObject *)CompileTime_Get(p->source)->value;
            BEGIN_CODE
            INC_KNOWN_OB_REFCNT(o);
            END_CODE
        }
        else if (lives)
            psyco_incref_rt(po, p);
        else
            need_reference(po, p);
    }
    /* what a run-time part's known fields hold goes now, as an object's
       does */
    for (j = 0; j < w.nparts && !lives; j++) {
        vinfo_t *p = w.parts[j];
        if (p->array->count > 0) {
            array_delete(p->array, po);
            p->array = NullArray;
        }
    }
    BEGIN_CODE
    for (j = 0; j < w.nparts; j++) {
        vinfo_t *p = w.parts[j];
        int slot = vr_slot(w.pflags, j);
        if (slot >= LE_RETURN_PARTS) {
            int hw = slot - LE_RETURN_PARTS, in;
            code = xmm_operand_in(po, code, p, hw, &in);
            if (in != hw)
                MOVAPD_XMM_XMM(hw, in);
        }
        else if (is_runtime(p->source) && !RUNTIME_REG_IS_NONE(p) &&
                 REG_IS_XMM(RUNTIME_REG(p)))
            MOVQ_QR_XMM(le_return_regs[slot], XMM_HW(RUNTIME_REG(p)));
        else
            LOAD_REG_FROM(p->source, le_return_regs[slot]);
    }
    END_CODE
    for (j = 0; j < w.nparts && !lives; j++)
        if (is_runtime(w.parts[j]->source))
            w.parts[j]->source = remove_rtref(w.parts[j]->source);
    vinfo_xdecref(made, po);
    vinfo_xdecref(writes, po);
    /* where a C entry reads it (le_return_from_c) */
    *retsource = k == 0 ? CompileTime_New(1) : SOURCE_DUMMY;
    return k;
}

DEFINEFN int
psyco_return_context(PsycoObject *po, vinfo_t *retval, Source *retsource,
                     bool instances)
{
    return return_context(po, retval, retsource, false, instances);
}

DEFINEFN
PyObject *
le_return_box(le_return_shape_t *sh, const long *slots)
{
    PyObject *o;
    long parts[LE_RETURN_PARTS];
    int j;
    for (j = 0; j < sh->nparts; j++) parts[j] = slots[sh->slot[j]];
    switch (sh->fast) {
        case VRF_BLOCK:
            o = le_compact_real((le_compact_t *)parts[0]);
            le_compact_drop((le_compact_t *)parts[0]);
            return o;
        case VRF_LONG:
            return PyLong_FromLong(parts[sh->fastitems[0]]);
        case VRF_BOOL:
            return PyBool_FromLong(parts[sh->fastitems[0]]);
        case VRF_FLOAT: {
            double d;
            memcpy(&d, &parts[sh->fastitems[0]], sizeof(d));
            return PyFloat_FromDouble(d);
        }
        case VRF_TUPLE: {
            PyObject *items[LE_RETURN_PARTS];
            unsigned seen = 0; /* the parts given: a part may be two items */
            for (j = 0; j < sh->nfast; j++) {
                long x = sh->fastitems[j];
                items[j] = (PyObject *)(x >= 0 ? parts[x] : ~x);
                if (x < 0 || (seen & (1u << x)))
                    Py_INCREF(items[j]);
                else
                    seen |= 1u << x;
            }
            return PsycoTuple_FromArraySteal(items, sh->nfast);
        }
    }
    if (sh->made == NULL)
        shape_made(sh);
    o = direct_xobj_vinfo(sh->made, (char *)(parts - 1));
    for (j = 0; j < sh->nparts; j++)
        if (sh->pflags[j] & VR_BLOCK)
            le_compact_drop((le_compact_t *)parts[j]);
        else if (sh->pflags[j] & VR_OBJ)
            Py_DECREF((PyObject *)parts[j]);
    return o;
}

/* the value of 'items' from '*k' on, its parts taken from their
   registers into ones of the caller's */
static vinfo_t *
vr_received_value(PsycoObject *po, const le_return_shape_t *sh, int *k,
                  vinfo_t **parts, vinfo_t *const *shared, int nshared)
{
    const long *items = sh->items;
    long kind = items[*k], value = items[*k + 1], extra = items[*k + 2];
    vinfo_t *v;
    int i;
    *k += 3;
    switch (kind) {
        case VR_CONST:
            if (extra & SkFlagPyObj)
                Py_INCREF((PyObject *)value); /* the constant's owner's */
            return vinfo_new(CompileTime_NewSk(sk_new(value, extra)));
        case VR_PART:
            if (parts[value] == NULL) {
                reg_t rg;
                int slot = sh->slot[value];
                BEGIN_CODE
                if (slot >= LE_RETURN_PARTS) {
                    NEED_FREE_XMM(rg);
                    MOVAPD_XMM_XMM(XMM_HW(rg), slot - LE_RETURN_PARTS);
                }
                else {
                    NEED_FREE_REG(rg);
                    MOV_R_R(rg, le_return_regs[slot]);
                }
                END_CODE
                parts[value] = new_rtvinfo(po, rg, (extra & VR_OBJ) != 0,
                                           (extra & VR_NONNEG) != 0);
                if (extra & VR_BLOCK)
                    PsycoCompact_Owned(po, parts[value]);
            }
            else
                vinfo_incref(parts[value]);
            return parts[value];
        case VR_VIRTUAL:
            v = vinfo_new(VirtualTime_New((source_virtual_t *)value));
            v->array = array_new(extra);
            for (i = 0; i < extra; i++)
                v->array->items[i] =
                    vr_received_value(po, sh, k, parts, shared, nshared);
            return v;
        case VR_SHARED:
            /* a callee's code is entered only by calls that share the
               instances its entry was compiled for */
            psyco_assert(value < nshared);
            vinfo_incref(shared[value]);
            return shared[value];
        default:
            return NULL;
    }
}

/* the value of context 'k' of the callee's contexts 't' (an object for
   LE_RETURN_MERGED), taken from the registers its return left it in, and
   in *writes what the callee wrote into the instances the call shares,
   'shared' (vr_writes), or NULL */
static vinfo_t *
return_received(PsycoObject *po, le_returns_t *t, int k,
                vinfo_t *const *shared, int nshared, vinfo_t **writes)
{
    le_return_shape_t *sh =
        k != LE_RETURN_MERGED && k < t->count ? t->shapes[k] : NULL;
    vinfo_t *parts[LE_RETURN_PARTS] = {NULL};
    vinfo_t *v;
    int i = 0;
    psyco_assert(k == LE_RETURN_MERGED || k < t->count);
    if (sh == NULL) {
        v = run_time_result(po, CfReturnTypePtr);
        v->source = add_rtref(v->source);
        return v;
    }
    v = vr_received_value(po, sh, &i, parts, shared, nshared);
    if (sh->fast == VRF_BLOCK)
        return PsycoCompact_Returned(po, v);
    if (i < sh->nitems) {
        /* generator steps are never given any */
        psyco_assert(writes != NULL);
        *writes = vr_received_value(po, sh, &i, parts, shared, nshared);
    }
    if (sh->compact)
        po->pr.instances = 1;
    return v;
}

DEFINEFN bool
le_return_shape_shares(const le_return_shape_t *sh)
{
    return sh != NULL && shape_shares(sh);
}
