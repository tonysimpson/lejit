/***************************************************************/
/***          Language-dependent structures                    ***/
/***************************************************************/

#ifndef _PYCHEADER_H
#define _PYCHEADER_H

#include "../mechanisms/code.h"
#include "../psyco.h"
#include <compile.h>
#include <frameobject.h>

/* "Frames": the Python compiler may be interrupted between the
   compilation of two opcodes. Any local data it needs that should
   persist across such interruptions must be stored in the PsycoObject
   driving compilation. The PsycoObject plays the same role as the
   FrameObject in normal interpretation. The usual fields of
   FrameObjects are split into two groups:

   1) in the 'vlocals' array, as 'vinfo_t' structures. This makes
      dynamically-staged variables, that is, whose value may be known
      at compile-time, run-time or virtual-time only. Use the LOC_xxx
      macros to access these variables.

   2) in the 'pr' field whose structure is defined below. For
      compile-time-only data.

   IMPORTANT: the dispatcher only looks at LOC_xxx variables to
   determine if the needed code has already be compiled. If two
   PsycoObjects differ only by their 'pr' field, the code that
   the compiler would emit in each case must be interchangeable
   (but not necessary identical, as different optimizations
   could be done).
*/

#define INDEX_LOC_CONTINUATION 0 /* return address in the stack */
#define INDEX_LOC_GLOBALS 1      /* globals() dict object */
#define INDEX_LOC_INLINING 2     /* for function inlining */
/* the frame's builtins dict: fixed when the frame starts, as f_builtins,
   so a vlocal and not a 'pr' field (the note above) */
#define INDEX_LOC_BUILTINS 3
/* a known 1 where the frame's machine frame is a generator's body, its
   frame on its tiny stack and reached through R12 (x64/iencoding.h:
   LE_BODY_CODE), else NULL: code compiled for each never joins the
   other's. A callee's frame, inlined or called directly, takes its
   caller's (psyfunc.c:fncall_bind). */
#define INDEX_LOC_SEGMENT 4
/* for a frame called directly by compiled code that shares virtual
   instances with it (psyfunc.c:share_instances), once it has written into
   one, a holder of those it wrote, each at its index in the order the
   caller shared them, so that what it wrote goes back with its return
   even where no local holds them any more (pobject.h:
   PsycoInstance_Writes); else NULL */
#define INDEX_LOC_SHARED 5
/* the frame's frame object, once its own code has asked for it (a
   traceback entry, sys._getframe()): owned, and given again at each later
   request of the frame's (pycompiler.c:frame_held_set); a value that may be
   NULL after a merge point; NULL before the first request. Generator and
   coroutine code holds none here (pycompiler.c:frame_holds): a body keeps
   its own in its generator (Python/frames.c:body_frame_kept). */
#define INDEX_LOC_FRAME 6
#define INDEX_LOC_LOCALS_PLUS 7 /* start of local variables + stack */

/* LOC_INLINING's array, while a frame is inlined: the parent's code
   object, position and code serial (psyfunc.c:psyco_save_inline_po), the
   inlined frame's function where the call knows it, else
   (((i << 16) | j) << 1) | 1 if it is run-time and the parent's vlocal i
   (j 0) or that vlocal's item j - 1 (a generator's function), else 0, the
   continuation, then the parent's vlocals. */
#define LOC_INLINE_CO 0
#define LOC_INLINE_NEXT_INSTR 1
#define LOC_INLINE_SERIAL 2
#define LOC_INLINE_FUNC 3
#define LOC_INLINE_CONT 4
#define TOTAL_LOC_INLINE 5

/* LOC_INLINE_CONT's array: what the calling instruction does with the
   body's result. Its first items are fixed constants, so only states
   with the same continuation match:
   - the tail: 0 for a generator compiled into its loop, whose FOR_ITER is
     compiled again with the value (psyfunc.c:psyco_gen_inline_next);
     else the number of stack items the instruction pops, under the flags
     of what it had done before the call, which hold when it ends with the
     result pushed (pycompiler.c:psyco_pycompiler_mainloop);
   - the step run on the result first (psyfunc.h:inline_step_fn), or 0
     where the result is the instruction's;
   - the step's number, which the step reads as it likes;
   then the values the step needs (psyfunc.c:psyco_inline_continue). */
#define LE_CONT_TAIL 0
#define LE_CONT_STEP 1
#define LE_CONT_STEP_NO 2
#define LE_CONT_SAVED 3

#define LE_INLINE_CONT_POPS 0xffff
#define LE_INLINE_CONT_CALL (1 << 16)     /* a CALL_*: call_ended */
#define LE_INLINE_CONT_PYTHON (1 << 17)   /* pr.python_call */
#define LE_INLINE_CONT_PROXY (1 << 18)    /* pr.proxy_write */
#define LE_INLINE_CONT_BLOCKING (1 << 19) /* po->blocking_call */
#define LE_INLINE_CONT_OP (1 << 20)       /* an operator: its result pushed */
/* FOR_ITER's __next__: its result pushed, and a StopIteration it raises
   ends the loop (pycompiler.c:psyco_pycompiler_mainloop) */
#define LE_INLINE_CONT_ITER (1 << 21)
/* next(it, default)'s __next__ (a CALL_*'s tail): a StopIteration it
   raises gives the default, its step's saved value, as the call's
   result (pycompiler.c:psyco_pycompiler_mainloop) */
#define LE_INLINE_CONT_STOP (1 << 22)
/* UNPACK_SEQUENCE's __next__: the instruction is compiled again, its
   result taken in or, for a StopIteration it raises, its iterator ended
   (pycompiler.c:unpack_iterated) */
#define LE_INLINE_CONT_AGAIN (1 << 23)
/* STORE_ATTR's and DELETE_ATTR's __setattr__ or __delattr__ (with _OP):
   its result dropped, nothing pushed */
#define LE_INLINE_CONT_DROP (1 << 24)
/* LOAD_METHOD's (with _OP): its result pushed with the NULL of an
   attribute that is not a method */
#define LE_INLINE_CONT_WITH_NULL (1 << 25)
/* LOAD_ATTR's or LOAD_METHOD's __getattr__ (with _OP): an exception it
   raises gets PyObject_GetAttr's AttributeError context, of the owner and
   name its step saves
   (pycompiler.c:psyco_pycompiler_mainloop) */
#define LE_INLINE_CONT_ATTR_ERROR (1 << 26)
/* hasattr's or getattr(o, name, default)'s __getattr__ (a CALL_*'s
   tail): an AttributeError it raises gives its step's saved value, False
   or the default, as the call's result
   (pycompiler.c:psyco_pycompiler_mainloop) */
#define LE_INLINE_CONT_ABSENT (1 << 27)
/* GET_ITER's __iter__ (with _OP): its result pushed, with the index
   GET_ITER leaves above it where it leaves one */
#define LE_INLINE_CONT_GET_ITER (1 << 28)
/* CONTAINS_OP's __contains__ (with _OP): its result's truth pushed as a
   bool, inverted for 'not in' (this flag) */
#define LE_INLINE_CONT_NOT_IN (1 << 29)
/* COMPARE_OP's rich comparison method (with _OP): its result pushed, as
   bool() of it where the instruction asks for one (this flag) */
#define LE_INLINE_CONT_TO_BOOL (1 << 30)
/* a truth test's __bool__ (with _OP): the instruction is compiled again,
   its operand replaced by the bool the method gave
   (pycompiler.c:psyco_pycompiler_mainloop) */
#define LE_INLINE_CONT_TRUTH ((int)(1U << 31))

/* A generator or coroutine compiled into its consumer has two more
   slots, after its free variables and before the stack: what YIELD_VALUE
   does (GENEXPR_*, a compile-time value, so versions for different
   consumers never match at a merge point) and 'acc', which the mode
   gives a meaning. */
/* A coroutine awaited as soon as it is made (await f(x)), run as a call
   (psyfunc.c:psyco_coro_start, psyco_call_genexpr): its RETURN_VALUE
   returns the await's value, and an await inside that suspends makes the
   coroutine compact there and returns psyco_coro_suspended
   (pycompiler.c:pause_virtual). acc is its function. */
#define GENEXPR_DIRECT 9
/* A generator compiled into the for loop that steps it
   (psyfunc.c:psyco_gen_inline_next), inlined there from where it paused to
   its yield, which leaves it paused in the loop's virtual generator and
   gives the loop's FOR_ITER the value; its return ends it. acc is
   unused. */
#define GENEXPR_INLINED 13
/* a generator's own body, run on its tiny stack (generators.h): a yield
   returns to the resumer and goes on when the call address is called */
#define GENEXPR_BODY 17
/* the most frames inlined, each in the one before (pr.inline_depth); a
   tier's inline_depth is at most this (vcompiler.h:le_tier_t) */
#define LE_INLINE_DEPTH 5
/* the most classes a path keeps checked at once (pr.type_checked) */
#define LE_TYPES_CHECKED 4
#define GENEXPR_SLOTS 2
/* the code whose body may run compiled on its own frame, with the slots
   above (psyco_generator_mode) */
#define LE_BODY_FLAGS (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)
#define GENEXPR_SLOT_MODE(co) (INDEX_LOC_LOCALS_PLUS + le_code_nlocalsplus(co))
#define GENEXPR_SLOT_ACC(co) (GENEXPR_SLOT_MODE(co) + 1)

#define LOC_CONTINUATION (po->vlocals.items[INDEX_LOC_CONTINUATION])
#define LOC_GLOBALS (po->vlocals.items[INDEX_LOC_GLOBALS])
#define LOC_INLINING (po->vlocals.items[INDEX_LOC_INLINING])
#define LOC_BUILTINS (po->vlocals.items[INDEX_LOC_BUILTINS])
#define LOC_SEGMENT (po->vlocals.items[INDEX_LOC_SEGMENT])
#define LOC_SHARED (po->vlocals.items[INDEX_LOC_SHARED])
#define LOC_FRAME (po->vlocals.items[INDEX_LOC_FRAME])
#define LOC_LOCALS_PLUS (po->vlocals.items + INDEX_LOC_LOCALS_PLUS)

/* a try or loop block of the code being compiled */
typedef struct {
    int b_type;    /* the SETUP_* opcode that opened it */
    int b_handler; /* where it goes, in bytes */
    int b_level;   /* the value stack's depth in it */
} le_block_t;

/* room for the machine frame's blocks and those of a generator compiled
   into its consumer's loop, above them */
#define LE_MAXBLOCKS (2 * CO_MAXBLOCKS)

/* pr.ex_keywords for a dict no one else holds */
#define EX_KEYWORDS_OWN 2

/* how many tuples' identity words an instruction's direct calls can leave
   for its end; more are taken at their call */
#define LE_SHARED_PENDING 8

/* pr.thrown at a body's start (frames.h:le_code_unstarted_lasti) */
#define LE_THROWN_UNSTARTED 2

typedef struct {
    PyCodeObject *co; /* code object we are compiling */
    int next_instr;   /* next instruction to compile, maybe |NEXT_INSTR_POP */
    short auto_recursion; /* # levels to auto-compile calls to Python functions
                           */
    char inline_depth;    /* how many frames are inlined, each in the one
                             before, with the machine frame's first: 0
                             when compiling the machine frame's own code.
                             Each level's LOC_INLINING holds its parent's
                             locals, whose own holds the next out
                             (psyfunc.c:psyco_save_inline_po) */
    unsigned char iblock; /* index in blockstack */
    unsigned char tier;   /* the allowances compiled under (le_tiers) */
    /* while frames are inlined, how many of the blocks there were as each
       level was entered, by its parent's level: those above a level's are
       its own, a generator's compiled into its consumer's loop
       (pycompiler.c:level_blocks) */
    unsigned char block_bases[LE_INLINE_DEPTH];
    char class_unchecked; /* a hand-off's replay, from its call to where
                             the frame is handed over: a class may have
                             been assigned, and the known types are
                             forgotten as each instruction ends
                             (pobject.c:Psyco_ForgetClasses) */
    char python_call;     /* a call that may run Python code, so may have
                             started tracing, was emitted in this instruction
                             (pycompiler.c:resume_if_tracing) */
    char proxy_write;     /* this instruction stores or deletes an item of
                             what may be a frame-locals proxy */
    char resume_pending;  /* test for tracing at the next instruction: after
                             an inlined frame's return, or at a handler */
    char return_tagged;   /* the frame is on its way out
                             (pycompiler.c:exit_function): its calls get
                             no record, so a walk doesn't see it */
    char handing_off;     /* code compiled after a call by a replay to it
                             (dispatcher.c:psyco_replay_compile): the
                             frame is handed to ceval at its next
                             instruction in the level the call was in
                             or one out from it; that level's
                             inline_depth + 1 */
    char go_interpreted;  /* the frame goes on in ceval from the next
                             instruction: a type-promotion site's
                             megamorphic version (Psyco_NeedType) */
    char thrown;          /* a generator's entry for a throw() at its
                             place: the exception set as it is entered
                             is raised there, before any instruction
                             (eval_hook.c:face_step);
                             LE_THROWN_UNSTARTED at its body's start,
                             where its traceback entry is CPython's
                             unstarted frame's */
    char params_words;    /* a body's entry whose parameters' slots may
                             hold a block's word (generators.c:
                             le_gen_start_enter), read before the first
                             instruction */
    char resume_only;     /* a paused body's entry at its yield
                             (generators.h:le_gen_pause_t): the yield
                             compiled is only the code that resumes */
    char ex_call;         /* the call being compiled is an f(*a, **kw)
                             call of a Python function, whose frame is
                             counted without the recursion limit's test
                             (psyfunc.c:psyco_call_pyfunc) */
    char ex_keywords;     /* the call being compiled is an f(*a, **d)
                             call whose keywords are a run-time exact dict
                             the binder may read (psyco_dict_keywords);
                             EX_KEYWORDS_OWN where the call site made d */
    char ex_method;       /* the call being compiled is an f(*a, **kw)
                             of a bound method, which CPython runs from C
                             (PyObject_Call) */
    int call_site;        /* 1 + the CALL_* instruction being compiled, or 0 */
    char call_noted;      /* the C call being emitted has a record: it can
                             be walked over (codegen.c:psyco_note_call_site) */
    PyObject *changing_globals; /* names of globals detected to change: saved
                                   in snapshots, so a respawn replays the same
                                   LOAD_GLOBAL decisions; shared, so never
                                   changed in place (mark_varying) */
    PyObject *stored_globals;   /* names the machine frame's own code stores
                                   or deletes, likewise: read only at
                                   inline_depth 0, as an inlined function's
                                   globals may be another module's */
    le_block_t blockstack[LE_MAXBLOCKS]; /* for try and loop blocks */

    /* fields after 'blockstack' are not saved in a FrozenPsycoObject */
    /* the instruction being compiled is a call whose callable is called
       at this level + 1, whose first call that may run Python is the
       call itself, leaving its result on the first 'main_call_kept' stack
       items (codegen.c:psyco_resume_mark); 0 where there is none */
    char main_call;
    int main_call_kept;
    int main_call_pops; /* and the items it takes above them */
    /* 1 + the instruction an eval_breaker test is before, or 0 */
    int breaker_at;
    /* the instruction being compiled resumed a generator: a call like
       any other, whose threshold compare is all a changed setting needs
       (psyfunc.c:gen_resume_words), with no test after it */
    char resumed_gen;
    /* the path comes straight from a yield's resume point, with no merge
       point or back edge since: a back edge there has no eval_breaker
       test, as the consumer tests once an item */
    char from_yield;
    /* the value being let go of is the last thing the instruction being
       compiled does, its stack and locals already as after it: a free it
       makes can hand the frame to ceval (LE_TAKEOVER_FREED) */
    char free_ends;
    int stack_base;  /* number of items before the stack in LOC_LOCALS_PLUS */
    int stack_level; /* see note below */
    int inline_tail; /* the tail (LE_CONT_TAIL) of the instruction being
                        compiled, LE_INLINE_CONT_CALL, _OP or _ITER with the
                        stack items it pops, or 0: its call may be inlined, and
                        returns into the instruction (LOC_INLINE_CONT);
                        read and cleared by the first Python call it
                        reaches */
    /* the operation an operator's, len()'s, FOR_ITER's, next()'s or an
       attribute instruction's tail is for, and its operands (next()'s
       default the second, a load's name), which a special method's meta
       compares with its own before letting its call take the tail
       (Objects/ptypeobject.c, Objects/pobject.c:call_hook); getattr's
       default, NULL for hasattr's False, the third; set with the tail by
       psyfunc.h:le_inline_set, compared by le_inline_for */
    const void *inline_op;
    vinfo_t *inline_a, *inline_b, *inline_dflt;
    /* where binary_op1 or binary_iop1 is while it calls a slot's meta:
       NUMBER_AT_* (Objects/pabstract.h), and for NUMBER_AT_BINARY the slot
       it calls next if this one declines, else NULL */
    int number_at;
    void *number_next;
    /* the step a special method's meta gives the call it makes next, for
       the continuation if it is inlined (psyfunc.c:psyco_call_with_step) */
    struct inline_step_s *inline_step;
    /* the compact tuple key of the dict operation being compiled, whose
       items stay read until it ends (Objects/pdictobject.c:key_kept) */
    vinfo_t *kept_key;
    char in_step; /* an inlined call's step is being compiled: nothing may
                     promote (psyfunc.c:psyco_inline_continue) */
    co_report_t *merge_points; /* see mergepoints.h */
    vinfo_t *exc;     /* current compile-time (pseudo) exception, see below */
    vinfo_t *val;     /* exception value */
    vinfo_t *tb;      /* traceback object */
    char pieces;      /* a pieces list may be live (plistobject.c:
                         PsycoList_ForcePieces); set when unsure */
    char handled;     /* a handled exception may be virtual (pycompiler.c:
                         PsycoException_MakeHandled); set when unsure */
    char instances;   /* a virtual instance may be live (pobject.c:
                         PsycoInstance_MakeReal); set when unsure */
    char no_replay;   /* past the last place a replay can stop before a
                         merge point: nothing may make a respawn point */
    int inlgen_place; /* where the EYield raised pauses the generator */
    char inlgen_escape; /* the EYield is a yield from's of what isn't
                           compiled in: the generator is made real at its
                           next step (psyfunc.c:psyco_gen_inline_escape) */
    /* the identity words of tuples passed to direct calls in this
       instruction, by stack depth (psyfunc.c:psyco_take_shared_tuples) */
    int shared_pending;
    int shared_words[LE_SHARED_PENDING];
    /* an instance was taken back compact after a call in this instruction
       (pobject.c:iCOMPACT_TAKEN) */
    char compact_taken;
    /* the classes whose state one guard checked on this path, with
       nothing since that could change a class (pobject.c:type_changed);
       a new block starts with none */
    char types_checked;
    struct {
        PyTypeObject *tp;
        struct attr_guard_s *state; /* NULL: that guard fails here */
    } type_checked[LE_TYPES_CHECKED];
} pyc_data_t;

/* what may change a class's state (Python code, a finaliser, a C call
   that may collect) has been emitted */
#define LE_TYPES_MAY_CHANGE(po) ((po)->pr.types_checked = 0)

#define AUTO_RECURSION_MAX 200
#define AUTO_RECURSION(r) ((r) > AUTO_RECURSION_MAX ? AUTO_RECURSION_MAX : (r))

/* Note.
   'stack_level' is stored in 'pr'. To do so we must assume that the level
   of the interpreter value stack is always the same when execution reaches
   the same position in the bytecode. This is normally the case in Python,
   with a few exceptions that need to be worked around ('finally:' clauses
   in the original interpreter are invoked with a variable number of objects
   pushed on the stack; the present interpreter always only pushes one,
   grouping objects in a tuple if necessary (remember that tuples are
   abstracted to virtual-time, so this doesn't mean we loose time building
   and deconstructing Python tuples)).

   The same assumption holds for the other fields of pyc_data_t but only
   'stack_level' needs special care.
*/

#include "../cf_flags.h"
#endif /* _PYCHEADER_H */
