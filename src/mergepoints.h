/***************************************************************/
/***                Tables of code merge points                ***/
/***************************************************************/

#ifndef _MERGEPOINTS_H
#define _MERGEPOINTS_H

#include "psyco.h"
#include "dispatcher.h"
#include <compile.h>

/* A merge point is a point reached by two or more control paths in
   the bytecode. They are a subset of the targets found by the standard
   module function dis.findlabels(). It may be a subset because some
   targets can only be reached by jumping from a single point, e.g. 'else:'.
   Such targets are not merge points.
*/
struct mergepoint_s {
    int bytecode_position;
    int blocks; /* blocks compiled from here (vcompiler.c, the cap) */
    /* the machine code those blocks wrote, in bytes, and the instructions
       of the code the merge point is in: the cap's budget (vcompiler.c) */
    long code_bytes;
    int code_instrs;
    int places; /* the most places a generator compiled into the loop
                   here can pause at, as the cap's multiple, or 0 */
    global_entries_t entries;
    /* 0, or 1 + the first block serial that makes dead virtual locals
       real here (dispatcher.c:psyco_make_dead_virtuals_real) */
    unsigned long real_from;
    /* the blocks compiled here when it reached its cap
       (vcompiler.c:mp_generalise) */
    int full_blocks;
    /* a backward jump's target */
    int loop_head;
    /* a back edge here was compiled as a loop, not a pass compiled
       straight (vcompiler.c:loop_unrolls) */
    bool loop_long;
    /* in a standin's code (ptypeobject.h), which the cap leaves alone */
    bool uncapped;
    /* bit i (i < 64): a block compiled here has local i as a compact
       block (vcompiler.c:mp_new_block, dispatcher.c:compact_joins_real) */
    uint64_t compact_locals;
    /* a block compiled here held a compact block elsewhere than as a
       local: on the stack, or inside another value, such as a generator
       compiled into the loop here keeps in its frame */
    bool compact_inner;
    /* the locals dead here (mergepoints.c:_find_dead_locals): 'ndead'
       ints in the report, 'dead_at' ints from this merge point; read each
       with psyco_dead_local */
    int dead_at, ndead;
};

PSY_INLINE const int *
mp_dead(mergepoint_t *mp, int *n)
{
    *n = mp->ndead;
    return (const int *)mp + mp->dead_at;
}

/* a dead local's entry (mp_dead): its index, and whether it may be bound
   on one path to the merge point and unbound on another */
PSY_INLINE int
psyco_dead_local(int item, bool *either)
{
    *either = item < 0;
    return item < 0 ? ~item : item;
}

/* 'bytecode_ptr' gives the position of the merge point in the bytecode.
   An array of mergepoint_t structures is sorted against this field.

   'entries' is a list of snapshots of the compiler states previously
   encountered at this point.
*/

/* The report of a code object: its merge points (cached), or NULL if it
   is never compiled, or out of memory */
EXTERNFN co_report_t *
psyco_get_merge_points(PyCodeObject *co);
/* the same where x->merge_points is NULL: analyses 'co' */
EXTERNFN co_report_t *
psyco_analyse_code(PyCodeObject *co, le_code_extra_t *x);
/* frees a report its record gave up (lejit.c:le_code_extra_free); NULL
   does nothing */
EXTERNFN void
psyco_report_free(co_report_t *report);
EXTERNFN int
psyco_is_fusable_generator(PyCodeObject *co);
EXTERNFN int
psyco_is_resumable_generator(PyCodeObject *co);
EXTERNFN int
psyco_handlers_only_pep479(PyCodeObject *co);
EXTERNFN int
psyco_handlers_only_implicit(PyCodeObject *co);
EXTERNFN int
psyco_handler_awaits(PyCodeObject *co, int handler);
EXTERNFN int
psyco_is_startable_coroutine(PyCodeObject *co);
EXTERNFN int
psyco_in_handler(PyCodeObject *co, int pos);
EXTERNFN int
psyco_handled_saved(PyCodeObject *co, int at);
/* the index among the free variables of '__class__', or -1 */
EXTERNFN int
psyco_class_cell(PyCodeObject *co);

/* Get a pointer to the first mergepoint_t structure in the array whose
   'bytecode_ptr' is >= position. */
EXTERNFN mergepoint_t *
psyco_next_merge_point(co_report_t *mergepoints, int position);

/* Get a pointer to the very first mergepoint_t structure in the array */
EXTERNFN mergepoint_t *
psyco_first_merge_point(co_report_t *mergepoints);

EXTERNFN co_report_t *
psyco_inline_merge_points(co_report_t *mergepoints);
/* The merge points of code 'co' inlined by the call at 'at' in the code
   whose view is 'parent': a copy for that call site, made when first
   asked for, its blocks and caps its own. For a body with a loop or a
   handler, inlined anywhere (pycompiler.c:pyc_data_build). */
EXTERNFN co_report_t *
psyco_site_merge_points(co_report_t *parent, int at, PyCodeObject *co);
/* for tests: the most blocks compiled at each merge point of 'co' (in
   order, into 'most') at the call sites in view 'v', at any depth, that
   inlined it */
EXTERNFN void
psyco_site_blocks(co_report_t *v, PyCodeObject *co, int *most);
/* the blocks an inlinable body's code can push, at most */
EXTERNFN int
psyco_inline_blocks(co_report_t *mergepoints);
/* how many places a generator compiled into its consumer's loop
   (mergepoints.c:inlinable_generator) can pause at: its yields, or 0 if
   more than tier 't' allows */
EXTERNFN int
psyco_inline_places(const le_tier_t *t, co_report_t *mergepoints);

/* Same as psyco_next_merge_point() but returns NULL if bytecode_ptr!=position
 */
EXTERNFN mergepoint_t *
psyco_exact_merge_point(co_report_t *mergepoints, int position);

#define MP_FLAGS_HAS_EXCEPT 1     /* the code block has an 'except' clause */
#define MP_FLAGS_HAS_FINALLY 2    /* the code block has a 'finally' clause */
#define MP_FLAGS_INLINABLE 4      /* psyco_inlinable, but for its size     */
#define MP_FLAGS_RESUMABLE 32     /* psyco_is_resumable_generator          */
#define MP_FLAGS_GEN_INLINABLE 64 /* mergepoints.c:inlinable_generator   */
#define MP_FLAGS_LOOPS 128        /* the code has a loop                  */

EXTERNFN int
psyco_mp_flags(co_report_t *mergepoints);
/* for tests: calls to the code are never inlined */
EXTERNFN void
psyco_mp_not_inlinable(co_report_t *mergepoints);
/* the weight of an inlinable body (MP_FLAGS_INLINABLE): its instructions
   that aren't light */
EXTERNFN int
psyco_inline_weight(co_report_t *mergepoints);
/* whether calls of the code may be inlined, or (gen) its generator
   compiled into its consumer's loop, under tier 't' (mergepoints.c) */
EXTERNFN bool
psyco_inlinable(const le_tier_t *t, co_report_t *mergepoints);
EXTERNFN bool
psyco_gen_inlinable(const le_tier_t *t, co_report_t *mergepoints);
/* a generator's flag, set once a type site in its code compiled into a
   for loop (psyfunc.c:psyco_gen_inline_next) has seen more than
   MEGAMORPHIC_MAX types: from then on its loops step it as a generator,
   so classes made per call don't each get compiled code that keeps them
   alive. Never cleared. */
EXTERNFN int *
psyco_fuse_stopped(co_report_t *mergepoints);
/* whether compiled code tests eval_breaker before the instruction at
   position (a byte offset) */
EXTERNFN int
psyco_breaker_check_at(co_report_t *mergepoints, int position);
/* whether ceval doesn't test eval_breaker before an instruction, but
   before the next one, as it goes on with DISPATCH(): op is the code unit
   ceval reads there, not the LeJIT opcode (bytecode.h) */
#define BREAKER_SKIPS(op) (le_op_flags(op) & LE_OPF_BREAKER_SKIPS)
#endif /* _MERGEPOINTS_H */
