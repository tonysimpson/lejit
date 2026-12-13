/***************************************************************/
/***          Structures used by the dispatcher part           ***/
/***************************************************************/

#ifndef _DISPATCHER_H
#define _DISPATCHER_H

#include "psyco.h"
#include "processor.h"
#include "codegen.h"

/* a frozen PsycoObject is a snapshot of an actual PsycoObject,
   capturing the state of the compiler in a form that can be used
   later to compare live states to it.
   The FrozenPsycoObject's secondary goal is to capture enough
   information to rebuild a "live" PsycoObject, close enough to
   the original to let the next few Python instructions produce
   exactly the same machine code as the original. See
   psyco_prepare_respawn(). Be careful, there are a lot of such
   snapshots around in memory; keep them as small as possible:
   the copy of the PsycoObject vlocals is compressed into a very
   compact pseudo-code. */

struct FrozenPsycoObject_s {
    union {
        int fz_stack_depth;
        struct respawn_s *respawning;
    } fz_stuff;
    Source *fz_vlocals_opc; /* compact pseudo-code copy */
    PROCESSOR_FROZENOBJECT_FIELDS
    short fz_respawned_cnt;
    /* a respawned block's: the return context its point stands for
       (returns.h), else -1 */
    short fz_respawn_value;
    int fz_next_instr; /* pr.next_instr, which fz_pyc_data leaves out */
    CodeBufferObject *fz_respawned_from;
    pyc_data_t *fz_pyc_data; /* partially allocated, and shared by the
                                snapshots with the same (dispatcher.c,
                                pyc_share) */
};

/* construction */
PSY_INLINE void
fpo_mark_new(FrozenPsycoObject *fpo)
{
    fpo->fz_respawned_cnt = 0;
    fpo->fz_respawn_value = -1;
    fpo->fz_respawned_from = NULL;
}
PSY_INLINE void
fpo_mark_unused(FrozenPsycoObject *fpo)
{
    fpo->fz_vlocals_opc = NULL;
    fpo->fz_pyc_data = NULL;
}
EXTERNFN void
fpo_build(FrozenPsycoObject *fpo, PsycoObject *po);
EXTERNFN void
fpo_release(FrozenPsycoObject *fpo);

/* 'aa' frozen as a snapshot's vlocals are: psyco_freeze_begin makes it,
   and psyco_freeze_end puts it in the memory of the piece that gets the
   code at 'code' (codemanager.h:psyco_code_piece), its constants held
   until that piece is freed; it is read as an array thawed from it
   (Python/frames.h:le_call_record_t) */
EXTERNFN void
psyco_freeze_begin(vinfo_array_t *aa);
EXTERNFN Source *
psyco_freeze_end(code_t *code);
/* the same in a new block of the heap, in *block, for the caller to free */
EXTERNFN Source *
psyco_freeze_end_heap(void **block);
EXTERNFN vinfo_array_t *
psyco_thaw(Source *frozen);

/* build a 'live' PsycoObject from frozen snapshot */
EXTERNFN PsycoObject *
fpo_unfreeze(FrozenPsycoObject *fpo);

/* A compiler state kept until run time reaches it: a coding pause's, or a
   promotion site's for each new value, with a variable in it ('fix', the
   promoted one). Most are never used, so a parked state stays live, about
   four times the size of its frozen form, until it is first used or
   PARK_LIVE_MAX newer ones are. It is frozen then; when used, the live
   one is compiled from, and the frozen one is kept for a compile that
   runs out of memory, or a promotion's next value. A frozen state has the
   fields a snapshot rebuilds or leaves out saved as they were, and 'fix'
   as the indices leading to it; unlike fpo_build, freezing keeps what is
   known of constants' classes, since the code compiled from it runs only
   after the checks before it. A state with a pending pseudo-exception, or
   whose 'fix' is too deep or under a constant, stays live. What only a
   live state uses and what only a frozen one does share their bytes;
   'live' says which is there.
   The first block compiled from a frozen state may take its frozen form
   as its snapshot (psyco_park_offer); the parked state then reads that
   snapshot, holding the block ('fz.fz_respawned_from'), with 'fix'
   constant in it, and puts back 'fix_was', its source when parked. */
#ifndef PARK_LIVE_MAX
#define PARK_LIVE_MAX 4096
#endif
#define FIXPATH_MAX 6
typedef struct parked_state_s {
    PsycoObject *live; /* the live state, or NULL once frozen or released */
    union {
        struct {
            vinfo_t *fix; /* in 'live' */
            struct parked_state_s *older,
                *newer; /* the live ones not frozen yet */
        };
        struct {
            FrozenPsycoObject fz; /* unused (fpo_mark_unused) once released */
            CodeBufferObject *respawn_proxy;
            co_report_t *merge_points;
            mergepoint_t *block_mp;
            unsigned long mp_serial;
            int respawn_cnt, stack_base, stack_level;
            short fixpath[FIXPATH_MAX]; /* ended by -1 if shorter */
            Source fix_was;
        };
    };
} parked_state_t;
/* parks 'po', which it takes; 'fix' may be NULL. 'ps' is zeroed */
EXTERNFN void
psyco_park(parked_state_t *ps, PsycoObject *po, vinfo_t *fix);
/* a state to compile from, and 'fix' in it. The parked one stays, for a
   compile that runs out of memory to start again from: a live one is
   returned and frozen in its place (or, if it can't be frozen, replaced by
   a copy), a frozen one is unfrozen afresh */
EXTERNFN PsycoObject *
psyco_unpark(parked_state_t *ps, vinfo_t **fix);
/* The next block made for 'po' at no merge point
   (codemanager.c:codebuf_new), unless 'po' is compared at a merge point
   first, takes the frozen form of 'ps' as its snapshot, with the fix in
   it, instead of building one. 'po' must be as psyco_unpark(ps) returned
   it but for the fix's new source and code emitted. NULL withdraws it. */
EXTERNFN void
psyco_park_offer(parked_state_t *ps, PsycoObject *po);
/* fills 'fpo', the snapshot of 'b', if it was offered for 'po' */
EXTERNFN bool
psyco_park_take(FrozenPsycoObject *fpo, PsycoObject *po, CodeBufferObject *b);
/* releases the parked state; it may be released again */
EXTERNFN void
psyco_park_release(parked_state_t *ps);
/* states parked live, held to PARK_LIVE_MAX, and frozen:
   lejit._core._stats()['parked'] */
EXTERNVAR long le_parked_live;
#if ALL_CHECKS
EXTERNVAR long psyco_stat_parked_frozen;
#endif

/* inspection */
PSY_INLINE int
get_stack_depth(FrozenPsycoObject *fpo)
{
    return fpo->fz_stuff.fz_stack_depth;
}

/* psyco_compatible():
   search in the given global_entries_t for a match to the live PsycoObject.
   Return NULL if no match is found, or a vcompatible_t structure otherwise.
   The returned 'diff' is an array of the 'vinfo_t*' of 'po' which are
   compile-time but should be un-promoted to run-time. In particular, the
   array is empty (==NullArray) if an exact match is found.

   The current implementation is not re-entrent. The returned vcompatible_t
   structure must be released by psyco_stabilize() or one of the psyco_unify
   functions below, before another call to psyco_compatible() can be made.
*/
typedef struct {
    CodeBufferObject *matching; /* best match */
    vinfo_array_t *diff;        /* array of differences */
} vcompatible_t;
EXTERNFN vcompatible_t *
psyco_compatible(PsycoObject *po, mergepoint_t *mp);
/* whether two snapshots are of the same state: the same values in the
   same places, shared alike */
EXTERNFN bool
psyco_same_snapshot(FrozenPsycoObject *a, FrozenPsycoObject *b);
#if ALL_CHECKS
/* merge-point matches that dropped unused facts
   (lejit._core._stats()['fact_drops']) */
EXTERNVAR long psyco_stat_fact_drops;
/* compact instances' layouts promoted (Objects/pobject.c:compact_layout;
   lejit._core._stats()['layout_promotions']) */
EXTERNVAR long psyco_stat_layout_promotions;
#endif
/* What psyco_compatible() can reject a snapshot by without reading it:
   for the first 63 vlocals, two bits each of what the item must be in a
   state that matches (b1:b0 = 00 anything, 01 run-time, 10 compile-time,
   11 virtual); in an inlined frame, a hash of the fixed constants
   LOC_INLINING starts with (its code object, position, serial, function,
   and its continuation's tail, step and step number; 0 if none), which a state
   that matches has the same, and the same two bits for the first 64 items of
   the parent frame after them. Made when a buffer is registered
   (codemanager.c), from the state its snapshot is taken of. */
typedef struct {
    unsigned long b1, b0; /* SUMMARY_REST in b0 */
} fz_summary_head_t;
typedef struct {
    fz_summary_head_t head;
    unsigned long inline_key;
    unsigned long p1, p0;
} fz_summary_t;
/* A state with no inlined frame has a summary whose rest after 'head' is
   0 and rejects nothing: most states. Their buffers keep 'head' alone
   (codemanager.h); the others have SUMMARY_REST in head.b0, and so has
   every state's summary. */
#define SUMMARY_REST (1UL << 63)
EXTERNFN bool
psyco_summary_short(vinfo_array_t *aa);
EXTERNFN void
psyco_summary_build(fz_summary_t *s, vinfo_array_t *aa);
EXTERNFN void
psyco_summary_build_short(fz_summary_head_t *s, vinfo_array_t *aa);

EXTERNFN void
psyco_stabilize(vcompatible_t *lastmatch);
EXTERNFN bool
psyco_forget_values(PsycoObject *po, global_entries_t *ge);
EXTERNFN bool
psyco_forget_counters(PsycoObject *po);
/* a block left 'ge', or 'ge' is freed: what psyco_forget_values kept
   about it is dropped */
EXTERNFN void
psyco_ge_changed(global_entries_t *ge);

/* no run-time value in the state is known to be non-negative any more;
   whether anything changed */
EXTERNFN bool
psyco_forget_signs(PsycoObject *po);
/* at a loop head's later block, a compact local's constant layout that a
   block compiled there doesn't share becomes run-time; whether anything
   changed */
EXTERNFN bool
psyco_forget_layouts(PsycoObject *po, global_entries_t *ge);
/* at a merge point, compact locals' layouts that differ from a block's
   there only in which slots are set joined (compact.h:le_layouts_join),
   and those deprecated moved to their class's current one */
EXTERNFN void
psyco_join_layouts(PsycoObject *po, mergepoint_t *mp);
#if LE_CODESTATS
EXTERNVAR int psyco_cs_align_rejects;
#endif

/*****************************************************************/
/***   "Global Entries"                                        ***/

/* global entry points for the compiler. One global entry point holds the
   blocks (CodeBufferObjects, with their copy of the compiler state)
   already compiled at this point, oldest first, each holding a reference,
   so that a later state can be compared with theirs: see
   psyco_compatible(). A block is listed as it is begun, but no other
   compile's compare finds it until the compile that made it ends (its
   'pending', codemanager.h), when it is published; 'published' counts
   those. Zeroed, it is empty. */
struct global_entries_s {
    CodeBufferObject **blocks; /* NULL until the first block */
    int nblocks, blockscap;
    long published;
    struct varies_s *varies; /* psyco_forget_values's, or NULL */
};

PSY_INLINE int
ge_count(global_entries_t *ge)
{
    return ge->nblocks;
}

PSY_INLINE CodeBufferObject **
ge_blocks(global_entries_t *ge)
{
    return ge->blocks;
}

/* register the block 'b' as the newest; -1 if out of memory */
PSY_INLINE int
ge_add(global_entries_t *ge, CodeBufferObject *b)
{
    if (le_grow(&ge->blocks, &ge->blockscap, ge->nblocks + 1, 2,
                sizeof *ge->blocks) < 0)
        return -1;
    Py_INCREF(b);
    ge->blocks[ge->nblocks++] = b;
    return 0;
}

/* take 'b' out, keeping the others' order; whether it was there */
PSY_INLINE bool
ge_remove(global_entries_t *ge, CodeBufferObject *b)
{
    int i;
    for (i = ge->nblocks; i--;)
        if (ge->blocks[i] == b) {
            ge->nblocks--;
            memmove(ge->blocks + i, ge->blocks + i + 1,
                    (ge->nblocks - i) * sizeof(CodeBufferObject *));
            Py_DECREF(b);
            return true;
        }
    return false;
}

PSY_INLINE void
ge_free(global_entries_t *ge)
{
    while (ge->nblocks > 0) {
        CodeBufferObject *b = ge->blocks[--ge->nblocks];
        Py_DECREF(b);
    }
    PyMem_Free(ge->blocks);
    ge->blocks = NULL;
    ge->blockscap = 0;
}

EXTERNFN void
psyco_forget_dead_vars(PsycoObject *po, mergepoint_t *mp, bool unfix);
EXTERNFN bool
psyco_make_dead_virtuals_real(PsycoObject *po, mergepoint_t *mp);

/*****************************************************************/
/***   Unification                                             ***/

/* Update 'po' to match 'lastmatch', then jump to 'lastmatch'.
   For the conversion we might have to emit some code.
   If po->code == NULL or there is not enough room between code and
   po->codelimit, a new code buffer is created. The new or target code
   buffer is returned in 'target', borrowed (its piece holds it).
   If po->code != NULL, the return value points at the end of the
   code that has been written there; otherwise, the return value is
   undefined (but not NULL).
   'po' and 'lastmatch' are released.
*/
EXTERNFN code_t *
psyco_unify(PsycoObject *po, vcompatible_t *lastmatch,
            CodeBufferObject **target);

/* Simplified interface to psyco_unify() without using a previously
   existing code buffer (i.e. 'po->code' is uninitialized). If needed,
   return a new buffer with the necessary code followed by a JMP to
   'lastmatch'. If no code is needed, just return 'lastmatch->matching'
   (borrowed).
*/
EXTERNFN CodeBufferObject *
psyco_unify_code(PsycoObject *po, vcompatible_t *lastmatch);

/* To "simplify" recursively a vinfo_array_t. The simplification done
   is to replace run-time values inside a sub-array of a non-virtual
   value with NULL, and to remove sub-arrays of constant-time values.
   We assume that these can still be reloaded later if necessary.
   Returns the number of run-time values left.
   This assumes that all 'tmp' marks are cleared in 'array'. */
EXTERNFN int
psyco_simplify_array(vinfo_array_t *array,
                     PsycoObject *po); /* 'po' may be NULL */

/* Emit the code to prepare for Psyco code calling Psyco code in
   a compiled function call */
PSY_INLINE bool
psyco_forking(PsycoObject *po, vinfo_array_t *array)
{
    /* Some virtual-time objects cannot remain virtualized across calls,
       because if the called function pulls them out of virtual-time,
       the caller will not know it.  This is unacceptable for
       mutable Python objects.  We hope it does not hurt in other cases,
       but could be defeated by the "is" operator. */
    return psyco_limit_nested_weight(po, array, NWI_FUNCALL,
                                     LE_TIER(po)->nested_weight);
}

/*****************************************************************/
/***   Promotion                                               ***/

/* Promotion of a run-time variable into a fixed compile-time one.
   Finish the code block with a jump to the dispatcher that
   promotes the run-time variable 'fix' to compile-time. This
   usually means the compiler will be called back again, at the
   given entry point.
   Note: Releases 'po'.
*/
EXTERNFN code_t *
psyco_finish_promotion(PsycoObject *po, vinfo_t *fix, int pflags);

/* Un-Promotion from non-fixed compile-time into run-time, or a compact
   block made real to join a real object (dispatcher.c:compact_joins_real).
   Note: this does not release 'po'. Un-promoting is easy and
   don't require encoding calls to the dispatcher.
*/
EXTERNFN void
psyco_unfix(PsycoObject *po, vinfo_t *vi);

/*****************************************************************/
/***   Respawning                                              ***/

/* internal use */
EXTERNFN void *
psyco_prepare_respawn_ex(PsycoObject *po, condition_code_t jmpcondition,
                         void *fn, size_t extrasize);
EXTERNFN bool
psyco_prepare_respawn(PsycoObject *po, condition_code_t jmpcondition);
EXTERNFN code_t *
psyco_do_respawn(void *arg, int extrasize);
EXTERNFN code_t *
psyco_dont_respawn(void *arg, int extrasize);
/* the end of the jump to the stub of the closure psyco_prepare_respawn_ex
   gave */
EXTERNFN code_t *
psyco_respawn_jump_end(void *arg, int extrasize);
EXTERNFN void
psyco_respawn_detected(PsycoObject *po);
/* a compile entered by a stub has its frame's state in 'po': the stub's
   call to the compiler gets its record (dispatcher.c:stub_frame_word) */
EXTERNFN void
le_stub_frame_made(PsycoObject *po);

/* A respawn value's flag: the code compiled after the call it reaches
   hands the frame to ceval at its next instruction (pycheader.h:
   handing_off), as a hand-off at that call asked (frames.c) */
#define LE_RESPAWN_HANDOFF 0x2000
/* another: the code compiled after the call it reaches is the holder
   switch's (pycheader.h: holders_switched), as a block the frame held
   across the call was made real meanwhile (Python/frames.c, "The holder
   switch") */
#define LE_RESPAWN_SWITCH 0x4000
/* the context a replay to a call to compiled code reached it for, the
   frame then handed to ceval at its next instruction where the replay is a
   hand-off's (LE_RESPAWN_HANDOFF) */
EXTERNFN int
psyco_respawn_context(PsycoObject *po);
/* Right after a C call with a record, 'r' (NULL in a replay): the point
   a replay to it reaches, whose code goes on in ceval from the next
   instruction. The point may be inside the code of one operation (a
   free's or a glue's call, x64/iencoding.h:CALL_RECORD_HERE): the code
   the replay wrote before it stays, for that code's jumps. */
EXTERNFN void
psyco_handoff_point(PsycoObject *po, le_call_record_t *r);
/* the code that goes on after the call of record 'r', which has
   cont_from (frames.h), returned to with context 'k' (a C call's: 0),
   compiled by a replay to the call; with 'flags' LE_RESPAWN_HANDOFF, it
   goes on in ceval from the next instruction, and with LE_RESPAWN_SWITCH
   it is the holder switch's */
EXTERNFN code_t *
psyco_replay_compile(le_call_record_t *r, long k, long flags);

#define detect_respawn_ex(po) (!++(po)->respawn_cnt)
PSY_INLINE bool
detect_respawn(PsycoObject *po)
{
    if (detect_respawn_ex(po)) {
        psyco_respawn_detected(po);
        return true;
    }
    else
        return false;
}
PSY_INLINE bool
is_respawning(PsycoObject *po)
{
    return po->respawn_cnt < 0;
}

/* the following powerful function stands for 'if the processor flag (cond) is
   set at run-time, then...'. Of course we do not know yet if this will be
   the case or not, but the macro takes care of preparing the required
   respawns if needed. 'cond' may be CC_ALWAYS_xxx or a real processor flag.
   runtime_condition_f() assumes the outcome is generally false,
   runtime_condition_t() assumes the outcome is generally true. */
PSY_INLINE bool
runtime_condition_f(PsycoObject *po, condition_code_t cond)
{
    extra_assert(cond != CC_ERROR);
    if (cond == CC_ALWAYS_FALSE)
        return false;
    if (cond == CC_ALWAYS_TRUE)
        return true;
    return psyco_prepare_respawn(po, cond);
}
PSY_INLINE bool
runtime_condition_t(PsycoObject *po, condition_code_t cond)
{
    extra_assert(cond != CC_ERROR);
    if (cond == CC_ALWAYS_TRUE)
        return true;
    if (cond == CC_ALWAYS_FALSE)
        return false;
    return !psyco_prepare_respawn(po, INVERT_CC(cond));
}
/* extreme care is needed when using the runtime_condition_x() functions:
   they must *always* get called in a sequence that doesn't depend on external
   factors that may change. If a call is in one branch on an if/else, for
   example, then you must make sure that the "if" condition cannot give a
   different result during later respawning: read such a condition through
   LE_LOG_READ. */

/* A compile-time read of state that may change between a block's compile
   and a replay of it (a dict's contents, a type's attributes): 'var', as
   read now, is logged with the block (CodeBufferObject.log) by its
   compile, and overwritten with the logged value in a replay, so that the
   replay decides as the compile did. Each block's reads are logged in
   order; a replay reads the log of each block of its chain in turn
   (do_respawn_body). 'witness' (checked builds only) stands for the
   state read, or is 0: a replay that finds it unchanged checks that the
   read gives the logged value again. */
#if ALL_CHECKS
EXTERNFN void
psyco_log_read(PsycoObject *po, void *var, size_t size, unsigned long witness);
#define LE_LOG_READ(po, var, witness) \
    psyco_log_read(po, &(var), sizeof(var), witness)
#else
EXTERNFN void
psyco_log_read(PsycoObject *po, void *var, size_t size);
#define LE_LOG_READ(po, var, witness) psyco_log_read(po, &(var), sizeof(var))
#endif

/* the following functions let you test at compile-time the fact that a
   value is 0 or not. Returns 0 or 1, or -1 in case of error.
   Uses integer_NON_NULL() and so accepts 'vi==NULL' and !!consumes a ref!!
   *Do not use* for values that might hold a reference to a PyObject;
   use object_non_null() in this case. */
EXTERNFN int
runtime_NON_NULL_f(PsycoObject *po, vinfo_t *vi);
EXTERNFN int
runtime_NON_NULL_t(PsycoObject *po, vinfo_t *vi);

#if ALL_CHECKS
/* the replay check (dispatcher.c) records where each respawn point was made:
   the outermost of these calls, as file and line */
EXTERNVAR _Thread_local const char *psyco_respawn_file;
EXTERNVAR _Thread_local int psyco_respawn_line;
#define LE_RESPAWN_SITE(call)                \
    ({                                       \
        const char *_f = psyco_respawn_file; \
        int _l = psyco_respawn_line;         \
        __typeof__(call) _r;                 \
        if (_f == NULL) {                    \
            psyco_respawn_file = __FILE__;   \
            psyco_respawn_line = __LINE__;   \
        }                                    \
        _r = (call);                         \
        psyco_respawn_file = _f;             \
        psyco_respawn_line = _l;             \
        _r;                                  \
    })
#define runtime_condition_f(po, c) LE_RESPAWN_SITE(runtime_condition_f(po, c))
#define runtime_condition_t(po, c) LE_RESPAWN_SITE(runtime_condition_t(po, c))
#define runtime_NON_NULL_f(po, v) LE_RESPAWN_SITE(runtime_NON_NULL_f(po, v))
#define runtime_NON_NULL_t(po, v) LE_RESPAWN_SITE(runtime_NON_NULL_t(po, v))
#endif

/* for codemanager.c, as a piece is freed: its release records run, and
   its constant slots die */
EXTERNFN void
psyco_piece_release_records(le_piece_t *o);
EXTERNFN void
psyco_const_forget(le_piece_t *o);
/* a compile was abandoned (codemanager.h, compile guards) */
EXTERNFN void
psyco_compile_abandoned(void);

#if ALL_CHECKS
EXTERNVAR long le_stat_stubs_apart;
#endif

#endif /* _DISPATCHER_H */
