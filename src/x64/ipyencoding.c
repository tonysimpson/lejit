#include "ipyencoding.h"
#include "../Python/frames.h"
#include "../returns.h"
#include "../segments.h"
#include "../compact.h"
#include "../blockmem.h"
#include "../generators.h"
#include "../pycodegen.h"
#include "../codemanager.h"
/* LE_GC_UNTRACKED_TEST */
#include "../mechanisms/store_gc.h"
#if LE_HAS_FRAME_STACKREFS
/* Py_TAG_REFCNT, PyStackRef_NULL */
#include "../mechanisms/frames.h"
#endif
/* PyLazyImport_Type */
#include "../Python/pycinternal.h"
#include "../Python/pyruntime.h"
#include "../Python/frames.h"
#include "../mechanisms/tstate.h"

/* Emitted code's view of the shape of dict keys (pobject.h:le_dict_shape):
   a compare of the keys at 'rk' with an immediate, which ends the
   instruction (shape_imm_t), or a load */
#if LE_HAS_DICT_KEYS_KIND
#define KEYS_SHAPE_CMP(shape, rk) \
    CMP_I16_WO(shape, rk, offsetof(le_dictkeys_t, dk_log2_index_bytes))
#define KEYS_SHAPE_LOAD(r, rk) \
    MOVZX_DR_WO(r, rk, offsetof(le_dictkeys_t, dk_log2_index_bytes))
#else
#define KEYS_SHAPE_CMP(shape, rk) \
    CMP_I32_O(shape, rk, offsetof(le_dictkeys_t, dk_size))
#define KEYS_SHAPE_LOAD(r, rk) MOV_R_O(r, rk, offsetof(le_dictkeys_t, dk_size))
#endif

DEFINEFN void
function_return(PsycoObject *po, Source retval, int nframelocal, long retpos,
                int context)
{
    int pre_return_stack_correction;
    BEGIN_CODE
    /* the return value in RAX, which nothing below changes; a return
       with none leaves RAX as it is */
    if (retval != SOURCE_DUMMY)
        LOAD_REG_FROM(retval, REG_FUNCTIONS_RETURN);
    (void)nframelocal; /* the frame's header words go with the rest */

    /* down to the return address, which a plain 'ret' pops: the caller
       removes the frame base and the arguments it pushed, as C does */
    pre_return_stack_correction = retpos - po->stack_depth;
    STACK_CORRECTION(pre_return_stack_correction);
    po->stack_depth += pre_return_stack_correction;
    RETURN_CONTEXT_SET(context);
    RET();
    po->stack_depth = 0;

    END_CODE
}

/* the live XMM registers stored below RSP and loaded back, around a call
   on a path that must leave the state as it was; 'area' is the bytes used */
static int
xmm_live_count(PsycoObject *po)
{
    reg_t rg;
    int n = 0;
    for (rg = REG_X64_XMM8; rg <= REG_X64_XMM14; rg++)
        n += REG_NUMBER(po, rg) != NULL;
    return n;
}
static code_t *
xmm_save_live(PsycoObject *po, code_t *code, int *area)
{
    reg_t rg;
    int n = 0;
    *area = 8 * xmm_live_count(po);
    STACK_CORRECTION(*area);
    po->stack_depth += *area;
    psyco_stack_seen(po);
    n = 0;
    for (rg = REG_X64_XMM8; rg <= REG_X64_XMM14; rg++)
        if (REG_NUMBER(po, rg) != NULL) {
            MOVSD_O_XMM(REG_X64_RSP, 8 * n, XMM_HW(rg));
            n++;
        }
    return code;
}
static code_t *
xmm_restore_live(PsycoObject *po, code_t *code, int area)
{
    reg_t rg;
    int n = 0;
    extra_assert(8 * xmm_live_count(po) == area);
#if ALL_CHECKS
    code = psyco_clobber_xmm(code); /* as the C code may */
#endif
    for (rg = REG_X64_XMM8; rg <= REG_X64_XMM14; rg++)
        if (REG_NUMBER(po, rg) != NULL) {
            MOVSD_XMM_O(XMM_HW(rg), REG_X64_RSP, 8 * n);
            n++;
        }
    STACK_CORRECTION(-area);
    po->stack_depth -= area;
    return code;
}

/* a forward 8-bit jump, on 'cc' or always (CC_ALWAYS_TRUE), whose end is
   put in '*end' for short_jump_land */
static code_t *
short_jump(code_t *code, condition_code_t cc, code_t **end)
{
    code[0] = cc == CC_ALWAYS_TRUE ? 0xEB : 0x70 | cc;
    *end = code + 2;
    return code + 2;
}
static void
short_jump_land(code_t *code, code_t *end)
{
    long amount = (long)code - (long)end;
    /* every build: one too far would jump somewhere else */
    psyco_assert(0 <= amount && amount < 128);
    if (end[-2] == 0xEB)
        le_trace_jump(end - 2, code);
    else
        le_trace_jump_cond(end - 2, end, code);
    end[-1] = (code_t)amount;
}
/* a forward 32-bit jump, on 'cc' or always, whose end is put in '*end' for
   psyco_near_land */
static code_t *
near_jump(code_t *code, condition_code_t cc, code_t **end)
{
    if (cc == CC_ALWAYS_TRUE) {
        code[0] = 0xE9;
        code += 5;
    }
    else {
        code[0] = 0x0F;
        code[1] = 0x80 | cc;
        code += 6;
    }
    *end = code;
    return code;
}
DEFINEFN void
psyco_near_land(code_t *code, code_t *end)
{
    if (end[-5] == 0xE9)
        le_trace_jump(end - 5, code);
    else
        le_trace_jump_cond(end - 6, end, code);
    *(dword_t *)(end - 4) = (dword_t)((long)code - (long)end);
}

/* the running interpreter, whose float free list is at fl's offsets, in
   't' */
static code_t *
free_list_interp(code_t *code, const le_free_list_t *fl, reg_t t)
{
    if (fl->tstate_word == NULL)
        MOV_R_FS(t, fl->tstate_at);
    else {
        MOV_R_I(t, (long)fl->tstate_word);
        MOV_R_O(t, t, 0);
    }
    MOV_R_O(t, t, fl->interp_at);
    return code;
}

/* the list's count, in the interpreter in 't', changed by 'by' */
static code_t *
free_list_count_add(code_t *code, const le_free_list_t *fl, reg_t t, int by)
{
    if (fl->count_is_int) {
        ADD_DO_I8(t, fl->count_at, by);
    }
    else {
        ADD_O_I8(t, fl->count_at, by);
    }
    return code;
}

/*   RG = [class's free]; test RG, RG; je SLOW
     [class's free] = [RG]; [RG + head] = layout
     [RG + meta] = 1 (the count, the maker's); [RG + id] = 0; jmp DONE
   SLOW: (live XMM saved) call LeBlock_New(layout); RG = rax
   DONE: test RG, RG
   This is LeBlock_New's path for a block of a layout with no ops when
   one of its class is free (blockmem.h). A block reused so holds what it
   held when it was freed: the caller writes every slot. Checked builds
   always call LeBlock_New, which checks the block it reuses. */
DEFINEFN vinfo_t *
psyco_compact_new(PsycoObject *po, le_layout_t *layout)
{
    le_block_class_t *cls = layout->cls;
    bool inline_path = !ALL_CHECKS;
    char xmm_call = po->xmm_call;
    int xmm_live, xmm_area = 0;
    vinfo_t *v;
    reg_t rg, kept = REG_TRANSIENT_2;
    code_t *empty = NULL, *done = NULL;
    if (!is_respawning(po) && po->codelimit - po->code < 256)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    NEED_FREE_REG(rg); /* callee-saved: the call keeps it */
    xmm_live = xmm_live_count(po);
    if (inline_path) {
        _Static_assert(offsetof(le_block_class_t, free) == 0,
                       "the class's free list is its first word");
        _Static_assert(offsetof(le_compact_t, head) == 0,
                       "a free block's head is the next");
        /* a layout is below 2 GB: its address is a sign-extended
           immediate */
        extra_assert((uintptr_t)layout < ((uintptr_t)1 << 31));
        MOV_R_I(kept, (long)&cls->free);
        MOV_R_A(rg, kept);
        TEST_R_R(rg, rg);
        code = short_jump(code, CC_E, &empty);
        MOV_R_A(REG_X64_RCX, rg);
        MOV_A_R(kept, REG_X64_RCX);
        MOV_O_I32(rg, offsetof(le_compact_t, head), (long)layout);
        MOV_O_I32(rg, offsetof(le_compact_t, meta), 1);
        MOV_O_I32(rg, offsetof(le_compact_t, id), 0);
        code = near_jump(code, CC_ALWAYS_TRUE, &done);
        short_jump_land(code, empty);
    }
    if (xmm_live > 0) {
        code = xmm_save_live(po, code, &xmm_area);
        po->xmm_call = XMM_CALL_KEPT;
    }
    BEGIN_CALL(1);
    CALL_SET_ARG_IMMED((long)layout, 0);
    END_CALL_I(LeBlock_New);
    if (xmm_area > 0)
        code = xmm_restore_live(po, code, xmm_area);
    po->xmm_call = xmm_call;
    MOV_R_R(rg, REG_X64_RAX);
    if (done != NULL)
        psyco_near_land(code, done);
    TEST_R_R(rg, rg);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

/*   RG = [class's free]; test RG, RG; je SLOW
     [class's free] = [RG]; [class's count] -= 1; jmp DONE
   SLOW: (live XMM saved) call le_reserve(class); RG = rax
   DONE: test RG, RG
   le_reserve's pop where the class has one free; the caller writes the
   first word. Checked builds always call. */
DEFINEFN vinfo_t *
psyco_reserve_take(PsycoObject *po, le_reserve_class_t *cls)
{
    char xmm_call = po->xmm_call;
    int xmm_live, xmm_area = 0;
    vinfo_t *v;
    reg_t rg, kept = REG_TRANSIENT_2;
    code_t *empty = NULL, *done = NULL;
    if (!is_respawning(po) && po->codelimit - po->code < 128)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    NEED_FREE_REG(rg); /* callee-saved: the call keeps it */
    xmm_live = xmm_live_count(po);
    if (!ALL_CHECKS) {
        MOV_R_I(kept, (long)&cls->free);
        MOV_R_A(rg, kept);
        TEST_R_R(rg, rg);
        code = short_jump(code, CC_E, &empty);
        MOV_R_A(REG_X64_RCX, rg);
        MOV_A_R(kept, REG_X64_RCX);
        _Static_assert(offsetof(le_reserve_class_t, free) == 0,
                       "the class's free list is its first word");
        _Static_assert(offsetof(le_reserve_class_t, count) < 128,
                       "the class's count is at an 8-bit offset");
        SUB_O8_I8(kept, offsetof(le_reserve_class_t, count), 1);
        code = near_jump(code, CC_ALWAYS_TRUE, &done);
        short_jump_land(code, empty);
    }
    if (xmm_live > 0) {
        code = xmm_save_live(po, code, &xmm_area);
        po->xmm_call = XMM_CALL_KEPT;
    }
    BEGIN_CALL(1);
    CALL_SET_ARG_IMMED((long)cls, 0);
    END_CALL_I(le_reserve);
    if (xmm_area > 0)
        code = xmm_restore_live(po, code, xmm_area);
    po->xmm_call = xmm_call;
    MOV_R_R(rg, REG_X64_RAX);
    if (done != NULL)
        psyco_near_land(code, done);
    TEST_R_R(rg, rg);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

/*   [type unknown] cmp [RG + ob_type], type; jne GENERIC
     [ints]         cmp qword [RG + lv_tag], 16; jae GENERIC   (not compact)
     [ref tracer]   cmp qword [tracer], 0; jne GENERIC
     t = the interpreter; cmp count, most; jae GENERIC   (unsigned: a
                                    disabled list's -1 is above too)
     [RG + link] = [t + head]; [t + head] = RG; count += 1; jmp DONE
   GENERIC: */
DEFINEFN code_t *
psyco_box_push(code_t *code, const le_free_list_t *fl, reg_t rg, bool known,
               code_t **done)
{
    reg_t t = REG_TRANSIENT_1, w = REG_TRANSIENT_2;
    code_t *other = NULL, *large = NULL, *traced = NULL, *full;
    if (!known) {
        MOV_R_I(w, (long)fl->type);
        CMP_R_O8(w, rg, LE_OFS_PyObject__ob_type);
        code = short_jump(code, CC_NE, &other);
    }
    if (fl->tag_at >= 0) {
        CMP_I8_O(16, rg, fl->tag_at);
        code = short_jump(code, CC_NB, &large);
    }
    if (fl->tracer != NULL) {
        MOV_R_I(t, (long)fl->tracer);
        CMP_I8_A(0, t);
        code = short_jump(code, CC_NE, &traced);
    }
    code = free_list_interp(code, fl, t);
    if (fl->count_is_int) {
        CMP_I8_DO(fl->most, t, fl->count_at);
    }
    else {
        CMP_I8_O(fl->most, t, fl->count_at);
    }
    code = short_jump(code, CC_NB, &full);
    MOV_R_O(w, t, fl->head_at);
    MOV_O_R(rg, fl->link_at, w);
    MOV_O_R(t, fl->head_at, rg);
    code = free_list_count_add(code, fl, t, 1);
    code = near_jump(code, CC_ALWAYS_TRUE, done);
    if (other != NULL)
        short_jump_land(code, other);
    if (large != NULL)
        short_jump_land(code, large);
    if (traced != NULL)
        short_jump_land(code, traced);
    short_jump_land(code, full);
    return code;
}

/*   [old]    RG = old; test RG, RG; jz FRESH (an unset slot)
              [type unknown] cmp [RG + ob_type], &PyFloat_Type; jne FRESH
              cmp qword [RG], 1; jne FRESH
              [ref tracer]  cmp qword [tracer], 0; jne FRESH
              [tracemalloc] cmp dword [tracing], 0; jne FRESH
              qword [RG] = 2; [a list] jmp WRITE
   FRESH: [no list: FRESH is SLOW]
     t = the interpreter; RG = [t + head]; test RG, RG; jz SLOW
     [ref tracer]  cmp qword [tracer], 0; jne SLOW
     [tracemalloc] cmp dword [tracing], 0; jne SLOW
     [t + head] = [RG + link]; count -= 1
     qword [RG] = 1 (the whole refcount word)
     [linked through ob_type] [RG + ob_type] = &PyFloat_Type
   WRITE: [RG + ob_fval] = fval; jmp DONE
   SLOW: (live XMM saved) xmm0 = fval; call PyFloat_FromDouble; RG = rax
   DONE: test RG, RG
   Hand-allocated like psyco_long_from_word, so the compiler's state is
   the same on every path. */
DEFINEFN vinfo_t *
psyco_float_from_double(PsycoObject *po, vinfo_t *fval, vinfo_t *old)
{
    const le_free_list_t *fl = le_float_free_list();
    const int *tracing = NULL;
    void *tracer = NULL;
    char xmm_call = po->xmm_call;
    int xmm_live, xmm_area = 0;
    vinfo_t *v;
    reg_t rg, rv = REG_X64_RSI, t = REG_TRANSIENT_1, w = REG_TRANSIENT_2;
    code_t *empty = NULL, *traced = NULL, *tracing_jump = NULL, *done = NULL;
    code_t *fresh[5] = {NULL}, *reused = NULL;
    int nfresh = 0, i;
    PyTypeObject *old_type = NULL;
    extra_assert(is_runtime(fval->source));
    if (old != NULL && is_runtime(old->source))
        old_type = Psyco_KnownType(old);
    if (old != NULL && (!is_runtime(old->source) ||
                        (old_type != NULL && old_type != &PyFloat_Type) ||
                        !le_new_reference_watchers(&tracing, &tracer)))
        old = NULL;
    if (!is_respawning(po) && po->codelimit - po->code < 256)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    NEED_FREE_REG(rg); /* callee-saved: the call keeps it */
    xmm_live = xmm_live_count(po);
    if (RUNTIME_REG_IS_NONE(fval))
        LOAD_REG_FROM_RT(fval->source, rv);
    else if (REG_IS_XMM(RUNTIME_REG(fval)))
        MOVQ_QR_XMM(rv, XMM_HW(RUNTIME_REG(fval)));
    else
        MOV_R_R(rv, RUNTIME_REG(fval));
    if (old != NULL) {
        /* the caller lets go of old's reference after this: a float
           nothing else holds is the new one, its count one more for it */
        if (RUNTIME_REG_IS_NONE(old))
            LOAD_REG_FROM_RT(old->source, rg);
        else
            MOV_R_R(rg, RUNTIME_REG(old));
        TEST_R_R(rg, rg);
        code = short_jump(code, CC_E, &fresh[nfresh++]);
        if (old_type == NULL) {
            MOV_R_I(w, (long)&PyFloat_Type);
            CMP_R_O8(w, rg, LE_OFS_PyObject__ob_type);
            code = short_jump(code, CC_NE, &fresh[nfresh++]);
        }
        CMP_I8_O(1, rg, 0);
        code = short_jump(code, CC_NE, &fresh[nfresh++]);
        if (tracer != NULL) {
            MOV_R_I(w, (long)tracer);
            CMP_I8_A(0, w);
            code = short_jump(code, CC_NE, &fresh[nfresh++]);
        }
        if (tracing != NULL) {
            CMP_I8_DABS(0, tracing);
            code = short_jump(code, CC_NE, &fresh[nfresh++]);
        }
        MOV_O_I32(rg, 0, 2);
        if (fl != NULL) {
            code = short_jump(code, CC_ALWAYS_TRUE, &reused);
            for (i = 0; i < nfresh; i++) short_jump_land(code, fresh[i]);
            nfresh = 0;
        }
    }
    if (fl != NULL) {
        code = free_list_interp(code, fl, t);
        MOV_R_O(rg, t, fl->head_at);
        TEST_R_R(rg, rg);
        code = short_jump(code, CC_E, &empty);
        if (fl->tracer != NULL) {
            MOV_R_I(w, (long)fl->tracer);
            CMP_I8_A(0, w);
            code = short_jump(code, CC_NE, &traced);
        }
        if (fl->tracing != NULL) {
            CMP_I8_DABS(0, fl->tracing);
            code = short_jump(code, CC_NE, &tracing_jump);
        }
        MOV_R_O(w, rg, fl->link_at);
        MOV_O_R(t, fl->head_at, w);
        code = free_list_count_add(code, fl, t, -1);
        MOV_O_I32(rg, 0, 1);
        if (fl->link_at == LE_OFS_PyObject__ob_type) {
            MOV_R_I(w, (long)&PyFloat_Type);
            MOV_O_R(rg, LE_OFS_PyObject__ob_type, w);
        }
    }
    if (reused != NULL)
        short_jump_land(code, reused);
    if (fl != NULL || old != NULL) {
        MOV_O_R(rg, offsetof(PyFloatObject, ob_fval), rv);
        code = near_jump(code, CC_ALWAYS_TRUE, &done);
    }
    if (empty != NULL)
        short_jump_land(code, empty);
    if (traced != NULL)
        short_jump_land(code, traced);
    if (tracing_jump != NULL)
        short_jump_land(code, tracing_jump);
    for (i = 0; i < nfresh; i++) short_jump_land(code, fresh[i]);
    if (xmm_live > 0) {
        code = xmm_save_live(po, code, &xmm_area);
        po->xmm_call = XMM_CALL_KEPT;
    }
    BEGIN_CALL(0);
    MOVQ_XMM_QR(0, rv);
    END_CALL_I(PyFloat_FromDouble);
    if (xmm_area > 0)
        code = xmm_restore_live(po, code, xmm_area);
    po->xmm_call = xmm_call;
    MOV_R_R(rg, REG_X64_RAX);
    if (fl != NULL || old != NULL)
        psyco_near_land(code, done);
    TEST_R_R(rg, rg);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

_Static_assert(Py_TPFLAGS_HEAPTYPE == 1 << 9,
               "the heap type flag is bit 1 of tp_flags' second byte");

/*   RG = the word (a real object); t = [RG + ob_type]
     test byte [t + tp_flags + 1], 2 (a heap type); jz DONE
     cmp dword [RG + ob_refcnt], 1; jne DONE
     (live XMM saved) call le_slot_take_back(block, offset); RG = rax
   DONE:
   Hand-allocated like psyco_float_from_double, so the compiler's state is
   the same on both paths. The jumps to DONE are 32-bit: saving and loading
   the live XMM registers can make the call's path longer than an 8-bit jump
   reaches (132 bytes with six). */
DEFINEFN vinfo_t *
psyco_slot_take_back(PsycoObject *po, vinfo_t *block, long offset, vinfo_t *w)
{
    char xmm_call = po->xmm_call;
    int xmm_live, xmm_area = 0;
    vinfo_t *v;
    reg_t rg, t = REG_TRANSIENT_1;
    code_t *plain, *shared;
    extra_assert(is_runtime(w->source) && is_runtime(block->source));
    if (!is_respawning(po) && po->codelimit - po->code < 256)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    NEED_FREE_REG(rg); /* callee-saved: the call keeps it */
    xmm_live = xmm_live_count(po);
    if (RUNTIME_REG_IS_NONE(w))
        LOAD_REG_FROM_RT(w->source, rg);
    else
        MOV_R_R(rg, RUNTIME_REG(w));
    MOV_R_O(t, rg, offsetof(PyObject, ob_type));
    TEST_I8_BO(t, offsetof(PyTypeObject, tp_flags) + 1, 2);
    code = near_jump(code, CC_E, &plain);
    CMP_I8_DO(1, rg, 0);
    code = near_jump(code, CC_NE, &shared);
    if (xmm_live > 0) {
        code = xmm_save_live(po, code, &xmm_area);
        po->xmm_call = XMM_CALL_KEPT;
    }
    BEGIN_CALL(2);
    CALL_SET_ARG_IMMED(offset, 1);
    CALL_SET_ARG_FROM_RT(block->source, 0);
    END_CALL_I(le_slot_take_back);
    if (xmm_area > 0)
        code = xmm_restore_live(po, code, xmm_area);
    po->xmm_call = xmm_call;
    MOV_R_R(rg, REG_X64_RAX);
    psyco_near_land(code, plain);
    psyco_near_land(code, shared);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

#if LE_HAS_DEALLOC_DEFERS_TO_TRASHCAN
_Static_assert(Py_TPFLAGS_HAVE_GC >> 8 < 256 &&
                   (Py_TPFLAGS_HAVE_GC & 255) == 0,
               "the GC flag is tested in tp_flags' second byte");

/* Frees the object in RDI, at a stack aligned for a call, as _Py_Dealloc
   would, given the ref tracer's word: 'fn' is the tp_dealloc of its type,
   one the GC tracks, or NULL for a type known only at run time. With no
   tracer set, a type the GC doesn't track is freed with tp_dealloc; one it
   tracks, where _Py_Dealloc's trashcan test is known to be the one made
   here (Python/pyruntime.c:le_trashcan_words), is freed with tp_dealloc
   while the margin is 4 or more, and a delete_later chain left is then
   emptied, as _Py_Dealloc does. The margin is measured at the call, a few
   bytes above where _Py_Dealloc measures it. Everything else calls
   _Py_Dealloc. Changes R10, R11 and what a C call changes. */
DEFINEFN
code_t *
dealloc_testing_margin(code_t *code, PsycoObject *po, destructor fn,
                       void *tracer)
{
    long tstate_at, soft_at, chain_at, room;
    bool margin = le_trashcan_words(&tstate_at, &soft_at, &chain_at, &room);
    reg_t tp = REG_TRANSIENT_1, ts = REG_TRANSIENT_2;
    code_t *traced, *by_flag = NULL, *low = NULL, *no_chain = NULL,
                    *chained = NULL, *untracked = NULL;
    extra_assert(fn == NULL || margin);
    if (LE_BODY_CODE(po)) {
        /* the margin is the thread stack's, where _Py_Dealloc measures it */
        CALL_I(_Py_Dealloc);
        return code;
    }
    MOV_R_I(ts, (long)tracer);
    CMP_I8_A(0, ts);
    code = short_jump(code, CC_NE, &traced);
    if (fn == NULL) {
        /* without the test here, a type the GC tracks is _Py_Dealloc's */
        MOV_R_O8(tp, REG_X64_RDI, LE_OFS_PyObject__ob_type);
        TEST_I8_BO(tp, LE_OFS_PyTypeObject__tp_flags + 1,
                   Py_TPFLAGS_HAVE_GC >> 8);
        code = short_jump(code, margin ? CC_E : CC_NE, &by_flag);
    }
    if (margin) {
        /* below a margin of 4: the C stack pointer under the soft limit
           plus 'room' */
        MOV_R_FS(ts, tstate_at);
        MOV_R_O(ts, ts, soft_at);
        ADD_R_I32(ts, room);
        CMP_R_R(ts, REG_X64_RSP);
        code = short_jump(code, CC_B, &low);
        if (fn == NULL) {
            MOV_R_O8(tp, tp, LE_OFS_PyTypeObject__tp_dealloc);
            CALL_R(tp);
        }
        else
            CALL_I(fn);
        MOV_R_FS(ts, tstate_at);
        CMP_I8_O(0, ts, chain_at);
        code = short_jump(code, CC_E, &no_chain);
        MOV_R_R(REG_X64_RDI, ts);
        CALL_I(_PyTrash_thread_destroy_chain);
        code = short_jump(code, CC_ALWAYS_TRUE, &chained);
    }
    if (fn == NULL) {
        if (margin)
            short_jump_land(code, by_flag);
        MOV_R_O8(tp, tp, LE_OFS_PyTypeObject__tp_dealloc);
        CALL_R(tp);
        code = short_jump(code, CC_ALWAYS_TRUE, &untracked);
    }
    short_jump_land(code, traced);
    if (by_flag != NULL && !margin)
        short_jump_land(code, by_flag);
    if (low != NULL)
        short_jump_land(code, low);
    CALL_I(_Py_Dealloc);
    if (no_chain != NULL) {
        short_jump_land(code, no_chain);
        short_jump_land(code, chained);
    }
    if (untracked != NULL)
        short_jump_land(code, untracked);
    return code;
}
#endif

/* What a decref of an object of 'type' (NULL where it is known only at run
   time) calls at 0: '*fn', or NULL for its type's, read at run time; with a
   ref tracer that _Py_Dealloc reports to, '*tracer' is its word, which is
   compared with 0 before each call, and _Py_Dealloc is called instead
   while one is set. Returns whether _Py_Dealloc may defer the free to the
   trashcan, which dealloc_testing_margin tests. */
static bool
dealloc_choice(PyTypeObject *type, destructor *fn, void **tracer)
{
    bool trash = false;
    *fn = type != NULL ? type->tp_dealloc : NULL;
    *tracer = NULL;
#if defined(Py_TRACE_REFS)
    *fn = _Py_Dealloc;
#elif LE_HAS_DEALLOC_DEFERS_TO_TRASHCAN
    if (type == NULL || (type->tp_flags & Py_TPFLAGS_HAVE_GC)) {
        long unused;
        trash = type == NULL ||
                le_trashcan_words(&unused, &unused, &unused, &unused);
        if (!trash)
            *fn = _Py_Dealloc;
    }
#endif
#if LE_HAS_DEALLOC_HOOKS
    if (*fn != _Py_Dealloc && (*tracer = le_ref_tracer_word()) == NULL) {
        *fn = _Py_Dealloc;
        trash = false;
    }
#endif
    return trash;
}

/* the float and int free lists a decref of an object of 'type' pushes on,
   each NULL where it doesn't */
static void
boxes_freed_inline(PyTypeObject *type, const le_free_list_t **floats,
                   const le_free_list_t **ints)
{
    *floats =
        type == NULL || type == &PyFloat_Type ? le_float_free_list() : NULL;
    *ints = type == NULL || type == &PyLong_Type ? le_int_free_list() : NULL;
}

/* A free on a decref's zero path. One that may run Python is a call that
   may: the values held only in registers are pushed, so the call's
   record finds every value in a slot, and the call has a record (frames.h:
   psyco_note_free) and stores the frame base as the thread's current
   frame. One that may not is a plain call. Either leaves the compiler's
   state as it was, as the path is taken only at run time. */
typedef struct {
    int npushed;
    reg_t pushed[REG_TOTAL];
    char outer_noted;
    le_call_record_t *outer_record;
} free_site_t;

/* the GP registers free_begin pushes: those holding a value with no
   slot, but 'rg', the value freed */
static int
free_spills(PsycoObject *po, reg_t rg)
{
    reg_t r;
    int n = 0;
    for (r = 0; r < REG_X64_XMM8; r++) {
        vinfo_t *vi = REG_NUMBER(po, r);
        n += r != rg && vi != NULL && RUNTIME_STACK(vi) == RUNTIME_STACK_NONE;
    }
    return n;
}

/* after xmm_save_live, whose 'xmm_area' bytes hold the XMM values */
static code_t *
site_begin(PsycoObject *po, code_t *code, reg_t rg, bool python, int xmm_area,
           free_site_t *fs, void (*note)(PsycoObject *, const long *));

static code_t *
free_begin(PsycoObject *po, code_t *code, reg_t rg, bool python, int xmm_area,
           free_site_t *fs)
{
    return site_begin(po, code, rg, python, xmm_area, fs, psyco_note_free);
}

/* the values held only in registers pushed, and the record of the call
   that follows, made by 'note' */
static code_t *
site_begin(PsycoObject *po, code_t *code, reg_t rg, bool python, int xmm_area,
           free_site_t *fs, void (*note)(PsycoObject *, const long *))
{
    long reg_pos[REG_TOTAL];
    reg_t r;
    int n = 0;
    fs->npushed = 0;
    fs->outer_noted = po->pr.call_noted;
    fs->outer_record = po->call_record;
    po->pr.call_noted = 0;
    po->call_record = NULL;
    if (!python)
        return code;
    for (r = 0; r < REG_TOTAL; r++) {
        reg_pos[r] = RUNTIME_STACK_NONE;
        /* xmm_save_live's area, from its low end up */
        if (REG_IS_XMM(r) && REG_NUMBER(po, r) != NULL && xmm_area > 0)
            reg_pos[r] = po->stack_depth - 8 * n++;
    }
    for (r = 0; r < REG_X64_XMM8; r++) {
        vinfo_t *vi = REG_NUMBER(po, r);
        if (vi == NULL || r == rg || RUNTIME_STACK(vi) != RUNTIME_STACK_NONE)
            continue;
        PUSH_R(r);
        psyco_inc_stackdepth(po);
        reg_pos[r] = po->stack_depth;
        fs->pushed[fs->npushed++] = r;
    }
    /* the record goes below the code (psyco_code_record) */
    po->code = code;
    note(po, reg_pos);
    po->call_replay = po->pr.call_noted && po->pr.co != NULL;
    return code;
}

static code_t *
free_end(PsycoObject *po, code_t *code, free_site_t *fs)
{
    while (fs->npushed > 0) {
        reg_t r = fs->pushed[--fs->npushed];
        POP_R(r);
        psyco_dec_stackdepth(po);
    }
    po->pr.call_noted = fs->outer_noted;
    po->call_record = fs->outer_record;
    po->call_replay = 0;
    return code;
}

DEFINEFN
bool
decref_dealloc_long(PsycoObject *po, PyTypeObject *type)
{
    destructor fn;
    void *tracer;
    const le_free_list_t *floats, *ints;
    boxes_freed_inline(type, &floats, &ints);
    return xmm_live_count(po) > 0 || dealloc_choice(type, &fn, &tracer) ||
           floats != NULL || ints != NULL ||
           (psyco_dealloc_may_run_python(type) &&
            free_spills(po, REG_NONE) > 0);
}

DEFINEFN
code_t *
decref_dealloc_calling(code_t *code, PsycoObject *po, reg_t rg,
                       PyTypeObject *type)
{
    destructor fn;
    void *tracer;
    bool trash = dealloc_choice(type, &fn, &tracer);
    char xmm_call = po->xmm_call;
    int xmm_live = xmm_live_count(po), xmm_area = 0;
    const le_free_list_t *floats, *ints;
    bool far, python = psyco_dealloc_may_run_python(type);
    free_site_t fs;
    code_t *float_pushed = NULL, *int_pushed = NULL;
    boxes_freed_inline(type, &floats, &ints);
    far = xmm_live > 0 || trash || floats != NULL || ints != NULL ||
          LE_BODY_CODE(po) || (python && free_spills(po, rg) > 0);
    extra_assert(LE_OFS_PyObject__ob_type < 128);
    extra_assert(LE_OFS_PyTypeObject__tp_dealloc < 128);
#if LE_HAS_IMMORTAL_OBJECTS
    /* as Py_DECREF, an immortal (its count's low 32 bits negative) is left
       alone */
    NEED_CC_REG(rg);
    CMP_I8_DA(0, rg);
    BEGIN_COND_JUMP_OF(1, CC_S, far);
    LE_SUB_OB_REFCNT(rg);
#else
    DEC_OB_REFCNT_NZ(rg);
#endif
    /* NE is the not zero flag; saving XMM registers, the trashcan's test,
       a box's push or the switch to the thread's stack makes the path too
       long for an 8-bit jump */
    BEGIN_COND_JUMP_OF(0, CC_NE, far);
    if (floats != NULL)
        code = psyco_box_push(code, floats, rg, type != NULL, &float_pushed);
    if (ints != NULL)
        code = psyco_box_push(code, ints, rg, type != NULL, &int_pushed);
    if (xmm_live > 0) {
        code = xmm_save_live(po, code, &xmm_area);
        po->xmm_call = XMM_CALL_KEPT;
    }
    code = free_begin(po, code, rg, python, xmm_area, &fs);
#if LE_HAS_DEALLOC_DEFERS_TO_TRASHCAN
    if (trash) {
        BEGIN_CALL_STORING(1, python);
        CALL_SET_ARG_FROM_REG(rg, 0);
        code = dealloc_testing_margin(code, po, fn, tracer);
        END_CALLS();
    }
    else
#endif
#if LE_HAS_DEALLOC_HOOKS
        if (tracer != NULL) {
        BEGIN_CALL_STORING(1, python);
        CALL_SET_ARG_FROM_REG(rg, 0);
        MOV_R_I(REG_TRANSIENT_1, (long)tracer);
        CMP_I8_A(0, REG_TRANSIENT_1);
        MOV_R_I(REG_TRANSIENT_1, (long)_Py_Dealloc); /* keeps the flags */
        BEGIN_SHORT_COND_JUMP(2, CC_NE);
        if (fn == NULL) {
            MOV_R_O8(REG_TRANSIENT_1, rg, LE_OFS_PyObject__ob_type);
            MOV_R_O8(REG_TRANSIENT_1, REG_TRANSIENT_1,
                     LE_OFS_PyTypeObject__tp_dealloc);
        }
        else
            MOV_R_I(REG_TRANSIENT_1, (long)fn);
        END_SHORT_JUMP(2);
        END_CALL_R(REG_TRANSIENT_1);
    }
    else
#endif
        if (fn == NULL) {
        BEGIN_CALL_STORING(1, python);
        CALL_SET_ARG_FROM_REG(rg, 0);
        MOV_R_O8(REG_TRANSIENT_1, rg, LE_OFS_PyObject__ob_type);
        MOV_R_O8(REG_TRANSIENT_1, REG_TRANSIENT_1,
                 LE_OFS_PyTypeObject__tp_dealloc);
        END_CALL_R(REG_TRANSIENT_1);
    }
    else {
        BEGIN_CALL_STORING(1, python);
        CALL_SET_ARG_FROM_REG(rg, 0);
        END_CALL_I(fn);
    }
    code = free_end(po, code, &fs);
    if (xmm_area > 0)
        code = xmm_restore_live(po, code, xmm_area);
    po->xmm_call = xmm_call;
    if (float_pushed != NULL)
        psyco_near_land(code, float_pushed);
    if (int_pushed != NULL)
        psyco_near_land(code, int_pushed);
    END_JUMP_OF(0);
#if LE_HAS_IMMORTAL_OBJECTS
    END_JUMP_OF(1);
#endif
    return code;
}

#define BLOCK_SLOT_AT(k) \
    ((long)offsetof(le_compact_t, slots) + (long)sizeof(uintptr_t) * (k))

/* Block RG, a generator's of layout 'l' as last checked, at count zero,
   freed as le_block_dealloc frees it where it has ended, with nothing but
   its function to let go, a reference that isn't the last: the function
   let go, the block pushed on its class's free list (blockmem.h), its
   count left 0. A generator's block has no id. Anything else goes to 'slow',
   which calls le_block_dealloc. An ended block holds nothing after its
   function (the start took its parameters, or ending unstarted let go of them
   all, its function too). Uses the registers C calls may change: no tracked
   value is in one. */
static code_t *
gen_block_free(code_t *code, PsycoObject *po, reg_t rg, le_layout_t *l,
               code_t *slow)
{
    le_block_class_t *cls = l->cls;
    reg_t func = REG_TRANSIENT_1, at = REG_TRANSIENT_2;
    reg_t next = REG_X64_RCX;
    MOV_R_I(at, (long)LE_GEN_FINISHED_STUB(le_gen_layout_kind(l)));
    CMP_R_O8(at, rg, BLOCK_SLOT_AT(0));
    FAR_COND_JUMP_TO(slow, CC_NE);
    /* not made real, of this layout: the head's low half */
    CMP_I32_DA((int)(uintptr_t)l, rg);
    FAR_COND_JUMP_TO(slow, CC_NE);
    MOV_R_O(func, rg, BLOCK_SLOT_AT(2));
    TEST_R_R(func, func);
    FAR_COND_JUMP_TO(slow, CC_E);
    /* its last reference, or its count's low half, where Py_DECREF reads
       only that */
#if LE_HAS_REFCOUNT_32
    CMP_I8_DO(1, func, 0);
#else
    CMP_I8_A(1, func);
#endif
    FAR_COND_JUMP_TO(slow, CC_E);

    /* freed: nothing goes to C from here */
#if LE_HAS_IMMORTAL_OBJECTS
    DEC_OB_REFCNT_NZ_internal(func);
#else
    SUB_A_I8(func, 1);
#endif
    MOV_O_I32(rg, BLOCK_SLOT_AT(2), 0);
    _Static_assert(offsetof(le_block_class_t, free) == 0,
                   "the class's free list is its first word");
    MOV_R_I(at, (long)&cls->free);
    MOV_R_A(next, at);
    MOV_A_R(rg, next);
    MOV_A_R(at, rg);
    return code;
}

DEFINEFN
code_t *
block_decref_calling(code_t *code, PsycoObject *po, reg_t rg, bool raw,
                     le_layout_t *gen)
{
    char xmm_call = po->xmm_call;
    int xmm_area = 0;
    free_site_t fs;
    code_t *slow = NULL, *to_inline = NULL, *slow_done = NULL;
    extra_assert(offsetof(le_compact_t, meta) == BLOCK_META_OFFSET);
    /* checked builds call C, which checks the block it frees */
    if (ALL_CHECKS)
        gen = NULL;
    NEED_CC_REG(rg);
    SUB_O8_I8(rg, BLOCK_META_OFFSET, 1);
    BEGIN_COND_JUMP_OF(0, CC_NE, true);
    if (gen != NULL) {
        /* the C path first, which the inline one's tests go back to */
        code = near_jump(code, CC_ALWAYS_TRUE, &to_inline);
        slow = code;
    }
    if (xmm_live_count(po) > 0) {
        code = xmm_save_live(po, code, &xmm_area);
        po->xmm_call = XMM_CALL_KEPT;
    }
    code = free_begin(po, code, rg, !raw, xmm_area, &fs);
    BEGIN_CALL_STORING(1, !raw);
    CALL_SET_ARG_FROM_REG(rg, 0);
    END_CALL_I(le_block_dealloc);
    code = free_end(po, code, &fs);
    if (xmm_area > 0)
        code = xmm_restore_live(po, code, xmm_area);
    po->xmm_call = xmm_call;
    if (gen != NULL) {
        code = near_jump(code, CC_ALWAYS_TRUE, &slow_done);
        psyco_near_land(code, to_inline);
        code = gen_block_free(code, po, rg, gen, slow);
        psyco_near_land(code, slow_done);
    }
    END_JUMP_OF(0);
    return code;
}

DEFINEFN
code_t *
word_xdecref_calling(code_t *code, PsycoObject *po, reg_t rg)
{
    char xmm_call = po->xmm_call;
    int xmm_area = 0;
    free_site_t fs;
    code_t *done;
    NEED_CC_REG(rg);
    TEST_R_R(rg, rg);
    BEGIN_COND_JUMP_OF(0, CC_E, true);
    TEST_R_I(rg, LE_COMPACT_TAG);
    BEGIN_COND_JUMP_OF(1, CC_NE, true);
    code = decref_dealloc_calling(code, po, rg, NULL);
    code = near_jump(code, CC_ALWAYS_TRUE, &done);
    END_JUMP_OF(1);
    SUB_O8_I8(rg, BLOCK_META_OFFSET - LE_COMPACT_TAG, 1);
    BEGIN_COND_JUMP_OF(2, CC_NE, true);
    if (xmm_live_count(po) > 0) {
        code = xmm_save_live(po, code, &xmm_area);
        po->xmm_call = XMM_CALL_KEPT;
    }
    code = free_begin(po, code, rg, true, xmm_area, &fs);
    BEGIN_CALL_STORING(1, true);
    CALL_SET_ARG_FROM_REG(rg, 0);
    END_CALL_I(le_compact_word_freed);
    code = free_end(po, code, &fs);
    if (xmm_area > 0)
        code = xmm_restore_live(po, code, xmm_area);
    po->xmm_call = xmm_call;
    END_JUMP_OF(2);
    psyco_near_land(code, done);
    END_JUMP_OF(0);
    return code;
}

DEFINEFN
void
decref_create_new_ref(PsycoObject *po, vinfo_t *w)
{
    /* we must Py_INCREF() the object */
    BEGIN_CODE
    if (is_compiletime(w->source))
        INC_KNOWN_OB_REFCNT((PyObject *)CompileTime_Get(w->source)->value);
    else {
        /* 'w' is in a register because of write_array_item() */
        extra_assert(!RUNTIME_REG_IS_NONE(w));
        INC_OB_REFCNT(RUNTIME_REG(w));
    }
    END_CODE
}

DEFINEFN
bool
decref_create_new_lastref(PsycoObject *po, vinfo_t *w)
{
    bool could_eat = eat_reference(w);
    if (!could_eat) {
        /* in this case we must Py_INCREF() the object */
        BEGIN_CODE
        if (is_compiletime(w->source))
            INC_KNOWN_OB_REFCNT((PyObject *)CompileTime_Get(w->source)->value);
        else {
            /* 'w' is in a register because of write_array_item() */
            extra_assert(!RUNTIME_REG_IS_NONE(w));
            INC_OB_REFCNT(RUNTIME_REG(w));
        }
        END_CODE
    }
    return could_eat;
}

/* whether an inline load or store is into a managed dict's values */
#define IN_VALUES(s) (LE_MANAGED_VALUES && (s)->keys != NULL)

/* Inline attribute store (ipyencoding.h).
   Registers: RDI the object, RSI the value, RDX the cache, RCX
   the dict, R8 its values, R9 its keys then the index, RAX scratch then
   the old value, R10 and R11 scratch. A watched dict is a miss
   (le_dict_watched). A managed dict's values (s->keys) have no
   dict and no version tag: R8 is read from the object (less one, so the
   values are at R8 + 1, where LE_HAS_TAGGED_DICT_OR_VALUES), or is the
   object itself where the values are in it (LE_HAS_INLINE_VALUES), R9 is the
   class keys, and RCX is scratch. Laid out as

       checks ............ jcc MISS (each failure)
       old = values[ix]; test; jz FILL
     STORE:  values[ix] = value; incref value; new version tag, where
             dicts have one
             dec old (not an immortal); jnz DONE; call dealloc_glue;
             jmp DONE
     FILL:   ix == ma_used, else MISS; ma_used++; old = value; jmp STORE
       or into a managed dict's values: append ix to their insertion order
             (_PyDictValues_AddToInsertionOrder); old = value; jmp STORE
     MISS:   call miss_glue; test eax, eax
             (the caller's error check: jne <respawn>)
     DONE:

   FILL makes the old value the new one, increfed once more, so STORE's
   decref can't reach zero. FILL is only where filling an empty slot is
   likely (s->fill: stores to self in __init__); elsewhere an empty slot is
   a miss, which the helper stores as CPython does. A name the keys don't
   hold yet is always a miss, so the keys and their version are only ever
   changed by CPython. The checks
   come before any write, and nothing before the old value's decref runs Python
   code. The jumps to MISS are short where they reach: the body is emitted
   twice, first with every one near, which gives an upper bound on each
   distance. */
_Static_assert(Py_TPFLAGS_HAVE_GC == 1UL << 14,
               "the value's GC flag is tested in tp_flags' second byte");
_Static_assert(offsetof(store_cache_t, shape) == 0,
               "the shape check compares [cache] directly");
#define STORE_MAX_MISS_JUMPS 8
#if LE_HAS_IMMORTAL_OBJECTS
#define INC_STORED(rg) INC_OB_REFCNT_internal(rg)
#else
#define INC_STORED(rg) INC_A(rg)
#endif

/* Code emitted twice from 'start' (the attribute store and load, whose
   short jumps the first pass measures) decides each encoding from 'start'
   with a margin (LE_RIP_NEAR), and finds its constants' slots before the
   first pass, so that both passes emit the same lengths. */
#define SITE_CONSTS_MAX 6
typedef struct {
    long value[SITE_CONSTS_MAX];
    code_t *slot[SITE_CONSTS_MAX];
    int n;
} site_consts_t;

static void
site_const(site_consts_t *k, code_t *start, long value)
{
    extra_assert(k->n < SITE_CONSTS_MAX);
    k->value[k->n] = value;
    k->slot[k->n++] = FITS_IN_32BITS(value) || LE_RIP_NEAR(start, value)
                          ? NULL
                          : psyco_const_slot(start, value);
}

static void
site_consts_operand(site_consts_t *k, code_t *start, Source src)
{
    if (is_compiletime(src))
        site_const(k, start, KSOURCE_SOURCE(src)->value);
}

static code_t *
site_slot(const site_consts_t *k, long value)
{
    int i;
    for (i = 0; i < k->n; i++)
        if (k->value[i] == value)
            return k->slot[i];
    return NULL;
}
/* the constant 'addr' in a register: 5 bytes below 4 GB, else 7
   (RIP-relative, or from its slot in 'consts') or 10 */
#define LOAD_ADDRESS(rg, addr)                                            \
    do {                                                                  \
        long _la = (long)(addr);                                          \
        code_t *_ls = site_slot(consts, _la);                             \
        if ((unsigned long)_la > 0xFFFFFFFFUL && LE_RIP_NEAR(start, _la)) \
            LEA_R_RIP(rg, _la - ((long)code + 7));                        \
        else if ((unsigned long)_la > 0xFFFFFFFFUL && _ls != NULL)        \
            MOV_R_RIP(rg, (long)_ls - ((long)code + 7));                  \
        else                                                              \
            MOV_R_IABS(rg, _la);                                          \
    } while (0)
/* a call to the glue 'fn' from code that starts at 'start', with the
   frame base above its return address and in the thread's current_frame;
   with XMM values live, to its copy that keeps them. Each glue can run
   Python: the values held only in GP registers are pushed for the call's
   record, as a free's are (site_begin); the XMM ones the glue keeps in
   its own frame have no place in it. */
#define CALL_GLUE(fn, start)                                                \
    do {                                                                    \
        code_t *_glue = (fn);                                               \
        char _xmm_call = po->xmm_call;                                      \
        free_site_t _site;                                                  \
        code = site_begin(po, code, REG_NONE, true, 0, &_site,              \
                          psyco_note_glue_call);                            \
        if (psyco_xmm_live(po)) {                                           \
            _glue = psyco_glue_keeping_xmm(_glue);                          \
            po->xmm_call = XMM_CALL_KEPT;                                   \
        }                                                                   \
        bool _switch = LE_BODY_CODE(po);                                    \
        if (_switch)                                                        \
            code = psyco_body_call_enter(po, code, 0, FRAME_BASE_OFFSET()); \
        else {                                                              \
            LOAD_FRAME_BASE(REG_TRANSIENT_1);                               \
            PUSH_R(REG_TRANSIENT_1);                                        \
            STORE_CURRENT_FRAME();                                          \
        }                                                                   \
        if (LE_RIP_NEAR(start, _glue)) {                                    \
            le_trace_call((code_t *)code, _glue);                           \
            WRITE_1(0xE8);                                                  \
            WRITE_32BIT((long)_glue - ((long)code + 4));                    \
            le_reloc_note(code - 4, LE_RELOC_JUMP, 4);                      \
            CALL_RECORD_HERE();                                             \
        }                                                                   \
        else {                                                              \
            MOV_R_IABS(REG_TRANSIENT_1, (long)_glue);                       \
            CALL_R_HERE(REG_TRANSIENT_1);                                   \
        }                                                                   \
        if (_switch)                                                        \
            code = psyco_body_call_leave(code, 0);                          \
        else                                                                \
            LEA_R_O(REG_X64_RSP, REG_X64_RSP, sizeof(long));                \
        code = free_end(po, code, &_site);                                  \
        po->xmm_call = _xmm_call;                                           \
    } while (0)
static void
load_operand(PsycoObject *po, code_t **pcode, Source src, reg_t rg,
             code_t *start, const site_consts_t *consts)
{
    code_t *code = *pcode;
    if (is_compiletime(src)) {
        LOAD_ADDRESS(rg, KSOURCE_SOURCE(src)->value);
    }
    else {
        LOAD_REG_FROM(src, rg);
    }
    *pcode = code;
}

/* the dict in RCX gets a new version tag (store_cache_t.version, through
   the cache in RDX), where dicts have one */
#if !LE_HAS_DICT_VERSION_TAG
#define DICT_NEW_VERSION() ((void)0)
#elif LE_HAS_DICT_WATCHER_BITS
#define DICT_NEW_VERSION()                                        \
    do {                                                          \
        MOV_R_O(REG_TRANSIENT_1, REG_X64_RDX,                     \
                offsetof(store_cache_t, version));                \
        MOV_R_A(REG_TRANSIENT_2, REG_TRANSIENT_1);                \
        ADD_R_I32(REG_TRANSIENT_2, LE_DICT_VERSION_STEP);         \
        MOV_A_R(REG_TRANSIENT_1, REG_TRANSIENT_2);                \
        MOV_O_R(REG_X64_RCX, LE_OFS_PyDictObject__ma_version_tag, \
                REG_TRANSIENT_2);                                 \
    } while (0)
#else
#define DICT_NEW_VERSION()                                        \
    do {                                                          \
        MOV_R_O(REG_TRANSIENT_1, REG_X64_RDX,                     \
                offsetof(store_cache_t, version));                \
        INC_A(REG_TRANSIENT_1);                                   \
        MOV_R_A(REG_TRANSIENT_1, REG_TRANSIENT_1);                \
        MOV_O_R(REG_X64_RCX, LE_OFS_PyDictObject__ma_version_tag, \
                REG_TRANSIENT_1);                                 \
    } while (0)
#endif
#if LE_HAS_DICT_KEYS_KIND
/* the mask of keys of 2**n slots, for n up to 7 */
static signed char le_probe_masks[8] = {0, 1, 3, 7, 15, 31, 63, 127};
#define STORE_MAX_STUB_JUMPS 10
#endif

static code_t *
inline_store_body(PsycoObject *po, code_t *code, inline_store_t *s,
                  const site_consts_t *consts, const bool *near, code_t **jat,
                  int *pnj, code_t **pmiss)
{
    code_t *start = code;
    int nj = 0;
    code_t *fill_jz = NULL, *gc_ok = NULL, *store, *decref;
    long values_at = 0; /* the values' array, from R8 */
#if LE_HAS_DICT_KEYS_KIND
    code_t *jprobe[2], *jstub[STORE_MAX_STUB_JUMPS];
    int nprobe = 0, nstub = 0, i;
#endif
#define JCC_MISS(cc)                    \
    do {                                \
        jat[nj] = code;                 \
        if (near[nj]) {                 \
            WRITE_2(0x0F, 0x80 | (cc)); \
            code += 4;                  \
        }                               \
        else {                          \
            WRITE_2(0x70 | (cc), 0);    \
        }                               \
        nj++;                           \
    } while (0)
#define JCC_PROBE(cc)               \
    do {                            \
        jprobe[nprobe++] = code;    \
        WRITE_2(0x0F, 0x80 | (cc)); \
        code += 4;                  \
    } while (0)
#define JCC_STUB(cc)                                \
    do {                                            \
        extra_assert(nstub < STORE_MAX_STUB_JUMPS); \
        jstub[nstub++] = code;                      \
        WRITE_2(0x0F, 0x80 | (cc));                 \
        code += 4;                                  \
    } while (0)
    load_operand(po, &code, s->obj->source, REG_X64_RDI, start, consts);
    load_operand(po, &code, s->value->source, REG_X64_RSI, start, consts);
    LOAD_ADDRESS(REG_X64_RDX, s->cache);
    if (IN_VALUES(s)) {
#if LE_HAS_INLINE_VALUES
        TEST_I8_BO(REG_X64_RDI, s->dictoffset + LE_VALUES_VALID, 1);
        JCC_PROBE(CC_E); /* no longer its attributes */
        MOV_R_O(REG_X64_RAX, REG_X64_RDI, LE_MANAGED_DICT_OFFSET);
        TEST_R_R(REG_X64_RAX, REG_X64_RAX);
        JCC_MISS(CC_NE); /* a dict was made, which may be watched */
        LEA_R_O(REG_X64_R8, REG_X64_RDI, s->dictoffset);
        values_at = LE_VALUES_ARRAY;
#elif LE_HAS_TAGGED_DICT_OR_VALUES
        TEST_I8_BO(REG_X64_RDI, s->dictoffset, 1);
        JCC_PROBE(CC_E); /* the dict, or none */
        MOV_R_O(REG_X64_R8, REG_X64_RDI, s->dictoffset);
        values_at = 1;
#else
        MOV_R_O(REG_X64_R8, REG_X64_RDI, s->dictoffset);
        TEST_R_R(REG_X64_R8, REG_X64_R8);
#if LE_HAS_DICT_KEYS_KIND
        JCC_PROBE(CC_E); /* the dict was made */
#else
        JCC_MISS(CC_E); /* the dict was made */
#endif
#endif
        LOAD_ADDRESS(REG_X64_R9, s->keys);
    }
    else {
        MOV_R_O(REG_X64_RCX, REG_X64_RDI, s->dictoffset);
        TEST_R_R(REG_X64_RCX, REG_X64_RCX);
        JCC_MISS(CC_E); /* no dict yet */
        MOV_R_O(REG_X64_R8, REG_X64_RCX, LE_OFS_PyDictObject__ma_values);
        TEST_R_R(REG_X64_R8, REG_X64_R8);
#if LE_HAS_DICT_KEYS_KIND
        JCC_PROBE(CC_E); /* combined */
#else
        JCC_MISS(CC_E); /* combined */
#endif
#if LE_HAS_DICT_WATCHER_BITS
        TEST_I8_BO(REG_X64_RCX, LE_OFS_PyDictObject__ma_version_tag,
                   (signed char)LE_DICT_WATCHER_MASK);
        JCC_MISS(CC_NE); /* watched (le_dict_watched) */
#endif
        MOV_R_O(REG_X64_R9, REG_X64_RCX, LE_OFS_PyDictObject__ma_keys);
        KEYS_SHAPE_LOAD(REG_X64_RAX, REG_X64_R9);
        CMP_R_A(REG_X64_RAX, REG_X64_RDX);
        JCC_MISS(CC_NE); /* keys of another shape */
    }
    MOV_R_O(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, kword));
    MOV_R_X8(REG_X64_RAX, REG_X64_R9, 0, REG_X64_RAX, 8);
    CMP_R_O8(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, name));
    JCC_MISS(CC_NE); /* the name isn't at the cached entry */
    MOV_R_O(REG_X64_R9, REG_X64_RDX, offsetof(store_cache_t, ix));
    if (s->gc != STORE_GC_NONE) {          /* MAINTAIN_TRACKING */
        LE_GC_UNTRACKED_TEST(REG_X64_RCX); /* mechanisms/store_gc.h */
        if (s->gc == STORE_GC_DICT) {
            JCC_MISS(CC_E);
        }
        else {
            gc_ok = code;
            WRITE_2(0x70 | CC_NE, 0); /* the dict is tracked */
            MOV_R_O(REG_TRANSIENT_1, REG_X64_RSI, LE_OFS_PyObject__ob_type);
            TEST_I8_BO(REG_TRANSIENT_1, LE_OFS_PyTypeObject__tp_flags + 1,
                       Py_TPFLAGS_HAVE_GC >> 8);
            JCC_MISS(CC_NE);
            gc_ok[1] = (code_t)(code - (gc_ok + 2));
        }
    }
    MOV_R_X8(REG_X64_RAX, REG_X64_R8, values_at, REG_X64_R9, 8);
    TEST_R_R(REG_X64_RAX, REG_X64_RAX);
    if (s->fill) {
        /* near: the fill path's release may switch stacks for its call
           (CALL_GLUE), which leaves no bound under a short jump's reach */
        fill_jz = code;
        WRITE_2(0x0F, 0x80 | CC_E);
        code += 4;
    }
    else {
        JCC_MISS(CC_E); /* an empty slot */
    }
    store = code;
    MOV_X8_R(REG_X64_R8, values_at, REG_X64_R9, 8, REG_X64_RSI);
    INC_STORED(REG_X64_RSI);
    if (!IN_VALUES(s)) /* a dict's new version tag */
        DICT_NEW_VERSION();
    decref = code;
#if LE_HAS_IMMORTAL_OBJECTS
    CMP_I8_DA(0, REG_X64_RAX); /* an immortal is left alone */
    s->done[2] = code;
    WRITE_2(0x0F, 0x80 | CC_S);
    code += 4;
#endif
    DEC_A(REG_X64_RAX); /* last: may run any code */
    s->done[0] = code;
    WRITE_2(0x0F, 0x80 | CC_NE);
    code += 4;
    CALL_GLUE(psyco_dealloc_rax_glue, start);
    s->done[1] = code;
    WRITE_1(0xE9);
    code += 4;
    if (!s->fill)
        goto probe;
    *(dword_t *)(fill_jz + 2) = REL32(fill_jz + 6, code);
    le_trace_jump_cond(fill_jz, fill_jz + 6, code);
    if (IN_VALUES(s)) {
#if LE_HAS_INLINE_VALUES
        /* the order's entries follow the values' 'capacity' words, and
           'size' is its length; every index the keys hold is below the
           capacity */
        MOVZX_DR_BO(REG_X64_RCX, REG_X64_R8,
                    values_at - LE_VALUES_ARRAY + LE_VALUES_CAPACITY);
        LEA_R_X8(REG_X64_RCX, REG_X64_R8, values_at, REG_X64_RCX, 8);
        MOVZX_DR_BO(REG_X64_RAX, REG_X64_R8,
                    values_at - LE_VALUES_ARRAY + LE_VALUES_SIZE);
        MOV_BX8_R(REG_X64_RCX, 0, REG_X64_RAX, 1, REG_X64_R9);
        ADD_R_I8(REG_X64_RAX, 1);
        MOV_BO_R(REG_X64_R8, values_at - LE_VALUES_ARRAY + LE_VALUES_SIZE,
                 REG_X64_RAX);
#else
        /* the order's length is the byte below the values, its entries the
           bytes below that, the first nearest; the values have room for
           every entry of the keys */
        MOVZX_DR_BO(REG_X64_RCX, REG_X64_R8, values_at - 2);
        ADD_R_I8(REG_X64_RCX, 1);
        MOV_BO_R(REG_X64_R8, values_at - 2, REG_X64_RCX);
        UNARY_INSTR_ON_REG(3, REG_X64_RCX); /* neg */
        MOV_BX8_R(REG_X64_R8, values_at - 2, REG_X64_RCX, 1, REG_X64_R9);
#endif
    }
    else {
        CMP_R_O8(REG_X64_R9, REG_X64_RCX, LE_OFS_PyDictObject__ma_used);
        JCC_MISS(CC_NE); /* out of order: CPython converts the dict */
        INC_O8(REG_X64_RCX, LE_OFS_PyDictObject__ma_used);
    }
    MOV_R_R(REG_X64_RAX, REG_X64_RSI);
    INC_STORED(REG_X64_RSI);
    if (store - (code + 2) >= -128) {
        WRITE_2(0xEB, (code_t)(store - (code + 2)));
        le_trace_jump(code - 2, store);
    }
    else /* the release's call is a body's (iencoding.h:CALL_BODY) */
        JUMP_TO(store);
probe:
    (void)decref;
#if LE_HAS_DICT_KEYS_KIND
    if (nprobe > 0) {
        /* the probe of a combined dict, in RCX (lookdict_unicode's), which
           replaces the value of a name it finds; the miss arguments are
           loaded again for every failure */
        code_t *body, *jnext, *jfound;
        long ind = offsetof(le_dictkeys_t, dk_indices);
        Py_hash_t hash = PyObject_Hash(s->cache->name);
        for (i = 0; i < nprobe; i++) {
            *(dword_t *)(jprobe[i] + 2) = REL32(jprobe[i] + 6, code);
            le_trace_jump_cond(jprobe[i], jprobe[i] + 6, code);
        }
        if (IN_VALUES(s)) {
            MOV_R_O(REG_X64_RCX, REG_X64_RDI, LE_MANAGED_DICT_OFFSET);
            TEST_R_R(REG_X64_RCX, REG_X64_RCX);
            JCC_STUB(CC_E);
            MOV_R_O(REG_X64_R8, REG_X64_RCX, LE_OFS_PyDictObject__ma_values);
            TEST_R_R(REG_X64_R8, REG_X64_R8);
            JCC_STUB(CC_NE); /* split */
        }
#if LE_HAS_DICT_WATCHER_BITS
        TEST_I8_BO(REG_X64_RCX, LE_OFS_PyDictObject__ma_version_tag,
                   (signed char)LE_DICT_WATCHER_MASK);
        JCC_STUB(CC_NE); /* watched (le_dict_watched) */
#endif
        MOV_R_O(REG_X64_R9, REG_X64_RCX, LE_OFS_PyDictObject__ma_keys);
        MOVZX_DR_BO(REG_X64_RAX, REG_X64_R9, offsetof(le_dictkeys_t, dk_kind));
        CMP_I8_R(DICT_KEYS_UNICODE, REG_X64_RAX);
        JCC_STUB(CC_NE); /* keys that hold hashes */
        MOVZX_DR_BO(REG_X64_R8, REG_X64_R9,
                    offsetof(le_dictkeys_t, dk_log2_size));
        CMP_I8_R(7, REG_X64_R8);
        JCC_STUB(CC_uG); /* wider indices */
        LOAD_ADDRESS(REG_X64_RDX, le_probe_masks);
        MOVSX_R_BX8(REG_X64_R8, REG_X64_RDX, 0, REG_X64_R8, 1);
        MOV_R_IABS(REG_TRANSIENT_1, hash);
        MOV_R_R(REG_X64_RSI, REG_TRANSIENT_1);
        LOAD_ADDRESS(REG_TRANSIENT_2, s->cache->name);
        MOV_R_IABS(REG_X64_RDI, hash & 127);
        AND_R_R(REG_X64_RDI, REG_X64_R8);
        MOVSX_R_BX8(REG_X64_RAX, REG_X64_R9, ind, REG_X64_RDI, 1);
        body = code;
        CMP_I8_R(-1, REG_X64_RAX);
        JCC_STUB(CC_E); /* absent: a new entry */
        TEST_R_R(REG_X64_RAX, REG_X64_RAX);
        jnext = code;
        WRITE_2(0x70 | CC_S, 0); /* a dummy */
        /* the entry's key is at keys + ind + size + 16 * ix */
        SHIFT_LEFT_BY(REG_X64_RAX, 4);
        ADD_R_R(REG_X64_RAX, REG_X64_R8);
        MOV_R_X8(REG_X64_RDX, REG_X64_R9, ind + 1, REG_X64_RAX, 1);
        CMP_R_R(REG_TRANSIENT_2, REG_X64_RDX);
        jfound = code;
        WRITE_2(0x70 | CC_E, 0);
        CMP_R_O8(REG_TRANSIENT_1, REG_X64_RDX, LE_OFS_PyASCIIObject__hash);
        JCC_STUB(CC_E); /* the same hash */
        jnext[1] = (code_t)(code - (jnext + 2));
        le_trace_jump_cond(jnext, jnext + 2, code);
        SHIFT_RIGHT_BY(REG_X64_RSI, 5);
        LEA_R_X8(REG_X64_RDI, REG_X64_RDI, 0, REG_X64_RDI, 4);
        LEA_R_X8(REG_X64_RDI, REG_X64_RDI, 1, REG_X64_RSI, 1);
        AND_R_R(REG_X64_RDI, REG_X64_R8);
        MOVSX_R_BX8(REG_X64_RAX, REG_X64_R9, ind, REG_X64_RDI, 1);
        extra_assert(body - (code + 2) >= -128);
        WRITE_2(0xEB, (code_t)(body - (code + 2)));
        le_trace_jump(code - 2, body);
        jfound[1] = (code_t)(code - (jfound + 2));
        le_trace_jump_cond(jfound, jfound + 2, code);
        /* R9: the entry's value */
        LEA_R_X8(REG_X64_R9, REG_X64_R9, ind + 9, REG_X64_RAX, 1);
        load_operand(po, &code, s->value->source, REG_X64_RSI, start, consts);
        if (s->dict_gc != STORE_GC_NONE) {     /* MAINTAIN_TRACKING */
            LE_GC_UNTRACKED_TEST(REG_X64_RCX); /* mechanisms/store_gc.h */
            if (s->dict_gc == STORE_GC_DICT) {
                JCC_STUB(CC_E);
            }
            else {
                code_t *tracked = code;
                WRITE_2(0x70 | CC_NE, 0);
                MOV_R_O(REG_TRANSIENT_1, REG_X64_RSI,
                        LE_OFS_PyObject__ob_type);
                TEST_I8_BO(REG_TRANSIENT_1, LE_OFS_PyTypeObject__tp_flags + 1,
                           Py_TPFLAGS_HAVE_GC >> 8);
                JCC_STUB(CC_NE);
                tracked[1] = (code_t)(code - (tracked + 2));
                le_trace_jump_cond(tracked, tracked + 2, code);
            }
        }
        MOV_R_A(REG_X64_RAX, REG_X64_R9);
        MOV_A_R(REG_X64_R9, REG_X64_RSI);
        INC_STORED(REG_X64_RSI);
        LOAD_ADDRESS(REG_X64_RDX, s->cache);
        DICT_NEW_VERSION();
        WRITE_1(0xE9);
        UPDATABLE_WRITE_32BIT(REL32(code + 4, decref));
        le_trace_jump(code - 5, decref);
        for (i = 0; i < nstub; i++) {
            *(dword_t *)(jstub[i] + 2) = REL32(jstub[i] + 6, code);
            le_trace_jump_cond(jstub[i], jstub[i] + 6, code);
        }
        load_operand(po, &code, s->obj->source, REG_X64_RDI, start, consts);
        load_operand(po, &code, s->value->source, REG_X64_RSI, start, consts);
        LOAD_ADDRESS(REG_X64_RDX, s->cache);
    }
#endif
    *pmiss = code;
    CALL_GLUE(s->miss_glue, start);
    TEST_DR_DR(REG_X64_RAX, REG_X64_RAX);
    extra_assert(nj <= STORE_MAX_MISS_JUMPS);
    *pnj = nj;
    return code;
#undef JCC_MISS
#undef JCC_PROBE
#undef JCC_STUB
}

DEFINEFN
void
psyco_inline_store_begin(PsycoObject *po, inline_store_t *s)
{
    bool near[STORE_MAX_MISS_JUMPS];
    site_consts_t consts;
    code_t *jat[STORE_MAX_MISS_JUMPS], *miss, *start;
    long mark;
    int i, nj;
    extra_assert(!is_virtualtime(s->obj->source) &&
                 !is_virtualtime(s->value->source));
    if (!is_respawning(po) && po->codelimit - po->code < 1024)
        PsycoObject_EmergencyCodeRoom(po); /* room for both passes */
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    start = code;
    consts.n = 0;
    site_consts_operand(&consts, start, s->obj->source);
    site_consts_operand(&consts, start, s->value->source);
    site_const(&consts, start, (long)s->cache);
    if (IN_VALUES(s))
        site_const(&consts, start, (long)s->keys);
#if LE_HAS_DICT_KEYS_KIND
    site_const(&consts, start, (long)s->cache->name);
#endif
    for (i = 0; i < STORE_MAX_MISS_JUMPS; i++) near[i] = true;
    mark = le_reloc_mark();
    code = inline_store_body(po, start, s, &consts, near, jat, &nj, &miss);
    le_reloc_forget(mark, start, code);
    for (i = 0; i < nj; i++) /* each later jump made short shortens it */
        near[i] = miss - jat[i] - 6 > 127;
    code = inline_store_body(po, start, s, &consts, near, jat, &nj, &miss);
    for (i = 0; i < nj; i++) {
        if (near[i]) {
            *(dword_t *)(jat[i] + 2) = REL32(jat[i] + 6, miss);
            le_trace_jump_cond(jat[i], jat[i] + 6, miss);
        }
        else {
            extra_assert(miss - (jat[i] + 2) < 128);
            jat[i][1] = (code_t)(miss - (jat[i] + 2));
            le_trace_jump_cond(jat[i], jat[i] + 2, miss);
        }
    }
    END_CODE
}

DEFINEFN
void
psyco_inline_store_end(PsycoObject *po, inline_store_t *s)
{
    int i;
    /* while respawning, the error check moved po->code back to the start
       of the trash buffer: nothing to point */
    if (is_respawning(po))
        return;
    for (i = 0; i < STORE_DONE_JUMPS; i++) {
        code_t *at = s->done[i], *end = at + (at[0] == 0xE9 ? 5 : 6);
        *(dword_t *)(end - 4) = REL32(end, po->code);
        le_trace_jump(at, po->code);
    }
}

/* The load (inline_load_t). RG, the result's register, is chosen first;
   OBJ is the object's register (RDI if it has none):

     rcx = [OBJ + dictoffset]; test rcx, rcx; jz NONE
   expected present:
     r8 = values (jz MISS: combined), r9 = keys, rdx = cache
     cmp shape, [rdx]; jne MISS
     cmp [r9 + kword*8], name; jne MISS
     RG = [r8 + ix*8]; jmp DONE
   expected absent, keys with 1-byte indices (dk_size < 128):
     r8 = mask, rdi = i = hash & mask
     rax = indices[i] (sign-extended); cmp rax, -1; jne TAKEN
     NONE: xor RG, RG; jmp DONE
     TAKEN: rdx = hash, rsi = perturb
     LOOP: >= 0: the entry's me_hash == hash: MISS (it may be the name)
       (-2, a dummy, goes on)
       perturb >>= 5; i = (i*5 + perturb + 1) & mask
       rax = indices[i]; cmp rax, -1; jne LOOP; jmp NONE
   with 'keys' (a managed dict's values, at the values pointer):
     rcx = OBJ; r8 = [OBJ + dictoffset]; test r8, r8; jz DICT
     (or, with the values in the object, test [OBJ + dictoffset + valid];
     jz DICT; r8 = OBJ, and the array is further on)
     r9 = keys
     KEYS: rdx = cache
     cmp [r9 + kword*8], name; je PRESENT
     cmp [r9 + dk_nentries], [rdx + nentries]; jne MISS
     xor RG, RG; jmp DONE
     PRESENT: RG = [r8 + ix*8]; jmp DONE
     DICT: rsi = the dict made: none, MISS; combined, the probe below;
     split: r8 = its values, r9 = keys, cmp r9, [rsi + ma_keys]; jne MISS;
     jmp KEYS
   MISS: rdi = rcx, rsi = cache; call miss_glue; RG = rax
   DONE:

   An entry whose hash differs can't hold the name, so the probe never
   compares keys and runs no code; it is lookdict_split's (and, with
   dummies skipped, lookdict's and lookdict_unicode's), so a dict of any
   kind gives the answer its own lookup would. hash & 127 is the first
   index's, as the mask is less than 127. Forward jumps that may be far are
   near, the others short. */
_Static_assert(offsetof(le_dictentry_t, me_hash) == 0 &&
                   sizeof(le_dictentry_t) == 24,
               "an entry is found at 24 * index and its hash first");
#define LOAD_MAX_JUMPS 12
#define LOAD_MAX_FORWARD 24
/* the forward jumps of the load, in the order emitted: where each is and
   goes, and whether it is short; all are near in the first pass */
typedef struct {
    code_t *at[LOAD_MAX_FORWARD], *to[LOAD_MAX_FORWARD];
    bool is_short[LOAD_MAX_FORWARD];
    int n;
} load_jumps_t;

static code_t *
inline_load_body(PsycoObject *po, code_t *code, inline_load_t *s, reg_t rg,
                 const site_consts_t *consts, load_jumps_t *fj)
{
    code_t *start = code, *at;
    int jmiss[LOAD_MAX_JUMPS], jnone[2], jdone[5];
    int nmiss = 0, nnone = 0, ndone = 0, i;
#if LE_HAS_DICT_KEYS_KIND
    int jdict[2];
    int ndict = 0;
#endif
    reg_t ro;
#define FORWARD(list, cnt)                      \
    do {                                        \
        extra_assert(fj->n < LOAD_MAX_FORWARD); \
        fj->at[fj->n] = code;                   \
        list[cnt++] = fj->n++;                  \
    } while (0)
#define NEAR_JCC(cc, list, cnt)            \
    do {                                   \
        bool _short = fj->is_short[fj->n]; \
        FORWARD(list, cnt);                \
        if (_short) {                      \
            WRITE_2(0x70 | (cc), 0);       \
        }                                  \
        else {                             \
            WRITE_2(0x0F, 0x80 | (cc));    \
            code += 4;                     \
        }                                  \
    } while (0)
#define NEAR_JMP(list, cnt)                \
    do {                                   \
        bool _short = fj->is_short[fj->n]; \
        FORWARD(list, cnt);                \
        if (_short) {                      \
            WRITE_2(0xEB, 0);              \
        }                                  \
        else {                             \
            WRITE_1(0xE9);                 \
            code += 4;                     \
        }                                  \
    } while (0)
#define POINT(list, cnt, target)                            \
    for (i = 0; i < (cnt); i++) {                           \
        at = fj->at[list[i]];                               \
        fj->to[list[i]] = (target);                         \
        if (at[0] == 0xE9) {                                \
            *(dword_t *)(at + 1) = REL32(at + 5, (target)); \
            le_trace_jump(at, (target));                    \
        }                                                   \
        else if (at[0] == 0x0F) {                           \
            *(dword_t *)(at + 2) = REL32(at + 6, (target)); \
            le_trace_jump_cond(at, at + 6, (target));       \
        }                                                   \
        else {                                              \
            extra_assert((target) - (at + 2) < 128);        \
            at[1] = (code_t)((target) - (at + 2));          \
            if (at[0] == 0xEB)                              \
                le_trace_jump(at, (target));                \
            else                                            \
                le_trace_jump_cond(at, at + 2, (target));   \
        }                                                   \
    }
#define SHORT_BACK(cc, target)                            \
    do {                                                  \
        extra_assert((target) - (code + 2) >= -128);      \
        WRITE_2((cc) < 0 ? 0xEB : 0x70 | (cc),            \
                (code_t)((target) - (code + 2)));         \
        if ((cc) < 0)                                     \
            le_trace_jump(code - 2, (target));            \
        else                                              \
            le_trace_jump_cond(code - 2, code, (target)); \
    } while (0)
    if (is_runtime(s->obj->source) && !RUNTIME_REG_IS_NONE(s->obj)) {
        ro = RUNTIME_REG(s->obj);
    }
    else {
        ro = REG_X64_RDI;
        load_operand(po, &code, s->obj->source, ro, start, consts);
    }
    if (IN_VALUES(s)) {
#if LE_MANAGED_VALUES
        code_t *jpresent, *in_keys;
        long values_at = 0;       /* the values' array, from R8 */
        long dict_values_at = 0;  /* the array of a split dict's values */
        MOV_R_R(REG_X64_RCX, ro); /* for the miss call */
#if LE_HAS_INLINE_VALUES
        TEST_I8_BO(ro, s->dictoffset + LE_VALUES_VALID, 1);
        NEAR_JCC(CC_E, jdict, ndict); /* no longer its attributes */
        LEA_R_O(REG_X64_R8, ro, s->dictoffset);
        values_at = LE_VALUES_ARRAY;
        dict_values_at = LE_VALUES_ARRAY;
#elif LE_HAS_TAGGED_DICT_OR_VALUES
        TEST_I8_BO(ro, s->dictoffset, 1);
        NEAR_JCC(CC_E, jdict, ndict); /* the dict, or none */
        MOV_R_O(REG_X64_R8, ro, s->dictoffset);
        values_at = 1;
#else
        MOV_R_O(REG_X64_R8, ro, s->dictoffset);
        TEST_R_R(REG_X64_R8, REG_X64_R8);
        NEAR_JCC(CC_E, jdict, ndict); /* the dict was made */
#endif
        LOAD_ADDRESS(REG_X64_R9, s->keys);
        in_keys = code;
        LOAD_ADDRESS(REG_X64_RDX, s->cache);
        MOV_R_O(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, kword));
        MOV_R_X8(REG_X64_RAX, REG_X64_R9, 0, REG_X64_RAX, 8);
        CMP_R_O8(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, name));
        jpresent = code;
        WRITE_2(0x70 | CC_E, 0);
        MOV_R_O(REG_X64_RAX, REG_X64_R9, offsetof(le_dictkeys_t, dk_nentries));
        CMP_R_O8(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, nentries));
        NEAR_JCC(CC_NE, jmiss, nmiss); /* keys that may hold it now */
        XOR_R_R(rg, rg);
        NEAR_JMP(jdone, ndone);
        jpresent[1] = (code_t)(code - (jpresent + 2));
        le_trace_jump_cond(jpresent, jpresent + 2, code);
        MOV_R_O(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, ix));
        MOV_R_X8(rg, REG_X64_R8, values_at, REG_X64_RAX, 8);
        NEAR_JMP(jdone, ndone);
        POINT(jdict, ndict, code);
        ndict = 0;
        MOV_R_O(REG_X64_RSI, REG_X64_RCX, LE_MANAGED_DICT_OFFSET);
        TEST_R_R(REG_X64_RSI, REG_X64_RSI);
        NEAR_JCC(CC_E, jmiss, nmiss);
        MOV_R_O(REG_X64_R8, REG_X64_RSI, LE_OFS_PyDictObject__ma_values);
        TEST_R_R(REG_X64_R8, REG_X64_R8);
        NEAR_JCC(CC_E, jdict, ndict); /* combined: the probe */
        /* split, on the class keys: their values, read as the object's */
        LOAD_ADDRESS(REG_X64_R9, s->keys);
        CMP_R_O8(REG_X64_R9, REG_X64_RSI, LE_OFS_PyDictObject__ma_keys);
        NEAR_JCC(CC_NE, jmiss, nmiss);
        if (dict_values_at != values_at)
            LEA_R_O(REG_X64_R8, REG_X64_R8, dict_values_at - values_at);
        if (in_keys - (code + 2) >= -128) {
            SHORT_BACK(-1, in_keys);
        }
        else {
            WRITE_1(0xE9);
            *(dword_t *)code = REL32(code + 4, in_keys);
            code += 4;
            le_trace_jump(code - 5, in_keys);
        }
#endif
    }
    /* the probe reads entries that hold their hash, which keys with a kind
       may not: there an absent name is a miss */
    else if (!s->absent || LE_HAS_DICT_KEYS_KIND) {
        MOV_R_O(REG_X64_RCX, ro, s->dictoffset);
        TEST_R_R(REG_X64_RCX, REG_X64_RCX);
        NEAR_JCC(CC_E, jnone, nnone); /* no dict yet */
        MOV_R_O(REG_X64_R8, REG_X64_RCX, LE_OFS_PyDictObject__ma_values);
        TEST_R_R(REG_X64_R8, REG_X64_R8);
#if LE_HAS_DICT_KEYS_KIND
        NEAR_JCC(CC_E, jdict, ndict); /* combined: the probe */
#else
        NEAR_JCC(CC_E, jmiss, nmiss); /* combined */
#endif
        MOV_R_O(REG_X64_R9, REG_X64_RCX, LE_OFS_PyDictObject__ma_keys);
        LOAD_ADDRESS(REG_X64_RDX, s->cache);
        KEYS_SHAPE_LOAD(REG_X64_RAX, REG_X64_R9);
        CMP_R_A(REG_X64_RAX, REG_X64_RDX);
        NEAR_JCC(CC_NE, jmiss, nmiss); /* keys of another shape */
        MOV_R_O(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, kword));
        MOV_R_X8(REG_X64_RAX, REG_X64_R9, 0, REG_X64_RAX, 8);
        CMP_R_O8(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, name));
        NEAR_JCC(CC_NE, jmiss, nmiss); /* the name isn't at the cached entry */
        MOV_R_O(REG_X64_RAX, REG_X64_RDX, offsetof(store_cache_t, ix));
        MOV_R_X8(rg, REG_X64_R8, 0, REG_X64_RAX, 8);
        NEAR_JMP(jdone, ndone);
        POINT(jnone, nnone, code);
        XOR_R_R(rg, rg);
        NEAR_JMP(jdone, ndone);
    }
#if !LE_HAS_DICT_KEYS_KIND
    else {
        code_t *taken, *none, *body, *jtaken, *jneg;
        long ind = offsetof(le_dictkeys_t, dk_indices);
        MOV_R_O(REG_X64_RCX, ro, s->dictoffset);
        TEST_R_R(REG_X64_RCX, REG_X64_RCX);
        NEAR_JCC(CC_E, jnone, nnone); /* no dict yet */
        MOV_R_O(REG_X64_R9, REG_X64_RCX, LE_OFS_PyDictObject__ma_keys);
        MOV_R_O(REG_X64_R8, REG_X64_R9, offsetof(le_dictkeys_t, dk_size));
        CMP_I8_R(127, REG_X64_R8);
        NEAR_JCC(CC_uG, jmiss, nmiss); /* wider indices */
        SUB_R_I8(REG_X64_R8, 1);
        MOV_R_IABS(REG_X64_RDI, s->hash & 127);
        AND_R_R(REG_X64_RDI, REG_X64_R8);
        MOVSX_R_BX8(REG_X64_RAX, REG_X64_R9, ind, REG_X64_RDI, 1);
        CMP_I8_R(-1, REG_X64_RAX);
        jtaken = code;
        WRITE_2(0x70 | CC_NE, 0);
        POINT(jnone, nnone, code);
        nnone = 0;
        none = code;
        XOR_R_R(rg, rg);
        NEAR_JMP(jdone, ndone);
        taken = code;
        jtaken[1] = (code_t)(taken - (jtaken + 2));
        le_trace_jump_cond(jtaken, jtaken + 2, taken);
        MOV_R_IABS(REG_X64_RDX, s->hash);
        MOV_R_R(REG_X64_RSI, REG_X64_RDX);
        body = code;
        TEST_R_R(REG_X64_RAX, REG_X64_RAX);
        jneg = code;
        WRITE_2(0x70 | CC_S, 0); /* a dummy */
        /* entries[ix] is at keys + ind + dk_size + 24 * ix */
        LEA_R_X8(REG_X64_RAX, REG_X64_RAX, 0, REG_X64_RAX, 2);
        LEA_R_X8(REG_X64_RAX, REG_X64_R8, 0, REG_X64_RAX, 8);
        CMP_R_X8(REG_X64_RDX, REG_X64_R9, ind + 1, REG_X64_RAX, 1);
        NEAR_JCC(CC_E, jmiss, nmiss); /* the same hash */
        jneg[1] = (code_t)(code - (jneg + 2));
        le_trace_jump_cond(jneg, jneg + 2, code);
        SHIFT_RIGHT_BY(REG_X64_RSI, 5);
        LEA_R_X8(REG_X64_RDI, REG_X64_RDI, 0, REG_X64_RDI, 4);
        LEA_R_X8(REG_X64_RDI, REG_X64_RDI, 1, REG_X64_RSI, 1);
        AND_R_R(REG_X64_RDI, REG_X64_R8);
        MOVSX_R_BX8(REG_X64_RAX, REG_X64_R9, ind, REG_X64_RDI, 1);
        CMP_I8_R(-1, REG_X64_RAX);
        SHORT_BACK(CC_NE, body);
        SHORT_BACK(-1, none); /* empty: absent */
    }
#endif
#if LE_HAS_DICT_KEYS_KIND
    if (ndict > 0) {
        /* the probe of a combined dict, in RSI, or RCX outside values */
        code_t *body, *jnext, *jfound;
        long ind = offsetof(le_dictkeys_t, dk_indices);
        POINT(jdict, ndict, code);
        nnone = 0;
        if (!IN_VALUES(s))
            MOV_R_R(REG_X64_RSI, REG_X64_RCX);
        MOV_R_O(REG_X64_R9, REG_X64_RSI, LE_OFS_PyDictObject__ma_keys);
        MOVZX_DR_BO(REG_X64_RAX, REG_X64_R9, offsetof(le_dictkeys_t, dk_kind));
        CMP_I8_R(DICT_KEYS_UNICODE, REG_X64_RAX);
        NEAR_JCC(CC_NE, jmiss, nmiss); /* keys that hold hashes */
        MOVZX_DR_BO(REG_X64_R8, REG_X64_R9,
                    offsetof(le_dictkeys_t, dk_log2_size));
        CMP_I8_R(7, REG_X64_R8);
        NEAR_JCC(CC_uG, jmiss, nmiss); /* wider indices */
        LOAD_ADDRESS(REG_X64_RDX, le_probe_masks);
        MOVSX_R_BX8(REG_X64_R8, REG_X64_RDX, 0, REG_X64_R8, 1);
        MOV_R_IABS(REG_TRANSIENT_1, s->hash);
        MOV_R_R(REG_X64_RSI, REG_TRANSIENT_1);
        LOAD_ADDRESS(REG_TRANSIENT_2, s->cache->name);
        MOV_R_IABS(REG_X64_RDI, s->hash & 127);
        AND_R_R(REG_X64_RDI, REG_X64_R8);
        MOVSX_R_BX8(REG_X64_RAX, REG_X64_R9, ind, REG_X64_RDI, 1);
        body = code;
        CMP_I8_R(-1, REG_X64_RAX);
        NEAR_JCC(CC_E, jnone, nnone); /* empty: absent */
        TEST_R_R(REG_X64_RAX, REG_X64_RAX);
        jnext = code;
        WRITE_2(0x70 | CC_S, 0); /* a dummy */
        /* the entry's key is at keys + ind + size + 16 * ix */
        SHIFT_LEFT_BY(REG_X64_RAX, 4);
        ADD_R_R(REG_X64_RAX, REG_X64_R8);
        MOV_R_X8(REG_X64_RDX, REG_X64_R9, ind + 1, REG_X64_RAX, 1);
        CMP_R_R(REG_TRANSIENT_2, REG_X64_RDX);
        jfound = code;
        WRITE_2(0x70 | CC_E, 0);
        CMP_R_O8(REG_TRANSIENT_1, REG_X64_RDX, LE_OFS_PyASCIIObject__hash);
        NEAR_JCC(CC_E, jmiss, nmiss); /* the same hash */
        jnext[1] = (code_t)(code - (jnext + 2));
        le_trace_jump_cond(jnext, jnext + 2, code);
        SHIFT_RIGHT_BY(REG_X64_RSI, 5);
        LEA_R_X8(REG_X64_RDI, REG_X64_RDI, 0, REG_X64_RDI, 4);
        LEA_R_X8(REG_X64_RDI, REG_X64_RDI, 1, REG_X64_RSI, 1);
        AND_R_R(REG_X64_RDI, REG_X64_R8);
        MOVSX_R_BX8(REG_X64_RAX, REG_X64_R9, ind, REG_X64_RDI, 1);
        SHORT_BACK(-1, body);
        jfound[1] = (code_t)(code - (jfound + 2));
        le_trace_jump_cond(jfound, jfound + 2, code);
        MOV_R_X8(rg, REG_X64_R9, ind + 9, REG_X64_RAX, 1);
        NEAR_JMP(jdone, ndone);
        POINT(jnone, nnone, code);
        nnone = 0;
        XOR_R_R(rg, rg);
        NEAR_JMP(jdone, ndone);
    }
#endif
    POINT(jmiss, nmiss, code);
    MOV_R_R(REG_X64_RDI, REG_X64_RCX);
    LOAD_ADDRESS(REG_X64_RSI, s->cache);
    CALL_GLUE(s->miss_glue, start);
    MOV_R_R(rg, REG_X64_RAX);
    POINT(jdone, ndone, code);
    return code;
#undef FORWARD
#undef NEAR_JCC
#undef NEAR_JMP
#undef POINT
#undef SHORT_BACK
}

DEFINEFN
vinfo_t *
psyco_inline_load(PsycoObject *po, inline_load_t *s)
{
    load_jumps_t fj;
    site_consts_t consts;
    code_t *start;
    long mark;
    vinfo_t *v;
    reg_t rg;
    int i;
    extra_assert(!is_virtualtime(s->obj->source));
    if (!is_respawning(po) && po->codelimit - po->code < 512)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    NEED_FREE_REG(rg); /* callee-saved: the miss call keeps it */
    start = code;
    consts.n = 0;
    site_consts_operand(&consts, start, s->obj->source);
    site_const(&consts, start, (long)s->cache);
    if (IN_VALUES(s))
        site_const(&consts, start, (long)s->keys);
#if LE_HAS_DICT_KEYS_KIND
    site_const(&consts, start, (long)s->cache->name);
#endif
    /* the first pass, all near, gives an upper bound on each distance */
    for (i = 0; i < LOAD_MAX_FORWARD; i++) {
        fj.is_short[i] = false;
        fj.to[i] = NULL;
    }
    fj.n = 0;
    mark = le_reloc_mark();
    code = inline_load_body(po, start, s, rg, &consts, &fj);
    le_reloc_forget(mark, start, code);
    for (i = 0; i < fj.n; i++)
        fj.is_short[i] = fj.to[i] != NULL && fj.to[i] - (fj.at[i] + 2) < 128;
    fj.n = 0;
    code = inline_load_body(po, start, s, rg, &consts, &fj);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

/* The append (inline_strbuf_t). The miss call's arguments are loaded
   first where the part is a run-time str: OBJ in RDI, LEN in RSI, the str
   in RDX, its start in RCX and its count (or miss_n) in R8; a constant's
   only on the miss path.

     cmp [rdi + ob_type], buf_type; jne MISS
     cmp [rdi + hash], rsi; jne MISS                (the count)
   a constant:
     rdx = rsi + 8; cmp [rdi + length], rdx; jl MISS
   a run-time str: it must be compact ASCII, its count in R11
     the state byte of rdx & form_mask == form_ascii, else MISS
     r11 = [rdx + length] (the whole str) or r8
     r9 = rsi + r11; cmp [rdi + length], r9; jl MISS
   then
     the buffer's characters' address, as its state byte under form_mask
     is form_ascii or form_kind1 (else MISS): in R10 (RCX for a constant)
   a constant:
     [rcx + rsi] = the text's 8 bytes; rdx = rsi + n
   a run-time str:
     rdi = r10 + rsi; rsi = rdx + data_ascii + rcx; rcx = r11; rep movsb;
     rdx = r9
   and, with the old buffer in RDI first,
     [rdi + hash] = new count; incref rdi; rax = rdi; jmp DONE
   MISS: (a constant's arguments) call miss_glue; test rax, rax
   (the caller's error check)
   DONE:

   A constant's word lands in the room the length check left. All the
   forward jumps are near: the code is emitted once. CMP_I_R may use R10,
   so R10 is set after the last of them. */
DEFINEFN
void
psyco_inline_strbuf_begin(PsycoObject *po, inline_strbuf_t *s)
{
    site_consts_t site, *consts = &site;
    code_t *start, *jmiss[8], *jascii, *jstore;
    unsigned long word = 0;
    Py_ssize_t n = 0, i;
    int nmiss = 0;
    bool text = s->src == NULL;
    reg_t data = text ? REG_X64_RCX : REG_X64_R10;
    if (text) {
        n = PyUnicode_GET_LENGTH(s->text);
        extra_assert(n >= 1 && n <= 8 && PyUnicode_IS_ASCII(s->text));
        for (i = 0; i < n; i++)
            word |= (unsigned long)PyUnicode_1BYTE_DATA(s->text)[i] << (8 * i);
    }
    if (!is_respawning(po) && po->codelimit - po->code < 512)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    start = code;
    site.n = 0;
    site_consts_operand(consts, start, s->obj->source);
    site_const(consts, start, (long)s->buf_type);
    if (text)
        site_const(consts, start, (long)s->text);
    else
        site_consts_operand(consts, start, s->src->source);
#define JCC_MISS(cc)                \
    do {                            \
        jmiss[nmiss++] = code;      \
        WRITE_2(0x0F, 0x80 | (cc)); \
        code += 4;                  \
    } while (0)
    load_operand(po, &code, s->obj->source, REG_X64_RDI, start, consts);
    load_operand(po, &code, s->len->source, REG_X64_RSI, start, consts);
    if (!text) {
        load_operand(po, &code, s->src->source, REG_X64_RDX, start, consts);
        if (s->count == NULL) {
            MOV_R_IABS(REG_X64_RCX, 0);
            MOV_R_I(REG_X64_R8, s->miss_n);
        }
        else {
            load_operand(po, &code, s->start->source, REG_X64_RCX, start,
                         consts);
            load_operand(po, &code, s->count->source, REG_X64_R8, start,
                         consts);
        }
    }
    LOAD_ADDRESS(REG_X64_RAX, s->buf_type);
    CMP_R_O8(REG_X64_RAX, REG_X64_RDI, LE_OFS_PyObject__ob_type);
    JCC_MISS(CC_NE);
    CMP_R_O8(REG_X64_RSI, REG_X64_RDI, LE_OFS_PyASCIIObject__hash);
    JCC_MISS(CC_NE);
    if (text) {
        LEA_R_O(REG_X64_RDX, REG_X64_RSI, 8);
        CMP_R_O8(REG_X64_RDX, REG_X64_RDI, offsetof(PyASCIIObject, length));
        JCC_MISS(CC_L);
    }
    else {
        MOVZX_DR_BO(REG_X64_RAX, REG_X64_RDX, offsetof(PyASCIIObject, state));
        AND_R_I8(REG_X64_RAX, (signed char)s->form_mask);
        CMP_I_R(s->form_ascii, REG_X64_RAX);
        JCC_MISS(CC_NE);
        if (s->count == NULL)
            MOV_R_O8(REG_X64_R11, REG_X64_RDX,
                     offsetof(PyASCIIObject, length));
        else
            MOV_R_R(REG_X64_R11, REG_X64_R8);
        LEA_R_X8(REG_X64_R9, REG_X64_RSI, 0, REG_X64_R11, 1);
        CMP_R_O8(REG_X64_R9, REG_X64_RDI, offsetof(PyASCIIObject, length));
        JCC_MISS(CC_L);
    }
    MOVZX_DR_BO(REG_X64_RAX, REG_X64_RDI, offsetof(PyASCIIObject, state));
    AND_R_I8(REG_X64_RAX, (signed char)s->form_mask);
    CMP_I_R(s->form_ascii, REG_X64_RAX);
    jascii = code;
    WRITE_2(0x70 | CC_E, 0);
    CMP_I_R(s->form_kind1, REG_X64_RAX);
    JCC_MISS(CC_NE);
    LEA_R_O(data, REG_X64_RDI, s->data_compact);
    jstore = code;
    WRITE_2(0xEB, 0);
    jascii[1] = (code_t)(code - (jascii + 2));
    le_trace_jump_cond(jascii, jascii + 2, code);
    LEA_R_O(data, REG_X64_RDI, s->data_ascii);
    jstore[1] = (code_t)(code - (jstore + 2));
    le_trace_jump(jstore, code);
    if (text) {
        MOV_R_UI(REG_X64_RAX, word);
        MOV_X8_R(REG_X64_RCX, 0, REG_X64_RSI, 1, REG_X64_RAX);
        LEA_R_O(REG_X64_RDX, REG_X64_RSI, n);
        MOV_O_R(REG_X64_RDI, LE_OFS_PyASCIIObject__hash, REG_X64_RDX);
    }
    else {
        MOV_O_R(REG_X64_RDI, LE_OFS_PyASCIIObject__hash, REG_X64_R9);
    }
    INC_OB_REFCNT_internal(REG_X64_RDI);
    MOV_R_R(REG_X64_RAX, REG_X64_RDI);
    if (!text) {
        LEA_R_X8(REG_X64_RDI, REG_X64_R10, 0, REG_X64_RSI, 1);
        LEA_R_X8(REG_X64_RSI, REG_X64_RDX, s->data_ascii, REG_X64_RCX, 1);
        MOV_R_R(REG_X64_RCX, REG_X64_R11);
        WRITE_2(0xF3, 0xA4); /* rep movsb */
        MOV_R_R(REG_X64_RDX, REG_X64_R9);
    }
    s->done = code;
    WRITE_1(0xE9);
    code += 4;
    for (i = 0; i < nmiss; i++) {
        *(dword_t *)(jmiss[i] + 2) = REL32(jmiss[i] + 6, code);
        le_trace_jump_cond(jmiss[i], jmiss[i] + 6, code);
    }
    if (text) {
        LOAD_ADDRESS(REG_X64_RDX, s->text);
        MOV_R_IABS(REG_X64_RCX, 0);
        MOV_R_I(REG_X64_R8, s->miss_n);
    }
    CALL_GLUE(s->miss_glue, start);
    TEST_R_R(REG_X64_RAX, REG_X64_RAX);
#undef JCC_MISS
    END_CODE
}

DEFINEFN
void
psyco_inline_strbuf_end(PsycoObject *po, inline_strbuf_t *s, vinfo_t **obj,
                        vinfo_t **len)
{
    code_t *at = s->done;
    reg_t rg;
    /* while respawning, the error check moved po->code back to the start
       of the trash buffer: nothing to point */
    if (!is_respawning(po)) {
        *(dword_t *)(at + 1) = REL32(at + 5, po->code);
        le_trace_jump(at, po->code);
    }
    /* values live in the registers calls keep */
    BEGIN_CODE
    NEED_FREE_REG(rg);
    MOV_R_R(rg, REG_X64_RAX);
    *obj = vinfo_new(RunTime_New(rg, true, true));
    REG_NUMBER(po, rg) = *obj;
    NEED_FREE_REG(rg);
    MOV_R_R(rg, REG_X64_RDX);
    *len = vinfo_new(RunTime_New(rg, false, true));
    REG_NUMBER(po, rg) = *len;
    END_CODE
}

/* A type guard (pobject.c:type_changed): tp's tp_flags and tp_version_tag
   compared with a guard's two words, which are read at run time. The
   expected words are reached RIP-relative when in reach; otherwise
   through RAX, which is freed either way, so that the compiler's state
   doesn't depend on where the code is (a replay runs elsewhere). */
DEFINEFN
condition_code_t
psyco_type_guard(PsycoObject *po, PyTypeObject *tp, unsigned long *flags,
                 unsigned long *tag)
{
    long off;
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    MOV_R_I(REG_TRANSIENT_1, (long)tp);
    MOV_R_O(REG_TRANSIENT_2, REG_TRANSIENT_1, LE_OFS_PyTypeObject__tp_flags);
    MOV_DR_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
             LE_OFS_PyTypeObject__tp_version_tag);
    off = (long)flags - ((long)code + 7);
    if (FITS_IN_32BITS(off) && FITS_IN_32BITS((long)tag - ((long)code + 14))) {
        XOR_R_RIP(REG_TRANSIENT_2, off);
        XOR_R_RIP(REG_TRANSIENT_1, (long)tag - ((long)code + 7));
    }
    else {
        MOV_R_I(REG_X64_RAX, (long)flags);
        XOR_R_O(REG_TRANSIENT_2, REG_X64_RAX, 0);
        off = (char *)tag - (char *)flags;
        XOR_R_O(REG_TRANSIENT_1, REG_X64_RAX, off);
    }
    OR_R_R(REG_TRANSIENT_1, REG_TRANSIENT_2);
    END_CODE
    return CC_NE;
}

/* The entry form, as Psyco's DICT_ITEM_KEYVALUE, r10 the keys:
     cmp [r10 + shape], SHAPE; jne DONE    (KEYS_SHAPE_CMP)
     cmp [r10 + KEY], name; jne DONE
     cmp [r10 + KEY + 8], value
   DONE: ZF clear if changed.
   SHAPE and the two displacements are fields of the code, which
   psyco_global_guard_move rewrites when the entry moves. Keys of the same
   shape are as large and lay their entries out alike, so the entry read
   is inside them whichever keys the dict has now. The absent form first
   walks the probe of globals:
     cmp [r10 + shape], SHAPE; jne DONE
     for each slot walked: cmp [r10 + SLOT], what it held; jne DONE
       and for an entry: cmp dword [r10 + its me_hash], low 32 bits; jne DONE
       or, where the entries hold no hash, the hash its key, a str, keeps:
         mov r11, [r10 + its key]; cmp dword [r11 + hash], low 32 bits;
         jne DONE
     cmp [r10 + the empty slot], -1; jne DONE
     rax = builtins' ma_version_tag; mov r10, TAG; cmp rax, r10
   TAG a 64-bit field of the code. The tags form reads its tags from
   'tags' through r11. An absent guard shown again for a probe it can't
   walk compares globals' tag instead of the probe, as the tags form does
   but with the tag in the code (global_absent_emit). */
/* the address of a dict's tag, and its load into register 'r': where dicts
   have no version tag, the count of LeJIT's watcher (le_dict_counter),
   which the guard's form was chosen knowing there is */
#if LE_HAS_DICT_VERSION_TAG
#define LE_DICT_TAG_ADDRESS(d) (&((PyDictObject *)(d))->ma_version_tag)
#define LOAD_DICT_TAG(mov, r, d)                            \
    do {                                                    \
        mov(r, (long)(d));                                  \
        MOV_R_O(r, r, LE_OFS_PyDictObject__ma_version_tag); \
    } while (0)
#else
#define LE_DICT_TAG_ADDRESS(d) le_dict_counter((PyDictObject *)(d))
#define LOAD_DICT_TAG(mov, r, d)              \
    do {                                      \
        mov(r, (long)LE_DICT_TAG_ADDRESS(d)); \
        MOV_R_A(r, r);                        \
    } while (0)
#endif
_Static_assert(offsetof(le_dictentry_t, me_key) ==
                   offsetof(le_dictentry_t, me_hash) + sizeof(PyObject *),
               "an entry's hash is the word before its key");
DEFINEFN
bool
psyco_global_absent(PyObject *globals, PyObject *name, global_absent_t *a)
{
    PyDictObject *mp = (PyDictObject *)globals;
    le_dictkeys_t *keys = (le_dictkeys_t *)mp->ma_keys;
    Py_ssize_t size = le_dict_size(keys);
    Py_hash_t hash = PyObject_Hash(name);
    size_t mask = (size_t)size - 1, perturb = (size_t)hash;
    size_t i = (size_t)hash & mask;
    long ix, at, ind = offsetof(le_dictkeys_t, dk_indices);
    int k;
    if (hash == -1) {
        PyErr_Clear();
        return false;
    }
    /* keys of 2^24 slots or fewer: every offset fits a 32-bit field */
    if (mp->ma_values != NULL || size > (1L << 24))
        return false;
    a->shape = le_dict_shape(keys);
    a->hashed = le_dict_hashed(keys);
    a->width = size <= 0xff ? 1 : size <= 0xffff ? 2 : 4;
    /* a slot the probe comes back to is shown once: what it holds sends the
       probe on the same way each time */
    for (a->n = 0;;) {
        at = ind + i * a->width;
        ix = a->width == 1   ? ((int8_t *)keys->dk_indices)[i]
             : a->width == 2 ? ((int16_t *)keys->dk_indices)[i]
                             : ((int32_t *)keys->dk_indices)[i];
        if (ix == -1) {
            a->slot[a->n] = at;
            break; /* DKIX_EMPTY */
        }
        for (k = 0; k < a->n && a->slot[k] != at; k++);
        if (k == a->n) {
            if (a->n == GLOBAL_PROBE_MAX)
                return false;
            a->slot[a->n] = at;
            a->index[a->n] = ix;
            if (ix >= 0) {
                if ((int32_t)le_dict_hash(keys, ix) == (int32_t)hash)
                    return false;
                /* the word before the key, or the key */
                PyObject **key = le_dict_key_slot(keys, ix);
                a->hash_at[a->n] =
                    (char *)(a->hashed ? key - 1 : key) - (char *)keys;
                a->hash[a->n] = (int32_t)le_dict_hash(keys, ix);
            }
            a->n++;
        }
        perturb >>= 5; /* PERTURB_SHIFT */
        i = (i * 5 + perturb + 1) & mask;
    }
    return true;
}

/* The absent form from 'mov r10, globals' on, at 'code'; returns its end.
   With no 'absent', globals' tag 'gtag' stands for the probe:
     r10 = globals' ma_version_tag; mov r11, GTAG; cmp r11, r10; jne DONE
   which is never longer than a probe of no slots. Its jumps go to 'done',
   or to its end if NULL. The jumps are traced only with 'trace': the code
   may be written aside to be measured. */
static code_t *
global_absent_emit(code_t *code, code_t *done, PyObject *globals,
                   PyObject *builtins, const global_absent_t *absent,
                   uint64_t gtag, uint64_t tag, bool trace)
{
    code_t *jne[2 * GLOBAL_PROBE_MAX + 2];
    int i, nj = 0;
    long v;
#define JNE_DONE()                   \
    do {                             \
        jne[nj++] = code;            \
        WRITE_2(0x0F, 0x80 | CC_NE); \
        code += 4;                   \
    } while (0)
#if LE_HAS_DICT_VERSION_TAG
    MOV_R_IABS(REG_TRANSIENT_1, (long)globals);
    if (absent == NULL) {
        MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
                LE_OFS_PyDictObject__ma_version_tag);
#else
    if (absent == NULL) {
        LOAD_DICT_TAG(MOV_R_IABS, REG_TRANSIENT_1, globals);
#endif
        MOV_R_UI(REG_TRANSIENT_2, (long)gtag);
        CMP_R_R(REG_TRANSIENT_2, REG_TRANSIENT_1);
        JNE_DONE();
    }
    else {
#if !LE_HAS_DICT_VERSION_TAG
        MOV_R_IABS(REG_TRANSIENT_1, (long)globals);
#endif
        MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
                LE_OFS_PyDictObject__ma_keys);
        KEYS_SHAPE_CMP(absent->shape, REG_TRANSIENT_1);
        JNE_DONE();
    }
    for (i = 0; absent != NULL && i <= absent->n; i++) {
        v = i < absent->n ? absent->index[i] : -1;
        if (absent->width == 1)
            CMP_I8_BO(v, REG_TRANSIENT_1, absent->slot[i]);
        else if (absent->width == 2)
            CMP_I16_WO(v, REG_TRANSIENT_1, absent->slot[i]);
        else
            CMP_I32_DO(v, REG_TRANSIENT_1, absent->slot[i]);
        JNE_DONE();
        if (i < absent->n && v >= 0 && absent->hashed) {
            CMP_I32_DO(absent->hash[i], REG_TRANSIENT_1, absent->hash_at[i]);
            JNE_DONE();
        }
        else if (i < absent->n && v >= 0) {
            MOV_R_O(REG_TRANSIENT_2, REG_TRANSIENT_1, absent->hash_at[i]);
            CMP_I32_DO(absent->hash[i], REG_TRANSIENT_2,
                       LE_OFS_PyASCIIObject__hash);
            JNE_DONE();
        }
    }
#undef JNE_DONE
    LOAD_DICT_TAG(MOV_R_IABS, REG_X64_RAX, builtins);
    MOV_R_UI(REG_TRANSIENT_1, (long)tag);
    CMP_R_R(REG_TRANSIENT_1, REG_X64_RAX);
    if (done == NULL)
        done = code;
    for (i = 0; i < nj; i++) {
        *(dword_t *)(jne[i] + 2) = REL32(jne[i] + 6, done);
        if (trace)
            le_trace_jump_cond(jne[i], jne[i] + 6, done);
    }
    return code;
}

DEFINEFN
condition_code_t
psyco_global_guard(PsycoObject *po, PyObject *globals, PyObject *builtins,
                   PyObject *name, PyObject *value, global_patch_t *entry,
                   long shape, long offset, const global_absent_t *absent,
                   global_absent_patch_t *patch, uint64_t *tags)
{
    int i;
    if (absent != NULL && !is_respawning(po) &&
        po->codelimit - po->code < GLOBAL_ABSENT_CODE_MAX)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    if (absent != NULL) {
        patch->start = code;
        code = global_absent_emit(code, NULL, globals, builtins, absent, 0,
                                  tags[1], true);
        patch->end = code;
        patch->fresh = NULL;
        LE_RELOC_SLOT(&patch->start);
        LE_RELOC_SLOT_END(&patch->end);
    }
    else if (entry != NULL) {
        code_t *js[2];
        MOV_R_I(REG_TRANSIENT_1, (long)globals);
        MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
                LE_OFS_PyDictObject__ma_keys);
        KEYS_SHAPE_CMP(shape, REG_TRANSIENT_1);
        entry->at_shape = (shape_imm_t *)code - 1;
        js[0] = code;
        WRITE_2(0x70 | CC_NE, 0);
        MOV_R_I(REG_X64_RAX, (long)name);
        CMP_R_O32(REG_X64_RAX, REG_TRANSIENT_1, offset);
        entry->at_key = (dword_t *)code - 1;
        js[1] = code;
        WRITE_2(0x70 | CC_NE, 0);
        MOV_R_I(REG_X64_RAX, (long)value);
        CMP_R_O32(REG_X64_RAX, REG_TRANSIENT_1, offset + sizeof(PyObject *));
        entry->at_value = (dword_t *)code - 1;
        LE_RELOC_SLOT(&entry->at_shape);
        LE_RELOC_SLOT(&entry->at_key);
        LE_RELOC_SLOT(&entry->at_value);
        for (i = 0; i < 2; i++) {
            extra_assert(code - (js[i] + 2) < 128);
            js[i][1] = (code_t)(code - (js[i] + 2));
            le_trace_jump_cond(js[i], js[i] + 2, code);
        }
    }
    else {
#if LE_HAS_DICT_VERSION_TAG
        MOV_R_I(REG_TRANSIENT_1, (long)globals);
        MOV_R_I(REG_TRANSIENT_2, (long)tags);
        MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1,
                LE_OFS_PyDictObject__ma_version_tag);
#else
        LOAD_DICT_TAG(MOV_R_I, REG_TRANSIENT_1, globals);
        MOV_R_I(REG_TRANSIENT_2, (long)tags);
#endif
        XOR_R_O(REG_TRANSIENT_1, REG_TRANSIENT_2, 0);
        LOAD_DICT_TAG(MOV_R_I, REG_X64_RAX, builtins);
        XOR_R_O(REG_X64_RAX, REG_TRANSIENT_2, sizeof(uint64_t));
        OR_R_R(REG_X64_RAX, REG_TRANSIENT_1);
    }
    END_CODE
    return CC_NE;
}

/* The guard is written so that it ends at the end of its room, where the
   code goes on, and its start jumps over what is left of the room before
   it: in place, nothing or one jump more on the pass path; in fresh
   memory, a jump there and a jump back. A probe it can't show, or fresh
   memory out of reach, gives globals' tag in place of the probe, which
   fits in place. The code is entered only at 'start', and no thread is
   in it while the GIL is held here. */
DEFINEFN
void
psyco_global_absent_rearm(global_absent_patch_t *patch, PyObject *globals,
                          PyObject *builtins, PyObject *name)
{
    global_absent_t a, *ap = &a;
    code_t scratch[GLOBAL_ABSENT_CODE_MAX];
    code_t *code, *at, *end = patch->end;
    uint64_t tag = *LE_DICT_TAG_ADDRESS(builtins);
    uint64_t gtag = *LE_DICT_TAG_ADDRESS(globals);
    long n;
    if (!psyco_global_absent(globals, name, &a))
        ap = NULL;
    le_relocs_forget(patch->start, patch->end);
    n = global_absent_emit(scratch, NULL, globals, builtins, ap, gtag, tag,
                           false) -
        scratch;
    extra_assert(n <= GLOBAL_ABSENT_CODE_MAX - SIZE_OF_FAR_JUMP);
    if (n > patch->end - patch->start && patch->fresh == NULL) {
        code_t *fresh = psyco_code_take(GLOBAL_ABSENT_CODE_MAX);
        if (FITS_IN_32BITS(fresh - patch->end) &&
            FITS_IN_32BITS(fresh - patch->start)) {
            patch->fresh = fresh;
            LE_RELOC_SLOT(&patch->fresh);
            code = fresh + GLOBAL_ABSENT_CODE_MAX - SIZE_OF_FAR_JUMP;
            le_trace_begin_simple_code(code);
            JUMP_TO(patch->end);
            le_trace_end_simple_code(code);
        }
        else { /* the memory stays the owner's, unused */
            ap = NULL;
            n = global_absent_emit(scratch, NULL, globals, builtins, ap, gtag,
                                   tag, false) -
                scratch;
        }
    }
    if (n > patch->end - patch->start)
        end = patch->fresh + GLOBAL_ABSENT_CODE_MAX - SIZE_OF_FAR_JUMP;
    at = end - n;
    code = at;
    le_trace_begin_simple_code(code);
    code =
        global_absent_emit(code, end, globals, builtins, ap, gtag, tag, true);
    le_trace_end_simple_code(code);
    extra_assert(code == end);
    /* the start goes to the guard, over the rest of the room */
    code = patch->start;
    if (at - code >= SIZE_OF_FAR_JUMP || end != patch->end) {
        le_patch_word(code, 0xE9); /* jmp rel32 */
        le_patch_rel32(code + SIZE_OF_FAR_JUMP, at);
        code += SIZE_OF_FAR_JUMP;
    }
    else if (at - code >= 2) {
        le_patch_word(code, 0xEB); /* jmp rel8 */
        le_patch_word(code + 1, (code_t)(at - (code + 2)));
        code += 2;
    }
    else if (at != code) {
        le_patch_word(code, 0x90); /* nop */
        code++;
    }
    /* what is left of the room is never run: the guard written before,
       which the new one may overlap, would still read as jumps, parts of
       whose targets it overwrote */
    if (end != patch->end)
        at = patch->end;
    for (; code < at; code++) le_patch_word(code, 0xCC); /* INT 3 */
}

DEFINEFN
condition_code_t
psyco_global_spot(PsycoObject *po)
{
    BEGIN_CODE
    NEED_CC();
    END_CODE
    return CC_ALWAYS_TRUE;
}

/* nop dword [rax + rax + disp8]: its last four bytes, where the jump's
   rel32 was, must not read as that rel32, which a checked build's note
   would relocate as the code moves */
DEFINEFN
void
psyco_global_spot_arm(code_t *at, code_t *stub)
{
    dword_t rest = 0x0000441F; /* 1F 44 00 00 */
    if (rest == (dword_t)(stub - (at + SIZE_OF_FAR_JUMP)))
        rest = 0x0100441F;
    le_patch_word(at, (code_t)0x0F);
    le_patch_word((dword_t *)(at + 1), rest);
}

DEFINEFN
void
psyco_global_spot_trip(code_t *at, code_t *stub)
{
    le_patch_word(at, (code_t)0xE9); /* jmp rel32 */
    le_patch_rel32(at + SIZE_OF_FAR_JUMP, stub);
}

DEFINEFN
void
psyco_global_guard_move(global_patch_t *entry, long shape, long offset)
{
    le_patch_word(entry->at_shape, (shape_imm_t)shape);
    le_patch_word(entry->at_key, (dword_t)offset);
    if (entry->at_value != NULL)
        le_patch_word(entry->at_value, (dword_t)(offset + sizeof(PyObject *)));
}

/*   mov r10, globals; mov r10, [r10 + ma_keys]
     cmp [r10 + shape], SHAPE; jne STUB
     mov r11, name; cmp [r10 + KEY], r11; jne STUB
   Only the transient registers and the flags, so the state is the one the
   code was entered with. */
DEFINEFN
void
psyco_global_stale(PsycoObject *po, PyObject *globals, PyObject *name,
                   global_patch_t *check, long shape, long offset,
                   code_t *stub)
{
    extra_assert(!HAS_CCREG(po));
    if (po->codelimit - po->code < 64)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    MOV_R_I(REG_TRANSIENT_1, (long)globals);
    MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1, LE_OFS_PyDictObject__ma_keys);
    KEYS_SHAPE_CMP(shape, REG_TRANSIENT_1);
    check->at_shape = (shape_imm_t *)code - 1;
    FAR_COND_JUMP_TO(stub, CC_NE);
    MOV_R_I(REG_TRANSIENT_2, (long)name);
    CMP_R_O32(REG_TRANSIENT_2, REG_TRANSIENT_1, offset);
    check->at_key = (dword_t *)code - 1;
    FAR_COND_JUMP_TO(stub, CC_NE);
    check->at_value = NULL;
    LE_RELOC_SLOT(&check->at_shape);
    LE_RELOC_SLOT(&check->at_key);
    END_CODE
}

#if LE_HAS_THREAD_LOCAL_TSTATE
DEFINEFN
vinfo_t *
psyco_thread_word_load(PsycoObject *po, long offset)
{
    vinfo_t *v;
    reg_t rg;
    BEGIN_CODE
    NEED_FREE_REG(rg);
    MOV_R_FS(rg, offset);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

DEFINEFN
condition_code_t
psyco_thread_byte_nonzero(PsycoObject *po, long offset, long field)
{
    BEGIN_CODE
    NEED_CC();
    MOV_R_FS(REG_TRANSIENT_2, offset);
    CMP_I8_BO(0, REG_TRANSIENT_2, field);
    END_CODE
    return CC_NE;
}
#endif

/*   mov r10, globals; mov r10, [r10 + ma_keys]
     cmp [r10 + shape], SHAPE; jne MISS
     cmp [r10 + KEY], name; jne MISS
     RG = [r10 + KEY + 8]
     (where there are lazy imports: cmp [RG + ob_type], proxy type; je MISS)
     incref RG; jmp DONE
   MISS: rdi = arg; call miss_glue; RG = rax
   DONE: test RG, RG
   Hand-allocated like psyco_inline_load, RG callee-saved, so the
   compiler's state is the same on both paths and whatever SHAPE and KEY
   are. */
DEFINEFN
vinfo_t *
psyco_global_load(PsycoObject *po, PyObject *globals, PyObject *name,
                  global_patch_t *entry, long shape, long offset,
                  code_t *miss_glue, void *arg)
{
    code_t *jmiss[3], *jdone, *start;
    vinfo_t *v;
    reg_t rg;
    int i, nmiss = 2;
    if (!is_respawning(po) && po->codelimit - po->code < 128)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    NEED_FREE_REG(rg); /* callee-saved: the miss call keeps it */
    start = code;
    MOV_R_I(REG_TRANSIENT_1, (long)globals);
    MOV_R_O(REG_TRANSIENT_1, REG_TRANSIENT_1, LE_OFS_PyDictObject__ma_keys);
    KEYS_SHAPE_CMP(shape, REG_TRANSIENT_1);
    entry->at_shape = (shape_imm_t *)code - 1;
    jmiss[0] = code;
    WRITE_2(0x70 | CC_NE, 0);
    MOV_R_I(REG_X64_RAX, (long)name);
    CMP_R_O32(REG_X64_RAX, REG_TRANSIENT_1, offset);
    entry->at_key = (dword_t *)code - 1;
    jmiss[1] = code;
    WRITE_2(0x70 | CC_NE, 0);
    MOV_R_O32(rg, REG_TRANSIENT_1, offset + sizeof(PyObject *));
    entry->at_value = (dword_t *)code - 1;
    LE_RELOC_SLOT(&entry->at_shape);
    LE_RELOC_SLOT(&entry->at_key);
    LE_RELOC_SLOT(&entry->at_value);
#if LE_HAS_LAZY_IMPORT_REIFY_LINKABLE
    /* a proxy is the miss's to replace with its module */
    MOV_R_I(REG_X64_RAX, (long)&PyLazyImport_Type);
    CMP_R_O8(REG_X64_RAX, rg, offsetof(PyObject, ob_type));
    jmiss[nmiss++] = code;
    WRITE_2(0x70 | CC_E, 0);
#endif
    INC_OB_REFCNT_internal(rg);
    jdone = code;
    WRITE_2(0xEB, 0);
    for (i = 0; i < nmiss; i++) {
        extra_assert(code - (jmiss[i] + 2) < 128);
        jmiss[i][1] = (code_t)(code - (jmiss[i] + 2));
        le_trace_jump_cond(jmiss[i], jmiss[i] + 2, code);
    }
    MOV_R_I(REG_X64_RDI, (long)arg);
    CALL_GLUE(miss_glue, start);
    MOV_R_R(rg, REG_X64_RAX);
    extra_assert(code - (jdone + 2) < 128);
    jdone[1] = (code_t)(code - (jdone + 2));
    le_trace_jump(jdone, code);
    TEST_R_R(rg, rg);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

#if LE_HAS_INT_FREE_LIST
_Static_assert(PyLong_SHIFT == 30 && sizeof(digit) == 4,
               "a medium int is one 32-bit digit");

/*   lea rax, [X + MASK]; cmp rax, 2 * MASK; ja SLOW   (not medium)
     t = the interpreter; RG = [t + head]; test RG, RG; jz SLOW
     [ref tracer]  cmp qword [tracer], 0; jne SLOW
     [tracemalloc] cmp dword [tracing], 0; jne SLOW
     [t + head] = [RG + link]; count -= 1
     qword [RG] = 1 (the whole refcount word)
     rax = X >> 63; dword [RG + digit] = (X ^ rax) - rax   (|X|)
     [RG + lv_tag] = 8 | (rax & 2)   (one digit, its sign)
     jmp DONE (near, put in '*done')
   SLOW: */
static code_t *
int_pop(code_t *code, const le_free_list_t *fl, reg_t rx, reg_t rg,
        code_t **done)
{
    reg_t t = REG_TRANSIENT_1, w = REG_TRANSIENT_2;
    code_t *large, *empty, *traced = NULL, *tracing = NULL;
    LEA_R_O(REG_X64_RAX, rx, (long)PyLong_MASK);
    COMMON_INSTR_IMMED(CMP, REG_X64_RAX, 2 * (long)PyLong_MASK);
    code = short_jump(code, CC_NBE, &large);
    code = free_list_interp(code, fl, t);
    MOV_R_O(rg, t, fl->head_at);
    TEST_R_R(rg, rg);
    code = short_jump(code, CC_E, &empty);
    if (fl->tracer != NULL) {
        MOV_R_I(w, (long)fl->tracer);
        CMP_I8_A(0, w);
        code = short_jump(code, CC_NE, &traced);
    }
    if (fl->tracing != NULL) {
        CMP_I8_DABS(0, fl->tracing);
        code = short_jump(code, CC_NE, &tracing);
    }
    MOV_R_O(w, rg, fl->link_at);
    MOV_O_R(t, fl->head_at, w);
    code = free_list_count_add(code, fl, t, -1);
    MOV_O_I32(rg, 0, 1);
    MOV_R_R(REG_X64_RAX, rx);
    SHIFT_SIGNED_RIGHT_BY(REG_X64_RAX, 63);
    MOV_R_R(w, rx);
    XOR_R_R(w, REG_X64_RAX);
    SUB_R_R(w, REG_X64_RAX);
    MOV_DO_R(rg, offsetof(PyLongObject, long_value.ob_digit), w);
    AND_R_I8(REG_X64_RAX, 2);
    ADD_R_I8(REG_X64_RAX, 8);
    MOV_O_R(rg, fl->tag_at, REG_X64_RAX);
    code = near_jump(code, CC_ALWAYS_TRUE, done);
    short_jump_land(code, large);
    short_jump_land(code, empty);
    if (traced != NULL)
        short_jump_land(code, traced);
    if (tracing != NULL)
        short_jump_land(code, tracing);
    return code;
}
#endif

/*   [old]  lea rax, [X + MASK]; cmp rax, 2 * MASK; ja FRESH   (not medium)
            RG = old; test RG, RG; jz FRESH
            [type unknown] cmp [RG + ob_type], &PyLong_Type; jne FRESH
            cmp qword [RG], 1; jne FRESH
            [lv_tag]  t = [RG + lv_tag] & ~2; cmp t, 8; jne FRESH
            [ob_size] cmp [RG + ob_size], 1; je ONE;
                      cmp [RG + ob_size], -1; jne FRESH; ONE:
            [ref tracer]  cmp qword [tracer], 0; jne FRESH
            [tracemalloc] cmp dword [tracing], 0; jne FRESH
            qword [RG] = 2
            rax = X >> 63; dword [RG + digit] = (X ^ rax) - rax   (|X|)
            [lv_tag]  [RG + lv_tag] = 8 | (rax & 2)
            [ob_size] [RG + ob_size] = rax | 1
            jmp DONE
   FRESH:   (the first test again where the int free list follows)
   where it is reached: lea rax, [X + low]; cmp rax, count; jb SMALL
     [int free list] pop a medium int into RG (int_pop); jmp DONE
     rdi = X; call PyLong_FromLong; RG = rax; jmp DONE
   SMALL: mov r, table; RG = [r + rax*8] (incref RG)
   DONE: test RG, RG
   Hand-allocated like psyco_global_load. Live XMM values are kept round
   the call, as decref_dealloc_calling does, so the compiler's state is
   the same on every path. */
DEFINEFN
vinfo_t *
psyco_long_from_word(PsycoObject *po, vinfo_t *x, PyObject *const *table,
                     long low, long count, bool incref, vinfo_t *old)
{
    char xmm_call = po->xmm_call;
    int xmm_live, xmm_area = 0;
    vinfo_t *v;
    reg_t rg, rx, t = REG_TRANSIENT_1;
    const le_free_list_t *ints = le_int_free_list();
    code_t *popped = NULL, *reused = NULL, *fresh[8];
#if !LE_HAS_LONG_VALUE
    code_t *one;
#endif
    const int *tracing = NULL;
    void *tracer = NULL;
    PyTypeObject *old_type = NULL;
    int nfresh = 0, i;
    extra_assert(is_runtime(x->source));
    if (old != NULL && is_runtime(old->source))
        old_type = Psyco_KnownType(old);
    if (old != NULL && (!is_runtime(old->source) ||
                        (old_type != NULL && old_type != &PyLong_Type) ||
                        !le_new_reference_watchers(&tracing, &tracer)))
        old = NULL;
    if (!is_respawning(po) && po->codelimit - po->code < 256)
        PsycoObject_EmergencyCodeRoom(po);
    BEGIN_CODE
    NEED_CC();
    NEED_REGISTER(REG_X64_RAX);
    NEED_REGISTER(REG_X64_RCX);
    NEED_REGISTER(REG_X64_RDX);
    NEED_REGISTER(REG_X64_RSI);
    NEED_REGISTER(REG_X64_RDI);
    NEED_REGISTER(REG_X64_R8);
    NEED_REGISTER(REG_X64_R9);
    NEED_FREE_REG(rg); /* callee-saved: the call keeps it */
    xmm_live = xmm_live_count(po);
    if (RUNTIME_REG_IS_NONE(x)) {
        rx = REG_X64_RDI;
        LOAD_REG_FROM_RT(x->source, rx);
    }
    else
        rx = RUNTIME_REG(x);
    if (old != NULL) {
        /* the caller lets go of old's reference after this: a one-digit
           int nothing else holds takes a new value of one digit that is
           not a cached small int, its count one more for it */
        LEA_R_O(REG_X64_RAX, rx, (long)PyLong_MASK);
        COMMON_INSTR_IMMED(CMP, REG_X64_RAX, 2 * (long)PyLong_MASK);
        code = near_jump(code, CC_NBE, &fresh[nfresh++]);
        LEA_R_O(REG_X64_RAX, rx, low);
        COMMON_INSTR_IMMED(CMP, REG_X64_RAX, count);
        code = near_jump(code, CC_uL, &fresh[nfresh++]);
        if (RUNTIME_REG_IS_NONE(old))
            LOAD_REG_FROM_RT(old->source, rg);
        else
            MOV_R_R(rg, RUNTIME_REG(old));
        TEST_R_R(rg, rg);
        code = near_jump(code, CC_E, &fresh[nfresh++]);
        if (old_type == NULL) {
            MOV_R_I(t, (long)&PyLong_Type);
            CMP_R_O8(t, rg, LE_OFS_PyObject__ob_type);
            code = near_jump(code, CC_NE, &fresh[nfresh++]);
        }
        CMP_I8_O(1, rg, 0);
        code = near_jump(code, CC_NE, &fresh[nfresh++]);
#if LE_HAS_LONG_VALUE
        MOV_R_O(t, rg, offsetof(PyLongObject, long_value.lv_tag));
        AND_R_I8(t, ~2);
        COMMON_INSTR_IMMED(CMP, t, 8);
        code = near_jump(code, CC_NE, &fresh[nfresh++]);
#else
        CMP_I8_O(1, rg, offsetof(PyVarObject, ob_size));
        code = short_jump(code, CC_E, &one);
        CMP_I8_O(-1, rg, offsetof(PyVarObject, ob_size));
        code = near_jump(code, CC_NE, &fresh[nfresh++]);
        short_jump_land(code, one);
#endif
        if (tracer != NULL) {
            MOV_R_I(t, (long)tracer);
            CMP_I8_A(0, t);
            code = near_jump(code, CC_NE, &fresh[nfresh++]);
        }
        if (tracing != NULL) {
            CMP_I8_DABS(0, tracing);
            code = near_jump(code, CC_NE, &fresh[nfresh++]);
        }
        MOV_O_I32(rg, 0, 2);
        MOV_R_R(REG_X64_RAX, rx);
        SHIFT_SIGNED_RIGHT_BY(REG_X64_RAX, 63);
        MOV_R_R(t, rx);
        XOR_R_R(t, REG_X64_RAX);
        SUB_R_R(t, REG_X64_RAX);
        MOV_DO_R(rg, LE_OFS_PyLongObject__ob_digit, t);
#if LE_HAS_LONG_VALUE
        AND_R_I8(REG_X64_RAX, 2);
        ADD_R_I8(REG_X64_RAX, 8);
        MOV_O_R(rg, offsetof(PyLongObject, long_value.lv_tag), REG_X64_RAX);
#else
        COMMON_INSTR_IMMED(OR, REG_X64_RAX, 1);
        MOV_O_R(rg, offsetof(PyVarObject, ob_size), REG_X64_RAX);
#endif
        code = near_jump(code, CC_ALWAYS_TRUE, &reused);
        for (i = 0; i < nfresh; i++) psyco_near_land(code, fresh[i]);
    }
    LEA_R_O(REG_X64_RAX, rx, low);
    COMMON_INSTR_IMMED(CMP, REG_X64_RAX, count);
    BEGIN_COND_JUMP_OF(0, CC_uL, xmm_live > 0 || ints != NULL);
#if LE_HAS_INT_FREE_LIST
    if (ints != NULL)
        code = int_pop(code, ints, rx, rg, &popped);
#endif
    if (xmm_live > 0) {
        code = xmm_save_live(po, code, &xmm_area);
        po->xmm_call = XMM_CALL_KEPT;
    }
    BEGIN_CALL(1);
    CALL_SET_ARG_FROM_REG(rx, 0);
    END_CALL_I(PyLong_FromLong);
    if (xmm_area > 0)
        code = xmm_restore_live(po, code, xmm_area);
    po->xmm_call = xmm_call;
    MOV_R_R(rg, REG_X64_RAX);
    BEGIN_SHORT_JUMP(1);
    END_JUMP_OF(0);
    MOV_R_I(REG_TRANSIENT_1, (long)table);
    MOV_R_X8(rg, REG_TRANSIENT_1, 0, REG_X64_RAX, 8);
    if (incref)
        INC_OB_REFCNT_internal(rg);
    END_SHORT_JUMP(1);
    if (popped != NULL)
        psyco_near_land(code, popped);
    if (reused != NULL)
        psyco_near_land(code, reused);
    TEST_R_R(rg, rg);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

/*   [ob_size] s = size >> 63; size = (size ^ s) - s; jz DONE   (the digit
                count; zero may have no digit)
     [lv_tag]  s = -((size >> 1) & 1); size >>= 3   (negative flag 2)
     size >>= 1                                     (1 for two digits)
     hi = digit[size]; hi &= -size; hi <<= PyLong_SHIFT
     size = digit[0] + hi; size = (size ^ s) - s
   DONE: */
DEFINEFN vinfo_t *
psyco_long_two_digits(PsycoObject *po, vinfo_t *v, vinfo_t *size)
{
    vinfo_t *r;
    reg_t rg, base, hi, sign = REG_TRANSIENT_2;
    const long digits = offsetof(PyLongObject, LE_PyLongObject_digits);
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(size, rg);
    if (is_runtime(v->source) && !RUNTIME_REG_IS_NONE(v))
        base = RUNTIME_REG(v);
    else {
        base = REG_TRANSIENT_1;
        LOAD_REG_FROM(v->source, base);
    }
    NEED_FREE_REG_COND(hi, hi != rg && hi != base);
    MOV_R_R(sign, rg);
#if LE_HAS_LONG_VALUE
    SHIFT_RIGHT_BY(sign, 1);
    AND_R_I8(sign, 1);
    UNARY_INSTR_ON_REG(3, sign); /* neg */
    SHIFT_RIGHT_BY(rg, 4);
#else
    SHIFT_SIGNED_RIGHT_BY(sign, 63);
    XOR_R_R(rg, sign);
    SUB_R_R(rg, sign);
    BEGIN_SHORT_COND_JUMP(0, CC_E);
    SHIFT_RIGHT_BY(rg, 1);
#endif
    MOV_DR_X8(hi, base, digits, rg, 4);
    UNARY_INSTR_ON_REG(3, rg); /* neg */
    AND_R_R(hi, rg);
    SHIFT_LEFT_BY(hi, PyLong_SHIFT);
    MOV_DR_O(rg, base, digits);
    ADD_R_R(rg, hi);
    XOR_R_R(rg, sign);
    SUB_R_R(rg, sign);
#if !LE_HAS_LONG_VALUE
    END_SHORT_JUMP(0);
#endif
    END_CODE
    r = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = r;
    return r;
}

#if !LE_HAS_LONG_VALUE
DEFINEFN vinfo_t *
psyco_long_size_times_digit(PsycoObject *po, vinfo_t *v, vinfo_t *size)
{
    vinfo_t *r;
    reg_t rg, base;
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(size, rg);
    if (is_runtime(v->source) && !RUNTIME_REG_IS_NONE(v))
        base = RUNTIME_REG(v);
    else {
        base = REG_TRANSIENT_1;
        LOAD_REG_FROM(v->source, base);
    }
    TEST_R_R(rg, rg);
    BEGIN_SHORT_COND_JUMP(0, CC_E);
    MOV_DR_O(REG_TRANSIENT_1, base, LE_OFS_PyLongObject__ob_digit);
    IMUL_R_R(rg, REG_TRANSIENT_1);
    END_SHORT_JUMP(0);
    END_CODE
    r = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = r;
    return r;
}
#endif

#if LE_HAS_FRAME_STACKREFS
_Static_assert(Py_TAG_REFCNT == 1 && offsetof(_PyStackRef, bits) == 0 &&
                   sizeof(_PyStackRef) == sizeof(long),
               "LeJIT: a _PyStackRef is a word whose tag is its low bit");

DEFINEFN vinfo_t *
psyco_stackref_steal(PsycoObject *po, vinfo_t *w)
{
    vinfo_t *v;
    reg_t rg;
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(w, rg);
    TEST_R_I(rg, Py_TAG_REFCNT);
    BEGIN_SHORT_COND_JUMP(0, CC_E);
    AND_R_I8(rg, ~Py_TAG_REFCNT);
    /* PyStackRef_NULL, now zero */
    BEGIN_SHORT_COND_JUMP(1, CC_E);
    INC_OB_REFCNT_internal(rg);
    END_SHORT_JUMP(1);
    END_SHORT_JUMP(0);
    END_CODE
    v = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = v;
    return v;
}

/* the object in 'rg' (not NULL) tagged as an immortal is */
#define STACKREF_TAG(rg)                                                \
    do {                                                                \
        MOVZX_DR_WO(REG_TRANSIENT_1, rg, offsetof(PyObject, ob_flags)); \
        AND_R_I8(REG_TRANSIENT_1, Py_TAG_REFCNT);                       \
        OR_R_R(rg, REG_TRANSIENT_1);                                    \
    } while (0)

DEFINEFN vinfo_t *
psyco_stackref_from_steal(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *w;
    reg_t rg;
    if (is_compiletime(v->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(v->source)->value;
        return vinfo_new(CompileTime_New(
            o == NULL ? (long)PyStackRef_NULL.bits
                      : (long)PyStackRef_FromPyObjectSteal(o).bits));
    }
    BEGIN_CODE
    NEED_CC();
    COPY_IN_REG(v, rg);
    if (is_maybe_null(v->source)) {
        TEST_R_R(rg, rg);
        BEGIN_SHORT_COND_JUMP(0, CC_NE);
        MOV_R_I(rg, PyStackRef_NULL.bits);
        BEGIN_SHORT_JUMP(1);
        END_SHORT_JUMP(0);
        STACKREF_TAG(rg);
        END_SHORT_JUMP(1);
    }
    else
        STACKREF_TAG(rg);
    END_CODE
    w = vinfo_new(RunTime_New(rg, false, false));
    REG_NUMBER(po, rg) = w;
    return w;
}
#endif
