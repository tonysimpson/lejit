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

/* The record of the frame objects of a running compiled machine frame and
   the frames inlined in it, which its frame_obj word points to
   (codegen.h:psyco_frame_obj_word; frames.c). */
typedef struct le_frame_rec_s le_frame_rec_t;
/* Called from a compiled frame's exit whose frame_obj word 'word' is set
   (pycompiler.c:frame_obj_exit), as CPython's frame takes ownership of its
   frame object as it is cleared: each object asked for gets the frame's
   final locals, through the map of this call, and 'place' (bytes, or -1)
   as its instruction, is linked to its caller if it outlives the call,
   and no longer runs; the record goes and the word is NULL. */
EXTERNFN void
le_frame_take_ownership(le_frame_rec_t **word, long place);
/* after it, once the frame's locals are gone: the frame objects that
   don't outlive the frame go, which hold copies of its locals; the
   record goes, and the word is NULL */
EXTERNFN void
le_frame_release(le_frame_rec_t **word);
/* The frame object standing for the innermost compiled frame, running
   code 'co' in 'globals' and making the current C call: the real frame
   LeCode_Run runs, or the one asked for already. If it has none, 'make'
   and its frame_obj word 'word' given (it catches the exception), one
   made now, held by the record in that word. A new reference, or
   NULL. */
EXTERNFN PyFrameObject *
psyco_innermost_frame(PyCodeObject *co, PyObject *globals,
                      le_frame_rec_t **word, int make);
/* the frame object of the innermost frame inlined in the innermost
   compiled frame, of code 'co' in 'globals', made now if need be: a
   generator compiled into its consumer's loop that catches an exception,
   whose traceback's frame is the one Python asks for in the handler. A
   new reference, or NULL. */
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
/* Compiled code leaving an inlined frame that ran Python, whose machine
   frame's frame_obj word 'word' is set, calls this with its level and the
   place it returned at (bytes, or -1): the frame object asked for at that
   level goes, left at that place. A generator's body compiled into its
   consumer's loop has its generator made with its frame
   (inline_gen_realise): left 'paused' at its yield, the generator is
   returned (a new reference) for psyco_inline_gen_pause, else closed. */
EXTERNFN PyObject *
psyco_inline_frame_left(le_frame_rec_t **word, long paused, long level,
                        long place);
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
                   long nvalues, le_frame_rec_t **word, long frame);
EXTERNVAR const long psyco_resume_values_offset;
EXTERNFN void
psyco_resume_values(struct resume_s *st, long n);
#if !LE_HAS_EXCEPTION_TABLE
EXTERNFN void
psyco_resume_block(struct resume_s *st, long type, long handler, long level);
#endif
/* A compiled frame catching an exception whose traceback's frame is 'f':
   where the frame has no frame object yet, 'f' is its own from then on,
   held by its frame_obj word 'word', so that it gets the locals the call
   ends with, as CPython's frame is the traceback's */
EXTERNFN void
psyco_frame_catch(PyFrameObject *f, le_frame_rec_t **word);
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
    /* the machine frame's frame_obj word (codegen.h:psyco_frame_obj_word)
       as an offset from data, or -1 if it has none yet */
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

/* One level of a record: the fields of CPython's frame, by their names,
   for the frame the call is in or one inlined in it. Its values (f_globals,
   f_funcobj, localsplus) are in the record's frozen vinfo_ts. */
typedef struct {
    PyCodeObject *f_code; /* NULL in the records of glues and stubs */
    /* its instruction (bytes, as psyco_call_lasti gives it): where ceval
       goes on if it takes the frame over (le_handoff_returned) */
    int f_lasti;
    /* how many of its stack values ceval keeps there */
    int stacktop;
    /* LE_TAKEOVER_AFTER: ceval goes on after f_lasti's instruction with
       the call's result pushed; LE_TAKEOVER_AGAIN: at the eval breaker's
       check, ceval runs that instruction again with the whole stack;
       LE_TAKEOVER_NONE: ceval can't take over here, the call being inside
       an instruction it can't pick up half-way */
    int takeover;
#if !LE_HAS_EXCEPTION_TABLE
    /* its block stack, as (type, handler, level) triples */
    int nblocks;
    int *blocks;
#endif
} le_record_frame_t;
enum { LE_TAKEOVER_NONE, LE_TAKEOVER_AFTER, LE_TAKEOVER_AGAIN };

/* The record of a call site from compiled code that can run Python (or
   walk, or collect): written into the code's extent
   (codemanager.c:psyco_code_record) and freed with it, found from the
   call's return address (psyco_call_record_at). 'count' levels shaped as
   CPython's frames, newest first: frame[i]'s caller is frame[i + 1], the
   last one's whatever the walk finds next. 'frozen' is the compiler's
   vinfo_ts at the call (dispatcher.c:psyco_freeze), the innermost
   level's vlocals with the others' inside them, each run-time value at
   its offset from the frame base less 'below' (le_record_data). A record
   with return slots has them just before it (returns.h). */
struct le_call_record_s {
    PyCodeObject *co; /* the machine frame's code */
    int lasti;        /* its instruction at the call */
    /* its values then: a compiled call's back_locals, a C call's note */
    struct locals_map_s *locals;
    /* the frames inlined in it at the call, innermost first, each with
       its own_locals, or NULL; a compiled call's record, whose first
       entry is the callee's */
    stack_frame_info_t *inlined;
    int count;
    int below;
    /* a compiled call's: its callee's function follows the values */
    bool callee;
    bool slots; /* it has return slots */
    /* a compiled call's callee is a coroutine's body started by its
       await (frames.c:psyco_coros_realise) */
    bool coro;
    /* the stack pointer the machine frame's return leaves, less its frame
       base: its arguments popped */
    int return_sp;
    Source *frozen;
    le_record_frame_t frame[1];
};
#define LE_RECORD_SIZE(count) \
    (offsetof(le_call_record_t, frame) + (count) * sizeof(le_record_frame_t))

/* Records are read only through these, named after CPython's frame API.
   'level' counts out from the newest, 0. */
PSY_INLINE PyCodeObject *
le_record_code(le_call_record_t *r, int level)
{
    return r->frame[level].f_code;
}
PSY_INLINE int
le_record_lasti(le_call_record_t *r, int level)
{
    return r->frame[level].f_lasti;
}
/* the memory a record's frozen run-time values are read against, for the
   frame whose frame base is 'base' */
PSY_INLINE char *
le_record_data(le_call_record_t *r, char *base)
{
    return base - r->below;
}
/* The record's values, thawed (a new array, for array_delete), and level
   'level''s vlocals in it: f_globals at INDEX_LOC_GLOBALS, its locals,
   cells, frees and stack from INDEX_LOC_LOCALS_PLUS (count in *n) */
EXTERNFN vinfo_array_t *
le_record_thaw(le_call_record_t *r);
/* the end of a reader's use of le_record_thaw's state */
EXTERNFN void
le_record_thaw_done(le_call_record_t *r, vinfo_array_t *a);
EXTERNFN vinfo_t **
le_record_level_vlocals(le_call_record_t *r, vinfo_array_t *thawed, int level,
                        int *n);
/* the value of vinfo 'vi' of a thawed record in the frame whose frame base
   is 'base', a new reference, or NULL where it isn't known (no exception):
   unbound, or a virtual value not computable here */
EXTERNFN PyObject *
le_record_value(le_call_record_t *r, vinfo_t *vi, char *base);
/* the 'i'th of level 'level''s localsplus (locals, cells, frees, stack),
   as le_record_value */
EXTERNFN PyObject *
le_record_local(le_call_record_t *r, int level, int i, char *base);
/* level 'level''s function, as le_record_value; NULL where the compiler
   didn't know it */
EXTERNFN PyObject *
le_record_function(le_call_record_t *r, int level, char *base);
EXTERNFN PyObject *
le_record_globals(le_call_record_t *r, int level, char *base);
/* the function a compiled call's record says it calls, as le_record_value,
   or NULL */
EXTERNFN PyObject *
le_record_callee(le_call_record_t *r, char *base);

/* A walk of one thread's frames, newest first (frames.c, "Walks"): from
   CPython's chain head the chain frames newer than any compiled frame,
   then the compiled frames from the thread's current_frame by the frame
   base rule, each level of each record, to the glue that entered them
   from C; then the chain again from the frame that glue recorded (past
   it, where the glue ran it compiled), and so on. le_walk_next gives the
   next frame: a chain frame ('rec' NULL, 'frame' it), or level 'level'
   of record 'rec', whose machine frame's frame base is 'base'; at a
   run's own frame (the outermost level of a glue's callee), 'glue' is the
   glue's frame base and 'frame' the chain frame it ran compiled, if any,
   else NULL. */
typedef struct {
    le_frame_t *frame;
    le_call_record_t *rec;
    int level;
    char *base;
    long *glue;
    /* where the walk goes on */
    le_frame_t *chain_next, *chain_end;
    char **slot;     /* the return slot of the compiled frame now given */
    char **cf_after; /* the compiled part after the chain part's end */
    int state;
    /* started at a compiled frame (walk_at): the chain part before it,
       which a glue that ran no chain frame goes on with, is unknown */
    bool partial;
    bool lost; /* stopped there */
} le_walk_t;
/* the walk of thread 'ts' ('t' LeJIT's state for it, or NULL); false if
   it has no frames */
EXTERNFN bool
le_walk_first(le_walk_t *w, PyThreadState *ts, struct le_thread_state_s *t);
EXTERNFN bool
le_walk_next(le_walk_t *w);
/* whether the walk gives a run's own frame, which a glue entered */
#define LE_WALK_RUN_OWN(w) ((w)->glue != NULL)

/* the record of po's frame where it jumps to a compile stub, the
   registers as the stub trampoline keeps them (x64/iprocessor.c), made on
   the heap when the stub is entered and freed with
   psyco_stub_record_free when its compile ends; NULL while respawning or
   outside any code */
EXTERNFN le_call_record_t *
psyco_stub_record(PsycoObject *po);
EXTERNFN void
psyco_stub_record_free(le_call_record_t *r);
/* what a record's 'below' adds to its frame base offset (codegen.c) */
#define LE_RECORD_SKEW 1024
/* The registers the stub trampoline keeps, pushed in this order where the
   compiled code jumped to its stub, then the tracked XMM registers in an
   area below them, XMM8 lowest (x64/iprocessor.c:write_stub_trampoline):
   a compile stub's record says where its values are by them. */
#define LE_STUB_SAVED_REGS 13
EXTERNVAR const reg_t le_stub_saved_regs[LE_STUB_SAVED_REGS];
#define LE_STUB_XMM_AREA 64
/* the return addresses of the calls out of stubs and glue that can run
   Python, at which a walk finds the frame base above and the record of the
   frame above that, or NULL before the compile has the frame's state: the
   compile stubs' and the respawns' calls to the compiler, and, where the
   word is the return address of the call that returned instead, a return
   slot's call to the compiler and a return conversion's to make its
   object (x64/iprocessor.c) */
#define LE_COMPILE_SLOT 2
#define LE_COMPILE_BOX 3
#define LE_COMPILE_CALLS 4
EXTERNVAR code_t *le_compile_returns[LE_COMPILE_CALLS];
/* a record for the next call po writes (PsycoObject.call_record), taken
   between blocks; none while respawning, whose code is written over. With
   'slots', the call's return slots follow it (returns.h), and it is
   always made, in a new extent if this one has no room. The records of
   C entries and of the hand-off stub have no code (co NULL). */
EXTERNFN void
psyco_call_record_new(PsycoObject *po, struct locals_map_s *locals,
                      stack_frame_info_t *inlined, bool slots, int lasti,
                      const long *reg_pos);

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
/* the same for a call of a glue that can run Python on a path taken only
   at run time (x64/ipyencoding.c:CALL_GLUE) */
EXTERNFN long
psyco_note_glue_call(PsycoObject *po, const long *reg_pos);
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
    int exposed;   /* frames.c:expose */
    int end_place; /* where its own frame returned (bytes), or -1 */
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
