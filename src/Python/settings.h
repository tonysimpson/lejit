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
   thread's next compiled call asks le_call_guard. With the GIL held. */
EXTERNFN void
le_settings_changed(void);

/* What a compiled call whose stack pointer is below its thread's threshold
   does: 1 for the checked way (the call's exact tests of the settings,
   and of a low stack, then the real call or the direct one), 0 to go on
   direct. Checked where this thread hasn't seen the settings version yet,
   or while the settings need every call checked, which leaves the
   threshold where no stack pointer passes it; else the threshold goes
   back to threadstate.h:le_thread_threshold, and the call is checked only
   if it is below that. */
EXTERNFN int
le_call_guard(void);

#endif /* LE_SETTINGS_H */
