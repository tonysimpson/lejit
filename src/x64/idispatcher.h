/*
 * Code patching used by the dispatcher. conditional_jump_to emits a rel32 jump
 * and returns a tag; change_cond_jump_target later repoints it once the target
 * has been compiled (coding pauses, respawn). A promotion site starts with a
 * patchable 'CMP reg, [RIP+slot]; JE target' holding the first value seen
 * in its slot, and a chain of more out of line (below): a polymorphic inline
 * cache in front of the C dispatcher. All jumps are rel32; one whose target
 * is out of reach goes through a far jump (codemanager.c:psyco_code_far_jump).
 */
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
typedef void (*fz_find_fn)(vinfo_t *a, RunTimeSource bsource, void *extra);
EXTERNFN void
fz_find_runtimes(vinfo_array_t *aa, FrozenPsycoObject *fpo,
                 fz_find_fn callback, void *extra, bool clear);

/***************************************************************/
/***   Promotion                                             ***/

/* A site's inline cache holds one value, compared at the site. Every
   other value's code is a piece of its own, a case, which starts with its
   entry, a compare and a 'jne' to the next entry (PROMOTION_CASE_ENTRY):
   the chain. The site's 'jmp' after its inline compare, its link, goes to
   the first entry, each entry's 'jne' to the next, and the last to the
   site's miss path, or, once the site can compile no more values, to its
   megamorphic version. A value sent to the megamorphic version without
   code of its own gets a piece holding only its entry and a jump there.
   Values come and go only by repointing links, so nothing is written into
   a piece after its compile has ended but patched jumps and slots. The
   chain holds up to PROMOTION_CHAIN_MAX values; with it full, a new value
   replaces one that goes to the megamorphic version, or else the last
   one; at the cut-off the cache is refilled with the site's values
   (dispatcher.c:promotion_cache_add, promotion_cache_fallback). Code is
   only patched from the C dispatcher, which the trampoline entered from
   this site's miss path; it returns through 'jmp rax' to a target, never
   back into the bytes it changed. */
#define PROMOTION_CHAIN_MAX 4   /* MEGAMORPHIC_MAX - 1 */
#define PROMOTION_ENTRY_SIZE 19 /* mov r10, imm64; cmp; je rel32 */
/* the site's own entry: 'cmp reg, [rip+slot]; je rel32' with the value in
   a slot of its own (dispatcher.c:psyco_promotion_slot), or the movabs
   form where no slot is in reach */
#define PROMOTION_SLOT_ENTRY_SIZE 13
EXTERNFN code_t *
psyco_promotion_slot(code_t *at);
#define IS_SLOT_ENTRY(code) ((code)[1] == 0x3B) /* after its REX */
#define ENTRY_SIZE(code) \
    (IS_SLOT_ENTRY(code) ? PROMOTION_SLOT_ENTRY_SIZE : PROMOTION_ENTRY_SIZE)
#define SLOT_OF_ENTRY(code) ((long *)((code) + 7 + *(int32_t *)((code) + 3)))

#define INTERNAL_PROMOTION_FIELDS                                    \
    code_t *jump_if_equal_code; /* the inline entry */               \
    code_t *miss;               /* the miss path, after the link */  \
    unsigned char reg;          /* the register compared */          \
    unsigned char ncached;      /* values inline and in the chain */ \
    code_t *fallback;           /* NULL, or where the chain ends */

struct ipromotion_s {
    INTERNAL_PROMOTION_FIELDS
    /* more stuff follows, this structure is only the head of what
       dispatch.c defines as rt_promotion_t */
};

#define UPDATABLE_JUMP_IF_EQUALS(rg, value, target) \
    do {                                            \
        MOV_R_UI(REG_TRANSIENT_1, value);           \
        CMP_R_R(rg, REG_TRANSIENT_1);               \
        JMP_CC_UI32(CC_E, (long)(target));          \
    } while (0)

/* A case's entry at 'code', comparing register 'rg' with 'value' and
   going to 'next' if they differ, where its case's code follows: the
   value in a constant slot in reach, else in an imm64. Ends at the end of
   its jne's rel32. */
#define PROMOTION_CASE_ENTRY(rg, value, next)                  \
    do {                                                       \
        code_t *_slot = psyco_const_slot(code, (long)(value)); \
        if (_slot != NULL) {                                   \
            CMP_R_RIP(rg, (long)_slot - ((long)code + 7));     \
        }                                                      \
        else {                                                 \
            MOV_R_UI(REG_TRANSIENT_1, (long)(value));          \
            CMP_R_R(rg, REG_TRANSIENT_1);                      \
        }                                                      \
        JMP_CC_UI32(CC_NE, (long)(next));                      \
    } while (0)

/* read back the inline entry. The target is
   where the je ends up: past the far jump it goes through when the target
   is out of its reach (codemanager.c:psyco_code_far_jump), which a copy of
   the entry elsewhere may not reach, and which isn't the code compared
   with the megamorphic version (dispatcher.c:promotion_cache_add). */
PSY_INLINE void
ipromotion_read_entry(code_t *code, long *value, code_t **target)
{
    code_t *t = code + ENTRY_SIZE(code) +
                *(dword_t *)(code + ENTRY_SIZE(code) - 4); /* je rel32 */
    /* jmp [rip], as x64/iprocessor.c:psyco_write_far_jump writes it */
    while (t[0] == 0xFF && t[1] == 0x25 && *(dword_t *)(t + 2) == 0)
        t = *(code_t **)(t + 6);
    /* the slot, or REX, B8+r, imm64 */
    *value = IS_SLOT_ENTRY(code) ? *SLOT_OF_ENTRY(code) : *(long *)(code + 2);
    *target = t;
}

/* repoint the inline entry at 'code' */
PSY_INLINE void
ipromotion_update_entry(code_t *code, long value, code_t *target)
{
    if (IS_SLOT_ENTRY(code))
        le_patch_word(SLOT_OF_ENTRY(code), value);
    else
        le_patch_word((long *)(code + 2), value); /* REX, B8+r, imm64 */
    le_patch_rel32(code + ENTRY_SIZE(code), target);
}

/***************************************************************/
/***   Stubs                                                 ***/

/* A stub is 15 bytes: 'mov r11, record; jmp psyco_stub_trampoline'
   (iprocessor.c). The record's first word is the C function to run,
   code_t *fn(void *closure), with the closure just after it.
   psyco_write_stub writes one at 'code' and returns its end. */
#define STUB_SIZE_MAX 15
EXTERNFN code_t *
psyco_write_stub(code_t *code, void *record);
EXTERNFN code_t *
psyco_stub_enter(void *record, long value); /* dispatcher.c */
/* dispatcher.c: a stub that calls 'fn' with a new closure of 'size' bytes,
   where po jumps to it, which walks see as a call in po's frame
   (psyco_stub_record); returns the closure and sets *stub to the code to
   jump to. The record
   lives as long as the current piece (codemanager.h); one that holds
   something gets a release function (psyco_stub_set_release), called with
   the closure when the piece dies, which must do nothing for what the stub
   has used up by then. psyco_new_stub_at writes the stub at *at instead of
   at the end of the extent, and advances *at past it. */
EXTERNFN void *
psyco_new_stub(PsycoObject *po, void *fn, size_t size, code_t **stub);
EXTERNFN void *
psyco_new_stub_at(PsycoObject *po, void *fn, size_t size, code_t **at);
EXTERNFN void
psyco_stub_set_release(void *closure, void (*fn)(void *));

/* A respawn's stub is 'lea r11, [rip+5]; jmp psyco_respawn_trampoline'
   (iprocessor.c), with its record just after it, which psyco_respawn_enter
   (dispatcher.c) is given; not a 'call', which would leave the CPU's
   return-address predictor a call it never returns from.
   psyco_write_respawn_stub writes one at 'code' and returns its end, the
   record's address. */
#define RESPAWN_STUB_SIZE 12
EXTERNFN code_t *
psyco_write_respawn_stub(code_t *code);
EXTERNFN code_t *
psyco_respawn_enter(code_t *record); /* dispatcher.c */

/* A promotion site: the inline cache, its link, then on a miss
   'mov rsi, reg; mov r11, record; jmp psyco_stub_trampoline', which calls
   do_promotion(fs, value) (36 bytes in all, 42 with no slot in reach).
   The value is always in a register here; the trampoline leaves RSI
   alone. The record holds the rt_promotion_t, whose head is ipromotion_s,
   and lives as long as its piece: the site is entered again for every
   value the cache doesn't hold. */
PSY_INLINE void *
ipromotion_finish(PsycoObject *po, vinfo_t *fix, void *do_promotion,
                  size_t block_size)
{
    struct ipromotion_s *fs;
    code_t *start_jump, *end_jump, *slot, *miss;
    BEGIN_CODE
    NEED_CC();
    RTVINFO_IN_REG(fix);
    start_jump = code;
    if (po->respawn_cnt >= 0 && (slot = psyco_promotion_slot(code)) != NULL) {
        CMP_R_RIP(getreg(fix->source), (long)slot - ((long)code + 7));
        JMP_CC_UI32(CC_E, code);
    }
    else {
        UPDATABLE_JUMP_IF_EQUALS(getreg(fix->source), 0, code);
    }
    end_jump = code;
    miss = code + SIZE_OF_FAR_JUMP;
    JUMP_TO(miss); /* the link, to the miss path */
    ipromotion_update_entry(start_jump, 0, end_jump); /* jump to the link */
    MOV_R_R(REG_X64_RSI, getreg(fix->source));
    fs = (struct ipromotion_s *)psyco_new_stub_at(po, do_promotion, block_size,
                                                  &code);
    END_CODE
    fs->jump_if_equal_code = start_jump;
    LE_RELOC_SLOT(&fs->jump_if_equal_code);
    fs->miss = miss;
    LE_RELOC_SLOT(&fs->miss);
    fs->reg = getreg(fix->source);
    fs->ncached = 0;
    fs->fallback = NULL;
    return fs;
}

/***************************************************************/
/***   Misc.                                                 ***/

/* the tag is the end of the jump: END_CODE may go on in a new extent, so
   po->code afterwards is not */
PSY_INLINE void *
conditional_jump_to(PsycoObject *po, code_t *target,
                    condition_code_t condition)
{
    code_t *jump_end;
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
    jump_end = code;
    END_CODE
    return jump_end;
}

PSY_INLINE void
change_cond_jump_target(void *tag, code_t *newtarget)
{
    code_t *code = (code_t *)tag;
    /* safety check: do not write a JMP whose target is itself...
       would make an endless loop */
    psyco_assert(newtarget != code - 5 && newtarget != code - 6);
    le_patch_rel32(code, newtarget);
}

PSY_INLINE code_t *
resume_after_cond_jump(void *tag)
{
    return (code_t *)tag;
}

/* reserve a small buffer of code behind po->code in which conditional
   code can be stored.  See make_code_conditional(). */
PSY_INLINE void *
setup_conditional_code_bounds(PsycoObject *po, PsycoObject *po2,
                              condition_code_t condition)
{
    code_t *code2 = po->code + SIZE_OF_SHORT_CONDITIONAL_JUMP;
    po2->code = code2;
    po2->codelimit = code2 + RANGE_OF_SHORT_CONDITIONAL_JUMP;
    return NULL;
}

/* mark a small buffer reserved by setup_conditional_code_bounds() to be
   only executed if 'condition' holds. */
PSY_INLINE void
make_code_conditional(PsycoObject *po, code_t *codeend,
                      condition_code_t condition, void *extra)
{
    code_t *target;
    code_t *code2 = po->code + SIZE_OF_SHORT_CONDITIONAL_JUMP;
    extra_assert(code2 <= codeend &&
                 codeend <= code2 + RANGE_OF_SHORT_CONDITIONAL_JUMP);
    BEGIN_CODE
    if (IS_A_SINGLE_JUMP(code2, codeend, target))
        FAR_COND_JUMP_TO(target,
                         condition); /* replace a jump with a cond jump */
    else { /* other cases: write a short cond jump to skip the block if
              !condition */
        SHORT_COND_JUMP_TO(codeend, INVERT_CC(condition));
        code = codeend;
    }
    END_CODE
    /* record the known value of 'condition' in the 'po' (non-jump) branch */
    psyco_resolved_cc(po, INVERT_CC(condition));
}

#endif /* _IDISPATCHER_H */
