/* Generators: a call address and a tiny stack.

   A LeJIT generator is virtual (no memory: the compiler knows where it
   is), compact (a block of its code's generator layout) or real (a CPython
   generator, coroutine or async generator object, made only when it
   escapes; the block then forwards to it). Compact and real hold the same
   two words: the call address, which is a stub or the address after a
   yield, and the address of the generator's tiny stack.

   The call address says the state: the start stub, created; a running
   stub, running; a finished stub, finished; the hand-off stub, in ceval's
   hands; anything else, paused at a yield, whose resume point starts with
   the 7-byte no-op leading to its record, as a return address does.

   A resume is a plain call of the call address on the resumer's own
   stack (its frame base pushed, the return address above it), after
   storing the kind's running stub as the call address; the sent value
   travels as a return passes it, the words' address in R11. A value's
   resume passes no context; one in another context (the error context
   with the exception set for throw() and close()) calls the place
   LE_GEN_THROW_ENTRY bytes before the call address instead, with the
   context in R10. The code it reaches, a yield's resume point or
   the start stub, puts the body's frame base in R12; the body runs on
   the resumer's stack, its frame on the tiny stack reached through R12
   (x64/iencoding.h:LE_BODY_STACK). The running and finished stubs raise
   on the resumer's stack and leave the tiny stack alone. A yield stores
   where it goes on and returns with a plain 'ret'. The interfaces below
   are each area's of the rebuild; one not built yet aborts
   (generators_unbuilt.c). */
#ifndef LE_GENERATORS_H
#define LE_GENERATORS_H
#include "psyco.h"
#include "vcompiler.h"
#include "compact.h"
#include "returns.h"
#include "Python/frames.h"

/* The two words, the same in a compact block's slots 0 and 1 and in a
   real object after the end of its frame. */
typedef struct le_gen_words_s {
    code_t *call; /* the call address */
    char *stack;  /* the tiny stack's address: its top, the end it grows
                     down from; le_gen_no_stack until the first run */
} le_gen_words_t;

/* The words at a tiny stack's top, just below its address. The body's
   frame base b is &marker: the marker, where a return address would be,
   tells a body's frame from others; a walk out of a running body goes on
   at the resume's return address, above the words the body's call
   pushed (Python/frames.c:walk_out_slot). Its slots are below b. */
typedef struct le_gen_top_s {
    code_t *marker;        /* le_gen_marker, written at allocation */
    size_t size;           /* the stack's size, its pool class */
    le_gen_words_t *owner; /* the words naming it (moved when made real) */
    char *sp;              /* where the paused body's frame ends */
    /* the body's frame object, once asked for (Python/frames.c:
       body_frame_kept): owned, kept across its yields until it ends */
    PyFrameObject *frame;
    void *unused; /* keeps the top a multiple of 16 bytes */
} le_gen_top_t;
#define LE_GEN_TOP(stack) ((le_gen_top_t *)(stack) - 1)
#define LE_GEN_FRAME_BASE(stack) ((char *)&LE_GEN_TOP(stack)->marker)
/* the address at every body's frame base (x64/iprocessor.c), never run */
EXTERNVAR code_t *le_gen_marker;

/*** compact form, stubs, the stack pool (generators.c) ***/

typedef enum {
    LE_GEN_GENERATOR,
    LE_GEN_COROUTINE,
    LE_GEN_ASYNC,
    LE_GEN_KINDS
} le_gen_kind_t;
/* by the code's flags: a generator-based coroutine is a generator */
EXTERNFN le_gen_kind_t
le_gen_kind_of(PyCodeObject *co);

enum {
    LE_GEN_CREATED,
    LE_GEN_SUSPENDED,
    LE_GEN_RUNNING,
    LE_GEN_FINISHED,
    LE_GEN_HANDED_OFF
};
/* the state the call address says */
EXTERNFN int
le_gen_state(code_t *call);

/* What slot 'i' of the frame of 'co' holds as its body starts: a
   parameter's value, a cell (its own, made from its parameter where it
   is one), a free variable's cell from the function's closure, or
   nothing. The body's entry finds each in its word below the frame
   base (LE_GEN_LOCAL), owned. */
enum {
    LE_GEN_SLOT_NONE,
    LE_GEN_SLOT_PARAM,
    LE_GEN_SLOT_CELL,
    LE_GEN_SLOT_FREE
};
static inline int
le_gen_body_slot(PyCodeObject *co, int i)
{
    int k, nparams = co->co_argcount + co->co_kwonlyargcount +
                     ((co->co_flags & CO_VARARGS) != 0) +
                     ((co->co_flags & CO_VARKEYWORDS) != 0);
    for (k = 0; k < le_code_ncells(co); k++)
        if (le_code_cell_slot(co, k) == i)
            return LE_GEN_SLOT_CELL;
    for (k = 0; k < le_code_nfrees(co); k++)
        if (le_code_free_slot(co, k) == i)
            return LE_GEN_SLOT_FREE;
    if (i >= nparams)
        return LE_GEN_SLOT_NONE;
    /* a parameter whose cell has a slot of its own starts unbound */
    for (k = 0; k < le_code_ncells(co); k++)
        if (le_code_cell_arg(co, k) == i)
            return LE_GEN_SLOT_NONE;
    return LE_GEN_SLOT_PARAM;
}
/* The body's frame on its tiny stack: its frame base at the top's
   marker, then a word for each slot of the frame, slot i at
   LE_GEN_LOCAL(stack, i); its stack pointer at entry is LE_GEN_ENTRY_DEPTH(co)
   below the stack's address. */
#define LE_GEN_FRAME_DEPTH ((long)sizeof(le_gen_top_t))
#define LE_GEN_LOCAL(stack, i) \
    ((PyObject **)((stack) - LE_GEN_FRAME_DEPTH) - 1 - (i))
#define LE_GEN_ENTRY_DEPTH(co) \
    (LE_GEN_FRAME_DEPTH + (long)sizeof(long) * le_code_nlocalsplus(co))
/* A generator expression that takes its argument's iterator before
   RETURN_GENERATOR, as CPython 3.15's does, takes it at the call: the
   block keeps it after the parameters, and the body starts after the
   GET_ITER (le_gen_iter_start) with it on its stack, in the word below
   the slots (LE_GEN_LOCAL(stack, nlocalsplus)), and its stack pointer at
   entry LE_GEN_START_DEPTH below the stack's address. */
#define LE_GEN_START_DEPTH(co, iter) \
    (LE_GEN_ENTRY_DEPTH(co) + ((iter) ? (long)sizeof(long) : 0))
/* the place after that GET_ITER, where the body of 'co' starts; 0 where
   it takes no iterator at the call */
EXTERNFN int
le_gen_iter_start(PyCodeObject *co);

/* The stubs (x64/iprocessor.c). Each kind's running and finished stubs
   sit side by side, LE_GEN_STUB_SIZE apart, so that "running" and
   "finished" are each one range test. */
#define LE_GEN_STUB_SIZE 32
/* the size of the entry before each call address for a resume in a
   context other than a value's: a jump */
#define LE_GEN_THROW_ENTRY 5
EXTERNVAR code_t *le_gen_start_stub;
EXTERNVAR code_t *le_gen_running_stubs;
EXTERNVAR code_t *le_gen_finished_stubs;
EXTERNVAR code_t *le_gen_handoff_stub; /* area c's */
#define LE_GEN_RUNNING_STUB(kind) \
    (le_gen_running_stubs + (kind) * LE_GEN_STUB_SIZE)
#define LE_GEN_FINISHED_STUB(kind) \
    (le_gen_finished_stubs + (kind) * LE_GEN_STUB_SIZE)
#define LE_GEN_IS_RUNNING(call)                             \
    ((uintptr_t)((code_t *)(call) - le_gen_running_stubs) < \
     (uintptr_t)LE_GEN_KINDS * LE_GEN_STUB_SIZE)
#define LE_GEN_IS_FINISHED(call)                             \
    ((uintptr_t)((code_t *)(call) - le_gen_finished_stubs) < \
     (uintptr_t)LE_GEN_KINDS * LE_GEN_STUB_SIZE)

/* the top of an unstarted generator's stack: a resume writes its two
   words there, and the start stub copies them to the stack it allocates */
EXTERNVAR char *le_gen_no_stack;

/* a compact block's words */
#define LE_GEN_BLOCK_WORDS(c) ((le_gen_words_t *)(c)->slots)
/* the words of a generator: 'g' a block's word (tagged), or a real
   object, NULL if not ours */
EXTERNFN le_gen_words_t *
le_gen_words_of(PyObject *g);
/* the layout of the blocks of generators of 'co'; NULL with an exception */
EXTERNFN le_layout_t *
le_gen_layout(PyCodeObject *co);
/* the kind of generator whose blocks have layout 'l', or -1 where
   le_gen_layout gives no layout 'l' */
EXTERNFN int
le_gen_layout_kind(le_layout_t *l);
/* whether a generator of 'func' runs its body compiled, as LeJIT's:
   1; 0 where it is left to CPython; -1 with an exception */
EXTERNFN int
le_gen_compiled(PyFunctionObject *func);
/* the same, and where it does, the body is kept for 'func''s globals and
   builtins: a generator of the same code with other globals is CPython's,
   as a call of a function is (eval_hook.c), not compiled again for each */
EXTERNFN int
le_gen_compiled_claim(PyFunctionObject *func);
/* the same for a generator of code 'co' whose frame has these globals
   and builtins */
EXTERNFN int
le_gen_compiled_for(PyCodeObject *co, PyObject *globals, PyObject *builtins);
/* whether a generator of code 'co' runs its body compiled whatever its
   function's globals (the start stub compiles it for them): 1, 0, or -1
   with an exception */
EXTERNFN int
le_gen_code_compiled(PyCodeObject *co);
/* the function of the generator whose words are 'w', borrowed; NULL where
   a real one doesn't keep it */
EXTERNFN PyFunctionObject *
le_gen_function(le_gen_words_t *w);
/* a new generator of 'func' called with 'args', not started: its block,
   count 0, as compiled code holds a compact instance; NULL with an
   exception. 'iter' is the iterator the call took (le_gen_iter_start),
   else NULL. */
EXTERNFN le_compact_t *
le_gen_create(PyFunctionObject *func, PyObject *const *args, Py_ssize_t nargs,
              PyObject *iter);

/* a new real generator of 'func' called with the 'n' parameters
   'params', and 'iter' the iterator its call took or NULL, as compiled
   code makes one that escapes; NULL with an exception */
EXTERNFN PyObject *
le_gen_new_real(PyObject *func, PyObject **params, long n, PyObject *iter);
/* the same with the parameters in the tuple 'params' */
EXTERNFN PyObject *
le_gen_new_real_tuple(PyObject *func, PyObject *params, PyObject *iter);

/* the running body's stack made as big as its compiles need, after a
   call-out from its code */
EXTERNFN void
le_gen_stack_fit(char **base_word, char **rsp_word, char **body_word);

/* One step from C, as PyIter_Send: LE_SEND_NEXT with the value yielded,
   LE_SEND_RETURN with the value returned, LE_SEND_ERROR with the exception
   set; '*out' a new reference. le_gen_throw_c resumes in the error context
   with the exception already set. */
typedef enum {
    LE_SEND_ERROR = -1,
    LE_SEND_RETURN = 0,
    LE_SEND_NEXT = 1
} le_send_t;
EXTERNFN le_send_t
le_gen_send_c(le_gen_words_t *w, PyObject *sent, PyObject **out);
/* le_gen_send_c of a generator whose state (le_gen_state) the caller
   read: 'state' */
EXTERNFN le_send_t
le_gen_send_c_at(le_gen_words_t *w, PyObject *sent, int state, PyObject **out);
EXTERNFN le_send_t
le_gen_throw_c(le_gen_words_t *w, PyObject **out);
/* The context a resume throws in with GeneratorExit set where the body,
   paused in a yield from or await, throws it into its inner without
   closing it (CPython's _gen_throw with close_on_genexit 0, for aclose()
   and athrow()); anywhere else it is the error context. No callee returns
   it. le_gen_throw_in_c resumes in it. */
#define LE_GEN_THROW_IN (LE_RETURN_ERROR + 1)
/* The context an async generator's body returns in where an await in it
   pauses (GS 39): the value the awaited object yielded, an object, for
   the resumer to pass on up; a yield of the body's own returns in its
   value's context. No callee numbers it, and a return site never merges
   it. */
#define LE_GEN_AWAIT_PAUSE (LE_RETURN_ERROR + 2)
EXTERNFN le_send_t
le_gen_throw_in_c(le_gen_words_t *w, PyObject **out);
/* The exception set thrown into 'inner' by a body resumed in context 'k'
   (LE_RETURN_ERROR or LE_GEN_THROW_IN) while paused in a yield from or
   await of it (GS 24): GeneratorExit in LE_RETURN_ERROR closes the inner,
   anything else is thrown into it. 1 with what it yielded in out[0], the
   body's to yield again; 0 with what it returned, the yield from's value
   (where the body has no handler that takes it from StopIteration); -1
   with the exception the body raises where it resumes. */
EXTERNFN int
le_gen_throw_inner(PyObject *inner, long k, PyObject *out[]);
/* set while a step CPython makes resumes a body in the error context
   after it threw into, or closed, what the body awaits itself
   (Python/genreal.c:le_gen_hook): le_gen_throw_inner then only takes the
   exception set as the inner's outcome */
EXTERNVAR bool le_gen_inner_thrown;

/* The stubs' C halves (generators.c), called on the resumer's stack with
   the words, the value sent (a new reference, none in the error context)
   and the context. le_gen_start_enter: the body's entry, its tiny stack
   allocated, filled and named by the words (its top's 'sp' where the
   entry starts), or NULL with an exception, the call address as it
   should be. le_gen_stub_raise: the error of a running (kind) or finished
   (LE_GEN_KINDS + kind) stub set, the call address put back. */
EXTERNFN code_t *
le_gen_start_enter(le_gen_words_t *w, PyObject *sent, long k);
EXTERNFN void
le_gen_stub_raise(le_gen_words_t *w, PyObject *sent, long k, long which);
/* A body paused inside an exception handler, whose compiled code made the
   exception it handles the resumer's (no resume links the generator's
   exception state): at the pause, le_gen_exc_take makes the generator of
   frame base 'frame_base' real, moves the exception into its
   gi_exc_state and gives the resumer back 'saved', the one the outermost
   handler saved (borrowed), whose stack item then holds None; 0, or -1
   with an exception. At the resume, le_gen_exc_give moves it back,
   making it the context of an exception thrown in, and returns the
   resumer's own, a new reference (None for none), for that stack item. */
EXTERNFN int
le_gen_exc_take(char *frame_base, PyObject *saved);
EXTERNFN PyObject *
le_gen_exc_give(char *frame_base);
/* The step from C (x64/iprocessor.c): the generator of words 'w' resumed
   at its call address, 'running' stored there first, 'sent' (a new
   reference, NULL in the error context) passed in context 'k'; 'chain'
   the CPython frame it is entered from, 'run' the run it is (frames.h:
   FrameRuntime). What it yields or returns comes
   back as from psyco_processor_run's glue: an object, NULL for an error,
   or 1 for a shape (returns.h:le_return_from_c). */
struct frame_runtime_s;
typedef PyObject *(*le_gen_step_fn)(le_gen_words_t *w, PyObject *sent, long k,
                                    le_frame_t *chain, code_t *running,
                                    struct frame_runtime_s *run);
EXTERNVAR le_gen_step_fn le_gen_step_glue;
/* The body's frame base put in R12, from the words in R11, by the start
   stub and the code after each yield (x64/iencoding.c). */
EXTERNFN code_t *
psyco_gen_frame_in(code_t *code);

/* The paused generator of words 'w' handed to ceval as a write to its
   locals hands it (Python/frames.c, COMPILED_FRAMES Locals 9): its next
   resume runs it there. Whether it was; nothing is set where not. */
EXTERNFN bool
le_gen_hand_off(le_gen_words_t *w);

/* The pool: a stack of at least 'size' bytes, its address (its top) with
   its top's size filled in; given back; and each stack handed out, for the
   code manager's mark. */
EXTERNFN char *
le_gen_stack_new(size_t size);
EXTERNFN void
le_gen_stack_free(char *stack);
EXTERNFN void
le_gen_stacks_each(void (*fn)(char *stack, void *arg), void *arg);
/* A stack's memory: this header, the stack, then its top's words
   (le_gen_top_t), whose end is the stack's address. Class k holds stacks
   of LE_GEN_POOL_MIN << k bytes, header included. Stacks handed out are
   on the ring le_gen_handed_out, held by the GIL; stacks given back go
   on their thread's free list of their class, the thread-local array of
   lists le_gen_free_lists_at bytes from the thread pointer. The start
   stub takes one inline (x64/iprocessor.c), and a body's end gives its
   own back inline (x64/iencoding.c:gen_stack_free). */
typedef struct le_gen_pool_head_s {
    struct le_gen_pool_head_s *next, *prev;
    int cls;
} le_gen_pool_head_t;
#define LE_GEN_POOL_HEAD ((sizeof(le_gen_pool_head_t) + 15) & ~(size_t)15)
#define LE_GEN_POOL_MIN 512
#define LE_GEN_POOL_CLASSES 12
EXTERNVAR le_gen_pool_head_t le_gen_handed_out;
EXTERNVAR long le_gen_free_lists_at;
/* Stack the compiled code uses that it doesn't count as it compiles: a
   call's return address into a glue, which then goes to the thread's
   stack, and the few words a glue or a yield pushes and pops at once */
#define LE_GEN_STACK_UNCOUNTED 256

/* A virtual coroutine (GS 15): one made by an await's call and awaited
   at once runs its body as a plain call from the await
   (psyfunc.c:psyco_coro_start). Where it pauses, it becomes compact
   there (GS 16): a block of its code's layout and a tiny stack holding
   what the compiler knew of its frame, each word a real object, NULL, or
   a compact generator's block, its call address a body entry compiled
   for that place and that frame (le_gen_pause_compile). 'kinds' and
   'codes' give each word, the locals' then the stack items' under the
   value yielded. */
enum {
    LE_GEN_PAUSE_NULL,
    LE_GEN_PAUSE_OBJECT,
    LE_GEN_PAUSE_MAYBE_NULL,
    LE_GEN_PAUSE_GEN /* a compact generator of codes[i] */
};
typedef struct {
    /* the body's function, pinned by the code; NULL where it is known
       only at run time, the key's globals and builtins then 0 */
    PyFunctionObject *func;
    PyObject *key; /* the entry's key, bytes, pinned */
    int place;     /* the yield the body pauses at */
    int nstack;    /* the stack items under the value yielded */
    int nblocks;   /* the block stack's, without an exception table */
    int blocks[3 * LE_MAXBLOCKS];
    int nwords;
    signed char *kinds;
    PyCodeObject **codes;
    int handled; /* the word an exception handler saved the resumer's
                    handled exception in (le_gen_exc_take), or -1 */
    /* the entry once compiled, while its code's entries of pauses are the
       ones of 'epoch' (le_code_extra_t.body_pauses_epoch); its layout */
    code_t *entry;
    uint64_t epoch;
    le_layout_t *layout;
    /* where 'func' is NULL, the entry last found and the globals and
       builtins it was found for */
    PyObject *last_globals, *last_builtins;
    code_t *last_at;
} le_gen_pause_t;
/* the address of the lowest of the paused coroutine's words, as
   le_gen_pause_t lists them highest first: its block made and kept for
   le_gen_pause_end, its tiny stack allocated, its call address the
   entry, and the frame object made for the body run as a call at frame
   base 'call_base', if any, its body's; NULL with an exception */
EXTERNFN PyObject **
le_gen_pause_new(le_gen_pause_t *p, char *call_base);
/* the words written, each given a reference of its own; the block and
   'value' (a new reference) kept for the await (frames.h:
   psyco_coro_taken): the marker the body returns (psyco_coro_suspended) */
EXTERNFN PyObject *
le_gen_pause_end(le_gen_pause_t *p, PyObject *value);
/* A generator compiled into its consumer's loop (psyfunc.c:
   psyco_gen_inline_next), escaping paused as 'p' says, of the function
   'func': compact there, as le_gen_pause_new and le_gen_pause_end make a
   coroutine, with no await to take it. 'words' are its words, listed as
   'p' lists them, borrowed. The block, a reference of its own, or NULL
   with an exception. */
EXTERNFN le_compact_t *
le_gen_pause_inlined(le_gen_pause_t *p, PyFunctionObject *func,
                     PyObject **words);
/* the body entry of a body paused as 'p' says, compiled: its codebuf,
   with its call address in '*at'; Py_None where it can't be; NULL with an
   exception (eval_hook.c) */
EXTERNFN PyObject *
le_gen_pause_compile(PyCodeObject *co, le_code_extra_t *x, PyObject *globals,
                     PyObject *builtins, le_gen_pause_t *p, code_t **at);
/* the description of a generator of code 'co' compiled into its
   consumer's loop, paused at the yield 'place' with 'nstack' stack items
   under the value yielded, of the function 'func', or NULL where that is
   known only at run time: 'words' its locals then those items, each
   computed but those a compact generator stands for; NULL with an error
   (pycompiler.c) */
EXTERNFN le_gen_pause_t *
psyco_gen_pause_inlined(PsycoObject *po, PyCodeObject *co,
                        PyFunctionObject *func, int place, int nstack,
                        vinfo_t **words);
/* the frame such an entry is compiled from (vcompiler.c) */
EXTERNFN PsycoObject *
PsycoObject_FromBodyPause(PyCodeObject *co, PyObject *globals,
                          PyObject *builtins, co_report_t *merge_points,
                          int recursion, long *need, le_gen_pause_t *p);
/* the word holding the resume point of the yield compiled with
   pr.resume_only, set as it is compiled (x64/iencoding.c:psyco_gen_yield) */
EXTERNVAR code_t **psyco_gen_resume_only_at;
/* the compact generator of code 'co' whose block is the run-time 'vblock'
   (taken, owned) */
EXTERNFN vinfo_t *
psyco_gen_compact_of_block(PsycoObject *po, vinfo_t *vblock, PyCodeObject *co);
/* the code of the compact generator 'v' where the code that made it knew
   it, else NULL */
EXTERNFN PyCodeObject *
psyco_gen_compact_code(vinfo_t *v);

/* The pending generator 'vgen' made compact (GS 5, 11): a block of its
   code's generator layout made inline, holding its function and its
   call's parameters, its call address the start stub, no stack. 1; 0
   where it can't be (left pending); -1 with an exception. */
EXTERNFN int
psyco_gen_make_compact(PsycoObject *po, vinfo_t *vgen);
/* Compiled code's resume of 'vgen', a LeJIT generator or a real one of
   ours, sending 'vsent' (NULL for none) as 'how' says: the value it
   yields or returns, '*context' the context it came back in (psyfunc.c). */
enum { LE_GEN_SEND, LE_GEN_THROW, LE_GEN_CLOSE };
EXTERNFN vinfo_t *
psyco_gen_resume(PsycoObject *po, vinfo_t *vgen, vinfo_t *vsent, int how,
                 int *context);

/*** real form (area b) ***/

/* block 'c' made real: its words moved into a new real object, which the
   block forwards to; a new reference, or NULL with an exception (also the
   layout's 'real' op) */
EXTERNFN PyObject *
le_gen_make_real(le_compact_t *c);
/* the same for a block le_gen_create has just made, which nothing else
   has seen: no compiled frame can hold it, so none is looked for */
EXTERNFN PyObject *
le_gen_new_made_real(le_compact_t *c);
/* le_compact_real for compiled code making real a block it holds (every
   borrowed block it holds owned first), which checks the generators'
   blocks it holds after the call: where its reference is the block's
   only one, no other frame is looked for as a holder; else others are */
EXTERNFN PyObject *
le_compact_real_held(le_compact_t *c);
/* the real object of a coroutine's body running as a plain call from its
   await, made when something asks for it (Python/frames.c:coro_realise):
   running, with no stack until the body pauses (le_gen_pause_new); a new
   reference, or NULL with an exception */
EXTERNFN PyObject *
le_gen_new_running(PyFunctionObject *func);
/* that object's body has ended (returned, raised, or couldn't pause):
   finished, as its own end finishes one */
EXTERNFN void
le_gen_real_finished(PyObject *g);
/* a real generator of 'func' that has finished, standing for one compiled
   into its loop that ended there (pfuncobject.c:compute_inline_gen); a new
   reference, or NULL with an exception */
EXTERNFN PyObject *
le_gen_new_finished(PyObject *func);
/* real generator 'g' given to the caller that shares it through its
   identity word 'word' (psyfunc.c:share_gen): a block made real as 'g',
   counted for the word, which the caller reads as the generator made
   compact (take_gen_word); -1 with MemoryError */
EXTERNFN int
le_gen_word_give(uintptr_t *word, PyObject *g);
/* a real generator of 'func' paused at the yield whose resumption is
   'place' (bytes; a YIELD_FROM itself, before 3.11), its frame's
   locals then 'depth' stack items 'values' (references it takes), in
   ceval's hands from now on (Python/frames.c), standing for one compiled
   into its loop that paused there (pfuncobject.c); a new reference, or
   NULL with an exception */
EXTERNFN PyObject *
le_gen_paused_new(PyFunctionObject *func, int place, PyObject **values,
                  int depth);
/* whether 'g' is a real generator of ours (the marker) */
EXTERNFN bool
le_gen_is_ours(PyObject *g);
/* the words of a real one of ours */
EXTERNFN le_gen_words_t *
le_gen_real_words(PyObject *g);
/* whether the real one 'g' of ours was CPython's, adopted unstarted
   (le_gen_adopt): its frame holds the cells CPython's call made */
EXTERNFN bool
le_gen_real_adopted(PyObject *g);
/* CPython's view of 'g' written after a step, and "executing" before one */
EXTERNFN void
le_gen_publish(PyObject *g);
EXTERNFN void
le_gen_publish_running(PyObject *g);
/* le_gen_publish_running of one whose state (le_gen_state) is 'state' */
EXTERNFN void
le_gen_publish_running_at(PyObject *g, int state);
/* the eval hook's step of a frame of ours that gen_send_ex2 resumed */
EXTERNFN PyObject *
le_gen_hook(PyThreadState *ts, le_frame_t *f, int throwflag);
/* gi_frame, cr_frame, ag_frame: a new reference, None once finished */
EXTERNFN PyObject *
le_gen_frame_object(PyObject *g);
/* the slots and methods replaced, at start; -1 with an exception */
EXTERNFN int
le_gen_types_init(void);
/* Compiled code's: the words of the real 'vg' of code 'co', one LeJIT
   made (not adopted), in '*pwords': 1; 0 on the path where it isn't one;
   -1 with an exception. Its "executing" written before a step, inline
   (le_gen_publish_running); false on an error. */
EXTERNFN int
psyco_gen_real_words(PsycoObject *po, vinfo_t *vg, PyCodeObject *co,
                     vinfo_t **pwords);
EXTERNFN bool
psyco_gen_publish_running(PsycoObject *po, vinfo_t *vg);
/* compiled code's publish of the real 'vreal' after a step, inline */
EXTERNFN void
psyco_gen_publish(PsycoObject *po, vinfo_t *vreal, int at_await);

/*** walks, records, frames (area c) ***/

/* the record of the yield a paused generator is at */
EXTERNFN le_call_record_t *
le_gen_record(le_gen_words_t *w);
/* each owned reference the paused generator's record says its frame
   holds given to 'give': traverse, the layout's 'refs' op, dealloc; a
   running one's, the call its body is in, for traverse */
EXTERNFN void
le_gen_refs(le_gen_words_t *w, void (*give)(PyObject *));
/* what a generator paused in a yield from or await awaits, borrowed, or
   NULL; a compact one made real where 'make_real', else NULL */
EXTERNFN PyObject *
le_gen_awaited(le_gen_words_t *w, bool make_real);
/* where a paused yield from's or await's inner is, counted down from the
   top of the stack kept at its yield: CPython's _PyGen_yf peeks there,
   with the NULL or index GET_ITER leaves above it where it leaves one */
#define LE_GEN_AWAITED_DEPTH (1 + LE_HAS_GET_ITER_INDEX)
/* the offset of the yield a paused generator is paused at, compiled or
   in ceval's hands, its code in *co; -1 if none */
EXTERNFN int
le_gen_paused_lasti(le_gen_words_t *w, PyCodeObject **co);
/* whether a paused generator is paused in a yield from or await */
EXTERNFN bool
le_gen_awaits(le_gen_words_t *w);
/* whether the suspended generator of words 'w' is paused at a yield
   from's or an await's yield, by its yield's record */
EXTERNFN bool
le_gen_yield_from(le_gen_words_t *w);
/* local 'i' of a paused generator written: handed to ceval at its next
   resume (COMPILED_FRAMES Locals 9); -1 with an exception */
EXTERNFN int
le_gen_locals_write(PyObject *g, int i, PyObject *v);
/* 'mark' called with each paused generator's call address */
EXTERNFN void
le_gen_paused_each(void (*mark)(code_t *at, void *arg), void *arg);
/* a paused generator freed or closed without running: its frame object,
   if one was made, given the final locals (new references), or none
   where 'cleared', as CPython's close of one paused at a plain yield
   clears them; its hand-off state gone; the references its record holds
   are left to the caller */
EXTERNFN void
le_gen_frames_end(le_gen_words_t *w, bool cleared);

/*** close, throw, drop, async (area d) ***/

/* The paused or unstarted generator of words 'w', of the real 'g' (NULL
   for a block's), ended without running, as ceval's frame clear ends one
   whose resume it refused; the real one's view is left for the step's
   caller to publish */
EXTERNFN void
le_gen_end_unrun(PyObject *g, le_gen_words_t *w);

/* The real one 'g' (NULL for a block's words) of words 'w' closed, as
   CPython's close(): a new reference, None or, where close() returns it
   (LE_HAS_GEN_CLOSE_RETURNS_VALUE), the value the body returned; NULL
   with the exception */
EXTERNFN PyObject *
le_gen_close(PyObject *g, le_gen_words_t *w);
/* throw(typ, val, tb) as CPython's _gen_throw takes them, GeneratorExit
   closing an inner the body awaits unless 'close_on_genexit' is 0; and
   the throw() method's own arguments as its gen_throw takes them */
EXTERNFN le_send_t
le_gen_throw(PyObject *g, le_gen_words_t *w, int close_on_genexit,
             PyObject *typ, PyObject *val, PyObject *tb, PyObject **out);
EXTERNFN le_send_t
le_gen_throw_args(PyObject *g, le_gen_words_t *w, PyObject *const *args,
                  Py_ssize_t nargs, PyObject **out);
/* a real one's tp_finalize: CPython's, with our close() */
EXTERNFN void
le_gen_finalize(PyObject *g);
/* _PyErr_WarnFormat, which CPython doesn't export: a RuntimeWarning 'msg'
   (taken; NULL for an error already set) from the running frame, with
   'source'; -1 with an error */
EXTERNFN int
le_warn_with_source(PyObject *source, PyObject *msg);
/* a block's count has reached zero: closed now (the layout's 'close' op) */
EXTERNFN void
le_gen_drop(le_compact_t *c);
/* "asynchronous generator is already running" */
EXTERNFN bool
le_agen_running(le_gen_words_t *w);
/* the async generator hooks at a first step; -1 with an exception */
EXTERNFN int
le_agen_first_step(PyObject *agen);
/* The async generator's methods for a real one of ours: what they give
   are LeJIT's own asend and athrow objects. */
EXTERNFN PyObject *
le_agen_anext(PyObject *agen);
EXTERNFN PyObject *
le_agen_asend(PyObject *agen, PyObject *v);
EXTERNFN PyObject *
le_agen_athrow(PyObject *agen, PyObject *args);
EXTERNFN PyObject *
le_agen_aclose(PyObject *agen);
EXTERNVAR PyTypeObject le_asend_type, le_athrow_type;
/* the awaitable __anext__() of 'agen' gives, 'iter' where it has been sent
   into already: as compiled code's own, kept virtual until now
   (psyfunc.c:psyco_get_anext), had it been made */
EXTERNFN PyObject *
le_agen_anext_made(PyObject *agen, long iter);
/* the two types readied; -1 with an exception */
EXTERNFN int
le_agen_types_init(void);

#endif /* LE_GENERATORS_H */
