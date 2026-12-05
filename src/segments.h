#ifndef LE_SEGMENTS_H
#define LE_SEGMENTS_H
#include "psyco.h"

/* Signals never run on a stack segment: each thread that runs compiled
   code has an alternate signal stack, and every handler is installed
   with SA_ONSTACK. le_signals_init fixes the handlers at start, and
   PyOS_setsig where it leaves the flag out; le_signal_stack_init gives
   this thread its stack, once; le_signals_onstack fixes handlers
   installed since, at each collection (compact.c). */
EXTERNFN void
le_signal_stack_init(void);
EXTERNFN void
le_signals_onstack(void);

/* While compiled code runs on a segment, the offsets from the thread
   pointer of: the stack pointer each C call it makes runs below, on the
   thread's own stack (16-byte aligned; 0 off a segment, and while such a
   call runs); and the segment's low mark, which a direct call compiled
   for a segment compares the stack pointer with. */
EXTERNVAR long le_seg_c_sp_at, le_seg_low_at;
#if ALL_CHECKS
/* fn(arg) run with the stack pointer at 'top', the top of a segment whose
   lowest usable byte is 'base', as compiled code compiled for a segment
   runs (a test's way in: nothing else runs on such a segment yet) */
EXTERNFN void
le_segment_test_call(void (*fn)(void *), void *arg, char *base, char *top);
/* whether 'p' is on one of those segments */
EXTERNFN bool
le_on_test_segment(char *p);
#endif

#if LE_STACK_SEGMENTS
/* the offset from the thread pointer (%fs:0) of this thread's stack low
   mark: compiled code below it makes its next Python call through CPython
   on a segment (le_call_as_direct) */
EXTERNVAR long le_stack_low_at;
/* sets this thread's low mark, if not yet set */
EXTERNFN void
le_stack_init(void);
/* fn(a, b, c, d), a call through CPython that stands for one CPython makes
   with no C stack (a Python function's, as compiled code makes it
   directly, or one it can't): what fn returns. Made on a stack segment if
   the stack is below the low mark; CPython's entry's C units are given back
   for it, and the C stack it takes counts as a direct call's where a
   segment's room is carried (frames.c:psyco_direct_calls_size). */
EXTERNFN long
le_call_as_direct(void *fn, long a, long b, long c, long d);
/* one of those calls, on le_call_as_direct's C stack: a list per thread,
   innermost first */
/* the top of the stack segment the stack pointer 'sp' is on, or NULL if
   it is on none */
EXTERNFN char *
le_stack_top(char *sp);
/* whether this thread runs on a segment now */
EXTERNFN bool
le_stack_on_segment(void);
typedef struct le_direct_entry_s {
    struct le_direct_entry_s *next;
} le_direct_entry_t;
#endif

#if LE_GEN_SEGMENTS
/* Generators on their own stacks. A plain generator that compiled code
   makes and steps (a for loop, or a yield from's send, not a step through
   C) runs its body on a segment of its own
   (le_gen_seg_t at its base, the body's frames below its top): a step
   switches to it, and a yield switches back, the body's machine frame
   kept where it is. The record's gi_origin_or_finalizer, which no plain
   generator uses, holds the segment while it has one. Anything else that
   needs the record's frame spills it first (le_gen_seg_spill): the body
   is resumed once to store its words as a yield that leaves its machine
   frame does, and ends, its segment freed. A yield from in a body on a
   segment calls the generator it makes on the same segment, while there
   is room (le_gen_seg_call_code), so a chain of them pauses and resumes
   as one. */
typedef struct le_gen_seg_s {
    char *sp;             /* the body's stack pointer, paused; NULL while
                             it runs */
    code_t *resume;       /* where the body goes on */
    char *consumer_sp;    /* the stepping code's, while it runs */
    uintptr_t saved_c_sp; /* the thread's words it replaced */
    uintptr_t saved_low;
    struct le_gen_seg_s *saved_cur;
    uintptr_t low; /* the segment's low mark */
    /* while it runs, where on it a new Python level could first pass the
       recursion limit (Python/threadstate.h:depth_low); 0 for nowhere */
    uintptr_t depth_low;
    void *body_slot;  /* the body's own frame's slot */
    PyObject **owner; /* the record's word that names it */
    void *block;      /* the record's block, kept reachable */
    struct le_gen_seg_s *next_free;
    long in_use;
    /* while paused: the thread's exception state the innermost level
       linked, and how much the levels below the top counted on the
       recursion count; while it runs, the count as the top's step left it */
    void *exc_inner;
    long depth_extra;
    long depth_in;
} le_gen_seg_t;
/* where, from the segment, the frame base of the code stepping it is
   kept while the body runs: above the body's return address */
#define LE_GEN_SEG_BASE_AT (-6 * (long)sizeof(long))

/* where 'at' is on a generator's segment that is running, *low set to the
   segment's depth_low; false where it isn't */
EXTERNFN bool
le_gen_seg_depth_low(uintptr_t at, uintptr_t *low);
/* offsets from the thread pointer of the segment running now (or NULL)
   and of this thread's free list */
EXTERNVAR long le_gen_seg_cur_at, le_gen_seg_free_at;
/* the compiled entry of the record whose frame is 'f' at its start, run
   on a new segment: what the start's glue (iprocessor.c) asks for. The
   segment ready to be switched to, or NULL with the entry to call
   instead in 'entry'. */
typedef struct {
    le_gen_seg_t *seg;
    code_t *entry;
} le_gen_seg_begun_t;
EXTERNFN le_gen_seg_begun_t
le_gen_seg_begin(void *f, PyObject *sent);
/* the record 'rec' (a le_gen_record_t), off its segment if it is on one:
   its words in its frame and its segment freed */
EXTERNFN void
le_gen_seg_spill(PyObject *rec);
/* the segment whose body's own slot is 'slot', or NULL. The body's call
   returns, as far as frame walks go, where it went on the segment: to its
   stepping code, at 'consumer_sp' */
EXTERNFN le_gen_seg_t *
le_gen_seg_at(void *slot);
/* calls 'mark' with the code of each segment's body, and where it goes
   on (as frames.c:psyco_frames_running) */
EXTERNFN void
le_gen_segs_paused(void (*mark)(PyCodeObject **cos, int ncos, code_t *at,
                                void *arg),
                   void *arg);
/* The glue (x64/iprocessor.c). Each but the last is entered as compiled
   code calls a generator's entry on its frame: le_gen_seg_start_code with
   the frame and the value sent, starting the body on a new segment (or
   calling the start's own entry where it can't); le_gen_seg_resume_code
   with the segment and the value sent, the body's yield returning there
   with the value yielded. le_gen_seg_yield_code is jumped to by a yield
   with the value in RAX and the place to go on at in R11. The body's
   return goes to le_gen_seg_exit_code, which frees the segment and
   returns as the step's call. le_gen_seg_resume_c resumes from C. */
EXTERNVAR code_t *le_gen_seg_start_code, *le_gen_seg_resume_code,
    *le_gen_seg_yield_code, *le_gen_seg_exit_code, *le_gen_seg_call_code;
/* A yield from's first send, of a generator made there, from a body on a
   segment: le_gen_seg_call_code is called as the generator's entry on its
   frame, and calls on the same segment the entry le_gen_seg_call_entry
   gives, compiled for one. A yield of the generator called pauses the
   whole segment, as the top's yield does. */
EXTERNFN code_t *
le_gen_seg_call_entry(void *f);
EXTERNVAR PyObject *(*le_gen_seg_resume_c)(le_gen_seg_t *seg, PyObject *sent);
/* non-zero while le_gen_seg_spill resumes a segment */
EXTERNVAR int le_gen_seg_spilling;
#if ALL_CHECKS
/* segments begun, and spilled (lejit._core._stats) */
EXTERNVAR long le_stat_gen_segs[2];
#endif
#endif

#endif /* LE_SEGMENTS_H */
