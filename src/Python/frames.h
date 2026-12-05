/***************************************************************/
/***            Python frames and virtual frames               ***/
/***************************************************************/

#ifndef _FRAMES_H
#define _FRAMES_H

#include "../psyco.h"
#include "pyver.h"
#include <compile.h>
#include <frameobject.h>
#include <idispatcher.h>
/* le_frame_t */
#include "../mechanisms/frames.h"
#include "../segments.h"

/* the levels of chains a frame walk has marked as running (frames.c),
   and their marks taken off, for the chain whose top is 'top', as its
   step ends; where 'escape', each with a frame made for it becomes its
   generator */
EXTERNVAR int psyco_gen_chain_marks;
EXTERNFN void
psyco_gen_chain_unmark(PyObject *top, int escape);

/* called by psyco_return_barrier as a compiled callee whose frame object
   was kept returns, 'sp' one word below its slot: lets the frame go and
   gives the call's real return address */
EXTERNFN code_t *
psyco_activation_returned(long *sp);
/* The frame object standing for the innermost compiled frame, running
   code 'co' in 'globals' and making the current C call: the real frame
   LeCode_Run runs, its kept frame, or the one in its end word 'word'
   (NULL if none). If it has none and 'make', its kept frame, made now
   and standing for the call in 'word'. A new reference, or NULL. */
EXTERNFN PyFrameObject *
psyco_innermost_frame(PyCodeObject *co, PyObject *globals, PyObject **word,
                      int make);
/* the kept frame of the innermost frame inlined in the innermost compiled
   frame, of code 'co' in 'globals', made now if need be: a generator
   compiled into its consumer's loop that catches an exception, whose
   traceback's frame is the one Python asks for in the handler. A new
   reference, or NULL. */
EXTERNFN PyFrameObject *
psyco_inline_frame_kept(PyCodeObject *co, PyObject *globals);
/* the compact blocks that this thread's compiled frames hold across the
   calls they are in, locals and value stack, made real through their
   maps: for the gc functions that list objects (compact.c) */
EXTERNFN void
psyco_frames_compact_real(void);
/* the function of the innermost compiled frame, if it is of code 'co' and
   LeJIT knows it (borrowed), else NULL */
EXTERNFN PyFunctionObject *
psyco_innermost_function(PyCodeObject *co);
/* how many frame objects of inlined frames are kept: compiled code
   leaving an inlined frame that ran Python then calls
   psyco_inline_frame_left with its level and the place it returned at
   (bytes, or -1), which lets its own go, left at that place. A
   generator's body
   compiled into its consumer's loop has its generator made with its frame
   (inline_gen_realise): left 'paused' at its yield, the generator is
   returned (a new reference) for psyco_inline_gen_pause, else closed. */
EXTERNVAR int psyco_inline_frames_kept;
EXTERNFN PyObject *
psyco_inline_frame_left(long paused, long level, long place);
/* the generator 'gen' paused at its yield at 'pos', with its 'nstack'
   stack items under the value yielded, with the words (borrowed) of its
   body compiled into its consumer's loop: its locals, then its stack */
EXTERNFN void
psyco_inline_gen_pause(PyObject *gen, long pos, long nstack, PyObject **words);
/* the same for a new generator of the function 'func', made so: a new
   reference, or NULL with an exception */
EXTERNFN PyObject *
psyco_inline_gen_new(PyObject *func, long pos, long nstack, PyObject **words);

/* A compiled frame going on interpreted: psyco_resume_begin, then its
   f_localsplus and value stack items, in order, written by compiled code
   at psyco_resume_values_offset into what it gives and held by
   psyco_resume_values, and
   its blocks (psyco_resume_block); psyco_resume_run runs it in ceval from
   the instruction after 'lasti' and returns its result. Called from
   compiled code (pycompiler.c:resume_if_tracing). 'frame' says what is
   made where nothing stands for the call's frame yet: a frame object
   (RESUME_FRAME_OBJECT); nothing (RESUME_NO_FRAME), for
   psyco_resume_suspend to make the coroutine's frame itself; or, for
   psyco_resume_run, a compiled callee's frame of the thread's with no
   frame object, as CPython's call has, where frames are not frame objects
   (RESUME_THREAD_FRAME). */
#define RESUME_FRAME_OBJECT 0
#define RESUME_NO_FRAME 1
#define RESUME_THREAD_FRAME 2
struct resume_s;
EXTERNFN struct resume_s *
psyco_resume_begin(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                   long nvalues, PyObject **word, long frame);
EXTERNVAR const long psyco_resume_values_offset;
EXTERNFN void
psyco_resume_values(struct resume_s *st, long n);
#if !LE_HAS_EXCEPTION_TABLE
EXTERNFN void
psyco_resume_block(struct resume_s *st, long type, long handler, long level);
#endif
/* A compiled frame with handlers has an end word, which holds a reference
   to the frame object standing for its call, so that it gets the locals
   the call ends with (pycompiler.c:end_word). psyco_frame_catch puts 'f'
   in it as the frame catches. As the call ends, psyco_end_word_shared
   lets it go if nothing else holds it, and says whether something does;
   psyco_end_word_release lets it go once given its locals.
   psyco_end_word_own lets it go if it is the object of 'f', a generator's
   frame, which gives it the locals itself, and says whether it wasn't. */
EXTERNFN void
psyco_frame_catch(PyFrameObject *f, PyObject **word);
EXTERNFN long
psyco_end_word_shared(PyObject **word);
EXTERNFN void
psyco_end_word_release(PyObject **word);
EXTERNFN long
psyco_end_word_own(PyObject **word, le_frame_t *f);
EXTERNFN void
psyco_frame_link_callee(PyFrameObject *callee, PyFrameObject *f);
/* A new generator, coroutine or async generator (by the code's flags) of
   the function 'func', whose frame is the frame object 'f''s own frame,
   with its words, stack and place: f's reference is taken. Its state is
   FRAME_CREATED where it has one, and it has no origin recorded. NULL with
   an exception. Where 'func' is NULL, its names are its code's. */
EXTERNFN PyObject *
le_gen_of_frame(PyFrameObject *f, PyFunctionObject *func);
/* The generator, coroutine or async generator a call of 'func' makes, as
   CPython's call leaves it, but with every word of its frame NULL, for
   compiled code to write its arguments and then its cells
   (genrecord.c:le_gen_record_start). 'start' is the unit of its
   RETURN_GENERATOR (genrecord.c:le_gen_record_start_unit). No origin is
   recorded. Tracked; NULL with an exception. */
EXTERNFN PyObject *
le_gen_new(PyFunctionObject *func, long start);
/* A face: the generator, coroutine or async generator a call of 'func'
   with the positional arguments 'args' (a tuple) makes, made by LeJIT,
   its arguments in its frame's words and its cells made, for compiled code
   to step. Where CPython must make it (a tool on, a coroutine's origin
   tracked, arguments that need binding), the call makes it. A new
   reference, or NULL with an exception. */
EXTERNFN PyObject *
le_face_new(PyObject *func, PyObject *args);
#if LE_HAS_INTERPRETER_FRAME
/* The face the call whose frame 'f' the eval hook was given makes, the
   frame's words, the arguments CPython bound, moved into it, as
   RETURN_GENERATOR would have made it. The frame is ended as the hook ends
   any frame. A new reference, or NULL with an exception; '*made' is false,
   nothing done, where ceval must make it. */
EXTERNFN PyObject *
le_face_of_call(PyThreadState *ts, le_frame_t *f, PyObject *done, bool *made);
#endif
#if LE_HAS_INTERPRETER_FRAME
/* the generator or coroutine for func, written directly, its frame for the
   caller to fill and the caller to track */
EXTERNFN PyObject *
le_gen_make(PyFunctionObject *func);
/* the type of a generator of the code 'co': generator, coroutine or async
   generator, by its flags */
EXTERNFN PyTypeObject *
le_gen_type(PyCodeObject *co);
/* gen's header but its exception state and state, as le_gen_make
   writes it, for the function 'func' */
EXTERNFN void
le_gen_init_names(PyGenObject *gen, PyFunctionObject *func);
#endif
/* A new frame object for a call running 'co' in 'globals', of the function
   'func' where it is known (NULL: not known). Where frames are
   interpreter frames, one with the function owns its frame, as
   PyFrame_New's does, and is all that is made, as CPython's frame for the
   call holds its function; one without holds a function of its own, which
   PyFrame_New makes. It is linked to no frame, at no place (lasti -1),
   and holds no note. NULL with an exception. */
EXTERNFN PyFrameObject *
psyco_build_pyframe(PyCodeObject *co, PyObject *globals,
                    PyFunctionObject *func);
/* a frame's place, as CPython gives it, while the instruction at 'pos'
   in its code 'co' calls: the instruction's last unit, past its caches */
EXTERNFN int
psyco_call_lasti(PyCodeObject *co, int pos);
/* the frame 'f' has just run and outlives its call (le_frame_outlives) */
EXTERNFN void
psyco_frame_returned(le_frame_t *f);
/* the real frame object 'f', if compiled code runs it, keeps the locals
   its run ends with */
EXTERNFN void
psyco_frame_stands(PyFrameObject *f);
/* the same for 'back', if it has a frame object something else holds too:
   a frame that called from it may have outlived its call */
EXTERNFN void
psyco_frame_back_stands(le_frame_t *back);
/* a frame whose caller is 'back' is called from a compiled callee or
   inlined frame of the real frame 'back' */
EXTERNFN int
psyco_frame_called_from_callee(le_frame_t *back);
/* that callee, emulated and linked to the frames out of it (a new
   reference, or NULL) */
EXTERNFN PyFrameObject *
psyco_frame_callee_back(void);
#if LE_HAS_EVAL_FRAME_POPS
/* whether 'o' is the frame object, outliving it, of a frame of code 'co'
   called from 'caller' that ceval has just popped */
EXTERNFN int
psyco_frame_popped_from(PyObject *o, PyCodeObject *co, le_frame_t *caller);
#endif
EXTERNFN PyObject *
psyco_resume_run(struct resume_s *st, long lasti, long nstack);

/* A map of a compiled frame at a call it makes: where each value the
   compiler knows it holds is. At a C call that may run Python the frame
   notes it in its slot ((index in psyco_locals_maps << 1) | 1); at a C
   call that runs no Python, where a collection can run inside an
   allocation (LE_GC_IN_ALLOCATION), it is found from the call's return
   address instead (psyco_note_at), with no store; at a compiled call it is
   the callee's record's back_locals. A note stays after its call (no store
   to clear it): its return address tells. The values are the locals
   (co_nlocals, then cells and frees: 'nvalues'), the function if 'func',
   then the compiler's other words of the level ('nextra') and its value
   stack ('nstack'). Each is one word, LM_WORD(kind, payload): (LM_STACK,
   stack position), at data + below + INITIAL_STACK_DEPTH - position,
   where data is the slot's address minus 'below' (frames.c:slot_locals);
   or LM_NONE. At a C call that can run Python a value in a callee-saved
   register is stored in a stack slot first; at one that can't, it is
   LM_NONE.
   LM_OWNED is set on a run-time word whose reference the frame owns.
   Or two: LM_CONST, then the value. Or LM_WORD(LM_VIRTUAL, n), then its
   source_virtual_t *, then its n items; a compact value is a virtual of
   psyco_compact_instance, whose block is its item iCOMPACT_BLOCK. */
enum { LM_NONE, LM_STACK, LM_CONST, LM_VIRTUAL };
#define LM_KIND_BITS 3
#define LM_OWNED (1L << LM_KIND_BITS)
#define LM_SHIFT (LM_KIND_BITS + 1)
#define LM_WORD(kind, payload) (((long)(payload) << LM_SHIFT) | (kind))
#define LM_KIND(w) ((int)((w) & ((1 << LM_KIND_BITS) - 1)))
#define LM_PAYLOAD(w) ((w) >> LM_SHIFT)
/* a cyclic collection can run inside any allocation of a gc object,
   where CPython doesn't leave it for the eval breaker */
#define LE_GC_IN_ALLOCATION \
    (!LE_HAS_TSTATE_EVAL_BREAKER && !LE_HAS_EVAL_BREAKER_GC)
struct locals_map_s {
    code_t *retaddr; /* a C call's return address, to tell a stale note */
    int lasti;       /* the call's instruction */
    int nvalues;
    long below;
    long ret_below; /* a note's: where the frame keeps its return address */
    /* the frame's end word (pycompiler.c:end_word) as an offset
       from data, or -1 if it has none */
    long word;
    /* whether one more value follows the locals': the function of the
       frame the record is for, known only at run time (the callee's, or
       for an own map the inlined frame's) */
    int func;
    int nextra, nstack;
    /* at a C call from inlined frames, the record of them with each
       one's own_locals, which the slot holds where the call noted it */
    struct stack_frame_info_s *inlined;
    /* how ceval goes on with the frame if the call hands it over
       (frames.c:le_hand_off_thread): LM_RESUME_NONE where it can't; with
       LM_RESUME_AFTER the call is the instruction's own, whose last unit
       is at 'resume_at', and its result goes on the first 'resume_kept'
       stack items; with
       LM_RESUME_BEFORE ceval runs the instruction at 'resume_at' with the
       whole stack, the call returning 0 or -1 on an error */
    int resume, resume_kept, resume_at;
    /* before 3.11, the frame's blocks then, as (type, handler, level)
       triples, for ceval's block stack */
    int nblocks;
    int *blocks;
    /* every reference the frame owns then, as LM_STACK words: those of
       values that are fields of others too, which 'items' leaves out */
    int nowned;
    long *owned;
    long items[1];
};
enum { LM_RESUME_NONE, LM_RESUME_AFTER, LM_RESUME_BEFORE };

/* what the glue from C into compiled code pushes to align the stack */
#define LE_GLUE_PAD 0x4e49474cL

/* to keep a trace of the Psyco stack frames */
struct stack_frame_info_s {
    long link_stack_depth; /* -1 if there is an inline frame following */
    PyCodeObject *co;
    PyObject *globals; /* NULL if not compile-time */
    int back_lasti;    /* the instruction of the next frame out that called
                          this one, or -1 */
    int nargs;         /* the words a compiled call pushes between this
                          frame's own slot and its return address, or -1
                          for an inlined frame (frames.c:kept_frame) */
    struct locals_map_s *back_locals; /* that frame's locals then, or NULL */
    code_t *ret_addr;                 /* a compiled call's return address */
    /* an inlined frame's own instruction, at a call through C
       (codegen.c:psyco_note_call_site), or -1 */
    int own_lasti;
    /* an inlined frame's own locals then, or NULL */
    struct locals_map_s *own_locals;
    /* the function whose coroutine's body this call runs, started by its
       await (psyfunc.c:psyco_coro_start), or NULL */
    PyFunctionObject *coro_func;
    /* the frame's function, where the code making the call knows it as it
       compiles (a constant its owner holds), else NULL: the frame object
       made for the frame holds it (le_pyframe_new) */
    PyFunctionObject *func;
    /* this call runs a generator's body on the generator's own frame,
       whose address is the word above the callee's own slot
       (psyfunc.c:psyco_gen_step) */
    int on_gen_frame;
    /* CPython makes this call from C, taking C stack, where compiled code
       makes it directly (psyco_call_psyco's 'through_c') */
    int through_c;
    /* where the frame that makes the call keeps its own return address
       meanwhile (codegen.h:psyco_ret_below); in a record's first entry */
    long ret_below;
};

/* The record of a call site from compiled code that can be walked over:
   written into the code's extent (codemanager.c:psyco_code_record) and
   freed with it, found from the call's return address
   (psyco_call_record_at). What a reader of the frame making the call
   needs: its code, its instruction, its values, and the frames inlined
   in it. */
struct le_call_record_s {
    PyCodeObject *co; /* the machine frame's code */
    int lasti;        /* its instruction at the call */
    /* its values then: a compiled call's back_locals, a C call's note */
    struct locals_map_s *locals;
    /* the frames inlined in it at the call, innermost first, each with
       its own_locals, or NULL; a compiled call's record, whose first
       entry is the callee's */
    stack_frame_info_t *inlined;
};
/* a record for the next call po writes (PsycoObject.call_record), taken
   between blocks; none while respawning, whose code is written over. With
   'slots', the call's return slots follow it (returns.h), and it is
   always made, in a new extent if this one has no room. The records of
   C entries and of the return barrier have no code (co NULL). */
EXTERNFN void
psyco_call_record_new(PsycoObject *po, struct locals_map_s *locals,
                      stack_frame_info_t *inlined, bool slots);

/* the map of the locals now of po's inlined level 'level', with lasti:
   0 is the machine frame, whose slot the call uses. A local only in a
   register is found with reg_pos at the position its register is pushed
   at for this call (psyco_call_psyco); with none, at a C call, as the
   map's words say (above), stored now if need be. After the locals, the
   function of the frame called, if known only at run time: 'func', or for an
   inlined level its own (LOC_INLINE_FUNC). */
EXTERNFN struct locals_map_s *
psyco_locals_map(PsycoObject *po, int lasti, const long *reg_pos, int level,
                 vinfo_t *func);
/* 'map', of a call that may run Python about to be emitted, says how
   ceval goes on if the call hands the frame over: after the call
   instruction being compiled where this is its own call
   (pr.main_call), or before the instruction an eval_breaker test is
   for (pr.breaker_at). 'map' is level 0's; with frames inlined, 'rec'
   is the call's record, whose entries' own_locals say how each level
   goes on, every one out from the innermost after its call of the next,
   or none does. reg_pos as psyco_locals_map's. */
EXTERNFN void
psyco_resume_mark(PsycoObject *po, struct locals_map_s *map,
                  struct stack_frame_info_s *rec, const long *reg_pos);
/* whether the frame being compiled, at level 0, can be handed to ceval
   at a call (codegen.c) */
EXTERNFN bool
psyco_resumable(PsycoObject *po);
/* each inlined level's own_locals in 'rec', a record of po's
   (frames.c:psyco_finfo), the innermost at 'lasti' */
EXTERNFN void
psyco_inlined_maps(PsycoObject *po, stack_frame_info_t *rec, int lasti,
                   const long *reg_pos);
EXTERNVAR struct locals_map_s **psyco_locals_maps;
/* the map of the C call that returns to 'ip', or NULL */
EXTERNFN struct locals_map_s *
psyco_note_at(code_t *ip);
/* The map and record (po->pr.pending_map, po->call_record) of a free
   about to be emitted on a decref's zero path, a call that may run
   Python, and the word the frame's slot is to hold for it, as a C
   call's (0 for none: where the frame is returning, its finalisers
   don't see it). Nothing is emitted, so the code can't move to another
   buffer midway through the path. reg_pos as psyco_locals_map's. */
EXTERNFN long
psyco_note_free(PsycoObject *po, const long *reg_pos);
EXTERNFN bool
psyco_locals_map_reads(vinfo_t *vi, int level);
PSY_INLINE struct locals_map_s *
psyco_note_map(long note)
{
    return psyco_locals_maps[note >> 1];
}

PSY_INLINE stack_frame_info_t *
finfo_last(stack_frame_info_t *finfo)
{
    if (finfo->link_stack_depth < 0) {
        finfo -= finfo->link_stack_depth;
    }
    return finfo;
}

/* A record in a frame's slot is a call's (its callee's entry, then one
   for each frame inlined in the slot's frame, innermost first, the last
   linking to the callee's slot), or, with no call, only the entries of
   the frames inlined in it. Either way level k's entry, level 1 inlined
   in the slot's frame, is finfo_last + 1 - k. */
PSY_INLINE int
finfo_is_call(stack_frame_info_t *rec)
{
    return finfo_last(rec)->link_stack_depth != 0;
}

/* how many frames inlined in the slot's frame the record has entries for */
PSY_INLINE int
finfo_inlined_count(stack_frame_info_t *rec)
{
    return (int)(finfo_last(rec) - rec) + !finfo_is_call(rec);
}

/* the inlined level of entry 'entry', or 0 for a call's callee */
PSY_INLINE int
finfo_level(stack_frame_info_t *rec, int entry)
{
    return entry == 0 && finfo_is_call(rec)
               ? 0
               : (int)(finfo_last(rec) - rec) + 1 - entry;
}

EXTERNFN stack_frame_info_t *
psyco_finfo(PsycoObject *caller, PsycoObject *callee);

/* The one way to read what a compiled frame holds, for gc and the
   cycle finder: each value its maps give, once, through 'visit', which
   stops the read where it gives nonzero. 'value' is a real object
   (LE_FORM_REAL) or a compact block (LE_FORM_COMPACT); 'owned' says
   whether the frame owns a reference to it. A borrowed real value is
   given only where the map says it is a Python value (a local or a value
   stack item), never a part of a virtual, which may be a raw word. A
   constant is the code's, never given. */
#define LE_FORM_REAL 0
#define LE_FORM_COMPACT 1
typedef int (*le_frame_visit_t)(void *value, int form, int owned, void *arg);
/* the machine frame whose slot is 'slot', at the call whose map is 'map',
   with the frames inlined in it as the record 'inlined' gives them (or
   NULL) */
EXTERNFN int
psyco_frame_visit(stack_frame_info_t **slot, struct locals_map_s *map,
                  stack_frame_info_t *inlined, le_frame_visit_t visit,
                  void *arg);
/* every compiled frame of this thread in the call it is in */
EXTERNFN int
psyco_frames_visit(le_frame_visit_t visit, void *arg);
/* the record of po's inlined levels 'levels' to 1, innermost first */
EXTERNFN stack_frame_info_t *
psyco_finfo_inlined(PsycoObject *po, int levels);
/* the record of a call from 'caller' that runs a body of the generator
   code 'co' on the generator's own frame (on_gen_frame) */
EXTERNFN stack_frame_info_t *
psyco_finfo_gen(PsycoObject *caller, PyCodeObject *co);

/* A run of compiled code from C: on its C stack, found from its thread's
   chain of entry glues while its code runs (frames.c:entry_at).
   Either the real frame LeCode_Run runs, or, with 'frame' NULL, a
   frameless run (eval_hook.c:le_run_frameless), whose own frame has a
   view only when asked for (frames.c:keep_root). */
typedef struct frame_runtime_s {
    /* the slot of the run's own compiled frame, which the entry glue
       writes (x64/iprocessor.c); until then psyco_no_frames, the end
       mark alone */
    stack_frame_info_t **root;
    struct le_thread_state_s *thread; /* the OS thread's it runs on */
    le_frame_t *frame; /* LeCode_Run's caller holds it; NULL: frameless */
    /* a frameless run's: the thread's current frame as it started, or
       NULL; its frames come just inside that one's */
    le_frame_t *back;
    /* a frameless run's thread state: the OS thread may run another's
       (a subinterpreter's) inside it, whose walks must not find it */
    PyThreadState *ts;
    PyFunctionObject
        *func; /* a frameless run's function; its caller holds it */
    /* the key of a frameless run's own frame's kept frame (frames.c:
       keep_root), or NULL while it has none */
    struct stack_frame_info_s **root_own;
    /* ceval ran the real frame on to its end and popped it
       (psyco_resume_run) */
    int popped;
    /* run on a generator's frame (psyco_frame_start_register_gen) */
    int on_gen;
    PyCodeObject *psy_code;
    PyObject *psy_globals;
    PyObject **entry_locals; /* see psyco_frame_write_locals, or NULL */
    int n_entry_locals;
    /* ceval now runs the frame (psyco_resume_run): its locals and line are
       ceval's, and the compiled code under it waits for ceval's result */
    int resumed;
    int exposed;                   /* frames.c:expose */
    struct walked_calls_s *walked; /* frames.c:innermost_slot, or NULL */
    PyObject **word; /* the run's end word (frames.c:psyco_frame_stands),
                        or NULL if not found yet */
    int end_place;   /* where its own frame returned (bytes), or -1 */
    /* the next run of any thread whose frame hashes alike (frames.c:
       psyco_frame_start_get), unless on_gen */
    struct frame_runtime_s *same_hash;
} FrameRuntime;

/* The locals of a resumable generator's frame 'f' that its compiled run
   holds, listed, at a pause or end (pycompiler.c:gen_take_written): what
   Python wrote in them meanwhile (psyco_frame_write_locals) is taken out
   of the frame, before the compiled code stores its own. */
typedef struct {
    int ntaken;
    int taken[1];
} le_gen_taken_t;
EXTERNFN void
psyco_gen_take_written(le_frame_t *f, const le_gen_taken_t *t);
/* how many runs keep what Python wrote in their frames' locals
   (psyco_frame_write_locals): none, and no run has anything to take */
EXTERNVAR int psyco_frames_written;
EXTERNVAR PyObject *psyco_coro_suspended;
EXTERNFN PyObject *
psyco_resume_suspend(struct resume_s *st, long at, long nstack, long level,
                     PyFunctionObject *func, PyObject *value);
EXTERNFN void
psyco_coro_taken(PyObject *out[]);
EXTERNFN void
psyco_coros_realise(void);
EXTERNFN PyObject *
psyco_resume_run_coro(struct resume_s *st, long lasti, long nstack, long level,
                      PyFunctionObject *func);

EXTERNFN void
psyco_frame_start_register(FrameRuntime *fr, le_frame_t *f);
/* the same for a run on the generator's frame 'f' (eval_hook.c:face_run,
   chain_run), which starts at every step from C: not hashed, it is found
   by a scan of this thread's runs (frames.c:gen_run_of) */
EXTERNFN void
psyco_frame_start_register_gen(FrameRuntime *fr, le_frame_t *f);
/* the same for a frameless run of func's code */
EXTERNFN void
psyco_frame_start_register_frameless(FrameRuntime *fr, PyThreadState *ts,
                                     PyFunctionObject *func);
/* the frameless run's own frame's frame object, made now if need be; a
   new reference */
EXTERNFN PyFrameObject *
psyco_frameless_frame(FrameRuntime *fr);
EXTERNFN void
psyco_frame_start_unregister(FrameRuntime *fr);
/* the code of the run 'fr' has just returned (psyco_run_end_word): its
   own frame is left where it returned, as the run ends */
EXTERNFN void
psyco_frame_run_returned(FrameRuntime *fr);
#ifdef PyFrameLocalsProxy_Check
/* the compiled frame running code 'co' goes on in ceval at its next
   resume test: tracing is on, or its locals are exposed */
EXTERNFN int
psyco_frame_goes_interpreted(PyCodeObject *co);
#endif
/* f's record if LeCode_Run runs it on this thread, else NULL */
EXTERNFN FrameRuntime *
psyco_frame_start_get(le_frame_t *f);
/* The Python levels of this thread's runs that ceval's count lacks:
   compiled calls and inlined frames count nothing, so every level of each
   run but its own frame, which its entry counted, up to the frame in its
   C call, with the frames inlined in it, from the innermost run out to
   the one in whose C call the count was last brought up to date
   (threadstate.h:counted_frame). A run in no known call, or whose frame
   ceval runs on, has none. */
EXTERNFN int
psyco_levels_uncounted(void);
#if LE_STACK_SEGMENTS
/* the C stack that this thread's calls on its stack from 'lo' up to 'hi'
   take, of those CPython makes with none: compiled calls not through_c,
   and the calls in 'e' (segments.c) down to the run each entered. The
   runs on it, innermost first, are walked. */
EXTERNFN long
psyco_direct_calls_size(const char *lo, const char *hi,
                        const le_direct_entry_t *e);
#endif

/* f_localsplus[start...] = values (up to count, within the frame's
   locals), each with a new reference: the locals of a compiled frame, put
   into the frame of its traceback entry. NULL clears a slot (an unbound
   local); LE_LOCAL_UNKNOWN leaves it. */
#define LE_LOCAL_UNKNOWN ((PyObject *)1)
EXTERNFN void
psyco_frame_write_locals(PyFrameObject *f, int start, PyObject **values,
                         int count);

/* _warnings.warn's C function, and a call of 'warn', one of its function
   objects, with the compiled frames current as warn walks them */
EXTERNVAR PyCFunction le_c_warn;
EXTERNFN PyObject *
le_warn_with_frames(PyObject *warn, PyObject *args, PyObject *kwds);

/* Every compiled frame that waits in a call and can go on in ceval is
   handed to ceval when the call returns (frames.c, "Handing a running
   compiled frame to ceval"): this thread's, or every thread's. */
struct le_thread_state_s;
EXTERNFN void
le_hand_off_thread(struct le_thread_state_s *t);
EXTERNFN void
le_hand_off_all(void);
/* this thread's compiled frames of code 'co' only */
EXTERNFN void
le_hand_off_code(PyCodeObject *co);
/* Called by le_handoff_stub: 'sp' is the stack pointer the call
   returned with, 'k' its return context (returns.h), 'saved' the
   registers the stub pushed: the parts, last first, RAX, then 'k', which
   are set to the frame's result and the stack pointer to go on with. */
typedef struct {
    code_t *target; /* where to go on: in the frame, or where it returns */
    long r10;       /* the return address it replaced */
} le_handoff_return_t;
EXTERNFN le_handoff_return_t
le_handoff_returned(long *sp, long *saved, long k);
/* where a call's return address is replaced by it (x64/iprocessor.c) */
EXTERNVAR code_t *le_handoff_stub;
/* the return address in the word at 'at', the original where the stub
   replaced it */
EXTERNFN code_t *
le_handoff_original(code_t **at);

#endif /* _FRAMES_H */
