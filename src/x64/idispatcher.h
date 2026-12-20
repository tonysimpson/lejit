/***************************************************************/
/***       Processor-specific routines for dispatcher.c        ***/
/***************************************************************/

#ifndef _IDISPATCHER_H
#define _IDISPATCHER_H

#include "../vcompiler.h"
#include "../codegen.h"
#include "iencoding.h"

/***************************************************************/
/***   Unification                                           ***/

/* idispatcher.c implements psyco_unify(),
   whose header is given in dispatcher.h.
   Conversely, dispatcher.c implements the following function
   which is declared here because it is really internal: */
typedef void (*find_runtime_func)(Value *a, RunTimeSource bsource,
                                  void *extra);
void CompilerSnapshot_FindRuntimes(CompilerSnapshot *snapshot, ValueArray *aa,
                                   find_runtime_func callback, void *extra);

/***************************************************************/
/***   Promotion                                             ***/

/* Define to 1 to emit a "compare/jump-if-equal" pair of instructions
   that checks for the most common case (actually the last seen one). */
#define PROMOTION_FAST_COMMON_CASE 1

#if PROMOTION_FAST_COMMON_CASE
/* for FIX_JUMP_IF_EQUAL() */
#define INTERNAL_PROMOTION_FIELDS MachineCode *jump_if_equal_code;
#else
#define INTERNAL_PROMOTION_FIELDS /* nothing */
#endif

struct ipromotion_s {
    INTERNAL_PROMOTION_FIELDS
    /* more stuff follows, this structure is only the head of what
       dispatch.c defines as RuntimePromotion */
};

#define UPDATABLE_JUMP_IF_EQUALS(reg, value, target)                          \
    do {                                                                      \
        MOV_R_UI(REG_TRANSIENT_1, value);                                     \
        CMP_R_R(reg, REG_TRANSIENT_1);                                        \
        JMP_CC_UI32(CC_E, (long)(target));                                    \
    } while (0)

static inline MachineCode *
fix_fast_common_case(void *fs, long value, MachineCode *codeptr)
{
#if PROMOTION_FAST_COMMON_CASE
#undef ONLY_UPDATING
#define ONLY_UPDATING 1
    MachineCode *code = ((struct ipromotion_s *)fs)->jump_if_equal_code;
    UPDATABLE_JUMP_IF_EQUALS(0, value, codeptr);
#undef ONLY_UPDATING
#define ONLY_UPDATING 0
#endif
    return codeptr;
}

static inline void *
ipromotion_finish(CompilerState *state, Value *fix, void *do_promotion,
                  size_t block_size)
{
    long xsource;
    struct ipromotion_s *fs;

#if PROMOTION_FAST_COMMON_CASE
    MachineCode *start_jump, *end_jump;
    BEGIN_CODE
    NEED_CC();
    RUNTIME_VALUE_IN_REG(fix);
    xsource = fix->source;
    start_jump = code;
    UPDATABLE_JUMP_IF_EQUALS(getreg(xsource), 0, code);
    end_jump = code;
#undef ONLY_UPDATING
#define ONLY_UPDATING 1
    code = start_jump;
    UPDATABLE_JUMP_IF_EQUALS(0, 0,
                             end_jump); /* rewrite with jump to end of jump */
#undef ONLY_UPDATING
#define ONLY_UPDATING 0
    END_CODE
#else
    xsource = fix->source;
#endif
    fs = (struct ipromotion_s *)psyco_call_code_builder(
        state, do_promotion, PROMOTION_FAST_COMMON_CASE, xsource, block_size);
#if PROMOTION_FAST_COMMON_CASE
    fs->jump_if_equal_code = start_jump;
#endif
    return fs;
}

/***************************************************************/
/***   Misc.                                                 ***/

static inline void *
conditional_jump_to(CompilerState *state, MachineCode *target,
                    Condition condition)
{
    BEGIN_CODE
    switch (condition) {
    case CC_ALWAYS_FALSE: /* never jumps */
        break;
    case CC_ALWAYS_TRUE:
        JUMP_TO(target); /* always jumps */
        break;
    default:
        FAR_COND_JUMP_TO(target, condition);
    }
    END_CODE
    return state->code;
}

static inline void
change_cond_jump_target(void *tag, MachineCode *newtarget)
{
    MachineCode *code = (MachineCode *)tag;
    /* safety check: do not write a JMP whose target is itself...
       would make an endless loop */
    psyco_assert(newtarget != code - 5 && newtarget != code - 6);
    CHANGE_JUMP_TO(newtarget);
}

static inline MachineCode *
resume_after_cond_jump(void *tag)
{
    return (MachineCode *)tag;
}

/* reserve a small buffer of code behind state->code in which conditional
   code can be stored.  See make_code_conditional(). */
static inline void *
setup_conditional_code_bounds(CompilerState *state,
                              CompilerState *branch_state, Condition condition)
{
    MachineCode *code2 = state->code + SIZE_OF_SHORT_CONDITIONAL_JUMP;
    branch_state->code = code2;
    branch_state->codelimit = code2 + RANGE_OF_SHORT_CONDITIONAL_JUMP;
    return NULL;
}

/* mark a small buffer reserved by setup_conditional_code_bounds() to be
   only executed if 'condition' holds. */
static inline void
make_code_conditional(CompilerState *state, MachineCode *codeend,
                      Condition condition, void *extra)
{
    MachineCode *target;
    MachineCode *code2 = state->code + SIZE_OF_SHORT_CONDITIONAL_JUMP;
    extra_assert(code2 <= codeend &&
                 codeend <= code2 + RANGE_OF_SHORT_CONDITIONAL_JUMP);
    BEGIN_CODE
    if (IS_A_SINGLE_JUMP(code2, codeend, target)) {
        FAR_COND_JUMP_TO(target,
                         condition); /* replace a jump with a cond jump */
    }
    else { /* other cases: write a short cond jump to skip the block if
              !condition */
        SHORT_COND_JUMP_TO(codeend, INVERT_CC(condition));
        code = codeend;
    }
    END_CODE
    /* record the known value of 'condition' in the 'state' (non-jump)
       branch */
    psyco_resolved_cc(state, INVERT_CC(condition));
}

#endif /* _IDISPATCHER_H */
