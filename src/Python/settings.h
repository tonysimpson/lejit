/* The settings that decide whether compiled code may call compiled code
   directly: the eval hook, tracing and profiling, sys.monitoring,
   coroutine origin tracking (and the coroutine wrapper where there is
   one), and a frame's locals written from outside. Each compiled call
   compares the stack pointer with its thread's threshold
   (threadstate.h:c_stack_soft_limit), and only past it asks
   le_call_guard. */
#ifndef LE_SETTINGS_H
#define LE_SETTINGS_H

#include "../psyco.h"

/* changed by every setter LeJIT replaces, as each changes a setting */
EXTERNVAR uint64_t le_settings_version;

/* A setting has changed: the version moves on, and every thread's
   threshold is set where no stack pointer passes it, so that each
   thread's next compiled call asks le_call_guard. With the GIL held.
   -1 with MemoryError if this thread's frames couldn't be handed to
   ceval for a tool on (and no exception was set before); a thread whose
   frames couldn't be tries again at its next eval breaker. */
EXTERNFN int
le_settings_changed(void);

/* What a compiled call whose stack pointer is below its thread's threshold
   does: 1 for the checked way (the call's exact tests of the settings,
   and of a low stack, then the real call or the direct one), 0 to go on
   direct. Checked where this thread hasn't seen the settings version yet,
   or while the settings need every call checked, which leaves the
   threshold where no stack pointer passes it; else the threshold goes
   back to threadstate.h:le_thread_threshold, and the call is checked only
   if it is below c_stack_low, or below depth_low with no room left under
   the recursion limit for the 'levels' levels the callee stands for;
   below depth_low with room, the mark moves on
   (mechanisms/recursion.h:le_depth_move_on). It walks the thread's
   frames, so its call sets current_frame (CfWalks). */
EXTERNFN int
le_call_guard(int levels);

#if LE_HAS_MONITORING
/* Code 'co', whose record is 'x', may have had a tool of its own turned
   on or off (sys.monitoring.set_local_events), or is new to LeJIT:
   'x->own_tools' made to say whether it has one, and the count of such
   codes kept. While any has, every compiled call is checked (le_call_guard),
   so that a direct call never skips a callee's own events; one turned on
   trips every thread's threshold (le_settings_changed), -1 as it gives. */
EXTERNFN int
le_own_tools_seen(PyCodeObject *co, le_code_extra_t *x);

/* record 'x' is being freed: its code no longer counted */
EXTERNFN void
le_own_tools_forget(le_code_extra_t *x);
#endif

/* ceval's eval_breaker handler (pyruntime.c:le_eval_breaker_handler)
   for compiled code, which also compares the settings version: a
   setting changed by another thread meanwhile hands this thread's
   compiled frames to ceval if a tool is on. 0, or -1 with an
   exception set. */
EXTERNFN int
le_eval_breaker_run(void);

#endif /* LE_SETTINGS_H */
