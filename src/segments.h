#ifndef LE_SEGMENTS_H
#define LE_SEGMENTS_H
#include "psyco.h"
#include "mechanisms/frames.h"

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

/* While compiled code runs on a segment, the offset from the thread
   pointer of the stack pointer each call it makes runs below, on the
   thread's own stack (16-byte aligned; 0 off a segment, and while such a
   call runs) */
EXTERNVAR long le_seg_c_sp_at;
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

/* Generators on their own stacks. A plain generator that compiled code
   makes and steps (a for loop, or a yield from's send, not a step through
   C) runs its body on a segment of its own
   (le_gen_seg_t at its base, the body's frames below its top): a step
   switches to it, and a yield switches back, the body's machine frame
   kept where it is. A word of the record that no plain generator uses
   (mechanisms/frames.h:le_gen_seg_word) holds the segment while it has
   one. Anything else that
   needs the record's frame spills it first (le_gen_seg_spill): the body
   is resumed once to store its words as a yield that leaves its machine
   frame does, and ends, its segment freed. Every call the body makes, a
   step of another generator included, runs on the thread's stack
   (x64/iencoding.h:LE_SWITCHES_C), so a segment holds only the body's
   own frame.
   A segment is a call address and a stack pointer. A step resumes the
   body as a call, made where the step is compiled
   (x64/iencoding.c:psyco_gen_seg_resume): it notes where its return
   address goes, sets the call address to le_gen_seg_running, and calls
   the address it held, the segment in R11; the body takes its own stack
   pointer, and its yield stores where it goes on and its stack pointer,
   takes the step's back and returns in the value's context, as a callee
   returns (psyco_gen_seg_yield). The address after a yield is followed
   by its record (frames.h:le_call_record_t), as a call's return address
   is, whose slots take the other ways a step can resume it, from C
   (LE_GEN_SEG_SPILL, and the error slot). Every other call address is a
   stub: a body begun but not yet run is at le_gen_seg_start, a body that
   runs at le_gen_seg_running, and a segment whose body has ended, free
   again, at le_gen_seg_finished. */
typedef struct le_gen_seg_s {
    char *sp;          /* the body's stack pointer, paused */
    code_t *call;      /* the call address */
    char *consumer_sp; /* where the running step's return address is */
    void *body_slot;   /* the body's own frame's slot, tagged with 2 */
    PyObject **owner;  /* the record's word that names it */
    void *block;       /* the record's block, kept reachable */
    struct le_gen_seg_s *next_free;
} le_gen_seg_t;
/* whether 's' holds a body, begun and not ended: a segment never used
   is zero, as mapped */
#define LE_GEN_SEG_HELD(s) \
    ((s)->call != NULL && (s)->call != le_gen_seg_finished)
/* where, from the segment, the body's return address is, where its stack
   pointer is at its entry */
#define LE_GEN_SEG_RETURN_AT (-7 * (long)sizeof(long))
/* Segments are aligned to their size, with the header near the top: code
   on one finds it from its stack pointer. Each segment's header and frame
   sit LE_GEN_SEG_STAGGER bytes below its top, a cache line for each of 32
   segments in turn, so that a chain's levels don't all fall in the same
   cache sets. */
#define LE_GEN_SEG_SIZE 16384
#define LE_GEN_SEG_HEAD ((sizeof(le_gen_seg_t) + 15) & ~(size_t)15)
#define LE_GEN_SEG_STAGGERS 32
#define LE_GEN_SEG_STAGGER(base) \
    ((((uintptr_t)(base) / LE_GEN_SEG_SIZE) % LE_GEN_SEG_STAGGERS) * 64)
/* The stack depth (po->stack_depth) a body's frame may reach on any
   segment: from its entry, under the words le_gen_seg_begin puts above it
   and the header at its largest stagger, less room for what the glue and a
   yield push below the frame. Nothing guards a segment's end: the
   compiler bounds the frame. At the start of each instruction where the
   frame could take more than LE_GEN_SEG_FRAME_MAX in it, the body goes on
   in ceval (pycompiler.c:seg_frame_bounded); the rest of the room is for
   the values one instruction makes and holds besides. */
#define LE_GEN_SEG_ROOM                        \
    (LE_GEN_SEG_SIZE - (long)LE_GEN_SEG_HEAD - \
     (LE_GEN_SEG_STAGGERS - 1) * 64 - 7 * (long)sizeof(long) - 512)
#define LE_GEN_SEG_FRAME_MAX (LE_GEN_SEG_ROOM - 1024)
/* the offset from the thread pointer of this thread's free list */
EXTERNVAR long le_gen_seg_free_at;
/* How a step resumes a body at a yield: context 0 sends a value (an
   object, in RAX), at the call address itself, with the segment in R11;
   context 1, through slot 1 of the yield's record, asks it to store its
   words and end (le_gen_seg_spill); LE_RETURN_ERROR, through the error
   slot, raises the exception set at the yield (le_gen_seg_throw). A slot
   is jumped to with the stack pointer already the body's. */
#define LE_GEN_SEG_SPILL 1
/* The stubs a call address can be, which say the body's state. The start
   stub goes on at the body's entry, kept in the top word of the segment.
   The running and finished stubs are never called: a step first tests
   for the running stub (psyfunc.c:gen_send), as it links the record's
   exception state before it calls, which a body that runs still uses; a
   body that has ended has no segment, its record stepped on its frame.
   The finished stub marks the segment free, and tells the code that
   stepped the body that it ended. */
EXTERNVAR code_t *le_gen_seg_start, *le_gen_seg_running, *le_gen_seg_finished;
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
/* the segment of the record 'rec' paused on one, or NULL (on none, or
   running) */
EXTERNFN le_gen_seg_t *
le_gen_seg_paused(PyObject *rec);
/* The exception set raised in the body of 'rec', paused on its segment
   's', at its yield, as a throw() does: what it yields next, a new
   reference, with '*ended' 0, its body paused on its segment or on its
   frame; or with '*ended' 1, as it ends, its record finished: what it
   returned, or NULL with an exception (a record with a face, or run on
   by ceval, as a step's end finishes it: psyco.h:le_gen_step_end, a
   return as StopIteration). */
EXTERNFN PyObject *
le_gen_seg_throw(PyObject *rec, le_gen_seg_t *s, int *ended);
/* the segment whose body's own slot is 'slot', or NULL. The body's call
   returns, as far as frame walks go, where it went on the segment: to its
   stepping code, at 'consumer_sp' */
EXTERNFN le_gen_seg_t *
le_gen_seg_at(void *slot);
/* calls 'mark' with the code of each segment's body, and where it goes
   on, or NULL where that isn't known */
EXTERNFN void
le_gen_segs_paused(void (*mark)(PyCodeObject **cos, int ncos, code_t *at,
                                void *arg),
                   void *arg);
/* The glue (x64/iprocessor.c). le_gen_seg_start_code is entered as
   compiled code calls a generator's entry on its frame, with the frame
   and the value sent, starting the body on a new segment (or calling the
   start's own entry where it can't): the body's yield returns from that
   call. The body's end returns an object, or 0 with an exception, to
   le_gen_seg_exit_code, which frees the segment and returns as the
   step's call, in context 0, or in LE_RETURN_ERROR for an error.
   le_gen_seg_spill_c resumes from C in context LE_GEN_SEG_SPILL, and
   le_gen_seg_throw_c through the error slot, 'chain' the thread's
   current frame, which the glue records (processor.h): each gives what
   the body yields or ends with, as an entry from C does (returns.h:
   le_return_from_c, with the body's code). */
EXTERNVAR code_t *le_gen_seg_start_code, *le_gen_seg_exit_code;
EXTERNVAR PyObject *(*le_gen_seg_spill_c)(le_gen_seg_t *seg,
                                          le_frame_t *chain);
EXTERNVAR PyObject *(*le_gen_seg_throw_c)(le_gen_seg_t *seg,
                                          le_frame_t *chain);
#if ALL_CHECKS
/* segments begun, spilled, and thrown into (lejit._core._stats) */
EXTERNVAR long le_stat_gen_segs[3];
#endif

#endif /* LE_SEGMENTS_H */
