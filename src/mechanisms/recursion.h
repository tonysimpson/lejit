#ifndef LE_MECHANISMS_RECURSION_H
#define LE_MECHANISMS_RECURSION_H
#include "../Python/pyruntime.h"
#include "../Python/threadstate.h"
#include "../Python/frames.h"
#include "../segments.h"
#if LE_HAS_PY_RECURSION_REMAINING
/* A thread counts down the Python calls it may still make, in
   py_recursion_remaining, apart from the C calls (c_recursion_remaining,
   or where it has none, Py_EnterRecursiveCall's test of the stack
   pointer);
   below 0 its check, the hidden _Py_CheckRecursiveCallPy, raises
   RecursionError, unless the thread is already raising one (its
   recursion_headroom). sys.setrecursionlimit sets the count for each
   thread. Included by psyfunc.c, eval_hook.c, frames.c and pycompiler.c
   after codegen.h and dispatcher.h.

   le_recursion_enter and le_recursion_leave count a frame
   entered from C on both counts, as ceval's entry does;
   le_recursion_suspend and le_recursion_resume give a C helper one more
   Python call that can't raise RecursionError. */
#elif LE_HAS_RECURSION_REMAINING
/* A thread counts down the Python calls it may still make, in
   recursion_remaining; at 0 it calls _Py_CheckRecursiveCall, which
   compares its depth with the interpreter's recursion_limit (that
   sys.setrecursionlimit changes) and raises RecursionError, or gives the
   thread more calls. Included by psyfunc.c, eval_hook.c, frames.c and
   pycompiler.c after codegen.h and dispatcher.h.

   le_recursion_enter and le_recursion_leave count a frame
   entered from C (eval_hook.c:LeCode_Run), as ceval counts every frame;
   le_recursion_suspend and le_recursion_resume give a C helper one more
   call that can't raise RecursionError. */
#elif LE_HAS_INTERP_RECURSION_LIMIT
/* A thread counts the Python calls it is in up, in recursion_depth, and
   compares the count with the interpreter's recursion_limit (internal:
   its address is Python/pyruntime.c's), which sys.setrecursionlimit
   changes. The overflow flag (overflowed, or
   recursion_headroom) is set only while RecursionError is raised, and only
   _Py_CheckRecursiveCall reads it, so leaving a call only counts it. Included
   by psyfunc.c, eval_hook.c, frames.c and pycompiler.c after codegen.h
   and dispatcher.h.

   le_recursion_enter and le_recursion_leave count a frame
   entered from C (eval_hook.c:LeCode_Run), as ceval counts every frame;
   le_recursion_suspend and le_recursion_resume give a C helper one more
   call that can't raise RecursionError. */
#else
/* A thread counts the Python calls it is in up, in recursion_depth, and
   compares the count with the exported _Py_CheckRecursionLimit, which
   sys.setrecursionlimit changes; overflowed, set by RecursionError, allows
   50 more calls until the depth is below the low-water mark. Included by
   psyfunc.c, eval_hook.c, frames.c and pycompiler.c after codegen.h and
   dispatcher.h.

   le_recursion_enter and le_recursion_leave count a frame
   entered from C (eval_hook.c:LeCode_Run), as ceval counts every frame;
   le_recursion_suspend and le_recursion_resume give a C helper one more
   call that can't raise RecursionError. */
#endif
#if LE_HAS_PY_RECURSION_REMAINING
static int
cimpl_check_recursive_call(void);
/* ceval's entry takes two from the C count where there is one (its
   PY_EVAL_C_STACK_UNITS), the second by Py_EnterRecursiveCall's test, and
   one from the Python count, as _Py_EnterRecursivePy. Where the C check
   measures the stack instead, a level of LeJIT's takes less of it than
   ceval's would, so the difference is charged as if taken: added to the
   thread's soft limit while the level runs (eval_hook.c measures it), so
   that RecursionError comes at about the depth it does in CPython, and
   CPython's own tests below see the same. */
#if LE_HAS_C_RECURSION_REMAINING
#define LE_C_RECURSION_TAKE(ts) ((ts)->c_recursion_remaining--)
#define LE_C_RECURSION_GIVE(ts) ((ts)->c_recursion_remaining++)
#elif LE_HAS_C_STACK_SOFT_LIMIT
/* eval_hook.c: what a frame entered through the hook is charged, and what
   compiled code that stands in for C running a frame, each way
   (codegen.h's le_through_c), is */
extern long le_c_entry_charge, le_c_step_charge[LE_C_WAYS];
#define LE_C_SOFT_LIMIT(ts) \
    (*(uintptr_t *)((char *)(ts) + le_c_stack_soft_limit_at))
#define LE_C_RECURSION_TAKE(ts) (LE_C_SOFT_LIMIT(ts) += le_c_entry_charge)
#define LE_C_RECURSION_GIVE(ts) (LE_C_SOFT_LIMIT(ts) -= le_c_entry_charge)
#else
#define LE_C_RECURSION_TAKE(ts) ((void)(ts))
#define LE_C_RECURSION_GIVE(ts) ((void)(ts))
#endif
/* Py_EnterRecursiveCall's test and Py_LeaveRecursiveCall's count, in
   place where they would neither raise nor call the check: while the C
   count is above 0, or the stack pointer is above the thread's soft limit
   (below it CPython's own test decides) */
#if LE_HAS_C_RECURSION_REMAINING
#define LE_C_RECURSION_ENTER(ts)                                          \
    ((ts)->c_recursion_remaining > 0 ? ((ts)->c_recursion_remaining--, 0) \
                                     : Py_EnterRecursiveCall(""))
#define LE_C_RECURSION_LEAVE(ts) ((ts)->c_recursion_remaining++)
#elif LE_HAS_C_STACK_SOFT_LIMIT
#define LE_C_RECURSION_ENTER(ts)                                    \
    ((uintptr_t)__builtin_frame_address(0) < LE_C_SOFT_LIMIT(ts) && \
     Py_EnterRecursiveCall(""))
#define LE_C_RECURSION_LEAVE(ts) ((void)(ts))
#else
#define LE_C_RECURSION_ENTER(ts) Py_EnterRecursiveCall("")
#define LE_C_RECURSION_LEAVE(ts) Py_LeaveRecursiveCall()
#endif
static inline int
le_recursion_enter(PyThreadState *ts)
{
    LE_C_RECURSION_TAKE(ts);
    if (LE_C_RECURSION_ENTER(ts)) {
        LE_C_RECURSION_GIVE(ts);
        return -1;
    }
    if (--ts->py_recursion_remaining < 0 && cimpl_check_recursive_call()) {
        LE_C_RECURSION_LEAVE(ts);
        LE_C_RECURSION_GIVE(ts);
        return -1;
    }
    return 0;
}
static inline void
le_recursion_leave(PyThreadState *ts)
{
    ts->py_recursion_remaining++;
    LE_C_RECURSION_LEAVE(ts);
    LE_C_RECURSION_GIVE(ts);
}
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
/* The function whose f(*a, **kw) call compiled code is making
   (pycompiler.c:psyco_ext_do_call_ex), or NULL: the frame of it that
   LeCode_Run enters next counts its level without testing the limit, as
   ceval's CALL_EX_PY does (le_recursion_enter_untested). The call clears
   it once made. */
EXTERNVAR PyObject *le_ex_callee;
#endif
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST || LE_HAS_SEND_GEN_SKIPS_RECURSION_TEST
/* le_recursion_enter, the Python count taken without its test */
static inline int
le_recursion_enter_untested(PyThreadState *ts)
{
    LE_C_RECURSION_TAKE(ts);
    if (LE_C_RECURSION_ENTER(ts)) {
        LE_C_RECURSION_GIVE(ts);
        return -1;
    }
    ts->py_recursion_remaining--;
    return 0;
}
#endif
#elif LE_HAS_INTERP_RECURSION_LIMIT || LE_HAS_RECURSION_REMAINING
/* Py_EnterRecursiveCall and Py_LeaveRecursiveCall in place: only an
   overflow calls C */
#if !LE_HAS_RECURSION_REMAINING
/* le_recursion_limit_address, kept by eval_hook.c:le_entry_install */
#define LE_KEEPS_RECURSION_LIMIT 1
extern int *le_recursion_limit;
#endif
static int
cimpl_check_recursive_call(void);
static inline int
le_recursion_enter(PyThreadState *ts)
{
#if LE_HAS_RECURSION_REMAINING
    return --ts->recursion_remaining < 0 && cimpl_check_recursive_call();
#else
    return ++ts->recursion_depth > *le_recursion_limit &&
           cimpl_check_recursive_call();
#endif
}
static inline void
le_recursion_leave(PyThreadState *ts)
{
#if LE_HAS_RECURSION_REMAINING
    ts->recursion_remaining++;
#else
    ts->recursion_depth--;
#endif
}
#else
static inline int
le_recursion_enter(PyThreadState *ts)
{
    (void)ts;
    return Py_EnterRecursiveCall("");
}
static inline void
le_recursion_leave(PyThreadState *ts)
{
    (void)ts;
    Py_LeaveRecursiveCall();
}
#endif
#ifndef LE_KEEPS_RECURSION_LIMIT
#define LE_KEEPS_RECURSION_LIMIT 0
#endif /* how many more Python levels the thread may enter before its count \
    reaches the limit, none of them tested against it */
static inline int
le_recursion_room(PyThreadState *ts)
{
#if LE_HAS_PY_RECURSION_REMAINING
    return ts->py_recursion_remaining;
#elif LE_HAS_RECURSION_REMAINING
    return ts->recursion_remaining;
#elif LE_HAS_INTERP_RECURSION_LIMIT
    return *le_recursion_limit - ts->recursion_depth;
#else
    return ts->overflowed ? 0 : _Py_CheckRecursionLimit - ts->recursion_depth;
#endif
}

/* the count compiled code changes, and by how much for one call */
#if LE_HAS_PY_RECURSION_REMAINING
#define LE_RECURSION_COUNT py_recursion_remaining
#define LE_RECURSION_STEP (-1)
#elif LE_HAS_RECURSION_REMAINING
#define LE_RECURSION_COUNT recursion_remaining
#define LE_RECURSION_STEP (-1)
#else
#define LE_RECURSION_COUNT recursion_depth
#define LE_RECURSION_STEP 1
#endif
static inline void
le_recursion_suspend(void)
{
    PyThreadState_GET()->LE_RECURSION_COUNT -= LE_RECURSION_STEP;
}
static inline void
le_recursion_resume(void)
{
    PyThreadState_GET()->LE_RECURSION_COUNT += LE_RECURSION_STEP;
}

/* Room for the C recursion a compile makes (PyObject_RichCompare and the
   like, which Py_EnterRecursiveCall counts), so that a compile started
   near the limit doesn't fail on it: this thread's count is given that
   many more calls while the compile runs. Where C recursion is counted
   apart from Python calls, the Python count protects nothing, and nothing
   is given. */
#define LE_COMPILE_HEADROOM 50
static inline void
le_compile_headroom_give(void)
{
#if !LE_HAS_PY_RECURSION_REMAINING
    PyThreadState_GET()->LE_RECURSION_COUNT -=
        LE_COMPILE_HEADROOM * LE_RECURSION_STEP;
#endif
}
static inline void
le_compile_headroom_take(void)
{
#if !LE_HAS_PY_RECURSION_REMAINING
    PyThreadState_GET()->LE_RECURSION_COUNT +=
        LE_COMPILE_HEADROOM * LE_RECURSION_STEP;
#endif
}

#if LE_HAS_PY_RECURSION_REMAINING
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyThreadState *)0)->py_recursion_remaining),
                   int),
               "LeJIT: py_recursion_remaining is counted as an int");
#elif LE_HAS_RECURSION_REMAINING
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyThreadState *)0)->recursion_remaining), int),
               "LeJIT: recursion_remaining is counted as an int");
#elif LE_HAS_INTERP_RECURSION_LIMIT
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyThreadState *)0)->recursion_depth), int),
               "LeJIT: recursion_depth is counted as an int");
#else
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyThreadState *)0)->recursion_depth), int) &&
                   __builtin_types_compatible_p(
                       __typeof__(((PyThreadState *)0)->overflowed), char),
               "LeJIT: recursion_depth is counted as an int and overflowed "
               "tested as a char");
#endif
#if LE_HAS_PY_RECURSION_REMAINING
/* _Py_CheckRecursiveCallPy (3.12 Python/ceval.c), on the count already
   taken, which it gives back when it raises */
static int
cimpl_check_recursive_call(void)
{
    PyThreadState *ts = PyThreadState_GET();
    if (ts->recursion_headroom) {
        if (ts->py_recursion_remaining < -50)
            Py_FatalError("Cannot recover from Python stack overflow.");
    }
    else if (ts->py_recursion_remaining <= 0) {
        ts->recursion_headroom++;
        PyErr_SetString(PyExc_RecursionError, LE_MSG_RECURSION_DEPTH);
        ts->recursion_headroom--;
        ts->py_recursion_remaining++;
        return -1;
    }
    return 0;
}
#elif LE_HAS_INTERP_RECURSION_LIMIT || LE_HAS_RECURSION_REMAINING
/* exported, declared in an internal header */
PyAPI_FUNC(int)
    _Py_CheckRecursiveCall(PyThreadState *tstate, const char *where);

static int
cimpl_check_recursive_call(void)
{
    return _Py_CheckRecursiveCall(PyThreadState_GET(), "");
}
#endif

typedef struct {
    int value;
} int_slot_t;
#define TSTATE_depth \
    FMUT(DEF_FIELD(PyThreadState, LE_RECURSION_COUNT, NO_PREV_FIELD))
#define INT_value FMUT(DEF_FIELD(int_slot_t, value, NO_PREV_FIELD))

/***************************************************************/
/***   Compiled levels, counted at entries from C              ***/

/* Compiled calls and inlined frames count nothing. Each compares the
   stack pointer with the thread's depth_low (threadstate.h): where the
   levels the limit leaves would run out if every machine frame were
   LeJIT's smallest, LE_FRAME_STACK bytes holding LE_FRAME_LEVELS levels.
   A compiled call that passes it asks le_call_guard
   (Python/settings.c), which counts the real depth (ceval's count and
   the levels it lacks, frames.c:psyco_levels_uncounted): with room for
   the callee, depth_low is placed again for the levels left and the call
   goes on direct (le_depth_move_on); at the limit, the call is the real one
   through C, whose entry raises RecursionError as ceval does. The moved
   mark is not put back as the call returns, for speed: a later run of
   levels that take more stack meets it sooner and moves it on, and one
   whose levels take less than those that moved it meets it late, so its
   RecursionError comes past the limit, by as much as the levels' sizes
   differ. It never goes past c_stack_low, so deep recursion still meets
   the machine stack's own limit.

   Each entry from C into compiled code places a mark of its own, for the
   levels it leaves, and puts the one before it back as it returns: the
   mark is only right for the stack the entry runs on.

   ceval's count is brought up to date only where it could matter: an
   entry from C (a frame ceval or compiled code runs, eval_hook.c) whose
   compiled caller made its C call below the thread's mark
   (le_depth_room_levels) adds the levels it lacks
   (frames.c:psyco_levels_uncounted) for as long as the entry runs, then
   counts its own level as ceval's would, raising RecursionError as ceval
   does, and places a new mark. Above the mark, no level can pass the
   limit, so the entry counts only its own level and places its mark for
   the levels the caller's left it. Every level a frame ceval runs makes
   goes through the eval hook and takes stack, so is held to the same
   mark. The C functions that read the count (sys.setrecursionlimit's
   test of the depth) run with it brought up to date wherever they are
   called (Python/settings.c:setter_ran). */
typedef struct {
    int levels;              /* added to the count */
    uintptr_t counted_frame; /* the thread's, before */
    uintptr_t depth_low;     /* the thread's, before */
    int depth_limit;         /* the thread's, before */
} le_depth_t;

/* the recursion limit of thread state 'ts', as sys.setrecursionlimit
   sets it */
static inline int
le_recursion_limit_now(PyThreadState *ts)
{
#if LE_HAS_PY_RECURSION_REMAINING
    return ts->py_recursion_limit;
#elif LE_HAS_RECURSION_REMAINING
    return ts->recursion_limit;
#elif LE_HAS_INTERP_RECURSION_LIMIT
    (void)ts;
    return *le_recursion_limit;
#else
    (void)ts;
    return _Py_CheckRecursionLimit;
#endif
}

/* The depth_low for 'left' more levels below a compiled frame whose
   calls and inlined frames compare stack pointers at or below 'top' (or
   below an entry from C at 'top'): the machine frames that many levels
   need at the least, LE_FRAME_LEVELS to a frame, below the frame at
   'top', each LE_FRAME_STACK below the last; above it, a frame holds no
   level past them. With fewer than LE_FRAME_LEVELS left, just above
   'top', so that the frame's own calls and inlined frames reach it. */
static inline uintptr_t
le_depth_low_for(uintptr_t top, long left)
{
    uintptr_t below =
        left > 0 ? (uintptr_t)(left / LE_FRAME_LEVELS) * LE_FRAME_STACK : 0;
    return below <= top ? top + 1 - below : 1;
}

/* this thread's depth_low moved by the levels the recursion limit of
   'ts' changed by since it was placed: by whole machine frames, down for
   those a raised limit adds, up for those a lowered one could take away.
   A setter of the limit trips every thread's threshold
   (Python/settings.c), so that le_call_guard calls this before a compiled
   call goes on. */
static inline void
le_depth_limit_seen(PyThreadState *ts)
{
    le_thread_state *t = le_thread_state_get();
    int limit = le_recursion_limit_now(ts);
    long levels = (long)limit - t->depth_limit;
    uintptr_t by;
    if (levels == 0)
        return;
    t->depth_limit = limit;
    if (t->depth_low == 0)
        return;
    if (levels > 0) {
        by = (uintptr_t)(levels / LE_FRAME_LEVELS) * LE_FRAME_STACK;
        le_thread_depth_low_set(t->depth_low > by ? t->depth_low - by : 1);
    }
    else {
        by = (uintptr_t)((-levels + LE_FRAME_LEVELS - 1) / LE_FRAME_LEVELS) *
             LE_FRAME_STACK;
        le_thread_depth_low_set(t->depth_low + by);
    }
}

/* the levels left where compiled code made the C call the thread's
   current_frame 'cf' says, on the thread's stack (a call from a
   generator's own stack runs there too), before the thread's depth_low:
   the frame making the call has taken all its LE_FRAME_LEVELS, each
   machine frame from there to depth_low holds as many, and one is the
   level the call enters (le_depth_low_for). 0 if none, LONG_MAX where
   there is no mark. */
static inline long
le_depth_room_levels(le_thread_state *t, uintptr_t cf)
{
    uintptr_t low = t->depth_low;
    long levels;
    if (cf == 0)
        return 0;
    if (low == 0)
        return LONG_MAX;
    if (cf <= low)
        return 0;
    levels = (long)((cf - low) / LE_FRAME_STACK) * LE_FRAME_LEVELS - 1;
    return levels > 0 ? levels : 0;
}

/* the levels ceval's count lacks added, until le_depth_uncount; none
   where no level could pass the limit, unless 'exact' */
static inline void
le_depth_count(PyThreadState *ts, le_depth_t *d, bool exact)
{
    le_thread_state *t = le_thread_state_get();
    int n;
    d->levels = 0;
    d->counted_frame = t->counted_frame;
    if (t->current_frame == t->counted_frame ||
        (!exact && le_depth_room_levels(t, t->current_frame) != 0))
        return;
    n = psyco_levels_uncounted();
    ts->LE_RECURSION_COUNT += n * LE_RECURSION_STEP;
    d->levels = n;
    t->counted_frame = t->current_frame;
}

static inline void
le_depth_uncount(PyThreadState *ts, le_depth_t *d)
{
    ts->LE_RECURSION_COUNT -= d->levels * LE_RECURSION_STEP;
    le_thread_state_get()->counted_frame = d->counted_frame;
#if !LE_HAS_PY_RECURSION_REMAINING && !LE_HAS_RECURSION_REMAINING && \
    !LE_HAS_INTERP_RECURSION_LIMIT
    /* the levels left, as Py_LeaveRecursiveCall leaves each */
    if (d->levels > 0 &&
        ts->recursion_depth <
            _Py_RecursionLimitLowerWaterMark(_Py_CheckRecursionLimit))
        ts->overflowed = 0;
#endif
}

/* The highest stack pointer that the compiled frame in the C call the
   thread's current_frame says compares at its calls and inlined frames,
   for le_depth_move_on: its frame base, the word just above the call
   (x64/iencoding.h:STORE_CURRENT_FRAME); or for a generator's body,
   whose frame base is on its segment, where its calls run on the
   thread's stack, just above the call (x64/iencoding.c:
   psyco_c_stack_enter). */
static inline uintptr_t
le_depth_caller_top(le_thread_state *t)
{
    uintptr_t cf = t->current_frame;
    uintptr_t base = *(uintptr_t *)cf;
    return base > cf && !le_gen_seg_holds(base) ? base : cf + 2 * sizeof(long);
}

/* An entry from C into compiled code: le_depth_count, then its own level
   counted (le_recursion_enter, or without the test where 'untested'), and
   depth_low placed for the levels left, from the stack pointer here,
   above the entry's compiled frames (le_depth_low_for). -1 with
   RecursionError set, nothing left counted. */
static inline __attribute__((always_inline)) int
le_depth_enter(PyThreadState *ts, le_depth_t *d, bool untested)
{
    le_thread_state *t = le_thread_state_get();
    uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    long room = 0;
    t->walked_base = 0;
    le_depth_limit_seen(ts);
    if (t->current_frame != t->counted_frame)
        room = le_depth_room_levels(t, t->current_frame);
    if (room == 0)
        le_depth_count(ts, d, true);
    else {
        d->levels = 0;
        d->counted_frame = t->counted_frame;
    }
#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST || LE_HAS_SEND_GEN_SKIPS_RECURSION_TEST
    if (untested ? le_recursion_enter_untested(ts) : le_recursion_enter(ts))
#else
    (void)untested;
    if (le_recursion_enter(ts))
#endif
    {
        le_depth_uncount(ts, d);
        return -1;
    }
    d->depth_low = t->depth_low;
    d->depth_limit = t->depth_limit;
    if (room == 0)
        room = le_recursion_room(ts);
    le_thread_depth_low_set(room == LONG_MAX ? 0 : le_depth_low_for(sp, room));
    return 0;
}

static inline void
le_depth_leave(PyThreadState *ts, le_depth_t *d)
{
    le_recursion_leave(ts);
    le_depth_uncount(ts, d);
    le_thread_state_get()->depth_limit = d->depth_limit;
    le_thread_depth_low_set(d->depth_low);
    le_depth_limit_seen(ts);
}

/* Where a compiled frame whose calls and inlined frames compare stack
   pointers at or below 'top' is to make a call below depth_low: the real
   depth counted, walking only the levels since the last such count
   (frames.c:psyco_levels_uncounted_since), so that deep recursion walks
   each level once, and with room for the callee and a level below it,
   depth_low placed for the levels left but one from there
   (le_depth_low_for), never past c_stack_low, and left there.
   False, with nothing moved, where the callee would take the last level
   or pass the limit, so that it is the real call: its entry brings
   ceval's count up to date for as long as it runs, and the C it calls
   that counts a level (a type's or a C function's call, before 3.12)
   raises RecursionError there as under ceval. */
static inline bool
le_depth_move_on(PyThreadState *ts, uintptr_t top)
{
    le_thread_state *t = le_thread_state_get();
    long room = le_recursion_room(ts), left = room;
    uintptr_t low;
    if (t->current_frame != t->counted_frame)
        left -= psyco_levels_uncounted_since();
    /* at the limit by the remembered count: by the exact one too */
    if (left < 2 && t->current_frame != t->counted_frame)
        left = room - psyco_levels_uncounted();
    if (left < 2)
        return false;
    low = le_depth_low_for(top, left - 1);
    le_thread_depth_low_set(low > t->c_stack_low ? low : t->c_stack_low);
    return true;
}

/* the test ceval makes as a frame starts, from C that compiled code
   calls, nothing left counted: -1 with RecursionError set */
static inline int
le_depth_test(PyThreadState *ts)
{
    le_depth_t d;
    int r;
    le_depth_count(ts, &d, false);
    r = le_recursion_enter(ts);
    if (r == 0)
        le_recursion_leave(ts);
    le_depth_uncount(ts, &d);
    return r;
}

/* le_recursion_room from C that compiled code calls, less the levels
   ceval's count lacks; or where depth_low says there are at least 'need'
   levels left, as many as it says */
static inline int
le_depth_room(PyThreadState *ts, int need)
{
    le_thread_state *t = le_thread_state_get();
    int room;
    if (t->current_frame != t->counted_frame &&
        le_depth_room_levels(t, t->current_frame) >= need)
        return need;
    room = le_recursion_room(ts);
    return t->current_frame == t->counted_frame
               ? room
               : room - psyco_levels_uncounted();
}

/* 'levels' added to ceval's count that take no stack (a chain of
   generators paused at yield from, eval_hook.c:chain_count): depth_low
   moved up as if each were a machine frame of its own, while they are
   counted */
static inline void
le_depth_levels_add(PyThreadState *ts, int levels)
{
    le_thread_state *t = le_thread_state_get();
    ts->LE_RECURSION_COUNT += levels * LE_RECURSION_STEP;
    if (t->depth_low != 0)
        le_thread_depth_low_set(t->depth_low + (long)levels * LE_FRAME_STACK);
}

#if LE_HAS_EX_CALL_SKIPS_RECURSION_TEST
typedef struct {
    long value;
} long_slot_t;
#define LONG_value FMUT(DEF_FIELD(long_slot_t, value, NO_PREV_FIELD))

/* le_ex_callee set to 'v', a function or 0: false with an exception set
   in 'po' */
static inline bool
ex_callee_store(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *vslot = vinfo_new(CompileTime_New((long)&le_ex_callee));
    bool ok = psyco_put_field(po, vslot, LONG_value, v);
    vinfo_decref(vslot, po);
    return ok;
}
#endif

/* adds 'delta' to the count 'df' of thread state 'vts': the new count */
static inline vinfo_t *
add_to_count(PsycoObject *po, vinfo_t *vts, defield_t df, long delta)
{
    vinfo_t *vdepth, *vnew;
    vdepth = psyco_get_field(po, vts, df);
    if (vdepth == NULL)
        return NULL;
    vnew = integer_add_i(po, vdepth, delta, true);
    vinfo_decref(vdepth, po);
    if (vnew == NULL)
        return NULL;
    if (psyco_put_field(po, vts, df, vnew))
        return vnew;
    vinfo_decref(vnew, po);
    return NULL;
}

#if LE_HAS_C_RECURSION_REMAINING || LE_HAS_C_STACK_SOFT_LIMIT
/* Where compiled code runs a frame that CPython runs from C (a generator
   consumed by sum() or stepped by next()), it also takes ceval's entry's
   C check, which a direct call (Python to Python, no C stack in CPython)
   doesn't. Inline: the C count less the units that way takes, below
   0, or the stack pointer at or below the thread's soft limit raised by
   the charge for that way through C, tests whether the check could fail;
   only then is it made in C, by le_recursion_enter's own C part. */
#define LE_C_RECURSION_CHECKED 1
#if LE_HAS_C_RECURSION_REMAINING
/* the units a level run 'through_c' takes: ceval's entry's two, and for
   send() one more, which the method descriptor's call takes for itself
   (Py_EnterRecursiveCall's test) before the entry */
#define LE_C_RECURSION_UNITS(through_c) (2 + ((through_c) == LE_C_SEND))
#define TSTATE_c_count \
    FMUT(DEF_FIELD(PyThreadState, c_recursion_remaining, NO_PREV_FIELD))
/* gives back what compiled code took for a level run 'through_c' */
#define LE_C_STEP_GIVE(ts, through_c) \
    ((ts)->c_recursion_remaining += LE_C_RECURSION_UNITS(through_c))
#else
#define LE_C_STEP_GIVE(ts, through_c) \
    (LE_C_SOFT_LIMIT(ts) -= le_c_step_charge[through_c])
#endif

/* the C part of le_recursion_enter, after compiled code took the units, or
   the charge, for a level run 'through_c' */
static int
cimpl_c_recursion_enter(long through_c)
{
    PyThreadState *ts = PyThreadState_GET();
#if LE_HAS_C_RECURSION_REMAINING
    LE_C_STEP_GIVE(ts, through_c);
    if (through_c == LE_C_SEND &&
        (ts->c_recursion_remaining > 0
             ? (ts->c_recursion_remaining--, 0)
             : Py_EnterRecursiveCall(" while calling a Python object")))
        return -1;
    LE_C_RECURSION_TAKE(ts);
    if (LE_C_RECURSION_ENTER(ts)) {
        LE_C_RECURSION_GIVE(ts);
        if (through_c == LE_C_SEND)
            LE_C_RECURSION_LEAVE(ts);
        return -1;
    }
#else
    if (Py_EnterRecursiveCall("")) {
        LE_C_STEP_GIVE(ts, through_c);
        return -1;
    }
#endif
    return 0;
}

/* adds 'delta' to the C count or soft limit of thread state 'vts': the new
   value */
static inline vinfo_t *
add_to_c_limit(PsycoObject *po, vinfo_t *vts, long delta)
{
#if LE_HAS_C_RECURSION_REMAINING
    return add_to_count(po, vts, TSTATE_c_count, delta);
#else
    vinfo_t *vlimit, *vnew;
    vlimit = psyco_get_field_offset(po, vts, FMUT(DEF_ARRAY(long, 0)),
                                    le_c_stack_soft_limit_at);
    if (vlimit == NULL)
        return NULL;
    vnew = integer_add_i(po, vlimit, delta, true);
    vinfo_decref(vlimit, po);
    if (vnew == NULL)
        return NULL;
    if (psyco_internal_putfld(po, FIELD_RESERVED_INDEX,
                              FMUT(DEF_ARRAY(long, 0)), vts,
                              le_c_stack_soft_limit_at, vnew))
        return vnew;
    vinfo_decref(vnew, po);
    return NULL;
#endif
}

/* takes the C units, or the charge, of a level run 'through_c' from thread
   state 'vts' (inline); the condition under which the C check could fail */
static inline condition_code_t
c_recursion_low(PsycoObject *po, vinfo_t *vts, int through_c)
{
    condition_code_t cc;
#if LE_HAS_C_RECURSION_REMAINING
    vinfo_t *vcount =
        add_to_c_limit(po, vts, -LE_C_RECURSION_UNITS(through_c));
    if (vcount == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, vcount, 0, Py_LT);
    vinfo_decref(vcount, po);
#else
    vinfo_t *vlimit, *vsp;
    vlimit = add_to_c_limit(po, vts, le_c_step_charge[through_c]);
    if (vlimit == NULL)
        return CC_ERROR;
    vsp = psyco_stack_pointer(po);
    if (vsp == NULL) {
        vinfo_decref(vlimit, po);
        return CC_ERROR;
    }
    cc = integer_cmp(po, vsp, vlimit, Py_LE | COMPARE_UNSIGNED);
    vinfo_decref(vsp, po);
    vinfo_decref(vlimit, po);
#endif
    return cc;
}

/* gives back what c_recursion_low took */
static inline bool
c_recursion_give(PsycoObject *po, vinfo_t *vts, int through_c)
{
#if LE_HAS_C_RECURSION_REMAINING
    vinfo_t *v = add_to_c_limit(po, vts, LE_C_RECURSION_UNITS(through_c));
#else
    vinfo_t *v = add_to_c_limit(po, vts, -le_c_step_charge[through_c]);
#endif
    if (v == NULL)
        return false;
    vinfo_decref(v, po);
    return true;
}
#else
#define LE_C_RECURSION_CHECKED 0
#endif

/* Where CPython enters a frame from C, the way 'through_c' (a generator
   consumed by sum()), that the compiled code makes directly: its C part
   in thread state 'vts' (c_recursion_low, and only where that could fail
   the check in C); the level itself counts nothing (le_depth_t). False
   with an exception set in 'po'. */
static inline bool
c_level_enter(PsycoObject *po, vinfo_t *vts, int through_c)
{
#if LE_C_RECURSION_CHECKED
    condition_code_t cc;
    if (through_c == LE_C_NONE)
        return true;
    cc = c_recursion_low(po, vts, through_c);
    if (cc == CC_ERROR)
        return false;
    return !runtime_condition_f(po, cc) ||
           psyco_generic_call(po, cimpl_c_recursion_enter, CfCommonIntZeroOk,
                              "l", (long)through_c) != NULL;
#else
    (void)po, (void)vts, (void)through_c;
    return true;
#endif
}

/* c_level_enter where a check that could fail is left to another path:
   1 if taken, 0 if it could fail (nothing taken), -1 with an exception
   set in 'po' */
static inline int
c_level_enter_or_not(PsycoObject *po, vinfo_t *vts, int through_c)
{
#if LE_C_RECURSION_CHECKED
    condition_code_t cc;
    if (through_c == LE_C_NONE)
        return 1;
    cc = c_recursion_low(po, vts, through_c);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return c_recursion_give(po, vts, through_c) ? 0 : -1;
#else
    (void)po, (void)vts, (void)through_c;
#endif
    return 1;
}

/* gives back what c_level_enter took */
static inline bool
c_level_leave(PsycoObject *po, vinfo_t *vts, int through_c)
{
#if LE_C_RECURSION_CHECKED
    return through_c == LE_C_NONE || c_recursion_give(po, vts, through_c);
#else
    (void)po, (void)vts, (void)through_c;
    return true;
#endif
}
#endif /* LE_MECHANISMS_RECURSION_H */
