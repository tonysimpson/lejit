/* Real generators (generators.h, "real form"): CPython's own generator,
   coroutine and async generator objects that LeJIT made, whose body is
   compiled code on a tiny stack.

   A real one of ours is laid out as CPython's, with three words more just
   after the end of its frame, where CPython never reads: the generator's
   two words (le_gen_words_t), then the object itself. Its frame is
   CPython's shell of it: the code, the function where the frame has one,
   globals and builtins, no locals but an unstarted one's arguments, and a
   marker that says it is ours. CPython's view of its state is written
   after each step (publish), and "executing" before one, so that what
   CPython reads of it is right: gi_running, gi_suspended, gi_yieldfrom,
   cr_await, inspect, and CPython's own shortcuts that step it through
   gen_send_ex2 (gen_send_ex before 3.10), which reach the eval hook
   (le_gen_hook). Every slot and method of the three types, and of the
   coroutine wrapper, that would run its body is replaced: each tests
   "ours" first and otherwise is CPython's.

   The marker. Where frames are interpreter frames, the frame's place
   points into 'marker', LeJIT's own bytecode of two positions: paused
   plainly (what follows is no RESUME), and paused in an await or yield
   from (what follows is a RESUME after one, without the "one try block"
   bit), so that the CPythons that read the instruction there to tell
   (_PyGen_yf, gen_close) see the truth. Before that, a frame object is
   the generator's frame: all three ints of the last entry of its block
   stack hold LeJIT's values, past f_iblock, which every reader stops at.

   An unstarted one's frame holds its call's parameters, as the call bound
   them, and, where the frame has no function, its function's free
   variables; no cells, which CPython reads only through the frame object
   (gi_frame, which is LeJIT's).

   A generator CPython made itself (by a call ceval or C made without the
   hook, or that the hook left to ceval) is made ours at its first step,
   when the hook meets it unstarted (le_gen_adopt): its frame can't grow,
   so its words are allocated apart, found by the object (adopted_of), and
   its marker is a second one, which says so. */
#include "genreal.h"
#include "frames.h"
#include "pycinternal.h"
#include "pyruntime.h"
#include "../compact.h"
#include "../processor.h"
#include "../codegen.h"
#include "../bytecode.h"
#include "../codemanager.h"
#include "../dispatcher.h"
#include "../x64/ipyencoding.h"
#include "../mechanisms/frames.h"
#include "../eval_hook.h"
#include "../Objects/pfuncobject.h"
#include "../mechanisms/recursion.h"
#include "../mechanisms/tracing.h"

PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyObject *);

/*** The words after the frame ***/

/* the words, then the object itself, tagged: where a block's words are
   followed by its function (generators.c), never tagged */
typedef struct {
    le_gen_words_t w;
    uintptr_t real;
} real_tail_t;
#define TAIL_WORDS ((Py_ssize_t)(sizeof(real_tail_t) / sizeof(PyObject *)))
_Static_assert(offsetof(real_tail_t, real) == LE_GEN_REAL_WORD_AT,
               "LeJIT: the word after a generator's words is its own");

/* the kind of a generator type: its index in le_gen_kind_t, else -1 */
static inline int
kind_of_type(PyTypeObject *tp)
{
    return tp == &PyGen_Type        ? LE_GEN_GENERATOR
           : tp == &PyCoro_Type     ? LE_GEN_COROUTINE
           : tp == &PyAsyncGen_Type ? LE_GEN_ASYNC
                                    : -1;
}

/* the number of words a call of 'co' binds: its parameters */
static inline int
params_of(PyCodeObject *co)
{
    return co->co_argcount + co->co_kwonlyargcount +
           ((co->co_flags & CO_VARARGS) != 0) +
           ((co->co_flags & CO_VARKEYWORDS) != 0);
}

#if LE_HAS_INTERPRETER_FRAME
static inline le_frame_t *
gen_frame(PyObject *g)
{
    return (le_frame_t *)((char *)g + offsetof(PyGenObject, gi_iframe));
}

/* the code, which a finished generator's frame no longer holds where the
   generator has a field of its own */
static inline PyCodeObject *
code_of(PyObject *g)
{
#if LE_HAS_GEN_CODE_FIELD
    return (PyCodeObject *)((PyGenObject *)g)->gi_code;
#else
    return LE_FRAME_CODE(gen_frame(g));
#endif
}

/* [0] a made one's, [1] an adopted one's */
/* aligned so that a place's bit 2 is what tells "paused in an await" from
   "paused plainly" (psyco_gen_publish_running) */
static _Py_CODEUNIT markers[2][4] __attribute__((aligned(16)));
#define MARKER_PLAIN(m) (&(m)[LE_HAS_FRAME_INSTR_PTR])
#define MARKER_AWAIT(m) (&(m)[2 + LE_HAS_FRAME_INSTR_PTR])

/* the marker of the real 'g' of ours */
static inline _Py_CODEUNIT *
marker_of(PyObject *g)
{
    return (_Py_CODEUNIT *)LE_FRAME_PLACE(gen_frame(g)) >= markers[1]
               ? markers[1]
               : markers[0];
}

static real_tail_t *
adopted_of(PyObject *g);

static inline real_tail_t *
tail_of(PyObject *g)
{
    PyCodeObject *co = code_of(g);
    if (marker_of(g) == markers[1])
        return adopted_of(g);
    return (real_tail_t *)&gen_frame(g)
        ->localsplus[co->co_nlocalsplus + co->co_stacksize];
}
#ifdef RESUME_AFTER_AWAIT
#define MARKER_RESUME_ARG RESUME_AFTER_AWAIT
#else
#define MARKER_RESUME_ARG 3 /* after an await */
#endif

static void
marker_init(void)
{
    int m;
    for (m = 0; m < 2; m++) {
        uint16_t *u = (uint16_t *)markers[m];
        u[0] = u[1] = u[2] = NOP;
        u[3] = (uint16_t)(RESUME | (MARKER_RESUME_ARG << 8));
    }
}

DEFINEFN bool
le_gen_is_ours(PyObject *g)
{
    _Py_CODEUNIT *at = (_Py_CODEUNIT *)LE_FRAME_PLACE(gen_frame(g));
    return (uintptr_t)(at - markers[0]) < 8;
}
#else
static inline PyCodeObject *
code_of(PyObject *g)
{
    return (PyCodeObject *)((PyGenObject *)g)->gi_code;
}

/* the marker's values, one per int of the block; the type says a made
   one's or an adopted one's */
#define MARK_MADE 0x4c654a49
#define MARK_ADOPTED 0x4c654a41
#define MARK_HANDLER 0x54474e45
#define MARK_LEVEL 0x6c616552

static real_tail_t *
adopted_of(PyObject *g);

static inline real_tail_t *
tail_of(PyObject *g)
{
    PyFrameObject *f = ((PyGenObject *)g)->gi_frame;
    if (f->f_blockstack[CO_MAXBLOCKS - 1].b_type == MARK_ADOPTED)
        return adopted_of(g);
    return (real_tail_t *)(f->f_valuestack + f->f_code->co_stacksize);
}

/* 'type' MARK_MADE or MARK_ADOPTED, or 0 for none */
static inline void
marker_set(PyFrameObject *f, int type)
{
    PyTryBlock *b = &f->f_blockstack[CO_MAXBLOCKS - 1];
    b->b_type = type;
    b->b_handler = type != 0 ? MARK_HANDLER : 0;
    b->b_level = type != 0 ? MARK_LEVEL : 0;
}

DEFINEFN bool
le_gen_is_ours(PyObject *g)
{
    PyFrameObject *f = ((PyGenObject *)g)->gi_frame;
    PyTryBlock *b;
    if (f == NULL)
        return false;
    b = &f->f_blockstack[CO_MAXBLOCKS - 1];
    return (b->b_type == MARK_MADE || b->b_type == MARK_ADOPTED) &&
           b->b_handler == MARK_HANDLER && b->b_level == MARK_LEVEL;
}
#endif

DEFINEFN bool
le_gen_real_adopted(PyObject *g)
{
#if LE_HAS_INTERPRETER_FRAME
    return marker_of(g) == markers[1];
#else
    return ((PyGenObject *)g)
               ->gi_frame->f_blockstack[CO_MAXBLOCKS - 1]
               .b_type == MARK_ADOPTED;
#endif
}

DEFINEFN le_gen_words_t *
le_gen_real_words(PyObject *g)
{
    return &tail_of(g)->w;
}

DEFINEFN PyObject *
le_gen_real_of_words(le_gen_words_t *w)
{
    uintptr_t after = ((real_tail_t *)w)->real;
    PyObject *r;
    if (after & LE_COMPACT_TAG)
        return (PyObject *)(after - LE_COMPACT_TAG);
    r = le_compact_real(
        (le_compact_t *)((char *)w - offsetof(le_compact_t, slots)));
    Py_XDECREF(r); /* the block holds it */
    return r;
}

DEFINEFN bool
le_gen_words_real(le_gen_words_t *w)
{
    return (((real_tail_t *)w)->real & LE_COMPACT_TAG) != 0;
}

DEFINEFN le_gen_words_t *
le_gen_stepped_real_words(PyObject *g)
{
    /* an ended one's words can go with its frame as it is published:
       its end is read from a copy of its call address */
    static _Thread_local le_gen_words_t ended;
    le_gen_words_t *w = le_gen_real_words(g);
    if (le_gen_state(w->call) != LE_GEN_FINISHED) {
        le_gen_publish(g);
        return w;
    }
    ended.call = w->call;
    le_gen_publish(g);
    return &ended;
}

/*** Adopted ones' words ***/

/* the object of each adopted one to its words: open addressing, linear
   probes, keys never NULL while in it */
static struct {
    PyObject **keys;
    real_tail_t **tails;
    size_t mask, n;
} adopted;

static inline size_t
adopted_hash(PyObject *g)
{
    return (size_t)(((uintptr_t)g >> 4) * 0x9e3779b97f4a7c15ULL >> 20);
}

static real_tail_t *
adopted_of(PyObject *g)
{
    size_t i = adopted_hash(g) & adopted.mask;
    while (adopted.keys[i] != g) i = (i + 1) & adopted.mask;
    return adopted.tails[i];
}

static void
adopted_put(PyObject *g, real_tail_t *t)
{
    size_t i;
    if (2 * (adopted.n + 1) > adopted.mask + 1 || adopted.keys == NULL) {
        size_t old = adopted.keys == NULL ? 0 : adopted.mask + 1, k;
        PyObject **keys = adopted.keys;
        real_tail_t **tails = adopted.tails;
        size_t room = old == 0 ? 64 : 2 * old;
        adopted.keys = calloc(room, sizeof(PyObject *));
        adopted.tails = calloc(room, sizeof(real_tail_t *));
        if (adopted.keys == NULL || adopted.tails == NULL)
            OUT_OF_MEMORY();
        adopted.mask = room - 1;
        adopted.n = 0;
        for (k = 0; k < old; k++)
            if (keys[k] != NULL)
                adopted_put(keys[k], tails[k]);
        free(keys);
        free(tails);
    }
    i = adopted_hash(g) & adopted.mask;
    while (adopted.keys[i] != NULL) i = (i + 1) & adopted.mask;
    adopted.keys[i] = g;
    adopted.tails[i] = t;
    adopted.n++;
}

/* the adopted 'g''s words freed, and it taken out */
static void
adopted_forget(PyObject *g)
{
    size_t i = adopted_hash(g) & adopted.mask, j, home;
    while (adopted.keys[i] != g) i = (i + 1) & adopted.mask;
    PyMem_Free(adopted.tails[i]);
    adopted.n--;
    /* the probes after it closed up */
    for (j = (i + 1) & adopted.mask; adopted.keys[j] != NULL;
         j = (j + 1) & adopted.mask) {
        home = adopted_hash(adopted.keys[j]) & adopted.mask;
        if (((j - home) & adopted.mask) >= ((j - i) & adopted.mask)) {
            adopted.keys[i] = adopted.keys[j];
            adopted.tails[i] = adopted.tails[j];
            i = j;
        }
    }
    adopted.keys[i] = NULL;
}

/*** CPython's view ***/

enum { VIA_SLOT, VIA_HOOK };
#if LE_HAS_INTERPRETER_FRAME && !LE_HAS_EVAL_FRAME_POPS
/* the generator the eval hook is stepping, innermost */
static PyObject *hook_gen;
#endif

#if LE_HAS_ASYNC_GEN_RUNNING_ASYNC
#define ASYNC_RUNNING(g, on)                                    \
    do {                                                        \
        if (Py_TYPE(g) == &PyAsyncGen_Type)                     \
            ((PyAsyncGenObject *)(g))->ag_running_async = (on); \
    } while (0)
#else
#define ASYNC_RUNNING(g, on) ((void)0)
#endif

#if LE_HAS_INTERPRETER_FRAME
/* the frame cleared as ceval clears a generator's that has ended (all but
   its code where the generator keeps that) */
static void
frame_clear(PyGenObject *gen, le_frame_t *f)
{
    PyCodeObject *co = LE_FRAME_CODE(f);
    int k, n = co->co_nlocalsplus + le_frame_stack_depth(f);
    gen->gi_frame_state = FRAME_CLEARED;
    /* cleared already: a compiled step of a finished one stores
       "executing" before its finished stub answers (psyco_gen_publish_
       running), so the state alone can't say */
    if (le_frame_function(f) == NULL)
        return;
    le_gen_frame_obj_own(f);
    le_gen_frame_set_depth(f, 0);
    for (k = 0; k < n; k++) Py_XDECREF(le_frame_word_take(f, k));
    Py_CLEAR(f->f_locals);
#if LE_HAS_FRAME_STACKREFS
    PyStackRef_CLEAR(f->f_funcobj);
#elif LE_HAS_FRAME_FUNCOBJ
    Py_CLEAR(f->f_funcobj);
#else
    Py_CLEAR(f->f_func);
#endif
#if !LE_HAS_GEN_KEEPS_CODE
    Py_DECREF(co); /* the generator's gi_code keeps it */
#endif
    Py_CLEAR(gen->gi_exc_state.exc_value);
}

DEFINEFN void
le_gen_frame_clear(PyObject *g)
{
    frame_clear((PyGenObject *)g, gen_frame(g));
}

/* The view of the real 'g' written from its words 'w', after a step from
   C ('via' VIA_SLOT) or the eval hook's (VIA_HOOK, where gen_send_ex2
   finishes some of it), or after its call address was set without one. */
static void
publish(PyObject *g, le_gen_words_t *w, int via)
{
    PyGenObject *gen = (PyGenObject *)g;
    le_frame_t *f = gen_frame(g);
    int state = le_gen_state(w->call);
    PyObject *inner;
    switch (state) {
        case LE_GEN_CREATED:
            gen->gi_frame_state = FRAME_CREATED;
            ASYNC_RUNNING(g, 0);
            return;
        case LE_GEN_RUNNING:
            gen->gi_frame_state = FRAME_EXECUTING;
            ASYNC_RUNNING(g, 1);
            return;
        case LE_GEN_SUSPENDED:
        case LE_GEN_HANDED_OFF:
            inner = state == LE_GEN_SUSPENDED && !le_gen_yield_from(w)
                        ? NULL
                        : le_gen_awaited(w, false);
            LE_FRAME_PLACE(f) = inner != NULL ? MARKER_AWAIT(marker_of(g))
                                              : MARKER_PLAIN(marker_of(g));
            /* a handed-off one's stack and state are ceval's own */
            if (state == LE_GEN_SUSPENDED) {
                /* borrowed: CPython clears no stack of ours, and the
                   traverse is ours */
                le_gen_frame_set_depth(f, 0);
                if (inner != NULL) {
                    le_frame_word_put(f, LE_FRAME_CODE(f)->co_nlocalsplus,
                                      inner);
#if LE_HAS_GET_ITER_INDEX
                    le_frame_word_put(f, LE_FRAME_CODE(f)->co_nlocalsplus + 1,
                                      NULL);
#endif
                    le_gen_frame_set_depth(f, LE_GEN_AWAITED_DEPTH);
                }
#ifdef FRAME_STATE_SUSPENDED
                gen->gi_frame_state = inner != NULL
                                          ? FRAME_SUSPENDED_YIELD_FROM
                                          : FRAME_SUSPENDED;
#else
                gen->gi_frame_state = FRAME_SUSPENDED;
#endif
            }
            ASYNC_RUNNING(g, le_agen_running(w));
            return;
    }
    /* finished */
    ASYNC_RUNNING(g, 0);
    if (gen->gi_frame_state > FRAME_EXECUTING)
        return; /* published already */
    if (gen->gi_frame_state == FRAME_CREATED) {
        /* closed without running, as CPython's close() leaves it: the
           frame cleared now, or kept whole until the generator goes */
        if (LE_HAS_GEN_CLOSE_UNSTARTED_CLEARS)
            frame_clear(gen, f);
        else
            gen->gi_frame_state = LE_GEN_ENDED_STATE;
        return;
    }
    le_gen_frame_set_depth(f, 0);
#if !LE_HAS_EVAL_FRAME_POPS
    if (via == VIA_HOOK) {
        /* gen_send_ex2 clears the frame of a run that didn't pause */
        gen->gi_frame_state = FRAME_EXECUTING;
        return;
    }
#endif
    frame_clear(gen, f);
}

DEFINEFN void
le_gen_publish_running_at(PyObject *g, int state)
{
    /* off its pause, as ceval's frame is once it runs; a handed-off one's
       frame is ceval's */
    if (state == LE_GEN_SUSPENDED) {
        le_gen_frame_set_depth(gen_frame(g), 0);
        LE_FRAME_PLACE(gen_frame(g)) = MARKER_PLAIN(marker_of(g));
    }
    ((PyGenObject *)g)->gi_frame_state = FRAME_EXECUTING;
    ASYNC_RUNNING(g, 1);
}
#else
/* the frame dropped, as gen_send_ex drops a finished generator's: the
   generator is CPython's own finished one from now on */
/* the marker taken off: CPython's from now on */
static void
marker_clear(PyObject *g)
{
    PyFrameObject *f = ((PyGenObject *)g)->gi_frame;
    if (f->f_blockstack[CO_MAXBLOCKS - 1].b_type == MARK_ADOPTED)
        adopted_forget(g);
    marker_set(f, 0);
}

static void
frame_drop(PyGenObject *gen)
{
    PyFrameObject *f = gen->gi_frame;
    marker_clear((PyObject *)gen);
    le_frame_set_stack_depth(f, 0);
    Py_CLEAR(gen->gi_exc_state.exc_type);
    Py_CLEAR(gen->gi_exc_state.exc_value);
    Py_CLEAR(gen->gi_exc_state.exc_traceback);
    f->f_gen = NULL;
    gen->gi_frame = NULL;
    Py_DECREF(f);
}

static void
publish(PyObject *g, le_gen_words_t *w, int via)
{
    PyGenObject *gen = (PyGenObject *)g;
    PyFrameObject *f = gen->gi_frame;
    int state = le_gen_state(w->call);
    PyObject *inner;
#if !LE_HAS_FRAME_STATE
    gen->gi_running = state == LE_GEN_RUNNING;
#endif
    switch (state) {
        case LE_GEN_CREATED:
#if LE_HAS_FRAME_STATE
            f->f_state = FRAME_CREATED;
#endif
            ASYNC_RUNNING(g, 0);
            return;
        case LE_GEN_RUNNING:
#if LE_HAS_FRAME_STATE
            f->f_state = FRAME_EXECUTING;
#endif
            ASYNC_RUNNING(g, 1);
            return;
        case LE_GEN_SUSPENDED:
            inner = le_gen_yield_from(w) ? le_gen_awaited(w, false) : NULL;
            /* the place ceval goes on from: a yield's, or, in a yield
               from, the instruction before the YIELD_FROM */
            f->f_lasti = le_lasti_of(le_record_lasti(le_gen_record(w), 0));
            f->f_valuestack[0] = inner; /* borrowed */
            le_frame_set_stack_depth(f, inner != NULL);
#if LE_HAS_FRAME_STATE
            f->f_state = FRAME_SUSPENDED;
#endif
            ASYNC_RUNNING(g, le_agen_running(w));
            return;
        case LE_GEN_HANDED_OFF:
            /* its frame is ceval's */
            ASYNC_RUNNING(g, le_agen_running(w));
            return;
    }
    ASYNC_RUNNING(g, 0);
    if (via == VIA_SLOT) {
        frame_drop(gen);
        return;
    }
    /* gen_send_ex drops it, by the frame's state */
    marker_clear(g);
#if LE_HAS_FRAME_STATE
    le_frame_set_stack_depth(f, 0);
    f->f_state = PyErr_Occurred() ? FRAME_RAISED : FRAME_RETURNED;
#else
    f->f_stacktop = NULL;
#endif
}

DEFINEFN void
le_gen_publish_running_at(PyObject *g, int state)
{
    /* off its pause; a handed-off one's frame is ceval's */
    if (state == LE_GEN_SUSPENDED)
        le_frame_set_stack_depth(((PyGenObject *)g)->gi_frame, 0);
#if LE_HAS_FRAME_STATE
    ((PyGenObject *)g)->gi_frame->f_state = FRAME_EXECUTING;
#else
    ((PyGenObject *)g)->gi_running = 1;
#endif
    ASYNC_RUNNING(g, 1);
}
#endif

DEFINEFN void
le_gen_publish_running(PyObject *g)
{
    le_gen_publish_running_at(g, le_gen_state(le_gen_real_words(g)->call));
}

DEFINEFN void
le_gen_publish(PyObject *g)
{
    publish(g, le_gen_real_words(g), VIA_SLOT);
}

DEFINEFN void
le_gen_ended(le_gen_top_t *top)
{
    uintptr_t after = ((real_tail_t *)top->owner)->real;
    PyObject *g;
    le_frame_body_ended((char *)top);
    if (!(after & LE_COMPACT_TAG))
        return;
    g = (PyObject *)(after - LE_COMPACT_TAG);
    ASYNC_RUNNING(g, 0);
#if LE_HAS_INTERPRETER_FRAME
#if !LE_HAS_EVAL_FRAME_POPS
    /* gen_send_ex2 clears the frame of a run the eval hook made */
    if (g == hook_gen) {
        ((PyGenObject *)g)->gi_frame_state = LE_GEN_ENDED_STATE;
        return;
    }
#endif
    publish(g, top->owner, VIA_SLOT);
#elif LE_HAS_FRAME_STATE
    /* the frame, which holds the words, goes after the step */
    ((PyGenObject *)g)->gi_frame->f_state = FRAME_RETURNED;
#else
    ((PyGenObject *)g)->gi_running = 0;
#endif
}

#define REAL_word FMUT(DEF_ARRAY(long, 0))
#define REAL_int FMUT(DEF_ARRAY(int, 0))
#define REAL_byte FMUT(DEF_ARRAY(char, 0))

DEFINEFN int
psyco_gen_real_words(PsycoObject *po, vinfo_t *vg, PyCodeObject *co,
                     vinfo_t **pwords)
{
    vinfo_t *v, *vat;
    condition_code_t cc;
#if LE_HAS_INTERPRETER_FRAME
    long frame = (long)offsetof(PyGenObject, gi_iframe);
    vat = psyco_get_field_offset(
        po, vg, REAL_word,
        frame + (long)offsetof(le_frame_t, LE_FRAME_PLACE_FIELD));
    v = vat == NULL ? NULL : integer_add_i(po, vat, -(long)markers[0], false);
    vinfo_xdecref(vat, po);
    /* a made one's marker, not an adopted one's, whose words are apart */
    cc = v == NULL ? CC_ERROR
                   : integer_cmp_i(po, v, (long)sizeof(markers[0]),
                                   Py_GE | COMPARE_UNSIGNED);
    vinfo_xdecref(v, po);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return 0;
    *pwords = integer_add_i(
        po, vg,
        frame + (long)offsetof(le_frame_t, localsplus) +
            (long)sizeof(PyObject *) * (co->co_nlocalsplus + co->co_stacksize),
        false);
#else
    vinfo_t *vf = psyco_get_field_offset(po, vg, REAL_word,
                                         offsetof(PyGenObject, gi_frame));
    long b = (long)offsetof(PyFrameObject, f_blockstack[CO_MAXBLOCKS - 1]);
    if (vf == NULL)
        return -1;
    /* finished: no frame */
    cc = integer_cmp_i(po, vf, 0, Py_EQ);
    if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
        vinfo_decref(vf, po);
        return cc == CC_ERROR ? -1 : 0;
    }
    /* a made one's marker (le_gen_is_ours), not an adopted one's */
    v = psyco_get_field_offset(po, vf, REAL_int,
                               b + (long)offsetof(PyTryBlock, b_type));
    cc = v == NULL ? CC_ERROR : integer_cmp_i(po, v, MARK_MADE, Py_NE);
    vinfo_xdecref(v, po);
    if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
        vinfo_decref(vf, po);
        return cc == CC_ERROR ? -1 : 0;
    }
    v = psyco_get_field_offset(po, vf, REAL_int,
                               b + (long)offsetof(PyTryBlock, b_level));
    cc = v == NULL ? CC_ERROR : integer_cmp_i(po, v, MARK_LEVEL, Py_NE);
    vinfo_xdecref(v, po);
    if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
        vinfo_decref(vf, po);
        return cc == CC_ERROR ? -1 : 0;
    }
    vat = psyco_get_field_offset(po, vf, REAL_word,
                                 offsetof(PyFrameObject, f_valuestack));
    vinfo_decref(vf, po);
    *pwords =
        vat == NULL
            ? NULL
            : integer_add_i(
                  po, vat, (long)sizeof(PyObject *) * co->co_stacksize, false);
    vinfo_xdecref(vat, po);
#endif
    return *pwords == NULL ? -1 : 1;
}

DEFINEFN bool
psyco_gen_publish_running(PsycoObject *po, vinfo_t *vg)
{
    vinfo_t *v, *vat, *vmask;
    bool ok;
#if LE_HAS_INTERPRETER_FRAME
    /* off an await's pause: what CPython reads of the place says no inner
       (le_gen_publish_running) */
    long place = (long)offsetof(PyGenObject, gi_iframe) +
                 (long)offsetof(le_frame_t, LE_FRAME_PLACE_FIELD);
    vat = psyco_get_field_offset(po, vg, REAL_word, place);
    vmask = vinfo_new(CompileTime_New(~(long)4));
    v = vat == NULL ? NULL : integer_and(po, vat, vmask);
    vinfo_xdecref(vat, po);
    vinfo_decref(vmask, po);
    ok = v != NULL && psyco_put_field_offset(po, vg, REAL_word, place, v);
    vinfo_xdecref(v, po);
    v = vinfo_new(CompileTime_New(FRAME_EXECUTING));
    ok =
        ok && psyco_put_field_offset(po, vg, REAL_byte,
                                     offsetof(PyGenObject, gi_frame_state), v);
    vinfo_decref(v, po);
#elif LE_HAS_FRAME_STATE
    (void)vat;
    (void)vmask;
    v = psyco_get_field_offset(po, vg, REAL_word,
                               offsetof(PyGenObject, gi_frame));
    ok = v != NULL;
    if (ok) {
        vinfo_t *vs = vinfo_new(CompileTime_New(FRAME_EXECUTING));
        ok = psyco_put_field_offset(po, v, REAL_byte,
                                    offsetof(PyFrameObject, f_state), vs);
        vinfo_decref(vs, po);
        vinfo_decref(v, po);
    }
#else
    (void)vat;
    (void)vmask;
    v = vinfo_new(CompileTime_New(1));
    ok = psyco_put_field_offset(po, vg, REAL_byte,
                                offsetof(PyGenObject, gi_running), v);
    vinfo_decref(v, po);
#endif
    return ok;
}

DEFINEFN void
psyco_gen_publish(PsycoObject *po, vinfo_t *vreal, int at_await)
{
    /* as a call for now: the stores inline once each of them is placed */
    (void)at_await;
    psyco_generic_call(po, le_gen_publish,
                       CfNoReturnValue | CfNoPython | CfWalks, "v", vreal);
}

/*** Made real ***/

/* the object a block's word holds, as a reference it takes over: a
   compact one's real object (made real already, le_words_real) */
static PyObject *
word_take(uintptr_t *slot)
{
    uintptr_t w = *slot;
    PyObject *o;
    *slot = 0;
    if (!(w & LE_COMPACT_TAG))
        return (PyObject *)w;
    o = (PyObject *)LE_COMPACT_POINTER(
        ((le_compact_t *)(w - LE_COMPACT_TAG))->head);
    Py_INCREF(o);
    Le_DECREF(w);
    return o;
}

static PyObject *
unheld_real(le_compact_t *c);

/* each compact one of the 'n' words from 'slots' made real; where the
   block holding them is held by no compiled frame ('unheld'), so is one
   it holds the only reference to. -1 with an exception */
static int
words_real(uintptr_t *slots, int n, bool unheld)
{
    int i;
    PyObject *r;
    for (i = 0; i < n; i++)
        if (slots[i] & LE_COMPACT_TAG) {
            le_compact_t *b = (le_compact_t *)(slots[i] - LE_COMPACT_TAG);
            r = unheld && LE_COMPACT_COUNT(b) == 1 ? unheld_real(b)
                                                   : le_compact_real(b);
            if (r == NULL)
                return -1;
            Py_DECREF(r); /* the block holds it */
        }
    return 0;
}

/* A block's words after its two: the function, for the generator's life,
   then, until its first run, the parameters of its call (generators.c) */
#define BLOCK_FUNC(c) ((PyFunctionObject *)(c)->slots[2])
#define BLOCK_PARAMS(c) (&(c)->slots[3])

#if LE_HAS_INTERPRETER_FRAME
/* a new real one of 'func', of its kind, its frame CPython's shell at no
   place, tracked by the caller once filled; NULL with an exception */
static PyGenObject *
real_new(PyFunctionObject *func)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyGenObject *gen =
        PyObject_GC_NewVar(PyGenObject, le_gen_type(co),
                           co->co_nlocalsplus + co->co_stacksize + TAIL_WORDS);
    if (gen == NULL)
        return NULL;
    le_gen_init_names(gen, func);
    /* as CPython's make_gen: publish reads it */
    gen->gi_frame_state = FRAME_CREATED;
    gen->gi_exc_state.exc_value = NULL;
    gen->gi_exc_state.previous_item = NULL;
    le_frame_init_gen(gen_frame((PyObject *)gen), func, 0,
                      FRAME_OWNED_BY_GENERATOR);
    LE_FRAME_PLACE(gen_frame((PyObject *)gen)) = MARKER_PLAIN(markers[0]);
    tail_of((PyObject *)gen)->real = (uintptr_t)gen + LE_COMPACT_TAG;
    return gen;
}

/* the 'n' parameters taken into the new frame, and the iterator a
   generator expression took at the call, kept after them, onto its
   stack, as CPython's GET_ITER before RETURN_GENERATOR leaves it */
static void
params_put(PyGenObject *gen, PyFunctionObject *func, uintptr_t *params, int n)
{
    le_frame_t *f = gen_frame((PyObject *)gen);
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    int i;
    for (i = 0; i < n; i++) le_frame_word_put(f, i, word_take(&params[i]));
    if (le_gen_iter_start(co)) {
        le_frame_word_put(f, co->co_nlocalsplus, word_take(&params[n]));
        if (LE_HAS_GET_ITER_INDEX)
            le_frame_word_put(f, co->co_nlocalsplus + 1, NULL);
        le_gen_frame_set_depth(f, 1 + LE_HAS_GET_ITER_INDEX);
    }
}
#else
/* a new real one of 'func', of its kind: its frame, untracked (its stack
   may hold a borrowed reference), sized for the words after it, at no
   place. A new reference, tracked; NULL with an exception. */
static PyGenObject *
real_new(PyFunctionObject *func)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyThreadState *ts = PyThreadState_GET();
    Py_ssize_t extras = co->co_stacksize + co->co_nlocals +
                        PyTuple_GET_SIZE(co->co_cellvars) +
                        PyTuple_GET_SIZE(co->co_freevars);
    PyFrameObject *f = PyFrame_New(ts, co, func->func_globals, NULL);
    PyObject *gen;
    if (f == NULL)
        return NULL;
    PyObject_GC_UnTrack(f);
    if (Py_SIZE(f) < extras + TAIL_WORDS) {
        PyFrameObject *grown = (PyFrameObject *)_PyObject_GC_Resize(
            (PyVarObject *)f, extras + TAIL_WORDS);
        if (grown == NULL) {
            Py_DECREF(f);
            return NULL;
        }
        f = grown;
        f->f_valuestack = f->f_localsplus + (extras - co->co_stacksize);
        le_frame_set_stack_depth(f, 0);
    }
    Py_CLEAR(f->f_back); /* none until it runs, as CPython's call leaves it */
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    Py_INCREF(func->func_builtins);
    Py_SETREF(f->f_builtins, func->func_builtins);
#endif
    f->f_iblock = 0;
    marker_set(f, MARK_MADE);
    gen = (co->co_flags & CO_COROUTINE)
              ? PyCoro_New(f, func->func_name, func->func_qualname)
          : (co->co_flags & CO_ASYNC_GENERATOR)
              ? PyAsyncGen_New(f, func->func_name, func->func_qualname)
              : PyGen_NewWithQualName(f, func->func_name, func->func_qualname);
    if (gen == NULL)
        return NULL;
    /* CPython records an origin at a call; this one is made later */
    if (co->co_flags & CO_COROUTINE)
        Py_CLEAR(((PyCoroObject *)gen)->cr_origin);
    tail_of(gen)->real = (uintptr_t)gen + LE_COMPACT_TAG;
    return (PyGenObject *)gen;
}

/* the 'n' parameters taken into the new frame, and the free variables
   of 'func', which the frame has no other way to reach */
static void
params_put(PyGenObject *gen, PyFunctionObject *func, uintptr_t *params, int n)
{
    PyFrameObject *f = gen->gi_frame;
    PyCodeObject *co = f->f_code;
    Py_ssize_t i, frees = co->co_nlocals + PyTuple_GET_SIZE(co->co_cellvars);
    for (i = 0; i < n; i++) f->f_localsplus[i] = word_take(&params[i]);
    for (i = 0; i < PyTuple_GET_SIZE(co->co_freevars); i++) {
        PyObject *cell = PyTuple_GET_ITEM(func->func_closure, i);
        Py_INCREF(cell);
        f->f_localsplus[frees + i] = cell;
    }
}
#endif

#if ALL_CHECKS
DEFINEVAR long le_stat_gen_real;
#endif

/* the block being made real that no compiled frame but the caller can
   hold, whose holders aren't looked for (le_gen_new_made_real,
   le_compact_real_held); a block its parameters hold is made real with a
   search */
static le_compact_t *made_new;
/* the frame base of the compiled frame making real a block it holds
   (le_compact_real_held), which checks its generators' blocks after the
   call (pobject.c:compact_real): no holder to hand off */
static char *maker_base;

DEFINEFN PyObject *
le_gen_make_real(le_compact_t *c)
{
    le_gen_words_t *from = LE_GEN_BLOCK_WORDS(c), *w;
    PyFunctionObject *func = BLOCK_FUNC(c);
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    int state = le_gen_state(from->call), n = params_of(co);
    PyGenObject *gen;
    if (state == LE_GEN_CREATED &&
        words_real(BLOCK_PARAMS(c), n + (le_gen_iter_start(co) != 0),
                   c == made_new) < 0)
        return NULL;
    /* a parameter holding it made it real already, through the cycle
       (compact.c:real_of) */
    if (c->head & LE_COMPACT_TAG)
        return (PyObject *)LE_COMPACT_POINTER(c->head);
    gen = real_new(func);
    if (gen == NULL)
        return NULL;
    LE_STAT(le_stat_gen_real++);
    w = le_gen_real_words((PyObject *)gen);
    *w = *from;
    if (w->stack != le_gen_no_stack) {
        LE_GEN_TOP(w->stack)->owner = w;
        le_gen_body_rekey(LE_GEN_FRAME_BASE(w->stack));
    }
    if (state == LE_GEN_CREATED) {
        params_put(gen, func, BLOCK_PARAMS(c), n);
    }
#if LE_HAS_INTERPRETER_FRAME
    /* it has run: one that has ended is published as ceval leaves one
       whose run returned, its frame cleared */
    if (state != LE_GEN_CREATED)
        gen->gi_frame_state = FRAME_EXECUTING;
    /* its first step tested the hooks already */
    if (state != LE_GEN_CREATED && Py_TYPE(gen) == &PyAsyncGen_Type)
        gen->gi_hooks_inited = 1;
#else
    if (state != LE_GEN_CREATED && Py_TYPE(gen) == &PyAsyncGen_Type)
        ((PyAsyncGenObject *)gen)->ag_hooks_inited = 1;
#endif
    publish((PyObject *)gen, w, VIA_SLOT);
#if LE_HAS_INTERPRETER_FRAME
    PyObject_GC_Track(gen);
#endif
    /* the block's references are the object's now: a block made real
       keeps only its link to it (compact.c:free_made_real) */
    Py_DECREF(func);
    c->slots[2] = 0;
    /* the compiled frames that hold it go on in ceval */
    if (c != made_new)
        le_holders_hand_off(c, maker_base);
    return (PyObject *)gen;
}

DEFINEFN PyObject *
le_compact_real_held(le_compact_t *c)
{
    char *outer = maker_base;
    PyObject *r;
    /* the caller's reference the only one: no other frame holds it */
    if (LE_COMPACT_COUNT(c) == 1)
        return unheld_real(c);
    /* the caller's frame base, above the return address of its call,
       where the thread's walks start (frames.c) */
    maker_base = ((char **)le_thread_state_get()->current_frame - 1)[1];
    r = le_compact_real(c);
    maker_base = outer;
    return r;
}

static PyObject *
unheld_real(le_compact_t *c)
{
    le_compact_t *outer = made_new;
    PyObject *g;
    made_new = c;
    g = le_compact_real(c);
    made_new = outer;
    return g;
}

DEFINEFN PyObject *
le_gen_new_made_real(le_compact_t *c)
{
    return unheld_real(c);
}

#if LE_HAS_OPCODE_RETURN_GENERATOR
/* an iterator taken already, which iter() of this gives, once */
typedef struct {
    PyObject_HEAD PyObject *iter;
} taken_iter_t;

static PyObject *
taken_iter_iter(PyObject *self)
{
    PyObject *it = ((taken_iter_t *)self)->iter;
    ((taken_iter_t *)self)->iter = NULL;
    if (it == NULL)
        PyErr_SetString(PyExc_SystemError, "LeJIT: iterator given twice");
    return it;
}

static void
taken_iter_dealloc(PyObject *self)
{
    Py_XDECREF(((taken_iter_t *)self)->iter);
    PyObject_Free(self);
}

static PyTypeObject taken_iter_type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit.taken_iter",
    .tp_basicsize = sizeof(taken_iter_t),
    .tp_dealloc = taken_iter_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_iter = taken_iter_iter,
};

DEFINEFN PyObject *
le_gen_call_iter_taken(PyObject *func, PyObject *params, PyObject *iter)
{
    PyObject *arg = PyTuple_GET_ITEM(params, 0), *g;
    taken_iter_t *given;
    if (!(taken_iter_type.tp_flags & Py_TPFLAGS_READY) &&
        PyType_Ready(&taken_iter_type) < 0)
        return NULL;
    given = PyObject_New(taken_iter_t, &taken_iter_type);
    if (given == NULL)
        return NULL;
    given->iter = Py_NewRef(iter);
    PyTuple_SET_ITEM(params, 0, (PyObject *)given);
    g = le_call_with_params(func, params);
    PyTuple_SET_ITEM(params, 0, arg);
    if (g != NULL) {
        /* its parameter, as CPython's call leaves it */
        le_frame_t *f = gen_frame(g);
        Py_DECREF(le_frame_word_take(f, 0));
        le_frame_word_put(f, 0, Py_NewRef(arg));
    }
    Py_DECREF(given);
    return g;
}
#endif

DEFINEFN bool
le_gen_iter_taken_at_call(PyCodeObject *co)
{
#if LE_HAS_OPCODE_RETURN_GENERATOR
    le_code_t c = le_code(co);
    int pos;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        if (in.op == RETURN_GENERATOR)
            return false;
        if (in.op == GET_ITER)
            return true;
        pos = in.next;
    }
#else
    (void)co;
#endif
    return false;
}

DEFINEFN int
le_gen_word_give(uintptr_t *word, PyObject *g)
{
    le_layout_t *layout = le_gen_layout(code_of(g));
    le_compact_t *c;
    if (layout == NULL || (c = LeBlock_NewReal(layout, g)) == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    /* as compiled code holds a block: untagged */
    *word = (uintptr_t)c;
    return 0;
}

DEFINEFN void
le_gen_real_finished(PyObject *g)
{
    le_gen_real_words(g)->call =
        LE_GEN_FINISHED_STUB(kind_of_type(Py_TYPE(g)));
    publish(g, le_gen_real_words(g), VIA_SLOT);
}

DEFINEFN PyObject *
le_gen_new_finished(PyObject *func)
{
    PyObject *g = le_gen_new_running((PyFunctionObject *)func);
    if (g != NULL)
        le_gen_real_finished(g);
    return g;
}

DEFINEFN PyObject *
le_gen_new_running(PyFunctionObject *func)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyGenObject *gen = real_new(func);
    le_gen_words_t *w;
    if (gen == NULL)
        return NULL;
    w = le_gen_real_words((PyObject *)gen);
    w->call = LE_GEN_RUNNING_STUB(le_gen_kind_of(co));
    w->stack = le_gen_no_stack;
    publish((PyObject *)gen, w, VIA_SLOT);
#if LE_HAS_INTERPRETER_FRAME
    PyObject_GC_Track(gen);
#endif
    return (PyObject *)gen;
}

#if LE_HAS_INTERPRETER_FRAME
/*** A generator function's call ***/

DEFINEFN PyObject *
le_gen_of_call(PyThreadState *ts, le_frame_t *f, PyObject *done, bool *made)
{
    PyCodeObject *co = LE_FRAME_CODE(f);
    PyFunctionObject *func = le_frame_function(f);
    PyObject *params[LE_FRAME_WORDS_MAX], *gen = NULL;
    le_compact_t *c;
    int i, n = params_of(co);
    *made = false;
    if (func == NULL || n > LE_FRAME_WORDS_MAX || f->frame_obj != NULL ||
        le_frame_locals(f) != NULL || le_gen_iter_taken_at_call(co) ||
        le_tracing_now(ts, co))
        return NULL;
    switch (le_gen_compiled(func)) {
        case 0:
            return NULL;
        case -1:
            PyErr_Clear(); /* out of memory: CPython makes it */
            return NULL;
    }
    *made = true;
    if (le_depth_test(ts))
        return le_frame_finish(ts, f, NULL, done);
    for (i = 0; i < n; i++) params[i] = LE_FRAME_WORD(f, i);
    c = le_gen_create(func, params, n, NULL);
    if (c != NULL) {
        Le_INCREF((uintptr_t)c | LE_COMPACT_TAG);
        gen = le_gen_new_made_real(c);
        le_compact_drop(c);
    }
    if (gen != NULL && (co->co_flags & CO_COROUTINE) &&
        ts->coroutine_origin_tracking_depth > 0) {
        PyObject *origin =
            le_coro_origin(f, ts->coroutine_origin_tracking_depth);
        if (origin == NULL)
            Py_CLEAR(gen);
        else
            Py_XSETREF(((PyCoroObject *)gen)->cr_origin_or_finalizer, origin);
    }
    return le_frame_finish(ts, f, gen, done);
}
#endif

/*** Adopting one CPython made ***/

#if LE_HAS_INTERPRETER_FRAME
#define FRAME_CODE(f) LE_FRAME_CODE(f)
/* the words a frame of 'co' holds, which adoption clears but for the
   parameters and cells */
#define FRAME_WORDS(co) ((co)->co_nlocalsplus)

#else
#define FRAME_CODE(f) ((f)->f_code)
/* its locals and cells: the free variables stay, as an unstarted real one
   has them */
#define FRAME_WORDS(co) \
    ((co)->co_nlocals + (int)PyTuple_GET_SIZE((co)->co_cellvars))
#endif

/* le_gen_adopt, and, 'async_ok', an async generator's from its methods,
   before any awaitable of CPython's steps it */
static bool
adopt(PyThreadState *ts, le_frame_t *f, bool async_ok)
{
    PyCodeObject *co = FRAME_CODE(f);
    PyObject *old;
    PyGenObject *gen;
    real_tail_t *tail;
    int k, r;
    if (le_gen_frame_started(f) || le_gen_iter_taken_at_call(co) ||
        FRAME_WORDS(co) > LE_FRAME_WORDS_MAX || le_tracing_now(ts, co))
        return false;
#if LE_HAS_INTERPRETER_FRAME
    gen = le_frame_gen(f);
    if (f->frame_obj != NULL || le_frame_locals(f) != NULL ||
        le_frame_function(f) == NULL)
        return false;
#else
    gen = (PyGenObject *)f->f_gen;
    /* its frame object is given out, or has locals made */
    if (Py_REFCNT(f) > 1 || f->f_locals != NULL)
        return false;
#endif
    /* An async generator's step from the hook comes from CPython's own
       awaitable, which takes its body's yields wrapped */
    if (!async_ok && Py_TYPE(gen) == &PyAsyncGen_Type)
        return false;
#if LE_HAS_INTERPRETER_FRAME
    r = le_gen_compiled(le_frame_function(f));
#else
    r = le_gen_compiled_for(co, f->f_globals, f->f_builtins);
#endif
    /* code LeJIT leaves to ceval, told without making an error */
    if (r <= 0) {
        PyErr_Clear();
        return false;
    }
    /* the words of an unstarted one, apart from it */
    tail = PyMem_Malloc(sizeof(real_tail_t));
    if (tail == NULL)
        OUT_OF_MEMORY();
    tail->w.call = le_gen_start_stub;
    tail->w.stack = le_gen_no_stack;
    tail->real = (uintptr_t)gen + LE_COMPACT_TAG;
    /* the frame as an unstarted real one's, but for the cells CPython's
       call made, which the start takes (le_gen_real_adopted) */
    for (k = 0; k < FRAME_WORDS(co); k++) {
        int kind = le_gen_body_slot(co, k);
        if (kind == LE_GEN_SLOT_PARAM || kind == LE_GEN_SLOT_CELL)
            continue;
#if LE_HAS_INTERPRETER_FRAME
        old = le_frame_word_take(f, k);
#else
        old = f->f_localsplus[k];
        f->f_localsplus[k] = NULL;
#endif
        Py_XDECREF(old);
    }
    adopted_put((PyObject *)gen, tail);
#if LE_HAS_INTERPRETER_FRAME
    LE_FRAME_PLACE(f) = MARKER_PLAIN(markers[1]);
#else
    marker_set(f, MARK_ADOPTED);
#endif
    return true;
}

DEFINEFN bool
le_gen_adopt(PyThreadState *ts, le_frame_t *f)
{
    return adopt(ts, f, false);
}

/* whether the async generator 'g' is ours, made ours here if CPython made
   it and it hasn't started: its methods give LeJIT's awaitables then */
static bool
agen_ours(PyObject *g)
{
    if (le_gen_is_ours(g))
        return true;
#if LE_HAS_INTERPRETER_FRAME
    return ((PyGenObject *)g)->gi_frame_state == FRAME_CREATED &&
           adopt(PyThreadState_GET(), gen_frame(g), true);
#else
    return ((PyGenObject *)g)->gi_frame != NULL &&
           adopt(PyThreadState_GET(), ((PyGenObject *)g)->gi_frame, true);
#endif
}

/*** The eval hook ***/

/* What le_gen_send_c and le_gen_throw_c raise is what gen_send_ex2 gives,
   but where gen_send_ex2 turns the body's StopIteration into
   RuntimeError, after the run; the body does it where a handler in its
   code does (CALL_INTRINSIC_1). */
static void
stop_iteration_turned(int kind)
{
#if LE_HAS_GEN_SEND_CONVERTS_STOPITERATION
    static const char *const raised[LE_GEN_KINDS] = {
        "generator raised StopIteration", "coroutine raised StopIteration",
        "async generator raised StopIteration"};
    if (PyErr_ExceptionMatches(PyExc_StopIteration))
        _PyErr_FormatFromCause(PyExc_RuntimeError, "%s", raised[kind]);
    else if (kind == LE_GEN_ASYNC &&
             PyErr_ExceptionMatches(PyExc_StopAsyncIteration))
        _PyErr_FormatFromCause(PyExc_RuntimeError, "%s",
                               "async generator raised StopAsyncIteration");
#else
    (void)kind;
#endif
}

DEFINEVAR bool le_gen_inner_thrown;

/* CPython's step of 'w' paused in a yield from or await deals with what
   it awaits first, where it throws (genobject.c:_gen_throw) or closes:
   the exception set is then that inner's outcome, to be raised where the
   body awaits it. Before 3.12 CPython takes the inner off the stack
   ('depth' as the step found it, the value it sends pushed) first, which
   drops the reference it never had, and sends what the inner returned:
   the body takes it as the inner's StopIteration. Whether so, with
   '*sent' and '*throwflag' made a throw where it was such a send. */
#if !LE_HAS_OPCODE_CLEANUP_THROW
/* A throw into a generator or coroutine CPython runs goes down the chain
   of those paused in a yield from or await (genobject.c:_gen_throw); where
   an inner one's throw ends it, CPython takes it off the stack of the one
   awaiting it and lets go of it, after letting go of its own reference.
   A compiled one's frame holds its inner borrowed (publish), the record's
   reference perhaps the only one: each such inner in the chain is given a
   reference for the throw, which that pop takes (inner_thrown) or which
   is let go of after it. */
static PyObject **throw_kept;
static Py_ssize_t throw_nkept, throw_room;

static void
throw_keep(PyObject *inner)
{
    if (throw_nkept == throw_room) {
        Py_ssize_t room = throw_room * 2 + 8;
        PyObject **items =
            PyMem_Realloc(throw_kept, room * sizeof(PyObject *));
        if (items == NULL)
            OUT_OF_MEMORY();
        throw_kept = items;
        throw_room = room;
    }
    Py_INCREF(inner);
    throw_kept[throw_nkept++] = inner;
}

/* whether CPython's pop of 'inner' took a reference throw_down gave it */
static bool
throw_kept_taken(PyObject *inner)
{
    Py_ssize_t i;
    for (i = throw_nkept; i-- > 0;)
        if (throw_kept[i] == inner) {
            throw_kept[i] = NULL;
            return true;
        }
    return false;
}
#endif

static bool
inner_thrown(le_gen_words_t *w, int depth, PyObject **sent, int *throwflag)
{
    PyObject *inner;
    if (le_gen_state(w->call) != LE_GEN_SUSPENDED ||
        (inner = le_gen_awaited(w, false)) == NULL)
        return false;
    if (depth > LE_GEN_AWAITED_DEPTH)
        return *throwflag != 0;
#if !LE_HAS_OPCODE_CLEANUP_THROW
    if (!throw_kept_taken(inner))
#endif
        Py_INCREF(inner);
    if (!*throwflag) {
        if (*sent == NULL || *sent == Py_None)
            PyErr_SetNone(PyExc_StopIteration);
        else
            _PyGen_SetStopIterationValue(*sent);
        Py_CLEAR(*sent);
        *throwflag = 1;
    }
    return true;
}

#if LE_HAS_INTERPRETER_FRAME
DEFINEFN PyObject *
le_gen_hook(PyThreadState *ts, le_frame_t *f, int throwflag)
{
    PyObject *g = (PyObject *)le_frame_gen(f), *out, *sent;
#if !LE_HAS_EVAL_FRAME_POPS
    PyObject *outer;
#endif
    PyGenObject *gen = (PyGenObject *)g;
    le_gen_words_t *w = le_gen_real_words(g);
    int depth = le_frame_stack_depth(f);
    le_send_t r;
    /* gen_send_ex2 pushed the value it sends, and linked the generator's
       exception state to the thread's, which a compiled step doesn't */
    sent = le_frame_word_take(f, LE_FRAME_CODE(f)->co_nlocalsplus + depth - 1);
    /* under it only ceval's own stack, or the borrowed inner */
    le_gen_frame_set_depth(
        f, le_gen_state(w->call) == LE_GEN_HANDED_OFF ? depth - 1 : 0);
    ts->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    le_gen_inner_thrown = inner_thrown(w, depth, &sent, &throwflag);
    le_gen_publish_running(g);
#if !LE_HAS_EVAL_FRAME_POPS
    outer = hook_gen;
    hook_gen = g;
#endif
    r = throwflag ? le_gen_throw_c(w, &out)
                  : le_gen_send_c(w, sent != NULL ? sent : Py_None, &out);
    le_gen_inner_thrown = false;
#if !LE_HAS_EVAL_FRAME_POPS
    hook_gen = outer;
#endif
    Py_XDECREF(sent);
    publish(g, w, VIA_HOOK);
#if LE_HAS_GEN_SEND_RESTORES_EXC_INFO
    gen->gi_exc_state.previous_item = ts->exc_info;
    ts->exc_info = &gen->gi_exc_state;
#endif
#if LE_HAS_GENERATOR_RETURN_KIND
    ((_PyThreadStateImpl *)ts)->generator_return_kind =
        r == LE_SEND_NEXT ? GENERATOR_YIELD : GENERATOR_RETURN;
#endif
    return r == LE_SEND_ERROR ? NULL : out;
}
#else
DEFINEFN PyObject *
le_gen_hook(PyThreadState *ts, le_frame_t *f, int throwflag)
{
    PyObject *g = f->f_gen, *out, *sent = NULL;
    PyGenObject *gen = (PyGenObject *)g;
    le_gen_words_t *w = le_gen_real_words(g);
    le_send_t r;
    int depth = le_frame_stack_depth(f);
    /* gen_send_ex pushed the value it sends, past the start, and linked
       the generator's exception state to the thread's, which a compiled
       step doesn't */
    if (le_gen_frame_sent_pushed(f)) {
        sent = f->f_valuestack[depth - 1];
        /* under it only ceval's own stack, or the borrowed inner */
        le_frame_set_stack_depth(
            f, le_gen_state(w->call) == LE_GEN_HANDED_OFF ? depth - 1 : 0);
    }
    ts->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    le_gen_inner_thrown = inner_thrown(w, depth, &sent, &throwflag);
    le_gen_publish_running(g);
    r = throwflag ? le_gen_throw_c(w, &out)
                  : le_gen_send_c(w, sent != NULL ? sent : Py_None, &out);
    le_gen_inner_thrown = false;
    Py_XDECREF(sent);
    publish(g, w, VIA_HOOK);
#if LE_HAS_GEN_SEND_RESTORES_EXC_INFO
    gen->gi_exc_state.previous_item = ts->exc_info;
    ts->exc_info = &gen->gi_exc_state;
#endif
    return r == LE_SEND_ERROR ? NULL : out;
}
#endif

/*** The slots and methods replaced ***/

/* CPython's, by kind; [LE_GEN_KINDS] is the coroutine wrapper's */
static struct {
    PyTypeObject *tp;
    destructor dealloc;
    traverseproc traverse;
    destructor finalize;
    iternextfunc iternext;
#if LE_HAS_ITER_SEND
    sendfunc am_send;
#endif
    unaryfunc anext;
    PyCFunction send, close, asend, athrow, aclose;
    PyCFunction throw_;
    int throw_flags, athrow_flags;
    getter frame, awaited;
} cpython[LE_GEN_KINDS + 1];
#define WRAPPER LE_GEN_KINDS

/* the coroutine wrapper's layout (genobject.c), its one field */
typedef struct {
    PyObject_HEAD PyObject *cw_coroutine;
} coro_wrapper_t;
#define CW(o) (((coro_wrapper_t *)(o))->cw_coroutine)

static const char *const just_started[LE_GEN_KINDS] = {
    "can't send non-None value to a just-started generator",
    "can't send non-None value to a just-started coroutine",
    "can't send non-None value to a just-started async generator"};

/* One step of the real 'g' of ours from C, sending 'v' (NULL from
   tp_iternext), as gen_send_ex2 makes one */
static le_send_t
real_step(PyObject *g, PyObject *v, PyObject **out)
{
    le_gen_words_t *w = le_gen_real_words(g);
    int before = le_gen_state(w->call), kind = kind_of_type(Py_TYPE(g));
    le_send_t r;
    *out = NULL;
    if (before == LE_GEN_CREATED && v != NULL && v != Py_None) {
        PyErr_SetString(PyExc_TypeError, just_started[kind]);
        return LE_SEND_ERROR;
    }
    /* a stub answers, which runs nothing */
    if (before == LE_GEN_FINISHED || before == LE_GEN_RUNNING)
        return le_gen_send_c(w, v != NULL ? v : Py_None, out);
    le_gen_publish_running_at(g, before);
    r = le_gen_send_c_at(w, v != NULL ? v : Py_None, before, out);
    publish(g, w, VIA_SLOT);
    if (r == LE_SEND_ERROR)
        stop_iteration_turned(kind);
    return r;
}

/* StopIteration with the value 'v' returned, as gen_send does */
static void
stop_iteration_set(PyObject *v)
{
    if (v == Py_None)
        PyErr_SetNone(PyExc_StopIteration);
    else
        _PyGen_SetStopIterationValue(v);
}

/* what a method gives for a step's result */
static PyObject *
method_result(le_send_t r, PyObject *out)
{
    if (r == LE_SEND_RETURN) {
        stop_iteration_set(out);
        Py_CLEAR(out);
    }
    return out;
}

static PyObject *
iternext_of(PyObject *g)
{
    PyObject *out;
    if (real_step(g, NULL, &out) == LE_SEND_RETURN) {
        if (out != Py_None || !LE_HAS_GEN_ITERNEXT_SILENT_END)
            stop_iteration_set(out);
        Py_CLEAR(out);
    }
    return out;
}

static PyObject *
gen_iternext(PyObject *g)
{
    if (!le_gen_is_ours(g))
        return cpython[LE_GEN_GENERATOR].iternext(g);
    return iternext_of(g);
}

static PyObject *
gen_send(PyObject *g, PyObject *v)
{
    PyObject *out;
    if (!le_gen_is_ours(g))
        return cpython[kind_of_type(Py_TYPE(g))].send(g, v);
    le_send_t r = real_step(g, v, &out);
    return method_result(r, out);
}

#if LE_HAS_ITER_SEND
static PySendResult
gen_am_send(PyObject *g, PyObject *v, PyObject **result)
{
    if (!le_gen_is_ours(g))
        return cpython[kind_of_type(Py_TYPE(g))].am_send(g, v, result);
    return (PySendResult)real_step(g, v, result);
}
#endif

/* throw() of ours, its arguments as the method has them */
static PyObject *
throw_of(PyObject *g, PyObject *const *args, Py_ssize_t nargs)
{
    PyObject *out;
    le_send_t r =
        le_gen_throw_args(g, le_gen_real_words(g), args, nargs, &out);
    return method_result(r, r == LE_SEND_ERROR ? NULL : out);
}

#if !LE_HAS_OPCODE_CLEANUP_THROW
/* the references given for a throw of CPython's 'g': where those of the
   throw start in throw_kept, for throw_down_end */
static Py_ssize_t
throw_down_begin(PyObject *g)
{
    Py_ssize_t start = throw_nkept;
    PyObject *cur = g, *yf;
    int kind;
    for (;;) {
        if (le_gen_is_ours(cur)) {
            le_gen_words_t *w = le_gen_real_words(cur);
            if (le_gen_state(w->call) != LE_GEN_SUSPENDED ||
                !le_gen_yield_from(w) ||
                (yf = le_gen_awaited(w, false)) == NULL)
                break;
            throw_keep(yf);
        }
        else {
            kind = kind_of_type(Py_TYPE(cur));
            if (kind < 0 || cpython[kind].awaited == NULL ||
                (yf = cpython[kind].awaited(cur, NULL)) == NULL) {
                PyErr_Clear();
                break;
            }
            Py_DECREF(yf); /* the chain holds it */
        }
        if (!PyGen_CheckExact(yf) && !PyCoro_CheckExact(yf))
            break;
        cur = yf;
    }
    return start;
}

/* the throw is over: the references it gave that no pop took let go of */
static void
throw_down_end(Py_ssize_t start)
{
    Py_ssize_t i;
    for (i = throw_nkept; i-- > start;) Py_XDECREF(throw_kept[i]);
    throw_nkept = start;
}
#endif

static PyObject *
gen_throw_fast(PyObject *g, PyObject *const *args, Py_ssize_t nargs)
{
    PyObject *result;
#if !LE_HAS_OPCODE_CLEANUP_THROW
    Py_ssize_t kept;
#endif
    if (le_gen_is_ours(g))
        return throw_of(g, args, nargs);
#if !LE_HAS_OPCODE_CLEANUP_THROW
    kept = throw_down_begin(g);
#endif
    result =
        ((_PyCFunctionFast)(void (*)(void))cpython[kind_of_type(Py_TYPE(g))]
             .throw_)(g, args, nargs);
#if !LE_HAS_OPCODE_CLEANUP_THROW
    throw_down_end(kept);
#endif
    return result;
}

static PyObject *
gen_throw_tuple(PyObject *g, PyObject *args)
{
    PyObject *result;
#if !LE_HAS_OPCODE_CLEANUP_THROW
    Py_ssize_t kept;
#endif
    if (le_gen_is_ours(g))
        return throw_of(g, &PyTuple_GET_ITEM(args, 0), PyTuple_GET_SIZE(args));
#if !LE_HAS_OPCODE_CLEANUP_THROW
    kept = throw_down_begin(g);
#endif
    result = cpython[kind_of_type(Py_TYPE(g))].throw_(g, args);
#if !LE_HAS_OPCODE_CLEANUP_THROW
    throw_down_end(kept);
#endif
    return result;
}

static PyObject *
gen_close(PyObject *g, PyObject *unused)
{
    if (!le_gen_is_ours(g))
        return cpython[kind_of_type(Py_TYPE(g))].close(g, unused);
    return le_gen_close(g, le_gen_real_words(g));
}

/* gi_yieldfrom, cr_await, ag_await: what the yield's record says it
   awaits, a compact one made real */
static PyObject *
gen_get_awaited(PyObject *g, void *closure)
{
    PyObject *inner;
    if (!le_gen_is_ours(g))
        return cpython[kind_of_type(Py_TYPE(g))].awaited(g, closure);
    inner = le_gen_awaited(le_gen_real_words(g), true);
    if (inner == NULL) {
        if (PyErr_Occurred())
            return NULL;
        inner = Py_None;
    }
    Py_INCREF(inner);
    return inner;
}

static PyObject *
gen_get_frame(PyObject *g, void *closure)
{
    static const char *const names[LE_GEN_KINDS] = {"gi_frame", "cr_frame",
                                                    "ag_frame"};
    int kind = kind_of_type(Py_TYPE(g));
    if (!le_gen_is_ours(g))
        return cpython[kind].frame(g, closure);
#if LE_HAS_AUDIT_HOOKS
    if (PySys_Audit("object.__getattr__", "Os", g, names[kind]) < 0)
        return NULL;
#else
    (void)names;
#endif
    return le_gen_frame_object(g);
}

DEFINEFN PyObject *
le_gen_frame_object(PyObject *g)
{
    le_gen_words_t *w = le_gen_real_words(g);
    PyFrameObject *f;
    if (le_gen_state(w->call) == LE_GEN_FINISHED)
        Py_RETURN_NONE;
    if (le_gen_state(w->call) == LE_GEN_CREATED)
#if LE_HAS_INTERPRETER_FRAME
        return (PyObject *)le_gen_unstarted_frame(
            w, code_of(g), le_frame_function(gen_frame(g))->func_globals,
            le_frame_function(gen_frame(g)), gen_frame(g));
#else
        return (PyObject *)le_gen_unstarted_frame(
            w, code_of(g), ((PyGenObject *)g)->gi_frame->f_globals, NULL,
            le_frame_of(((PyGenObject *)g)->gi_frame));
#endif
#if LE_HAS_INTERPRETER_FRAME
    f = le_gen_body_frame(w, le_frame_function(gen_frame(g)));
#else
    f = le_gen_body_frame(w, NULL);
#endif
    if (f == NULL && !PyErr_Occurred())
        Py_RETURN_NONE;
    return (PyObject *)f;
}

/* Traverse: the object's own references and those its paused body's
   record says its frame holds, never the borrowed inner */
static visitproc traverse_visit;
static void *traverse_arg;
static int traverse_err;

/* a block (a tagged word) is no object of the collector's: its count
   holds what it holds. One made real and held only here is its real
   object, as CPython's frame would hold it: the block's one reference is
   then this one. */
static void
traverse_give(PyObject *o)
{
    if (o != NULL && ((uintptr_t)o & LE_COMPACT_TAG)) {
        le_compact_t *c = (le_compact_t *)((uintptr_t)o - LE_COMPACT_TAG);
        o = (c->head & LE_COMPACT_TAG) && LE_COMPACT_META(c) == 1
                ? (PyObject *)LE_COMPACT_POINTER(c->head)
                : NULL;
    }
    if (traverse_err == 0 && o != NULL)
        traverse_err = traverse_visit(o, traverse_arg);
}

static int
gen_traverse(PyObject *g, visitproc visit, void *arg)
{
    PyGenObject *gen = (PyGenObject *)g;
    int kind = kind_of_type(Py_TYPE(g)), state, k, n;
    le_gen_words_t *w;
    if (!le_gen_is_ours(g))
        return cpython[kind].traverse(g, visit, arg);
    w = le_gen_real_words(g);
    state = le_gen_state(w->call);
    /* handed to ceval, which hasn't run it yet: what it holds is still in
       its yield's record, as a paused one's */
    if (state == LE_GEN_HANDED_OFF && le_gen_record(w) != NULL)
        state = LE_GEN_SUSPENDED;
    Py_VISIT(gen->gi_name);
    Py_VISIT(gen->gi_qualname);
#if LE_HAS_GEN_CODE_FIELD
    Py_VISIT(gen->gi_code);
#endif
#if LE_HAS_INTERPRETER_FRAME
    {
        le_frame_t *f = gen_frame(g);
        if (gen->gi_frame_state < FRAME_CLEARED) {
            Py_VISIT(LE_FRAME_CODE(f));
            Py_VISIT((PyObject *)le_frame_function(f));
            Py_VISIT(f->f_locals);
            /* an unstarted one's parameters, which a close() without
               running leaves in the frame till it is cleared, and the
               iterator a generator expression took at the call on its
               stack; ceval's frame's own words */
            n = state == LE_GEN_CREATED || state == LE_GEN_HANDED_OFF
                    ? LE_FRAME_CODE(f)->co_nlocalsplus +
                          le_frame_stack_depth(f)
                : state == LE_GEN_FINISHED ? LE_FRAME_CODE(f)->co_nlocalsplus
                                           : 0;
            for (k = 0; k < n; k++) Py_VISIT(LE_FRAME_WORD(f, k));
        }
    }
    if (kind == LE_GEN_ASYNC)
        Py_VISIT(gen->gi_origin_or_finalizer);
#else
    {
        /* the frame is untracked and the generator's alone */
        PyFrameObject *f = gen->gi_frame;
        Py_VISIT(f->f_globals);
        Py_VISIT(f->f_builtins);
        Py_VISIT(f->f_locals);
        n = state == LE_GEN_CREATED || state == LE_GEN_FINISHED
                ? le_code_nlocalsplus(f->f_code)
            : state == LE_GEN_HANDED_OFF
                ? le_code_nlocalsplus(f->f_code) + le_frame_stack_depth(f)
                : 0;
        for (k = 0; k < n; k++) Py_VISIT(f->f_localsplus[k]);
    }
    if (kind == LE_GEN_ASYNC)
        Py_VISIT(((PyAsyncGenObject *)g)->ag_finalizer);
#endif
    /* the frame object gi_frame gave it while unstarted, which holds its
       parameters too */
    if (state == LE_GEN_CREATED) {
        int err = le_gen_unstarted_frame_visit(w, visit, arg);
        if (err)
            return err;
    }
    /* the frame object its body keeps */
    {
        int err = le_gen_kept_frame_visit(w, visit, arg);
        if (err)
            return err;
    }
#if !LE_HAS_INTERPRETER_FRAME
    /* the frame object of its body, running or ceval's to run */
    if (state == LE_GEN_RUNNING || state == LE_GEN_HANDED_OFF) {
        int err = le_gen_running_frame_visit(w, visit, arg);
        if (err)
            return err;
    }
#endif
    /* running, without interpreter frames, its frame object holds what its
       body does */
    if (state == LE_GEN_SUSPENDED ||
        (state == LE_GEN_RUNNING && LE_HAS_INTERPRETER_FRAME)) {
        traverse_visit = visit;
        traverse_arg = arg;
        traverse_err = 0;
        le_gen_refs(w, traverse_give);
        if (traverse_err)
            return traverse_err;
    }
    /* after the frame's words, as CPython visits them */
#if LE_HAS_EXC_INFO_VALUE_ONLY
    Py_VISIT(gen->gi_exc_state.exc_value);
#else
    Py_VISIT(gen->gi_exc_state.exc_type);
    Py_VISIT(gen->gi_exc_state.exc_value);
    Py_VISIT(gen->gi_exc_state.exc_traceback);
#endif
    return 0;
}

/* the references a paused body holds, gathered to be dropped once its
   tiny stack is free */
static struct {
    PyObject **items;
    Py_ssize_t n, room;
} gathered;

static void
ref_gather(PyObject *o)
{
    if (gathered.n == gathered.room) {
        Py_ssize_t room = gathered.room * 2 + 16;
        PyObject **items =
            PyMem_Realloc(gathered.items, room * sizeof(PyObject *));
        if (items == NULL)
            OUT_OF_MEMORY();
        gathered.items = items;
        gathered.room = room;
    }
    gathered.items[gathered.n++] = o;
}

/* Dealloc: the finaliser as CPython's dealloc runs it (le_gen_finalize, as
   tp_finalize); then what a body still paused holds let go once its tiny
   stack is given back, CPython's frame stack emptied of the borrowed
   inner, and CPython's own dealloc, which finds it finished. */
static void
gen_dealloc(PyObject *g)
{
    PyGenObject *gen = (PyGenObject *)g;
    int kind = kind_of_type(Py_TYPE(g)), state;
    le_gen_words_t *w;
    Py_ssize_t start, i;
    if (!le_gen_is_ours(g)) {
        cpython[kind].dealloc(g);
        return;
    }
    PyObject_GC_UnTrack(g);
    if (gen->gi_weakreflist != NULL)
        PyObject_ClearWeakRefs(g);
    PyObject_GC_Track(g);
    if (PyObject_CallFinalizerFromDealloc(g) < 0)
        return; /* resurrected */
    PyObject_GC_UnTrack(g);
    if (le_gen_is_ours(g)) {
        w = le_gen_real_words(g);
        state = le_gen_state(w->call);
        start = gathered.n;
        if (state == LE_GEN_SUSPENDED || state == LE_GEN_HANDED_OFF) {
            le_gen_frames_end(w, false);
            le_gen_refs(w, ref_gather);
            if (!LE_HAS_FRAME_CLEARED_LAST_FIRST)
                /* popped below in the order CPython's frame clear lets
                   go of them: first to last */
                for (i = 0; start + i < gathered.n - 1 - i; i++) {
                    PyObject *o = gathered.items[start + i];
                    gathered.items[start + i] =
                        gathered.items[gathered.n - 1 - i];
                    gathered.items[gathered.n - 1 - i] = o;
                }
        }
        else if (state == LE_GEN_CREATED)
            le_gen_unstarted_frame_drop(w);
        w->call = LE_GEN_FINISHED_STUB(kind);
        if (w->stack != le_gen_no_stack)
            le_gen_stack_free(w->stack);
        w->stack = le_gen_no_stack;
#if LE_HAS_INTERPRETER_FRAME
        if (gen->gi_frame_state != FRAME_CREATED)
            le_gen_frame_set_depth(gen_frame(g), 0);
        /* CPython's from here: off the marker */
        if (marker_of(g) == markers[1])
            adopted_forget(g);
        LE_FRAME_PLACE(gen_frame(g)) =
            _PyCode_CODE(code_of(g)) + LE_HAS_FRAME_INSTR_PTR;
#else
        if (gen->gi_frame->f_lasti != -1)
            le_frame_set_stack_depth(gen->gi_frame, 0);
        marker_clear(g);
#endif
        /* last in, first out: a drop may free another paused one */
        for (i = gathered.n; i > start;) {
            uintptr_t o = (uintptr_t)gathered.items[--i];
            gathered.n = i;
            if (o & LE_COMPACT_TAG)
                Le_DECREF(o);
            else
                Py_DECREF((PyObject *)o);
        }
    }
    PyObject_GC_Track(g);
    cpython[kind].dealloc(g);
}

static void
gen_finalize(PyObject *g)
{
    if (!le_gen_is_ours(g)) {
        cpython[kind_of_type(Py_TYPE(g))].finalize(g);
        return;
    }
    le_gen_finalize(g);
}

/* the async generator's */
static PyObject *
agen_anext(PyObject *g)
{
    if (!agen_ours(g))
        return cpython[LE_GEN_ASYNC].anext(g);
    return le_agen_anext(g);
}

static PyObject *
agen_asend(PyObject *g, PyObject *v)
{
    if (!agen_ours(g))
        return cpython[LE_GEN_ASYNC].asend(g, v);
    return le_agen_asend(g, v);
}

static PyObject *
agen_athrow_tuple(PyObject *g, PyObject *args)
{
    if (!agen_ours(g))
        return cpython[LE_GEN_ASYNC].athrow(g, args);
    return le_agen_athrow(g, args);
}

static PyObject *
agen_athrow_fast(PyObject *g, PyObject *const *args, Py_ssize_t nargs)
{
    PyObject *tuple, *r;
    if (!agen_ours(g))
        return (
            (_PyCFunctionFast)(void (*)(void))cpython[LE_GEN_ASYNC].athrow)(
            g, args, nargs);
    tuple = PyTuple_New(nargs);
    if (tuple == NULL)
        return NULL;
    while (nargs-- > 0) {
        Py_INCREF(args[nargs]);
        PyTuple_SET_ITEM(tuple, nargs, args[nargs]);
    }
    r = le_agen_athrow(g, tuple);
    Py_DECREF(tuple);
    return r;
}

static PyObject *
agen_aclose(PyObject *g, PyObject *unused)
{
    if (!agen_ours(g))
        return cpython[LE_GEN_ASYNC].aclose(g, unused);
    return le_agen_aclose(g);
}

/* the coroutine wrapper's (coro.__await__()), each its coroutine's */
static PyObject *
wrapper_iternext(PyObject *cw)
{
    if (!le_gen_is_ours(CW(cw)))
        return cpython[WRAPPER].iternext(cw);
    return iternext_of(CW(cw));
}

static PyObject *
wrapper_send(PyObject *cw, PyObject *v)
{
    PyObject *out;
    if (!le_gen_is_ours(CW(cw)))
        return cpython[WRAPPER].send(cw, v);
    le_send_t r = real_step(CW(cw), v, &out);
    return method_result(r, out);
}

static PyObject *
wrapper_throw_fast(PyObject *cw, PyObject *const *args, Py_ssize_t nargs)
{
    if (!le_gen_is_ours(CW(cw)))
        return ((_PyCFunctionFast)(void (*)(void))cpython[WRAPPER].throw_)(
            cw, args, nargs);
    return throw_of(CW(cw), args, nargs);
}

static PyObject *
wrapper_throw_tuple(PyObject *cw, PyObject *args)
{
    if (!le_gen_is_ours(CW(cw)))
        return cpython[WRAPPER].throw_(cw, args);
    return throw_of(CW(cw), &PyTuple_GET_ITEM(args, 0),
                    PyTuple_GET_SIZE(args));
}

static PyObject *
wrapper_close(PyObject *cw, PyObject *unused)
{
    if (!le_gen_is_ours(CW(cw)))
        return cpython[WRAPPER].close(cw, unused);
    return le_gen_close(CW(cw), le_gen_real_words(CW(cw)));
}

/*** Replacing them ***/

static PyMethodDef method_defs[LE_GEN_KINDS + 1][4];
static PyGetSetDef frame_getsets[LE_GEN_KINDS], awaited_getsets[LE_GEN_KINDS];

/* the C function of 'tp''s method 'name' replaced by 'fast' or 'tuple',
   as its flags take its arguments; CPython's, or NULL with an exception */
static PyCFunction
method_swap(PyTypeObject *tp, const char *name, PyCFunction fast,
            PyCFunction tuple, PyMethodDef *ours, int *flags)
{
    PyObject *descr = PyDict_GetItemString(le_type_dict(tp), name);
    PyMethodDef *cpython_def;
    PyCFunction ours_fn;
    int f;
    if (descr == NULL || Py_TYPE(descr) != &PyMethodDescr_Type) {
        PyErr_Format(PyExc_SystemError, "lejit: no method %s.%s", tp->tp_name,
                     name);
        return NULL;
    }
    f = ((PyMethodDescrObject *)descr)->d_method->ml_flags;
    if (flags != NULL)
        *flags = f;
    /* METH_O, METH_NOARGS and METH_VARARGS are all called (self, arg) */
    ours_fn = (f & METH_FASTCALL) ? fast : tuple;
    cpython_def = ours_fn == NULL || (f & METH_KEYWORDS)
                      ? NULL
                      : le_method_replace(tp, name, f, ours_fn, ours);
    if (cpython_def == NULL) {
        PyErr_Format(PyExc_SystemError,
                     "lejit: method %s.%s takes its arguments unlike LeJIT's",
                     tp->tp_name, name);
        return NULL;
    }
    return cpython_def->ml_meth;
}

/* the function a slot wrapper ('__next__', '__anext__') of 'tp' calls
   replaced by 'ours', as its slot is */
static int
wrapper_swap(PyTypeObject *tp, const char *name, void *ours)
{
    PyObject *descr = PyDict_GetItemString(le_type_dict(tp), name);
    if (descr == NULL || Py_TYPE(descr) != &PyWrapperDescr_Type) {
        PyErr_Format(PyExc_SystemError, "lejit: no slot wrapper %s.%s",
                     tp->tp_name, name);
        return -1;
    }
    ((PyWrapperDescrObject *)descr)->d_wrapped = ours;
    return 0;
}

/* the coroutine wrapper's type, from a coroutine's __await__() */
static PyTypeObject *
wrapper_type(void)
{
    PyObject *globals = PyDict_New(), *coro = NULL, *wrapper = NULL, *r;
    PyTypeObject *tp = NULL;
    if (globals == NULL)
        return NULL;
    if (PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins()) <
        0)
        goto done;
    r = PyRun_String("async def f(): pass\n", Py_file_input, globals, globals);
    if (r == NULL)
        goto done;
    Py_DECREF(r);
    coro = PyObject_CallObject(PyDict_GetItemString(globals, "f"), NULL);
    if (coro == NULL)
        goto done;
    wrapper = PyObject_CallMethod(coro, "__await__", NULL);
    if (wrapper != NULL)
        tp = Py_TYPE(wrapper);
    r = PyObject_CallMethod(coro, "close", NULL);
    Py_XDECREF(r);
done:
    Py_XDECREF(wrapper);
    Py_XDECREF(coro);
    /* f and its globals hold each other: cleared, so neither is left to
       the user's next gc.collect() */
    PyDict_Clear(globals);
    Py_DECREF(globals);
    return tp;
}

#define SLOT_SWAP(k, field, slot, ours) \
    (cpython[k].field = (slot), (slot) = (ours))

DEFINEFN int
le_gen_types_init(void)
{
    static const char *const frame_names[LE_GEN_KINDS] = {
        "gi_frame", "cr_frame", "ag_frame"};
    static const char *const awaited_names[LE_GEN_KINDS] = {
        "gi_yieldfrom", "cr_await", "ag_await"};
    PyTypeObject *types[LE_GEN_KINDS] = {&PyGen_Type, &PyCoro_Type,
                                         &PyAsyncGen_Type};
    PyTypeObject *tp;
    PyGetSetDef *cpython_get;
    int k;
#if LE_HAS_INTERPRETER_FRAME
    marker_init();
#endif
    for (k = 0; k < LE_GEN_KINDS; k++) {
        tp = cpython[k].tp = types[k];
        SLOT_SWAP(k, dealloc, tp->tp_dealloc, gen_dealloc);
        SLOT_SWAP(k, traverse, tp->tp_traverse, gen_traverse);
        SLOT_SWAP(k, finalize, tp->tp_finalize, gen_finalize);
#if LE_HAS_ITER_SEND
        /* an async generator has none */
        if (tp->tp_as_async->am_send != NULL)
            SLOT_SWAP(k, am_send, tp->tp_as_async->am_send, gen_am_send);
#endif
        frame_getsets[k].get = gen_get_frame;
        cpython_get = le_getset_replace(tp, frame_names[k], &frame_getsets[k]);
        if (cpython_get == NULL) {
            PyErr_Format(PyExc_SystemError, "lejit: no %s", frame_names[k]);
            return -1;
        }
        cpython[k].frame = cpython_get->get;
        awaited_getsets[k].get = gen_get_awaited;
        cpython_get =
            le_getset_replace(tp, awaited_names[k], &awaited_getsets[k]);
        if (cpython_get == NULL) {
            PyErr_Format(PyExc_SystemError, "lejit: no %s", awaited_names[k]);
            return -1;
        }
        cpython[k].awaited = cpython_get->get;
        if (k == LE_GEN_ASYNC)
            continue;
        if ((cpython[k].send = method_swap(tp, "send", NULL, gen_send,
                                           &method_defs[k][0], NULL)) ==
                NULL ||
            (cpython[k].throw_ = method_swap(
                 tp, "throw", (PyCFunction)(void (*)(void))gen_throw_fast,
                 gen_throw_tuple, &method_defs[k][1],
                 &cpython[k].throw_flags)) == NULL ||
            (cpython[k].close = method_swap(tp, "close", NULL, gen_close,
                                            &method_defs[k][2], NULL)) == NULL)
            return -1;
    }
    tp = &PyGen_Type;
    SLOT_SWAP(LE_GEN_GENERATOR, iternext, tp->tp_iternext, gen_iternext);
    if (wrapper_swap(tp, "__next__", (void *)gen_iternext) < 0)
        return -1;
    tp = &PyAsyncGen_Type;
    SLOT_SWAP(LE_GEN_ASYNC, anext, tp->tp_as_async->am_anext, agen_anext);
    if (wrapper_swap(tp, "__anext__", (void *)agen_anext) < 0 ||
        (cpython[LE_GEN_ASYNC].asend =
             method_swap(tp, "asend", NULL, agen_asend,
                         &method_defs[LE_GEN_ASYNC][0], NULL)) == NULL ||
        (cpython[LE_GEN_ASYNC].athrow = method_swap(
             tp, "athrow", (PyCFunction)(void (*)(void))agen_athrow_fast,
             agen_athrow_tuple, &method_defs[LE_GEN_ASYNC][1],
             &cpython[LE_GEN_ASYNC].athrow_flags)) == NULL ||
        (cpython[LE_GEN_ASYNC].aclose =
             method_swap(tp, "aclose", NULL, agen_aclose,
                         &method_defs[LE_GEN_ASYNC][2], NULL)) == NULL)
        return -1;
    tp = cpython[WRAPPER].tp = wrapper_type();
    if (tp == NULL)
        return -1;
    SLOT_SWAP(WRAPPER, iternext, tp->tp_iternext, wrapper_iternext);
    if (wrapper_swap(tp, "__next__", (void *)wrapper_iternext) < 0 ||
        (cpython[WRAPPER].send =
             method_swap(tp, "send", NULL, wrapper_send,
                         &method_defs[WRAPPER][0], NULL)) == NULL ||
        (cpython[WRAPPER].throw_ = method_swap(
             tp, "throw", (PyCFunction)(void (*)(void))wrapper_throw_fast,
             wrapper_throw_tuple, &method_defs[WRAPPER][1],
             &cpython[WRAPPER].throw_flags)) == NULL ||
        (cpython[WRAPPER].close =
             method_swap(tp, "close", NULL, wrapper_close,
                         &method_defs[WRAPPER][2], NULL)) == NULL)
        return -1;
    return le_agen_types_init();
}
