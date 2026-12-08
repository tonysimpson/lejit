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
/* a machine frame moved from frame base 'old' to 'base' */
EXTERNFN void
le_frame_moved(char *old, char *base);
/* The frame objects made for the machine frame of frame base 'old', a
   coroutine's body run as a call, carried over to its body on its tiny
   stack of frame base 'base', where it pauses (generators.h:
   le_gen_pause_new): the record moves to that body's frame_obj word,
   and the call's word is emptied, so its exit takes none of it */
EXTERNFN void
le_frame_carried(char *old, char *base);
/* the frame object 'f' (a reference it takes) asked for of a generator's
   body compiled into its consumer's loop is that body's, paused on its
   tiny stack at frame base 'base', from now on */
EXTERNFN void
le_frame_body_given(PyFrameObject *f, char *base);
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
   consumer's loop, left 'paused' at its yield, keeps it: it is returned
   (a new reference) for le_gen_pause_inlined. */
EXTERNFN PyObject *
psyco_inline_frame_left(le_frame_rec_t **word, long paused, long level,
                        long place);
/* Compiled code ending an inlined frame that ran Python by its return,
   while the call's record still holds the frame's locals, calls this
   where its machine frame's frame_obj word 'word' is set: the frame
   object asked for at 'level' takes ownership as a call's does at its
   exit (le_frame_take_ownership), left at 'place' (bytes), and goes. */
EXTERNFN void
psyco_inline_frame_ends(le_frame_rec_t **word, long level, long place);

/* A compiled frame going on interpreted: psyco_resume_begin, then its
   f_localsplus and value stack items, in order, written by compiled code
   at psyco_resume_values_offset into what it gives and held by
   psyco_resume_values, and
   its blocks (psyco_resume_block); psyco_resume_run runs it in ceval from
   the instruction after 'lasti' and returns its result. Called from
   compiled code (pycompiler.c:resume_if_tracing). 'frame' says what is
   made where nothing stands for the call's frame yet: a frame object
   (RESUME_FRAME_OBJECT); nothing (RESUME_NO_FRAME); or, for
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
#if LE_HAS_INTERPRETER_FRAME
/* frame 'f' cleared as CPython clears a frame that ends, but its code,
   which the caller lets go: a frame object that outlives it takes it;
   else its locals go, then its function */
EXTERNFN void
le_frame_clear(le_frame_t *f);
/* the type of a generator of the code 'co': generator, coroutine or async
   generator, by its flags */
EXTERNFN PyTypeObject *
le_gen_type(PyCodeObject *co);
/* gen's header but its exception state and state, as a new one has
   it, for the function 'func' */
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

/* a cyclic collection can run inside any allocation of a gc object,
   where CPython doesn't leave it for the eval breaker */
#define LE_GC_IN_ALLOCATION \
    (!LE_HAS_TSTATE_EVAL_BREAKER && !LE_HAS_EVAL_BREAKER_GC)
/* what the glue from C into compiled code pushes to align the stack */
#define LE_GLUE_PAD 0x4e49474cL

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
       LE_TAKEOVER_FREED: the call is a free, the last thing f_lasti's
       instruction does, and ceval goes on after it with nothing pushed;
       LE_TAKEOVER_NONE: ceval can't take over here, the call being inside
       an instruction it can't pick up half-way */
    int takeover;
#if !LE_HAS_EXCEPTION_TABLE
    /* its block stack, as (type, handler, level) triples */
    int nblocks;
    int *blocks;
#endif
} le_record_frame_t;
enum {
    LE_TAKEOVER_NONE,
    LE_TAKEOVER_AFTER,
    LE_TAKEOVER_AGAIN,
    LE_TAKEOVER_FREED
};

/* The record of a call site from compiled code that can run Python (or
   walk, or collect): written into the code's extent
   (codemanager.c:psyco_code_record) and freed with it, found from the
   call's return address (psyco_call_record_at). 'count' levels shaped as
   CPython's frames, newest first: frame[i]'s caller is frame[i + 1], the
   last one's whatever the walk finds next. 'frozen' is the compiler's
   vinfo_ts at the call (dispatcher.c:psyco_freeze), the innermost
   level's vlocals with the others' inside them, each run-time value at
   its offset from the frame base less 'below' (le_record_data). A record
   with a return site has it just before it (returns.h). */
struct le_call_record_s {
    PyCodeObject *co; /* the machine frame's code */
    int lasti;        /* its instruction at the call */
    int count;
    int below;
    /* a compiled call's: its callee's function follows the values */
    bool callee;
    /* how many of the C call's arguments the frame owns follow them (and
       the callee's function) */
    unsigned char owned;
    /* a generator's body's call: the words it pushes above its return
       address, the last below the resume's return address (x64/
       iencoding.c:psyco_body_call_enter, body_call_words), so that a walk
       goes on from there; a yield's, the frame base a resume in another
       context pushes: 1 */
    unsigned short body_above;
    bool site; /* it has a return site before it (returns.h) */
    /* a compiled call's callee is a coroutine's body started by its
       await (frames.c:psyco_coros_realise) */
    bool coro;
    /* a yield's: an await's pause in an async generator's body, not a
       yield of its own (generators.h:LE_GEN_AWAIT_PAUSE) */
    bool await_pause;
    /* a yield's: a yield from's or an await's, its inner on the stack's
       top (LE_GEN_AWAITED_DEPTH), as CPython's genobject.c:_PyGen_yf
       tells by the instruction after it, known when it is compiled */
    bool yield_from;
    /* the inlining depth its state was frozen at, its levels and those
       newer that ceval runs during the call (vcompiler.h:call_in_ceval) */
    unsigned char depth;
    /* where a replay starts to reach the call (dispatcher.c:
       psyco_handoff_compile), its code block, NULL if there is none,
       and the count of respawn points to it */
    void *cont_from;
    int cont_cnt;
    /* that code once compiled, for the context 'cont_k' */
    code_t *cont_code;
    long cont_k;
#if ALL_CHECKS
    void *cont_check;
#endif
    Source *frozen;
    le_record_frame_t frame[1];
};
/* whether the yield whose place is 'lasti' (in bytes) in 'co' is a yield
   from's or an await's, as CPython's genobject.c:_PyGen_yf tells: by the
   instruction after it */
EXTERNFN bool
le_yield_is_from(PyCodeObject *co, int lasti);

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
   a compile stub's record says where its values are by them. Above them
   in the area, XMM0 to XMM5, where a returned shape's doubles may be. */
#define LE_STUB_SAVED_REGS 13
EXTERNVAR const reg_t le_stub_saved_regs[LE_STUB_SAVED_REGS];
#define LE_STUB_XMM_AREA 112
/* the return addresses of the calls out of stubs and glue that can run
   Python, at which a walk finds the frame base above and the record of the
   frame above that, or NULL before the compile has the frame's state: the
   compile stubs' and the respawns' calls to the compiler, and, where the
   word is the return address of the call that returned instead, a return
   site's call to the compiler (x64/iprocessor.c) */
#define LE_COMPILE_SITE 2
#define LE_COMPILE_CALLS 3
EXTERNVAR code_t *le_compile_returns[LE_COMPILE_CALLS];
/* whether a call's record gives 'vi' as ceval needs it, read or built
   from its parts where the call hands the frame over (codegen.c) */
EXTERNFN bool
psyco_record_gives(vinfo_t *vi);
/* a record for the next call po writes (PsycoObject.call_record), taken
   between blocks; none while respawning, whose code is written over. With
   'site', the call's return site is before it (returns.h). The records of
   C entries and of the hand-off stub have no code (co NULL). With
   'resume', the call may run Python, and the record says how ceval goes
   on with each level if the call hands the frame over: after the call
   instruction being compiled where this is its own call (pr.main_call),
   or before the instruction an eval_breaker test is for (pr.breaker_at),
   and every level out from the innermost after its call of the next in;
   or none does. 'lasti' is the innermost level's place. 'reg_pos', where
   the call pushed each register (psyco_call_psyco), or NULL. */
EXTERNFN void
psyco_call_record_new(PsycoObject *po, bool site, bool resume, int lasti,
                      const long *reg_pos);
/* The record of a yield in a generator's body, as a call's with a site:
   its stack, the value yielded on top, kept but for that value
   (le_record_frame_t.stacktop), as a hand-off to ceval and what a paused
   yield from awaits read it; at a YIELD_FROM, its place the instruction
   before, as CPython's */
EXTERNFN void
psyco_yield_record_new(PsycoObject *po, int lasti, const long *reg_pos);
/* whether the frame being compiled, at level 0, can be handed to ceval
   at a call (codegen.c) */
EXTERNFN bool
psyco_resumable(PsycoObject *po);
/* whether ceval could take over the frame being compiled before the
   instruction at 'at', as a hand-off there (pycompiler.c:frame_hands_off)
   would have it do (codegen.c) */
EXTERNFN bool
psyco_takes_over_at(PsycoObject *po, int at);
/* The record (po->call_record) of a free about to be emitted on a
   decref's zero path, a call that may run Python, as a C call's (none
   where the frame is returning: its finalisers don't see it). Nothing is
   emitted, so the code can't move to another buffer midway through the
   path. reg_pos as psyco_call_record_new's. */
EXTERNFN void
psyco_note_free(PsycoObject *po, const long *reg_pos);
/* the same for a call of a glue that can run Python on a path taken only
   at run time (x64/ipyencoding.c:CALL_GLUE) */
EXTERNFN void
psyco_note_glue_call(PsycoObject *po, const long *reg_pos);
/* whether a record can give virtual 'vi', at virtual depth 'level', to a
   reader that keeps it while the frame goes on compiled (not one that
   only a hand-off keeps, direct_hands_off) */
EXTERNFN bool
psyco_record_reads(vinfo_t *vi, int level);

/* The one way to read what a compiled frame holds, for gc and the
   cycle finder: each value its records give, once, through 'visit', which
   stops the read where it gives nonzero. 'value' is a real object
   (LE_FORM_REAL) or a compact block (LE_FORM_COMPACT); 'owned' says
   whether the frame owns a reference to it. A borrowed real value is
   given only where the record says it is a Python value (a local or a value
   stack item), never a part of a virtual, which may be a raw word. A
   constant is the code's, never given. */
#define LE_FORM_REAL 0
#define LE_FORM_COMPACT 1
typedef int (*le_frame_visit_t)(void *value, int form, int owned, void *arg);
/* every compiled frame of this thread in the call it is in */
EXTERNFN int
psyco_frames_visit(le_frame_visit_t visit, void *arg);
/* A run of compiled code from C: on its C stack, pointed to by its entry
   glue's run word (processor.h:LE_GLUE_RUN_AT) while its code runs, which
   finds it from the thread's chain of entry glues (frames.c:entry_at). The
   glue keeps the chain frame it entered from, which is the run's real
   frame where it has one, and a frameless run's function
   (eval_hook.c:le_run_frameless). A generator's step from C
   (generators.c:step_c) is a frameless run whose glue keeps no function:
   its own frame is the body's. */
typedef struct frame_runtime_s {
    /* ceval ran the real frame on to its end and popped it
       (psyco_resume_run) */
    int popped;
    /* ceval now runs the frame (psyco_resume_run): its locals and line are
       ceval's, and the compiled code under it waits for ceval's result */
    int resumed;
    /* the thread state it runs under: a subinterpreter's on the same
       thread doesn't see a frameless run of another's */
    PyThreadState *ts;
    /* a generator's step from C */
    int step;
    /* the frame base of its own frame once found (frames.c:own_base),
       which stays while its code runs, or NULL */
    char *own_base;
} FrameRuntime;

EXTERNVAR PyObject *psyco_coro_suspended;
/* what the paused body left for its await: out[0] the coroutine, out[1]
   the value it yielded, out[2] True where the coroutine is its real
   object, False where it is a block; new references */
EXTERNFN void
psyco_coro_taken(PyObject *out[]);
/* 'coro' (a block's address for a compact one, generators.h:
   le_gen_pause_t; the object where 'real') and 'value' kept for the
   await, references taken: the marker, a new reference */
EXTERNFN PyObject *
psyco_coro_suspend_keep(PyObject *coro, PyObject *value, int real);
/* the real object made for the body run as a call whose frame base is
   'base' (frames.c:coro_realise), as it pauses: taken from the record
   with its reference, its frame object no longer running; NULL if none
   was made */
EXTERNFN PyObject *
le_frame_coro_take(char *base);
/* the same for a generator compiled into its consumer's loop, whose frame
   object 'f' its yield gave up (psyco_inline_frame_left), as it is made
   compact there */
EXTERNFN PyObject *
le_frame_left_coro_take(PyFrameObject *f);
/* whether there is one for 'f' */
EXTERNFN long
le_frame_left_coro_waiting(PyFrameObject *f);
/* a coroutine's origin, from the walk (frames.c) */
EXTERNFN PyObject *
le_coro_origin(le_frame_t *own, int depth);
EXTERNFN void
psyco_coros_realise(void);
EXTERNFN PyObject *
psyco_resume_run_coro(struct resume_s *st, long lasti, long nstack, long level,
                      PyFunctionObject *func);

/* the run 'fr' starts, before its glue runs its code */
EXTERNFN void
psyco_frame_start_register(FrameRuntime *fr);
/* a frame object for a frameless run of 'func' not started, linked to the
   frames out of it; a new reference */
EXTERNFN PyFrameObject *
psyco_frameless_frame(PyFunctionObject *func);
EXTERNFN void
psyco_frame_start_unregister(FrameRuntime *fr);
/* 'f' or the first complete frame out of it, or NULL */
EXTERNFN le_frame_t *
psyco_complete_frame(le_frame_t *f);
/* the compiled frame running code 'co' goes on in ceval at its next
   resume test: tracing is on, or Python wrote its locals where it
   couldn't be handed to ceval */
EXTERNFN int
psyco_frame_goes_interpreted(PyCodeObject *co);
/* The Python levels of this thread's runs that ceval's count lacks:
   compiled calls and inlined frames count nothing, so every level of each
   run but its own frame, which its entry counted, up to the frame in its
   C call, with the frames inlined in it, from the innermost run out to
   the one in whose C call the count was last brought up to date
   (threadstate.h:counted_frame). A run in no known call, or whose frame
   ceval runs on, has none. */
EXTERNFN int
psyco_levels_uncounted(void);
/* The same, walked only as far as the innermost frame the last call of
   this walked, if it is still the same there (its frame base, return
   address and caller's frame base, under the same entry and
   counted_frame), whose levels out from it it remembered; remembers them
   for the next. A frame at that place with other levels out from it
   would make the count wrong: only for placing depth_low
   (mechanisms/recursion.h:le_depth_move_on), which takes the exact count
   before it raises. */
EXTERNFN int
psyco_levels_uncounted_since(void);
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
   into the frame of its traceback entry, or a frame object whose words
   no compiled code reads (frames.c:view_sync). NULL clears a slot (an
   unbound local); LE_LOCAL_UNKNOWN leaves it. */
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
/* Called from compiled code that goes on in ceval when this call
   returns, at the instruction its record names: a coroutine's body
   entering an exception handler that can await
   (mergepoints.c:psyco_handler_awaits), as ceval keeps the exception
   handled in the coroutine, a body whose locals were written, or a frame
   whose hand-off waited for its instruction's end. 0. */
EXTERNFN int
le_hand_off_caller(void);
/* the frame object of the generator's body that calls this, a new
   reference; NULL, with an exception or none */
EXTERNFN PyFrameObject *
le_gen_calling_body_frame(void);
EXTERNFN void
le_hand_off_all(void);
/* Called by le_handoff_stub: 'sp' is the stack pointer the call
   returned with, 'k' its return context (returns.h), 'saved' the
   registers the stub pushed: the parts, last first, RAX, then 'k', which
   are set to the frame's result and the stack pointer to go on with. */
typedef struct {
    code_t *target; /* where to go on: in the frame, or where it returns */
    long r10;       /* the context it goes on in (returns.h) */
} le_handoff_return_t;
EXTERNFN le_handoff_return_t
le_handoff_returned(long *sp, long *saved, long k);
/* where a call's return address is replaced by it (x64/iprocessor.c) */
EXTERNVAR code_t *le_handoff_stub;

/* A generator's frames (frames.c, "Generators"). le_gen_body_frame: the
   frame object of the body of a started, unfinished generator whose words
   are 'w', of the function 'func', the same object until the body ends,
   kept by its frame_obj word; a new reference, or NULL (with an exception,
   or none where there is no frame to give). */
struct le_gen_words_s;
EXTERNFN PyFrameObject *
le_gen_body_frame(struct le_gen_words_s *w, PyFunctionObject *func);
/* the generator whose words are 'w' is cleared without its body ending:
   a frame object made for its body takes the locals it is paused with, as
   new references, and the body's frame record goes; what the yield's
   record owns is left to the caller, to drop once it has freed the tiny
   stack. The exception set, if any, is kept. */
EXTERNFN void
le_gen_frames_end(struct le_gen_words_s *w, bool cleared);
#if LE_HAS_INTERPRETER_FRAME
/* the generator's frame 'frame' is cleared: a frame object linked to it
   takes its own copy of it, as CPython's take_ownership gives it, holding
   its own references, and the frame lets go of the frame object; the
   frame's own references go with the generator */
EXTERNFN void
le_gen_frame_obj_own(le_frame_t *frame);
#endif
/* The frame object of a real generator not started yet, 'g' of words
   'w', code 'co', in 'globals' and of the function 'func' where known,
   whose frame 'from' holds what its call bound: made the first time
   (CPython's place before the first instruction, its locals what 'from'
   holds) and kept for 'w' until its body starts and takes it over
   (le_gen_unstarted_frame_start), or the generator ends unstarted
   (le_gen_unstarted_frame_drop). A new reference, or NULL with an
   exception. */
EXTERNFN PyFrameObject *
le_gen_unstarted_frame(struct le_gen_words_s *w, PyCodeObject *co,
                       PyObject *globals, PyFunctionObject *func,
                       le_frame_t *from);
/* the generator of words 'w' starts from its frame 'to': what was written
   to the frame object kept for it, if any, goes into 'to' first */
EXTERNFN void
le_gen_unstarted_frame_written(struct le_gen_words_s *w, le_frame_t *to);
/* the body of 'w' started, its frame base 'base': the frame object kept
   for it, if any, its level 0's, reading the body's values from now on */
EXTERNFN void
le_gen_unstarted_frame_start(struct le_gen_words_s *w, char *base);
EXTERNFN void
le_gen_unstarted_frame_drop(struct le_gen_words_s *w);
/* the frame object of the body of 'w', running or in ceval's hands, if
   one was made, visited, for its generator's traverse */
EXTERNFN int
le_gen_running_frame_visit(struct le_gen_words_s *w, visitproc visit,
                           void *arg);
/* the frame object kept for 'w', if any, visited, for its generator's
   traverse */
EXTERNFN int
le_gen_unstarted_frame_visit(struct le_gen_words_s *w, visitproc visit,
                             void *arg);
/* where CPython's frame of a generator not started yet is: its
   RETURN_GENERATOR (the instruction after it where a frame's place is the
   next instruction), or before the first instruction; in bytes */
EXTERNFN int
le_code_unstarted_lasti(PyCodeObject *co);
/* Called by le_gen_handoff_stub (x64/iprocessor.c) at a resume of a
   generator handed to ceval, 'sp' the resumer's stack pointer, at the
   return address of its call, with the value sent (a new reference) or,
   in context 'k' LE_RETURN_ERROR, the exception set, and its words 'w'. Sets
   out[0] to what RAX goes on with and out[1] to R11's. Where 'target' is NULL
   the stub returns as a yield does, in context r10: ceval has yielded, or
   ended the body; else it goes on at 'target', the body's own yield, in
   context r10, as the resume would have. */
typedef struct {
    code_t *target;
    long r10;
} le_gen_handoff_t;
/* where a stub returns from, as a yield does: a lone ret (x64/iprocessor.c) */
EXTERNVAR code_t *le_gen_handoff_ret;
EXTERNFN le_gen_handoff_t
le_gen_handoff_resumed(char *sp, PyObject *sent, long k,
                       struct le_gen_words_s *w, long *out);
/* the return address in the word at 'at', the original where the stub
   replaced it */
EXTERNFN code_t *
le_handoff_original(code_t **at);

/* CPython's getter or setter of 'tp''s attribute 'name' replaced by
   'ours' (NULL keeps CPython's), and its method's C function by 'meth'
   (taking its arguments as 'flags' say), 'ours' given the rest of
   CPython's definition: CPython's definition, or NULL where the type has
   none */
EXTERNFN PyGetSetDef *
le_getset_replace(PyTypeObject *tp, const char *name, PyGetSetDef *ours);
EXTERNFN PyMethodDef *
le_method_replace(PyTypeObject *tp, const char *name, int flags,
                  PyCFunction meth, PyMethodDef *ours);

#endif /* _FRAMES_H */
