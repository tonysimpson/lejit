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

   A resume stores the kind's running stub as the call address, its own
   frame base in the stack's top (caller_base), switches the stack pointer
   to it and calls the call address: the return address lands in the
   top's 'ret', which is the body's frame base. The sent value travels as a
   return passes it, the context in R10 (a value's, or the error context
   with the exception set for throw() and close()), the words' address in
   R11. A yield stores where it goes on and its stack pointer, moves the
   stack pointer back to the body's frame base and returns; the return
   site's first instructions put the resumer's stack pointer back from
   [rsp]. The interfaces below are each area's of the rebuild; one not
   built yet aborts (generators_unbuilt.c). */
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
   frame base is &ret, its frame_obj word just below that. */
typedef struct le_gen_top_s {
    code_t *ret;           /* the resume's return address */
    char *caller_base;     /* the resumer's frame base */
    size_t size;           /* the stack's size, its pool class */
    le_gen_words_t *owner; /* the words naming it (moved when made real) */
    char *sp;              /* the body's stack pointer, paused */
} le_gen_top_t;
#define LE_GEN_TOP(stack) ((le_gen_top_t *)(stack) - 1)
#define LE_GEN_FRAME_BASE(stack) ((char *)&LE_GEN_TOP(stack)->ret)

/*** compact form, stubs, the switch, the stack pool (generators.c) ***/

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

/* The stubs (x64/iprocessor.c). Each kind's running and finished stubs
   sit side by side, LE_GEN_STUB_SIZE apart, so that "running" and
   "finished" are each one range test. */
#define LE_GEN_STUB_SIZE 32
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
/* a new generator of 'func' called with 'args', not started: its block,
   count 0, as compiled code holds a compact instance; NULL with an
   exception */
EXTERNFN le_compact_t *
le_gen_create(PyFunctionObject *func, PyObject *const *args, Py_ssize_t nargs);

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
EXTERNFN le_send_t
le_gen_throw_c(le_gen_words_t *w, PyObject **out);
/* The context a resume throws in with GeneratorExit set where the body,
   paused in a yield from or await, throws it into its inner without
   closing it (CPython's _gen_throw with close_on_genexit 0, for aclose()
   and athrow()); anywhere else it is the error context. No callee returns
   it. le_gen_throw_in_c resumes in it. */
#define LE_GEN_THROW_IN (LE_RETURN_ERROR + 1)
EXTERNFN le_send_t
le_gen_throw_in_c(le_gen_words_t *w, PyObject **out);

/* The pool: a stack of at least 'size' bytes, its address (its top) with
   its top's size filled in; given back; and each stack handed out, for the
   code manager's mark. */
EXTERNFN char *
le_gen_stack_new(size_t size);
EXTERNFN void
le_gen_stack_free(char *stack);
EXTERNFN void
le_gen_stacks_each(void (*fn)(char *stack, void *arg), void *arg);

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
/* whether 'g' is a real generator of ours (the marker) */
EXTERNFN bool
le_gen_is_ours(PyObject *g);
/* the words of a real one of ours */
EXTERNFN le_gen_words_t *
le_gen_real_words(PyObject *g);
/* CPython's view of 'g' written after a step, and "executing" before one */
EXTERNFN void
le_gen_publish(PyObject *g);
EXTERNFN void
le_gen_publish_running(PyObject *g);
/* the eval hook's step of a frame of ours that gen_send_ex2 resumed */
EXTERNFN PyObject *
le_gen_hook(PyThreadState *ts, le_frame_t *f, int throwflag);
/* gi_frame, cr_frame, ag_frame: a new reference, None once finished */
EXTERNFN PyObject *
le_gen_frame_object(PyObject *g);
/* the slots and methods replaced, at start; -1 with an exception */
EXTERNFN int
le_gen_types_init(void);
/* compiled code's publish of the real 'vreal' after a step, inline */
EXTERNFN void
psyco_gen_publish(PsycoObject *po, vinfo_t *vreal, int at_await);

/*** walks, records, frames (area c) ***/

/* the record of the yield a paused generator is at */
EXTERNFN le_call_record_t *
le_gen_record(le_gen_words_t *w);
/* each owned reference the paused generator's record says its frame
   holds given to 'give': traverse, the layout's 'refs' op, dealloc */
EXTERNFN void
le_gen_refs(le_gen_words_t *w, void (*give)(PyObject *));
/* what a generator paused in an await awaits, borrowed, or NULL */
EXTERNFN PyObject *
le_gen_awaited(le_gen_words_t *w);
/* local 'i' of a paused generator written: handed to ceval at its next
   resume (COMPILED_FRAMES Locals 9); -1 with an exception */
EXTERNFN int
le_gen_locals_write(PyObject *g, int i, PyObject *v);
/* 'mark' called with each paused generator's call address */
EXTERNFN void
le_gen_paused_each(void (*mark)(code_t *at, void *arg), void *arg);
/* a paused generator freed or closed without running: its frame object,
   if one was made, given the final locals (new references), its hand-off
   state gone; the references its record holds are left to the caller */
EXTERNFN void
le_gen_frames_end(le_gen_words_t *w);

/*** close, throw, drop, async (area d) ***/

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
/* the two types readied; -1 with an exception */
EXTERNFN int
le_agen_types_init(void);

#endif /* LE_GENERATORS_H */
