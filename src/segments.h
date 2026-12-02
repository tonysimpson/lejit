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

#endif /* LE_SEGMENTS_H */
