/* LeJIT's own state for each thread, as CPython's PyThreadState is
   CPython's: kept in thread-local storage, so compiled code reaches it
   with one move relative to %fs, and listed by thread state, so any
   thread can find another's. */
#ifndef LE_THREADSTATE_H
#define LE_THREADSTATE_H

#include "../psyco.h"

typedef struct le_thread_state_s {
    /* where the frame base of the innermost compiled frame that called
       C that can run Python is, just above that call's return address
       (x64/iencoding.h:STORE_CURRENT_FRAME), stored by compiled code at
       each such call, and at a call to C that runs none where a frame
       walk can come from a collection; 0 where the innermost compiled
       frame is in no known call (a stub, a hand-off's return). An entry
       from C into compiled code saves it and puts it back on the way out.
       It is stale while compiled-to-compiled calls and other calls run,
       when only this thread can read it, and nothing walks. */
    uintptr_t current_frame;
    /* the frame base of the innermost glue that entered compiled code from
       C and has not returned (processor.h:LE_GLUE_ENTRY_AT), or 0 */
    uintptr_t entry;
    /* Each compiled call compares the stack pointer with this; below it,
       the call asks le_call_guard (settings.h) what to do. It is the
       higher of c_stack_low and depth_low, or UINTPTR_MAX, which no stack
       pointer passes, while a changed setting is waiting to be seen, the
       settings need every call checked, or the thread isn't listed. */
    uintptr_t c_stack_soft_limit;
    /* where c_stack_soft_limit is while nothing is waiting: below it a
       call goes the checked way. Half way down the stack the thread is on
       where compiled calls move to stack segments (segments.c), else the
       stack's lowest usable byte plus twice CPython's margin, as CPython
       3.14's soft limit; 0 where the bounds aren't known */
    uintptr_t c_stack_low;
    /* the lowest stack pointer an entry from C into compiled code or a
       frame of LeJIT's eval hook may run at, below which it raises
       RecursionError (mechanisms/recursion.h:le_stack_refused): the
       lowest usable byte of the stack it is on, the thread's or a
       segment, plus twice LE_STACK_MARGIN, as CPython 3.14's soft limit;
       0 where the bounds aren't known */
    uintptr_t c_stack_floor;
    /* Where a new Python level could first pass the recursion limit
       (mechanisms/recursion.h, depth section), as if every machine frame
       below were LeJIT's smallest (LE_FRAME_STACK, LE_FRAME_LEVELS):
       placed by the innermost entry from C
       into compiled code, from the levels the limit leaves it, and moved
       on, never past c_stack_low, by a compiled call below it that counts
       the depth and finds room. 0 while no entry has placed it. */
    uintptr_t depth_low;
    /* the recursion limit depth_low was placed for: one changed since
       moves it by as many levels (mechanisms/recursion.h:
       le_depth_limit_seen) */
    int depth_limit;
    /* the current_frame of the innermost entry from C, while it runs
       (mechanisms/recursion.h:le_depth_count): the compiled levels out from
       there are never counted */
    uintptr_t counted_frame;
    /* the frame base of the compiled frame whose call le_depth_move_on
       last found at the limit, or 0, the entry it ran under, and the
       levels since that entry it found there, which the entry from C that
       frame's real call makes counts (mechanisms/recursion.h:
       le_depth_count) */
    uintptr_t limit_base, limit_entry;
    int limit_levels;
    /* What the last count of the levels ceval's count lacks for a moved
       depth_low found (frames.c:psyco_levels_uncounted_since), so that the
       next stops there: the frame base of the innermost compiled frame it
       walked, the two words there (its return address and its caller's
       frame base), the levels out from that frame, and the entry and
       counted_frame it held for. While it is kept, le_walked_stub
       (x64/iprocessor.c) stands in the frame's return address, so that
       its return forgets it: walked_base is 0 for none, and each entry
       from C forgets it (frames.c:psyco_walked_forget). */
    uintptr_t walked_base, walked_words[2], walked_entry, walked_counted;
    int walked_outer;
    /* the settings version (settings.h) this thread last saw */
    uint64_t settings_seen;
    /* and the last for which its running frames were handed to ceval
       if a tool was on (settings.c:le_eval_breaker_run) */
    uint64_t handoff_seen;
    /* the thread state it is listed under, or NULL while it isn't */
    PyThreadState *tstate;
    /* what compiled code run from C returned when its value was a shape
       (returns.h): the context, the object word of an object context, and
       the registers its parts are in (x64/iencoding.h:LE_RETURN_SLOTS) */
    long returned[2 + 12];
    /* while compiled code has released the GIL around a direct call of C
       (mechanisms/gil.h), the call that released it as current_frame
       found it: its return address and the frame base above it, which
       the calls made until the GIL is taken back overwrite, then the
       entry it was made under; [1] is 0 otherwise (le_thread_walk_from).
       An entry from C in between keeps it (x64/iprocessor.c:
       psyco_processor_run). */
    uintptr_t released_call[3];
    /* while a standin's frame runs in ceval, the trace and profile
       functions its filters stand in front of (frames.c:standin_hidden) */
    void *standin_trace, *standin_profile;
} le_thread_state;

/* the offsets from the thread pointer of this thread's current_frame,
   entry, c_stack_soft_limit and depth_low, the same for every thread */
EXTERNVAR long le_current_frame_at, le_thread_entry_at,
    le_thread_soft_limit_at, le_thread_depth_low_at;
/* the offsets from the thread pointer of this thread's walked_base and of
   the return address le_walked_stub stands in for */
EXTERNVAR long le_thread_walked_base_at, le_thread_walked_ret_at;
/* the offset from the thread pointer of this thread's 'returned' */
EXTERNVAR long le_returned_at;

/* depth_low is placed as if every compiled machine frame below took the
   least any can, LE_FRAME_STACK bytes, and held the most Python levels
   one can, LE_FRAME_LEVELS: the frame and the frames inlined in it, which
   take no stack of their own. LE_FRAME_STACK is the frame's return
   address and the frame base its caller pushes above it: so a frame's
   calls and inlined frames compare stack pointers at or below its frame
   base, and its callee's frame base is at least LE_FRAME_STACK below its
   own. A call
   out of a generator's body pushes its frame base and arguments
   on the thread's stack (x64/iencoding.c:body_call_words), and leaves
   more than that there above its callee. Where frames take more, the levels
   reach depth_low before the limit, and the call that reaches it counts the
   real depth and moves it on (mechanisms/recursion.h:le_depth_move_on). */
/* CPython's stack margin on x86-64 (Include/internal/pycore_ceval.h:
   _PyOS_STACK_MARGIN_BYTES) */
#define LE_STACK_MARGIN (2048 * sizeof(void *))
#define LE_FRAME_STACK 16
#define LE_FRAME_LEVELS (LE_INLINE_DEPTH + 1)

EXTERNVAR _Thread_local le_thread_state le_thread_state_here
    __attribute__((tls_model("initial-exec")));

/* this thread's */
static inline le_thread_state *
le_thread_state_get(void)
{
    return &le_thread_state_here;
}

/* the current_frame a walk of thread 't' from another goes by: its
   released call's copy while compiled code's calls run without the GIL */
static inline uintptr_t
le_thread_walk_from(le_thread_state *t)
{
    return t->released_call[1] != 0 && t->released_call[2] == t->entry
               ? (uintptr_t)&t->released_call[1]
               : t->current_frame;
}

/* where 'ts''s calls are checked while nothing is waiting */
static inline uintptr_t
le_thread_threshold(le_thread_state *ts)
{
    return ts->c_stack_low > ts->depth_low ? ts->c_stack_low : ts->depth_low;
}

/* c_stack_soft_limit of this thread's moved to le_thread_threshold, unless
   it is waiting at UINTPTR_MAX */
static inline void
le_thread_threshold_moved(void)
{
    if (le_thread_state_here.c_stack_soft_limit != UINTPTR_MAX)
        le_thread_state_here.c_stack_soft_limit =
            le_thread_threshold(&le_thread_state_here);
}

/* c_stack_low of this thread's set to 'low' */
static inline void
le_thread_stack_low_set(uintptr_t low)
{
    le_thread_state_here.c_stack_low = low;
    le_thread_threshold_moved();
}

/* depth_low of this thread's set to 'low' */
static inline void
le_thread_depth_low_set(uintptr_t low)
{
    le_thread_state_here.depth_low = low;
    le_thread_threshold_moved();
}

/* lists this thread's under 'tstate', its current thread state */
EXTERNFN void
le_thread_state_list(PyThreadState *tstate);

/* Wherever LeJIT first sees a thread, at each frame its eval hook runs
   and each entry from C into compiled code (a thread whose first Python
   is a compiled function called from C): this thread's is listed under
   its current thread state, which a new thread, or one given a new
   thread state since, isn't (le_thread_state_enter_as where the caller has
   it). */
static inline void
le_thread_state_enter_as(PyThreadState *tstate)
{
    if (le_thread_state_here.tstate != tstate)
        le_thread_state_list(tstate);
}
static inline void
le_thread_state_enter(void)
{
    le_thread_state_enter_as(PyThreadState_GET());
}

/* the one of the thread whose state is 'tstate', or NULL if LeJIT hasn't
   seen that thread run Python */
EXTERNFN le_thread_state *
le_thread_state_of(PyThreadState *tstate);

/* the next after 'ts' of the main interpreter's threads that have one,
   in the order of PyThreadState_Next; the first if 'ts' is NULL, NULL
   after the last */
EXTERNFN le_thread_state *
le_thread_state_next(le_thread_state *ts);

#endif /* LE_THREADSTATE_H */
