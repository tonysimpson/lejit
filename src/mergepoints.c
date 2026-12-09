/*
 * LeJIT's replacement for Psyco's merge-point analysis. It has three jobs:
 *  1. It is the opcode whitelist. A code object containing any opcode not
 *     handled in the switch gets no report and is never compiled.
 *  2. It marks merge points: bytecode positions where the state is compared
 *     with already-compiled code, and where a new code buffer (and the
 *     snapshot a respawn replays from) starts. As upstream, they go only
 *     where control flow needs them: the start, every position
 *     entered from two or more places, every backward-jump target (loop
 *     heads), every exception or finally handler, and at least every
 *     MAX_MP_DISTANCE instructions so that respawn replays stay short.
 *     Entries are counted per instruction from its successors; an
 *     instruction with EXTENDED_ARG prefixes counts as one, starting at
 *     the first prefix. Placement only affects how much code is compiled
 *     and shared: any instruction boundary may be a merge point.
 *  3. Liveness of locals (as upstream's FULL_CONTROL_FLOW): at each merge
 *     point, the locals never read again are listed (mp_dead), and
 *     psyco_forget_dead_vars puts them in one form before the state is
 *     compared, so states differing only in them share code; with each
 *     goes whether it may be bound on one path there and unbound on
 *     another, from a forward pass over the same successors. Their values
 *     stay, as CPython's frame keeps them. Successors are
 *     those of 2, made conservative where 3.7 bytecode doesn't say: an
 *     instruction may reach the handler of every SETUP_EXCEPT/FINALLY/WITH
 *     whose body contains it (the compiler lays the body out between the
 *     SETUP and its handler) or of every exception table entry whose range
 *     contains it, BREAK_LOOP every loop exit, END_FINALLY those
 *     and every CONTINUE_LOOP target.
 */
#include "mergepoints.h"
#include <Python.h>
#include "Python/pycinternal.h"
#include "bytecode.h"
#include "vcompiler.h"
#include "codemanager.h"
#include "Python/pycompiler.h"
#include "Objects/ptypeobject.h"

/* What the rest of LeJIT holds of a report: one of its views, all its
   merge points, none (psyco_inline_merge_points), or a copy of them for a
   call site that inlines the code (psyco_site_merge_points) */
struct co_report_s {
    struct report_s *report;
    mergepoint_t *first;  /* psyco_first_merge_point */
    struct site_s *sites; /* the call sites in this view's code that
                             inlined a body with merge points of its own */
};

/* A call site's copy of the merge points of the code it inlined: blocks,
   caps and snapshots of its own, which a call of that code from anywhere
   else doesn't share. Owned by the view of the code that inlined it, and
   so by the outermost code's report, freed with it. */
typedef struct site_s {
    struct site_s *next; /* the parent view's next site */
    int at;              /* where the call is, in the parent's code */
    long serial;         /* the inlined code's le_code_extra serial */
    co_report_t view;
    /* then the merge points, their sentinel and their dead locals */
    mergepoint_t mergepoints[1];
} site_t;

/* the loop heads a generator compiled into its consumer's loop can have
   (inlinable_generator); one with more is not compiled in */
#define INLINE_PAUSE_HEADS 16

typedef struct report_s {
    co_report_t whole;       /* every merge point: the code's own */
    co_report_t inline_view; /* psyco_inline_merge_points */
    int flags;
    int inline_weight; /* psyco_inline_weight */
    int loop_blocks;   /* psyco_inline_loop_blocks */
    int fuse_stopped;  /* psyco_fuse_stopped */
    Py_ssize_t mergepoint_count;
    Py_ssize_t unit_count; /* code units in the bytecode */
    /* one per code unit: compiled code tests eval_breaker before that
       instruction. Allocated after the merge points. */
    unsigned char *breaker_checks;
    /* psyco_inline_pause_head: the loop heads where a step of a generator
       compiled into its consumer's loop ends, and where it pauses there */
    int inline_heads, inline_places;
    struct {
        int head, place;
        bool push; /* the value sent is pushed at a pause there */
    } inline_pauses[INLINE_PAUSE_HEADS];
    /*
    NULL terminated.
    on allocation we extend this array to count(mergepoints) + 1.
    */
    mergepoint_t mergepoints[1];
} report_t;

/* the blocks listed at the merge points of view 'v' and of the call sites
   in it, and those sites, go */
static void
entries_free(co_report_t *v)
{
    mergepoint_t *mp;
    site_t *site, *next;
    for (mp = v->first; mp->bytecode_position >= 0; mp++) {
        global_entries_t *ge = &mp->entries;
        int k;
        psyco_ge_changed(ge);
        /* a block's piece may live on */
        for (k = 0; k < ge->nblocks; k++) ge->blocks[k]->ge = NULL;
        ge_free(ge);
    }
    for (site = v->sites; site != NULL; site = next) {
        next = site->next;
        entries_free(&site->view);
        PyMem_Free(site);
    }
}

DEFINEFN void
psyco_report_free(co_report_t *whole)
{
    report_t *report;
    if (whole == NULL)
        return;
    report = whole->report;
    entries_free(whole);
    PyMem_Free(report);
}

#define _ENTER_INC(loc)             \
    do {                            \
        if (entry_count[loc] < 8) { \
            entry_count[loc]++;     \
        }                           \
    } while (0)

#define ENTER_NEXT()           \
    do {                       \
        _ENTER_INC(next_unit); \
    } while (0)

/* a jump target, in code units, checked to be in the code (where it starts
   an instruction is checked once all are known: JUMP_TARGET_CHECK) */
#define JUMP_TARGET(target)                        \
    ({                                             \
        Py_ssize_t _j = (target);                  \
        if (_j < 0 || _j >= entry_count_len - 1) { \
            bad_jump = 1;                          \
            _j = 0;                                \
        }                                          \
        is_target[_j] = 1;                         \
        _j;                                        \
    })

/* target: in code units. A backward jump is to a loop head: always a merge
   point, or compilation would unroll the loop. Where backward jumps have
   opcodes of their own, ceval tests eval_breaker at the jump (but not at
   JUMP_BACKWARD_NO_INTERRUPT), so compiled code tests before it; else at
   the loop head */
#define ENTER_JUMP_TO(target)                              \
    do {                                                   \
        Py_ssize_t _t = JUMP_TARGET(target);               \
        if (_t <= entry_count_index) {                     \
            entry_count[_t] = 8;                           \
            is_loop_head[_t] = 1;                          \
            if (!LE_IS_JBACK(in.raw))                      \
                BREAKER_CHECK(_t);                         \
            else if (opcode != JUMP_BACKWARD_NO_INTERRUPT) \
                breaker_check[entry_count_index] = 1;      \
        }                                                  \
        else                                               \
            _ENTER_INC(_t);                                \
    } while (0)

/* the current instruction's jump target, in code units */
#define TARGET_UNIT() (in.target / LE_UNIT)

#define MAX_MP_DISTANCE 170

/* the compiler copies a frame's locals and stack at each merge point it
   keeps, so code with more than this many of them runs it out of memory
   (a namedtuple of thousands of fields) and stays in ceval */
#define MAX_FRAME_VALUES 1000

/* inlining: no handler, and at most this many instructions that are not
   "light" (produce little or no code). A global read may be inlined. */
#define INLINE_MAXIMUM_WEIGHT 16
/* An inlined body with no loop has no merge points
   (psyco_inline_merge_points): each path through it is compiled on its
   own, past its joins and on into its caller up to the caller's next
   merge point. Such a body whose paths outnumber its exits (returns and
   raises) by more than this isn't inlined: each path beyond the first to
   reach an exit is one more copy of the code after a join, and of the
   caller's code after the call. A body with a loop has its merge points,
   copied for each call site (psyco_site_merge_points). */
#define INLINE_MAXIMUM_COPIES 4
/* the most places a generator compiled into its consumer's loop can pause
   at. The consumer's loop is compiled once for each, so the compile grows
   faster than the places, while a heavier body still compiles cheaper
   than stepping it. Above this, the compile costs more than the steps it
   saves on the few items a generator usually yields. */
#define INLINE_MAXIMUM_PLACES 4
#define IS_LIGHT_INSTR(op) (le_op_flags(op) & LE_OPF_LIGHT)

/* ceval tests eval_breaker before every instruction it reaches through
   DISPATCH(): after most opcodes, and at a frame's start. Compiled code
   tests it at every backward jump (ENTER_JUMP_TO), after calls (below), at
   a block's handler, and LeCode_Run or a direct caller at the start;
   before one of BREAKER_SKIPS, the test is before the next instruction
   instead. */
#define BREAKER_CHECK(unit)              \
    do {                                 \
        int _p = (int)(unit) * LE_UNIT;  \
        if (BREAKER_SKIPS(le_op(c, _p))) \
            _p = le_after(c, _p);        \
        breaker_check[_p / LE_UNIT] = 1; \
    } while (0)

#define MP_HERE()                           \
    do {                                    \
        entry_count[entry_count_index] = 8; \
    } while (0)

/* one bit per local */
#define LIVE_WORDS(nlocals) (((nlocals) + 63) / 64)
#define LIVE_TEST(set, i) (((set)[(i) / 64] >> ((i) % 64)) & 1)

/* dst |= src: whether dst grew */
static inline __attribute__((always_inline)) int
_live_union(uint64_t *dst, const uint64_t *src, int words)
{
    int i, changed = 0;
    for (i = 0; i < words; i++) {
        uint64_t v = dst[i] | src[i];
        changed |= v != dst[i];
        dst[i] = v;
    }
    return changed;
}

DEFINEFN int
psyco_class_cell(PyCodeObject *co)
{
    Py_ssize_t fv;
    for (fv = 0; fv < le_code_nfrees(co); fv++)
        if (PyUnicode_CompareWithASCIIString(le_code_free_name(co, fv),
                                             "__class__") == 0)
            return (int)fv;
    return -1;
}

/* a read (load) or write of local in a set of live locals, going backward */
static inline __attribute__((always_inline)) void
_live_access(uint64_t *set, int local, int load, int nlocals)
{
    if (local >= nlocals)
        return;
    if (load)
        set[local / 64] |= (uint64_t)1 << (local % 64);
    else
        set[local / 64] &= ~((uint64_t)1 << (local % 64));
}

/* set, the live locals after one instruction, becomes those before it:
   uses | (set - defs) */
static inline __attribute__((always_inline)) void
_live_step(uint64_t *set, int o, int a, int nlocals)
{
    if ((o == STORE_FAST || o == DELETE_FAST || o == LOAD_FAST_AND_CLEAR) &&
        a < nlocals)
        set[a / 64] &= ~((uint64_t)1 << (a % 64));
    if ((o == LOAD_FAST || o == DELETE_FAST || o == LOAD_FAST_CHECK ||
         o == LOAD_FAST_AND_CLEAR) &&
        a < nlocals)
        set[a / 64] |= (uint64_t)1 << (a % 64);
    /* two locals, the first in the high four bits: the second's access
       first, going backward */
    if (o == LOAD_FAST_LOAD_FAST || o == STORE_FAST_LOAD_FAST ||
        o == STORE_FAST_STORE_FAST) {
        _live_access(set, a & 15, o != STORE_FAST_STORE_FAST, nlocals);
        _live_access(set, a >> 4, o == LOAD_FAST_LOAD_FAST, nlocals);
    }
}

/* a store (bind) or a delete (unbind) of local in the sets of locals that
   may be bound and that may be unbound, going forward */
static inline __attribute__((always_inline)) void
_bound_access(uint64_t *bound, uint64_t *unbound, int local, int bind,
              int nlocals)
{
    uint64_t bit = (uint64_t)1 << (local % 64);
    if (local >= nlocals)
        return;
    if (bind) {
        bound[local / 64] |= bit;
        unbound[local / 64] &= ~bit;
    }
    else {
        bound[local / 64] &= ~bit;
        unbound[local / 64] |= bit;
    }
}

/* the sets before one instruction become those after it */
static inline __attribute__((always_inline)) void
_bound_step(uint64_t *bound, uint64_t *unbound, int o, int a, int nlocals)
{
    if (o == STORE_FAST)
        _bound_access(bound, unbound, a, 1, nlocals);
    else if (o == DELETE_FAST || o == LOAD_FAST_AND_CLEAR)
        _bound_access(bound, unbound, a, 0, nlocals);
    else if (o == STORE_FAST_LOAD_FAST)
        _bound_access(bound, unbound, a >> 4, 1, nlocals);
    else if (o == STORE_FAST_STORE_FAST) {
        _bound_access(bound, unbound, a >> 4, 1, nlocals);
        _bound_access(bound, unbound, a & 15, 1, nlocals);
    }
}

/* the dataflow runs over basic blocks: a block starts at the code's start,
   at a merge point, at a successor other than the next instruction, after
   an instruction with any other successor, and where the set of try
   ranges containing the instruction changes. Each instruction's effect on
   a set either sets, clears or keeps each bit, so a block's effect is
   g | (x & p), with g its effect on no bits and p on all bits. */
typedef struct {
    int first, last; /* its first and last instructions, in df_t.ins */
    int handlers_at; /* its handlers: blocks in df_t.handlers from here */
    int nhandlers;
} df_block_t;

typedef struct {
    const int *op, *arg, *nxt; /* per code unit */
    const int *ins;            /* each instruction's code unit, in order */
    const int *block_of;       /* per code unit: the block it starts, or -1 */
    df_block_t *blocks;
    int nblocks;
    const int *handlers;
    const int *break_to, *exit_to; /* code units */
    int nbreak, nexit;
    int words;
} df_t;

/* VISIT(successor) for each block after block b's last instruction, other
   than its handlers; -1 for the code's end */
#define DF_FOR_SUCCESSORS(df, b, VISIT)                                      \
    do {                                                                     \
        int _u = (df)->ins[(df)->blocks[b].last], _o = (df)->op[_u], _k, _f; \
        _f = le_op_flags(_o);                                                \
        if (_o == BREAK_LOOP)                                                \
            for (_k = 0; _k < (df)->nbreak; _k++)                            \
                VISIT((df)->block_of[(df)->break_to[_k]]);                   \
        else if (_o == END_FINALLY) {                                        \
            for (_k = 0; _k < (df)->nexit; _k++)                             \
                VISIT((df)->block_of[(df)->exit_to[_k]]);                    \
            VISIT((df)->block_of[(df)->nxt[_u]]);                            \
        }                                                                    \
        /* its return, by END_FINALLY, is an exit_to */                      \
        else if (_o == CALL_FINALLY)                                         \
            VISIT((df)->block_of[(df)->arg[_u]]);                            \
        else if (!(_f & LE_OPF_STOPS)) {                                     \
            if (_f & (LE_OPF_JUMPS | LE_OPF_BRANCHES))                       \
                VISIT((df)->block_of[(df)->arg[_u]]);                        \
            if (!(_f & LE_OPF_JUMPS))                                        \
                VISIT((df)->block_of[(df)->nxt[_u]]);                        \
        }                                                                    \
    } while (0)

/* the live locals at each block's start, to a fixed point. A handler's
   live locals are live after every instruction of its body. */
static void
_live_blocks(const df_t *df, const uint64_t *g, const uint64_t *p,
             uint64_t *live, uint64_t *tmp, uint64_t *from_handlers,
             int nlocals)
{
    int words = df->words, changed;
    do {
        int b;
        changed = 0;
        for (b = df->nblocks - 1; b >= 0; b--) {
            const df_block_t *blk = &df->blocks[b];
            int i, k;
            memset(tmp, 0, words * sizeof(uint64_t));
#define LIVE_FROM(s)                                                \
    do {                                                            \
        int _s = (s);                                               \
        if (_s >= 0)                                                \
            _live_union(tmp, live + (Py_ssize_t)_s * words, words); \
    } while (0)
            DF_FOR_SUCCESSORS(df, b, LIVE_FROM);
#undef LIVE_FROM
            for (i = 0; i < words; i++)
                tmp[i] = g[(Py_ssize_t)b * words + i] |
                         (tmp[i] & p[(Py_ssize_t)b * words + i]);
            if (blk->nhandlers > 0) {
                /* what its handlers need after any of its instructions:
   after its first, through that one's effect alone, as
   what later ones read is in g already and what they
   store only clears more */
                memset(from_handlers, 0, words * sizeof(uint64_t));
                for (k = 0; k < blk->nhandlers; k++)
                    _live_union(
                        from_handlers,
                        live + (Py_ssize_t)df->handlers[blk->handlers_at + k] *
                                   words,
                        words);
                _live_step(from_handlers, df->op[df->ins[blk->first]],
                           df->arg[df->ins[blk->first]], nlocals);
                _live_union(tmp, from_handlers, words);
            }
            changed |= _live_union(live + (Py_ssize_t)b * words, tmp, words);
        }
    } while (changed);
}

/* the locals that may be bound and that may be unbound at each block's
   start, to a fixed point, block 0's set already from the arguments.
   g and p are a block's effects on the two sets, each 2 * words per block;
   before[b] what the block's instructions after its first may add to the
   sets they start with. A handler gets the sets before each instruction
   of its body: no instruction raises after it binds or unbinds a local. */
static void
_bound_blocks(const df_t *df, const uint64_t *g, const uint64_t *p,
              const uint64_t *before, uint64_t *sets, uint64_t *tmp)
{
    int changed, two = 2 * df->words;
    do {
        int b;
        changed = 0;
        for (b = 0; b < df->nblocks; b++) {
            const df_block_t *blk = &df->blocks[b];
            const uint64_t *in = sets + (Py_ssize_t)b * two;
            int i, k;
#define BOUND_TO(s)                                                        \
    do {                                                                   \
        int _s = (s);                                                      \
        if (_s >= 0)                                                       \
            changed |= _live_union(sets + (Py_ssize_t)_s * two, tmp, two); \
    } while (0)
            if (blk->nhandlers > 0) {
                for (i = 0; i < two; i++)
                    tmp[i] = in[i] | before[(Py_ssize_t)b * two + i];
                for (k = 0; k < blk->nhandlers; k++)
                    BOUND_TO(df->handlers[blk->handlers_at + k]);
            }
            for (i = 0; i < two; i++)
                tmp[i] = g[(Py_ssize_t)b * two + i] |
                         (in[i] & p[(Py_ssize_t)b * two + i]);
            DF_FOR_SUCCESSORS(df, b, BOUND_TO);
#undef BOUND_TO
        }
    } while (changed);
}

/* list the dead locals at each merge point, in ints added at the end of
   the report, which may move: as ~index where the local may be bound on
   one path there and unbound on another (psyco_dead_local), from the
   arguments bound at the start. Out of memory, none is dead.
   The first argument of code with a __class__ cell is never dead: a
   zero-argument super() reads it (psuper_noargs). Nor is a local that is
   also a cell, which the *_DEREF instructions read. */
static void
_find_dead_locals(PyCodeObject *co, const le_instr_t *decoded, int ndecoded,
                  report_t **reportp)
{
    report_t *report = *reportp;
    le_code_t c = le_code(co);
    Py_ssize_t n = c.size / LE_UNIT;
    int nlocals = le_code_nlocals(co), words = LIVE_WORDS(le_code_nlocals(co));
    Py_ssize_t i, m;
    int k, *op, *nxt, *block_of, *handlers, *ins, nins = 0;
    int *arg; /* a jump's target, in code units; else the argument */
    int *setup_at, *try_end, *handler_at,
        nsetups = 0; /* try bodies: [setup_at, try_end) */
    int *break_to, *exit_to, nbreak = 0, nexit = 0;
    unsigned char *jump_targets; /* 1: loop exit, 2: continue target */
    unsigned char *starts_block;
    void *units = NULL, *per_block = NULL;
    df_block_t *blocks;
    int nblocks = 0, nhandlers = 0, two = 2 * words;
    uint64_t *live_g, *live_p, *live, *bound_g, *bound_p, *before, *sets, *tmp,
        *none, *may_die;
    size_t at, ndead = 0;
    int *dead;
    int keep_first = co->co_argcount > 0 && psyco_class_cell(co) >= 0;
    df_t df;

    if (nlocals == 0)
        return;
    /* per code unit, in one block */
    units = PyMem_Malloc(10 * (n + 1) * sizeof(int) + 2 * (n + 1));
    if (units == NULL)
        goto done;
    op = units;
    arg = op + (n + 1);
    nxt = arg + (n + 1);
    setup_at = nxt + (n + 1);
    try_end = setup_at + (n + 1);
    handler_at = try_end + (n + 1);
    break_to = handler_at + (n + 1);
    exit_to = break_to + (n + 1);
    block_of = exit_to + (n + 1);
    ins = block_of + (n + 1);
    jump_targets = (unsigned char *)(ins + (n + 1));
    starts_block = jump_targets + (n + 1);
    memset(jump_targets, 0, 2 * (n + 1));

    /* decode: op[i] = -1 except at instruction starts */
    for (i = 0; i <= n; i++) {
        op[i] = -1;
        block_of[i] = -1;
    }
    for (k = 0, i = 0; k < ndecoded; k++) {
        Py_ssize_t start = i;
        le_instr_t in = decoded[k];
        int o = in.op, j, f = le_op_flags(o);
        i = in.next / LE_UNIT;
        j = in.target >= 0 ? in.target / LE_UNIT : -1;
        ins[nins++] = (int)start;
        op[start] = o;
        arg[start] = j >= 0 ? j : in.arg;
        nxt[start] = (int)i;
        switch (o) {
            case SETUP_LOOP:
                jump_targets[j] |= 1;
                break;
            case CONTINUE_LOOP:
                jump_targets[j] |= 2;
                break;
            case CALL_FINALLY: /* END_FINALLY returns after it */
                jump_targets[i] |= 2;
                break;
            case SETUP_EXCEPT:
            case SETUP_FINALLY:
            case SETUP_WITH:
                setup_at[nsetups] = (int)i;
                try_end[nsetups] = j;
                handler_at[nsetups++] = j;
                break;
        }
        /* any successor but the next instruction alone ends the block */
        if (j >= 0 || o == BREAK_LOOP || o == END_FINALLY ||
            (f & (LE_OPF_STOPS | LE_OPF_JUMPS | LE_OPF_BRANCHES))) {
            starts_block[i] = 1;
            if (j >= 0)
                starts_block[j] = 1;
        }
    }
#if LE_HAS_EXCEPTION_TABLE
    {
        Py_ssize_t at = 0;
        le_handler_t h;
        while (le_handler_next(co, &at, &h)) {
            setup_at[nsetups] = h.start / LE_UNIT;
            try_end[nsetups] = h.end / LE_UNIT;
            handler_at[nsetups++] = h.handler / LE_UNIT;
        }
    }
#endif

    /* where BREAK_LOOP and END_FINALLY may go */
    for (k = 0; k < nins; k++)
        if (jump_targets[ins[k]] != 0) {
            if (jump_targets[ins[k]] & 1)
                break_to[nbreak++] = ins[k];
            exit_to[nexit++] = ins[k];
            starts_block[ins[k]] = 1;
        }
    /* a range's end may be no instruction's start: the block starts at
       the next one */
#define MARK_START(unit)                   \
    do {                                   \
        Py_ssize_t _u = (unit);            \
        while (_u < n && op[_u] < 0) _u++; \
        starts_block[_u] = 1;              \
    } while (0)
    for (k = 0; k < nsetups; k++) {
        MARK_START(setup_at[k]);
        MARK_START(try_end[k]);
        MARK_START(handler_at[k]);
    }
#undef MARK_START
    for (m = 0; m < report->mergepoint_count; m++)
        starts_block[report->mergepoints[m].bytecode_position / LE_UNIT] = 1;
    starts_block[0] = 1;

    /* number the blocks, and count the handlers of each block's
       instructions, the same for all of them */
    for (k = 0; k < nins; k++)
        if (starts_block[ins[k]])
            block_of[ins[k]] = nblocks++;
    for (k = 0; k < nins; k++)
        if (block_of[ins[k]] >= 0) {
            int h;
            for (h = 0; h < nsetups; h++)
                nhandlers += setup_at[h] <= ins[k] && ins[k] < try_end[h] &&
                             block_of[handler_at[h]] >= 0;
        }

    /* per block, in one block: the sets first, for their alignment, then
   a set of no locals for a merge point at the code's end and the
   locals that may be listed dead */
    per_block = PyMem_Calloc(
        1, (size_t)nblocks * ((3 * words + 4 * two) * sizeof(uint64_t) +
                              sizeof(df_block_t)) +
               (4 * two + words) * sizeof(uint64_t) +
               (size_t)nhandlers * sizeof(int));
    if (per_block == NULL)
        goto done;
    live_g = per_block;
    live_p = live_g + (Py_ssize_t)nblocks * words;
    live = live_p + (Py_ssize_t)nblocks * words;
    bound_g = live + (Py_ssize_t)nblocks * words;
    bound_p = bound_g + (Py_ssize_t)nblocks * two;
    before = bound_p + (Py_ssize_t)nblocks * two;
    sets = before + (Py_ssize_t)nblocks * two;
    tmp = sets + (Py_ssize_t)nblocks * two;
    none = tmp + 3 * two;
    may_die = none + two;
    blocks = (df_block_t *)(may_die + words);
    handlers = (int *)(blocks + nblocks);
    nhandlers = 0;

    /* each block's instructions, handlers and effects */
    {
        int b = -1;
        for (k = 0; k < nins; k++) {
            i = ins[k];
            if (block_of[i] >= 0) {
                int h;
                b = block_of[i];
                blocks[b].first = k;
                blocks[b].handlers_at = nhandlers;
                for (h = 0; h < nsetups; h++)
                    if (setup_at[h] <= i && i < try_end[h] &&
                        block_of[handler_at[h]] >= 0)
                        handlers[nhandlers++] = block_of[handler_at[h]];
                blocks[b].nhandlers = nhandlers - blocks[b].handlers_at;
            }
            blocks[b].last = k;
        }
        for (b = 0; b < nblocks; b++) {
            uint64_t *lg = live_g + (Py_ssize_t)b * words,
                     *lp = live_p + (Py_ssize_t)b * words,
                     *bg = bound_g + (Py_ssize_t)b * two,
                     *bp = bound_p + (Py_ssize_t)b * two,
                     *bb = before + (Py_ssize_t)b * two;
            int w;
            memset(lp, 0xff, words * sizeof(uint64_t));
            memset(bp, 0xff, two * sizeof(uint64_t));
            for (k = blocks[b].last; k >= blocks[b].first; k--) {
                _live_step(lg, op[ins[k]], arg[ins[k]], nlocals);
                _live_step(lp, op[ins[k]], arg[ins[k]], nlocals);
            }
            for (k = blocks[b].first; k <= blocks[b].last; k++) {
                if (k > blocks[b].first)
                    for (w = 0; w < two; w++) bb[w] |= bg[w];
                _bound_step(bg, bg + words, op[ins[k]], arg[ins[k]], nlocals);
                _bound_step(bp, bp + words, op[ins[k]], arg[ins[k]], nlocals);
            }
        }
    }

    df.op = op;
    df.arg = arg;
    df.nxt = nxt;
    df.ins = ins;
    df.block_of = block_of;
    df.blocks = blocks;
    df.nblocks = nblocks;
    df.handlers = handlers;
    df.break_to = break_to;
    df.exit_to = exit_to;
    df.nbreak = nbreak;
    df.nexit = nexit;
    df.words = words;

    _live_blocks(&df, live_g, live_p, live, tmp, tmp + words, nlocals);

    /* forward, from the arguments */
    {
        int nargs = co->co_argcount + co->co_kwonlyargcount +
                    ((co->co_flags & CO_VARARGS) != 0) +
                    ((co->co_flags & CO_VARKEYWORDS) != 0);
        int v;
        for (v = 0; v < nlocals; v++)
            _bound_access(sets, sets + words, v, v < nargs, nlocals);
    }
    _bound_blocks(&df, bound_g, bound_p, before, sets, tmp);

    /* a merge point starts a block, or is at the code's end */
#define MP_SETS(m, base, size)                                             \
    (block_of[report->mergepoints[m].bytecode_position / LE_UNIT] >= 0     \
         ? (base) +                                                        \
               (Py_ssize_t)                                                \
                       block_of[report->mergepoints[m].bytecode_position / \
                                LE_UNIT] *                                 \
                   (size)                                                  \
         : none)
    {
        int v;
        for (v = keep_first; v < nlocals; v++)
            if (!le_code_local_is_cell(co, v))
                may_die[v / 64] |= (uint64_t)1 << (v % 64);
    }
    for (m = 0; m < report->mergepoint_count; m++) {
        const uint64_t *mp_live = MP_SETS(m, live, words);
        int w;
        for (w = 0; w < words; w++)
            ndead += __builtin_popcountll(may_die[w] & ~mp_live[w]);
    }
    if (ndead == 0)
        goto done;
    /* after the breaker checks, at the end of _find_merge_points' block */
    at = (sizeof(report_t) + sizeof(mergepoint_t) * report->mergepoint_count +
          report->unit_count + 1 + sizeof(int) - 1) /
         sizeof(int);
    report = PyMem_Realloc(report, (at + ndead) * sizeof(int));
    if (report == NULL)
        goto done;
    *reportp = report;
    report->breaker_checks =
        (unsigned char *)&report->mergepoints[report->mergepoint_count + 1];
    dead = (int *)report + at;
    for (m = 0; m < report->mergepoint_count; m++) {
        mergepoint_t *mp = &report->mergepoints[m];
        const uint64_t *s = MP_SETS(m, sets, two),
                       *mp_live = MP_SETS(m, live, words);
        int v;
        mp->dead_at = (int)(dead - (int *)mp);
        for (v = keep_first; v < nlocals; v++)
            if (LIVE_TEST(may_die, v) && !LIVE_TEST(mp_live, v)) {
                int either = LIVE_TEST(s, v) && LIVE_TEST(s + words, v);
                dead[mp->ndead++] = either ? ~v : v;
            }
        dead += mp->ndead;
    }
#undef MP_SETS
done:
    PyMem_Free(per_block);
    PyMem_Free(units);
}

/* NULL with *bad set: a jump to no instruction's start, which LeJIT doesn't
   compile (a wrong unit would be a jump to the wrong place) */
static report_t *
_find_merge_points(PyCodeObject *co, const le_instr_t *decoded, int ndecoded,
                   int *bad)
{
    le_code_t c = le_code(co);
    le_instr_t in;
    int opcode;
    Py_ssize_t next_unit = 0, end_unit = c.size / LE_UNIT;
    Py_ssize_t mergepoint_count = 0;
    Py_ssize_t mergepoint_index = 0;
    report_t *report;
    int k, flags = 0;
    int weight = 0, loop_blocks = 0, any_loop_head = 0;
    Py_ssize_t entry_count_index = -1;
    Py_ssize_t entry_count_len = end_unit + 1;
    /* a byte per code unit each, on the heap: a function's code can be
       longer than the C stack */
    unsigned char *entry_count = PyMem_Calloc(5, entry_count_len);
    unsigned char *is_start, *breaker_check, *is_target, *is_loop_head;
    /* per code unit: the paths from the start that reach it, counted up
       to PATHS_MAX, exact where no jump goes back; and the copies, the
       paths into exits less one each (INLINE_MAXIMUM_COPIES) */
    int *paths = PyMem_Calloc(entry_count_len, sizeof(int));
    int copies = 0;
    int bad_jump = 0;
#define PATHS_MAX (1 << 20)
#define PATHS_TO(unit)                                                   \
    do {                                                                 \
        Py_ssize_t _u = (unit);                                          \
        if (_u > entry_count_index && _u < entry_count_len)              \
            paths[_u] =                                                  \
                Py_MIN(paths[_u] + paths[entry_count_index], PATHS_MAX); \
    } while (0)
    if (entry_count == NULL || paths == NULL) {
        PyMem_Free(entry_count);
        PyMem_Free(paths);
        return NULL;
    }
    paths[0] = 1;
    is_start = entry_count + entry_count_len;
    breaker_check = is_start + entry_count_len;
    is_target = breaker_check + entry_count_len;
    is_loop_head = is_target + entry_count_len;

    entry_count[0] = 2; /* start of code is always a merge point */
    for (k = 0; k < ndecoded; k++) {
        /* an instruction with EXTENDED_ARG prefixes is one unit starting at
           the first prefix: that is where jumps land, and pycompiler.c
           handles it in one step */
        entry_count_index = next_unit;
        in = decoded[k];
        opcode = in.op;
        next_unit = in.next / LE_UNIT;
        is_start[entry_count_index] = 1;
        if (!IS_LIGHT_INSTR(opcode))
            weight++;
        if (le_op_flags(opcode) & LE_OPF_STOPS) {
            if (paths[entry_count_index] > 0)
                copies =
                    Py_MIN(copies + paths[entry_count_index] - 1, PATHS_MAX);
        }
        else {
            if (le_op_flags(opcode) & (LE_OPF_JUMPS | LE_OPF_BRANCHES))
                PATHS_TO(TARGET_UNIT());
            if (!(le_op_flags(opcode) & LE_OPF_JUMPS))
                PATHS_TO(next_unit);
        }
        /* after a call pycompiler.c tests at the end of the call itself,
           if it emitted a call that may block, except before an
           instruction ceval skips: then always, after that one */
        if ((le_op_flags(opcode) & LE_OPF_CALL) && next_unit < end_unit &&
            BREAKER_SKIPS(le_op(c, in.next)))
            BREAKER_CHECK(next_unit);
        extra_assert(
            (in.target >= 0) ==
            ((le_op_flags(opcode) & (LE_OPF_JUMPS | LE_OPF_BRANCHES)) != 0));
        /* BREAKER_SKIPS is asked of the opcode as CPython wrote it, as
           ceval asks it: decoding must not change the answer */
        extra_assert(!BREAKER_SKIPS(in.raw) == !BREAKER_SKIPS(opcode));
#if LE_HAS_OPCODE_YIELD_FROM
        /* a body paused in a yield from comes back to it with the value
           sent, as ceval runs it again (pycompiler.c:YIELD_FROM) */
        if (opcode == YIELD_FROM &&
            (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                             CO_ITERABLE_COROUTINE)))
            MP_HERE();
#endif
        switch (opcode) {
            /* a handler can be entered from anywhere in the block; ceval
               goes on from it at its loop top, which tests eval_breaker */
            case SETUP_EXCEPT:
                flags |= MP_FLAGS_HAS_EXCEPT;
                MP_HERE();
                entry_count[JUMP_TARGET(TARGET_UNIT())] = 8;
                BREAKER_CHECK(TARGET_UNIT());
                ENTER_NEXT();
                break;
            case SETUP_FINALLY:
            case SETUP_WITH:
                flags |= MP_FLAGS_HAS_FINALLY;
                MP_HERE();
                entry_count[JUMP_TARGET(TARGET_UNIT())] = 8;
                BREAKER_CHECK(TARGET_UNIT());
                ENTER_NEXT();
                break;
            /* a block too, though a loop that returns from its first round
               makes no join */
            case SETUP_LOOP:
                loop_blocks++;
                /* fall through */
            /* BREAK_LOOP goes to the SETUP_LOOP target, counted there;
               CALL_FINALLY's successors are the finally block and the next
               instruction, where END_FINALLY leaves the block */
            default:
                if (le_op_flags(opcode) & LE_OPF_STOPS)
                    break;
                if (le_op_flags(opcode) & (LE_OPF_JUMPS | LE_OPF_BRANCHES))
                    ENTER_JUMP_TO(TARGET_UNIT());
                if (!(le_op_flags(opcode) & LE_OPF_JUMPS))
                    ENTER_NEXT();
        }
    }

#if LE_HAS_EXCEPTION_TABLE
    /* a handler can be entered from anywhere in its range */
    {
        Py_ssize_t at = 0;
        le_handler_t h;
        while (le_handler_next(co, &at, &h)) {
            flags |= MP_FLAGS_HAS_EXCEPT;
            entry_count[JUMP_TARGET(h.handler / LE_UNIT)] = 8;
        }
    }
#endif

    for (entry_count_index = 0; entry_count_index < entry_count_len;
         entry_count_index++)
        if (is_target[entry_count_index] && !is_start[entry_count_index])
            bad_jump = 1;
    if (bad_jump) {
        *bad = 1;
        PyMem_Free(entry_count);
        PyMem_Free(paths);
        return NULL;
    }

    /* cap the distance between merge points (in reachable instructions,
       in bytecode order) */
    {
        int distance = 0;
        for (entry_count_index = 0; entry_count_index < entry_count_len;
             entry_count_index++) {
            if (!is_start[entry_count_index] ||
                entry_count[entry_count_index] == 0)
                continue;
            if (entry_count[entry_count_index] > 1 ||
                ++distance > MAX_MP_DISTANCE) {
                entry_count[entry_count_index] = 8;
                distance = 0;
            }
        }
    }

    for (entry_count_index = 0; entry_count_index < entry_count_len;
         entry_count_index++) {
        if (entry_count[entry_count_index] > 1) {
            mergepoint_count++;
        }
        any_loop_head |= is_loop_head[entry_count_index];
    }

    /* zeroed: each merge point has no block yet */
    report = (report_t *)PyMem_Calloc(
        1, sizeof(report_t) + (sizeof(mergepoint_t) * mergepoint_count) +
               entry_count_len);
    if (report == NULL) {
        PyMem_Free(entry_count);
        PyMem_Free(paths);
        return NULL;
    }
    report->breaker_checks =
        (unsigned char *)&report->mergepoints[mergepoint_count + 1];
    memcpy(report->breaker_checks, breaker_check, entry_count_len);
    if (loop_blocks || any_loop_head)
        flags |= MP_FLAGS_LOOPS;
    if (!(flags & (MP_FLAGS_HAS_EXCEPT | MP_FLAGS_HAS_FINALLY)) &&
        weight <= INLINE_MAXIMUM_WEIGHT &&
        ((flags & MP_FLAGS_LOOPS) || copies <= INLINE_MAXIMUM_COPIES))
        flags |= MP_FLAGS_INLINABLE;
    report->flags = flags;
    report->inline_weight = weight;
    report->loop_blocks = loop_blocks;
    report->fuse_stopped = 0;
    report->inline_heads = 0;
    report->mergepoint_count = mergepoint_count;
    report->unit_count = entry_count_len - 1;
    for (entry_count_index = 0; entry_count_index < entry_count_len;
         entry_count_index++) {
        if (entry_count[entry_count_index] > 1) {
            report->mergepoints[mergepoint_index].bytecode_position =
                entry_count_index * LE_UNIT;
            report->mergepoints[mergepoint_index].loop_head =
                is_loop_head[entry_count_index];
            report->mergepoints[mergepoint_index].uncapped =
                le_standin_code(co);
            mergepoint_index++;
        }
    }
    report->mergepoints[mergepoint_count].bytecode_position = -1;
    PyMem_Free(entry_count);
    PyMem_Free(paths);
#undef PATHS_TO
#undef PATHS_MAX
    _find_dead_locals(co, decoded, ndecoded, &report);
    return report;
}

/* builtins that read the calling frame's locals, which compiled code keeps
   in registers and on the machine stack; the list is
   upstream's NoControlFlowIfBuiltin */
static const char *const frame_locals_builtins[] = {"locals", "vars", "eval",
                                                    "exec", NULL};

/* whether the instruction at 'pos', past any PUSH_NULL, calls with no
   arguments */
static bool
calls_without_args(le_code_t c, int pos)
{
    le_instr_t in;
    do {
        if (pos >= c.size)
            return false;
        in = le_instr(c, pos);
        pos = in.next;
    } while (in.op == PUSH_NULL);
    return in.arg == 0 &&
           (in.op == CALL_FUNCTION || in.op == CALL || in.op == PRECALL);
}

/* a load of one of them, by the name 'namei', at the instruction before
   'pos': dir with an argument reads no frame (frames.c:meta_dir) */
static int
loads_frame_locals_builtin(PyCodeObject *co, int namei, le_code_t c, int pos)
{
    int i;
    PyObject *name = PyTuple_GET_ITEM(co->co_names, namei);
    Py_ssize_t len = PyUnicode_GET_LENGTH(name);
    if (len < 3 || len > 6)
        return 0; /* none is shorter or longer */
    if (!PyUnicode_CompareWithASCIIString(name, "dir"))
        return calls_without_args(c, pos);
    for (i = 0; frame_locals_builtins[i] != NULL; i++)
        if (!PyUnicode_CompareWithASCIIString(name, frame_locals_builtins[i]))
            return 1;
    return 0;
}

static bool
fusable(PyCodeObject *co);
static int
inlinable_generator(PyCodeObject *co, le_code_t c, report_t *report);

static co_report_t *
_build_merge_points(PyCodeObject *co, bool *unsupported)
{
    le_code_t c;
    int pos, opcode = -1, oparg, ndecoded = 0;
    report_t *report;
    le_instr_t *decoded = NULL; /* each instruction, in order */
    int reads_class, resumable, bad = 0;

    *unsupported = false;
    if (le_code_prepare(co) < 0)
        return NULL;
    if (le_code_nlocalsplus(co) + co->co_stacksize > MAX_FRAME_VALUES)
        goto not_ok;
    /* a generator compiles into its consumer (psyfunc.c:psyco_call_genexpr)
       or, resumable, as its own body run through the eval hook
       (eval_hook.c:face_run); psyco_call_pyfunc makes a pending generator
       of a fusable one */
    resumable = psyco_is_resumable_generator(co);
    if (co->co_flags & (CO_COROUTINE | CO_GENERATOR | CO_ASYNC_GENERATOR) &&
        !resumable && !psyco_is_fusable_generator(co) &&
        !psyco_is_startable_coroutine(co)) {
        goto not_ok;
    }
    /* zero-argument super() reads the __class__ cell and the first
       argument from the real frame (typeobject.c:super_init), which a
       compiled callee hasn't: pbltinmodule.c:psuper_noargs passes both
       from the compiled frame instead. Code that rebinds its first
       argument stays interpreted, in case a super() call that meta doesn't
       see reaches a real frame, whose locals compiled code doesn't write */
    reads_class = psyco_class_cell(co) >= 0;

    c = le_code(co);
    decoded = PyMem_Malloc((c.size / LE_UNIT + 1) * sizeof(le_instr_t));
    if (decoded == NULL)
        return NULL;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = decoded[ndecoded++] = le_instr(c, pos);
        int prev = opcode;
        opcode = in.op;
        oparg = in.arg;
        pos = in.next;
        if (!(le_op_flags(opcode) & LE_OPF_COMPILED))
            goto not_ok;
        /* pycompiler.c:call_kwnames finds a CALL's KW_NAMES before this */
        if (LE_HAS_OPCODE_PRECALL && opcode == CALL && prev != PRECALL)
            goto not_ok;
        /* cimpl_import_name imports eagerly */
        if (opcode == IMPORT_NAME && LE_IMPORT_LAZY(oparg))
            goto not_ok;
        if (opcode == LOAD_GLOBAL &&
            loads_frame_locals_builtin(co, LE_GLOBAL_NAME(oparg), c, pos))
            goto not_ok;
        if (opcode == LOAD_NAME &&
            loads_frame_locals_builtin(co, oparg, c, pos))
            goto not_ok;
        /* the name forms, compiled as globals' for module code, whose
           locals mapping is its globals (eval_hook.c:le_code_to_run): in a
           function's code CPython finds no locals mapping and raises */
        if (co->co_flags & CO_OPTIMIZED &&
            (opcode == LOAD_NAME || opcode == STORE_NAME ||
             opcode == DELETE_NAME || opcode == IMPORT_STAR ||
             opcode == SETUP_ANNOTATIONS))
            goto not_ok;
        if (reads_class && oparg == 0 &&
            (opcode == STORE_FAST || opcode == DELETE_FAST))
            goto not_ok;
        if (reads_class &&
            (opcode == STORE_FAST_STORE_FAST
                 ? (oparg >> 4) == 0 || (oparg & 15) == 0
                 : opcode == STORE_FAST_LOAD_FAST && (oparg >> 4) == 0))
            goto not_ok;
    }

    report = _find_merge_points(co, decoded, ndecoded, &bad);
    PyMem_Free(decoded);
    decoded = NULL;
    if (bad)
        goto not_ok;
    if (report == NULL)
        return NULL;
    if (resumable)
        report->flags |= MP_FLAGS_RESUMABLE;
    if (inlinable_generator(co, c, report))
        report->flags |= MP_FLAGS_GEN_INLINABLE;
    report->whole.report = report->inline_view.report = report;
    report->whole.first = &report->mergepoints[0];
    report->inline_view.first = &report->mergepoints[report->mergepoint_count];
    report->whole.sites = report->inline_view.sites = NULL;
    return &report->whole;
not_ok:
    PyMem_Free(decoded);
    *unsupported = true;
    return NULL;
}

/* whether an exception raised at 'yield' (the position of the code's one
   YIELD_VALUE) has a handler in the code, so that closing the generator
   there would run code: a try or with around it. 3.12's implicit PEP 479
   handler only turns StopIteration into RuntimeError. */
static int
yield_has_handler(PyCodeObject *co, le_code_t c, int yield)
{
#if LE_HAS_EXCEPTION_TABLE
    le_handler_t h;
    if (!le_handler_find(co, yield, &h))
        return 0;
    return le_instr(c, h.handler).op != STOPITERATION_ERROR;
#else
    int pos;
    (void)co;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        int at = pos;
        pos = in.next;
        switch (in.op) {
            case SETUP_EXCEPT:
            case SETUP_FINALLY:
            case SETUP_WITH:
            case SETUP_ASYNC_WITH:
                if (at < yield && yield < in.target)
                    return 1;
        }
    }
    return 0;
#endif
}

/* whether a for loop can run the generator of code 'co' compiled into it
   (psyfunc.c:psyco_gen_inline_next), as a generator expression's: a
   plain generator with yields (3.7 also allows a yield expression inside
   a generator expression), no yield from, and no handler around a yield,
   so that a loop stopping early can drop it with no code run */
static bool
fusable(PyCodeObject *co)
{
    le_code_t c;
    int pos, yields = 0;
    if ((co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                         CO_ITERABLE_COROUTINE)) != CO_GENERATOR)
        return false;
    if (le_code_prepare(co) < 0) {
        PyErr_Clear(); /* out of memory: made as a plain generator */
        return false;
    }
    c = le_code(co);
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        int at = pos;
        pos = in.next;
        if (in.op == YIELD_VALUE) {
            if (yield_has_handler(co, c, at))
                return false;
            yields++;
        }
        else if (in.op == YIELD_FROM || in.op == GET_YIELD_FROM_ITER)
            return false;
    }
    return yields > 0;
}

DEFINEFN int
psyco_is_fusable_generator(PyCodeObject *co)
{
    return fusable(co);
}

/* whether the code 'co' has no exception handler but the one around a
   generator's whole body that applies PEP 479 */
DEFINEFN int
psyco_handlers_only_pep479(PyCodeObject *co)
{
#if LE_HAS_EXCEPTION_TABLE
    Py_ssize_t at = 0;
    le_handler_t h;
    while (le_handler_next(co, &at, &h)) {
        if (le_instr(le_code(co), h.handler).op != STOPITERATION_ERROR)
            return 0;
    }
#else
    le_code_t c = le_code(co);
    int pos;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        pos = in.next;
        switch (in.op) {
            case SETUP_EXCEPT:
            case SETUP_FINALLY:
            case SETUP_WITH:
            case SETUP_ASYNC_WITH:
                return 0;
        }
    }
#endif
    return 1;
}

/* whether every exception handler of 'co' is one CPython's compiler adds
   to a generator or coroutine that only passes the exception on: PEP
   479's around the whole body, which raises it again (StopIteration as
   RuntimeError), and a throw's into yield from or await (CLEANUP_THROW),
   which raises it again or ends the yield from with StopIteration's
   value */
DEFINEFN int
psyco_handlers_only_implicit(PyCodeObject *co)
{
#if LE_HAS_EXCEPTION_TABLE
    Py_ssize_t at = 0;
    le_handler_t h;
    while (le_handler_next(co, &at, &h)) {
        int op = le_instr(le_code(co), h.handler).op;
#if LE_HAS_OPCODE_CLEANUP_THROW
        if (op == CLEANUP_THROW)
            continue;
#endif
        if (op != STOPITERATION_ERROR)
            return 0;
    }
    return 1;
#else
    (void)co;
    return 0;
#endif
}

/* the successors of the instruction at 'unit' of 'c' for
   inlinable_generator's walk, in units: where plain flow goes, and the
   handler that runs code an exception goes to ('handler', per unit, from
   try_handlers); the yield's way on is none */
static int
walk_successors(le_code_t c, const int *handler, int unit, int next[3])
{
    le_instr_t in = le_instr(c, unit * LE_UNIT);
    int f = le_op_flags(in.op), n = 0;
    if (in.op == YIELD_VALUE)
        return 0;
    if (handler[unit] >= 0)
        next[n++] = handler[unit] / LE_UNIT;
    if (f & LE_OPF_STOPS)
        return n;
    if (f & (LE_OPF_JUMPS | LE_OPF_BRANCHES))
        next[n++] = in.target / LE_UNIT;
    if (!(f & LE_OPF_JUMPS) && in.next < c.size)
        next[n++] = in.next / LE_UNIT;
    return n;
}

/* The loop head that the generator's resumption after the yield at
   'yield' jumps straight back to ([RESUME], then a jump, after a POP_TOP of
   the value sent, '*popped', or keeping it for a yield from's SEND), or
   -1.
   Any other way into that loop head is a step going round the loop
   without yielding, which leaves the generator exactly as a pause at the
   yield would, once resumed: at the loop head, with the same stack (an
   instruction's stack depth is the same on every way in), the value sent
   pushed where the resumption keeps it. */
static int
yield_loop_head(le_code_t c, int yield, bool *popped)
{
    int pos = le_instr(c, yield).next;
    *popped = false;
    while (pos < c.size) {
        le_instr_t in = le_instr(c, pos);
        if (in.op == POP_TOP && !*popped)
            *popped = true;
        else if ((le_op_flags(in.op) & LE_OPF_JUMPS) && in.target >= 0 &&
                 in.target < yield)
            return in.target;
        else if (in.op != RESUME && in.op != NOP)
            return -1;
        pos = in.next;
    }
    return -1;
}

/* whether the code 'co''s exception handlers are only PEP 479's around
   the whole body and those throw() into a yield from runs
   (CLEANUP_THROW), which nothing throws into a generator compiled into
   its consumer's loop */
static int
handlers_only_pep479_or_throw(PyCodeObject *co)
{
#if LE_HAS_EXCEPTION_TABLE && LE_HAS_OPCODE_SEND
    Py_ssize_t at = 0;
    le_handler_t h;
    while (le_handler_next(co, &at, &h)) {
        int op = le_instr(le_code(co), h.handler).op;
        if (op != STOPITERATION_ERROR && op != CLEANUP_THROW)
            return 0;
    }
    return 1;
#else
    return psyco_handlers_only_pep479(co);
#endif
}

/* whether the yield from whose SEND (or YIELD_FROM) is at 'send' in the
   code 'co' can
   send into a generator compiled into its consumer's loop too: it is of a
   call's result, and 'co' names no global or attribute as it is named,
   which would likely be itself. What it sends into is otherwise most
   likely not compiled in, which makes the generator real
   (psyfunc.c:psyco_gen_inline_escape). */
static bool
yield_from_of_call(PyCodeObject *co, le_code_t c, int send)
{
    int at = send, op;
    Py_ssize_t k;
    le_prev(c, &at); /* the None sent first */
    op = le_prev(c, &at).op;
    if (op != GET_ITER && op != GET_YIELD_FROM_ITER)
        return false;
    op = le_prev(c, &at).op;
    if (op != CALL && op != CALL_FUNCTION && op != CALL_METHOD &&
        op != CALL_FUNCTION_KW)
        return false;
    for (k = 0; k < PyTuple_GET_SIZE(co->co_names); k++)
        if (PyUnicode_Compare(PyTuple_GET_ITEM(co->co_names, k),
                              co->co_name) == 0)
            return false;
    return true;
}

/* where plain flow can go from the instruction at 'unit', in units, a
   yield going on to the next instruction when resumed */
static int
flow_successors(le_code_t c, int unit, int next[2])
{
    le_instr_t in = le_instr(c, unit * LE_UNIT);
    int f = le_op_flags(in.op), n = 0;
    if (f & LE_OPF_STOPS)
        return 0;
    if (f & (LE_OPF_JUMPS | LE_OPF_BRANCHES))
        next[n++] = in.target / LE_UNIT;
    if (!(f & LE_OPF_JUMPS) && in.next < c.size)
        next[n++] = in.next / LE_UNIT;
    return n;
}

static int
handler_reach(PyCodeObject *co, le_code_t c, int from, int at);
static int
yields_in_handler(PyCodeObject *co, le_code_t c);

/* for each unit of 'c', where an exception raised by the instruction
   there goes, if to a handler that runs code (not PEP 479's, nor a
   throw()'s into a yield from); else -1. In one pass: code can be tens of
   thousands of instructions long. */
static void
try_handlers(PyCodeObject *co, le_code_t c, int *handler)
{
    int units = c.size / LE_UNIT, u;
#if LE_HAS_EXCEPTION_TABLE
    for (u = 0; u < units; u++) {
        le_handler_t h;
        int op;
        handler[u] = -1;
        if (!le_handler_find(co, u * LE_UNIT, &h))
            continue;
        op = le_instr(c, h.handler).op;
#if LE_HAS_OPCODE_CLEANUP_THROW
        if (op == CLEANUP_THROW)
            continue;
#endif
        if (op != STOPITERATION_ERROR)
            handler[u] = h.handler;
    }
#else
    /* the innermost block around it: a later block's range is written
       over an earlier one's */
    int at;
    (void)co;
    for (u = 0; u < units; u++) handler[u] = -1;
    for (at = 0; at < c.size;) {
        le_instr_t in = le_instr(c, at);
        switch (in.op) {
            case SETUP_EXCEPT:
            case SETUP_FINALLY:
            case SETUP_WITH:
            case SETUP_ASYNC_WITH:
                for (u = at / LE_UNIT + 1;
                     u < in.target / LE_UNIT && u < units; u++)
                    handler[u] = in.target;
        }
        at = in.next;
    }
#endif
}

#define HEAD 4
#define REACHED 8
#define HANDLED 16

/* whether the handlers of the generator 'co', whose plain flow
   inlinable_generator has walked ('state', the heads in 'report'), can run
   with it compiled into its consumer's loop, at its level
   (pycompiler.c:level_catches): no yield in a try or with, or in a
   handler, and no place in a handler, so that no pause leaves a handler
   running or a block open with code to run, and closing it runs none; and
   no yield in code only a handler reaches, whose places weren't counted.
   The walk's cycles go through handlers too (walk_successors). 'work' has
   room for a unit each; 'handler' is try_handlers'. */
static bool
handlers_away_from_yields(PyCodeObject *co, le_code_t c, unsigned char *state,
                          report_t *report, int *work, const int *handler)
{
    int units = c.size / LE_UNIT, top = 0, pos, k;
    if (handlers_only_pep479_or_throw(co))
        return true;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        int at = pos;
        pos = in.next;
        if ((in.op == YIELD_VALUE || in.op == YIELD_FROM || in.op == SEND) &&
            handler[at / LE_UNIT] >= 0)
            return false;
#if !LE_HAS_EXCEPTION_TABLE
        switch (in.op) {
            case SETUP_EXCEPT:
            case SETUP_FINALLY:
            case SETUP_WITH:
            case SETUP_ASYNC_WITH:
                if (!(state[in.target / LE_UNIT] & HANDLED)) {
                    state[in.target / LE_UNIT] |= HANDLED;
                    work[top++] = in.target / LE_UNIT;
                }
        }
#endif
    }
#if LE_HAS_EXCEPTION_TABLE
    {
        Py_ssize_t at = 0;
        le_handler_t h;
        while (le_handler_next(co, &at, &h)) {
            int op = le_instr(c, h.handler).op, u = h.handler / LE_UNIT;
#if LE_HAS_OPCODE_CLEANUP_THROW
            if (op == CLEANUP_THROW)
                continue;
#endif
            if (op != STOPITERATION_ERROR && !(state[u] & HANDLED)) {
                state[u] |= HANDLED;
                work[top++] = u;
            }
        }
    }
#endif
    if (yields_in_handler(co, c))
        return false;
    for (k = 0; k < report->inline_heads; k++)
        if (handler_reach(co, c, -1, report->inline_pauses[k].head))
            return false;
    while (top > 0) {
        int next[2], u = work[--top], n = flow_successors(c, u, next);
        le_instr_t in = le_instr(c, u * LE_UNIT);
        if (in.op == YIELD_VALUE || in.op == YIELD_FROM || in.op == SEND)
            return false;
        for (k = 0; k < n; k++)
            if (next[k] < units && !(state[next[k]] & (REACHED | HANDLED))) {
                state[next[k]] |= HANDLED;
                work[top++] = next[k];
            }
    }
    return true;
}

/* whether a for loop can compile the generator of code 'co' into its own
   body (psyfunc.c:psyco_gen_inline_next), each step running the code from
   where it paused to a yield, or to a loop head. It is a plain generator
   whose handlers are away from its yields and places
   (handlers_away_from_yields), no break or continue, and no
   yield from but of a call (yield_from_of_call); with at most
   INLINE_MAXIMUM_PLACES places it can pause at. An inlined frame has no merge
   points (psyco_inline_merge_points), so a step that comes back to a loop head
   it has passed ends there (pycompiler.c:inline_gen_round), and the consumer's
   FOR_ITER, a merge point, is compiled again, which closes the loop. Where the
   head is the one a yield's resumption jumps straight back to, the generator
   is then paused at that yield, as a resumption leaves it at the head with the
   same stack; at any other loop head it is paused at the head itself, a
   place CPython has no generator paused at
   (psyfunc.c:psyco_gen_inline_at_loop). The heads go in 'report'
   (psyco_inline_pause_head). Every cycle must pass a yield or a head: the
   walk checks it. */
static int
inlinable_generator(PyCodeObject *co, le_code_t c, report_t *report)
{
    int units = c.size / LE_UNIT, pos, top, ok = 1, r, k;
    int yields = 0, places, nroots = 0, *roots, *work, *handler;
    unsigned char *state; /* 0 unseen, 1 on the walk's path, 2 done; plus
                             HEAD for a loop head, REACHED for code plain
                             flow reaches */
    report->inline_heads = 0;
    report->inline_places = 0;
    if ((co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                         CO_ITERABLE_COROUTINE)) != CO_GENERATOR)
        return 0;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        if (in.op == BREAK_LOOP || in.op == CONTINUE_LOOP)
            return 0;
        pos = in.next;
    }
    work = PyMem_Malloc((units + 1) * (4 * sizeof(int) + 1));
    if (work == NULL)
        return 0;
    roots = work + 2 * (units + 1);
    handler = roots + units + 1;
    state = (unsigned char *)(handler + units + 1);
    memset(state, 0, units + 1);
    /* what plain flow reaches from the start (not a handler's code): its
       yields, and its jumps back, whose targets are loop heads */
    state[0] = REACHED;
    work[0] = 0;
    top = 1;
    while (top > 0) {
        int next[2], u = work[--top], n = flow_successors(c, u, next);
        le_instr_t in = le_instr(c, u * LE_UNIT);
        if (in.op == YIELD_VALUE || in.op == YIELD_FROM)
            yields++;
        if ((in.op == SEND || in.op == YIELD_FROM) &&
            !yield_from_of_call(co, c, u * LE_UNIT)) {
            PyMem_Free(work);
            report->inline_heads = 0;
            return 0;
        }
        for (k = 0; k < n; k++) {
            if (next[k] <= u && in.target / LE_UNIT == next[k] &&
                !(state[next[k]] & HEAD)) {
                int h = report->inline_heads;
                if (h == INLINE_PAUSE_HEADS) {
                    PyMem_Free(work);
                    report->inline_heads = 0;
                    return 0;
                }
                state[next[k]] |= HEAD;
                report->inline_pauses[h].head = next[k] * LE_UNIT;
                report->inline_pauses[h].place = next[k] * LE_UNIT;
                report->inline_pauses[h].push = false;
                report->inline_heads++;
            }
            if (next[k] < units && !(state[next[k]] & REACHED)) {
                state[next[k]] |= REACHED;
                work[top++] = next[k];
            }
        }
    }
    /* a head a yield's resumption jumps straight back to pauses as that
       yield */
    places = yields + report->inline_heads;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        bool popped;
        int head;
        if (in.op == YIELD_VALUE && (state[pos / LE_UNIT] & REACHED) &&
            (head = yield_loop_head(c, pos, &popped)) >= 0)
            for (k = 0; k < report->inline_heads; k++)
                if (report->inline_pauses[k].head == head &&
                    report->inline_pauses[k].place == head) {
                    report->inline_pauses[k].place = in.next;
                    report->inline_pauses[k].push = popped;
                    places--;
                    break;
                }
        pos = in.next;
    }
    try_handlers(co, c, handler);
    /* the consumer's loop is compiled once per place */
    if (yields == 0 || places > INLINE_MAXIMUM_PLACES ||
        !handlers_away_from_yields(co, c, state, report, work, handler)) {
        PyMem_Free(work);
        report->inline_heads = 0;
        return 0;
    }
    /* depth-first from the start, from after each yield and from each
       loop head: an edge to an instruction on the walk's path closes a
       cycle. An edge to a loop head ends there, the head being walked
       from itself. Each entry of the work list is a unit and how many of
       its successors are walked. */
    for (k = 0; k <= units; k++) state[k] &= HEAD;
    roots[nroots++] = 0;
    for (k = 0; k < report->inline_heads; k++)
        roots[nroots++] = report->inline_pauses[k].head / LE_UNIT;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        if ((in.op == YIELD_VALUE || in.op == YIELD_FROM) &&
            in.next < c.size && nroots <= units)
            roots[nroots++] = in.next / LE_UNIT;
        pos = in.next;
    }
    for (r = 0; r < nroots && ok; r++) {
        int root = roots[r];
        if (root < 0 || root >= units || (state[root] & ~HEAD) != 0)
            continue;
        state[root] |= 1;
        work[0] = root;
        work[1] = 0;
        top = 1;
        while (ok && top > 0) {
            int next[3], u = work[2 * (top - 1)];
            int n = walk_successors(c, handler, u, next);
            int i = work[2 * (top - 1) + 1]++;
            if (i >= n) {
                state[u] = (state[u] & HEAD) | 2;
                top--;
            }
            else if (state[next[i]] & HEAD)
                ; /* a loop head: walked from itself */
            else if (state[next[i]] == 1)
                ok = 0;
            else if (state[next[i]] == 0) {
                state[next[i]] = 1;
                work[2 * top] = next[i];
                work[2 * top + 1] = 0;
                top++;
            }
        }
    }
    PyMem_Free(work);
    report->inline_places = places;
    if (!ok)
        report->inline_heads = 0;
    return ok;
}
#undef HEAD
#undef REACHED
#undef HANDLED

/* whether a YIELD_VALUE can run while an exception handler's block is
   live: reached by plain control flow from a handler's start (a SETUP_*
   target, or an exception table entry's handler) before the handler ends,
   by POP_EXCEPT or by raising again, or by END_FINALLY, which falls
   through only once the handler is done. A finally body that plain flow
   enters from its try (before 3.9) ends with an END_FINALLY too: 'depth'
   counts those entered, for their END_FINALLY to go on. With 'from' a
   handler's start, only that handler's flow counts (-1: every handler's).
   With 'at' an instruction's position, whether that instruction can run
   there instead of a yield (-1: whether a yield can). */
static int
handler_reach(PyCodeObject *co, le_code_t c, int from, int at)
{
    int units = c.size / LE_UNIT, top = 0, pos, u, reach = 0;
    /* per code unit, on the heap: a function's code can be longer than
       the C stack */
    int *work = PyMem_Malloc((units + 1) * (sizeof(int) + 3));
    signed char *depth;
    unsigned char *handler, *queued;
    if (work == NULL)
        return 1; /* out of memory: it may */
    depth = (signed char *)(work + units + 1);
    handler = (unsigned char *)depth + units + 1;
    queued = handler + units + 1;
    memset(depth, -1, units + 1);
    memset(handler, 0, units + 1);
    memset(queued, 0, units + 1);
#if LE_HAS_EXCEPTION_TABLE
    {
        Py_ssize_t at = 0;
        le_handler_t h;
        while (le_handler_next(co, &at, &h)) {
            u = h.handler / LE_UNIT;
            handler[u] = 1;
            if (!queued[u] && (from < 0 || h.handler == from)) {
                depth[u] = 0;
                queued[u] = 1;
                work[top++] = u;
            }
        }
    }
#else
    (void)co;
#endif
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        pos = in.next;
        switch (in.op) {
            case SETUP_EXCEPT:
            case SETUP_FINALLY:
            case SETUP_WITH:
            case SETUP_ASYNC_WITH:
                u = in.target / LE_UNIT;
                handler[u] = 1;
                if (!queued[u] && (from < 0 || in.target == from)) {
                    depth[u] = 0;
                    queued[u] = 1;
                    work[top++] = u;
                }
        }
    }
    while (top > 0) {
        le_instr_t in;
        int next[2], n = 0, d, k;
        u = work[--top];
        queued[u] = 0;
        d = depth[u];
        in = le_instr(c, u * LE_UNIT);
        if (at >= 0 && u * LE_UNIT <= at && at < in.next) {
            reach = 1;
            goto done;
        }
        switch (in.op) {
            /* a handler may go on after a yield in it */
            case YIELD_VALUE:
            case YIELD_FROM:
                if (at < 0) {
                    reach = 1;
                    goto done;
                }
                next[n++] = in.next;
                break;
            /* the handler's end, or a jump out of it that unwinds it;
               a throw's into yield from ends at CLEANUP_THROW, which takes
               the exception off the stack and re-raises it or goes on; an
               async for's END_ASYNC_FOR ends its loop, the handler popped,
               or raises again */
            case CLEANUP_THROW:
            case END_ASYNC_FOR:
            case POP_EXCEPT:
            case RETURN_VALUE:
            case RETURN_CONST:
            case RAISE_VARARGS:
            case BREAK_LOOP:
#if LE_HAS_OPCODE_RERAISE
            case RERAISE:
#endif
                break;
            case END_FINALLY:
                if (d > 0) {
                    d--;
                    next[n++] = in.next;
                }
                break;
            case JUMP_ABSOLUTE:
            case JUMP_FORWARD:
            case CONTINUE_LOOP:
                next[n++] = in.target;
                break;
            default:
                if (in.target >= 0)
                    next[n++] = in.target;
                next[n++] = in.next;
        }
        for (k = 0; k < n; k++) {
            int v = next[k] / LE_UNIT, dv;
            if (next[k] >= c.size)
                continue;
            dv = d + handler[v];
            if (dv > CO_MAXBLOCKS)
                dv = CO_MAXBLOCKS;
            if (dv > depth[v]) {
                depth[v] = dv;
                if (!queued[v]) {
                    queued[v] = 1;
                    work[top++] = v;
                }
            }
        }
    }
done:
    PyMem_Free(work);
    return reach;
}

static int
yields_in_handler(PyCodeObject *co, le_code_t c)
{
    return handler_reach(co, c, -1, -1);
}

#if LE_HAS_OPCODE_BREAK_LOOP
/* whether a return, break or continue can leave a finally block's body,
   which LeJIT enters with a pseudo-exception (pycompiler.c's unwind loop),
   which no frame going on in ceval can hold */
static int
leaves_finally(le_code_t c)
{
    int pos, end = -1;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        pos = in.next;
        switch (in.op) {
            case SETUP_FINALLY:
            case SETUP_WITH:
            case SETUP_ASYNC_WITH:
                if (in.target > end)
                    end = in.target;
                break;
            case RETURN_VALUE:
            case BREAK_LOOP:
            case CONTINUE_LOOP:
                if (in.next <= end)
                    return 1;
        }
    }
    return 0;
}
#endif

/* a coroutine body's yields where a handler is live: CPython keeps the
   handled exception in the coroutine, so any handler that can await runs
   in ceval (psyco_handler_awaits); not where that can't take the frame */
static int
handler_yields_kept(PyCodeObject *co, le_code_t c)
{
#if LE_HAS_OPCODE_BREAK_LOOP
    return !yields_in_handler(co, c) || !leaves_finally(c);
#else
    (void)co;
    (void)c;
    return 1;
#endif
}

/* whether the handler at 'handler' in a coroutine's body can await, which
   makes it run in ceval (handler_yields_kept) */
DEFINEFN int
psyco_handler_awaits(PyCodeObject *co, int handler)
{
#if !LE_HAS_EXCEPTION_TABLE
    return (co->co_flags & (CO_COROUTINE | CO_ASYNC_GENERATOR)) &&
           handler_reach(co, le_code(co), handler, -1);
#else
    (void)co;
    (void)handler;
    return 0;
#endif
}

/* whether an async generator's body can run compiled: as a coroutine's,
   where its yields can wrap their values */
static int
async_gens_compiled(void)
{
    return psyco_async_gen_wrapper != NULL;
}

/* whether the body of 'co', a plain generator, a coroutine or an async
   generator, can run compiled in its own frame: where handlers have
   blocks, no yield inside an exception handler, whose stack and blocks
   LeJIT keeps apart from the frame's (an EXCEPT_HANDLER block, a finally
   block's pseudo-exception); a coroutine's handlers that can await run in
   ceval instead (handler_yields_kept). With an exception table, a
   handler's state is items on the frame's stack, and a pause moves the
   exception it handles to the generator, where ceval's keeps it
   (pycompiler.c:pause_exc_swap). A types.coroutine generator's body is a
   plain generator's. */
static int
body_compilable(PyCodeObject *co, le_code_t *c)
{
    int kind =
        co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR);
    if (kind == CO_ASYNC_GENERATOR && !async_gens_compiled())
        return 0;
    if (le_code_prepare(co) < 0) {
        PyErr_Clear(); /* out of memory: runs interpreted */
        return 0;
    }
    *c = le_code(co);
    if (LE_HAS_EXCEPTION_TABLE)
        return 1;
    if (kind != CO_GENERATOR)
        return handler_yields_kept(co, *c);
    return !yields_in_handler(co, *c);
}

/* the code of a generator or coroutine whose body can run compiled,
   resumed at each yield through the eval hook (eval_hook.c:face_run), its
   state kept in its frame between resumes (body_compilable) */
DEFINEFN int
psyco_is_resumable_generator(PyCodeObject *co)
{
    le_code_t c;
    return body_compilable(co, &c);
}

/* whether the instruction at 'pos' may run inside an exception handler
   (handler_reach): in a coroutine's body that can run as a call
   (psyco_is_startable_coroutine), or where a resumed frame holds a
   handler's lasti as a tagged int (pycompiler.c:stack_words_taken) */
DEFINEFN int
psyco_in_handler(PyCodeObject *co, int pos)
{
#if !LE_HAS_EXCEPTION_TABLE || LE_HAS_TAGGED_LASTI
    return handler_reach(co, le_code(co), -1, pos);
#else
    (void)co;
    (void)pos;
    return 0;
#endif
}

#if LE_HAS_EXCEPTION_TABLE
/* whether the instruction at 'at' runs in the handler at 'h', once its
   PUSH_EXC_INFO has saved the handled exception before it at stack
   position 'saved': reached from there by plain flow, or by an exception
   to a handler that keeps that position, before the handler's own
   POP_EXCEPT ('nested' counts those of the handlers entered meanwhile) */
static int
handles_at(PyCodeObject *co, le_code_t c, int h, int saved, int at)
{
    int units = c.size / LE_UNIT, top = 0, u, reach = 0;
    int *work = PyMem_Malloc((units + 1) * (sizeof(int) + 1));
    signed char *nested;
    if (work == NULL)
        return 0; /* out of memory: taken as not */
    nested = (signed char *)(work + units + 1);
    memset(nested, -1, units + 1);
    u = le_instr(c, h).next / LE_UNIT;
    nested[u] = 0;
    work[top++] = u;
    while (top > 0) {
        le_instr_t in;
        le_handler_t e;
        int next[3], depth[3], n = 0, d, k, f;
        u = work[--top];
        d = nested[u];
        in = le_instr(c, u * LE_UNIT);
        if (u * LE_UNIT <= at && at < in.next) {
            reach = 1;
            break;
        }
        f = le_op_flags(in.op);
        if (in.op == POP_EXCEPT) {
            if (d == 0)
                continue;
            next[n] = in.next;
            depth[n++] = d - 1;
        }
        else if (in.op == PUSH_EXC_INFO) {
            next[n] = in.next;
            depth[n++] = d + 1;
        }
        else if (!(f & LE_OPF_STOPS)) {
            if (in.target >= 0) {
                next[n] = in.target;
                depth[n++] = d;
            }
            if (!(f & LE_OPF_JUMPS)) {
                next[n] = in.next;
                depth[n++] = d;
            }
        }
        if (le_handler_find(co, u * LE_UNIT, &e) && e.depth > saved) {
            next[n] = e.handler;
            depth[n++] = d;
        }
        for (k = 0; k < n; k++) {
            int v = next[k] / LE_UNIT;
            if (next[k] >= c.size || nested[v] >= 0 || depth[k] > CO_MAXBLOCKS)
                continue;
            nested[v] = (signed char)depth[k];
            work[top++] = v;
        }
    }
    PyMem_Free(work);
    return reach;
}
#endif

/* the stack position where the outermost handler running the instruction
   at 'at' in 'co' keeps the exception handled before it (PUSH_EXC_INFO's
   saved one), or -1 if no handler runs it; where handlers are blocks,
   their EXCEPT_HANDLER blocks say it instead */
DEFINEFN int
psyco_handled_saved(PyCodeObject *co, int at)
{
#if LE_HAS_EXCEPTION_TABLE
    le_code_t c = le_code(co);
    Py_ssize_t i = 0;
    le_handler_t h;
    int found = -1, last = -1;
    while (le_handler_next(co, &i, &h)) {
        int saved = h.depth + h.lasti;
        if (h.handler == last || (found >= 0 && saved >= found) ||
            le_instr(c, h.handler).op != PUSH_EXC_INFO)
            continue;
        last = h.handler;
        if (handles_at(co, c, h.handler, saved, at))
            found = saved;
    }
    return found;
#else
    (void)co;
    (void)at;
    return -1;
#endif
}

/* the code of a coroutine whose body can run as a call when it is awaited
   as soon as it is made (psyfunc.c:psyco_coro_start), and become compact
   where it pauses (generators.h:le_gen_pause_t); where handlers have
   blocks, none that can await, which would run in ceval
   (psyco_handler_awaits) */
DEFINEFN int
psyco_is_startable_coroutine(PyCodeObject *co)
{
    le_code_t c;
    return LE_HAS_GEN_NEW_AROUND_FRAME && (co->co_flags & CO_COROUTINE) &&
           body_compilable(co, &c) &&
           (LE_HAS_EXCEPTION_TABLE || !yields_in_handler(co, c));
}

DEFINEFN co_report_t *
psyco_get_merge_points(PyCodeObject *co)
{
    le_code_extra_t *x = le_code_extra(co);
    if (x == NULL) {
        PyErr_Clear(); /* out of memory: just don't compile */
        return NULL;
    }
    if (x->merge_points != NULL)
        return x->merge_points;
    return psyco_analyse_code(co, x);
}

DEFINEFN __attribute__((noinline)) co_report_t *
psyco_analyse_code(PyCodeObject *co, le_code_extra_t *x)
{
    if (x->merge_points == NULL && !x->unsupported) {
        co_report_t *report;
        bool unsupported;
        LE_COMPILE_BEGIN(LE_ENTER_ANALYSE);
        report = _build_merge_points(co, &unsupported);
        LE_COMPILE_END(LE_ENTER_ANALYSE);
        if (report == NULL) {
            if (unsupported)
                x->unsupported = 1;
            else
                PyErr_Clear(); /* out of memory: a later call tries again */
            return NULL;
        }
        x->merge_points = report;
    }
    return x->merge_points;
}

DEFINEFN mergepoint_t *
psyco_next_merge_point(co_report_t *mergepoints, int position)
{
    mergepoint_t *mp = mergepoints->first;
    /* the array ends with a sentinel whose bytecode_position is -1; stop
       there rather than walking past it */
    while (mp->bytecode_position >= 0 && mp->bytecode_position < position) {
        mp++;
    }
    return mp;
}

DEFINEFN mergepoint_t *
psyco_first_merge_point(co_report_t *mergepoints)
{
    return mergepoints->first;
}

/* The report 'mergepoints' seen with no merge points, only its sentinel:
   for an inlined frame (pycompiler.c:pyc_data_build), whose state no
   merge point may snapshot. Its breaker checks and flags are the
   report's own. */
DEFINEFN co_report_t *
psyco_inline_merge_points(co_report_t *mergepoints)
{
    return &mergepoints->report->inline_view;
}

DEFINEFN co_report_t *
psyco_site_merge_points(co_report_t *parent, int at, PyCodeObject *co)
{
    co_report_t *mps = psyco_get_merge_points(co);
    report_t *report = mps->report;
    long serial = le_code_extra(co)->serial;
    mergepoint_t *mp;
    site_t *site;
    int i, ndead = 0;
    size_t size;
    int *dead;
    for (site = parent->sites; site != NULL; site = site->next)
        if (site->at == at && site->serial == serial)
            return &site->view;
    for (i = 0; i < report->mergepoint_count; i++)
        ndead += report->mergepoints[i].ndead;
    size = sizeof(site_t) + report->mergepoint_count * sizeof(mergepoint_t) +
           ndead * sizeof(int);
    site = PyMem_Calloc(1, size);
    if (site == NULL)
        OUT_OF_MEMORY();
    site->at = at;
    site->serial = serial;
    site->view.report = report;
    site->view.first = site->mergepoints;
    dead = (int *)&site->mergepoints[report->mergepoint_count + 1];
    for (i = 0; i <= report->mergepoint_count; i++) {
        const int *from;
        mp = &site->mergepoints[i];
        mp->bytecode_position = report->mergepoints[i].bytecode_position;
        mp->loop_head = report->mergepoints[i].loop_head;
        if (i == report->mergepoint_count)
            break;
        from = mp_dead(&report->mergepoints[i], &mp->ndead);
        memcpy(dead, from, mp->ndead * sizeof(int));
        mp->dead_at = (int)(dead - (int *)mp);
        dead += mp->ndead;
    }
    site->next = parent->sites;
    parent->sites = site;
    return &site->view;
}

DEFINEFN void
psyco_site_blocks(co_report_t *v, PyCodeObject *co, int *most)
{
    long serial = le_code_extra(co)->serial;
    site_t *site;
    for (site = v->sites; site != NULL; site = site->next) {
        if (site->serial == serial) {
            mergepoint_t *mp;
            for (mp = site->view.first; mp->bytecode_position >= 0; mp++) {
                int *m = &most[mp - site->view.first];
                if (mp->blocks > *m)
                    *m = mp->blocks;
            }
        }
        psyco_site_blocks(&site->view, co, most);
    }
}

DEFINEFN int
psyco_inline_loop_blocks(co_report_t *mergepoints)
{
    return mergepoints->report->loop_blocks;
}

DEFINEFN int
psyco_inline_pause_head(co_report_t *mergepoints, int pos, int *place,
                        bool *push)
{
    report_t *report = mergepoints->report;
    int k;
    for (k = 0; k < report->inline_heads; k++)
        if (report->inline_pauses[k].head == pos) {
            *place = report->inline_pauses[k].place;
            *push = report->inline_pauses[k].push;
            return k;
        }
    return -1;
}

DEFINEFN int
psyco_inline_pause_heads(co_report_t *mergepoints)
{
    return mergepoints->report->inline_heads;
}

DEFINEFN int
psyco_inline_places(co_report_t *mergepoints)
{
    return mergepoints->report->inline_places;
}

DEFINEFN mergepoint_t *
psyco_exact_merge_point(co_report_t *mergepoints, int position)
{
    mergepoint_t *mp = psyco_next_merge_point(mergepoints, position);
    if (mp->bytecode_position == position) {
        return mp;
    }
    return NULL;
}

DEFINEFN int
psyco_mp_flags(co_report_t *mergepoints)
{
    return mergepoints->report->flags;
}

DEFINEFN void
psyco_mp_not_inlinable(co_report_t *mergepoints)
{
    mergepoints->report->flags &= ~MP_FLAGS_INLINABLE;
}

DEFINEFN int
psyco_inline_weight(co_report_t *mergepoints)
{
    return mergepoints->report->inline_weight;
}

DEFINEFN int *
psyco_fuse_stopped(co_report_t *mergepoints)
{
    return &mergepoints->report->fuse_stopped;
}

DEFINEFN int
psyco_breaker_check_at(co_report_t *mergepoints, int position)
{
    return mergepoints->report->breaker_checks[position / 2];
}
