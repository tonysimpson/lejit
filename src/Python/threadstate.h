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
       frame is in no known call (a stub, a kept frame's return). An entry
       from C into compiled code saves it and puts it back on the way out.
       It is stale while compiled-to-compiled calls and other calls run,
       when only this thread can read it, and nothing walks. */
    uintptr_t current_frame;
    /* the frame base of the innermost glue that entered compiled code from
       C and has not returned (processor.h:LE_GLUE_ENTRY_AT), or 0 */
    uintptr_t entry;
    /* Each compiled call compares the stack pointer with this; below it,
       the call asks le_call_guard (settings.h) what to do. It is
       c_stack_low, or UINTPTR_MAX, which no stack pointer passes, while a
       changed setting is waiting to be seen, the settings need every call
       checked, or the thread isn't listed. */
    uintptr_t c_stack_soft_limit;
    /* where c_stack_soft_limit is while nothing is waiting: below it a
       call goes the checked way. Half way down the stack the thread is on
       where compiled calls move to stack segments (segments.c), else the
       stack's lowest usable byte plus twice CPython's margin, as CPython
       3.14's soft limit; 0 where the bounds aren't known */
    uintptr_t c_stack_low;
    /* the settings version (settings.h) this thread last saw */
    uint64_t settings_seen;
    /* and the last for which its running frames were handed to ceval
       if a tool was on (settings.c:le_eval_breaker_run) */
    uint64_t handoff_seen;
    /* the thread state it is listed under, or NULL while it isn't */
    PyThreadState *tstate;
    /* what compiled code run from C returned when its value was a shape
       (returns.h): the context, the object word of an object context, and
       the parts */
    long returned[2 + 6];
} le_thread_state;

/* the offsets from the thread pointer of this thread's current_frame,
   entry and c_stack_soft_limit, the same for every thread */
EXTERNVAR long le_current_frame_at, le_thread_entry_at,
    le_thread_soft_limit_at;
/* the offset from the thread pointer of this thread's 'returned' */
EXTERNVAR long le_returned_at;

EXTERNVAR _Thread_local le_thread_state le_thread_state_here
    __attribute__((tls_model("initial-exec")));

/* this thread's */
static inline le_thread_state *
le_thread_state_get(void)
{
    return &le_thread_state_here;
}

/* c_stack_low of this thread's set to 'low', and c_stack_soft_limit with
   it unless that is waiting at UINTPTR_MAX */
static inline void
le_thread_stack_low_set(uintptr_t low)
{
    le_thread_state_here.c_stack_low = low;
    if (le_thread_state_here.c_stack_soft_limit != UINTPTR_MAX)
        le_thread_state_here.c_stack_soft_limit = low;
}

/* lists this thread's under 'tstate', its current thread state */
EXTERNFN void
le_thread_state_list(PyThreadState *tstate);

/* At each entry from C into compiled code: this thread's is listed under
   its current thread state, which a thread that ran no compiled code
   yet, or was given a new thread state since, isn't. */
static inline void
le_thread_state_enter(void)
{
    PyThreadState *tstate = PyThreadState_GET();
    if (le_thread_state_here.tstate != tstate)
        le_thread_state_list(tstate);
}

/* the one of the thread whose state is 'tstate', or NULL if that thread
   has run no compiled code */
EXTERNFN le_thread_state *
le_thread_state_of(PyThreadState *tstate);

/* the next after 'ts' of the main interpreter's threads that have one,
   in the order of PyThreadState_Next; the first if 'ts' is NULL, NULL
   after the last */
EXTERNFN le_thread_state *
le_thread_state_next(le_thread_state *ts);

#endif /* LE_THREADSTATE_H */
