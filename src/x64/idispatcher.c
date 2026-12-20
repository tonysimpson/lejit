#include "idispatcher.h"
#include "../dispatcher.h"
#include "../codemanager.h"
#include "ipyencoding.h"

/***************************************************************/
/***   the hard processor-dependent part of dispatching:     ***/
/***   Unification.                                          ***/

struct dmove_s {
    CompilerState *state;
    int original_stack_depth;
    char *usages; /* buffer: array of Value*, see ORIGINAL_VALUE() below */
    int usages_size;
    Value *copy_regs[REG_TOTAL];
    MachineCode *code_origin;
    MachineCode *code_limit;
    MachineCode *code; /* only used by data_update_stack() */
    CodeBufferObject *private_codebuf;
};

static MachineCode *
data_new_buffer(MachineCode *code, struct dmove_s *dm)
{
    /* creates a new buffer containing a copy of the already-written code */
    CodeBufferObject *codebuf;
    int codesize;
    if (dm->private_codebuf != NULL) {
        /* overflowing the regular (large) code buffer */
        psyco_emergency_enlarge_buffer(&code, &dm->code_limit);
        return code;
    }
    else {
        /* overflowing the small buffer, start a new (regular) one */
        codebuf = psyco_new_code_buffer(NULL, NULL, &dm->code_limit);
        codebuf->snapshot.stack_depth = dm->original_stack_depth;
        /* the new buffer should be at least as large as the old one */
        codesize = code - dm->code_origin;
        if ((MachineCode *)codebuf->codestart + codesize > dm->code_limit) {
            Py_FatalError("psyco: unexpected unify buffer overflow");
        }
        /* copy old code to new buffer */
        memcpy(codebuf->codestart, dm->code_origin, codesize);
        dm->private_codebuf = codebuf;
        return ((MachineCode *)codebuf->codestart) + codesize;
    }
}

#define ORIGINAL_VALUE(spos)                                                  \
    (*(Value **)(dm->usages +                                                 \
                 (extra_assert(0 <= (spos) && (spos) < dm->usages_size),      \
                  (spos))))

static void
data_original_table(Value *a, RunTimeSource bsource, struct dmove_s *dm)
{
    /* called on each run-time Value in the CompilerSnapshot.
       Record in the array dm->usages which Value is found at what position
       in the stack. Ignore the ones after dm->usages_size: they correspond to
       stack positions which will soon be deleted (because the stack will
       shrink). Note: this uses the fact that RUNTIME_STACK_NONE is zero
       and uses the 0th item of dm->usages_size as general trash. */
    if (RUNTIME_STACK(a) < dm->usages_size) {
        ORIGINAL_VALUE(RUNTIME_STACK(a)) = a;
    }
}

static void
data_update_stack(Value *a, RunTimeSource bsource, struct dmove_s *dm)
{
    CompilerState *state = dm->state;
    MachineCode *code = dm->code;
    long dststack = getstack(bsource);
    long srcstack = getstack(a->source);
    char reg, rgb;
    Value *overridden;
    /* check for values passing from no-reference to reference */
    if (has_rtref(bsource)) {     /* destination has ref */
        if (has_rtref(a->source)) /* source has ref too */
        {
            /* remove the reference from 'a' because it now belongs
               to 'b' ('b->source' itself is in the frozen snapshot
               and must not be modified!) */
            a->source = remove_rtref(a->source);
        }
        else {
            /* create a new reference for 'b'. Note that if the same
               'a' is copied to several 'b's during data_update_stack()
               as is allowed by graph quotient detection in
               psyco_compatible(), then only the first copy will get
               the original reference owned by 'a' (if any) and for
               the following copies the following increfing code is
               executed as well. */
            RUNTIME_VALUE_IN_REG(a);
            reg = RUNTIME_REG(a);
            INC_OB_REFCNT_CC(reg);
        }
    }
    /* 'a' must no longer own a reference at this point.
       The case of 'b' wanting no reference but 'a' having one
       is forbidden by psyco_compatible() because decrefing 'a'
       would potentially leave a freed pointer in 'b'. */
    extra_assert(!has_rtref(a->source));

    /* The operation below is: copy the value currently held by 'a'
       into the stack position 'dststack'. */
    rgb = getreg(bsource);
    if (rgb != REG_NONE) {
        dm->copy_regs[(int)rgb] = a;
    }
    if (dststack == RUNTIME_STACK_NONE || dststack == srcstack)
        ; /* nothing to do */
    else {
        reg = RUNTIME_REG(a);
        if (reg == REG_NONE) /* load 'a' into a register before it can be */
        {                    /* stored back in the stack                  */
            NEED_FREE_REG(reg);
            LOAD_REG_FROM_EBP_BASE(reg, srcstack);
            REG_NUMBER(state, reg) = a;
            /*SET_RUNTIME_REG_TO(a, reg); ignored*/
        }
        /* is there already a pending value at 'dststack'? */
        overridden = ORIGINAL_VALUE(dststack);
        if (overridden == NULL || RUNTIME_STACK(overridden) != dststack) {
            goto can_save_only; /* no -- just save the new value to 'dststack'.
                                   The case RUNTIME_STACK(overridden) !=
                                   dststack corresponds to a Value which has
                                   been moved elsewhere in the mean time. */
        }

        /* yes -- careful! We might have to save the current value of
           'dststack' before we can overwrite it. */
        SET_RUNTIME_STACK_TO_NONE(overridden);

        if (!RUNTIME_REG_IS_NONE(overridden)) {
            /* no need to save the value, it is already in a register too */
        can_save_only:
            /* copy 'a' to 'dststack' */
            SAVE_REG_TO_EBP_BASE(reg, dststack);
            /*if (rgb == REG_NONE)
               {
                REG_NUMBER(state, reg) = NULL;
                reg = REG_NONE;
               }*/
        }
        else {
            /* save 'a' to 'dststack' and load the previous value of 'dststack'
               back into the register 'reg' */
            XCHG_REG_AND_EBP_BASE(reg, dststack);
            SET_RUNTIME_REG_TO(overridden, reg);
            REG_NUMBER(state, reg) = overridden;
            reg = REG_NONE;
        }
        /* Now 'a' is at 'dststack', but might still be in 'reg' too */
        a->source = RunTime_New1(dststack, reg, false, false);
        ORIGINAL_VALUE(dststack) = a; /* 'a' is now there */

        if (code > dm->code_limit) {
            /* oops, buffer overflow. Start a new buffer */
            code = data_new_buffer(code, dm);
        }
    }
    dm->code = code;
}

static MachineCode *
data_free_unused(MachineCode *code, struct dmove_s *dm, ValueArray *aa)
{
    /* decref any object that would be present in 'state' but not at all in
       the snapshot. Note that it is uncommon that this function actually
       finds any unused object at all. */
    int i = aa->count;
    while (i--) {
        Value *a = aa->items[i];
        if (a != NULL) {
            if (has_rtref(a->source)) {
                CompilerState *state = dm->state;
                MachineCode *saved_code;
                a->source = remove_rtref(a->source);

                saved_code = state->code;
                state->code = code;
                psyco_decref_rt(state, a);
                code = state->code;
                state->code = saved_code;

                if (code > dm->code_limit) {
                    /* oops, buffer overflow. Start a new buffer */
                    code = data_new_buffer(code, dm);
                }
            }
            if (a->array != NullArray) {
                code = data_free_unused(code, dm, a->array);
            }
        }
    }
    return code;
}

MachineCode *
psyco_unify(CompilerState *state, Match *lastmatch, CodeBufferObject **target)
{
    /* Update 'state' to match 'lastmatch', then jump to 'lastmatch'. */

    int i;
    struct dmove_s dm;
    MachineCode *code = state->code;
    MachineCode *backpointer;
    CodeBufferObject *target_codebuf = lastmatch->matching;
    int sdepth = get_stack_depth(&target_codebuf->snapshot);
    le_trace_unify(state, target_codebuf);
    extra_assert(lastmatch->diff ==
                 NullArray); /* unify with exact match only */
    psyco_assert_coherent(state);
    dm.usages_size = sdepth + sizeof(Value **);
    dm.usages = (char *)PyMem_MALLOC(dm.usages_size);
    if (dm.usages == NULL) {
        OUT_OF_MEMORY();
    }
    memset(dm.usages, 0, dm.usages_size); /* set to all NULL */
    memset(dm.copy_regs, 0, sizeof(dm.copy_regs));
    CompilerSnapshot_FindRuntimes(&target_codebuf->snapshot, &state->values,
                                  (find_runtime_func)&data_original_table,
                                  &dm);

    dm.state = state;
    dm.original_stack_depth = state->stack_depth;
    dm.code_origin = code;
    dm.code_limit = state->codelimit == NULL ? code : state->codelimit;
    dm.private_codebuf = NULL;

    if (sdepth > state->stack_depth) {
        /* more items in the target stack (uncommon case).
           Let the stack grow. */
        le_trace_begin_simple_code(code);
        STACK_CORRECTION(sdepth - state->stack_depth);
        le_trace_end_simple_code(code);
        state->stack_depth = sdepth;
    }

    /* update the stack */
    dm.code = code;
    CompilerSnapshot_FindRuntimes(&target_codebuf->snapshot, &state->values,
                                  (find_runtime_func)&data_update_stack, &dm);
    code = dm.code;

    /* decref any object that would be present in 'state' but not at all in
       the snapshot (data_update_stack() has removed the 'ref' tag of all
       Values it actually used from 'state') */
    code = data_free_unused(code, &dm, &state->values);

    /* update the registers (1): reg-to-reg moves and exchanges */
    for (i = 0; i < REG_TOTAL; i++) {
        Value *v = dm.copy_regs[i];
        if (v != NULL) {
            Register reg = RUNTIME_REG(v);
            if (reg != REG_NONE) {
                if (reg != i) {
                    /* Value v is in reg but needs to be in register i */
                    Value *v2 = REG_NUMBER(state, i);
                    if (v2 != NULL) {
                        /* Theres something in register i exchange and
                           update */
                        le_trace_begin_simple_code(code);
                        XCHG_R_R(reg, i);
                        REG_NUMBER(state, i) = v;
                        SET_RUNTIME_REG_TO(v, i);
                        REG_NUMBER(state, reg) = v2;
                        SET_RUNTIME_REG_TO(v2, reg);
                        le_trace_end_simple_code(code);
                    }
                    else {
                        /* Register i is free just move reg to i */
                        le_trace_begin_simple_code(code);
                        MOV_R_R(i, reg);
                        REG_NUMBER(state, reg) = NULL;
                        REG_NUMBER(state, i) = v;
                        SET_RUNTIME_REG_TO(v, i);
                        le_trace_end_simple_code(code);
                    }
                }
                dm.copy_regs[i] = NULL;
            }
        }
    }
    if (code > dm.code_limit) {
        /* start a new buffer if we wrote past the end */
        code = data_new_buffer(code, &dm);
    }
    /* update the registers (2): stack-to-register loads */
    for (i = 0; i < REG_TOTAL; i++) {
        Value *v = dm.copy_regs[i];
        if (v != NULL) {
            le_trace_begin_simple_code(code);
            RUNTIME_VALUE_FROM_STACK_TO_REG(v, i);
            le_trace_end_simple_code(code);
        }
    }

    /* done */
    le_trace_begin_simple_code(code);
    STACK_CORRECTION(sdepth - state->stack_depth);
    le_trace_end_simple_code(code);

    if (code > dm.code_limit) {
        /* start a new buffer if we wrote past the end */
        code = data_new_buffer(code, &dm);
    }
    backpointer = code;
    le_trace_begin_simple_code(code);
    JUMP_TO((MachineCode *)target_codebuf->codestart);
    le_trace_end_simple_code(code);

    /* start a new buffer if the last JUMP_TO overflowed,
       but not if we had no room at all in the first place. */
    if (code > dm.code_limit && state->codelimit != NULL) {
        /* the JMP instruction emitted by JUMP_TO() is not position-
           independent; we must emit it again at the new position */
        code = data_new_buffer(backpointer, &dm);
        le_trace_begin_simple_code(code);
        JUMP_TO((MachineCode *)target_codebuf->codestart);
        le_trace_end_simple_code(code);
        psyco_assert(code <= dm.code_limit);
    }

    PyMem_FREE(dm.usages);
    if (dm.private_codebuf == NULL) {
        Py_INCREF(target_codebuf); /* no new buffer created */
        *target = target_codebuf;
    }
    else {
        SHRINK_CODE_BUFFER(dm.private_codebuf, code, "unify");
        *target = dm.private_codebuf;
        /* add a jump from the original code buffer to the new one */
        code = state->code;
        le_trace_begin_simple_code(code);
        JUMP_TO((MachineCode *)dm.private_codebuf->codestart);
        le_trace_end_simple_code(code);
    }
    CompilerState_Delete(state);
    return code;
}
