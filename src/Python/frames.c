/*
 * Makes compiled frames visible to Python. Each call from compiled code
 * that can run Python, walk or collect has a record (frames.h:
 * le_call_record_t), found from its return address, with the frames it is
 * in shaped as CPython's: their code, place and where each value is (a
 * stack slot, a constant, a virtual value's parts; at a call that can run
 * Python none is only in a register). The machine stack is walked from the
 * thread's current_frame by the frame base above each return address
 * ("Walks"). sys._getframe is replaced by le_getframe, which counts
 * compiled frames and emulates them. Each run of compiled code from C has
 * a record on LeCode_Run's C stack (FrameRuntime), which its entry glue
 * keeps, found from the thread's chain of entry glues (entry_at). A
 * compiled frame's frame object is a snapshot (emulate_frame): its code,
 * place and function, and a note of the frame it stands for, through
 * which its locals are read and its f_back found while that frame runs,
 * and a write hands the frame to ceval; once the call has ended it has no
 * locals. The first its own code asks for (sys._getframe, a traceback
 * entry) is held by the compiled frame and given again to its later
 * requests and to outside ones (pycheader.h:INDEX_LOC_FRAME); a
 * generator's body keeps its own across its yields (body_frame_kept).
 * Others are made for each request. A frame on its way
 * out of a return makes its
 * calls with no record, so they don't see it. Code naming locals, vars,
 * dir, eval or exec is not compiled; reached by another name, they run
 * with the frame emulated and current (cimpl_with_frame). Every read of a
 * running frame's locals (f_locals, those builtins, gc.get_referents)
 * reads them through a shadow (shadow_begin), or into a snapshot from its
 * frame's record (view_sync). A traceback entry's frame is a snapshot
 * with no locals (psyco_traceback_frame): while its frame runs (it
 * caught the exception) the note finds its locals and caller; once the
 * exception has left it, the next entry's frame is its f_back
 * (psyco_frame_link_callee, or psyco_traceback_left where the exception
 * leaves compiled code), and it has no locals. A
 * virtual list becomes real as it becomes a catching frame's local
 * (end_local_readable). Known gaps: virtual lists in other frames,
 * inlined frames' locals, a read from another thread or
 * from Python run outside a call that may run it (a finaliser), which
 * see the last written.
 * frame.f_back, frame.f_lineno, frame.f_lasti, frame.f_locals and
 * frame.clear are replaced in PyFrame_Type's dict: a real frame entered
 * through C from compiled code keeps the f_back ceval gave it, which the
 * evaluators put tstate->frame back to, and the getter gives the compiled
 * frames it skips (frame_get_back); a real frame LeCode_Run runs gets its
 * current line from LeJIT's chain (frame_get_lineno). C code reading f_back,
 * f_lasti or f_localsplus itself bypasses the getters: _warnings.warn runs
 * with every frame linked and placed (le_warn), a warning C raises is
 * given its place when shown (le_showwarnmsg), gc.get_referents runs with
 * its frames' locals written (le_get_referents); other such C code
 * (PyEval_GetFrame, a freshly imported _warnings, a C extension's
 * PyFrame_FastToLocals) still skips compiled frames, and reads the locals
 * last written.
 * When tracing starts, a compiled frame goes on in ceval
 * (le_handoff_returned), in its frame object if it has one;
 * pvisitframes then
 * hides its compiled record, since the real frame now stands for it. A real
 * frame LeCode_Run runs is marked resumed instead: its locals and line are
 * then ceval's, and a trace function's f_locals must not hand ceval the locals
 * compiled code had at the call, which PyFrame_LocalsToFast would write back.
 */
#include "frames.h"
#include "../generators.h"
#include "pyruntime.h"
#include "../eval_hook.h"
#include "../Objects/pfuncobject.h"
#include "../Objects/pobject.h"
#include "../Objects/ptypeobject.h"
#include "../compact.h"
#include "../codemanager.h"
#include "../vcompiler.h"
#include "pyver.h"
#include "pycheader.h"
#include "pycinternal.h"
/* le_frame_t and its accessors */
#include "../mechanisms/frames.h"
/* le_recursion_suspend and le_recursion_resume */
#include "../codegen.h"
#include "../mechanisms/tracing.h"
#include "pycompiler.h"
#include "../bytecode.h"
#include "../mergepoints.h"
#include "../dispatcher.h"

PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyObject *);
#include "../processor.h"
#include "../mechanisms/recursion.h"
#include "../segments.h"
#include "settings.h"
#include "../initialize.h"
#include "../returns.h"
#include "../generators.h"
#include "genreal.h"
#include "frameproxy.h"
#include "pbltinmodule.h"
#include "../psyfunc.h"
#include "../Objects/ptupleobject.h"
/* dlsym */
#include <dlfcn.h>
#include <ipatch.h>

/***************************************************************/
/*** Reading records (frames.h:le_call_record_t)               ***/

/* Thawing decompresses a record's whole state, and a walk reads the same
   le_frame_records again and again (each level's globals, function, place and
   locals): the thawed states of recent le_frame_records are kept, each until
   its set's least recently used way is wanted while no reader holds it, or the
   code collection runs (le_record_thaws_forget). The set is picked by a
   multiplicative hash of the whole address, as records often lie a page apart
   in their code buffers. Which words of a frame a record's values are in
   depends on the record alone, so their list (record_words) is kept with
   its thawed state: the collector traverses paused generators over and
   over. */
#define THAW_SET_BITS 7
#define THAW_WAYS 2

/* the words of a record's values (record_collect_all): each by its offset
   from the record's data (le_record_data), once, owned if any level says
   so */
typedef struct {
    int off;
    char form, owned;
} rec_word_t;
typedef struct {
    rec_word_t *v;
    int n, size;
    bool failed; /* out of memory: some are missing */
} rec_words_t;

typedef struct {
    le_call_record_t *r; /* NULL once its code is freed */
    vinfo_array_t *a;
    int users;
    bool listed; /* 'words' holds the record's words */
    rec_words_t words;
} thaw_t;
/* each set's ways, most recently used first */
static thaw_t thaws[1 << THAW_SET_BITS][THAW_WAYS];

static thaw_t *
thaw_set(le_call_record_t *r)
{
    return thaws[((uint64_t)(uintptr_t)r * 0x9E3779B97F4A7C15ull) >>
                 (64 - THAW_SET_BITS)];
}

static vinfo_array_t *
thaw_to_front(thaw_t *set, int way)
{
    thaw_t used = set[way];
    memmove(set + 1, set, way * sizeof(thaw_t));
    set[0] = used;
    return used.a;
}

/* the way 't' no longer holds a thawed state */
static void
thaw_drop(thaw_t *t)
{
    array_delete(t->a, NULL);
    t->a = NULL;
    PyMem_Free(t->words.v);
    memset(&t->words, 0, sizeof(t->words));
    t->listed = false;
}

DEFINEFN vinfo_array_t *
le_record_thaw(le_call_record_t *r)
{
    thaw_t *set = thaw_set(r);
    int way;
    for (way = 0; way < THAW_WAYS; way++) {
        if (set[way].r == r && set[way].a != NULL) {
            set[way].users++;
            return thaw_to_front(set, way);
        }
    }
    way = THAW_WAYS - 1;
    while (way >= 0 && set[way].users > 0) way--;
    if (way < 0)
        return psyco_thaw(r->frozen);
    if (set[way].a != NULL)
        thaw_drop(&set[way]);
    set[way].r = r;
    set[way].a = psyco_thaw(r->frozen);
    set[way].users = 1;
    return thaw_to_front(set, way);
}

DEFINEFN void
le_record_thaw_done(le_call_record_t *r, vinfo_array_t *a)
{
    thaw_t *set = thaw_set(r);
    int way;
    for (way = 0; way < THAW_WAYS; way++) {
        if (set[way].a == a) {
            if (--set[way].users == 0 && set[way].r == NULL)
                thaw_drop(&set[way]);
            return;
        }
    }
    array_delete(a, NULL);
}

DEFINEFN void
le_record_thaws_forget(void)
{
    thaw_t *t = &thaws[0][0];
    thaw_t *end = t + sizeof(thaws) / sizeof(thaw_t);
    for (; t < end; t++) {
        t->r = NULL;
        if (t->users == 0 && t->a != NULL)
            thaw_drop(t);
    }
}

DEFINEFN vinfo_t **
le_record_level_vlocals(le_call_record_t *r, vinfo_array_t *thawed, int level,
                        int *n)
{
    vinfo_t **items = thawed->items;
    int k, count = thawed->count;
    /* not by the slot, which holds the value a generator compiled into
       the loop yielded at level 0 (psyfunc.c:psyco_gen_inline_yield) */
    count -= r->callee + r->owned;
    for (k = 0; k < level; k++) {
        vinfo_array_t *a = items[INDEX_LOC_INLINING]->array;
        items = a->items + TOTAL_LOC_INLINE;
        count = a->count - TOTAL_LOC_INLINE;
    }
    *n = count;
    return items;
}

DEFINEFN PyObject *
le_record_callee(le_call_record_t *r, char *base)
{
    vinfo_array_t *a;
    PyObject *o;
    if (!r->callee)
        return NULL;
    a = le_record_thaw(r);
    o = le_record_value(r, a->items[a->count - 1 - r->owned], base);
    le_record_thaw_done(r, a);
    return o;
}

/* whether 'vi' can be read in a frame: each run-time part has a place,
   and each virtual one a compute function, at any depth */
static bool
record_readable(vinfo_t *vi)
{
    int i;
    if (vi == NULL)
        return true;
    switch (gettime(vi->source)) {
        case RunTime:
            return getstack(vi->source) != RUNTIME_STACK_NONE;
        case CompileTime:
            return true;
        default:
            if (VirtualTime_Get(vi->source)->direct_compute_fn == NULL)
                return false;
            for (i = 0; i < vi->array->count; i++)
                if (!record_readable(vi->array->items[i]))
                    return false;
            return true;
    }
}

/* the shared value in 'a', at any depth, whose identity word is at 'w' */
static vinfo_t *
shared_held(vinfo_array_t *a, char *data, le_compact_t **w, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i], *word, *found;
        if (vi == NULL || vi->array == NullArray)
            continue;
        word = PsycoInstance_SharedWord(vi);
        if (word != NULL && is_runtime(word->source) &&
            getstack(word->source) != RUNTIME_STACK_NONE &&
            (le_compact_t **)direct_read_vinfo(word, data) == w)
            return vi;
        if (depth < 32 &&
            (found = shared_held(vi->array, data, w, depth + 1)) != NULL)
            return found;
    }
    return NULL;
}

static int
handoff_add(const le_walk_t *w, bool for_tools);

/* the word whose value is being built (le_shared_elsewhere); whether a
   build fills words while the frames holding them wait in their calls;
   and whether the frame built is the innermost holder of every value it
   shares, its calls having returned (le_handoff_returned) */
static le_compact_t **shared_building = NULL;
static bool shared_waiting = false, shared_returned = false;

/* The innermost compiled frame of this thread holding the shared value
   whose word is at 'w' handed to ceval, to go on with the object the word
   holds, or will as that frame's hand-off builds it from its own fields,
   which have every write. Every frame outer than it waits in a call that
   passed the value on, and takes the word as that call returns. */
static void
shared_innermost_hand_off(le_compact_t **w)
{
    le_walk_t wk;
    bool more;
    for (more = le_walk_first(&wk, PyThreadState_Get(), le_thread_state_get());
         more; more = le_walk_next(&wk)) {
        vinfo_array_t *a;
        bool held;
        if (wk.rec == NULL || wk.level != wk.rec->count - 1)
            continue;
        a = le_record_thaw(wk.rec);
        held = shared_held(a, le_record_data(wk.rec, wk.base), w, 0) != NULL;
        le_record_thaw_done(wk.rec, a);
        if (held) {
            if (handoff_add(&wk, false) < 0)
                PyErr_Clear(); /* the frame goes on compiled */
            return;
        }
    }
}

/* each shared value in 'a', at any depth, whose word is empty: its
   innermost holder handed to ceval (shared_innermost_hand_off) */
static void
shared_words_hand_off(vinfo_array_t *a, char *data, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i], *word;
        if (vi == NULL || vi->array == NullArray)
            continue;
        word = PsycoInstance_SharedWord(vi);
        if (word != NULL && is_runtime(word->source) &&
            getstack(word->source) != RUNTIME_STACK_NONE) {
            le_compact_t **w = (le_compact_t **)direct_read_vinfo(word, data);
            if (*w == NULL)
                shared_innermost_hand_off(w);
        }
        if (depth < 32)
            shared_words_hand_off(vi->array, data, depth + 1);
    }
}

DEFINEFN bool
le_shared_elsewhere(void *word, vinfo_t *v, char *data, PyObject **out)
{
    le_compact_t **w = (le_compact_t **)word;
    le_walk_t wk;
    bool more;
    le_call_record_t *rh = NULL;
    vinfo_array_t *ah = NULL;
    vinfo_t *vh = NULL;
    char *dh = NULL;
    le_compact_t **was = shared_building;
    if (was == w || shared_returned)
        return false;
    for (more = le_walk_first(&wk, PyThreadState_Get(), le_thread_state_get());
         more; more = le_walk_next(&wk)) {
        if (wk.rec == NULL || wk.level != wk.rec->count - 1)
            continue;
        ah = le_record_thaw(wk.rec);
        dh = le_record_data(wk.rec, wk.base);
        if ((vh = shared_held(ah, dh, w, 0)) != NULL) {
            rh = wk.rec;
            break;
        }
        le_record_thaw_done(wk.rec, ah);
    }
    if (vh == NULL) {
        vh = v;
        dh = data;
    }
    shared_building = w;
    *out = VirtualTime_Get(vh->source)->direct_compute_fn(vh, dh);
    shared_building = was;
    if (rh != NULL)
        le_record_thaw_done(rh, ah);
    if (*out != NULL && *w != NULL && shared_waiting)
        shared_innermost_hand_off(w);
    return true;
}

DEFINEFN PyObject *
le_record_value(le_call_record_t *r, vinfo_t *vi, char *base)
{
    PyObject *t, *v, *tb, *o;
    if (vi == NULL || !record_readable(vi))
        return NULL;
    /* a constant or a run-time value is only read: nothing can fail */
    if (!is_virtualtime(vi->source))
        return direct_xobj_vinfo(vi, le_record_data(r, base));
    PyErr_Fetch(&t, &v, &tb);
    /* Psyco's: the object a frozen vinfo_t stands for in a frame's
       memory, built if it is virtual; 'x' as in Py_XINCREF, it may be
       NULL */
    o = direct_xobj_vinfo(vi, le_record_data(r, base));
    if (o == NULL)
        PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return o;
}

DEFINEFN PyObject *
le_record_local(le_call_record_t *r, int level, int i, char *base)
{
    vinfo_array_t *a = le_record_thaw(r);
    int n;
    vinfo_t **vl = le_record_level_vlocals(r, a, level, &n);
    PyObject *o = INDEX_LOC_LOCALS_PLUS + i < n
                      ? le_record_value(r, vl[INDEX_LOC_LOCALS_PLUS + i], base)
                      : NULL;
    le_record_thaw_done(r, a);
    return o;
}

DEFINEFN PyObject *
le_record_globals(le_call_record_t *r, int level, char *base)
{
    vinfo_array_t *a = le_record_thaw(r);
    int n;
    vinfo_t **vl = le_record_level_vlocals(r, a, level, &n);
    PyObject *o = le_record_value(r, vl[INDEX_LOC_GLOBALS], base);
    le_record_thaw_done(r, a);
    return o;
}

DEFINEFN PyObject *
le_record_function(le_call_record_t *r, int level, char *base)
{
    vinfo_array_t *a;
    vinfo_t **vl, **rec;
    PyObject *o = NULL;
    long f;
    int n;
    if (level >= r->count - 1)
        return NULL;
    a = le_record_thaw(r);
    vl = le_record_level_vlocals(r, a, level, &n);
    rec = vl[INDEX_LOC_INLINING]->array->items;
    f = CompileTime_Get(rec[LOC_INLINE_FUNC]->source)->value;
    if (f & 1) {
        vinfo_t **parent = le_record_level_vlocals(r, a, level + 1, &n);
        long i = f >> 17, j = (f >> 1) & 0xffff;
        vinfo_t *v = i < n ? parent[i] : NULL;
        if (v != NULL && j > 0)
            v = j <= v->array->count ? v->array->items[j - 1] : NULL;
        /* a function the compiler never made isn't made here */
        if (v != NULL && !is_virtualtime(v->source))
            o = le_record_value(r, v, base);
    }
    else if (f != 0) {
        o = (PyObject *)f;
        Py_INCREF(o);
    }
    le_record_thaw_done(r, a);
    return o;
}

/***************************************************************/
/*** Walks (frames.h:le_walk_t)                                ***/

#define GLUE_WORD(g, at) ((g)[(at) / (long)sizeof(long)])

/* the glue whose call returns to 'ret', -1 if none (processor.h:
   le_glue_returns) */
static int
glue_of(code_t *ret)
{
    int i;
    for (i = 0; i < 3; i++)
        if (ret == le_glue_returns[i])
            return i;
    return -1;
}

/* whether the return address at 'slot' is of a call with the frame base
   above it and the frame's record, or return address, above that */
static bool
compile_call(char **slot)
{
    int k;
    for (k = 0; k < LE_COMPILE_CALLS; k++)
        if ((code_t *)slot[0] == le_compile_returns[k])
            return true;
    return false;
}

/* at such a call, the return address of the call that returned, whose
   record is its frame's; NULL at the others */
static code_t *
returned_call(char **slot)
{
    return (code_t *)slot[0] == le_compile_returns[LE_COMPILE_SITE]
               ? (code_t *)slot[2]
               : NULL;
}

/* the record of the call whose return address is at 'slot': a call's,
   or at such a call, its frame's, NULL if it has none */
static le_call_record_t *
slot_call_record(char **slot)
{
    code_t *ret;
    if (compile_call(slot))
        return (ret = returned_call(slot)) != NULL
                   ? psyco_call_record_at(ret)
                   : (le_call_record_t *)slot[2];
    return psyco_call_record_at(le_handoff_original((code_t **)slot));
}

/* whether the machine frame of frame base 'base' is a generator's body on
   its tiny stack (generators.h:le_gen_top_t), not a coroutine's body run
   as a call */
static bool
on_tiny_stack(char *base)
{
    return ((le_gen_top_t *)base)->marker == le_gen_marker;
}

/* The return slot of the call that the frame whose call returns at
   'slot' is in: its frame base, where its own return address is; for a
   generator's body, whose frame base is on its tiny stack, the return
   address of the resume's call, on the thread's stack above the words
   the body's call pushed (le_call_record_t.body_above). A compile's glue
   keeps it, or the place of the frame base its call pushed, in the word
   below the stack pointer it goes back to (x64/iprocessor.c:
   write_stub_trampoline, write_return_site_glue). */
static char **
out_slot(char **slot)
{
    char **base = (char **)slot[1];
    le_call_record_t *r;
    char **above;
    if (base == NULL || !on_tiny_stack((char *)base))
        return base;
    if ((code_t *)slot[0] == le_compile_returns[LE_COMPILE_SITE]) {
        above = (char **)slot[3 + LE_XMM_SAVE_WORDS] - 1;
        r = psyco_call_record_at((code_t *)slot[2]);
    }
    else if (compile_call(slot))
        return (char **)slot[3];
    else {
        above = slot;
        r = slot_call_record(slot);
    }
    /* a C call with no record pushed the frame base alone */
    if (r == NULL)
        return above + 2;
#if ALL_CHECKS
    if (r->body_above == 0)
        psyco_fatal_msg("a generator's body's call has no count of its words");
#endif
    return above + 1 + r->body_above;
}

/* whether the run the glue at 'g' started has a real frame of its own,
   its chain frame: it keeps no function (Walks 8), and is no generator's
   step */
static bool
glue_framed(long *g)
{
    FrameRuntime *fr = (FrameRuntime *)GLUE_WORD(g, LE_GLUE_RUN_AT);
    return fr != NULL && !fr->step && GLUE_WORD(g, LE_GLUE_FUNC_AT) == 0;
}

/* the chain frame the glue at 'g' entered from, and whether the run it
   started was that frame's, ran compiled */
static le_frame_t *
glue_chain(long *g, bool *consumed)
{
    FrameRuntime *fr = (FrameRuntime *)GLUE_WORD(g, LE_GLUE_RUN_AT);
    le_frame_t *chain = (le_frame_t *)GLUE_WORD(g, LE_GLUE_CHAIN_AT);
    bool framed = glue_framed(g);
    *consumed = framed && !fr->resumed;
    if (fr == NULL)
        return chain;
    /* ceval ran the run's own frame on, and popped it */
    if (fr->popped)
        return NULL;
    return framed && fr->resumed ? le_frame_back(chain) : chain;
}

/* from compiled frames whose innermost return slot is 'slot' out, the
   glue that entered them; NULL if none (a walk from no known call) */
static long *
glue_out(char **slot)
{
    while (slot != NULL) {
        if (glue_of((code_t *)slot[0]) >= 0)
            return (long *)slot[1];
        slot = out_slot(slot);
    }
    return NULL;
}

enum { WALK_CHAIN, WALK_COMPILED, WALK_DONE };

/* whether chain frame 'f' stands for compiled frames the walk finds from
   current_frame: one linked into the chain for C that reads it */
static bool
chain_view(le_frame_t *f);

/* 'f', or the first frame out from it that has started */
static le_frame_t *
chain_complete(le_frame_t *f)
{
    while (f != NULL && !le_frame_complete(f)) f = le_frame_back(f);
    return f;
}

/* the chain part, up to the end the glue 'g' recorded, the next out from
   the compiled part 'cf' */
static void
walk_chain_glue(le_walk_t *w, le_frame_t *f, char **cf, long *g)
{
    bool consumed;
    w->chain_next = chain_complete(f);
    w->chain_end = g != NULL ? chain_complete(glue_chain(g, &consumed)) : NULL;
    w->cf_after = cf;
    w->state = WALK_CHAIN;
}

static void
walk_chain_from(le_walk_t *w, le_frame_t *f, char **cf)
{
    walk_chain_glue(w, f, cf, glue_out(cf));
}

/* the walk 'w' set to start, its first frame given by walk_step */
static void
walk_start(le_walk_t *w, PyThreadState *ts, le_thread_state *t)
{
    uintptr_t cf = t != NULL ? le_thread_walk_from(t) : 0;
    long *g = t != NULL && cf == t->current_frame ? (long *)t->entry : NULL;
    w->partial = w->lost = false;
    /* the glue the compiled part from current_frame is in: the newest that
       has run compiled code since it saved its current_frame */
    while (g != NULL && cf == (uintptr_t)GLUE_WORD(g, LE_GLUE_CF_AT))
        g = (long *)GLUE_WORD(g, LE_GLUE_ENTRY_AT);
    if (g == NULL && t != NULL && cf != t->current_frame)
        g = glue_out((char **)cf - 1);
    walk_chain_glue(w, le_frame_current(ts), cf != 0 ? (char **)cf - 1 : NULL,
                    g);
}

static bool
walk_step(le_walk_t *w);

DEFINEFN bool
le_walk_first(le_walk_t *w, PyThreadState *ts, le_thread_state *t)
{
    walk_start(w, ts, t);
    return le_walk_next(w);
}

/* gives the compiled frame whose return slot is 'slot', at its record's
   newest level, or goes on with the chain after the glue there */
static bool
walk_compiled_at(le_walk_t *w, char **slot)
{
    long *g;
    bool consumed;
    le_frame_t *chain;
    uintptr_t cf;
    if (glue_of((code_t *)slot[0]) < 0) {
        w->slot = slot;
        w->rec = slot_call_record(slot);
        w->base = slot[1];
        w->level = 0;
        w->state = WALK_COMPILED;
        /* no record, as at a compiler stub's call before its compile
           has made its frame's record (a respawn's replay, where Python
           run by a collection or a free can walk): the frame is passed
           over */
        if (w->rec == NULL || w->rec->count == 0)
            return walk_compiled_at(w, out_slot(slot));
        return true;
    }
    /* the glue: the chain again from its frame, the next compiled part
       from the current_frame it saved */
    g = (long *)slot[1];
    chain = glue_chain(g, &consumed);
    if (chain == NULL && w->partial) {
        w->lost = true;
        w->state = WALK_DONE;
        return false;
    }
    if (chain == NULL)
        chain = w->chain_next;
    else if (consumed)
        chain = le_frame_back(chain);
    cf = GLUE_WORD(g, LE_GLUE_CF_AT);
    walk_chain_from(w, chain, cf != 0 ? (char **)cf - 1 : NULL);
    return le_walk_next(w);
}

/* the frame given now: a run's own frame's glue and chain frame */
static void
walk_frame_found(le_walk_t *w)
{
    char **own = (char **)w->base;
    w->glue = NULL;
    w->frame = NULL;
    if (w->level == w->rec->count - 1 && glue_of((code_t *)own[0]) >= 0) {
        bool consumed;
        le_frame_t *chain;
        w->glue = (long *)own[1];
        chain = glue_chain(w->glue, &consumed);
        if (consumed)
            w->frame = chain;
    }
}

/* LeJIT's standins (ptypeobject.h) stand for no frame of CPython's:
   passed over */
DEFINEFN bool
le_walk_next(le_walk_t *w)
{
    while (walk_step(w))
        if (w->rec == NULL || !le_standin_code(w->rec->frame[w->level].f_code))
            return true;
    return false;
}

static bool
walk_step(le_walk_t *w)
{
    switch (w->state) {
        case WALK_CHAIN:
            if (w->chain_next != NULL && w->chain_next != w->chain_end &&
                !chain_view(w->chain_next)) {
                w->frame = w->chain_next;
                w->rec = NULL;
                w->glue = NULL;
                w->chain_next = chain_complete(le_frame_back(w->chain_next));
                return true;
            }
            if (w->cf_after == NULL) {
                w->state = WALK_DONE;
                return false;
            }
            if (!walk_compiled_at(w, w->cf_after))
                return false;
            if (w->state == WALK_COMPILED)
                walk_frame_found(w);
            return true;
        case WALK_COMPILED:
            if (w->level + 1 < w->rec->count) {
                w->level++;
                walk_frame_found(w);
                return true;
            }
            if (!walk_compiled_at(w, out_slot(w->slot)))
                return false;
            if (w->state == WALK_COMPILED)
                walk_frame_found(w);
            return true;
        default:
            return false;
    }
}

/* the return slot of the call the compiled machine frame whose frame
   base is 'base' is in now, found by the frame base rule from each
   thread's current_frame (Walks), and in *rec that call's record; NULL if
   it is in none */
static char **
base_call(char *base, le_call_record_t **rec)
{
    le_thread_state *t;
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t)) {
        uintptr_t cf = le_thread_walk_from(t);
        while (cf != 0) {
            char **slot = (char **)cf - 1;
            while (glue_of((code_t *)slot[0]) < 0 && slot[1] != NULL) {
                if (slot[1] == base) {
                    *rec = slot_call_record(slot);
                    return slot;
                }
                slot = out_slot(slot);
            }
            if (glue_of((code_t *)slot[0]) < 0)
                break;
            cf = GLUE_WORD((long *)slot[1], LE_GLUE_CF_AT);
        }
    }
    *rec = NULL;
    return NULL;
}

/* a walk from kept level 'kept' of the compiled machine frame whose frame
   base is 'base', as the walk from the thread's newest frame would give
   it and the frames after it; false if the frame is in no call */
static bool
walk_at(le_walk_t *w, char *base, int kept)
{
    le_call_record_t *r;
    char **slot = base_call(base, &r);
    if (slot == NULL || r == NULL || kept >= r->count)
        return false;
    w->slot = slot;
    w->rec = r;
    w->base = base;
    w->level = r->count - 1 - kept;
    w->chain_next = w->chain_end = NULL;
    w->cf_after = NULL;
    w->state = WALK_COMPILED;
    w->partial = true;
    w->lost = false;
    walk_frame_found(w);
    return true;
}

/***************************************************************/

DEFINEFN
int
psyco_call_lasti(PyCodeObject *co, int pos)
{
    le_code_t c = le_code(co);
    pos &= ~NEXT_INSTR_POP;
    if (pos < 0 || pos >= c.size)
        return -1;
    return le_instr(c, pos).next - LE_UNIT;
}

/* Read and written at every entry into compiled code, so kept in the
   static TLS block (initial-exec), read straight off %fs, not looked up
   through __tls_get_addr. Both take a few bytes of glibc's reserve for
   modules loaded later. */
#define LE_FAST_TLS __attribute__((tls_model("initial-exec")))

/* whether compiled code runs on this thread: a glue entered it from C */
static bool
compiled_here(void)
{
    return le_thread_state_get()->entry != 0;
}
/* this thread's first run started */
static _Thread_local char runs_started LE_FAST_TLS;

/* Runs found from the stack. Each glue that enters compiled code from C
   keeps, below its frame base (processor.h:LE_GLUE_*), its run, the
   thread's entry and current_frame from before it (threadstate.h): from
   the thread's entry, the innermost glue, the glues go out one by one.
   The innermost compiled frame of each is in a C call, whose return
   address is just below where the thread's current_frame (or the one the
   next glue in saved) says, unless that is still the one from before the
   glue: its code has made no such call. */
typedef struct {
    FrameRuntime *fr; /* NULL: a glue resuming a generator's body */
    long *call;       /* where the innermost compiled frame's C call's
                         return address is, or NULL */
    long *glue;       /* the glue's frame base */
} run_entry_t;

/* the entry of the glue whose frame base is 'g' (none if 0), with 'cf'
   the current_frame inside it; false if none */
static bool
entry_at(uintptr_t g, uintptr_t cf, run_entry_t *e)
{
    if (g == 0)
        return false;
    e->glue = (long *)g;
    e->fr = (FrameRuntime *)GLUE_WORD(e->glue, LE_GLUE_RUN_AT);
    e->call = cf == 0 || cf == (uintptr_t)GLUE_WORD(e->glue, LE_GLUE_CF_AT)
                  ? NULL
                  : (long *)cf - 1;
    return true;
}

/* the next entry out from 'e'; false if none */
static bool
entry_next(run_entry_t *e)
{
    return entry_at(GLUE_WORD(e->glue, LE_GLUE_ENTRY_AT),
                    GLUE_WORD(e->glue, LE_GLUE_CF_AT), e);
}

/* the innermost run's entry of thread 't'; false if none */
static bool
run_entry_first(le_thread_state *t, run_entry_t *e)
{
    if (!entry_at(t->entry, le_thread_walk_from(t), e))
        return false;
    while (e->fr == NULL)
        if (!entry_next(e))
            return false;
    return true;
}

/* the next run's entry out from 'e' */
static bool
run_entry_next(run_entry_t *e)
{
    return entry_next(e) && (e->fr != NULL || run_entry_next(e));
}

/* each run 'e.fr' on the stack of each thread 't' that ran compiled
   code */
#define FOR_EACH_RUN(t, e, found)                   \
    for (t = le_thread_state_next(NULL); t != NULL; \
         t = le_thread_state_next(t))               \
        for (found = run_entry_first(t, &e); found; found = run_entry_next(&e))

/* the real frame the run of entry 'e' runs, or NULL for a frameless
   run, whose function the glue keeps instead (Walks 8) */
static le_frame_t *
entry_frame(const run_entry_t *e)
{
    return glue_framed(e->glue)
               ? (le_frame_t *)GLUE_WORD(e->glue, LE_GLUE_CHAIN_AT)
               : NULL;
}

/* the function of the frameless run whose glue is 'g', or NULL */
static PyFunctionObject *
glue_function(long *g)
{
    return (PyFunctionObject *)GLUE_WORD(g, LE_GLUE_FUNC_AT);
}

/* the frame base of the own frame of the run of entry 'e', found from its
   innermost C call out by the frame base rule; NULL if its code is in
   no call */
static char *
entry_own_base(const run_entry_t *e)
{
    char **slot = (char **)e->call;
    while (slot != NULL) {
        if (glue_of((code_t *)slot[0]) >= 0)
            return (char *)slot;
        slot = out_slot(slot);
    }
    return NULL;
}

/* the same, kept by the run once found: a walk out through the run's
   frames only the first time */
static char *
own_base(const run_entry_t *e)
{
    if (e->fr->own_base == NULL)
        e->fr->own_base = entry_own_base(e);
    return e->fr->own_base;
}

/* whether the code of the run of entry 'e' is in a compiled callee or a
   frame inlined in its own frame, not its own frame's */
static bool
entry_own_busy(const run_entry_t *e)
{
    le_call_record_t *r;
    char **slot;
    if (e->call == NULL)
        return false;
    slot = (char **)e->call;
    if (slot[1] != entry_own_base(e))
        return true;
    r = slot_call_record(slot);
    return r != NULL && r->count > 1;
}

/* a run with no real frame of its own, not one whose frame ceval popped */
static bool
run_frameless(const run_entry_t *e)
{
    return entry_frame(e) == NULL && !e->fr->popped;
}

/* this thread's innermost run at 'f', in *e: its own run, or a frameless
   run entered while f was the current frame, which is inside it. False
   if none. */
static bool
run_at(le_frame_t *f, run_entry_t *e)
{
    bool found;
    for (found = run_entry_first(le_thread_state_get(), e); found;
         found = run_entry_next(e))
        if ((f != NULL && entry_frame(e) == f) ||
            (run_frameless(e) && e->fr->ts == PyThreadState_GET() &&
             (le_frame_t *)GLUE_WORD(e->glue, LE_GLUE_CHAIN_AT) == f))
            return true;
    return false;
}

static le_frame_t *
complete_frame(le_frame_t *f);

/* the innermost of the frameless runs entered while 'f' was the current
   frame, in *e; false if none */
static bool
frameless_at(le_frame_t *f, run_entry_t *e)
{
    return run_at(f, e) && run_frameless(e);
}

DEFINEFN void
psyco_frame_start_register(FrameRuntime *fr, PyThreadState *ts)
{
    fr->popped = 0;
    fr->resumed = 0;
    fr->ts = ts;
    fr->step = 0;
    fr->own_base = NULL;
    if (!runs_started) {
        runs_started = 1;
        le_signal_stack_init();
#if LE_STACK_SEGMENTS
        le_stack_init();
#endif
    }
}

#if LE_STACK_SEGMENTS
DEFINEFN long
psyco_direct_calls_size(const char *lo, const char *hi,
                        const le_direct_entry_t *e)
{
    run_entry_t r, next;
    bool found, more;
    long size = 0;
    bool spanned = false;
#define ON_STACK(p) \
    ((p) != NULL && (const char *)(p) >= lo && (const char *)(p) < hi)
    for (found = run_entry_first(le_thread_state_get(), &r);
         found && ON_STACK(r.glue); r = next, found = more) {
        bool inside = spanned;
        char *own;
        next = r;
        more = run_entry_next(&next);
        /* a run that le_call_as_direct entered: all from the run it was
           called from, whose own calls that leaves no need to count */
        while (ON_STACK(e) && (const char *)e < (const char *)r.glue)
            e = e->next;
        spanned = false;
        if (ON_STACK(e)) {
            if (!more || !ON_STACK(next.glue))
                size += (const char *)e - (const char *)r.glue;
            else if ((const char *)e < (const char *)next.glue) {
                size += (const char *)next.glue - (const char *)r.glue;
                spanned = true;
            }
        }
        /* a generator's step: its body is on a stack of its own */
        if (inside || r.fr->resumed || r.fr->step)
            continue;
        /* the compiled frames from the run's own frame in to the one in
           its C call */
        if ((own = entry_own_base(&r)) != NULL)
            size += own - (char *)r.call[1];
    }
    return size;
#undef ON_STACK
}
#endif

/* this thread's run whose own frame is the real frame 'f', in *e; false
   if none */
static bool
run_of_frame(le_frame_t *f, run_entry_t *e)
{
    bool found;
    if (f == NULL)
        return false;
    for (found = run_entry_first(le_thread_state_get(), e); found;
         found = run_entry_next(e))
        if (entry_frame(e) == f)
            return true;
    return false;
}

/* the glue whose entry counted the level the walk 'w' gives as its own,
   a run's own frame's, or NULL; where NULL, in '*step', the glue of a
   generator body's own level stepped from C (x64/iprocessor.c:
   write_gen_step_glue), whose step is a call and counts nothing
   (generators.c:step_c), else NULL */
static long *
counted_glue(const le_walk_t *w, long **step)
{
    char **own;
    *step = NULL;
    if (LE_WALK_RUN_OWN(w))
        return w->glue;
    if (w->rec == NULL || w->level != w->rec->count - 1)
        return NULL;
    if (!on_tiny_stack(w->base))
        return NULL;
    own = out_slot(w->slot);
    if (glue_of((code_t *)own[0]) >= 0)
        *step = (long *)own[1];
    return NULL;
}

DEFINEFN void
psyco_walked_forget(le_thread_state *t)
{
    if (t->walked_base == 0)
        return;
    *(uintptr_t *)t->walked_base = t->walked_words[0];
    t->walked_base = 0;
}

/* the thread whose remembered count le_walked_stub at 'at' is for */
static le_thread_state *
walked_owner(code_t **at)
{
    le_thread_state *t;
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t))
        if (t->walked_base == (uintptr_t)at)
            return t;
    psyco_fatal_msg("a remembered count's stub has no thread");
    return NULL;
}

DEFINEFN int
psyco_levels_uncounted_since(void)
{
    le_thread_state *t = le_thread_state_get();
    le_walk_t w;
    bool more, known, own = false;
    int n = 0, inner = -1;
    char *first = NULL;
    if (t->current_frame == t->counted_frame)
        return 0;
    known = t->walked_base != 0 && t->walked_entry == t->entry &&
            t->walked_counted == t->counted_frame;
    for (more = le_walk_first(&w, PyThreadState_GET(), t); more;
         more = le_walk_next(&w)) {
        long *g, *step;
        if (w.rec == NULL)
            continue;
        if (first == NULL)
            first = w.base;
        else if (inner < 0 && w.base != first)
            inner = n;
        if (known && w.level == 0 && (uintptr_t)w.base == t->walked_base &&
            ((uintptr_t *)w.base)[1] == t->walked_words[1]) {
            /* its levels, then those out from it, as last walked */
            if (w.base == first)
                inner = w.rec->count;
            n += w.rec->count + t->walked_outer;
            break;
        }
        g = counted_glue(&w, &step);
        if (g == NULL) {
            n++;
            if (step != NULL &&
                (uintptr_t)GLUE_WORD(step, LE_GLUE_CF_AT) == t->counted_frame)
                break;
        }
        else {
            if (w.base == first)
                own = true;
            if ((uintptr_t)GLUE_WORD(g, LE_GLUE_CF_AT) == t->counted_frame)
                break;
        }
    }
    /* the innermost frame is remembered where its levels are all counted
       and the walk went past it, until it returns: le_walked_stub stands
       in its return address, and forgets it. Not a generator's body's,
       whose frame base's words don't say which resume it runs in, nor one
       whose return address isn't a compiled call's (a hand-off's stub's
       or a glue's). */
    psyco_walked_forget(t);
    if (first != NULL && inner >= 0 && !own && !on_tiny_stack(first) &&
        psyco_call_record_at(*(code_t **)first) != NULL) {
        t->walked_base = (uintptr_t)first;
        t->walked_words[0] = ((uintptr_t *)first)[0];
        t->walked_words[1] = ((uintptr_t *)first)[1];
        t->walked_entry = t->entry;
        t->walked_counted = t->counted_frame;
        t->walked_outer = n - inner;
        *(code_t **)first = le_walked_stub;
    }
    return n;
}

static int
n_locals_plus(PyCodeObject *co)
{
    return le_code_nlocalsplus(co);
}

/* What psyco_frame_visit has found in one machine frame: each run-time
   word once, by where it is ('key': its address, or minus one less the
   register), owned if any record says so. */
typedef struct {
    long key;
    void *value;
    int form, owned;
} frame_value_t;
typedef struct {
    frame_value_t *v;
    int n, size;
    bool failed; /* out of memory: some are missing */
} frame_values_t;

static void
fv_add(frame_values_t *fv, long key, void *value, int form, int owned)
{
    int i;
    if (value == NULL)
        return;
    for (i = 0; i < fv->n; i++)
        if (fv->v[i].key == key) {
            fv->v[i].owned |= owned;
            return;
        }
    if (le_grow(&fv->v, &fv->size, fv->n + 1, 32, sizeof *fv->v) < 0) {
        fv->failed = true;
        return;
    }
    fv->v[fv->n].key = key;
    fv->v[fv->n].value = value;
    fv->v[fv->n].form = form;
    fv->v[fv->n++].owned = owned;
}

static void
words_add(rec_words_t *w, long off, int form, int owned)
{
    int i;
    for (i = 0; i < w->n; i++)
        if (w->v[i].off == off) {
            w->v[i].owned |= owned;
            return;
        }
    if (le_grow(&w->v, &w->size, w->n + 1, 32, sizeof *w->v) < 0) {
        w->failed = true;
        return;
    }
    w->v[w->n].off = (int)off;
    w->v[w->n].form = (char)form;
    w->v[w->n++].owned = (char)owned;
}

/* adds the words of 'vi' to 'w': a Python value's where 'object' or
   owned */
static void
record_collect(vinfo_t *vi, bool object, rec_words_t *w)
{
    int i;
    if (vi == NULL)
        return;
    switch (gettime(vi->source)) {
        case RunTime:
            /* a block's word outside a compact value: an id int's cell */
            if (getstack(vi->source) != RUNTIME_STACK_NONE &&
                (object || !(vi->source & RunTime_NoRef))) {
                words_add(w, getstack(vi->source),
                          Psyco_KnownType(vi) == &le_block_type
                              ? LE_FORM_COMPACT
                              : LE_FORM_REAL,
                          !(vi->source & RunTime_NoRef));
            }
            /* what the compiler knows it holds, as a tuple built of items
               it still owns until the tuple's last use */
            if (vi->array != NULL)
                for (i = 0; i < vi->array->count; i++)
                    record_collect(vi->array->items[i], false, w);
            return;
        case VirtualTime:
            if (vi->array == NULL)
                return;
            if (psyco_block_word(vi) != NULL) {
                /* a link or None's word NULL is None: nothing to add */
                vinfo_t *b = iCOMPACT_BLOCK < vi->array->count
                                 ? vi->array->items[iCOMPACT_BLOCK]
                                 : NULL;
                if (b != NULL && is_runtime(b->source) &&
                    getstack(b->source) != RUNTIME_STACK_NONE) {
                    words_add(w, getstack(b->source), LE_FORM_COMPACT,
                              !(b->source & RunTime_NoRef));
                }
                return;
            }
            for (i = 0; i < vi->array->count; i++)
                record_collect(vi->array->items[i], false, w);
            return;
        default:
            return;
    }
}

/* adds the words of every value of every level of the record 'r', thawed
   as 'a', to 'w': each level's locals, the compiler's own words between
   them and its value stack (only those it owns: the rest may be raw), and
   its value stack up to its first unset item */
static void
record_collect_all(le_call_record_t *r, vinfo_array_t *a, rec_words_t *w)
{
    int k, i;
    for (k = 0; k < r->count; k++) {
        PyCodeObject *co = le_record_code(r, k);
        int n, nl = le_code_nlocalsplus(co), stack_base;
        vinfo_t **vl = le_record_level_vlocals(r, a, k, &n);
        vl += INDEX_LOC_LOCALS_PLUS;
        n -= INDEX_LOC_LOCALS_PLUS;
        stack_base = n - co->co_stacksize;
        if (stack_base < nl)
            stack_base = nl;
        for (i = 0; i < n; i++) {
            if (i >= stack_base && vl[i] == NULL)
                break;
            record_collect(vl[i], i < nl || i >= stack_base, w);
        }
    }
}

/* the words of record 'r', kept with its thawed state; where that can't
   be kept, or some are missing for lack of memory, they are listed in
   'spare' instead, whose list the caller frees */
static const rec_words_t *
record_words(le_call_record_t *r, rec_words_t *spare)
{
    thaw_t *set = thaw_set(r);
    vinfo_array_t *a;
    rec_words_t *w = spare;
    int way;
    if (set[0].r == r && set[0].listed)
        return &set[0].words;
    for (way = 1; way < THAW_WAYS; way++)
        if (set[way].r == r && set[way].listed) {
            thaw_to_front(set, way);
            return &set[0].words;
        }
    a = le_record_thaw(r);
    /* le_record_thaw puts a state it keeps first */
    if (set[0].r == r && set[0].a == a && !set[0].listed)
        w = &set[0].words;
    record_collect_all(r, a, w);
    if (w != spare && w->failed) {
        *spare = *w;
        memset(w, 0, sizeof(*w));
        w = spare;
    }
    else if (w != spare)
        set[0].listed = true;
    le_record_thaw_done(r, a);
    return w;
}

/* adds every value of every level of the record 'r' of the machine frame
   whose frame base is 'base' to the empty 'fv' */
static void
record_values(le_call_record_t *r, char *base, frame_values_t *fv)
{
    char *data = le_record_data(r, base);
    rec_words_t spare = {NULL, 0, 0, false};
    const rec_words_t *w = record_words(r, &spare);
    int i;
    fv->failed = w->failed;
    /* each word is listed once */
    if (le_grow(&fv->v, &fv->size, w->n, 32, sizeof *fv->v) < 0)
        fv->failed = true;
    else
        for (i = 0; i < w->n; i++) {
            void *value = *(void **)(data + w->v[i].off);
            frame_value_t *out = &fv->v[fv->n];
            if (value == NULL)
                continue;
            out->key = (long)(data + w->v[i].off);
            out->value = value;
            out->form = w->v[i].form;
            out->owned = w->v[i].owned;
            fv->n++;
        }
    if (spare.v != NULL) /* most never use it */
        PyMem_Free(spare.v);
}

DEFINEFN int
psyco_frames_visit(le_frame_visit_t visit, void *arg)
{
    le_walk_t w;
    bool more;
    int r = 0;
    for (more = le_walk_first(&w, PyThreadState_Get(), le_thread_state_get());
         more && r == 0; more = le_walk_next(&w)) {
        frame_values_t fv = {NULL, 0, 0, false};
        int i;
        if (w.rec == NULL || w.level != 0)
            continue;
        record_values(w.rec, w.base, &fv);
        for (i = 0; i < fv.n && r == 0; i++)
            r = visit(fv.v[i].value, fv.v[i].form, fv.v[i].owned, arg);
        PyMem_Free(fv.v);
    }
    return r;
}

/* a generator's, coroutine's or async generator's body: its frame's
   caller is whoever resumed it, found when asked, none while paused */
static bool
is_body_code(PyCodeObject *co)
{
    return (co->co_flags &
            (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0;
}

#ifdef PyFrameLocalsProxy_Check
/* PEP 667's frame-locals proxy reads the live frame, so reading through it
   keeps nothing alive. A read through it (view_begin, view_end) writes
   the locals into the frame object's words as any read does, and the
   words are put back as they were when the outermost such read ends: the
   next read reads the compiled frame again. A word changed since, by a
   later write that isn't this read's, is left. A frame written through
   the proxy keeps its words (view_keep): they are then the frame's. */
typedef struct {
    PyFrameObject *frame;
    PyObject **before; /* the words before the first write, owned */
    PyObject **after;  /* those the last write left, borrowed */
    int n;
    bool kept;
} view_read_t;
static view_read_t *view_reads;
static int view_nreads, view_size, view_depth;

static void
view_begin(void)
{
    view_depth++;
}

static view_read_t *
view_read_of(PyFrameObject *f)
{
    int i;
    for (i = 0; i < view_nreads; i++)
        if (view_reads[i].frame == f)
            return &view_reads[i];
    return NULL;
}

/* f's words are about to be written by a read through the proxy: what
   they hold now is kept to be put back, if this read hasn't already */
static view_read_t *
view_save(PyFrameObject *f, int n)
{
    view_read_t *r;
    le_frame_t *frame = le_frame_of(f);
    int i;
    if (view_depth == 0)
        return NULL;
    if ((r = view_read_of(f)) != NULL)
        return r->kept ? NULL : r;
    if (view_nreads == view_size) {
        int size = view_size * 2 + 4;
        view_read_t *more =
            PyMem_Realloc(view_reads, size * sizeof(view_read_t));
        if (more == NULL)
            return NULL;
        view_reads = more;
        view_size = size;
    }
    r = &view_reads[view_nreads];
    r->before = PyMem_Malloc(2 * n * sizeof(PyObject *) + 1);
    if (r->before == NULL)
        return NULL;
    r->after = r->before + n;
    for (i = 0; i < n; i++) {
        r->before[i] = LE_FRAME_WORD(frame, i);
        Py_XINCREF(r->before[i]);
    }
    Py_INCREF(f);
    r->frame = f;
    r->n = n;
    r->kept = false;
    view_nreads++;
    return r;
}

/* the read through the proxy now running writes into f's locals */
static void
view_keep(PyFrameObject *f)
{
    view_read_t *r = view_read_of(f);
    if (r != NULL)
        r->kept = true;
}

static void
view_end(void)
{
    view_read_t *reads = view_reads;
    int i, k, n = view_nreads;
    if (--view_depth > 0)
        return;
    view_reads = NULL;
    view_nreads = view_size = 0;
    /* every word put back before any goes, as that may run Python */
    for (i = 0; i < n; i++) {
        view_read_t *r = &reads[i];
        le_frame_t *frame = le_frame_of(r->frame);
        if (r->kept)
            continue;
        for (k = 0; k < r->n; k++)
            if (LE_FRAME_WORD(frame, k) == r->after[k]) {
                PyObject *now = le_frame_word_take(frame, k);
                le_frame_word_put(frame, k, r->before[k]);
                r->before[k] = now;
            }
    }
    for (i = 0; i < n; i++) {
        for (k = 0; k < reads[i].n; k++) Py_XDECREF(reads[i].before[k]);
        PyMem_Free(reads[i].before);
        Py_DECREF(reads[i].frame);
    }
    PyMem_Free(reads);
}
#endif

/* slot i of code 'co' is for a cell or free variable only, which holds a
   cell once the frame has started (a local that is also a cell holds its
   value before MAKE_CELL); 'may': or for a local that is also a cell */
static bool
slot_is_cell(PyCodeObject *co, int i, bool may)
{
#if LE_HAS_CODE_LOCALSPLUS
    int kind = _PyLocals_GetKind(co->co_localspluskinds, i);
    return (kind & (CO_FAST_CELL | CO_FAST_FREE)) != 0 &&
           (may || !(kind & CO_FAST_LOCAL));
#else
    (void)may;
    return i >= le_code_nlocals(co);
#endif
}

/***************************************************************/
/* Frame reads give proxies (frameproxy.h). While a reader reads a local
   (read_value), direct_xobj_vinfo gives each virtual value as proxy_read
   says: a compact block as a proxy of it; a value whose built object can
   change (direct_hands_off) as a proxy of where the frame holds it; any
   other built as usual, its parts read the same way. 'reading' is the
   read under way: where the frame is, the record, level and machine
   frame it is read from, the local, and the path from it to the value
   being built (each part's index in its parent's array, the vinfo_ts in
   'stack'). 'root', where set, is built as a view, not given a proxy
   (le_proxy_place_value). */
typedef struct {
    le_proxy_place_t place;
    le_call_record_t *r;
    int level, local, depth;
    char *base, *data;
    vinfo_t *root;
    vinfo_t *stack[LE_PROXY_PATH + 1];
    signed char path[LE_PROXY_PATH];
} reading_t;
static reading_t reading;

static PyObject *
proxy_read(vinfo_t *vi, char *data)
{
    source_virtual_t *sv = VirtualTime_Get(vi->source);
    vinfo_t *word = psyco_block_word(vi);
    int depth = reading.depth, k;
    PyObject *o;
    if (data != reading.data) {
        /* another frame's values, built by code a read runs (a free's) */
        le_direct_reader = NULL;
        o = direct_xobj_vinfo(vi, data);
        le_direct_reader = proxy_read;
        return o;
    }
    if (word != NULL) {
        le_compact_t *c = (le_compact_t *)direct_read_vinfo(word, data);
        if (c == NULL) {
            /* a link or None's None */
            Py_INCREF(Py_None);
            return Py_None;
        }
        return le_proxy_block(&reading.place, c);
    }
    if (sv->direct_compute_fn == NULL)
        Py_FatalError("Psyco: value not directly computable");
    if (vi != reading.root && depth > 0 && depth <= LE_PROXY_PATH) {
        /* its place in the value being built */
        vinfo_t *parent = reading.stack[depth - 1];
        for (k = 0; k < parent->array->count; k++)
            if (parent->array->items[k] == vi)
                break;
        reading.path[depth - 1] = (signed char)(k < 128 ? k : -1);
    }
    if (vi != reading.root && sv->direct_hands_off && depth <= LE_PROXY_PATH &&
        (depth == 0 || reading.path[depth - 1] >= 0) &&
        memchr(reading.path, -1, depth) == NULL)
        return le_proxy_local(&reading.place, reading.local, reading.path,
                              depth, Psyco_KnownType(vi));
    if (depth <= LE_PROXY_PATH)
        reading.stack[depth] = vi;
    reading.depth = depth + 1;
    o = sv->direct_compute_fn(vi, data);
    reading.depth = depth;
    return o;
}

/* le_record_value for a reader: local 'local'
   of level 'level' of record 'r' of the machine frame whose frame base is
   'base', whose vinfo_t is 'vi', or, with 'depth' > 0, the part 'path'
   leads to from it, 'vi' its own: built as a view where it is the value of
   a proxy, its compact and changing parts given as proxies */
static PyObject *
read_value(le_call_record_t *r, int level, char *base, int local, vinfo_t *vi,
           const signed char *path, int depth)
{
    reading_t was = reading;
    PyObject *(*reader_was)(vinfo_t *, char *) = le_direct_reader, *o;
    reading.place.base = base;
    reading.place.kept = r->count - 1 - level;
    reading.place.co = le_record_code(r, level);
    if (on_tiny_stack(base)) {
        reading.place.ret = NULL;
        reading.place.words = ((le_gen_top_t *)base)->owner;
    }
    else {
        reading.place.ret = le_handoff_original((code_t **)base);
        reading.place.words = NULL;
    }
    reading.r = r;
    reading.level = level;
    reading.base = base;
    reading.data = le_record_data(r, base);
    reading.local = local;
    reading.depth = depth;
    reading.root = path != NULL ? vi : NULL;
    if (depth > 0)
        memcpy(reading.path, path, depth);
    le_direct_reader = proxy_read;
    o = le_record_value(r, vi, base);
    le_direct_reader = reader_was;
    reading = was;
    return o;
}

/* The locals of level 'level' of record 'r' of the machine frame whose
   frame base is 'base', for code 'co', as new references in
   values[n_locals_plus(co)], NULL where unknown (unbound, dead, or a
   virtual value not computable here); for a 'reader' (the frame object
   read) as read_value gives them. False if the record has no such
   level. */
static bool
record_locals(le_call_record_t *r, int level, char *base, PyCodeObject *co,
              PyObject **values, PyObject *reader)
{
    vinfo_array_t *a;
    vinfo_t **vl;
    int i, n, nv = n_locals_plus(co);
    if (level < 0 || level >= r->count || le_record_code(r, level) != co)
        return false;
    a = le_record_thaw(r);
    vl = le_record_level_vlocals(r, a, level, &n) + INDEX_LOC_LOCALS_PLUS;
    n -= INDEX_LOC_LOCALS_PLUS;
    for (i = 0; i < nv; i++) {
        values[i] = i >= n ? NULL
                    : reader != NULL
                        ? read_value(r, level, base, i, vl[i], NULL, 0)
                        : le_record_value(r, vl[i], base);
        if (values[i] != NULL && slot_is_cell(co, i, false) &&
            !PyCell_Check(values[i]))
            Py_CLEAR(values[i]);
    }
    le_record_thaw_done(r, a);
    return true;
}

/* f's locals now, 'values' (n_locals_plus of them, as record_locals
   gives them, references taken): NULL clears a local (unbound); an unknown
   cell or free variable is left as it is */
static void
locals_put(PyFrameObject *f, PyObject **values)
{
    le_frame_t *frame = le_frame_of(f);
    int i, n = n_locals_plus(le_pyframe_code(f));
#ifdef PyFrameLocalsProxy_Check
    view_read_t *r = view_save(f, n);
#endif
    for (i = 0; i < n; i++) {
        if (values[i] == NULL && i >= le_code_nlocals(le_pyframe_code(f)))
            continue;
        le_frame_word_set(frame, i, values[i]);
    }
#ifdef PyFrameLocalsProxy_Check
    if (r != NULL)
        for (i = 0; i < n; i++) r->after[i] = LE_FRAME_WORD(frame, i);
#endif
}

/* f's locals now, as kept level 'kept' (0 the machine frame, then each
   frame inlined in it) of the machine frame whose frame base is 'base',
   as the record of the call it is in says */
static bool
base_locals(char *base, int kept, PyCodeObject *co, PyObject **values,
            PyObject *reader)
{
    le_call_record_t *r;
    return base_call(base, &r) != NULL && r != NULL &&
           record_locals(r, r->count - 1 - kept, base, co, values, reader);
}

static void
locals_from_base(PyFrameObject *f, char *base, int kept)
{
    int n = n_locals_plus(le_pyframe_code(f));
    PyObject *small[32];
    PyObject **values;
    values = n <= 32 ? small : PyMem_Malloc(n * sizeof(PyObject *) + 1);
    if (values == NULL)
        return;
    if (base_locals(base, kept, le_pyframe_code(f), values, (PyObject *)f))
        locals_put(f, values);
    if (values != small)
        PyMem_Free(values);
}

/* A frame object whose compiled frame runs on keeps a note in its empty
   value stack: the note's kind (LOCALS_NOTE or FRAME_OBJ_NOTE) and its
   key. A frame whose code's value stack is smaller has no note. */
#define NOTE_KIND 0
#define NOTE_KEY 1
#define NOTE_WORDS 2

/* An emulated frame's locals are read from its compiled frame each time
   they are asked for (view_sync), not made with it: most emulated
   frames are walked over for their code and line. Its empty value stack
   holds LOCALS_NOTE and its key (visited_key) meanwhile. Once the
   compiled frame no longer runs (its code and key no longer in LeJIT's
   chain), the frame keeps what was read last. */
static char locals_note;
#define LOCALS_NOTE ((PyObject *)&locals_note)

/* one frame pvisitframes visits: a real frame of its own ('rec' NULL), a
   compiled frame ('frame' NULL: its code, globals, read by
   visited_globals, and place), or the real
   frame whose code LeCode_Run runs (its code, globals, frame and place);
   all borrowed. A real frame's object is 'object', or NULL if none is
   made yet (visited_object makes it). A compiled frame is level 'level'
   (0 the newest) of the record 'rec' of the call its machine frame, whose
   frame base is 'base', is in; a frameless run's own frame also names
   its run, by its glue's frame base. */
typedef struct {
    PyObject *code, *globals;
    le_frame_t *frame;
    PyFrameObject *object;
    le_call_record_t *rec;
    int level;
    char *base;
    long *run;
    int lasti;
} visited_frame_t;

/* the visited compiled frame's level among its machine frame's frame
   objects (frame_level_t): 0 the machine frame, then each frame inlined
   in it */
static int
visited_kept(const visited_frame_t *v)
{
    return v->rec->count - 1 - v->level;
}

static bool
on_tiny_stack(char *base);

/* the key of level 0 of the body whose frame base is 'base', on its tiny
   stack: its generator's words, which stay as the stack moves */
static long
body_key(char *base)
{
    return (long)((le_gen_top_t *)base)->owner << 3;
}

/* the visited compiled frame's key in its frame object's note, which no
   other frame visited then has: its run negated, or its frame base and
   kept level; in a generator's body, whose tiny stack may move, its
   generator's words for the base */
static long
visited_key(const visited_frame_t *v)
{
    if (v->run != NULL)
        return -(long)v->run;
    if (on_tiny_stack(v->base))
        return body_key(v->base) | visited_kept(v);
    return ((long)v->base << 3) | visited_kept(v);
}

static le_frame_rec_t *
rec_at(char *base);
static le_gen_words_t *
body_words(char *base);

static long
visited_first_key(const visited_frame_t *v);

/* the visited real frame's object (borrowed), made if it has none, or
   NULL */
static PyFrameObject *
visited_object(const visited_frame_t *v)
{
    return v->object != NULL ? v->object : le_frame_object(v->frame);
}

static PyObject *
pvisitframes(PyObject *(*callback)(const visited_frame_t *, void *),
             void *data);

/* a frame object with a LOCALS_NOTE, and the compiled frame it stands
   for once visit_noted finds it */
struct noted_s {
    PyFrameObject *frame;
    visited_frame_t found;
};

static PyObject *
visit_noted(const visited_frame_t *v, void *data)
{
    struct noted_s *n = (struct noted_s *)data;
    if (v->rec != NULL && v->code == (PyObject *)le_pyframe_code(n->frame) &&
        (visited_key(v) == (long)le_pyframe_stack(n->frame)[NOTE_KEY] ||
         visited_first_key(v) == (long)le_pyframe_stack(n->frame)[NOTE_KEY])) {
        n->found = *v;
        Py_INCREF(Py_True);
        return Py_True;
    }
    return NULL;
}

static bool
paused_visited(le_gen_words_t *w, PyCodeObject *co, visited_frame_t *v);
static le_gen_words_t *
first_words(char *first);

/* the compiled frame, running now, that the frame object 'f' with a
   LOCALS_NOTE stands for, in *found; false if none is */
static bool
noted_walked(PyFrameObject *f, visited_frame_t *found)
{
    struct noted_s n;
    PyObject *r;
    n.frame = f;
    r = pvisitframes(visit_noted, &n);
    if (r == NULL)
        return false;
    Py_DECREF(r);
    *found = n.found;
    return true;
}

/* the generator's words whose body, paused, the frame object 'f' with a
   LOCALS_NOTE stands for, its frame in *found; NULL if it stands for none */
static le_gen_words_t *
noted_paused(PyFrameObject *f, visited_frame_t *found)
{
    long key = (long)le_pyframe_stack(f)[NOTE_KEY];
    le_gen_words_t *w = (le_gen_words_t *)(key >> 3);
    if (key <= 0 || (key & 7) != 0)
        return NULL;
    if (paused_visited(w, le_pyframe_code(f), found))
        return w;
    /* made while the body ran as a call */
    w = first_words((char *)(key >> 3));
    return w != NULL && paused_visited(w, le_pyframe_code(f), found) ? w
                                                                     : NULL;
}

/* the compiled frame, running now or a generator's body paused, that the
   frame object 'f' with a LOCALS_NOTE stands for, in *found; false if
   none is */
static bool
noted_running(PyFrameObject *f, visited_frame_t *found)
{
    return noted_walked(f, found) || noted_paused(f, found) != NULL;
}

/* f's locals now, from the visited compiled frame 'v' */
static void
locals_from_visited(PyFrameObject *f, const visited_frame_t *v)
{
    int n = n_locals_plus(le_pyframe_code(f));
    PyObject *small[32];
    PyObject **values =
        n <= 32 ? small : PyMem_Malloc(n * sizeof(PyObject *) + 1);
    if (values == NULL)
        return;
    if (record_locals(v->rec, v->level, v->base, le_pyframe_code(f), values,
                      (PyObject *)f))
        locals_put(f, values);
    if (values != small)
        PyMem_Free(values);
}

/* 'f' is a snapshot with a LOCALS_NOTE (emulate_frame) */
static bool
is_noted(PyFrameObject *f)
{
    return !le_frame_is_executing(f) && le_frame_stack_empty(f) &&
           le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
           le_pyframe_stack(f)[NOTE_KIND] == LOCALS_NOTE;
}

/* 'f' no longer stands for a compiled frame: its LOCALS_NOTE goes */
static void
frame_unnote(PyFrameObject *f)
{
    if (le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
        le_pyframe_stack(f)[NOTE_KIND] == LOCALS_NOTE)
        le_pyframe_stack(f)[NOTE_KIND] = le_pyframe_stack(f)[NOTE_KEY] = NULL;
}

static bool
noted_follow(PyFrameObject *f);

struct kept_find_s {
    PyFrameObject *f;
    le_gen_words_t *w;
};

static void
kept_find(char *stack, void *arg)
{
    struct kept_find_s *kf = (struct kept_find_s *)arg;
    if (LE_GEN_TOP(stack)->frame == kf->f)
        kf->w = LE_GEN_TOP(stack)->owner;
}

/* the paused body whose generator keeps 'f' as its frame
   (body_frame_kept), in *found, for a frame with no room for a note;
   false if none does */
static bool
kept_paused(PyFrameObject *f, visited_frame_t *found)
{
    struct kept_find_s kf = {f, NULL};
    if (!is_body_code(le_pyframe_code(f)))
        return false;
    le_gen_stacks_each(kept_find, &kf);
    return kf.w != NULL && paused_visited(kf.w, le_pyframe_code(f), found);
}

static void
fill_noted_locals(PyFrameObject *f)
{
    visited_frame_t found;
    if (!is_noted(f)) {
        if (kept_paused(f, &found))
            locals_from_visited(f, &found);
        return;
    }
    if (noted_follow(f))
        return;
    if (!noted_running(f, &found)) {
        le_pyframe_stack(f)[NOTE_KIND] = le_pyframe_stack(f)[NOTE_KEY] = NULL;
        return;
    }
    locals_from_visited(f, &found);
}

#if LE_HAS_INTERPRETER_FRAME
/* a frame object owning its frame, placed at its first traceable
   instruction, as PyFrame_New's */
static PyFrameObject *
frame_object_of_call(PyCodeObject *co, PyFunctionObject *func)
{
    PyFrameObject *f = PyObject_GC_NewVar(
        PyFrameObject, &PyFrame_Type, co->co_nlocalsplus + co->co_stacksize);
    if (f == NULL)
        return NULL;
    /* every field before its frame is NULL or 0, but f_trace_lines: the
       first, f_back, holds the size PyObject_GC_NewVar wrote, as the frame
       object's header has none */
    memset((char *)f + sizeof(PyObject), 0,
           offsetof(PyFrameObject, _f_frame_data) - sizeof(PyObject));
    f->f_trace_lines = 1;
    f->f_frame = (le_frame_t *)f->_f_frame_data;
    le_frame_init(f->f_frame, co, func, co->_co_firsttraceable,
                  FRAME_OWNED_BY_FRAME_OBJECT);
    PyObject_GC_Track(f);
    return f;
}
#endif

#if ALL_CHECKS
long le_stat_frame_objects = 0;
#endif

/* A frame object made by PyFrame_New, linked to no frame: frame objects
   are not made in stack order. An exception pending, one a traceback entry
   is made for, is set aside, as a constructor that looks up the globals'
   __builtins__ takes it for a failed lookup; where PyFrame_New links the
   frame to the thread's current one, that is set aside too. */
static PyFrameObject *
frame_object_by_cpython(PyCodeObject *co, PyObject *globals)
{
    PyThreadState *ts = PyThreadState_GET();
    PyFrameObject *f;
    PyObject *t, *v, *tb;
#if !LE_HAS_INTERPRETER_FRAME
    le_frame_t *back = le_frame_current(ts);
    le_frame_set_current(ts, NULL);
#endif
    PyErr_Fetch(&t, &v, &tb);
    f = le_pyframe_new_by_cpython(ts, co, globals);
#if !LE_HAS_INTERPRETER_FRAME
    le_frame_set_current(ts, back);
#endif
    if (f == NULL) {
        Py_XDECREF(t);
        Py_XDECREF(v);
        Py_XDECREF(tb);
        return NULL;
    }
    PyErr_Restore(t, v, tb);
    return f;
}

static PyFrameObject *
le_pyframe_new(PyCodeObject *co, PyObject *globals, PyFunctionObject *func)
{
#if ALL_CHECKS
    le_stat_frame_objects++;
#endif
#if LE_HAS_INTERPRETER_FRAME
    if (func != NULL)
        return frame_object_of_call(co, func);
#else
    (void)func;
#endif
    return frame_object_by_cpython(co, globals);
}

DEFINEFN PyFrameObject *
psyco_build_pyframe(PyCodeObject *co, PyObject *globals,
                    PyFunctionObject *func)
{
    PyFrameObject *result = le_pyframe_new(co, globals, func);
    if (result == NULL)
        return NULL;
    le_frame_set_lasti(le_frame_of(result), -1);
    /* a frame reused from the code's free one may hold a note */
    if (co->co_stacksize > NOTE_KIND)
        le_pyframe_stack(result)[NOTE_KIND] = NULL;
    return result;
}

/* The record of a running compiled machine frame and the frames inlined
   in it, a level for each (0 the machine frame): made only for what has
   to outlive a request, the values written in a level (level_write) and
   the hand-off to ceval they cause, the frame objects ceval goes on with
   (resume_begin_at), and a coroutine of a body run as a call made
   real (coro_realise). Found by frame base (recs_by_base), or by a level's
   frame object (levels_by_frame), on the list of every record;
   a body's goes as the body ends (le_frame_body_ended), any other once
   empty (rec_tidy). A level's object finds its level through the note
   in its empty value stack. */
typedef struct {
    PyFrameObject *frame; /* the record's reference; NULL: none asked for */
    le_frame_rec_t *rec;
    int level;
    /* what Python wrote in the level's locals, NOT_WRITTEN where nothing
       was (level_write), n_locals_plus of its code; owned. NULL if none. */
    PyObject **written;
    /* the locals (the first 64) whose written value was built from the
       record as a proxy handed the frame off (le_proxy_place_value): it
       stands for that value wherever the frame holds it (handoff_values) */
    uint64_t read_built;
    /* the objects a gc lister built for the level's value stack, from the
       record of the call it waits in (virtual_holders_built), NULL where
       none was, the first 'nstack_built' items: each stands for that value
       wherever the frame holds it, as 'read_built' does. Owned, kept
       only with 'written'. */
    PyObject **stack_built;
    int nstack_built;
    /* the frame ceval runs the level in after a proxy's use handed it off
       (le_proxy_place_hand_off, which sets 'follow' to the frame's
       visited_key), while it runs (resume_locals to its return): the
       snapshots read before show its locals (noted_follow) */
    le_frame_t *running;
    long follow;
    /* the coroutine of a body started by its await, made when something
       could see it (psyco_coros_realise): the record's reference */
    PyObject *coro;
    /* ceval goes on with the frame (resume_begin_at): no longer read
       from the compiled frame, which only ends */
    int resumed;
    /* the level's code, where it has values written (level_write) */
    PyCodeObject *code;
    /* the next level in its bucket of levels_by_frame */
    void *same_frame;
} frame_level_t;

struct le_frame_rec_s {
    char *base; /* the machine frame's frame base */
    /* the glue of the frameless run whose own frame the machine frame is,
       or NULL */
    long *root;
    le_frame_rec_t *prev, *next;
    /* the next record in its bucket of recs_by_base */
    void *same_bucket;
    frame_level_t level[LE_INLINE_DEPTH + 1];
    /* taken (rec_take_ownership): no longer on the list, and only its
       frame objects that don't outlive the frame are left, to go
       (rec_release) */
    int taken;
    PyFrameObject *left[LE_INLINE_DEPTH + 1];
    /* the return address of the call the machine frame waits in, where a
       hand-off to ceval put le_handoff_stub in its place, or a paused
       generator's call address, where it put le_gen_handoff_stub; else
       NULL */
    code_t *handoff_ret;
    /* that hand-off is for a tool that was on, not for a write: with
       none on when the call returns, the frame goes on compiled */
    int for_tools;
    /* the machine frame is a generator's body, its frame base on its tiny
       stack (generators.h:le_gen_top_t) */
    int body;
    /* the frame base of a body run as a call (a coroutine started by its
       await), where a snapshot of it was made: the snapshot's key, which
       finds the body after it moves to a tiny stack (le_frame_moved), as
       the record moves with it; else NULL */
    char *first;
    /* that generator handed to ceval (gen_handoff_resumed): the real
       generator ceval runs, borrowed (it holds the tiny stack this record
       is found from), and whether ceval has its frame yet */
    PyObject *gen;
    int in_ceval;
    /* a paused body handed off at a yield ceval can't go on from: its
       next resume goes on in the code after the yield compiled again by a
       replay to it, which hands the body to ceval at the first
       instruction boundary where it can (dispatcher.c:
       le_return_site_enter) */
    int replay;
    /* the words of the compact block the generator was made real from
       while a step through them ran, which that step reads its outcome
       from once it returns (psyfunc.c:gen_resumed), or NULL */
    le_gen_words_t *step_words;
    /* the proxies naming the body (frameproxy.h:le_proxy_place_body) */
    int proxies;
#if LE_HAS_INTERPRETER_FRAME
    /* where ceval left the frame paused, which publish covers with its
       marker until the next resume */
    _Py_CODEUNIT *place;
#endif
};

/* every record, for frame objects with no note and for the gc functions */
DEFINEVAR le_frame_rec_t *le_frame_records = NULL;
/* records let go, kept for the next (most are made and freed again
   soon), linked by 'next' */
#define RECS_SPARE_MAX 16
static le_frame_rec_t *recs_spare = NULL;
static int nrecs_spare = 0;

/* in a frame object's empty value stack while it is a running frame's,
   with its level (frame_level_t) after it */
static char frame_obj_note;
#define FRAME_OBJ_NOTE ((PyObject *)&frame_obj_note)

/* An index of entries by a pointer they hold, chained in buckets through
   a link in each entry: at least as many buckets as entries, a power of
   2. Many entries cost nothing per lookup (a paused body handed off keeps
   a record, and thousands may wait for the collector). */
typedef struct {
    void **bucket;
    size_t size, n;
    size_t key_at, link_at; /* where an entry holds its key and its link */
} ptr_index_t;

#define INDEX_KEY(ix, e) (*(void **)((char *)(e) + (ix)->key_at))
#define INDEX_LINK(ix, e) (*(void **)((char *)(e) + (ix)->link_at))

static void **
index_bucket(ptr_index_t *ix, void *key)
{
    return &ix->bucket[((uintptr_t)key >> 4) * 0x9E3779B97F4A7C15u >> 17 &
                       (ix->size - 1)];
}

/* 'e' goes in; false if there is no memory for the buckets */
static bool
index_add(ptr_index_t *ix, void *e)
{
    void **b;
    if (ix->n >= ix->size) {
        size_t i, was = ix->size, size = was ? 2 * was : 64;
        void **old = ix->bucket, *o, *next;
        void **table = PyMem_Calloc(size, sizeof(void *));
        if (table == NULL) {
            if (old == NULL)
                return false;
        }
        else {
            ix->bucket = table;
            ix->size = size;
            for (i = 0; i < was; i++)
                for (o = old[i]; o != NULL; o = next) {
                    next = INDEX_LINK(ix, o);
                    b = index_bucket(ix, INDEX_KEY(ix, o));
                    INDEX_LINK(ix, o) = *b;
                    *b = o;
                }
            PyMem_Free(old);
        }
    }
    b = index_bucket(ix, INDEX_KEY(ix, e));
    INDEX_LINK(ix, e) = *b;
    *b = e;
    ix->n++;
    return true;
}

/* 'e' goes out, if it is in */
static void
index_remove(ptr_index_t *ix, void *e)
{
    void **b;
    if (ix->n == 0)
        return;
    for (b = index_bucket(ix, INDEX_KEY(ix, e)); *b != NULL;
         b = &INDEX_LINK(ix, *b))
        if (*b == e) {
            *b = INDEX_LINK(ix, e);
            ix->n--;
            return;
        }
}

/* the newest entry of key 'key' after 'e' (NULL: the first), or NULL */
static void *
index_next(ptr_index_t *ix, void *key, void *e)
{
    if (ix->n == 0)
        return NULL;
    for (e = e != NULL ? INDEX_LINK(ix, e) : *index_bucket(ix, key); e != NULL;
         e = INDEX_LINK(ix, e))
        if (INDEX_KEY(ix, e) == key)
            return e;
    return NULL;
}

/* the listed records by frame base */
static ptr_index_t recs_by_base = {NULL, 0, 0, offsetof(le_frame_rec_t, base),
                                   offsetof(le_frame_rec_t, same_bucket)};
/* the levels of the listed records that have a frame object, by it */
static ptr_index_t levels_by_frame = {NULL, 0, 0,
                                      offsetof(frame_level_t, frame),
                                      offsetof(frame_level_t, same_frame)};

/* level 'lv' has a frame object now (level_listed), or has none from now
   on (level_unlisted) */
static void
level_listed(frame_level_t *lv)
{
    if (!lv->rec->taken && !index_add(&levels_by_frame, lv))
        OUT_OF_MEMORY();
}

static void
level_unlisted(frame_level_t *lv)
{
    index_remove(&levels_by_frame, lv);
}

/* the record of that frame, or NULL if none is made */
static le_frame_rec_t *
rec_at(char *base)
{
    if (base == NULL)
        return NULL;
    return index_next(&recs_by_base, base, NULL);
}

/* the machine frame whose frame base was 'old' is now at 'base' (a
   body's tiny stack moved, or a coroutine's frame carried onto one) */
DEFINEFN void
le_frame_moved(char *old, char *base)
{
    le_frame_rec_t *r = rec_at(old);
    if (r == NULL)
        return;
    index_remove(&recs_by_base, r);
    r->base = base;
    r->body = on_tiny_stack(base);
    index_add(&recs_by_base, r); /* the buckets have room for it */
}

/* the key of a snapshot made of the visited frame, a body on its tiny
   stack, while it ran as a call, or 0 */
static long
visited_first_key(const visited_frame_t *v)
{
    le_frame_rec_t *r;
    if (le_frame_records == NULL || v->run != NULL ||
        !on_tiny_stack(v->base) || (r = rec_at(v->base)) == NULL ||
        r->first == NULL)
        return 0;
    return ((long)r->first << 3) | visited_kept(v);
}

/* the words of the generator whose body, run as a call at frame base
   'first' when a snapshot of it was made, is on a tiny stack now, or
   NULL */
static le_gen_words_t *
first_words(char *first)
{
    le_frame_rec_t *r;
    for (r = le_frame_records; r != NULL; r = r->next)
        if (r->first == first && r->body)
            return body_words(r->base);
    return NULL;
}

/* level 'level''s frame object of the machine frame whose frame base is
   'base', or NULL if none was asked for */
static frame_level_t *
level_find(char *base, int level)
{
    le_frame_rec_t *r = rec_at(base);
    return r != NULL && r->level[level].frame != NULL ? &r->level[level]
                                                      : NULL;
}

/* the record of the machine frame whose frame base is 'base', made if
   need be; NULL if there is no memory */
static le_frame_rec_t *
rec_make(char *base)
{
    le_frame_rec_t *r = rec_at(base);
    int k;
    if (r != NULL)
        return r;
    if (recs_spare != NULL) {
        r = recs_spare;
        recs_spare = r->next;
        nrecs_spare--;
        memset(r, 0, sizeof(le_frame_rec_t));
    }
    else if ((r = PyMem_Calloc(1, sizeof(le_frame_rec_t))) == NULL)
        return NULL;
    r->base = base;
    r->body = on_tiny_stack(base);
    if (!index_add(&recs_by_base, r)) {
        PyMem_Free(r);
        return NULL;
    }
    for (k = 0; k <= LE_INLINE_DEPTH; k++) {
        r->level[k].rec = r;
        r->level[k].level = k;
    }
    r->next = le_frame_records;
    if (le_frame_records != NULL)
        le_frame_records->prev = r;
    le_frame_records = r;
    return r;
}

/* the record is no longer on the list of every record */
static void
rec_unlist(le_frame_rec_t *r)
{
    int k;
    if (r->taken)
        return;
    r->taken = 1;
    if (r->proxies != 0) {
        r->proxies = 0;
        le_proxy_body_ended(r);
    }
    index_remove(&recs_by_base, r);
    for (k = 0; k <= LE_INLINE_DEPTH; k++)
        if (r->level[k].frame != NULL)
            level_unlisted(&r->level[k]);
    if (r->prev != NULL)
        r->prev->next = r->next;
    else
        le_frame_records = r->next;
    if (r->next != NULL)
        r->next->prev = r->prev;
}

/* the record goes, its levels let go already */
static void
rec_free(le_frame_rec_t *r)
{
    rec_unlist(r);
    if (nrecs_spare < RECS_SPARE_MAX) {
        r->next = recs_spare;
        recs_spare = r;
        nrecs_spare++;
    }
    else
        PyMem_Free(r);
}

static PyObject **
level_written_take(frame_level_t *lv);
static void
written_free(PyObject **written, int n);

/* the code of level 'lv' */
static PyCodeObject *
level_code(frame_level_t *lv)
{
    return lv->frame != NULL ? le_pyframe_code(lv->frame) : lv->code;
}

/* A record of a frame that isn't a body goes once nothing is left in
   it: no hand-off waits, no level holds anything; a body's goes as the
   body ends (le_frame_body_ended) */
static void
rec_tidy(le_frame_rec_t *r)
{
    int k;
    if (r == NULL || r->taken || r->handoff_ret != NULL || r->gen != NULL ||
        r->body || r->first != NULL || r->step_words != NULL)
        return;
    for (k = 0; k <= LE_INLINE_DEPTH; k++)
        if (r->level[k].frame != NULL || r->level[k].written != NULL ||
            r->level[k].coro != NULL || r->level[k].running != NULL)
            return;
    rec_free(r);
}

static PyFrameObject *
level_take(frame_level_t *lv);

/* the frame of record 'r', not a body, has run in
   ceval, or goes on compiled: the snapshots kept for ceval to go on with
   are let go, and the record goes once empty */
static void
rec_snapshots_drop(le_frame_rec_t *r)
{
    int k;
    if (r == NULL || r->body)
        return;
    for (k = 0; k <= LE_INLINE_DEPTH; k++) {
        frame_level_t *lv = &r->level[k];
        if (lv->frame != NULL) {
            PyFrameObject *f = level_take(lv);
            le_pyframe_set_executing(f, 0);
            Py_DECREF(f);
        }
        lv->running = NULL;
        lv->follow = 0;
    }
    rec_tidy(r);
}

/* level 'kept' of the record of the machine frame whose frame base is
   'base', of code 'co', made if need be; NULL if there is no memory */
static frame_level_t *
level_at(char *base, int kept, PyCodeObject *co)
{
    le_frame_rec_t *r = rec_make(base);
    if (r == NULL)
        return NULL;
    if (r->level[kept].frame == NULL)
        r->level[kept].code = co;
    return &r->level[kept];
}

/* 'f' is level 'lv''s frame object from now on, its reference taken */
static void
level_set(frame_level_t *lv, PyFrameObject *f)
{
    lv->frame = f;
    level_listed(lv);
    if (le_pyframe_code(f)->co_stacksize >= NOTE_WORDS) {
        le_pyframe_stack(f)[NOTE_KIND] = FRAME_OBJ_NOTE;
        le_pyframe_stack(f)[NOTE_KEY] = (PyObject *)lv;
    }
}

/* level 'lv''s frame object is no longer the running frame's: its note
   goes, and its reference is returned */
static PyFrameObject *
level_take(frame_level_t *lv)
{
    PyFrameObject *f = lv->frame;
    if (le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
        le_pyframe_stack(f)[NOTE_KIND] == FRAME_OBJ_NOTE)
        le_pyframe_stack(f)[NOTE_KIND] = le_pyframe_stack(f)[NOTE_KEY] = NULL;
    written_free(level_written_take(lv), n_locals_plus(le_pyframe_code(f)));
    level_unlisted(lv);
    lv->frame = NULL;
    lv->resumed = 0;
    return f;
}

/* the level's frame object, which ceval goes on with: borrowed, still
   held by the record until the machine frame ends */
static PyFrameObject *
level_resume(frame_level_t *lv)
{
    PyFrameObject *f = lv->frame;
    lv->resumed = 1;
    if (le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
        le_pyframe_stack(f)[NOTE_KIND] == FRAME_OBJ_NOTE)
        le_pyframe_stack(f)[NOTE_KIND] = le_pyframe_stack(f)[NOTE_KEY] = NULL;
    return f;
}

/* the level whose frame object is 'f', if it is a running frame's */
static frame_level_t *
level_of(PyFrameObject *f)
{
    frame_level_t *lv;
    if (le_frame_records == NULL)
        return NULL;
    /* a generator's frame holds its own stack, and no note */
    if (le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
        !le_frame_is_gen(le_frame_of(f))) {
        if (le_pyframe_stack(f)[NOTE_KIND] != FRAME_OBJ_NOTE)
            return NULL;
        lv = (frame_level_t *)le_pyframe_stack(f)[NOTE_KEY];
        if (lv->frame != f)
            return NULL;
    }
    else
        lv = index_next(&levels_by_frame, f, NULL);
    return lv;
}

/* the level whose frame object 'f' is, the compiled code running it,
   not ceval */
static frame_level_t *
live_level(PyFrameObject *f)
{
    frame_level_t *lv = level_of(f);
    return lv != NULL && !lv->resumed ? lv : NULL;
}

static bool
chain_view(le_frame_t *f)
{
    PyFrameObject *fo = le_frame_object_made(f);
    return fo != NULL && live_level(fo) != NULL;
}

/* the words of the generator whose body's frame base is 'base' */
static le_gen_words_t *
body_words(char *base)
{
    return ((le_gen_top_t *)base)->owner;
}

/* the generator body's whose frame base is 'base', if it is paused: the
   slot of its call address, and in *rec the record of the yield it is at;
   else NULL */
static char **
paused_body(char *base, le_call_record_t **rec)
{
    le_frame_rec_t *r = rec_at(base);
    le_gen_words_t *w;
    *rec = NULL;
    if (r == NULL || !r->body || LE_GEN_IS_RUNNING(body_words(base)->call))
        return NULL;
    w = body_words(base);
    *rec = le_gen_record(w);
    return *rec != NULL ? (char **)&w->call : NULL;
}

/* where a body paused at the yield of record 'r' is, as CPython's frame
   of a paused generator: past the yield where its place is the next
   instruction */
static int
paused_lasti(le_call_record_t *r)
{
    int lasti = le_record_lasti(r, r->count - 1);
#if LE_HAS_FRAME_INSTR_PTR
    PyCodeObject *co = le_record_code(r, r->count - 1);
    if (lasti >= 0)
        lasti = le_instr(le_code(co), lasti).next;
#endif
    return lasti;
}

/* base_call, or for a generator's body that is paused, paused_body */
static char **
base_record(char *base, le_call_record_t **rec)
{
    char **slot = paused_body(base, rec);
    return slot != NULL ? slot : base_call(base, rec);
}

/* where the level is now: as the record of the call its machine frame is
   in says, or of the yield it is paused at; -1 if it is in none, or the
   level runs in ceval during it */
static int
kept_lasti(frame_level_t *lv)
{
    le_call_record_t *r;
    int newest;
    if (paused_body(lv->rec->base, &r) != NULL && lv->level == 0)
        return paused_lasti(r);
    if (base_record(lv->rec->base, &r) == NULL || r == NULL)
        return -1;
    newest = r->count - 1 - lv->level;
    return newest >= 0 ? le_record_lasti(r, newest) : -1;
}

/***************************************************************/
/* Locals of running compiled frames (COMPILED_FRAMES "Locals"). A
   compiled frame's locals are where its record says, as the compiler
   left them; nothing is copied into its frame object while it runs. A
   read gets them from the record of the call the frame is in, a write is
   kept with the level (level_write) and hands the frame to ceval as that
   call returns (le_hand_off), which goes on with what was written. A read
   gives compact and changing virtual values as proxies (frameproxy.h),
   making nothing real; a use of a proxy that hands off writes the objects
   built (le_proxy_place_value), so ceval goes on with those same objects.
   CPython's own readers and
   writers (FastToLocals, LocalsToFast, the frame-locals proxy, GetVar)
   run on a shadow of the frame's words, made from them for the one call
   (shadow_begin) and compared after it (shadow_end): the frame object's
   own words are never written. A generator's body is read and written
   the same way, running or paused: paused, through the record of the
   yield it is at (base_record), and a write hands it to ceval at its next
   resume (gen_hand_off). */

#define NOT_WRITTEN ((PyObject *)1)

static int
handoff_add(const le_walk_t *w, bool for_tools);
static le_compiling_t *
compiling_find(char *base);
static bool
runs_compiled(PyFrameObject *f);

/* the written values 'written' of a level of n locals go */
static void
written_free(PyObject **written, int n)
{
    int i;
    if (written == NULL)
        return;
    for (i = 0; i < n; i++)
        if (written[i] != NOT_WRITTEN)
            Py_XDECREF(written[i]);
    PyMem_Free(written);
}

/* the objects built for the level's value stack go */
static void
stack_built_free(frame_level_t *lv)
{
    int i;
    for (i = 0; i < lv->nstack_built; i++) Py_XDECREF(lv->stack_built[i]);
    PyMem_Free(lv->stack_built);
    lv->stack_built = NULL;
    lv->nstack_built = 0;
}

/* what was written in the level's locals, the level's no longer: NULL if
   nothing was */
static PyObject **
level_written_take(frame_level_t *lv)
{
    PyObject **written = lv->written;
    stack_built_free(lv);
    if (written == NULL)
        return NULL;
    lv->written = NULL;
    lv->read_built = 0;
#ifdef PyFrameLocalsProxy_Check
    psyco_frames_exposed--;
#endif
    return written;
}

static bool
gen_hand_off(char *base);

static char *
body_frame_base(le_gen_words_t *w);

/* the frame object ceval runs the body of words 'w' in, its real
   generator 'g''s: a snapshot of the body, held by its record from now
   on; false if it can't be */
static bool
body_frame_made(le_gen_words_t *w, PyObject *g)
{
    PyFrameObject *f;
    le_frame_rec_t *r;
    char *base = body_frame_base(w);
    if (base == NULL)
        return false;
    if (level_find(base, 0) != NULL)
        return true;
#if LE_HAS_INTERPRETER_FRAME
    f = le_gen_body_frame(
        w, le_frame_function((le_frame_t *)((char *)g + LE_GEN_FRAME_OFS)));
#else
    (void)g;
    f = le_gen_body_frame(w, NULL);
#endif
    if (f == NULL)
        return false;
    if ((r = rec_make(base)) == NULL) {
        Py_DECREF(f);
        return false;
    }
    le_pyframe_set_executing(f, le_gen_state(w->call) == LE_GEN_RUNNING);
    level_set(&r->level[0], f); /* the record's reference */
    return true;
}

/* the frame whose machine frame's frame base is 'base' goes on in ceval
   when the call it waits in returns, or a paused generator's body when it
   is next resumed: 1, or 0 if it can't, -1 with MemoryError if there's no
   memory for it */
static int
hand_off_frame(char *base)
{
    le_walk_t w;
    le_call_record_t *r;
    if (paused_body(base, &r) != NULL)
        return gen_hand_off(base);
    if (!walk_at(&w, base, 0))
        return 0;
    if (handoff_add(&w, false) < 0)
        return -1;
    if (*(code_t **)w.slot != le_handoff_stub)
        return 0;
    rec_at(base)->for_tools = 0;
    return 1;
}

/* Python writes 'v' (a reference it takes, NULL to unbind) in local i of
   the running compiled level 'lv': kept with the level, and the frame is
   handed to ceval with it. Where it can't be (a call ceval can't take
   over half-way, a value the frame owns that ceval can't be given), the
   frame goes on compiled to where ceval can take it over. -1 with MemoryError
   if there's no memory for the write or the hand-off. */
/* the level's written values, none written yet if it had none; false if
   there is no memory */
static bool
level_written_made(frame_level_t *lv)
{
    int k, n = n_locals_plus(level_code(lv));
    if (lv->written != NULL)
        return true;
    if ((lv->written = PyMem_Malloc(n * sizeof(PyObject *) + 1)) == NULL)
        return false;
    for (k = 0; k < n; k++) lv->written[k] = NOT_WRITTEN;
#ifdef PyFrameLocalsProxy_Check
    psyco_frames_exposed++;
#endif
    return true;
}

static int
level_write(frame_level_t *lv, int i, PyObject *v)
{
    int n = n_locals_plus(level_code(lv));
    PyObject *old;
    int handed;
    if (v != NULL && le_proxy_check(v)) {
        /* the object the proxy stands for */
        PyObject *real = le_proxy_real(v);
        Py_DECREF(v);
        if ((v = real) == NULL)
            return -1;
    }
    if (!level_written_made(lv)) {
        Py_XDECREF(v);
        PyErr_NoMemory();
        return -1;
    }
    old = lv->written[i];
    lv->written[i] = v;
    if (i < 64)
        lv->read_built &= ~((uint64_t)1 << i);
    if (old != NOT_WRITTEN)
        Py_XDECREF(old);
    if ((handed = hand_off_frame(lv->rec->base)) > 0)
        return 0;
    if (lv->frame == NULL) {
        /* a snapshot's frame: nothing keeps the write past it, and it
           goes on compiled without it */
        written_free(level_written_take(lv), n);
        return handed;
    }
    {
#ifdef PyFrameLocalsProxy_Check
#if LE_HAS_MONITORING
        le_quiet_version = (uint64_t)-1; /* compiled code's test fails */
#endif
        if (le_settings_changed() < 0)
            handed = -1;
#endif
    }
    return handed;
}

/* whether reading 'vi' builds an object (a virtual value's): a compact
   block's real object is made once, at its id where one was taken */
static bool
read_builds(vinfo_t *vi)
{
    return vi != NULL && is_virtualtime(vi->source) &&
           psyco_block_word(vi) == NULL;
}

/* The running compiled level 'lv''s locals now, new references in
   values[n_locals_plus], NULL where unbound or unknown: what was written,
   else what the record of the call its machine frame is in gives. A value
   that has to be built is built for the reader alone and the frame goes
   on compiled: a later read builds another, and what the reader changes
   in it isn't seen by the frame. Only a write hands the frame to ceval
   (level_write). For a 'reader' (the frame object read), compact and
   changing virtual values are given as proxies (read_value) instead. False
   if it is in no call. */
static bool
level_values(frame_level_t *lv, PyObject **values, PyObject *reader)
{
    PyCodeObject *co = level_code(lv);
    char *base = lv->rec->base;
    le_call_record_t *r;
    vinfo_array_t *a;
    vinfo_t **vl;
    int i, nv, level, n = n_locals_plus(co), once;
    if (base_record(base, &r) == NULL || r == NULL)
        return false;
    level = r->count - 1 - lv->level;
    if (level < 0 || le_record_code(r, level) != co)
        return false;
    a = le_record_thaw(r);
    vl = le_record_level_vlocals(r, a, level, &nv) + INDEX_LOC_LOCALS_PLUS;
    nv -= INDEX_LOC_LOCALS_PLUS;
    once = psyco_direct_once_begin();
    for (i = 0; i < n; i++) {
        vinfo_t *vi = i < nv ? vl[i] : NULL;
        if (lv->written != NULL && lv->written[i] != NOT_WRITTEN) {
            values[i] = lv->written[i];
            Py_XINCREF(values[i]);
            continue;
        }
        values[i] = reader != NULL ? read_value(r, level, base, i, vi, NULL, 0)
                                   : le_record_value(r, vi, base);
        if (values[i] != NULL && slot_is_cell(co, i, false) &&
            !PyCell_Check(values[i]))
            Py_CLEAR(values[i]);
    }
    psyco_direct_once_end(once);
    le_record_thaw_done(r, a);
    return true;
}

/* The snapshot 'f' with a LOCALS_NOTE, whose frame a proxy's use handed
   to ceval (le_proxy_place_hand_off): while ceval runs it, 'f' is given
   its locals from there. False if it isn't running so. */
static bool
noted_follow(PyFrameObject *f)
{
    long key = (long)le_pyframe_stack(f)[NOTE_KEY];
    PyCodeObject *co = le_pyframe_code(f);
    le_frame_rec_t *r;
    int i, k, n;
    for (r = le_frame_records; r != NULL; r = r->next)
        for (k = 0; k <= LE_INLINE_DEPTH; k++) {
            le_frame_t *g = r->level[k].running;
            PyObject *small[32], **values;
            if (g == NULL || le_frame_code(g) != co ||
                r->level[k].follow != key)
                continue;
            n = n_locals_plus(co);
            values =
                n <= 32 ? small : PyMem_Malloc(n * sizeof(PyObject *) + 1);
            if (values == NULL)
                return true;
            for (i = 0; i < n; i++) {
                values[i] = LE_FRAME_WORD(g, i);
                Py_XINCREF(values[i]);
            }
            locals_put(f, values);
            if (values != small)
                PyMem_Free(values);
            return true;
        }
    return false;
}

/* the running compiled level the frame object 'f' stands for, whose
   locals are read and written through the record (level_values,
   level_write): a body's own frame, a snapshot whose frame still runs
   (emulate_frame), or the real frame compiled code runs; NULL for any
   other. The record a read makes goes after it (rec_tidy). */
static frame_level_t *
running_level(PyFrameObject *f)
{
    frame_level_t *lv = live_level(f);
    PyCodeObject *co = le_pyframe_code(f);
    visited_frame_t v;
    run_entry_t e;
    char *base;
    if (lv != NULL)
        ;
    else if (runs_compiled(f)) {
        if (!is_body_code(co) && run_of_frame(le_frame_of(f), &e) &&
            (base = own_base(&e)) != NULL)
            lv = level_at(base, 0, co);
    }
    else if (is_noted(f) && noted_running(f, &v))
        lv = level_at(v.base, visited_kept(&v), co);
    return lv != NULL && (lv->coro == NULL || le_gen_is_ours(lv->coro)) ? lv
                                                                        : NULL;
}

/* A shadow of a running compiled frame's words, which CPython's own code
   reads and writes in place of the frame's for one call: from 3.11, the
   frame object's frame (f_frame) is a copy of its own, with the level's
   values, until shadow_end puts it back; before, the copy is of the frame
   object itself, given to the call in its place. Only the words a call
   reads (the locals) are in it. */
typedef struct {
    PyFrameObject *f;  /* the frame object read, NULL if no shadow */
    frame_level_t *lv; /* its level */
    char *mem;         /* the shadow */
    PyObject **put;    /* the values it was given (borrowed) and, for */
    PyObject **cells;  /* each cell, its contents then (borrowed) */
    int n;
#if LE_HAS_INTERPRETER_FRAME
    le_frame_t *own; /* the frame object's own frame */
#endif
} shadow_t;

/* the frame objects shadowed now, and their shadows: a read in a read of
   the same one reads the same shadow */
#define SHADOWS_MAX 8
static PyFrameObject *shadowed[SHADOWS_MAX];
static char *shadows[SHADOWS_MAX];
static int nshadowed = 0;

static le_frame_t *
shadow_frame(shadow_t *sh)
{
    return (le_frame_t *)sh->mem;
}

#if LE_HAS_INTERPRETER_FRAME
#define shadow_alloc PyMem_Malloc
#define shadow_free PyMem_Free
#else
/* A shadow is a frame object to CPython, so a GC object: a collection
   that runs while a tracked container holds it (le_get_referents' tuple)
   reads and writes its PyGC_Head, which says it is untracked. */
#define shadow_alloc le_untracked_gc_alloc
#define shadow_free le_untracked_gc_free
#endif

/* 'f' is shadowed now, or is a shadow: from 3.11 its frame is the
   shadow, which LeJIT's lookups by frame don't know, and which holds what
   the reader sees */
static bool
is_shadowed(PyFrameObject *f)
{
    int i;
    for (i = 0; i < nshadowed; i++)
        if (shadowed[i] == f || shadows[i] == (char *)f)
            return true;
    return false;
}

static PyObject *
frame_get_back(PyFrameObject *frame, void *closure);

#ifndef PyFrameLocalsProxy_Check
/* A frame inlined in a generator compiled into its consumer's loop is
   read and written as a level of the generator's own frame: the
   generator is made real first, as reading the frame's f_back makes it,
   since only then can its frame be handed to ceval. With the frame-locals
   proxy, a write is taken at the frame's next resume test instead. */
static void
gen_caller_realise(PyFrameObject *f)
{
    frame_level_t *lv = live_level(f);
    le_call_record_t *r;
    int caller;
    PyObject *back;
    if (lv == NULL || lv->level == 0 || f->f_back != NULL ||
        base_record(lv->rec->base, &r) == NULL || r == NULL)
        return;
    caller = r->count - lv->level;
    if (caller < 0 || caller >= r->count || r->frame[caller].f_code == NULL ||
        !is_body_code(r->frame[caller].f_code))
        return;
    back = frame_get_back(f, NULL);
    Py_XDECREF(back);
    PyErr_Clear();
}
#endif

/* the frame object to give a reader of 'f''s locals: a shadow if 'f'
   stands for a running compiled level (sh->f set), else 'f' itself. Any
   exception set stays. Where there's no memory for the shadow, sh->f is
   set and sh->mem NULL: shadow_end raises MemoryError. */
static PyFrameObject *
shadow_begin(PyFrameObject *f, shadow_t *sh)
{
    PyCodeObject *co;
    PyObject *t, *v, *tb, **values;
    int i, n, lasti;
    size_t head;
    sh->f = NULL;
    if (f == NULL || nshadowed == SHADOWS_MAX || is_shadowed(f))
        return f;
#ifndef PyFrameLocalsProxy_Check
    gen_caller_realise(f);
#endif
    if ((sh->lv = running_level(f)) == NULL)
        return f;
    co = le_pyframe_code(f);
    n = n_locals_plus(co);
#if LE_HAS_INTERPRETER_FRAME
    head = offsetof(le_frame_t, localsplus);
#else
    head = offsetof(PyFrameObject, f_localsplus);
#endif
    sh->mem = shadow_alloc(head + (3 * n + 1) * sizeof(PyObject *));
    if (sh->mem == NULL) {
        rec_tidy(sh->lv->rec);
        sh->f = f;
        return f;
    }
    sh->put = (PyObject **)(sh->mem + head + n * sizeof(PyObject *));
    sh->cells = sh->put + n;
    values = sh->put;
    PyErr_Fetch(&t, &v, &tb);
    if (!level_values(sh->lv, values, (PyObject *)f)) {
        bool no_memory =
            PyErr_Occurred() && PyErr_ExceptionMatches(PyExc_MemoryError);
        PyErr_Clear();
        PyErr_Restore(t, v, tb);
        shadow_free(sh->mem);
        rec_tidy(sh->lv->rec);
        if (no_memory) {
            sh->f = f;
            sh->mem = NULL;
        }
        return f;
    }
    PyErr_Restore(t, v, tb);
#if LE_HAS_INTERPRETER_FRAME
    sh->own = le_frame_of(f);
    memcpy(sh->mem, sh->own, head);
    /* no value stack: what reads the frame's words reads the locals */
    le_gen_frame_set_depth(shadow_frame(sh), 0);
    /* the shadow's frame object is f, for what C asks of it (where
       PyEval_GetLocals keeps its dict), not one CPython would make */
    shadow_frame(sh)->frame_obj = f;
#else
    memcpy(sh->mem, f, head);
    /* no value stack: what reads the frame's words reads the locals */
    ((PyFrameObject *)sh->mem)->f_valuestack =
        ((PyFrameObject *)sh->mem)->f_localsplus + n;
    le_frame_set_stack_depth((PyFrameObject *)sh->mem, 0);
#endif
    for (i = 0; i < n; i++) {
        sh->cells[i] = values[i] != NULL && slot_is_cell(co, i, true) &&
                               PyCell_Check(values[i])
                           ? PyCell_GET(values[i])
                           : NOT_WRITTEN;
        /* the shadow takes the references */
        le_frame_word_put(shadow_frame(sh), i, values[i]);
    }
    /* the frame's own too, for what reads its line after the call (a
       repr of the frame kept in a dict of its locals) */
    if ((lasti = kept_lasti(sh->lv)) >= 0) {
        le_frame_set_lasti(shadow_frame(sh), le_lasti_of(lasti));
        le_frame_set_lasti(le_frame_of(f), le_lasti_of(lasti));
    }
    sh->n = n;
    sh->f = f;
    shadows[nshadowed] = sh->mem;
    shadowed[nshadowed++] = f;
#if LE_HAS_INTERPRETER_FRAME
    f->f_frame = shadow_frame(sh);
    return f;
#else
    return (PyFrameObject *)sh->mem;
#endif
}

/* the shadow's words are compared with what it was given: each changed
   is written in the frame's locals, as a cell whose contents changed
   (they are the frame's own cells) is; then it goes. -1 with the
   exception of the first write that failed, where none was set before. */
static int
shadow_end(shadow_t *sh)
{
    le_frame_t *frame;
    PyObject *t, *v, *tb, *locals, *ft = NULL, *fv = NULL, *ftb = NULL;
    int i, failed = 0;
    if (sh->f == NULL)
        return 0;
    if (sh->mem == NULL) {
        /* the call ran on the frame object itself: what it wrote is lost */
        if (PyErr_Occurred())
            return 0;
        PyErr_NoMemory();
        return -1;
    }
    frame = shadow_frame(sh);
    nshadowed--;
#if LE_HAS_INTERPRETER_FRAME
    sh->f->f_frame = sh->own;
    locals = frame->f_locals;
    if (locals != sh->own->f_locals) {
        extra_assert(sh->own->f_locals == NULL);
        sh->own->f_locals = locals; /* made by the call */
    }
#else
    locals = frame->f_locals;
    if (locals != sh->f->f_locals) {
        extra_assert(sh->f->f_locals == NULL);
        sh->f->f_locals = locals; /* made by the call */
    }
#endif
    PyErr_Fetch(&t, &v, &tb);
    for (i = 0; i < sh->n; i++) {
        PyObject *now = LE_FRAME_WORD(frame, i);
        int w = 0;
        if (now != sh->put[i]) {
            Py_XINCREF(now);
            w = level_write(sh->lv, i, now);
        }
        else if (sh->cells[i] != NOT_WRITTEN && now != NULL &&
                 PyCell_GET(now) != sh->cells[i]) {
            Py_INCREF(now);
            w = level_write(sh->lv, i, now);
        }
        if (w < 0 && !failed) {
            failed = 1;
            PyErr_Fetch(&ft, &fv, &ftb);
        }
        PyErr_Clear();
    }
    for (i = 0; i < sh->n; i++) Py_XDECREF(le_frame_word_take(frame, i));
    if (failed && t == NULL)
        PyErr_Restore(ft, fv, ftb);
    else {
        failed = 0;
        Py_XDECREF(ft);
        Py_XDECREF(fv);
        Py_XDECREF(ftb);
        PyErr_Restore(t, v, tb);
    }
    shadow_free(sh->mem);
    if (sh->lv->frame == NULL && sh->lv->written != NULL &&
        !le_frame_is_executing(sh->f)) {
        /* the snapshot written through is the frame object ceval goes on
           with (resume_begin_at), as a write hands the frame over */
        Py_INCREF(sh->f);
        level_set(sh->lv, sh->f);
        le_pyframe_set_executing(sh->f, 1);
    }
    rec_tidy(sh->lv->rec);
    return -failed;
}

/* the compiled frame at a proxy's place, found as pvisitframes visits it */
struct place_s {
    const le_proxy_place_t *pl;
    visited_frame_t found;
};

static PyObject *
visit_place(const visited_frame_t *v, void *data)
{
    struct place_s *p = (struct place_s *)data;
    const le_proxy_place_t *pl = p->pl;
    if (v->rec == NULL || v->code != (PyObject *)pl->co ||
        visited_kept(v) != pl->kept)
        return NULL;
    if (pl->words != NULL
            ? !on_tiny_stack(v->base) ||
                  ((le_gen_top_t *)v->base)->owner != pl->words
            : v->base != pl->base ||
                  le_handoff_original((code_t **)v->base) != pl->ret)
        return NULL;
    p->found = *v;
    Py_INCREF(Py_True);
    return Py_True;
}

/* the level of the compiled frame at 'pl', running or a generator's body
   paused, and its visited_key in *key if 'key' isn't NULL; NULL if there
   is none. Its record goes after (rec_tidy). */
static frame_level_t *
place_level(const le_proxy_place_t *pl, long *key)
{
    struct place_s p;
    PyObject *r;
    frame_level_t *lv;
    p.pl = pl;
    if ((r = pvisitframes(visit_place, &p)) != NULL)
        Py_DECREF(r);
    else if (PyErr_Occurred() || pl->words == NULL ||
             !paused_visited(pl->words, pl->co, &p.found) ||
             visited_kept(&p.found) != pl->kept) {
        PyErr_Clear();
        return NULL;
    }
    lv = level_at(p.found.base, pl->kept, pl->co);
    if (key != NULL)
        *key = visited_key(&p.found);
    return lv != NULL && (lv->coro == NULL || le_gen_is_ours(lv->coro)) ? lv
                                                                        : NULL;
}

DEFINEFN bool
le_proxy_place_running(const le_proxy_place_t *pl)
{
    frame_level_t *lv = place_level(pl, NULL);
    if (lv == NULL)
        return false;
    rec_tidy(lv->rec);
    return true;
}

DEFINEFN int
le_proxy_place_hand_off(const le_proxy_place_t *pl)
{
    long key;
    int handed;
    frame_level_t *lv = place_level(pl, &key);
    if (lv == NULL)
        return 0;
    if ((handed = hand_off_frame(lv->rec->base)) > 0 && !lv->rec->body)
        lv->follow = key; /* resume_locals */
    rec_tidy(lv->rec);
    return handed < 0 ? -1 : 0;
}

DEFINEFN le_frame_rec_t *
le_proxy_place_body(const le_proxy_place_t *pl)
{
    le_frame_rec_t *r = rec_make(pl->base);
    if (r != NULL)
        r->proxies++;
    return r;
}

DEFINEFN le_gen_words_t *
le_proxy_body_words(le_frame_rec_t *r, char **base)
{
    *base = r->base;
    return body_words(r->base);
}

DEFINEFN void
le_proxy_body_let_go(le_frame_rec_t *r)
{
    r->proxies--;
}

/* the part 'path' leads to from 'vi', or NULL */
static vinfo_t *
path_part(vinfo_t *vi, const signed char *path, int depth)
{
    int k;
    for (k = 0; k < depth && vi != NULL; k++)
        vi = is_virtualtime(vi->source) && vi->array != NULL &&
                     path[k] < vi->array->count
                 ? vi->array->items[path[k]]
                 : NULL;
    return vi;
}

/* every local of the level 'lv' that has to be built (as level 'level' of
   record 'r') built and written, so the frame, handed to ceval, goes on
   with the same objects; within a psyco_direct_once scope, which keeps
   them for the caller. -1 with an exception if a write failed. */
static int
level_built_write(frame_level_t *lv, le_call_record_t *r, int level,
                  vinfo_t **vl, int nv)
{
    int i, n = n_locals_plus(level_code(lv));
    bool homes = psyco_record_homes, waiting = shared_waiting;
    /* a virtual instance with a home is built in it */
    psyco_record_homes = true;
    shared_waiting = true;
    for (i = 0; i < n && i < nv; i++) {
        PyObject *o;
        if ((lv->written != NULL && lv->written[i] != NOT_WRITTEN) ||
            !read_builds(vl[i]) ||
            (o = le_record_value(r, vl[i], lv->rec->base)) == NULL)
            continue;
        if (level_write(lv, i, o) < 0) {
            psyco_record_homes = homes;
            shared_waiting = waiting;
            return -1;
        }
        if (i < 64 && lv->written != NULL)
            lv->read_built |= (uint64_t)1 << i;
    }
    psyco_record_homes = homes;
    shared_waiting = waiting;
    return 0;
}

DEFINEFN PyObject *
le_proxy_place_value(const le_proxy_place_t *pl, int local,
                     const signed char *path, int depth, bool real)
{
    frame_level_t *lv = place_level(pl, NULL);
    le_call_record_t *r;
    vinfo_array_t *a;
    vinfo_t **vl, *vi;
    int nv, level, once;
    PyObject *o = NULL, *t, *ev, *tb;
    char *base;
    if (lv == NULL)
        return NULL;
    base = lv->rec->base;
    if (base_record(base, &r) == NULL || r == NULL ||
        (level = r->count - 1 - lv->level) < 0 ||
        le_record_code(r, level) != pl->co || local >= n_locals_plus(pl->co)) {
        rec_tidy(lv->rec);
        return NULL;
    }
    if (lv->written != NULL && lv->written[local] != NOT_WRITTEN) {
        /* written since: a part of what was there has gone */
        o = depth == 0 ? lv->written[local] : NULL;
        Py_XINCREF(o);
        rec_tidy(lv->rec);
        return o;
    }
    a = le_record_thaw(r);
    vl = le_record_level_vlocals(r, a, level, &nv) + INDEX_LOC_LOCALS_PLUS;
    nv -= INDEX_LOC_LOCALS_PLUS;
    vi = path_part(local < nv ? vl[local] : NULL, path, depth);
    if (vi == NULL || !record_readable(vi))
        ;
    else if (!real)
        o = read_value(r, level, base, local, vi, path, depth);
    else {
        PyObject *(*reader_was)(vinfo_t *, char *) = le_direct_reader;
        le_direct_reader = NULL;
        PyErr_Fetch(&t, &ev, &tb);
        once = psyco_direct_once_begin();
        if (level_built_write(lv, r, level, vl, nv) < 0) {
            /* the error replaces any set before */
            Py_XDECREF(t);
            Py_XDECREF(ev);
            Py_XDECREF(tb);
            PyErr_Fetch(&t, &ev, &tb);
        }
        else if ((o = psyco_direct_once_get(vi)) == NULL)
            o = le_record_value(r, vi, base);
        psyco_direct_once_end(once);
        PyErr_Restore(t, ev, tb);
        le_direct_reader = reader_was;
    }
    le_record_thaw_done(r, a);
    rec_tidy(lv->rec);
    return o;
}

/* Every return address of every thread's compiled frames, by the frame
   base rule from current_frame, each glue's part from the current_frame
   it saved (Walks). A return address a hand-off replaced is the
   stub's; the address it stands for is given. -1 if a walk fails. */
DEFINEFN int
le_frames_running(int (*found)(code_t *at, void *arg), void *arg)
{
    le_thread_state *t;
    le_frame_rec_t *r;
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t)) {
        uintptr_t cf = le_thread_walk_from(t), entry = t->entry;
        char **slot;
        for (;;) {
            if (cf == 0) {
                if (entry != 0)
                    return -1;
                break;
            }
            slot = (char **)cf - 1;
            while (glue_of((code_t *)slot[0]) < 0) {
                code_t *ret = returned_call(slot);
                if (found(le_handoff_original((code_t **)slot), arg) < 0 ||
                    (ret != NULL && found(ret, arg) < 0))
                    return -1;
                if (slot[1] == NULL)
                    return -1;
                slot = out_slot(slot);
            }
            entry = GLUE_WORD((long *)slot[1], LE_GLUE_ENTRY_AT);
            cf = GLUE_WORD((long *)slot[1], LE_GLUE_CF_AT);
        }
    }
    /* the calls whose frames are handed to ceval as they return */
    for (r = le_frame_records; r != NULL; r = r->next)
        if (r->handoff_ret != NULL && found(r->handoff_ret, arg) < 0)
            return -1;
    return 0;
}

static PyFrameObject *
emulate_frame(const visited_frame_t *v);
static PyFrameObject *
emulate_new(const visited_frame_t *v);
static bool
visited_body(const visited_frame_t *v);
static PyObject *
visited_globals(const visited_frame_t *v);

static void
coro_finish(PyObject *coro);

/* The frame object of a coroutine's body run as a call, whose frame base
   is 'base', of function 'func': the one its record holds, else one made
   now and held by the record, for the coroutine made real while it runs
   (coro_realise). A new reference, or NULL. */
static PyFrameObject *
coro_frame_kept(char *base, PyFunctionObject *func)
{
    le_frame_rec_t *r = rec_make(base);
    PyFrameObject *f;
    if (r == NULL)
        return NULL;
    if ((f = r->level[0].frame) != NULL) {
        Py_INCREF(f);
        return f;
    }
    f = psyco_build_pyframe((PyCodeObject *)func->func_code,
                            func->func_globals, func);
    if (f == NULL)
        OUT_OF_MEMORY();
    /* running, as CPython's: frame.clear() refuses it */
    le_pyframe_set_executing(f, 1);
    level_set(&r->level[0], f); /* the record's reference */
    Py_INCREF(f);
    return f;
}

static PyFrameObject *
linked_frame(int depth, PyObject *undo, bool lazy);

DEFINEFN PyFrameObject *
psyco_frameless_frame(PyFunctionObject *func)
{
    PyFrameObject *f;
    PyObject *t, *v, *tb;
    /* not started: a frame of its own, linked to the run's caller, the
       frame out of the one a walk gives it */
    f = psyco_build_pyframe((PyCodeObject *)func->func_code,
                            func->func_globals, func);
    if (f == NULL)
        OUT_OF_MEMORY();
    PyErr_Fetch(&t, &v, &tb);
    f->f_back = linked_frame(1, NULL, false);
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return f;
}

/* the function of the visited compiled frame 'v' where it is known, else
   NULL */
static PyFunctionObject *
visited_function(const visited_frame_t *v)
{
    PyObject *f;
    if (v->run != NULL)
        return glue_function(v->run);
    /* held by the frame that calls it, or a constant of the code: a
       machine frame's is in its caller's record of the call */
    if (visited_kept(v) == 0 && on_tiny_stack(v->base)) {
        /* a body's, on its tiny stack: its generator's */
        PyFunctionObject *func = le_gen_function(body_words(v->base));
        return func != NULL && func->func_code == v->code ? func : NULL;
    }
    if (visited_kept(v) == 0) {
        char **slot = (char **)v->base;
        le_call_record_t *caller = slot_call_record(slot);
        f = caller != NULL ? le_record_callee(caller, slot[1]) : NULL;
        if (f == NULL)
            f = le_record_function(v->rec, v->level, v->base);
    }
    else
        f = le_record_function(v->rec, v->level, v->base);
    Py_XDECREF(f);
    return f != NULL && PyFunction_Check(f) &&
                   ((PyFunctionObject *)f)->func_code == v->code
               ? (PyFunctionObject *)f
               : NULL;
}

#if LE_HAS_INTERPRETER_FRAME
/* The generator, coroutine or async generator RETURN_GENERATOR would have
   made at the call of 'func', written as CPython's make_gen and
   _Py_MakeCoro write it. A coroutine's origin is none, as the call's
   origin tracking depth was 0 (psyco_coro_start). Its frame, left cleared
   (FRAME_CLEARED), is for the caller to fill; the caller tracks it then. A
   new reference, or NULL. */
DEFINEFN PyTypeObject *
le_gen_type(PyCodeObject *co)
{
    return (co->co_flags & CO_COROUTINE)         ? &PyCoro_Type
           : (co->co_flags & CO_ASYNC_GENERATOR) ? &PyAsyncGen_Type
                                                 : &PyGen_Type;
}

DEFINEFN void
le_gen_init_names(PyGenObject *gen, PyFunctionObject *func)
{
#if LE_HAS_GEN_CODE_FIELD
    gen->gi_code = (PyCodeObject *)Py_NewRef(func->func_code);
#endif
    gen->gi_weakreflist = NULL;
    gen->gi_name = Py_NewRef(func->func_name);
    gen->gi_qualname = Py_NewRef(func->func_qualname);
    gen->gi_origin_or_finalizer = NULL;
    gen->gi_hooks_inited = 0;
    gen->gi_closed = 0;
    gen->gi_running_async = 0;
}

/* the frame's function, the reference it holds taken (NULL for none) */
static PyObject *
frame_func_take(le_frame_t *f)
{
    PyObject *o;
#if LE_HAS_FRAME_STACKREFS
    if (PyStackRef_IsNull(f->f_funcobj))
        return NULL;
    o = PyStackRef_AsPyObjectSteal(f->f_funcobj);
    f->f_funcobj = PyStackRef_NULL;
#elif LE_HAS_FRAME_FUNCOBJ
    o = f->f_funcobj;
    f->f_funcobj = NULL;
#else
    o = (PyObject *)f->f_func;
    f->f_func = NULL;
#endif
    return o;
}

/* its locals and stack; a running frame's stack is compiled code's
   (LE_HAS_RUNNING_STACK_HIDDEN: depth -1) */
static int
frame_nwords(le_frame_t *f)
{
    int depth = le_frame_stack_depth(f);
    return LE_FRAME_CODE(f)->co_nlocalsplus + (depth > 0 ? depth : 0);
}

/* The frame object 'fo', a view of the frame 'f', takes the frame as its
   own, as frameobject.c's take_ownership does when a frame it outlives
   is cleared: its words, locals mapping and function move to it; 'f'
   keeps its code. A place before the first traceable instruction becomes
   that one, and the frame's caller, if it is still linked, becomes the
   frame object's. */
static void
frame_give(PyFrameObject *fo, le_frame_t *f)
{
    le_frame_t *own = (le_frame_t *)fo->_f_frame_data, *p;
    PyCodeObject *co = LE_FRAME_CODE(f);
    int k, n = frame_nwords(f);
    if (fo->f_back == NULL) {
        for (p = f->previous; p != NULL && !le_frame_complete(p);)
            p = p->previous;
        if (p != NULL)
            fo->f_back = (PyFrameObject *)Py_XNewRef(le_frame_object(p));
    }
    memcpy(own, f, (char *)&f->localsplus[n] - (char *)f);
#if LE_HAS_FRAME_STACKREFS
    own->stackpointer = own->localsplus + n;
    own->f_executable = PyStackRef_FromPyObjectNew((PyObject *)co);
#elif LE_HAS_FRAME_EXECUTABLE
    own->f_executable = Py_NewRef(co);
#else
    own->f_code = (PyCodeObject *)Py_NewRef(co);
#endif
#if !LE_HAS_FRAME_STACKREFS
    le_gen_frame_set_depth(own, n - co->co_nlocalsplus);
#endif
    own->owner = FRAME_OWNED_BY_FRAME_OBJECT;
    own->previous = NULL;
    own->frame_obj = NULL; /* as a frame object's own frame has it */
    if (!le_frame_complete(own))
        le_frame_set_lasti(own, 0);
    fo->f_frame = own;
    for (k = 0; k < n; k++) le_frame_word_put(f, k, NULL);
    le_gen_frame_set_depth(f, 0);
    f->f_locals = NULL;
    (void)frame_func_take(f); /* the frame object's now */
    f->frame_obj = NULL;
    if (!PyObject_GC_IsTracked((PyObject *)fo))
        PyObject_GC_Track(fo);
}

/* the frame's words released in the order CPython frees them, then its
   locals mapping (_PyFrame_ClearLocals) */
static void
frame_clear_locals(le_frame_t *f)
{
    int k, n = frame_nwords(f);
    for (k = 0; k < n; k++)
        Py_XDECREF(le_frame_word_take(
            f, LE_HAS_FRAME_CLEARED_LAST_FIRST ? n - 1 - k : k));
    le_gen_frame_set_depth(f, 0);
    Py_CLEAR(f->f_locals);
}

DEFINEFN void
le_frame_clear(le_frame_t *f)
{
    PyFrameObject *fo = f->frame_obj;
    PyObject *o;
    if (fo != NULL) {
        if (Py_REFCNT(fo) > 1) {
            frame_give(fo, f);
            Py_DECREF(fo);
            return;
        }
        f->frame_obj = NULL;
        Py_DECREF(fo);
    }
    frame_clear_locals(f);
    o = frame_func_take(f);
    Py_XDECREF(o);
}
#else

#endif

/* the body of a coroutine run as a call has returned or raised: its real
   object (coro_realise) finished, the record's reference let go */
static void
coro_finish(PyObject *coro)
{
    le_gen_real_finished(coro);
    Py_DECREF(coro);
}

/* The real object of the coroutine's body of 'func' run as a call from
   its await, whose frame base is 'base', made of LeJIT's own form when
   first asked for (le_gen_new_running), running, around nothing: the
   frame object made for the call is its frame object while the body
   runs. The same object each time, the record's reference. Borrowed; NULL
   if it can't be made. */
static PyObject *
coro_realise_lv(frame_level_t *lv, PyFunctionObject *func)
{
    PyObject *coro;
    if (lv->coro != NULL)
        return lv->coro;
    coro = le_gen_new_running(func);
    if (coro == NULL) {
        PyErr_Clear();
        return NULL;
    }
    lv->coro = coro;
    return coro;
}

static PyObject *
coro_realise(char *base, PyFunctionObject *func)
{
    frame_level_t *lv = level_find(base, 0);
    PyFrameObject *f;
    if (lv == NULL) {
        f = coro_frame_kept(base, func);
        if (f == NULL)
            return NULL;
        Py_DECREF(f); /* the record holds it */
        lv = level_find(base, 0);
        if (lv == NULL || lv->frame != f)
            return NULL;
    }
    /* a running frame's caller is found by f_back's getter */
    if (lv->coro == NULL)
        Py_CLEAR(lv->frame->f_back);
    return coro_realise_lv(lv, func);
}

/* the frame object 'f' of level 'lv' (NULL where no record holds it) moved
   to level 0 of a record of its own at frame base 'base', whose word it
   is put in, ceval's; false if there is no memory */
static bool
level_carried(frame_level_t *lv, PyFrameObject *f, char *base)
{
    le_frame_rec_t *r;
    if (lv != NULL && lv->level == 0) {
        le_frame_moved(lv->rec->base, base);
        return true;
    }
    r = rec_make(base);
    if (r == NULL)
        return false;
    r->body = 1;
    r->level[0].frame = f;
    level_listed(&r->level[0]);
    r->level[0].resumed = 1;
    if (lv == NULL) {
        Py_INCREF(f);
        return true;
    }
    r->level[0].written = lv->written;
    r->level[0].code = lv->code;
    level_unlisted(lv);
    lv->frame = NULL;
    lv->written = NULL;
    lv->resumed = 0;
    stack_built_free(lv);
    return true;
}

/* the level of the body running as a call, or compiled into its
   consumer's loop, whose real object's words are 'w' (coro_realise_lv), or
   NULL */
static frame_level_t *
coro_level(le_gen_words_t *w)
{
    le_frame_rec_t *r;
    int k;
    for (r = le_frame_records; r != NULL; r = r->next)
        for (k = 0; k <= LE_INLINE_DEPTH; k++) {
            PyObject *coro = r->level[k].coro;
            if (coro != NULL && r->level[k].frame != NULL &&
                le_gen_is_ours(coro) && le_gen_real_words(coro) == w)
                return &r->level[k];
        }
    return NULL;
}

DEFINEFN PyObject *
le_frame_coro_take(char *base)
{
    frame_level_t *lv = level_find(base, 0);
    PyObject *coro;
    if (lv == NULL || lv->coro == NULL || !le_gen_is_ours(lv->coro))
        return NULL;
    coro = lv->coro;
    lv->coro = NULL;
    /* paused: no longer running, nor linked to its caller */
    le_pyframe_set_executing(lv->frame, 0);
    Py_CLEAR(lv->frame->f_back);
    return coro;
}

/* Realises the coroutine of every body started by its await that is
   running now, in every thread, before something
   that could find it looks */
DEFINEFN void
psyco_coros_realise(void)
{
    /* making one can collect, and a collector's callback can look again
       (codemanager.c:owners_scan): that look finds none being made */
    static int realising = 0;
    le_thread_state *t;
    PyObject *tt, *v, *tb;
    if (realising)
        return;
    realising = 1;
    PyErr_Fetch(&tt, &v, &tb);
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t)) {
        le_walk_t w;
        bool more;
        /* each call from its caller's innermost level: the body's frame
           base is the call's slot */
        for (more = le_walk_first(&w, t->tstate, t); more;
             more = le_walk_next(&w)) {
            if (w.rec != NULL && w.level == w.rec->count - 1 &&
                on_tiny_stack(w.base) &&
                le_gen_real_of_words(body_words(w.base)) == NULL)
                PyErr_Clear(); /* a generator's body on its tiny stack */
            if (w.rec != NULL && w.rec->coro && w.level == 0 &&
                !compile_call(w.slot)) {
                PyObject *func = le_record_callee(w.rec, w.base);
                if (func != NULL && PyFunction_Check(func))
                    coro_realise((char *)w.slot, (PyFunctionObject *)func);
                Py_XDECREF(func);
            }
        }
    }
    PyErr_Restore(tt, v, tb);
    realising = 0;
}

/* what level 'lv''s frame object ends with as its frame ends at 'place'
   (bytes, or -1), as CPython's frame takes ownership of its object as it
   is cleared: the locals, from the call its machine frame is in, no longer
   running, with no caller found for it; or, a real frame's, the
   locals if anything but its frame and the record holds it. The record's
   reference is let go, or, for one that doesn't outlive the frame, returned,
   to go after the frame's locals. */
/* the level's frame object gets the locals its frame ends with: what was
   written in them, else what its record gives */
static void
level_final_locals(frame_level_t *lv)
{
    int n = n_locals_plus(le_pyframe_code(lv->frame));
    PyObject *small[32];
    PyObject **values =
        n <= 32 ? small : PyMem_Malloc(n * sizeof(PyObject *) + 1);
    if (values == NULL)
        return;
    if (level_values(lv, values, NULL))
        locals_put(lv->frame, values);
    if (values != small)
        PyMem_Free(values);
}

static PyFrameObject *
level_end(frame_level_t *lv, long place)
{
    int outlives;
    PyFrameObject *f = lv->frame;
    PyObject *coro = lv->coro;
    int resumed = lv->resumed;
    lv->coro = NULL;
    /* it outlives its call: no caller is found for it now, as for any
       frame read after its call has returned; an exception leaving it
       links it to the next traceback entry's frame
       (psyco_frame_link_callee) */
    if (Py_REFCNT(f) > 1 && !resumed)
        level_final_locals(lv);
    /* left at the return it took, as ceval leaves it */
    if (place >= 0 && !resumed && f->f_trace == NULL)
        le_frame_set_lasti(le_frame_of(f), le_lasti_of((int)place));
    f = level_take(lv);
    le_pyframe_set_executing(f, 0);
    if (coro != NULL)
        coro_finish(coro);
    outlives = Py_REFCNT(f) > 1;
#if LE_HAS_INTERPRETER_FRAME
    /* ceval ran it and, as this held it, left the frame's words in the
       object: they go now, before its locals dict and in its order, as a
       returning frame's do (frame_dealloc would drop the dict first) */
    if (!outlives && resumed && le_pyframe_owns(f) &&
        le_frame_stack_depth(f->f_frame) >= 0) {
        le_frame_t *own = f->f_frame;
        int k,
            n = LE_FRAME_CODE(own)->co_nlocalsplus + le_frame_stack_depth(own);
        for (k = 0; k < n; k++)
            Py_XDECREF(le_frame_word_take(
                own, LE_HAS_FRAME_CLEARED_LAST_FIRST ? n - 1 - k : k));
        Py_CLEAR(own->f_locals);
    }
#endif
    if (!outlives)
        return f;
    Py_DECREF(f);
    return NULL;
}

static void
rec_take_ownership(le_frame_rec_t *r, long place)
{
    PyObject *t, *v, *tb;
    int k;
    PyErr_Fetch(&t, &v, &tb);
    rec_unlist(r);
    for (k = LE_INLINE_DEPTH; k >= 0; k--)
        if (r->level[k].frame != NULL)
            r->left[k] = level_end(&r->level[k], k == 0 ? place : -1);
    PyErr_Restore(t, v, tb);
}

static void
rec_release(le_frame_rec_t *r)
{
    PyFrameObject *left[LE_INLINE_DEPTH + 1];
    PyObject *t, *v, *tb;
    int k;
    memcpy(left, r->left, sizeof left);
    rec_free(r);
    PyErr_Fetch(&t, &v, &tb);
    for (k = LE_INLINE_DEPTH; k >= 0; k--) Py_XDECREF(left[k]);
    PyErr_Restore(t, v, tb);
}

/* the frame ends: its record goes, its frame objects let go */
static void
rec_end(le_frame_rec_t *r)
{
    rec_take_ownership(r, -1);
    rec_release(r);
}

/* The frame objects real generators' bodies keep (body_frame_kept), whose
   frames their generators traverse, as CPython's generator does its
   frame's, their own traverse leaving them out (frame_traverse): a set,
   open addressed */
static struct {
    PyFrameObject **slot;
    size_t cap, n, used; /* 'used' counts the slots marked gone too */
} gen_framed;
#define FRAMED_GONE ((PyFrameObject *)1)

static size_t
framed_at(PyFrameObject *f)
{
    size_t i = (size_t)(((uintptr_t)f >> 4) * 0x9E3779B97F4A7C15ull) &
               (gen_framed.cap - 1);
    while (gen_framed.slot[i] != NULL && gen_framed.slot[i] != f)
        i = (i + 1) & (gen_framed.cap - 1);
    return i;
}

static bool
framed_has(PyFrameObject *f)
{
    return gen_framed.n != 0 && gen_framed.slot[framed_at(f)] == f;
}

/* false if out of memory: its frame is then left to its own traverse */
static bool
framed_add(PyFrameObject *f)
{
    size_t i;
    if (framed_has(f))
        return true;
    if (2 * (gen_framed.used + 1) > gen_framed.cap) {
        PyFrameObject **old = gen_framed.slot;
        size_t k, cap = gen_framed.cap, ncap = 16;
        while (ncap < 4 * (gen_framed.n + 1)) ncap *= 2;
        gen_framed.slot = PyMem_Calloc(ncap, sizeof(PyFrameObject *));
        if (gen_framed.slot == NULL) {
            gen_framed.slot = old;
            return false;
        }
        gen_framed.cap = ncap;
        gen_framed.used = gen_framed.n;
        for (k = 0; k < cap; k++)
            if (old[k] != NULL && old[k] != FRAMED_GONE)
                gen_framed.slot[framed_at(old[k])] = old[k];
        PyMem_Free(old);
    }
    i = framed_at(f);
    gen_framed.slot[i] = f;
    gen_framed.n++;
    gen_framed.used++;
    return true;
}

static void
framed_remove(PyFrameObject *f)
{
    if (framed_has(f)) {
        gen_framed.slot[framed_at(f)] = FRAMED_GONE;
        gen_framed.n--;
    }
}

/* 'f', kept by the body whose frame base is 'base', is in the set if its
   generator is real */
static void
framed_if_real(char *base, PyFrameObject *f)
{
    if (le_gen_words_real(((le_gen_top_t *)base)->owner))
        framed_add(f);
}

/* The frame object a body on its tiny stack, whose frame base is 'base',
   kept in its generator's top words (body_frame_kept) goes to the body's
   record, made if need be, as level 0's: its end gives it what a frame
   object outliving its frame gets (level_end). The record, or NULL. */
static le_frame_rec_t *
body_frame_to_record(char *base)
{
    le_gen_top_t *top = (le_gen_top_t *)base;
    le_frame_rec_t *r;
    PyFrameObject *f;
    if (!on_tiny_stack(base) || (f = top->frame) == NULL)
        return le_frame_records != NULL ? rec_at(base) : NULL;
    top->frame = NULL;
    framed_remove(f);
    r = rec_make(base);
    if (r != NULL && r->level[0].frame == NULL) {
        level_set(&r->level[0], f); /* takes the reference */
        return r;
    }
    if (r == NULL || r->level[0].frame != f)
        frame_unnote(f);
    Py_DECREF(f);
    return r;
}

DEFINEFN void
le_frame_body_ended(char *base)
{
    le_frame_rec_t *r = body_frame_to_record(base);
    if (r != NULL)
        rec_end(r);
}

static bool
innermost_visited(visited_frame_t *v, FrameRuntime **run);
static void
walk_visited(const le_walk_t *w, visited_frame_t *v);

/* the frame object asked for of the visited innermost compiled frame
   'v', a frame inlined in a compiled frame or not, if it is of code 'co'
   (borrowed), else NULL */
static PyFrameObject *
visited_kept_frame(const visited_frame_t *v, PyCodeObject *co)
{
    frame_level_t *lv;
    int kept;
    if (v->code != (PyObject *)co || v->frame != NULL)
        return NULL;
    kept = visited_kept(v);
    lv = level_find(v->base, kept);
    return lv != NULL && !lv->resumed &&
                   (v->run == NULL || lv->rec->root == v->run) &&
                   le_pyframe_code(lv->frame) == co
               ? lv->frame
               : NULL;
}

/* the function of the innermost compiled frame, if it is of code 'co'
   (any if NULL) and LeJIT knows it; a real frame's only if 'real'
   (borrowed), else NULL */
static PyFunctionObject *
innermost_function(PyCodeObject *co, bool real)
{
    visited_frame_t v;
    if (!innermost_visited(&v, NULL) ||
        (co != NULL && v.code != (PyObject *)co))
        return NULL;
    if (v.run != NULL)
        return glue_function(v.run);
    if (v.frame != NULL)
        return real ? le_frame_function(v.frame) : NULL;
    return visited_function(&v);
}

/* The frame object for the innermost compiled frame of code 'co' that an
   exception passes through, for its traceback entry, where the frame
   holds none yet (pycompiler.c:frame_held_set): a shell made now, with the
   frame's code, globals and function, without its locals or callers.
   While the frame runs (it catches the exception) its note finds it, so its
   locals and f_back are read from its record when asked (view_sync,
   frame_get_back); once the exception leaves it, the next entry's frame
   becomes its f_back (psyco_frame_link_callee). */
/* the compiled frame whose call into C returns at 'slot', at its newest
   level, as a walk gives it; false if 'slot' holds no such call's return
   address */
static bool
slot_visited(char **slot, visited_frame_t *v)
{
    le_walk_t w;
    if (glue_of((code_t *)slot[0]) >= 0 ||
        (w.rec = slot_call_record(slot)) == NULL || w.rec->count == 0)
        return false;
    w.slot = slot;
    w.base = slot[1];
    w.level = 0;
    w.state = WALK_COMPILED;
    walk_frame_found(&w);
    walk_visited(&w, v);
    return true;
}

DEFINEFN PyFrameObject *
psyco_traceback_frame(char **slot, PyCodeObject *co, PyObject *globals)
{
    visited_frame_t v;
    PyFrameObject *f;
    if (!(slot_visited(slot, &v) && v.code == (PyObject *)co) &&
        !(innermost_visited(&v, NULL) && v.code == (PyObject *)co))
        return psyco_build_pyframe(co, globals, NULL);
#if ALL_CHECKS
    {
        /* the same frame as the walk from the thread's newest gives */
        visited_frame_t walked;
        bool found = slot_visited(slot, &walked) &&
                     walked.code == (PyObject *)co &&
                     innermost_visited(&walked, NULL);
        extra_assert(!found ||
                     (walked.rec == v.rec && walked.level == v.level &&
                      walked.base == v.base && walked.run == v.run &&
                      walked.frame == v.frame));
        (void)found;
    }
#endif
    v.globals = globals;
    f = visited_body(&v) ? emulate_frame(&v) : emulate_new(&v);
    return f != NULL ? f : psyco_build_pyframe(co, globals, NULL);
}

DEFINEFN void
psyco_traceback_left(PyThreadState *ts, PyCodeObject *co, le_frame_t *back)
{
    PyObject *t, *v, *tb;
    PyFrameObject *h, *o;
    if ((back = complete_frame(back)) == NULL ||
        psyco_frame_called_from_callee(back))
        return;
    PyErr_Fetch(&t, &v, &tb);
    if (tb != NULL && PyTraceBack_Check(tb) &&
        (h = ((PyTracebackObject *)tb)->tb_frame)->f_back == NULL &&
        is_noted(h) && le_pyframe_code(h) == co &&
        (o = le_frame_object(back)) != NULL) {
        le_pyframe_stack(h)[NOTE_KIND] = le_pyframe_stack(h)[NOTE_KEY] = NULL;
        Py_INCREF(o);
        h->f_back = o;
    }
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
}

DEFINEFN
PyFunctionObject *
psyco_innermost_function(PyCodeObject *co)
{
    return innermost_function(co, true);
}

/* whether the visited compiled frame 'v' is a generator's or coroutine's
   body on its tiny stack, running or paused, whose frame object its
   generator keeps (body_frame_kept) */
static bool
visited_body(const visited_frame_t *v)
{
    return v->rec != NULL && v->run == NULL && v->frame == NULL &&
           v->code != NULL && on_tiny_stack(v->base) && visited_kept(v) == 0;
}

/* 'f' is the frame object of the body whose frame base is 'base' from now
   on, kept in its generator's top words (generators.h:le_gen_top_t) across
   its yields, a reference of its own, until the body ends
   (body_frame_to_record) */
static void
body_frame_kept(char *base, PyFrameObject *f)
{
    le_gen_top_t *top = (le_gen_top_t *)base;
    extra_assert(top->frame == NULL);
    Py_INCREF(f);
    top->frame = f;
    framed_if_real(base, f);
}

/* The frame object compiled frame 'rec''s level 'level' (0 the newest)
   holds (pycheader.h:INDEX_LOC_FRAME), read through its record as the
   machine frame whose frame base is 'base' has it: a new reference, or
   NULL if it holds none */
static PyFrameObject *
record_held(le_call_record_t *rec, int level, char *base)
{
    vinfo_array_t *a = le_record_thaw(rec);
    int n;
    vinfo_t **vl = le_record_level_vlocals(rec, a, level, &n);
    PyObject *o = n > INDEX_LOC_FRAME
                      ? le_record_value(rec, vl[INDEX_LOC_FRAME], base)
                      : NULL;
    le_record_thaw_done(rec, a);
    extra_assert(o == NULL || PyFrame_Check(o));
    return (PyFrameObject *)o;
}

/* that of the visited compiled frame 'v', or NULL */
static PyFrameObject *
visited_held(const visited_frame_t *v)
{
    if (v->rec == NULL || v->rec->count == 0 || v->code == NULL)
        return NULL;
    return record_held(v->rec, v->level, v->base);
}

/* The frame object for a frame pvisitframes visits: a real frame ceval
   runs, else the frame object the compiled frame holds, read through its
   record (visited_held), else one made now, a
   generator's or coroutine's body's too: its place as it is,
   owned by nothing, with f_back for the caller to link (visit_link_frame,
   caller_at). Its locals are read from the frame's record when asked, while
   the frame runs (view_sync): it keeps a note of the frame it stands for,
   which a read or write through it finds (running_level). New reference, or
   NULL with an exception. */
static PyFrameObject *
emulate_frame(const visited_frame_t *v)
{
    bool body = visited_body(v);
    PyFrameObject *f =
        body ? ((le_gen_top_t *)v->base)->frame : visited_held(v);
    if (f == NULL) {
        f = emulate_new(v);
        if (body && f != NULL)
            body_frame_kept(v->base, f);
        return f;
    }
    if (body)
        Py_INCREF(f);
    le_frame_set_lasti(le_frame_of(f), le_lasti_of(v->lasti));
    return f;
}

/* the same, made now */
static PyFrameObject *
emulate_new(const visited_frame_t *v)
{
    PyCodeObject *co = (PyCodeObject *)v->code;
    PyFunctionObject *func;
    PyFrameObject *result;
    extra_assert(co != NULL);
    if (v->frame != NULL) {
        /* a real frame, or the one whose code LeCode_Run runs */
        PyFrameObject *o = visited_object(v);
        if (o == NULL)
            return NULL;
        if (v->rec == NULL || is_body_code(co) || !runs_compiled(o)) {
            Py_INCREF(o);
            return o;
        }
    }
    func =
        v->frame != NULL ? le_frame_function(v->frame) : visited_function(v);
    /* a function's globals are its frame's: none read from the record */
    result = psyco_build_pyframe(co,
                                 func != NULL && v->globals == NULL
                                     ? func->func_globals
                                     : visited_globals(v),
                                 func);
    if (result == NULL)
        return NULL;
    /* module code and class bodies store their names in the real frame's
       mapping, which ceval reads through this object once it goes on in
       it (resume_begin_at) */
    if (v->frame != NULL && !(co->co_flags & CO_OPTIMIZED))
        le_frame_set_locals(le_frame_of(result), le_frame_locals(v->frame));
    le_frame_set_lasti(le_frame_of(result), le_lasti_of(v->lasti));
    if (co->co_stacksize >= NOTE_WORDS) {
        le_pyframe_stack(result)[NOTE_KIND] = LOCALS_NOTE;
        le_pyframe_stack(result)[NOTE_KEY] = (PyObject *)visited_key(v);
        /* a body run as a call may move to a tiny stack, its record
           with it, which keeps the key */
        if (v->rec != NULL && v->run == NULL && is_body_code(co) &&
            !on_tiny_stack(v->base)) {
            le_frame_rec_t *r = rec_make(v->base);
            if (r != NULL)
                r->first = v->base;
        }
    }
    return result;
}

/* whether 'f', the frame object emulate_frame gave for 'v', is the real
   frame itself */
static bool
visited_real(const visited_frame_t *v, PyFrameObject *f)
{
    return v->frame != NULL && le_frame_of(f) == v->frame;
}

/* The compiled frames now running interpreted (resume_fill): each is
   the first entry of the record in a stack slot, which pvisitframes skips,
   since the real frame stands for it. Slots are stack addresses, so the
   list can mix threads. */
struct hidden_s {
    char *base;
    struct hidden_s *next;
};
static struct hidden_s *hidden_frames = NULL;

static bool
is_hidden(char *base)
{
    struct hidden_s *h;
    for (h = hidden_frames; h != NULL; h = h->next)
        if (h->base == base)
            return true;
    return false;
}

/* the frame the walk 'w' gives now, as pvisitframes visits it */
static void
walk_visited(const le_walk_t *w, visited_frame_t *v)
{
    v->rec = w->rec;
    v->level = w->level;
    v->base = w->base;
    v->run = NULL;
    v->frame = w->frame;
    v->object = w->frame != NULL ? le_frame_object_made(w->frame) : NULL;
    v->lasti = -1;
    if (w->rec == NULL) {
        v->code = (PyObject *)le_frame_code(w->frame);
        v->globals = le_frame_globals(w->frame);
    }
    else {
        v->code = (PyObject *)le_record_code(w->rec, w->level);
        v->lasti = le_record_lasti(w->rec, w->level);
        if (LE_WALK_RUN_OWN(w) && glue_function(w->glue) != NULL)
            v->run = w->glue; /* a frameless run's own frame */
        /* read when asked for (visited_globals): most visits pass by */
        v->globals = NULL;
    }
}

/* the globals of the visited frame 'v' (borrowed: held by the function
   or the frame) */
static PyObject *
visited_globals(const visited_frame_t *v)
{
    PyObject *g;
    if (v->globals != NULL || v->rec == NULL)
        return v->globals;
    g = le_record_globals(v->rec, v->level, v->base);
    Py_XDECREF(g);
    if (g == NULL && v->run != NULL)
        g = glue_function(v->run)->func_globals;
    if (g == NULL && v->frame != NULL)
        g = le_frame_globals(v->frame);
    return g;
}

/* the innermost frame of this thread, if it is compiled, as pvisitframes
   visits it, with the run whose own frame it is in *run (NULL if none);
   false if Python's innermost frame is not a compiled one's */
static bool
innermost_visited(visited_frame_t *v, FrameRuntime **run)
{
    le_walk_t w;
    if (!le_walk_first(&w, PyThreadState_Get(), le_thread_state_get()) ||
        w.rec == NULL)
        return false;
    walk_visited(&w, v);
    if (run != NULL)
        *run = LE_WALK_RUN_OWN(&w)
                   ? (FrameRuntime *)GLUE_WORD(w.glue, LE_GLUE_RUN_AT)
                   : NULL;
    return true;
}

/* calls 'callback' with each frame of this thread, newest first, as a
   walk gives them (le_walk_t), until it returns non-NULL, which is
   returned */
static PyObject *
pvisit_walk(le_walk_t *wp, bool more,
            PyObject *(*callback)(const visited_frame_t *, void *),
            void *data);

static PyObject *
pvisitframes(PyObject *(*callback)(const visited_frame_t *, void *),
             void *data)
{
    le_walk_t w;
    bool more = le_walk_first(&w, PyThreadState_Get(), le_thread_state_get());
    return pvisit_walk(&w, more, callback, data);
}

/* the same from where walk 'wp' is; 'more' if it has a frame */
static PyObject *
pvisit_walk(le_walk_t *wp, bool more,
            PyObject *(*callback)(const visited_frame_t *, void *), void *data)
{
#define w (*wp)
    PyObject *result = NULL;
    for (; more && result == NULL; more = le_walk_next(&w)) {
        visited_frame_t v;
        walk_visited(&w, &v);
        result = callback(&v, data);
    }
    return result;
#undef w
}

/* sys._getframe, replaced (as upstream's support.py did) by a version that
   also counts compiled frames, which have no real frame object: they are
   emulated, and kept while their call runs (kept_frame). */

/* the frame 'depth' calls below the top, or NULL (no exception set),
   with the emulated frames from it out linked by f_back to the next frame
   out (a kept frame already is, from when it was made), up to the first
   that finds its own caller when asked (frame_get_back): CPython makes
   only the frame asked for. A real frame keeps its own
   f_back, even none, as the evaluators put tstate->frame back to it;
   frame.f_back gives the compiled frames it skips (frame_get_back). With
   'undo', a list, for C code that reads f_back itself: real frames are
   relinked too, each as (frame, old f_back) in it, and a frame LeCode_Run runs
   gets its place, as (frame, old f_lasti), for restore_links. */
/* a body's frame object held while it runs, which finds its caller when
   asked (frame_get_back) */
static bool
kept_live(PyFrameObject *f)
{
    return live_level(f) != NULL;
}

struct link_s {
    int depth;
    PyFrameObject *top, *prev;
    PyObject *undo;
    bool prev_real; /* prev is a real frame, not an emulated one */
    /* for Python, whose reads of f_back find a snapshot's caller then
       (frame_get_back): the walk stops at the first snapshot. C code
       reading f_back itself gets every frame linked. */
    bool lazy;
};

static PyObject *
visit_link_frame(const visited_frame_t *v, void *data)
{
    struct link_s *l = (struct link_s *)data;
    PyFrameObject *f, *back;
    PyObject *t, *old;
    if (l->depth > 0) {
        l->depth--;
        return NULL;
    }
    /* a generator's frame object is made when its callee's f_back is read
       (frame_get_back), as CPython makes it */
    if (l->top != NULL && l->undo == NULL && v->code != NULL &&
        is_body_code((PyCodeObject *)v->code) && kept_live(l->prev))
        return Py_None;
    if ((f = emulate_frame(v)) == NULL)
        return Py_None; /* stop, with the exception */
    if (l->undo != NULL && v->code != NULL && visited_real(v, f) &&
        v->lasti >= 0 &&
        (t = Py_BuildValue("Oi", f, le_frame_lasti(le_frame_of(f)))) != NULL) {
        /* a frame LeCode_Run runs, at its current place for the call */
        if (PyList_Append(l->undo, t) == 0)
            le_frame_set_lasti(le_frame_of(f), le_lasti_of(v->lasti));
        Py_DECREF(t);
        PyErr_Clear();
    }
    if (l->top == NULL)
        l->top = f; /* the reference returned */
    else if ((back = le_frame_object_back(l->prev)) == f)
        Py_DECREF(f);
    else if (back == NULL && !l->prev_real)
        l->prev->f_back = f; /* takes the reference */
    else if (l->undo == NULL ||
             (t = PyTuple_Pack(2, l->prev,
                               old = l->prev->f_back != NULL
                                         ? (PyObject *)l->prev->f_back
                                         : Py_None)) == NULL ||
             PyList_Append(l->undo, t) < 0) {
        Py_DECREF(f);
        PyErr_Clear();
        return Py_None; /* stop: the rest is in the real frame's own chain */
    }
    else {
        Py_DECREF(t);
        Py_XDECREF(l->prev->f_back); /* the tuple holds it */
        l->prev->f_back = f;         /* takes the reference */
    }
    /* a snapshot, and a body's own frame, finds its caller when asked
       (frame_get_back), as CPython makes only the frame asked for */
    if (l->undo == NULL && (kept_live(f) || (l->lazy && is_noted(f))))
        return Py_None;
    l->prev = f;
    l->prev_real = visited_real(v, f);
    return NULL;
}

static PyFrameObject *
linked_frame(int depth, PyObject *undo, bool lazy)
{
    struct link_s l = {depth, NULL, NULL, undo, false, lazy};
    pvisitframes(visit_link_frame, &l);
    return l.top;
}

static void
restore_links(PyObject *undo)
{
    Py_ssize_t i = PyList_GET_SIZE(undo);
    while (i--) {
        PyObject *t = PyList_GET_ITEM(undo, i);
        PyFrameObject *frame = (PyFrameObject *)PyTuple_GET_ITEM(t, 0);
        PyFrameObject *old, *cur;
        if (PyLong_Check(PyTuple_GET_ITEM(t, 1))) {
            le_frame_set_lasti(le_frame_of(frame),
                               (int)PyLong_AsLong(PyTuple_GET_ITEM(t, 1)));
            continue;
        }
        /* None: it had none, its caller being the thread's chain's */
        old = PyTuple_GET_ITEM(t, 1) == Py_None
                  ? NULL
                  : (PyFrameObject *)PyTuple_GET_ITEM(t, 1);
        cur = frame->f_back;
        Py_XINCREF(old);
        frame->f_back = old;
        Py_XDECREF(cur);
    }
}

/* whether LeCode_Run is running 'f' (its f_lasti is -1, or the place of
   the last traceback entry made for it) */
static bool
runs_compiled(PyFrameObject *f)
{
    run_entry_t e;
    return le_frame_is_executing(f) && run_of_frame(le_frame_of(f), &e) &&
           !e.fr->resumed;
}

/* frame.f_back, replaced in PyFrame_Type's dict. A running real frame
   entered through C from compiled code has as f_back the real frame
   LeCode_Run runs, which skips any compiled frames in
   between: they are found where the frame is in LeJIT's chain and given,
   emulated and linked to the real one. The stored f_back stays, since
   the evaluators put tstate->frame back to it. */
struct back_s {
    PyFrameObject *frame, *back, *top, *prev;
    bool found;
    /* with 'frame' NULL: the compiled frame to find, by its machine
       frame's frame base and its kept level, or with 'base' NULL the
       frameless run's own frame */
    char *base;
    int kept;
    PyCodeObject *co;
    long *root;
    /* or, with 'noted', the compiled frame the snapshot 'noted' stands
       for (its note's key), which the walk tells is running */
    PyFrameObject *noted;
};

static PyObject *
visit_back_frame(const visited_frame_t *v, void *data)
{
    struct back_s *b = (struct back_s *)data;
    PyFrameObject *f;
    if (!b->found) {
        if (b->noted != NULL)
            b->found =
                v->rec != NULL &&
                v->code == (PyObject *)le_pyframe_code(b->noted) &&
                visited_key(v) == (long)le_pyframe_stack(b->noted)[NOTE_KEY];
        else if (b->frame == NULL && b->root != NULL)
            b->found = v->run == b->root;
        else if (b->frame == NULL)
            b->found = v->rec != NULL && v->code == (PyObject *)b->co &&
                       v->base == b->base && visited_kept(v) == b->kept;
        else
            b->found = v->frame != NULL && v->frame == le_frame_of(b->frame);
        return NULL;
    }
    f = emulate_frame(v);
    if (f == NULL)
        return Py_None; /* stop */
    if (b->prev != NULL && b->prev->f_back != NULL) {
        /* a kept frame, linked when it was first asked for */
        Py_DECREF(f);
        return Py_None;
    }
    if (visited_real(v, f)) {
        /* a real frame: the one out, as a rule, or the one past it while
           that one returns (pvisitframes) */
        if (b->prev != NULL)
            b->prev->f_back = f; /* takes the reference */
        else
            b->top = f;
        return Py_None;
    }
    if (b->prev == NULL)
        b->top = f; /* the reference returned */
    else
        b->prev->f_back = f;
    /* a snapshot, and a body's own frame, finds its own caller when
       asked (frame_get_back), whose callers get frame objects only then,
       as CPython's do */
    if (kept_live(f) || is_noted(f))
        return Py_None;
    b->prev = f;
    return NULL;
}

/* the caller of the compiled frame of code 'co' that is kept level 'kept'
   of the machine frame whose frame base is 'base', on this thread, as a
   walk links it: emulated, or NULL */
static PyFrameObject *
caller_at(char *base, int kept, PyCodeObject *co)
{
    struct back_s b = {.co = co, .base = base, .kept = kept};
    le_walk_t w;
    /* from the frame itself: a walk from the newest frame finds it only
       past every frame of its compiled part */
    if (walk_at(&w, base, kept)) {
        pvisit_walk(&w, true, visit_back_frame, &b);
        if (!w.lost) {
            PyErr_Clear();
            return b.top;
        }
        Py_XDECREF(b.top);
        b = (struct back_s){.co = co, .base = base, .kept = kept};
    }
    pvisitframes(visit_back_frame, &b);
    PyErr_Clear();
    return b.top;
}
/* the own frame's caller of the frameless run whose glue is 'g', as a
   walk links it: emulated and linked, or NULL */
static PyFrameObject *
root_caller(long *g)
{
    struct back_s b = {.co = (PyCodeObject *)glue_function(g)->func_code,
                       .root = g};
    pvisitframes(visit_back_frame, &b);
    PyErr_Clear();
    return b.top;
}

/* the caller of a machine frame whose frame object is level 'lv''s, as a
   walk links it: emulated and linked, or NULL if its run isn't on this
   thread */
static PyFrameObject *
level_caller(frame_level_t *lv)
{
    /* the run's own frame is level 0; the frames inlined in it are found
       by the frame base, as any compiled frame's */
    if (lv->rec->root != NULL && lv->level == 0)
        return root_caller(lv->rec->root);
    return caller_at(lv->rec->base, lv->level, le_pyframe_code(lv->frame));
}

#ifdef PyFrameLocalsProxy_Check
DEFINEVAR int psyco_frames_exposed = 0;
#endif

/* A frame object that stands for a compiled frame, brought up to date
   with it for each way Python reads it (its getters; locals and vars by
   another name, cimpl_with_frame; gc.get_referents, le_get_referents; the
   C API's readers). VIEW_PLACE: where the compiled frame is now (bytes),
   returned, or -1 where it doesn't say or the frame is traced; a kept
   frame's f_lasti is set there too, not the real frame's, which ceval
   resumes from. VIEW_LOCALS: the locals of an emulated frame, or of a
   generator compiled into its loop or a coroutine's body started by its
   await, read while the compiled frame is in a call whose record says
   where they are (record_locals); else they stay as last written. Any
   other running compiled level's are never copied in: its readers read
   them through a shadow (shadow_begin). */
#define VIEW_PLACE 1
#define VIEW_LOCALS 2
static int
root_lasti(PyFrameObject *frame);

/* The place a frame shows at 'lasti', a record's (an instruction's last
   unit, psyco_call_lasti): the instruction itself, not its last cache,
   as ceval shows a frame in a call with a frame-evaluation hook
   installed. The caches PyCode_GetCode gives are zero (bytecode.h:
   le_prev). */
static int
shown_lasti(PyFrameObject *f, int lasti)
{
    le_code_t c;
    if (lasti <= 0)
        return lasti;
    c = le_code(le_pyframe_code(f));
    while (lasti > 0 && lasti < c.size && le_op(c, lasti) == 0 &&
           le_arg(c, lasti) == 0)
        lasti -= LE_UNIT;
    return lasti;
}

static int
view_sync(PyFrameObject *f, int what)
{
    frame_level_t *lv;
    visited_frame_t v;
    int lasti = -1;
    if (is_shadowed(f))
        return -1;
    if (f->f_trace != NULL)
        what &= ~VIEW_PLACE;
    if ((what & VIEW_PLACE) && (lv = live_level(f)) != NULL) {
        if ((lasti = shown_lasti(f, kept_lasti(lv))) >= 0)
            le_frame_set_lasti(le_frame_of(f), le_lasti_of(lasti));
    }
    else if ((what & VIEW_PLACE) && runs_compiled(f))
        lasti = shown_lasti(f, root_lasti(f));
    else if ((what & VIEW_PLACE) &&
             (is_noted(f) ? noted_running(f, &v) : kept_paused(f, &v)) &&
             (lasti = shown_lasti(f, v.lasti)) >= 0)
        le_frame_set_lasti(le_frame_of(f), le_lasti_of(lasti));
    if (!(what & VIEW_LOCALS) || runs_compiled(f))
        return lasti;
    if ((lv = running_level(f)) != NULL) {
        rec_tidy(lv->rec);
#if !LE_HAS_INTERPRETER_FRAME
        /* CPython reads the frame object's own words: they are given the
           running frame's now */
        fill_noted_locals(f);
#endif
        return lasti;
    }
    if ((lv = live_level(f)) != NULL)
        locals_from_base(f, lv->rec->base, lv->level);
    else
        fill_noted_locals(f);
    return lasti;
}

#ifdef PyFrameLocalsProxy_Check
/* PEP 667's frame-locals proxy reads and writes the frame object's locals
   directly: an emulated frame's are brought up to date first, and put
   back after unless the use wrote them (view_begin, view_end). It does
   not see what is written. */
static void
expose(PyFrameObject *f, int write)
{
    view_sync(f, VIEW_LOCALS);
    if (write)
        view_keep(f);
}

#endif

/* a field a member descriptor reads and writes, as a getset's functions
   ('field' is its definition) */
static PyObject *
member_get(PyObject *obj, void *field)
{
    return PyMember_GetOne((const char *)obj, (PyMemberDef *)field);
}
static int
member_set(PyObject *obj, PyObject *v, void *field)
{
    return PyMember_SetOne((char *)obj, (PyMemberDef *)field, v);
}

/* LeJIT's getter or setter for type 'tp''s attribute 'name', given in
   'ours' (NULL keeps CPython's), which takes the rest of CPython's
   definition. A getset descriptor is pointed at 'ours': it stays the one
   CPython's caches and specialised instructions may hold, so the type
   needn't be given a new version tag, which a static builtin type mustn't
   be. A member descriptor (a field, as f_back and f_lasti are where the
   frame object has them) is replaced in the dict by a getset descriptor
   for 'ours', and the type is given a new version tag. Returns CPython's
   definition, or NULL if the type has neither. */
static PyGetSetDef *
getset_replace(PyTypeObject *tp, const char *name, PyGetSetDef *ours)
{
    PyObject *d = le_type_dict(tp);
    PyObject *descr = PyDict_GetItemString(d, name), *fn;
    PyGetSetDef *cpython;
    if (descr != NULL && Py_TYPE(descr) == &PyGetSetDescr_Type)
        cpython = ((PyGetSetDescrObject *)descr)->d_getset;
    else if (descr != NULL && Py_TYPE(descr) == &PyMemberDescr_Type) {
        PyMemberDef *field = ((PyMemberDescrObject *)descr)->d_member;
        cpython = PyMem_Malloc(sizeof(PyGetSetDef));
        if (cpython == NULL)
            OUT_OF_MEMORY();
        cpython->name = field->name;
        cpython->get = member_get;
        cpython->set = member_set;
        cpython->doc = field->doc;
        cpython->closure = field;
    }
    else
        return NULL;
    ours->name = cpython->name;
    ours->doc = cpython->doc;
    ours->closure = cpython->closure;
    if (ours->get == NULL)
        ours->get = cpython->get;
    if (ours->set == NULL)
        ours->set = cpython->set;
    if (Py_TYPE(descr) == &PyGetSetDescr_Type) {
        ((PyGetSetDescrObject *)descr)->d_getset = ours;
        return cpython;
    }
    fn = PyDescr_NewGetSet(tp, ours);
    if (fn == NULL || PyDict_SetItemString(d, name, fn) < 0)
        PyErr_Print();
    Py_XDECREF(fn);
    PyType_Modified(tp);
    return cpython;
}

/* the same for a method descriptor, whose function 'meth' must take its
   arguments as CPython's does ('flags'), as the descriptor calls it */
static PyMethodDef *
method_replace(PyTypeObject *tp, const char *name, int flags, PyCFunction meth,
               PyMethodDef *ours)
{
    PyObject *descr = PyDict_GetItemString(le_type_dict(tp), name);
    PyMethodDef *cpython;
    if (descr == NULL || Py_TYPE(descr) != &PyMethodDescr_Type ||
        ((PyMethodDescrObject *)descr)->d_method->ml_flags != flags)
        return NULL;
    cpython = ((PyMethodDescrObject *)descr)->d_method;
    *ours = *cpython;
    ours->ml_meth = meth;
    ((PyMethodDescrObject *)descr)->d_method = ours;
    return cpython;
}

DEFINEFN PyGetSetDef *
le_getset_replace(PyTypeObject *tp, const char *name, PyGetSetDef *ours)
{
    return getset_replace(tp, name, ours);
}

DEFINEFN PyMethodDef *
le_method_replace(PyTypeObject *tp, const char *name, int flags,
                  PyCFunction meth, PyMethodDef *ours)
{
    return method_replace(tp, name, flags, meth, ours);
}

static PyObject *
frame_get_back(PyFrameObject *frame, void *closure)
{
    PyFrameObject *back = le_frame_object_back(frame), *found = NULL;
    run_entry_t e;
    PyObject *r;
    bool noted_found = false;
    if (back == NULL && is_noted(frame)) {
        /* a snapshot whose frame still runs: linked now, from the one
           walk that finds the frame; a body's, which its generator keeps
           across its steps (body_frame_kept), keeps no caller, as
           gen_send_ex leaves none once a step is over */
        struct back_s b = {.noted = frame};
        pvisitframes(visit_back_frame, &b);
        PyErr_Clear();
        noted_found = b.found;
        back = b.top;
        if (is_body_code(le_pyframe_code(frame)))
            found = back;
        else
            frame->f_back = back;
    }
    if (!noted_found && back == NULL && kept_live(frame)) {
        back = level_caller(live_level(frame));
        /* a generator's frame keeps no caller once its step is over, as
           gen_send_ex leaves it: not stored */
        if (le_pyframe_code(frame)->co_flags &
            (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR))
            found = back;
        else
            frame->f_back = back;
    }
    /* a generator's frame its body runs on as a direct call is linked
       only to the frame the call was made from; a frame entered through
       C from a frameless run is in that run, entered at 'back' (none for
       a thread's first) */
    if (le_frame_is_executing(frame) &&
        (back == NULL
             ? frameless_at(NULL, &e)
             : runs_compiled(back) || frameless_at(le_frame_of(back), &e)) &&
        live_level(frame) == NULL) {
        struct back_s b = {.frame = frame, .back = back};
        pvisitframes(visit_back_frame, &b);
        PyErr_Clear();
        if (b.top != NULL) {
            Py_XDECREF(found);
            return (PyObject *)b.top;
        }
    }
    r = back != NULL ? (PyObject *)back : Py_None;
    Py_INCREF(r);
    Py_XDECREF(found);
    return r;
}

static PyGetSetDef back_getset = {NULL, (getter)frame_get_back};

/* frame.f_generator, where frames have it, replaced too: a running
   coroutine's frame gives the coroutine, so those of the bodies started
   by their awaits are made first (psyco_coros_realise) */
static PyGetSetDef *generator_cpython;

static PyObject *
frame_get_generator(PyFrameObject *frame, void *closure)
{
    frame_level_t *lv = live_level(frame);
    visited_frame_t found;
    bool walked = false;
    le_gen_words_t *w = NULL;
    if (lv != NULL && lv->level == 0 && on_tiny_stack(lv->rec->base))
        w = body_words(lv->rec->base);
    else if (lv == NULL && is_noted(frame)) {
        walked = noted_walked(frame, &found);
        if (!walked)
            w = noted_paused(frame, &found);
        else if (visited_kept(&found) == 0 && on_tiny_stack(found.base))
            w = body_words(found.base);
    }
    /* a body's frame on its tiny stack: its generator, made real */
    if (w != NULL) {
        PyObject *g = le_gen_real_of_words(w);
        if (g != NULL) {
            Py_INCREF(g);
            return g;
        }
        if (PyErr_Occurred())
            return NULL;
    }
    /* a coroutine's body running as a call: its real object, made now */
    psyco_coros_realise();
    lv = live_level(frame);
    if (lv == NULL && walked)
        lv = level_find(found.base, visited_kept(&found));
    if (lv != NULL && lv->coro != NULL && le_gen_is_ours(lv->coro)) {
        Py_INCREF(lv->coro);
        return lv->coro;
    }
    return generator_cpython->get((PyObject *)frame,
                                  generator_cpython->closure);
}

static PyGetSetDef generator_getset = {NULL, (getter)frame_get_generator};

/* frame.f_lineno, replaced too: a frame LeCode_Run runs doesn't keep its
   f_lasti, so its place comes from LeJIT's chain, which visits it with
   it. The setter (a jump, under tracing) is ceval's. */
static PyGetSetDef *lineno_cpython;
static PyGetSetDef *lasti_cpython;

/* the place of the frame LeCode_Run runs, 'frame' in it, or -1 */
struct root_lasti_s {
    PyFrameObject *frame;
    int lasti;
};

static PyObject *
visit_root_lasti(const visited_frame_t *v, void *data)
{
    struct root_lasti_s *r = (struct root_lasti_s *)data;
    if (v->code != NULL && v->frame == le_frame_of(r->frame)) {
        r->lasti = v->lasti;
        return Py_None; /* stop */
    }
    return NULL;
}

static int
root_lasti(PyFrameObject *frame)
{
    struct root_lasti_s r = {frame, -1};
    pvisitframes(visit_root_lasti, &r);
    return r.lasti;
}

/* an instruction with no line (3.10's line table) has the line None */
static PyObject *
line_object(int line)
{
    if (line < 0)
        Py_RETURN_NONE;
    return PyLong_FromLong(line);
}

#if LE_HAS_INTERPRETER_FRAME
/* the record of the generator of ours in ceval's hands, paused, whose
   frame 'f' is: its frame's place is publish's marker then, its own kept
   in the record (gen_call_goes_on); NULL if 'f' is no such frame */
static le_frame_rec_t *
handed_paused(PyFrameObject *f)
{
    frame_level_t *lv = NULL;
    while ((lv = index_next(&levels_by_frame, f, lv)) != NULL) {
        le_frame_rec_t *r = lv->rec;
        if (lv->level == 0 && r->gen != NULL && r->in_ceval &&
            le_gen_is_ours(r->gen) &&
            le_gen_real_words(r->gen)->call == le_gen_handoff_stub)
            return r;
    }
    return NULL;
}
#endif

/* CPython's getter 'get' of the frame 'f', read where its frame is, the
   place of one of ours in ceval's hands put back for it */
static PyObject *
frame_get_cpython(PyFrameObject *f, PyGetSetDef *get)
{
#if LE_HAS_INTERPRETER_FRAME
    le_frame_rec_t *r = handed_paused(f);
    if (r != NULL) {
        le_frame_t *frame = le_frame_of(f);
        _Py_CODEUNIT *marker = LE_FRAME_PLACE(frame);
        PyObject *v;
        LE_FRAME_PLACE(frame) = r->place;
        v = get->get((PyObject *)f, get->closure);
        LE_FRAME_PLACE(frame) = marker;
        return v;
    }
#endif
    return get->get((PyObject *)f, get->closure);
}

static PyObject *
frame_get_lineno(PyFrameObject *frame, void *closure)
{
    int lasti = view_sync(frame, VIEW_PLACE);
    if (lasti >= 0 && runs_compiled(frame))
        return line_object(PyCode_Addr2Line(le_pyframe_code(frame), lasti));
    return frame_get_cpython(frame, lineno_cpython);
}

static int
frame_set_lineno(PyFrameObject *frame, PyObject *v, void *c)
{
    return lineno_cpython->set((PyObject *)frame, v, lineno_cpython->closure);
}

static PyGetSetDef lineno_getset = {NULL, (getter)frame_get_lineno,
                                    (setter)frame_set_lineno};

/* frame.f_trace, replaced too: set on a snapshot whose frame still runs,
   it is a write, and the frame goes on in ceval with the snapshot as the
   call it waits in returns, as a debugger sets f_trace on the frames out
   before it starts tracing */
static PyGetSetDef *trace_cpython;

static int
frame_set_trace(PyFrameObject *frame, PyObject *v, void *c)
{
    visited_frame_t found;
    frame_level_t *lv;
    le_walk_t w;
    if (trace_cpython->set((PyObject *)frame, v, trace_cpython->closure) < 0)
        return -1;
    if (v == NULL || v == Py_None || !is_noted(frame) ||
        !noted_running(frame, &found) || found.rec->co == NULL ||
        is_body_code(found.rec->co) ||
        (lv = level_at(found.base, visited_kept(&found),
                       le_pyframe_code(frame))) == NULL)
        return 0;
    if (lv->frame == NULL) {
        Py_INCREF(frame);
        level_set(lv, frame);
        le_pyframe_set_executing(frame, 1);
    }
    if (walk_at(&w, found.base, 0) && handoff_add(&w, false) < 0)
        return -1;
    if (lv->rec->handoff_ret == NULL)
        rec_snapshots_drop(lv->rec); /* it goes on compiled */
    return 0;
}

static PyObject *
frame_get_trace(PyFrameObject *frame, void *c)
{
    return trace_cpython->get((PyObject *)frame, trace_cpython->closure);
}

static PyGetSetDef trace_getset = {NULL, (getter)frame_get_trace,
                                   (setter)frame_set_trace};

/* frame.f_lasti, replaced too, from the same place as f_lineno */

static PyObject *
frame_get_lasti(PyFrameObject *frame, void *closure)
{
    int lasti = view_sync(frame, VIEW_PLACE);
    if (lasti >= 0 && runs_compiled(frame))
        return PyLong_FromLong(lasti);
    return frame_get_cpython(frame, lasti_cpython);
}

static PyGetSetDef lasti_getset = {NULL, (getter)frame_get_lasti};

/* frame.f_locals, replaced too: CPython's reads f_localsplus, which
   view_sync brings up to date, or, from 3.11, where it reads the
   interpreter frame itself (not through PyFrame_FastToLocals; from 3.13,
   whether a comprehension's hidden locals are set), a running compiled
   frame's shadow (shadow_begin) */
static PyGetSetDef *locals_cpython;

static PyFrameObject *
noted_ceval_frame(PyFrameObject *f);

static PyObject *
frame_get_locals(PyFrameObject *frame, void *closure)
{
    PyObject *locals;
    PyFrameObject *ceval;
#if LE_HAS_INTERPRETER_FRAME
    shadow_t sh;
    sh.f = NULL;
#endif
    /* a body's snapshot once ceval runs the body: the locals of the
       frame ceval runs it in */
    if (is_noted(frame) && (ceval = noted_ceval_frame(frame)) != NULL)
        return frame_get_locals(ceval, closure);
#ifdef PyFrameLocalsProxy_Check
    view_begin();
#endif
    view_sync(frame, VIEW_LOCALS);
#if LE_HAS_INTERPRETER_FRAME
    if (compiled_here())
        shadow_begin(frame, &sh);
#endif
    locals = locals_cpython->get((PyObject *)frame, locals_cpython->closure);
#if LE_HAS_INTERPRETER_FRAME
    if (shadow_end(&sh) < 0)
        Py_CLEAR(locals);
#endif
#ifdef PyFrameLocalsProxy_Check
    view_end();
#endif
    return locals;
}

static PyGetSetDef locals_getset = {NULL, (getter)frame_get_locals};

/* frame.clear(), replaced too: a frame object that stands for a call
   compiled code still runs, without being running itself (the catching
   callee's traceback frame, an emulated frame), is refused as CPython
   refuses its running frames, by CPython's method with the frame marked
   running for the call */
static PyMethodDef *clear_cpython, clear_def;

/* CPython's frame traverse visits the frame object's own fields, then,
   if the object owns its frame, the frame's */
static traverseproc frame_traverse_cpython;

#if LE_HAS_INTERPRETER_FRAME
/* CPython's traverse of 'f'. A shadow (shadow_begin) of a frame the
   object owns names the object as its frame's, which an owned frame
   never does: that is hidden for the call, or the object would count as
   referring to itself, and a collection would clear it while compiled
   code holds it. */
static int
traverse_cpython(PyFrameObject *f, visitproc visit, void *arg)
{
    le_frame_t *frame = le_frame_of(f);
    PyFrameObject *named = frame->frame_obj;
    int r;
    if (frame->owner != FRAME_OWNED_BY_FRAME_OBJECT || named != f)
        return frame_traverse_cpython((PyObject *)f, visit, arg);
    frame->frame_obj = NULL;
    r = frame_traverse_cpython((PyObject *)f, visit, arg);
    frame->frame_obj = named;
    return r;
}

static int
count_visit(PyObject *o, void *arg)
{
    (void)o;
    (*(int *)arg)++;
    return 0;
}

struct skip_s {
    int skip;
    visitproc visit;
    void *arg;
};

static int
skip_visit(PyObject *o, void *arg)
{
    struct skip_s *s = (struct skip_s *)arg;
    if (s->skip > 0) {
        s->skip--;
        return 0;
    }
    return s->visit(o, s->arg);
}

/* whether the frame object 'f''s own traverse leaves its frame out
   (gen_framed); then CPython's is run as it runs for a frame object that
   doesn't own its frame */
static bool
framed_now(PyFrameObject *f)
{
    return framed_has(f) && le_pyframe_owns(f) &&
           le_frame_of(f)->owner == FRAME_OWNED_BY_FRAME_OBJECT;
}

static int
frame_traverse(PyObject *o, visitproc visit, void *arg)
{
    PyFrameObject *f = (PyFrameObject *)o;
    int r;
    if (!framed_now(f))
        return traverse_cpython(f, visit, arg);
    le_frame_of(f)->owner = FRAME_OWNED_BY_THREAD;
    r = frame_traverse_cpython(o, visit, arg);
    le_frame_of(f)->owner = FRAME_OWNED_BY_FRAME_OBJECT;
    return r;
}
#endif

/* what the frame of the frame object 'f' in gen_framed holds, for its
   generator's traverse: what CPython's traverse visits past the object's
   own fields, which are counted first */
static int
framed_traverse(PyFrameObject *f, visitproc visit, void *arg)
{
#if LE_HAS_INTERPRETER_FRAME
    struct skip_s s = {0, visit, arg};
    if (!framed_now(f))
        return 0;
    le_frame_of(f)->owner = FRAME_OWNED_BY_THREAD;
    frame_traverse_cpython((PyObject *)f, count_visit, &s.skip);
    le_frame_of(f)->owner = FRAME_OWNED_BY_FRAME_OBJECT;
    return traverse_cpython(f, skip_visit, &s);
#else
    (void)f;
    (void)visit;
    (void)arg;
    return 0;
#endif
}

static bool
stands_for_running(PyFrameObject *f)
{
    visited_frame_t found;
    if (le_frame_is_executing(f))
        return false; /* CPython's method refuses it itself */
    if (!le_frame_stack_empty(f) ||
        le_pyframe_code(f)->co_stacksize < NOTE_WORDS ||
        le_pyframe_stack(f)[NOTE_KIND] != LOCALS_NOTE)
        return false;
    return noted_walked(f, &found);
}

static le_frame_t *
ceval_frame(char *base);

/* the generator whose body, paused, compiled code runs and frame object
   'f' stands for (borrowed), made real; NULL if none */
static PyObject *
paused_body_gen(PyFrameObject *f)
{
    frame_level_t *lv = live_level(f);
    visited_frame_t found;
    le_gen_words_t *w;
    char *base;
    int state;
    PyObject *g;
    if (lv != NULL && lv->level == 0 && lv->rec->body) {
        base = lv->rec->base;
        w = body_words(base);
    }
    else if (is_noted(f) && !noted_walked(f, &found) &&
             (w = noted_paused(f, &found)) != NULL)
        base = found.base;
    else if (kept_paused(f, &found)) {
        base = found.base;
        w = body_words(base);
    }
    else
        return NULL;
    state = le_gen_state(w->call);
    if ((state != LE_GEN_SUSPENDED && state != LE_GEN_HANDED_OFF) ||
        ceval_frame(base) != NULL)
        return NULL;
    if ((g = le_gen_real_of_words(w)) == NULL)
        PyErr_Clear();
    return g;
}

static void
unstarted_frame_cleared(PyFrameObject *frame);

static PyObject *
frame_clear(PyFrameObject *frame, PyObject *unused)
{
    PyObject *result, *g;
    int old = 0, mark;
    /* a paused generator's frame, as CPython's clear treats it: refused,
       or its generator closed first */
    if ((g = paused_body_gen(frame)) != NULL) {
#ifdef LE_MSG_FRAME_CLEAR_SUSPENDED
        PyErr_SetString(PyExc_RuntimeError, LE_MSG_FRAME_CLEAR_SUSPENDED);
        return NULL;
#else
        Py_INCREF(g);
        le_gen_finalize(g);
        Py_DECREF(g);
#endif
    }
    unstarted_frame_cleared(frame);
    mark = stands_for_running(frame);
    if (mark)
        old = le_pyframe_mark_running(frame);
    result = clear_cpython->ml_meth((PyObject *)frame, NULL);
    if (mark)
        le_pyframe_unmark_running(frame, old);
    return result;
}

/* A traceback entry for a compiled frame, 'f', is being added over
   'callee''s, the frame the exception came out of: that frame, if it has
   returned, gets 'f' as f_back. It is an emulated frame, whose f_back is
   none or another emulated frame of the same code made when its entry
   was, or a real frame entered through C whose f_back is the frame
   LeCode_Run runs, while the code that one runs is in a compiled callee
   or inlined frame, which 'f' is. A generator's or coroutine's frame is
   left as it is, a paused one's too (gen_framed: an exception it raised
   may be raised again elsewhere), except the emulated frame of a fused
   one that has ended,
   where CPython keeps an ended one's caller: as CPython's, its f_back is
   the frame that ran it. */
DEFINEFN
void
psyco_frame_link_callee(PyFrameObject *callee, PyFrameObject *f)
{
    PyFrameObject *back = callee->f_back;
    run_entry_t e;
    if (callee == f || back == f || le_frame_is_executing(callee))
        return;
    if (le_pyframe_code(callee)->co_flags &
        (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) {
        if (LE_HAS_FINISHED_GENERATOR_UNLINKED || back != NULL ||
            le_frame_is_gen(le_frame_of(callee)) || framed_has(callee))
            return;
        goto link;
    }
    if (back != NULL && !(le_pyframe_code(back) == le_pyframe_code(f) &&
                          !le_frame_is_executing(back))) {
        /* or a frameless run entered at it made the call */
        if (run_at(le_frame_of(back), &e) && run_frameless(&e) &&
            !e.fr->resumed)
            goto link;
        if (!runs_compiled(back))
            return;
        /* or that code is in a compiled callee or inlined frame
           (visited_real_frame) */
        run_of_frame(le_frame_of(back), &e);
        if (!entry_own_busy(&e))
            return;
    }
link:
    /* the exception has left it: its note can no longer find it */
    if (is_noted(callee))
        le_pyframe_stack(callee)[NOTE_KIND] =
            le_pyframe_stack(callee)[NOTE_KEY] = NULL;
    Py_INCREF(f);
    callee->f_back = f;
    Py_XDECREF(back);
}

/* A frame that has just run and outlives its call keeps as f_back the
   frame it was called from. Where that is a real frame LeCode_Run runs
   while its code is in a compiled callee or inlined frame, which made
   the call, f_back is that frame instead, emulated and linked to the ones
   out of it, as CPython's would be: frame_get_back can't find it once the
   call is over. */
DEFINEFN
int
psyco_frame_called_from_callee(le_frame_t *back)
{
    le_frame_t *f = complete_frame(back);
    run_entry_t e;
    bool found = run_at(f, &e);
    /* a frameless run entered at it made the call, or the code is in a
       compiled callee or inlined frame (visited_real_frame) */
    if (found && run_frameless(&e))
        return !e.fr->resumed;
    if (f != back)
        found = back != NULL && run_of_frame(back, &e);
    return found && !e.fr->resumed && le_frame_executing(back) &&
           entry_own_busy(&e);
}

DEFINEFN
PyFrameObject *
psyco_frame_callee_back(void)
{
    PyFrameObject *top;
    PyObject *t, *v, *tb;
    PyErr_Fetch(&t, &v, &tb);
    top = linked_frame(0, NULL, false);
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return top;
}

/* 'f' or the first complete frame out of it, or NULL */
static le_frame_t *
complete_frame(le_frame_t *f)
{
    while (f != NULL && !le_frame_complete(f)) f = le_frame_back(f);
    return f;
}

DEFINEFN le_frame_t *
psyco_complete_frame(le_frame_t *f)
{
    return complete_frame(f);
}

#if LE_HAS_EVAL_FRAME_POPS
/* Whether 'o' (an object the GC tracks, or NULL) is a frame object made
   for a frame of code 'co' called from 'caller', which ceval has popped
   while the frame object outlives it: the pop gave it the first complete
   frame out of 'caller' as f_back, as no other frame popped now has. A
   frame object LeJIT keeps for a compiled call may have that f_back too,
   as the frame out of the call; it isn't one. */
DEFINEFN int
psyco_frame_popped_from(PyObject *o, PyCodeObject *co, le_frame_t *caller)
{
    PyFrameObject *f = (PyFrameObject *)o;
    caller = complete_frame(caller);
    return o != NULL && PyFrame_Check(o) && le_pyframe_code(f) == co &&
           caller != NULL && caller->frame_obj != NULL &&
           f->f_back == caller->frame_obj && level_of(f) == NULL;
}
#endif

DEFINEFN
void
psyco_frame_returned(le_frame_t *f)
{
    PyFrameObject *top;
    le_frame_t *back = le_frame_back(f);
    if (!psyco_frame_called_from_callee(back))
        return; /* the frame it was called from is its f_back */
    top = psyco_frame_callee_back();
    if (top != NULL)
        le_frame_set_back_at_exit(f, top);
}

DEFINEFN PyFrameObject *
psyco_innermost_frame(PyCodeObject *co)
{
    visited_frame_t v;
    PyFrameObject *f;
    if (!innermost_visited(&v, NULL))
        return NULL;
    f = visited_body(&v) && v.code == (PyObject *)co
            ? ((le_gen_top_t *)v.base)->frame
            : visited_kept_frame(&v, co);
    Py_XINCREF(f);
    return f;
}

/* a block a compiled frame holds made real; the frame's code finds it
   so at its next head check */
static int
visit_compact_real(void *value, int form, int owned, void *unused)
{
    (void)owned;
    (void)unused;
    if (form == LE_FORM_COMPACT && !le_block_is_cell((le_compact_t *)value))
        Py_XDECREF(le_compact_real((le_compact_t *)value));
    return 0;
}

/* whether 'fv' holds a compact block, not counting weak cells, which are
   never made real */
static bool
holds_compact(const frame_values_t *fv)
{
    int i;
    for (i = 0; i < fv->n; i++)
        if (fv->v[i].form == LE_FORM_COMPACT &&
            !le_block_is_cell((le_compact_t *)fv->v[i].value))
            return true;
    return false;
}

/* what the gc functions that list objects make real, and the frames that
   hold it */
typedef struct {
    frame_values_t compacts;
    char **bases; /* paused bodies' frame bases */
    int nbases, size;
} compact_holders_t;

/* the compact values a paused body on 'stack' holds, added to the
   compact_holders_t 'arg', with its frame base */
static void
paused_compacts(char *stack, void *arg)
{
    compact_holders_t *h = (compact_holders_t *)arg;
    le_gen_words_t *w = LE_GEN_TOP(stack)->owner;
    le_call_record_t *r;
    frame_values_t fv = {NULL, 0, 0, false};
    int i;
    if (w == NULL || (r = le_gen_record(w)) == NULL)
        return;
    record_values(r, LE_GEN_FRAME_BASE(stack), &fv);
    for (i = 0; i < fv.n; i++)
        if (fv.v[i].form == LE_FORM_COMPACT)
            fv_add(&h->compacts, fv.v[i].key, fv.v[i].value, LE_FORM_COMPACT,
                   fv.v[i].owned);
    if (holds_compact(&fv)) {
        if (h->nbases == h->size) {
            int size = h->size ? 2 * h->size : 8;
            char **b = PyMem_Realloc(h->bases, size * sizeof(char *));
            if (b != NULL) {
                h->bases = b;
                h->size = size;
            }
        }
        if (h->nbases < h->size)
            h->bases[h->nbases++] = LE_GEN_FRAME_BASE(stack);
    }
    PyMem_Free(fv.v);
}

/* every compiled frame of this thread that holds a compact block, handed
   to ceval at its call: what the gc functions list may be made real */
static void
compact_holders_hand_off(void)
{
    le_walk_t w;
    bool more;
    for (more = le_walk_first(&w, PyThreadState_Get(), le_thread_state_get());
         more; more = le_walk_next(&w)) {
        frame_values_t fv = {NULL, 0, 0, false};
        if (w.rec == NULL || w.level != w.rec->count - 1)
            continue;
        record_values(w.rec, w.base, &fv);
        /* the gc functions list what was made real: none can be left
           in a frame going on compiled */
        if (holds_compact(&fv) && handoff_add(&w, false) < 0)
            OUT_OF_MEMORY();
        PyMem_Free(fv.v);
    }
}

/* whether 'vi' is or holds, a few levels deep, a virtual value whose
   built object can change (direct_hands_off) */
static bool
holds_changing(vinfo_t *vi, int depth)
{
    int i;
    if (vi == NULL || !is_virtualtime(vi->source) ||
        psyco_block_word(vi) != NULL)
        return false;
    if ((PsycoGenexpr_Check(vi) && PsycoGenexpr_RunsAsCall(vi)) ||
        psyco_gen_word(vi) != NULL)
        return false;
    if (VirtualTime_Get(vi->source)->direct_hands_off)
        return true;
    for (i = 0; depth < 4 && i < vi->array->count; i++)
        if (holds_changing(vi->array->items[i], depth + 1))
            return true;
    return false;
}

/* level 'k' of record 'r' (thawed in 'a') of the machine frame whose frame
   base is 'base': its locals and value stack built, if 'build', into the
   level's record (level_built_write, stack_built); else whether one holds
   a changing virtual value. -1 with an exception if a build failed. */
static int
level_virtuals(le_call_record_t *r, vinfo_array_t *a, int k, char *base,
               bool build)
{
    PyCodeObject *co = le_record_code(r, k);
    int i, n, nl = le_code_nlocalsplus(co), stack_base, top = 0;
    vinfo_t **vl = le_record_level_vlocals(r, a, k, &n);
    frame_level_t *lv;
    vl += INDEX_LOC_LOCALS_PLUS;
    n -= INDEX_LOC_LOCALS_PLUS;
    stack_base = n - co->co_stacksize;
    if (stack_base < nl)
        stack_base = nl;
    /* the value stack up to its first unset item (record_values) */
    while (stack_base + top < n && vl[stack_base + top] != NULL) top++;
    if (!build) {
        for (i = 0; i < nl && i < n; i++)
            if (holds_changing(vl[i], 0))
                return 1;
        for (i = 0; i < top && stack_base + i < n; i++)
            if (holds_changing(vl[stack_base + i], 0))
                return 1;
        return 0;
    }
    lv = level_at(base, r->count - 1 - k, co);
    if (lv == NULL || level_code(lv) != co || !level_written_made(lv)) {
        PyErr_NoMemory();
        return -1;
    }
    if (level_built_write(lv, r, k, vl, n) < 0)
        return -1;
    if (lv->written == NULL)
        return 0; /* not handed off after all: it goes on compiled */
    if (lv->stack_built == NULL && top > 0) {
        lv->stack_built = PyMem_Calloc(top, sizeof(PyObject *));
        if (lv->stack_built == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        lv->nstack_built = top;
    }
    for (i = 0; i < lv->nstack_built && stack_base + i < n; i++)
        if (lv->stack_built[i] == NULL && read_builds(vl[stack_base + i]))
            lv->stack_built[i] = le_record_value(r, vl[stack_base + i], base);
    return 0;
}

/* Before a gc function lists objects: each compiled frame of this thread
   holding a virtual value whose object can change, in a local or on its
   value stack, is handed to ceval, and its values are built now and kept
   with its levels for ceval to go on with, so that they are listed, as
   CPython's frames hold the objects. */
static void
virtual_holders_built(void)
{
    le_walk_t w;
    bool more;
    for (more = le_walk_first(&w, PyThreadState_Get(), le_thread_state_get());
         more; more = le_walk_next(&w)) {
        le_call_record_t *r = w.rec;
        vinfo_array_t *a;
        int k, held = 0;
        if (r == NULL || w.level != r->count - 1)
            continue;
        a = le_record_thaw(r);
        for (k = 0; k < r->count && held == 0; k++)
            held = level_virtuals(r, a, k, w.base, false);
        if (held && handoff_add(&w, false) == 0 &&
            *(code_t **)w.slot == le_handoff_stub) {
            PyObject *(*reader_was)(vinfo_t *, char *) = le_direct_reader;
            int once = psyco_direct_once_begin();
            le_direct_reader = NULL;
            for (k = 0; k < r->count; k++)
                if (level_virtuals(r, a, k, w.base, true) < 0)
                    PyErr_Clear(); /* that level's are built as it resumes */
            psyco_direct_once_end(once);
            le_direct_reader = reader_was;
        }
        else
            PyErr_Clear();
        le_record_thaw_done(r, a);
        rec_tidy(rec_at(w.base));
    }
}

DEFINEFN void
psyco_frames_compact_real(void)
{
    PyObject *t, *val, *tb;
    compact_holders_t paused = {{NULL, 0, 0, false}, NULL, 0, 0};
    int i;
    PyErr_Fetch(&t, &val, &tb);
    /* the frames holding them go on in ceval, as the calls they wait in
       return, or as the bodies are resumed */
    compact_holders_hand_off();
    virtual_holders_built();
    psyco_frames_visit(visit_compact_real, NULL);
    /* and those paused bodies hold: found first, as making one real can
       move a generator's words */
    le_gen_stacks_each(paused_compacts, &paused);
    for (i = 0; i < paused.compacts.n; i++)
        visit_compact_real(paused.compacts.v[i].value, LE_FORM_COMPACT, 0,
                           NULL);
    for (i = 0; i < paused.nbases; i++)
        if (!gen_hand_off(paused.bases[i]))
            PyErr_Clear();
    PyMem_Free(paused.compacts.v);
    PyMem_Free(paused.bases);
    PyErr_Clear();
    PyErr_Restore(t, val, tb);
}

static PyObject *original_getframe = NULL;

static PyObject *
getframe_at(int depth);

/* sys._getframe called with anything but no argument or an exact int:
   the arguments as a tuple and a dict, as PyArg_ParseTuple takes them */
static PyObject *
getframe_parsed(PyObject *args, PyObject *kwds)
{
    int depth = 0;
    if ((kwds != NULL && PyDict_GET_SIZE(kwds) != 0) ||
        !PyArg_ParseTuple(args, "|i:_getframe", &depth)) {
        /* arguments sys._getframe refuses (it is replaced only once read):
           its own parsing raises, with the version's messages, from 3.8
           Argument Clinic's */
        PyObject *r;
        PyErr_Clear();
        r = PyObject_Call(original_getframe, args, kwds);
        if (r != NULL) { /* never: both refuse the same arguments */
            Py_DECREF(r);
            PyErr_BadArgument();
        }
        return NULL;
    }
    return getframe_at(depth);
}

/* METH_FASTCALL, so that a call makes no argument tuple, as sys._getframe's
   own makes none from 3.8 */
DEFINEFN PyObject *
le_getframe(PyObject *self, PyObject *const *args, Py_ssize_t nargs,
            PyObject *kwnames)
{
    PyObject *tuple, *kwds = NULL, *r;
    Py_ssize_t i, nkw = kwnames == NULL ? 0 : PyTuple_GET_SIZE(kwnames);
    if (nkw == 0 && nargs == 0)
        return getframe_at(0);
    if (nkw == 0 && nargs == 1 && PyLong_CheckExact(args[0])) {
        int overflow;
        long depth = PyLong_AsLongAndOverflow(args[0], &overflow);
        if (!overflow && depth >= INT_MIN && depth <= INT_MAX)
            return getframe_at((int)depth);
    }
    tuple = PyTuple_New(nargs);
    if (tuple == NULL)
        return NULL;
    for (i = 0; i < nargs; i++) {
        Py_INCREF(args[i]);
        PyTuple_SET_ITEM(tuple, i, args[i]);
    }
    if (nkw > 0 && (kwds = PyDict_New()) == NULL) {
        Py_DECREF(tuple);
        return NULL;
    }
    for (i = 0; i < nkw; i++)
        if (PyDict_SetItem(kwds, PyTuple_GET_ITEM(kwnames, i),
                           args[nargs + i]) < 0) {
            Py_DECREF(kwds);
            Py_DECREF(tuple);
            return NULL;
        }
    r = getframe_parsed(tuple, kwds);
    Py_XDECREF(kwds);
    Py_DECREF(tuple);
    return r;
}

static PyObject *
getframe_at(int depth)
{
    PyFrameObject *top;
    if (depth < 0)
        depth = 0;
#if LE_HAS_AUDIT_HOOKS && !LE_HAS_GETFRAME_AUDITS_RESULT
    {
        /* sys._getframe's audit event names the current frame */
        PyFrameObject *cur = linked_frame(0, NULL, true);
        int err = PySys_Audit("sys._getframe", "O",
                              cur != NULL ? (PyObject *)cur : Py_None);
        if (err < 0) {
            Py_XDECREF(cur);
            return NULL;
        }
        /* the frame named is the one returned, as in CPython */
        if (depth == 0 && cur != NULL)
            return (PyObject *)cur;
        Py_XDECREF(cur);
    }
#endif
    top = linked_frame(depth, NULL, true);
    if (top == NULL) {
        PyErr_SetString(PyExc_ValueError, LE_MSG_CALL_STACK_NOT_DEEP);
        return NULL;
    }
#if LE_HAS_GETFRAME_AUDITS_RESULT
    /* the audit event names the frame returned */
    if (PySys_Audit("sys._getframe", "(O)", (PyObject *)top) < 0) {
        Py_DECREF(top);
        return NULL;
    }
#endif
    return (PyObject *)top;
}

DEFINEFN PyObject *
psyco_getframe_own(PyFrameObject *held, int lasti)
{
    if (held == NULL)
        return getframe_at(0);
#if LE_HAS_AUDIT_HOOKS
#if LE_HAS_GETFRAME_AUDITS_RESULT
    if (PySys_Audit("sys._getframe", "(O)", (PyObject *)held) < 0)
        return NULL;
#else
    if (PySys_Audit("sys._getframe", "O", (PyObject *)held) < 0)
        return NULL;
#endif
#endif
    le_frame_set_lasti(le_frame_of(held), le_lasti_of(lasti));
    return (PyObject *)held;
}

#if LE_HAS_FRAME_FUNCOBJ
/* sys._getframemodulename, where there is one, walks the thread's frames
   in C: replaced, as sys._getframe is, by a version that counts compiled
   frames. The module is the frame's function's, as there; a frame
   LeJIT emulates has the function PyFrame_New made it, whose module is
   its globals' __name__. */
static PyObject *original_getframemodulename = NULL;

static PyObject *
le_getframemodulename(PyObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"depth", NULL};
    int depth = 0;
    PyFrameObject *f;
    PyObject *func, *r = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "|i:_getframemodulename",
                                     kwlist, &depth)) {
        PyErr_Clear();
        r = PyObject_Call(original_getframemodulename, args, kwds);
        if (r != NULL) { /* never: both refuse the same arguments */
            Py_DECREF(r);
            PyErr_BadArgument();
        }
        return NULL;
    }
    if (PySys_Audit("sys._getframemodulename", "i", depth) < 0)
        return NULL;
    f = linked_frame(depth < 0 ? 0 : depth, NULL, false);
    if (f == NULL) {
        if (PyErr_Occurred())
            return NULL;
        Py_RETURN_NONE;
    }
    func = LE_FRAME_FUNCOBJ(le_frame_of(f));
    if (func != NULL && PyFunction_Check(func)) {
        r = PyFunction_GetModule(func);
        if (r == NULL) {
            PyErr_Clear();
            r = Py_None;
        }
    }
    Py_INCREF(r);
    Py_DECREF(f);
    return r;
}

static PyMethodDef le_getframemodulename_def = {
    "_getframemodulename", (PyCFunction)(void (*)(void))le_getframemodulename,
    METH_VARARGS | METH_KEYWORDS,
    "_getframemodulename(depth=0) -> str or None\n\n"
    "Return the name of the module of a frame on the call stack, counting\n"
    "frames of code compiled by LeJIT (emulated)."};

static void
getframemodulename_init(PyObject *sysmod)
{
    PyObject *name, *fn = NULL;
    original_getframemodulename =
        PyObject_GetAttrString(sysmod, "_getframemodulename");
    if (original_getframemodulename == NULL) {
        PyErr_Clear();
        return;
    }
    name = PyUnicode_FromString("sys");
    if (name != NULL)
        fn = PyCFunction_NewEx(&le_getframemodulename_def, NULL, name);
    if (fn == NULL ||
        PyObject_SetAttrString(sysmod, "_getframemodulename", fn) < 0)
        PyErr_Print();
    Py_XDECREF(fn);
    Py_XDECREF(name);
}
#endif

static PyFrameObject *
root_copy(PyFrameObject *f);
static bool
capi_compiled_innermost(PyThreadState *ts);
static PyObject *
visit_innermost(const visited_frame_t *v, void *unused);

/* set while a frame is found: the C API calls made meanwhile are
   CPython's own */
static _Thread_local int capi_finding LE_FAST_TLS;

/* For the length of one call that reads the thread's frames itself (C's
   readers, the warnings module, the frame builtins): the innermost frame
   Python sees is made a frame object and made the thread's current frame,
   and with LINK_ALL every frame out from it is linked to the next by
   f_back too, as tstate's chain would have them; frames_unlinked puts it
   all back. LINK_LOCALS: the innermost frame's locals are its compiled
   frame's now; LINK_COPY_ROOT: a real frame compiled code runs is given
   to the call as a copy with them, which the call may write. Any
   exception set stays. */
#define LINK_ALL 1
#define LINK_LOCALS 2
#define LINK_COPY_ROOT 4
typedef struct {
    le_frame_t *saved;  /* the thread's current frame before */
    PyFrameObject *top; /* the innermost frame (a reference), or NULL */
    PyObject *undo;     /* the links to put back (restore_links), or NULL */
    /* where the call reads the frame's interpreter frame itself, the
       shadow of a running compiled frame's words it reads */
    shadow_t sh;
} linked_t;

static void
frames_linked(linked_t *l, int how)
{
    PyThreadState *ts = PyThreadState_GET();
    PyObject *t, *v, *tb;
    l->saved = le_frame_current(ts);
    l->sh.f = NULL;
    l->top = NULL;
    l->undo = NULL;
    PyErr_Fetch(&t, &v, &tb);
    capi_finding++;
    if (!(how & LINK_ALL)) {
        l->top = (PyFrameObject *)pvisitframes(visit_innermost, NULL);
        if (l->top == (PyFrameObject *)Py_None)
            l->top = NULL;
    }
    else if ((l->undo = PyList_New(0)) != NULL)
        l->top = linked_frame(0, l->undo, false);
    if (l->top != NULL && (how & LINK_COPY_ROOT) && runs_compiled(l->top))
        l->top = root_copy(l->top);
    else if (l->top != NULL) {
        view_sync(l->top, VIEW_PLACE | (how & (LINK_LOCALS | LINK_COPY_ROOT)
                                            ? VIEW_LOCALS
                                            : 0));
#if LE_HAS_INTERPRETER_FRAME
        if (how & (LINK_LOCALS | LINK_COPY_ROOT))
            shadow_begin(l->top, &l->sh);
#endif
    }
    if (l->top != NULL && le_frame_of(l->top) != l->saved)
        le_pyframe_make_current(ts, l->top);
    capi_finding--;
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
}

static int
frames_unlinked(linked_t *l)
{
    int r;
    le_frame_set_current(PyThreadState_GET(), l->saved);
    if (l->top != NULL && le_frame_of(l->top) != l->saved)
        le_pyframe_current_end(l->top);
    r = shadow_end(&l->sh);
    if (l->undo != NULL) {
        restore_links(l->undo);
        Py_DECREF(l->undo);
    }
    return r;
}

/* fn(arg) run with every frame linked and the innermost current
   (frames_linked), for the signal handlers ceval would run here
   (pyruntime.c:le_eval_breaker_handler): a handler is given the frame the
   signal landed in */
int
le_with_frames_linked(int (*fn)(void *), void *arg)
{
    linked_t l = {NULL, NULL, NULL};
    bool compiled = capi_compiled_innermost(PyThreadState_GET());
    int r;
    if (compiled)
        frames_linked(&l, LINK_ALL);
    r = fn(arg);
    if (compiled && frames_unlinked(&l) < 0)
        r = -1;
    Py_XDECREF(l.top);
    return r;
}

/* _warnings.warn walks tstate->frame in C: it runs with the compiled
   frames over the current real frame emulated and current. */
static PyObject *original_warn = NULL;
DEFINEVAR PyCFunction le_c_warn = NULL;

DEFINEFN
PyObject *
le_warn_with_frames(PyObject *warn, PyObject *args, PyObject *kwds)
{
    linked_t l;
    PyObject *result;
    frames_linked(&l, LINK_ALL);
    result = PyObject_Call(warn, args, kwds);
    if (frames_unlinked(&l) < 0)
        Py_CLEAR(result);
    Py_XDECREF(l.top);
    return result;
}

static PyObject *
le_warn(PyObject *self, PyObject *args, PyObject *kwds)
{
    (void)self;
    return le_warn_with_frames(original_warn, args, kwds);
}

/* A warning C raises (_warnings.c:setup_context) names the frame
   PyThreadState_GetFrame gives at the line PyFrame_GetLineNumber reads
   from its fields, so under compiled code the frame or line is wrong: C
   inside CPython may see the innermost real frame (tstate's own), and a
   frame LeCode_Run runs reads as at its first line. C shows the finished
   message through warnings._showwarnmsg while the compiled frames are
   still on the stack, so a replacement of it puts the place right, as
   sys._getframe would see it, before the original shows it. Only a message
   naming the place C could have found (in the real frame or the true one,
   at the line its fields give), with no source line given, is changed. The
   filters and the registries were applied at the place C found, the true
   one where C's warnings can find it (capi_err_warnex). */
static PyObject *original_showwarnmsg = NULL;
/* the message's attribute names, interned once: a name made for each
   lookup is kept by the type's attribute cache */
static PyObject *msg_line, *msg_filename, *msg_lineno, *msg_module;

/* the thread's innermost frame as sys._getframe sees it: its code,
   globals, current line (None if not known), and its frame object if it
   is a real frame */
struct warning_frame_s {
    PyFrameObject *frame;
    PyCodeObject *code;
    PyObject *globals;
    PyObject *line;
};

static PyObject *
visit_warning_frame(const visited_frame_t *v, void *data)
{
    struct warning_frame_s *in = (struct warning_frame_s *)data;
    in->frame = v->frame != NULL ? visited_object(v) : NULL;
    if (v->code == NULL) {
        in->code = le_frame_code(v->frame);
        in->globals = le_frame_globals(v->frame);
    }
    else {
        in->code = (PyCodeObject *)v->code;
        in->globals = visited_globals(v);
    }
    if (in->frame != NULL)
        in->line = frame_get_lineno(in->frame, NULL);
    else if (v->lasti >= 0)
        in->line = line_object(PyCode_Addr2Line(in->code, v->lasti));
    else
        Py_INCREF(Py_None), in->line = Py_None;
    return Py_None;
}

struct origin_s {
    le_frame_t *own;
    int depth;
    PyObject *list;
};

static PyObject *
visit_origin_frame(const visited_frame_t *v, void *data)
{
    struct origin_s *o = (struct origin_s *)data;
    PyCodeObject *code = (PyCodeObject *)v->code;
    PyObject *info;
    int lasti = v->lasti;
    if (v->rec == NULL && (v->frame == o->own || !le_frame_complete(v->frame)))
        return NULL;
    if (lasti < 0 && v->frame != NULL)
        lasti = le_frame_lasti(v->frame);
    info = Py_BuildValue(
        "OiO", code->co_filename,
        lasti < 0 ? code->co_firstlineno : PyCode_Addr2Line(code, lasti),
        code->co_name);
    if (info == NULL || PyList_Append(o->list, info) < 0) {
        Py_XDECREF(info);
        return Py_None;
    }
    Py_DECREF(info);
    return PyList_GET_SIZE(o->list) < o->depth ? NULL : Py_None;
}

/* The origin CPython's coroutine records at its call while
   sys.set_coroutine_origin_tracking_depth is 'depth': (file, line,
   function) of each frame out from the one that called it, but its own
   'own', read from the walk, making no frame object. A new reference, or
   NULL with an exception. */
DEFINEFN PyObject *
le_coro_origin(le_frame_t *own, int depth)
{
    struct origin_s o = {own, depth, PyList_New(0)};
    PyObject *r;
    if (o.list == NULL)
        return NULL;
    pvisitframes(visit_origin_frame, &o);
    r = PyErr_Occurred() ? NULL : PyList_AsTuple(o.list);
    Py_DECREF(o.list);
    return r;
}

/* the module a warning names for a frame's globals, as setup_context
   finds it */
static PyObject *
warning_module(PyObject *globals)
{
    PyObject *name = PyDict_GetItemString(globals, "__name__");
    if (name != NULL && PyUnicode_Check(name)) {
        Py_INCREF(name);
        return name;
    }
    return PyUnicode_FromString("<string>");
}

/* whether a message's attribute equals 'expected': -1 with an exception
   set if it can't be read */
static int
message_attr_is(PyObject *msg, PyObject *name, PyObject *expected)
{
    PyObject *value = PyObject_GetAttr(msg, name);
    int r;
    if (value == NULL)
        return -1;
    r = PyObject_RichCompareBool(value, expected, Py_EQ);
    Py_DECREF(value);
    return r;
}

/* whether the message names 'f' at the line its fields give: -1 with an
   exception set if it can't be read */
static int
names_fields_place(PyObject *msg, PyFrameObject *f)
{
    PyObject *line;
    int r = message_attr_is(msg, msg_filename,
                            le_frame_code(le_frame_of(f))->co_filename);
    if (r != 1)
        return r;
    if ((line = PyLong_FromLong(PyFrame_GetLineNumber(f))) == NULL)
        return -1;
    r = message_attr_is(msg, msg_lineno, line);
    Py_DECREF(line);
    return r;
}

static int
correct_place(PyObject *msg, PyFrameObject *real, struct warning_frame_s *top)
{
    PyObject *real_mod = NULL, *top_mod = NULL, *line;
    PyObject *real_globals = le_frame_globals(le_frame_of(real));
    bool found_top = false;
    int r, same;
    if (top->line == Py_None)
        return 0;
    if ((line = PyObject_GetAttr(msg, msg_line)) == NULL)
        return -1;
    same = line != Py_None;
    Py_DECREF(line);
    if (same)
        return 0; /* a source line given: not setup_context's */
    /* already the true place */
    if ((same = message_attr_is(msg, msg_filename, top->code->co_filename)) ==
        1)
        same = message_attr_is(msg, msg_lineno, top->line);
    if (same != 0)
        return same < 0 ? -1 : 0;
    if ((same = names_fields_place(msg, real)) == 0 && top->frame != NULL &&
        top->frame != real) {
        found_top = true;
        same = names_fields_place(msg, top->frame);
    }
    if (same != 1)
        return same < 0 ? -1 : 0;
    if (PyObject_SetAttr(msg, msg_filename, top->code->co_filename) < 0 ||
        PyObject_SetAttr(msg, msg_lineno, top->line) < 0)
        return -1;
    if (found_top || real_globals == top->globals)
        return 0;
    /* a message with the module, where WarningMessage has one */
    r = -1;
    if ((real_mod = warning_module(real_globals)) != NULL &&
        (top_mod = warning_module(top->globals)) != NULL &&
        (same = message_attr_is(msg, msg_module, real_mod)) >= 0)
        r = same == 1 ? PyObject_SetAttr(msg, msg_module, top_mod) : 0;
    Py_XDECREF(real_mod);
    Py_XDECREF(top_mod);
    return r;
}

static PyObject *
le_showwarnmsg(PyObject *self, PyObject *msg)
{
    /* the thread's own innermost frame, as C inside CPython may read it */
    le_frame_t *f = le_frame_current(PyThreadState_GET());
    PyFrameObject *real = NULL;
    struct warning_frame_s top = {NULL, NULL, NULL, NULL};
    (void)self;
    while (f != NULL && !le_frame_complete(f)) f = le_frame_back(f);
    if (f != NULL && (real = le_frame_object(f)) == NULL)
        return PyErr_Occurred() ? NULL : PyErr_NoMemory();
    if (real != NULL)
        pvisitframes(visit_warning_frame, &top);
    if (top.code != NULL) {
        int err = top.line == NULL ? -1 : correct_place(msg, real, &top);
        Py_XDECREF(top.line);
        /* a message without the attributes (a WarningMessage without the
           module, before 3.15) is shown as it is */
        if (err < 0 && !PyErr_ExceptionMatches(PyExc_AttributeError))
            return NULL;
        PyErr_Clear();
    }
    return PyObject_CallFunctionObjArgs(original_showwarnmsg, msg, NULL);
}

static PyMethodDef le_showwarnmsg_def = {"_showwarnmsg", le_showwarnmsg,
                                         METH_O, NULL};

/* locals, vars, dir, eval and exec read their caller's frame through
   PyEval_GetFrame, which is tstate->frame. Called from compiled code
   (through a meta of each: code naming them is left to the interpreter,
   mergepoints.c, but they are reached by other names), they run as warn
   does, with the calling frame emulated, its locals in, and current. A
   real frame LeCode_Run runs stands in as a copy with its locals now. */
#define N_FRAME_BUILTINS 5
static const char *const frame_builtin_names[N_FRAME_BUILTINS] = {
    "locals", "vars", "dir", "eval", "exec"};
static PyMethodDef *frame_builtins[N_FRAME_BUILTINS];

static PyObject *
frame_get_back(PyFrameObject *frame, void *closure);

static PyFrameObject *
root_copy(PyFrameObject *f)
{
    run_entry_t e;
    struct root_lasti_s r = {f, -1};
    PyFrameObject *c;
    frame_level_t *lv;
    char *own;
    bool found;
    if (!run_of_frame(le_frame_of(f), &e) ||
        (own = entry_own_base(&e)) == NULL)
        return f;
    c = psyco_build_pyframe(le_pyframe_code(f),
                            le_frame_globals(le_frame_of(f)),
                            le_frame_function(le_frame_of(f)));
    if (c == NULL)
        OUT_OF_MEMORY();
    lv = running_level(f);
    found = lv != NULL &&
            level_values(lv, le_frame_args(le_frame_of(c)), (PyObject *)f);
    if (lv != NULL)
        rec_tidy(lv->rec);
    if (!found) {
        Py_DECREF(c);
        return f;
    }
    le_frame_words_own(le_frame_of(c), n_locals_plus(le_pyframe_code(f)));
    found = pvisitframes(visit_root_lasti, &r) != NULL;
    le_frame_set_lasti(le_frame_of(c), found ? le_lasti_of(r.lasti) : -1);
    c->f_back = (PyFrameObject *)frame_get_back(f, NULL);
    if (c->f_back == NULL) {
        PyErr_Clear();
    }
    else if ((PyObject *)c->f_back == Py_None) {
        Py_DECREF(Py_None);
        c->f_back = NULL;
    }
    Py_DECREF(f);
    return c;
}

static PyObject *
cimpl_with_frame(long which, PyObject *self, PyObject *args)
{
    PyMethodDef *ml = frame_builtins[which];
    int flags = ml->ml_flags & ~(METH_CLASS | METH_STATIC | METH_COEXIST);
    Py_ssize_t n = args == NULL ? 0 : PyTuple_GET_SIZE(args);
    linked_t l = {NULL, NULL, NULL};
    bool reads = which == 0 || n < (which >= 3 ? 2 : 1);
    PyObject *result;
    /* locals always reads the frame; vars and dir with no argument, eval
       and exec with no globals */
    if (reads)
        frames_linked(&l, LINK_ALL | LINK_COPY_ROOT);
    switch (flags) {
        case METH_NOARGS:
            result = ml->ml_meth(self, NULL);
            break;
        case METH_VARARGS:
            result = ml->ml_meth(self, args);
            break;
        case METH_FASTCALL:
            result = ((_PyCFunctionFast)(void (*)(void))ml->ml_meth)(
                self, &PyTuple_GET_ITEM(args, 0), n);
            break;
        case METH_FASTCALL | METH_KEYWORDS:
            result =
                ((_PyCFunctionFastWithKeywords)(void (*)(void))ml->ml_meth)(
                    self, &PyTuple_GET_ITEM(args, 0), n, NULL);
            break;
        default:
            PyErr_SetString(PyExc_SystemError,
                            "LeJIT: unexpected builtin form");
            result = NULL;
    }
    if (reads && frames_unlinked(&l) < 0)
        Py_CLEAR(result);
    Py_XDECREF(l.top);
    return result;
}

/* exec can change a mutable local (a virtual list, say) through the
   locals mapping, so each virtual local is made a real object first */
static bool
locals_made_real(PsycoObject *po)
{
    int i, n = n_locals_plus(po->pr.co);
    for (i = 0; i < n; i++) {
        vinfo_t *v = LOC_LOCALS_PLUS[i];
        if (v != NULL && is_virtualtime(v->source) && !compute_vinfo(v, po))
            return false;
    }
    return true;
}

#define FRAME_META(i)                                                       \
    static vinfo_t *meta_with_frame##i(PsycoObject *po, vinfo_t *vself,     \
                                       vinfo_t *vargs)                      \
    {                                                                       \
        if (!po->pr.inline_depth && !locals_made_real(po))                  \
            return NULL;                                                    \
        if (vargs == NULL)                                                  \
            return psyco_generic_call(po, cimpl_with_frame,                 \
                                      CfCommonNewRefPyObject, "lvl",        \
                                      (long)(i), vself, 0L);                \
        return psyco_generic_call(po, cimpl_with_frame,                     \
                                  CfCommonNewRefPyObject, "lvv", (long)(i), \
                                  vself, vargs);                            \
    }
FRAME_META(0)
FRAME_META(1)
FRAME_META(2)
FRAME_META(3)
FRAME_META(4)
#undef FRAME_META
/* dir(x) reads no frame: of a virtual or compact instance it is compiled,
   else dir's own */
static vinfo_t *
meta_dir(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    vinfo_t *r;
    if (vargs == NULL || PsycoTuple_Load(vargs) != 1)
        return meta_with_frame2(po, vself, vargs);
    r = PsycoBuiltin_DirOf(po, PsycoTuple_GET_ITEM(vargs, 0));
    if (r != NULL || PycException_Occurred(po))
        return r;
    return psyco_generic_call(po, cimpl_with_frame, CfCommonNewRefPyObject,
                              "lvv", 2L, vself, vargs);
}
static void *const frame_metas[N_FRAME_BUILTINS] = {
    meta_with_frame0, meta_with_frame1, meta_dir, meta_with_frame3,
    meta_with_frame4};

static void
frame_builtins_init(void)
{
    PyObject *b = PyEval_GetBuiltins();
    int i;
    for (i = 0; i < N_FRAME_BUILTINS; i++) {
        PyObject *fn =
            b == NULL ? NULL : PyDict_GetItemString(b, frame_builtin_names[i]);
        if (fn == NULL || !PyCFunction_Check(fn))
            continue;
        frame_builtins[i] = ((PyCFunctionObject *)fn)->m_ml;
        Psyco_DefineMeta(frame_builtins[i]->ml_meth, frame_metas[i]);
    }
}

/* a replacement of a module's C function takes the original's docstring,
   so its text signature, and is bound to the module as the original is */
static PyObject *
replacement_new(PyMethodDef *def, PyObject *mod, PyObject *original)
{
    PyObject *name;
    PyObject *fn;
    if (original == NULL)
        return NULL;
    if (PyCFunction_Check(original))
        def->ml_doc = ((PyCFunctionObject *)original)->m_ml->ml_doc;
    name = PyModule_GetNameObject(mod);
    if (name == NULL)
        return NULL;
    fn = PyCFunction_NewEx(def, mod, name);
    Py_DECREF(name);
    return fn;
}

static PyMethodDef le_warn_def = {"warn", (PyCFunction)(void (*)(void))le_warn,
                                  METH_VARARGS | METH_KEYWORDS, NULL};

/* replaces warn in _warnings and, if imported, warnings, and warnings'
   _showwarnmsg */
static void
warn_init(void)
{
    PyObject *mod = PyImport_ImportModule("_warnings"), *fn, *w;
    if (mod == NULL) {
        PyErr_Clear(); /* no C warnings: warnings.py walks sys._getframe */
        return;
    }
    original_warn = PyObject_GetAttrString(mod, "warn");
    /* a _warnings imported again later has the same C function, which
       compiled code calls with the frames too (pmethodobject.c) */
    if (original_warn != NULL && PyCFunction_Check(original_warn))
        le_c_warn = PyCFunction_GET_FUNCTION(original_warn);
    fn = replacement_new(&le_warn_def, mod, original_warn);
    if (original_warn == NULL || fn == NULL ||
        PyObject_SetAttrString(mod, "warn", fn) < 0)
        PyErr_Print();
    w = PyDict_GetItemString(PyImport_GetModuleDict(), "warnings");
    if (w != NULL && fn != NULL) {
        PyObject *cur = PyObject_GetAttrString(w, "warn");
        if (cur == original_warn && PyObject_SetAttrString(w, "warn", fn) < 0)
            PyErr_Print();
        Py_XDECREF(cur);
        PyErr_Clear();
    }
    Py_XDECREF(fn);
    Py_DECREF(mod);
    /* C shows its warnings through warnings._showwarnmsg, which it looks
       up in sys.modules['warnings'] each time */
    if (w != NULL && (msg_line = PyUnicode_InternFromString("line")) != NULL &&
        (msg_filename = PyUnicode_InternFromString("filename")) != NULL &&
        (msg_lineno = PyUnicode_InternFromString("lineno")) != NULL &&
        (msg_module = PyUnicode_InternFromString("module")) != NULL &&
        (original_showwarnmsg = PyObject_GetAttrString(w, "_showwarnmsg")) !=
            NULL &&
        (fn = replacement_new(&le_showwarnmsg_def, w, original_showwarnmsg)) !=
            NULL) {
        if (PyObject_SetAttrString(w, "_showwarnmsg", fn) < 0)
            PyErr_Print();
        Py_DECREF(fn);
    }
    PyErr_Clear();
}

/* A running coroutine of a body started by its await (psyco_coros_realise)
   holds the exception its body is handling, which compiled code keeps in
   the thread's: each one in 'args' is lent it while 'on', for
   gc.get_referents to visit, if its body is in a handler */
static void
coros_exc_lend(PyObject *args, int on)
{
    Py_ssize_t i, n = PyTuple_GET_SIZE(args);
    for (i = 0; i < n; i++) {
        PyGenObject *gen = (PyGenObject *)PyTuple_GET_ITEM(args, i);
        _PyErr_StackItem *e = &gen->gi_exc_state;
        PyObject *lasti, *type, *value, *tb;
        PyCodeObject *co;
        frame_level_t *lv = NULL;
        le_frame_rec_t *r;
        int k;
        long pos;
        if (!PyCoro_CheckExact(gen))
            continue;
        /* running compiled: suspended, ended or gone on in ceval, no
           record holds it */
        for (r = le_frame_records; r != NULL && lv == NULL; r = r->next)
            for (k = 0; k <= LE_INLINE_DEPTH; k++)
                if (r->level[k].frame != NULL &&
                    r->level[k].coro == (PyObject *)gen) {
                    lv = &r->level[k];
                    break;
                }
        if (lv == NULL)
            continue;
        if (!on) {
#if LE_HAS_EXC_INFO_VALUE_ONLY
            Py_CLEAR(e->exc_value);
#else
            Py_CLEAR(e->exc_type);
            Py_CLEAR(e->exc_value);
            Py_CLEAR(e->exc_traceback);
#endif
            continue;
        }
        lasti = frame_get_lasti(lv->frame, NULL);
        pos = lasti == NULL ? -1 : PyLong_AsLong(lasti);
        Py_XDECREF(lasti);
        PyErr_Clear();
        co = le_pyframe_code(lv->frame);
#if LE_HAS_EXCEPTION_TABLE
        if (pos < 0 || psyco_handled_saved(co, (int)pos) < 0)
            continue;
#else
        if (pos < 0 || !psyco_in_handler(co, (int)pos))
            continue;
#endif
        le_exc_info_topmost(PyThreadState_GET(), &type, &value, &tb);
        if (value == NULL || value == Py_None)
            continue;
        Py_INCREF(value);
#if LE_HAS_EXC_INFO_VALUE_ONLY
        e->exc_value = value;
#else
        Py_XINCREF(type);
        Py_XINCREF(tb);
        e->exc_type = type;
        e->exc_value = value;
        e->exc_traceback = tb;
#endif
    }
}

/* A generator or coroutine that compiled code runs has its locals where
   the compiled code keeps them. Where the gc visits a running one's frame
   (not LE_HAS_RUNNING_STACK_HIDDEN), they are lent to its frame for a gc
   call that visits it (le_get_referents, le_get_referrers), and what the
   frame held goes back after: a real frame LeCode_Run runs, and a frame
   compiled code runs a body on, or realised as a coroutine's. */
typedef struct {
    le_frame_t *frame;
    int n;
    PyObject **held;     /* NOT_LENT where the word stays the frame's */
    PyFrameObject *made; /* the frame object made for the call, or NULL */
} lent_t;
static char not_lent;
#define NOT_LENT ((PyObject *)&not_lent)

#if !LE_HAS_RUNNING_STACK_HIDDEN
static void
lend_locals(lent_t **lent, int *nlent, int *cap, le_frame_t *frame, char *base,
            int own, PyFrameObject *made)
{
    PyCodeObject *co = le_frame_code(frame);
    int i, n = le_code_nlocals(co);
    PyObject **values;
    if (n == 0 || le_grow(lent, cap, *nlent + 1, 8, sizeof **lent) < 0 ||
        (values = PyMem_Malloc(n_locals_plus(co) * sizeof(PyObject *) + 1)) ==
            NULL) {
        Py_XDECREF(made);
        return;
    }
    if (!base_locals(base, own, co, values, NULL)) {
        PyMem_Free(values);
        Py_XDECREF(made);
        return;
    }
    for (i = n; i < n_locals_plus(co); i++) Py_XDECREF(values[i]);
    /* the cells are the frame's own; an unknown local stays as it is */
    for (i = 0; i < n; i++) {
        PyObject *v = values[i];
        if (v == NULL) {
            values[i] = NOT_LENT;
            continue;
        }
        values[i] = le_frame_word_take(frame, i);
        le_frame_word_put(frame, i, v);
    }
    (*lent)[*nlent].frame = frame;
    (*lent)[*nlent].n = n;
    (*lent)[*nlent].held = values;
    (*lent)[*nlent].made = made;
    (*nlent)++;
}
#endif

static lent_t *
running_locals_lend(int *nlent)
{
    lent_t *lent = NULL;
    *nlent = 0;
#if !LE_HAS_RUNNING_STACK_HIDDEN
    int cap = 0;
    le_thread_state *t;
    run_entry_t e;
    bool found;
    le_frame_rec_t *r;
    int k;
    FOR_EACH_RUN(t, e, found)
    {
        le_frame_t *frame = entry_frame(&e);
        char *own;
        if (!e.fr->resumed && frame != NULL && le_frame_is_gen(frame) &&
            (own = entry_own_base(&e)) != NULL)
            lend_locals(&lent, nlent, &cap, frame, own, 0, NULL);
    }
    for (r = le_frame_records; r != NULL; r = r->next)
        for (k = 0; k <= LE_INLINE_DEPTH; k++) {
            frame_level_t *lv = &r->level[k];
            if (lv->frame != NULL && lv->coro != NULL)
                lend_locals(&lent, nlent, &cap, le_frame_of(lv->frame),
                            r->base, k, NULL);
        }
    /* the running bodies of real generators, found on their threads: the
       frame object CPython's generator always has is made for the call
       where there is none yet */
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t)) {
        le_walk_t wk;
        bool more;
        for (more = le_walk_first(&wk, t->tstate, t); more;
             more = le_walk_next(&wk)) {
            frame_level_t *lv;
            le_gen_words_t *w;
            PyFrameObject *made;
            if (wk.rec == NULL || wk.level != wk.rec->count - 1 ||
                wk.rec->co == NULL || !is_body_code(wk.rec->co))
                continue;
            if ((lv = level_find(wk.base, 0)) != NULL) {
                if (lv->coro == NULL)
                    lend_locals(&lent, nlent, &cap, le_frame_of(lv->frame),
                                wk.base, 0, NULL);
            }
            else if ((w = body_words(wk.base)) != NULL &&
                     (made = le_gen_body_frame(w, NULL)) != NULL)
                lend_locals(&lent, nlent, &cap, le_frame_of(made), wk.base, 0,
                            made);
            else
                PyErr_Clear();
        }
    }
#endif
    return lent;
}

static void
running_locals_return(lent_t *lent, int nlent)
{
    int k, i;
    /* last lent first, should a frame have been lent twice */
    for (k = nlent - 1; k >= 0; k--) {
        for (i = 0; i < lent[k].n; i++) {
            PyObject *v = lent[k].held[i];
            if (v == NOT_LENT)
                continue;
            v = le_frame_word_take(lent[k].frame, i);
            le_frame_word_put(lent[k].frame, i, lent[k].held[i]);
            Py_XDECREF(v);
        }
        PyMem_Free(lent[k].held);
        Py_XDECREF(lent[k].made);
    }
    PyMem_Free(lent);
}

/* gc.get_referents visits a frame's f_localsplus in C, where CPython
   visits them for the frame (a running one's too, if its frame object is
   its frame): a frame given to it gets its locals now first, and is
   marked running for the call if it stands for a call compiled code runs
   (stands_for_running) */
static PyObject *original_get_referents = NULL;

static PyObject *
le_get_referents(PyObject *self, PyObject *args)
{
    Py_ssize_t i, n = PyTuple_GET_SIZE(args);
    PyObject *result, *asked = args;
    lent_t *lent;
    int nlent;
    int *old = PyMem_Malloc(n * sizeof(int) + 1);
#if !LE_HAS_INTERPRETER_FRAME
    /* CPython visits a frame's words running or not: a running compiled
       frame's are given as its shadow's (shadow_begin) */
    shadow_t *sh = PyMem_Malloc(n * sizeof(shadow_t) + 1);
    PyObject *given = PyTuple_New(n);
    if (sh == NULL || given == NULL) {
        PyMem_Free(old);
        PyMem_Free(sh);
        Py_XDECREF(given);
        return PyErr_NoMemory();
    }
#endif
    if (old == NULL)
        return PyErr_NoMemory();
    for (i = 0; i < n; i++) {
        PyFrameObject *f = (PyFrameObject *)PyTuple_GET_ITEM(args, i);
        old[i] = INT_MIN; /* not marked */
#if !LE_HAS_INTERPRETER_FRAME
        sh[i].f = NULL;
        Py_INCREF(f);
        PyTuple_SET_ITEM(given, i, (PyObject *)f);
#endif
        if (!PyFrame_Check(f))
            continue;
        view_sync(f, VIEW_LOCALS);
        if (stands_for_running(f))
            old[i] = le_pyframe_mark_running(f);
#if !LE_HAS_INTERPRETER_FRAME
        else if (shadow_begin(f, &sh[i]) != f) {
            PyFrameObject *shadow = (PyFrameObject *)sh[i].mem;
            Py_INCREF(shadow);
            PyTuple_SET_ITEM(given, i, (PyObject *)shadow);
            Py_DECREF(f);
        }
#endif
    }
#if !LE_HAS_INTERPRETER_FRAME
    args = given;
#endif
    lent = running_locals_lend(&nlent);
    coros_exc_lend(args, 1);
    result = PyObject_Call(original_get_referents, args, NULL);
    coros_exc_lend(args, 0);
    running_locals_return(lent, nlent);
#if !LE_HAS_INTERPRETER_FRAME
    Py_DECREF(given);
    for (i = n - 1; i >= 0; i--)
        if (shadow_end(&sh[i]) < 0)
            Py_CLEAR(result);
    PyMem_Free(sh);
#endif
    for (i = 0; i < n; i++)
        if (old[i] != INT_MIN)
            le_pyframe_unmark_running(
                (PyFrameObject *)PyTuple_GET_ITEM(asked, i), old[i]);
    PyMem_Free(old);
    return result;
}

static PyMethodDef le_get_referents_def = {"get_referents", le_get_referents,
                                           METH_VARARGS, NULL};

/* gc.get_objects and gc.get_referrers find a running coroutine, and a
   function's __name__ and __qualname__ are copied into its coroutine when
   it is made: each realises the coroutines of the bodies started by
   their awaits first (psyco_coros_realise) */
static PyObject *original_get_objects = NULL, *original_get_referrers = NULL;

static PyObject *
le_get_objects(PyObject *self, PyObject *args, PyObject *kwds)
{
    psyco_coros_realise();
    return PyObject_Call(original_get_objects, args, kwds);
}

/* get_referrers leaves out the tuple of arguments it was called with, but
   would find another: each calls the original as it was called */
static PyObject *
le_get_referrers(PyObject *self, PyObject *args)
{
    int nlent;
    lent_t *lent;
    PyObject *result;
    psyco_coros_realise();
    lent = running_locals_lend(&nlent);
    result = PyObject_Call(original_get_referrers, args, NULL);
    running_locals_return(lent, nlent);
    return result;
}

static PyObject *
le_get_referrers_fast(PyObject *self, PyObject *const *args, Py_ssize_t nargs)
{
    int nlent;
    lent_t *lent;
    PyObject *result;
    psyco_coros_realise();
    lent = running_locals_lend(&nlent);
#if LE_HAS_VECTORCALL
    result = PyObject_Vectorcall(original_get_referrers, args, nargs, NULL);
#else
    result =
        _PyObject_FastCall(original_get_referrers, (PyObject **)args, nargs);
#endif
    running_locals_return(lent, nlent);
    return result;
}

static PyMethodDef le_get_objects_def = {
    "get_objects", (PyCFunction)(void (*)(void))le_get_objects,
    METH_VARARGS | METH_KEYWORDS, NULL};
static PyMethodDef le_get_referrers_def = {"get_referrers", le_get_referrers,
                                           METH_VARARGS, NULL};
static PyMethodDef le_get_referrers_fast_def = {
    "get_referrers", (PyCFunction)(void (*)(void))le_get_referrers_fast,
    METH_FASTCALL, NULL};

static PyGetSetDef *func_name_cpython[2];

static int
le_func_set_name(PyObject *op, PyObject *value, void *closure)
{
    psyco_coros_realise();
    return func_name_cpython[0]->set(op, value, closure);
}

static int
le_func_set_qualname(PyObject *op, PyObject *value, void *closure)
{
    psyco_coros_realise();
    return func_name_cpython[1]->set(op, value, closure);
}

static PyGetSetDef func_name_getset[2];

static void
coros_realised_init(PyObject *gcmod)
{
    static const char *names[2] = {"__name__", "__qualname__"};
    static const setter sets[2] = {le_func_set_name, le_func_set_qualname};
    PyObject *fn;
    int i;
    original_get_objects = PyObject_GetAttrString(gcmod, "get_objects");
    fn = original_get_objects == NULL
             ? NULL
             : replacement_new(&le_get_objects_def, gcmod,
                               original_get_objects);
    if (fn == NULL || PyObject_SetAttrString(gcmod, "get_objects", fn) < 0)
        PyErr_Print();
    Py_XDECREF(fn);
    original_get_referrers = PyObject_GetAttrString(gcmod, "get_referrers");
    fn = original_get_referrers == NULL
             ? NULL
             : replacement_new(
                   PyCFunction_Check(original_get_referrers) &&
                           (PyCFunction_GET_FLAGS(original_get_referrers) &
                            METH_FASTCALL)
                       ? &le_get_referrers_fast_def
                       : &le_get_referrers_def,
                   gcmod, original_get_referrers);
    if (fn == NULL || PyObject_SetAttrString(gcmod, "get_referrers", fn) < 0)
        PyErr_Print();
    Py_XDECREF(fn);
    for (i = 0; i < 2; i++) {
        func_name_getset[i].set = sets[i];
        func_name_cpython[i] =
            getset_replace(&PyFunction_Type, names[i], &func_name_getset[i]);
    }
}

static void
get_referents_init(void)
{
    PyObject *mod = PyImport_ImportModule("gc"), *fn;
    if (mod == NULL) {
        PyErr_Print();
        return;
    }
    original_get_referents = PyObject_GetAttrString(mod, "get_referents");
    fn = replacement_new(&le_get_referents_def, mod, original_get_referents);
    if (fn == NULL || PyObject_SetAttrString(mod, "get_referents", fn) < 0)
        PyErr_Print();
    Py_XDECREF(fn);
    coros_realised_init(mod);
    Py_DECREF(mod);
}

#ifdef PyFrameLocalsProxy_Check
/* Every way into PEP 667's frame-locals proxy, its slots and its methods,
   runs on a shadow of a running compiled frame's words (shadow_begin), or
   exposes a generator's body's frame first (expose): the proxy itself
   reads and writes the frame object's locals. Its methods' functions are
   read from their PyMethodDef at each call, so they are replaced there. */
static void
expose_proxy(PyObject *o, int write, shadow_t *sh)
{
    PyFrameObject *f;
    sh->f = NULL;
    if (!PyFrameLocalsProxy_Check(o))
        return;
    f = ((PyFrameLocalsProxyObject *)o)->frame;
    if (is_shadowed(f))
        return;
    shadow_begin(f, sh);
    if (sh->f == NULL)
        expose(f, write);
}

static struct {
    reprfunc tp_repr;
    richcmpfunc tp_richcompare;
    getiterfunc tp_iter;
    binaryfunc nb_or, nb_inplace_or;
    objobjproc sq_contains;
    lenfunc mp_length;
    binaryfunc mp_subscript;
    objobjargproc mp_ass_subscript;
} proxy_slots;

/* each exposes its frames ('exposes') and runs CPython's ('call') as one
   read (view_begin, view_end). Another interpreter, which runs nothing
   compiled and has a GIL and an allocator of its own, runs CPython's
   alone: the reads are shared state of the main one. */
/* a slot's outcome where a write through the proxy failed: its error */
static PyObject *
proxy_failed_object(PyObject *result)
{
    Py_XDECREF(result);
    return NULL;
}

static Py_ssize_t
proxy_failed_number(Py_ssize_t result)
{
    (void)result;
    return -1;
}

#define PROXY_FAILED(result)             \
    _Generic((result),                   \
        PyObject *: proxy_failed_object, \
        default: proxy_failed_number)(result)

#define PROXY_CALL(type, a, write, b, call)                           \
    do {                                                              \
        type result;                                                  \
        shadow_t sa, sb;                                              \
        if (PyThreadState_GET()->interp != PyInterpreterState_Main()) \
            return call;                                              \
        view_begin();                                                 \
        expose_proxy(a, write, &sa);                                  \
        sb.f = NULL;                                                  \
        if ((b) != NULL)                                              \
            expose_proxy(b, 0, &sb);                                  \
        result = call;                                                \
        if ((shadow_end(&sb) < 0) | (shadow_end(&sa) < 0))            \
            result = PROXY_FAILED(result);                            \
        view_end();                                                   \
        return result;                                                \
    } while (0)

static PyObject *
proxy_repr(PyObject *self)
{
    PROXY_CALL(PyObject *, self, 0, NULL, proxy_slots.tp_repr(self));
}
static PyObject *
proxy_richcompare(PyObject *self, PyObject *other, int op)
{
    PROXY_CALL(PyObject *, self, 0, other,
               proxy_slots.tp_richcompare(self, other, op));
}
static PyObject *
proxy_iter(PyObject *self)
{
    PROXY_CALL(PyObject *, self, 0, NULL, proxy_slots.tp_iter(self));
}
static PyObject *
proxy_or(PyObject *a, PyObject *b)
{
    PROXY_CALL(PyObject *, a, 0, b, proxy_slots.nb_or(a, b));
}
static PyObject *
proxy_inplace_or(PyObject *a, PyObject *b)
{
    PROXY_CALL(PyObject *, a, 1, b, proxy_slots.nb_inplace_or(a, b));
}
static int
proxy_contains(PyObject *self, PyObject *key)
{
    PROXY_CALL(int, self, 0, NULL, proxy_slots.sq_contains(self, key));
}
static Py_ssize_t
proxy_length(PyObject *self)
{
    PROXY_CALL(Py_ssize_t, self, 0, NULL, proxy_slots.mp_length(self));
}
static PyObject *
proxy_subscript(PyObject *self, PyObject *key)
{
    PROXY_CALL(PyObject *, self, 0, NULL, proxy_slots.mp_subscript(self, key));
}
static int
proxy_ass_subscript(PyObject *self, PyObject *key, PyObject *v)
{
    PROXY_CALL(int, self, 1, NULL, proxy_slots.mp_ass_subscript(self, key, v));
}

/* the methods: one wrapper per entry, for METH_O, METH_NOARGS and plain
   METH_FASTCALL ones; those that may store are dict's (update, pop,
   setdefault) */
#define PROXY_METHODS 16
static PyCFunction proxy_methods[PROXY_METHODS];
static int proxy_writes[PROXY_METHODS];
#define PROXY_METHOD(i)                                                    \
    static PyObject *proxy_meth_##i(PyObject *self, PyObject *arg)         \
    {                                                                      \
        PROXY_CALL(PyObject *, self, proxy_writes[i], NULL,                \
                   proxy_methods[i](self, arg));                           \
    }                                                                      \
    static PyObject *proxy_fast_##i(PyObject *self, PyObject *const *args, \
                                    Py_ssize_t n)                          \
    {                                                                      \
        PROXY_CALL(PyObject *, self, proxy_writes[i], NULL,                \
                   ((_PyCFunctionFast)(void (*)(void))proxy_methods[i])(   \
                       self, args, n));                                    \
    }
/* clang-format off */
PROXY_METHOD(0)  PROXY_METHOD(1)  PROXY_METHOD(2)  PROXY_METHOD(3)
PROXY_METHOD(4)  PROXY_METHOD(5)  PROXY_METHOD(6)  PROXY_METHOD(7)
PROXY_METHOD(8)  PROXY_METHOD(9)  PROXY_METHOD(10) PROXY_METHOD(11)
PROXY_METHOD(12) PROXY_METHOD(13) PROXY_METHOD(14) PROXY_METHOD(15)
#define PROXY_ENTRY(i) \
    {proxy_meth_##i, (PyCFunction)(void (*)(void))proxy_fast_##i}
static const PyCFunction proxy_wrappers[PROXY_METHODS][2] = {
    PROXY_ENTRY(0),  PROXY_ENTRY(1),  PROXY_ENTRY(2),  PROXY_ENTRY(3),
    PROXY_ENTRY(4),  PROXY_ENTRY(5),  PROXY_ENTRY(6),  PROXY_ENTRY(7),
    PROXY_ENTRY(8),  PROXY_ENTRY(9),  PROXY_ENTRY(10), PROXY_ENTRY(11),
    PROXY_ENTRY(12), PROXY_ENTRY(13), PROXY_ENTRY(14), PROXY_ENTRY(15)};
/* clang-format on */

static void
frame_locals_proxy_init(void)
{
    PyTypeObject *t = &PyFrameLocalsProxy_Type;
    PyMethodDef *m;
    int i;
    if (proxy_slots.tp_repr != NULL)
        return; /* done before */
#define WRAP_SLOT(where, field, ours)                    \
    do {                                                 \
        if ((where) != NULL && (where)->field != NULL) { \
            proxy_slots.field = (where)->field;          \
            (where)->field = ours;                       \
        }                                                \
    } while (0)
    psyco_assert(t->tp_repr != NULL);
    WRAP_SLOT(t, tp_repr, proxy_repr);
    WRAP_SLOT(t, tp_richcompare, proxy_richcompare);
    WRAP_SLOT(t, tp_iter, proxy_iter);
    WRAP_SLOT(t->tp_as_number, nb_or, proxy_or);
    WRAP_SLOT(t->tp_as_number, nb_inplace_or, proxy_inplace_or);
    WRAP_SLOT(t->tp_as_sequence, sq_contains, proxy_contains);
    WRAP_SLOT(t->tp_as_mapping, mp_length, proxy_length);
    WRAP_SLOT(t->tp_as_mapping, mp_subscript, proxy_subscript);
    WRAP_SLOT(t->tp_as_mapping, mp_ass_subscript, proxy_ass_subscript);
#undef WRAP_SLOT
    /* the slots' own methods (__setitem__, __len__, ...) call the
       functions they were made with */
    {
        PyObject *key, *v;
        Py_ssize_t pos = 0;
        while (PyDict_Next(le_type_dict(t), &pos, &key, &v)) {
            PyWrapperDescrObject *d = (PyWrapperDescrObject *)v;
            if (Py_TYPE(v) != &PyWrapperDescr_Type)
                continue;
#define WRAPPED(field, ours)                           \
    do {                                               \
        if (proxy_slots.field != NULL &&               \
            d->d_wrapped == (void *)proxy_slots.field) \
            d->d_wrapped = (void *)ours;               \
    } while (0)
            WRAPPED(tp_repr, proxy_repr);
            WRAPPED(tp_richcompare, proxy_richcompare);
            WRAPPED(tp_iter, proxy_iter);
            WRAPPED(nb_or, proxy_or);
            WRAPPED(nb_inplace_or, proxy_inplace_or);
            WRAPPED(sq_contains, proxy_contains);
            WRAPPED(mp_length, proxy_length);
            WRAPPED(mp_subscript, proxy_subscript);
            WRAPPED(mp_ass_subscript, proxy_ass_subscript);
#undef WRAPPED
        }
    }
    for (i = 0, m = t->tp_methods; m != NULL && m->ml_name != NULL; m++) {
        int kind = m->ml_flags & ~METH_COEXIST;
        int fast = kind == METH_FASTCALL;
        if (kind != METH_O && kind != METH_NOARGS && !fast)
            continue;
        psyco_assert(i < PROXY_METHODS);
        proxy_methods[i] = m->ml_meth;
        proxy_writes[i] = strcmp(m->ml_name, "update") == 0 ||
                          strcmp(m->ml_name, "pop") == 0 ||
                          strcmp(m->ml_name, "setdefault") == 0;
        m->ml_meth = proxy_wrappers[i][fast];
        i++;
    }
}
#endif

static PyMethodDef le_getframe_def = {
    "_getframe", (PyCFunction)(void (*)(void))le_getframe,
    METH_FASTCALL | METH_KEYWORDS,
    "_getframe([depth]) -> frameobject\n\n"
    "Return a frame object from the call stack, counting frames of code\n"
    "compiled by LeJIT (emulated)."};

#if LE_HAS_INTERPRETER_FRAME && !LE_HAS_FRAME_INSTR_PTR
/* CPython's _PyGen_yf, behind a generator's or coroutine's close(),
   throw(), gi_yieldfrom and cr_await, takes the word after the frame's
   prev_instr for a RESUME after a yield from even while the frame runs,
   where it is the current call's inline cache: an eval hook makes the call
   deoptimise each time, and its counter can then read as such a RESUME,
   so a stack word is taken as the awaited object. Each of those runs here
   with a running frame's place moved to before its first instruction,
   which is never such a RESUME, and put back after. */
static PyCFunction gen_close_original[2];
static _PyCFunctionFast gen_throw_original[2];
static getter gen_getter_original[2];

/* the running frame of 'gen', moved to before its first instruction; NULL
   if it isn't running */
static _Py_CODEUNIT *
gen_place_hide(PyObject *gen)
{
    PyGenObject *g = (PyGenObject *)gen;
    _PyInterpreterFrame *f = (_PyInterpreterFrame *)g->gi_iframe;
    _Py_CODEUNIT *place;
    if (g->gi_frame_state != FRAME_EXECUTING)
        return NULL;
    place = f->prev_instr;
    f->prev_instr = _PyCode_CODE(LE_FRAME_CODE(f)) - 1;
    return place;
}

static void
gen_place_restore(PyObject *gen, _Py_CODEUNIT *place)
{
    if (place != NULL)
        ((_PyInterpreterFrame *)((PyGenObject *)gen)->gi_iframe)->prev_instr =
            place;
}

#define GEN_GUARDED(name, decl, call)              \
    static PyObject *name decl                     \
    {                                              \
        _Py_CODEUNIT *place = gen_place_hide(gen); \
        PyObject *result = call;                   \
        gen_place_restore(gen, place);             \
        return result;                             \
    }
GEN_GUARDED(gen_close_guarded, (PyObject * gen, PyObject *arg),
            gen_close_original[0](gen, arg))
GEN_GUARDED(coro_close_guarded, (PyObject * gen, PyObject *arg),
            gen_close_original[1](gen, arg))
GEN_GUARDED(gen_throw_guarded,
            (PyObject * gen, PyObject *const *args, Py_ssize_t n),
            gen_throw_original[0](gen, args, n))
GEN_GUARDED(coro_throw_guarded,
            (PyObject * gen, PyObject *const *args, Py_ssize_t n),
            gen_throw_original[1](gen, args, n))
GEN_GUARDED(gen_yf_guarded, (PyObject * gen, void *closure),
            gen_getter_original[0](gen, closure))
GEN_GUARDED(coro_yf_guarded, (PyObject * gen, void *closure),
            gen_getter_original[1](gen, closure))

static PyMethodDef gen_guarded_defs[2][2];
static PyGetSetDef gen_guarded_getsets[2];

/* each replaced by one that guards it */
static void
gen_guard_init(void)
{
    static PyTypeObject *types[2] = {&PyGen_Type, &PyCoro_Type};
    static const char *yf[2] = {"gi_yieldfrom", "cr_await"};
    static const PyCFunction closes[2] = {gen_close_guarded,
                                          coro_close_guarded};
    static const _PyCFunctionFast throws[2] = {gen_throw_guarded,
                                               coro_throw_guarded};
    static const getter yf_wraps[2] = {gen_yf_guarded, coro_yf_guarded};
    PyMethodDef *close, *throw;
    PyGetSetDef *yf_cpython;
    int t;
    for (t = 0; t < 2; t++) {
        close = method_replace(types[t], "close", METH_NOARGS, closes[t],
                               &gen_guarded_defs[t][0]);
        if (close != NULL)
            gen_close_original[t] = close->ml_meth;
        throw = method_replace(types[t], "throw", METH_FASTCALL,
                               (PyCFunction)(void (*)(void))throws[t],
                               &gen_guarded_defs[t][1]);
        if (throw != NULL)
            gen_throw_original[t] =
                (_PyCFunctionFast)(void (*)(void)) throw->ml_meth;
        gen_guarded_getsets[t].get = yf_wraps[t];
        yf_cpython = getset_replace(types[t], yf[t], &gen_guarded_getsets[t]);
        if (yf_cpython != NULL)
            gen_getter_original[t] = yf_cpython->get;
    }
}
#endif

/***************************************************************/
/* CPython's C API functions that read the thread's innermost frame or a
   frame's locals, replaced at their entries (x64/ipatch.c) for every
   caller, extensions and CPython itself: the frame they find is the one
   Python sees (sys._getframe), not the nearest real one, and a frame's
   locals are its compiled frame's now, read and written through a shadow
   (shadow_begin; PyFrame_LocalsToFast where it writes). Each then runs
   CPython's own function, with that frame current if need be, as
   le_warn_with_frames does for _warnings.warn. A function the build
   doesn't export, or whose entry can't be replaced, stays CPython's; so
   does a caller that has it inlined (a build with link-time optimisation
   inlines CPython's own uses of them). A frame's line and another
   thread's frame (PyThreadState_GetFrame) are CPython's. */

DEFINEVAR PyFrameObject *(*le_cpython_eval_getframe)(void) = PyEval_GetFrame;
static PyFrameObject *(*threadstate_getframe_cpython)(PyThreadState *);
static PyObject *(*eval_getglobals_cpython)(void);
static PyObject *(*eval_getbuiltins_cpython)(void);
static PyObject *(*eval_getlocals_cpython)(void);
static PyObject *(*eval_getframelocals_cpython)(void);
static PyObject *(*eval_getframeglobals_cpython)(void);
static PyObject *(*eval_getframebuiltins_cpython)(void);
static PyFrameObject *(*frame_getback_cpython)(PyFrameObject *);
static PyObject *(*frame_getlocals_cpython)(PyFrameObject *);
static PyObject *(*frame_getvar_cpython)(PyFrameObject *, PyObject *);
static PyObject *(*frame_getvarstring_cpython)(PyFrameObject *, const char *);
static int (*frame_fasttolocalswitherror_cpython)(PyFrameObject *);
static void (*frame_fasttolocals_cpython)(PyFrameObject *);

/* the frame last given borrowed, if nothing else held it (an emulated
   frame not kept), held until the next is */
static PyFrameObject *capi_held = NULL;

/* tracemalloc's settings, where libpython exports them: an enum, then
   whether it traces. While it traces, it takes a trace's frames with
   PyThreadState_GetFrame and PyFrame_GetBack holding the lock that making
   any object takes too (_PyTraceMalloc_NewReference), so those two are
   CPython's then, which make none. */
static const int *tracemalloc_config = NULL;

static bool
capi_may_make_objects(void)
{
    return tracemalloc_config == NULL || !tracemalloc_config[1];
}

/* 'f' (a reference it takes) stays alive at least until the next call */
static void
capi_hold(PyFrameObject *f)
{
    if (Py_REFCNT(f) == 1)
        Py_XSETREF(capi_held, f);
    else
        Py_DECREF(f);
}

/* compiled code runs the thread's innermost frame, so the innermost frame
   Python sees may be another than the thread's; not while C has made the
   thread look as if it had no frame (a C thread's first call): the
   thread's frames no longer lead to the one the compiled code entered
   from */
static bool
capi_compiled_innermost(PyThreadState *ts)
{
    le_thread_state *t;
    le_walk_t w;
    if (capi_finding || ts == NULL || (t = le_thread_state_of(ts)) == NULL ||
        t->entry == 0)
        return false;
    return le_walk_first(&w, ts, t) && w.rec != NULL &&
           !(w.chain_next == NULL && w.chain_end != NULL);
}

static PyObject *
visit_innermost(const visited_frame_t *v, void *unused)
{
    PyFrameObject *f = emulate_frame(v);
    (void)unused;
    return f != NULL ? (PyObject *)f : Py_None; /* stop, with the exception */
}

/* the innermost frame Python sees, a new reference or NULL, linked by
   f_back to the frames out as sys._getframe's is, at its place. Any
   exception set stays. */
static PyFrameObject *
capi_innermost(void)
{
    PyObject *t, *v, *tb;
    PyFrameObject *f;
    PyErr_Fetch(&t, &v, &tb);
    capi_finding++;
    f = linked_frame(0, NULL, false);
    if (f != NULL)
        view_sync(f, VIEW_PLACE);
    capi_finding--;
    PyErr_Restore(t, v, tb);
    return f;
}

/* the frame to give CPython's reader or writer of f's locals: f brought
   up to date, or a shadow of its words (shadow_begin), which capi_done
   ends. Any exception set stays. */
static PyFrameObject *
capi_sync(PyFrameObject *f, shadow_t *sh)
{
    PyObject *t, *v, *tb;
    sh->f = NULL;
    if (capi_finding || f == NULL || !compiled_here())
        return f;
    PyErr_Fetch(&t, &v, &tb);
    capi_finding++;
    view_sync(f, VIEW_PLACE | VIEW_LOCALS);
    f = shadow_begin(f, sh);
    capi_finding--;
    PyErr_Restore(t, v, tb);
    return f;
}

static int
capi_done(shadow_t *sh)
{
    int r;
    capi_finding++;
    r = shadow_end(sh);
    capi_finding--;
    return r;
}

/* CPython's 'fn' run with the innermost frame Python sees current, where
   compiled code runs the thread's innermost frame */
static PyObject *
capi_call_current(PyObject *(*fn)(void), int locals)
{
    linked_t l = {NULL, NULL, NULL};
    bool compiled = capi_compiled_innermost(PyThreadState_GET());
    PyObject *r;
    if (compiled)
        frames_linked(&l, locals ? LINK_LOCALS : 0);
    r = fn();
    if (compiled && frames_unlinked(&l) < 0)
        r = NULL; /* borrowed */
    if (l.top != NULL)
        capi_hold(l.top); /* what it gave borrowed may be the frame's */
    return r;
}

#if LE_HAS_FRAME_FUNCOBJ
/* types whose tp_new reads the current frame itself, for the module of
   the function that makes the object (typevarobject.c:caller,
   sentinelobject.c:caller), each with CPython's tp_new */
static struct {
    PyTypeObject *type;
    newfunc cpython;
} frame_reading_types[5];
static int n_frame_reading_types = 0;

/* their tp_new, run with the innermost frame Python sees current, linked
   to the frames out for the Python it may call */
static PyObject *
capi_new_with_frame(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    newfunc cpython = NULL;
    linked_t l = {NULL, NULL, NULL};
    bool compiled = capi_compiled_innermost(PyThreadState_GET());
    PyObject *r;
    int i;
    for (i = 0; i < n_frame_reading_types && cpython == NULL; i++)
        if (PyType_IsSubtype(type, frame_reading_types[i].type))
            cpython = frame_reading_types[i].cpython;
    if (cpython == NULL) {
        PyErr_BadInternalCall();
        return NULL;
    }
    if (compiled)
        frames_linked(&l, LINK_ALL);
    r = cpython(type, args, kwds);
    if (compiled && frames_unlinked(&l) < 0)
        Py_CLEAR(r);
    Py_XDECREF(l.top);
    return r;
}

static void
capi_replace_new(const char *module, const char *name)
{
    PyObject *mod = PyImport_ImportModule(module);
    PyObject *o = mod == NULL ? NULL : PyObject_GetAttrString(mod, name);
    PyTypeObject *tp = (PyTypeObject *)o;
    Py_XDECREF(mod);
    if (o == NULL) {
        PyErr_Clear();
        return;
    }
    if (!PyType_Check(o) || tp->tp_new == NULL) {
        Py_DECREF(o);
        return;
    }
    /* the reference is kept */
    frame_reading_types[n_frame_reading_types].type = tp;
    frame_reading_types[n_frame_reading_types++].cpython = tp->tp_new;
    tp->tp_new = capi_new_with_frame;
    PyType_Modified(tp);
}
#endif

static PyFrameObject *
capi_eval_getframe(void)
{
    PyFrameObject *top;
    if (!capi_compiled_innermost(PyThreadState_GET()) ||
        (top = capi_innermost()) == NULL)
        return le_cpython_eval_getframe();
    capi_hold(top);
    return top;
}

static PyFrameObject *
capi_threadstate_getframe(PyThreadState *ts)
{
    PyFrameObject *top;
    if (ts != PyThreadState_GET() || !capi_may_make_objects() ||
        !capi_compiled_innermost(ts) || (top = capi_innermost()) == NULL)
        return threadstate_getframe_cpython(ts);
    return top;
}

/* the function of the innermost compiled frame, where LeJIT knows it and
   the frame's globals and builtins are its function's: they are read from
   it, with no frame object made, as CPython makes none for them; else
   NULL */
static PyFunctionObject *
capi_innermost_function(void)
{
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    if (!capi_compiled_innermost(PyThreadState_GET()))
        return NULL;
    return innermost_function(NULL, false);
#else
    return NULL;
#endif
}

static PyObject *
capi_eval_getglobals(void)
{
    PyFunctionObject *func = capi_innermost_function();
    if (func != NULL)
        return func->func_globals;
    return capi_call_current(eval_getglobals_cpython, 0);
}

static PyObject *
capi_eval_getbuiltins(void)
{
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    PyFunctionObject *func = capi_innermost_function();
    if (func != NULL)
        return func->func_builtins;
#endif
    return capi_call_current(eval_getbuiltins_cpython, 0);
}

static PyObject *
capi_eval_getlocals(void)
{
    return capi_call_current(eval_getlocals_cpython, 1);
}

static PyObject *
capi_eval_getframelocals(void)
{
    return capi_call_current(eval_getframelocals_cpython, 1);
}

static PyObject *
capi_eval_getframeglobals(void)
{
    PyFunctionObject *func = capi_innermost_function();
    if (func != NULL) {
        Py_INCREF(func->func_globals);
        return func->func_globals;
    }
    return capi_call_current(eval_getframeglobals_cpython, 0);
}

static PyObject *
capi_eval_getframebuiltins(void)
{
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    PyFunctionObject *func = capi_innermost_function();
    if (func != NULL) {
        Py_INCREF(func->func_builtins);
        return func->func_builtins;
    }
#endif
    return capi_call_current(eval_getframebuiltins_cpython, 0);
}

/* frame.f_back's (frame_get_back), as a new reference or NULL */
static PyFrameObject *
capi_frame_getback(PyFrameObject *f)
{
    PyObject *t, *v, *tb, *back;
    if (capi_finding || !compiled_here() || !capi_may_make_objects())
        return frame_getback_cpython(f);
    PyErr_Fetch(&t, &v, &tb);
    capi_finding++;
    back = frame_get_back(f, NULL);
    capi_finding--;
    PyErr_Restore(t, v, tb);
    if (back == NULL)
        return frame_getback_cpython(f);
    if (back == Py_None) {
        Py_DECREF(back);
        return NULL;
    }
    return (PyFrameObject *)back;
}

static PyObject *
capi_frame_getlocals(PyFrameObject *f)
{
    shadow_t sh;
    PyObject *r = frame_getlocals_cpython(capi_sync(f, &sh));
    if (capi_done(&sh) < 0)
        Py_CLEAR(r);
    return r;
}

static PyObject *
capi_frame_getvar(PyFrameObject *f, PyObject *name)
{
    shadow_t sh;
    PyObject *r = frame_getvar_cpython(capi_sync(f, &sh), name);
    if (capi_done(&sh) < 0)
        Py_CLEAR(r);
    return r;
}

static PyObject *
capi_frame_getvarstring(PyFrameObject *f, const char *name)
{
    shadow_t sh;
    PyObject *r = frame_getvarstring_cpython(capi_sync(f, &sh), name);
    if (capi_done(&sh) < 0)
        Py_CLEAR(r);
    return r;
}

static int
capi_frame_fasttolocalswitherror(PyFrameObject *f)
{
    shadow_t sh;
    int r = frame_fasttolocalswitherror_cpython(capi_sync(f, &sh));
    return capi_done(&sh) < 0 ? -1 : r;
}

static void
capi_frame_fasttolocals(PyFrameObject *f)
{
    shadow_t sh;
    frame_fasttolocals_cpython(capi_sync(f, &sh));
    if (capi_done(&sh) < 0)
        PyErr_Clear(); /* as CPython's does */
}

#ifndef PyFrameLocalsProxy_Check
/* a write of the frame's locals dict into its locals: a running compiled
   frame's go into its shadow, and what changed is written (shadow_end) */
static void (*frame_localstofast_cpython)(PyFrameObject *, int);

static void
capi_frame_localstofast(PyFrameObject *f, int clear)
{
    shadow_t sh;
    frame_localstofast_cpython(capi_sync(f, &sh), clear);
    if (capi_done(&sh) < 0)
        PyErr_Clear(); /* as CPython's does */
}
#endif

/* C's warnings (_warnings.c:setup_context) take their module, registry
   and line from the thread's frames, through PyThreadState_GetFrame where
   it is replaced, else from tstate itself: there they run as
   _warnings.warn does (le_warn_with_frames). The variadic ones are given
   their message made. Their entries jump
   straight to ours (le_patch_entry_jump), as le_patch_call would move the
   arguments passed on the stack; a caller can't count on them leaving any
   register alone, as they run Python code (the filters, showwarning). */
static int (*err_warnex_cpython)(PyObject *, const char *, Py_ssize_t);
static int (*err_warnformat_cpython)(PyObject *, Py_ssize_t, const char *,
                                     ...);
static int (*err_resourcewarning_cpython)(PyObject *, Py_ssize_t, const char *,
                                          ...);

static bool
capi_warn_begin(linked_t *l)
{
    bool compiled = capi_compiled_innermost(PyThreadState_GET());
    if (compiled)
        frames_linked(l, LINK_ALL);
    return compiled;
}

/* 'r' the warning's outcome, -1 if a write to the frames' locals failed */
static int
capi_warn_end(linked_t *l, bool compiled, int r)
{
    if (compiled && frames_unlinked(l) < 0)
        r = -1;
    Py_XDECREF(l->top);
    return r;
}

static int
capi_err_warnex(PyObject *category, const char *text, Py_ssize_t level)
{
    linked_t l = {NULL, NULL, NULL};
    bool compiled = capi_warn_begin(&l);
    int r = err_warnex_cpython(category, text, level);
    r = capi_warn_end(&l, compiled, r);
    return r;
}

static int
capi_err_warnformat(PyObject *category, Py_ssize_t level, const char *format,
                    ...)
{
    linked_t l = {NULL, NULL, NULL};
    bool compiled;
    PyObject *msg;
    va_list va;
    int r;
    va_start(va, format);
    msg = PyUnicode_FromFormatV(format, va);
    va_end(va);
    if (msg == NULL)
        return -1;
    compiled = capi_warn_begin(&l);
    r = err_warnformat_cpython(category, level, "%U", msg);
    r = capi_warn_end(&l, compiled, r);
    Py_DECREF(msg);
    return r;
}

static int
capi_err_resourcewarning(PyObject *source, Py_ssize_t level,
                         const char *format, ...)
{
    linked_t l = {NULL, NULL, NULL};
    bool compiled;
    PyObject *msg;
    va_list va;
    int r;
    va_start(va, format);
    msg = PyUnicode_FromFormatV(format, va);
    va_end(va);
    if (msg == NULL)
        return -1;
    compiled = capi_warn_begin(&l);
    r = err_resourcewarning_cpython(source, level, "%U", msg);
    r = capi_warn_end(&l, compiled, r);
    Py_DECREF(msg);
    return r;
}

#if !LE_HAS_INTERPRETER_FRAME
/* CPython's unraisable writer, where it has one with a message, takes an
   error's traceback, when it has none, from tstate->frame: a generator
   compiled code drops, closed by its finaliser, is written from the
   innermost frame Python sees */
static void (*err_writeunraisablemsg_cpython)(const char *, PyObject *);

static void
capi_err_writeunraisablemsg(const char *err_msg, PyObject *obj)
{
    linked_t l = {NULL, NULL, NULL};
    bool compiled = capi_warn_begin(&l);
    err_writeunraisablemsg_cpython(err_msg, obj);
    if (capi_warn_end(&l, compiled, 0) < 0)
        PyErr_Clear(); /* it has no caller to raise in */
}
#endif

/* whether 'name' is ours now */
static bool
capi_replace(const char *name, void *ours, void *cpython, bool jump)
{
    void *fn = dlsym(RTLD_DEFAULT, name), *original;
    if (fn == NULL)
        return false;
    *(void **)cpython = fn;
    if ((original = jump ? le_patch_entry_jump(fn, ours)
                         : le_patch_entry(fn, ours)) == NULL)
        return false;
    *(void **)cpython = original;
    return true;
}

static void
capi_init(void)
{
    bool threadstate_frame_ours;
    tracemalloc_config = dlsym(RTLD_DEFAULT, "_Py_tracemalloc_config");
#define REPLACE(name, ours, cpython) \
    capi_replace(name, (void *)(ours), (void *)&(cpython), false)
#define REPLACE_JUMP(name, ours, cpython) \
    capi_replace(name, (void *)(ours), (void *)&(cpython), true)
    REPLACE("PyEval_GetFrame", capi_eval_getframe, le_cpython_eval_getframe);
    threadstate_frame_ours =
        REPLACE("PyThreadState_GetFrame", capi_threadstate_getframe,
                threadstate_getframe_cpython);
    REPLACE("PyEval_GetGlobals", capi_eval_getglobals,
            eval_getglobals_cpython);
    REPLACE("PyEval_GetBuiltins", capi_eval_getbuiltins,
            eval_getbuiltins_cpython);
    REPLACE("PyEval_GetLocals", capi_eval_getlocals, eval_getlocals_cpython);
    REPLACE("PyEval_GetFrameLocals", capi_eval_getframelocals,
            eval_getframelocals_cpython);
    REPLACE("PyEval_GetFrameGlobals", capi_eval_getframeglobals,
            eval_getframeglobals_cpython);
    REPLACE("PyEval_GetFrameBuiltins", capi_eval_getframebuiltins,
            eval_getframebuiltins_cpython);
    REPLACE("PyFrame_GetBack", capi_frame_getback, frame_getback_cpython);
    REPLACE("PyFrame_GetLocals", capi_frame_getlocals,
            frame_getlocals_cpython);
    REPLACE("PyFrame_GetVar", capi_frame_getvar, frame_getvar_cpython);
    REPLACE("PyFrame_GetVarString", capi_frame_getvarstring,
            frame_getvarstring_cpython);
    REPLACE("PyFrame_FastToLocalsWithError", capi_frame_fasttolocalswitherror,
            frame_fasttolocalswitherror_cpython);
#ifndef PyFrameLocalsProxy_Check
    REPLACE("PyFrame_LocalsToFast", capi_frame_localstofast,
            frame_localstofast_cpython);
#endif
    REPLACE("PyFrame_FastToLocals", capi_frame_fasttolocals,
            frame_fasttolocals_cpython);
    if (!threadstate_frame_ours) {
        REPLACE("PyErr_WarnEx", capi_err_warnex, err_warnex_cpython);
        REPLACE_JUMP("PyErr_WarnFormat", capi_err_warnformat,
                     err_warnformat_cpython);
        REPLACE_JUMP("PyErr_ResourceWarning", capi_err_resourcewarning,
                     err_resourcewarning_cpython);
    }
#if !LE_HAS_INTERPRETER_FRAME
    REPLACE("_PyErr_WriteUnraisableMsg", capi_err_writeunraisablemsg,
            err_writeunraisablemsg_cpython);
#endif
#undef REPLACE
#undef REPLACE_JUMP
#if LE_HAS_FRAME_FUNCOBJ
    capi_replace_new("_typing", "TypeVar");
    capi_replace_new("_typing", "ParamSpec");
    capi_replace_new("_typing", "TypeVarTuple");
    capi_replace_new("_typing", "TypeAliasType");
    capi_replace_new("builtins", "sentinel");
#endif
}

/* sys._current_frames, replaced too: this thread's frame is the innermost
   one Python sees, linked by f_back as sys._getframe's is. Other threads'
   are CPython's. */
static PyObject *original_current_frames = NULL;

static PyObject *
le_current_frames(PyObject *self, PyObject *unused)
{
    PyObject *d = PyObject_CallObject(original_current_frames, NULL);
    PyObject *id;
    PyFrameObject *f;
    int err;
    if (d == NULL || !compiled_here())
        return d;
    f = linked_frame(0, NULL, false);
    if (f == NULL) {
        if (!PyErr_Occurred())
            return d;
        Py_DECREF(d);
        return NULL;
    }
    /* the key CPython made for this thread, so that no other is made */
    {
        Py_ssize_t pos = 0;
        PyObject *k, *v;
        unsigned long me = PyThreadState_GET()->thread_id;
        id = NULL;
        while (id == NULL && PyDict_Next(d, &pos, &k, &v))
            if (PyLong_Check(k) && PyLong_AsUnsignedLong(k) == me)
                id = k;
        PyErr_Clear();
        if (id != NULL)
            Py_INCREF(id);
        else
            id = PyLong_FromUnsignedLong(me);
    }
    err = id == NULL ? -1 : PyDict_SetItem(d, id, (PyObject *)f);
    Py_XDECREF(id);
    Py_DECREF(f);
    if (err < 0)
        Py_CLEAR(d);
    return d;
}

static PyMethodDef le_current_frames_def = {
    "_current_frames", le_current_frames, METH_NOARGS,
    "Return a dict mapping each thread's thread id to its current stack "
    "frame.\n\nThis function should be used for specialized purposes "
    "only."};

static void
current_frames_init(PyObject *sysmod, PyObject *name)
{
    PyObject *fn = PyCFunction_NewEx(&le_current_frames_def, NULL, name);
    original_current_frames =
        PyObject_GetAttrString(sysmod, "_current_frames");
    if (fn == NULL || original_current_frames == NULL ||
        PyObject_SetAttrString(sysmod, "_current_frames", fn) < 0)
        PyErr_Print();
    Py_XDECREF(fn);
}

static void
class_setter_init(void);

INITIALIZATIONFN
void
psyco_frames_init(void)
{
    PyObject *sysmod = PyImport_ImportModule("sys");
    /* named as sys's, for the messages that name the function */
    PyObject *name = PyUnicode_FromString("sys");
    PyObject *fn =
        name == NULL ? NULL : PyCFunction_NewEx(&le_getframe_def, NULL, name);
    if (sysmod != NULL)
        original_getframe = PyObject_GetAttrString(sysmod, "_getframe");
    if (sysmod == NULL || fn == NULL || original_getframe == NULL ||
        PyObject_SetAttrString(sysmod, "_getframe", fn) < 0)
        PyErr_Print();
    if (sysmod != NULL && name != NULL)
        current_frames_init(sysmod, name);
#if LE_HAS_FRAME_FUNCOBJ
    if (sysmod != NULL)
        getframemodulename_init(sysmod);
#endif
    Py_XDECREF(fn);
    Py_XDECREF(name);
    Py_XDECREF(sysmod);
    warn_init();
    get_referents_init();
    psyco_coro_suspended =
        PyObject_CallObject((PyObject *)&PyBaseObject_Type, NULL);
    if (psyco_coro_suspended == NULL)
        PyErr_Print();
#if LE_HAS_INTERPRETER_FRAME && !LE_HAS_FRAME_INSTR_PTR
    gen_guard_init();
#endif
    if (le_gen_types_init() < 0)
        PyErr_Print();
#ifdef PyFrameLocalsProxy_Check
    frame_locals_proxy_init();
#endif
    le_proxy_init();
    frame_builtins_init();
    getset_replace(&PyFrame_Type, "f_back", &back_getset);
    generator_cpython =
        getset_replace(&PyFrame_Type, "f_generator", &generator_getset);
    lineno_cpython = getset_replace(&PyFrame_Type, "f_lineno", &lineno_getset);
    trace_cpython = getset_replace(&PyFrame_Type, "f_trace", &trace_getset);
    locals_cpython = getset_replace(&PyFrame_Type, "f_locals", &locals_getset);
    lasti_cpython = getset_replace(&PyFrame_Type, "f_lasti", &lasti_getset);
    clear_cpython =
        method_replace(&PyFrame_Type, "clear", METH_NOARGS,
                       (PyCFunction)(void (*)(void))frame_clear, &clear_def);
    frame_traverse_cpython = PyFrame_Type.tp_traverse;
#if LE_HAS_INTERPRETER_FRAME
    PyFrame_Type.tp_traverse = frame_traverse;
#endif
    capi_init();
    class_setter_init();
}

/***************************************************************/
/* A compiled frame going on interpreted (le_handoff_returned):
   its locals, value stack and blocks are copied into a frame object, the
   real one LeCode_Run runs, the one asked for, or a new one, and ceval's
   own loop resumes it after f_lasti, as it resumes a generator. The
   record that holds its frame object marks it resumed (level_resume):
   ceval keeps the frame's locals from then on, and the compiled frame's,
   which its end would give it, would be stale. */

struct resume_s {
    /* NULL: ceval goes on with a frame of the thread's of 'func' made by
       resume_fill, with 'builtins' (borrowed, as the call holds
       them) */
    PyFrameObject *f;
    PyFunctionObject *func;
    PyObject *builtins;
    /* the frame base of the compiled frame's machine frame, or NULL for a
       run's own frame */
    char *base;
    int nvalues;
    /* the level whose frame ceval goes on with, what was written in whose
       locals it takes (level_write), or NULL; and the frame base of its
       record, which goes once ceval has run the frame (rec_tidy) */
    frame_level_t *written_lv;
    char *written_base;
    /* ceval goes on with exception 'exc' (PyErr_Fetch's), raised where
       the frame is, as generator.throw() resumes a frame */
    int throwflag;
    PyObject *exc[3];
    /* the glue of the frameless run whose own frame 'f' is, or NULL */
    long *root;
    /* set by resume_fill: the frame ceval runs, the run it is the own
       frame of, its record hidden meanwhile, and its stack's depth */
    le_frame_t *frame;
    FrameRuntime *fr;
    struct hidden_s hidden;
    int nstack;
    /* 'f' made its frame's frame object before ceval runs it, which it
       stops being once run (le_pyframe_eval_end) */
    int executing;
#if !LE_HAS_EXCEPTION_TABLE
    int iblock;
    PyTryBlock blocks[CO_MAXBLOCKS];
#endif
    PyObject *values[1];
};

/* 'f', a frame object compiled code holds (a reference taken, or NULL),
   is the one ceval goes on with: no longer a running compiled frame's
   (its note goes), with builtins 'builtins' */
static PyFrameObject *
held_resume(PyFrameObject *f, PyObject *builtins)
{
    if (f == NULL)
        return NULL;
    frame_unnote(f);
    le_frame_set_builtins(le_frame_of(f), builtins);
    return f;
}

/* The state ceval goes on with for the compiled frame 'v' (NULL if
   none), the own frame of 'run' if it is one: its frame object, the one
   compiled code holds, a snapshot written through, or a new one; with
   RESUME_THREAD_FRAME a frameless run's own frame may be left for
   resume_fill to make, as CPython's call has it. NULL with an
   exception. */
static struct resume_s *
resume_begin_at(const visited_frame_t *v, FrameRuntime *run, PyCodeObject *co,
                PyObject *globals, PyObject *builtins, long nvalues,
                long frame)
{
    frame_level_t *lv;
    bool ours = v != NULL && v->code == (PyObject *)co;
    int kept = v != NULL ? visited_kept(v) : -1;
    /* a run's own frame, or a compiled callee's or an inlined one's */
    bool own = ours && kept == 0 && (v->run != NULL || v->frame != NULL);
    struct resume_s *st =
        PyMem_Malloc(sizeof(struct resume_s) + nvalues * sizeof(PyObject *));
    if (st == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    st->written_lv = NULL;
    st->written_base = NULL;
    st->throwflag = 0;
    st->root = NULL;
    st->base = ours && !own ? v->base : NULL;
    if (ours && kept > 0 && (lv = level_find(v->base, kept)) != NULL &&
        !lv->resumed && le_pyframe_code(lv->frame) == co) {
        /* an inlined frame's snapshot written through */
        st->f = level_resume(lv);
        Py_INCREF(st->f);
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    else if (ours &&
             ((lv = level_find(v->base, kept)) == NULL || lv->resumed ||
              le_pyframe_code(lv->frame) != co) &&
             (st->f = held_resume(visited_held(v), builtins)) != NULL) {
        /* the frame object compiled code holds, the one Python has seen,
           even where LeCode_Run runs a real frame of its own */
        if (own)
            st->root = v->run;
    }
#if LE_HAS_INTERPRETER_FRAME
    else if (frame == RESUME_THREAD_FRAME && own && v->run != NULL &&
             level_find(v->base, 0) == NULL) {
        /* a frameless run's own frame, none asked for: resume_fill
           makes the frame, as CPython's call has it */
        st->f = NULL;
        st->func = glue_function(v->run);
        st->builtins = builtins;
        st->root = v->run;
    }
#endif
    else if (own && v->run != NULL && (lv = level_find(v->base, 0)) != NULL &&
             !lv->resumed && le_pyframe_code(lv->frame) == co) {
        /* a frameless run's own frame's snapshot written through */
        st->f = level_resume(lv);
        Py_INCREF(st->f);
        st->root = v->run;
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    else if (own && v->run != NULL) {
        /* a frameless run's own frame: ceval goes on with a frame object
           made now */
        st->f = psyco_build_pyframe(co, glue_function(v->run)->func_globals,
                                    glue_function(v->run));
        if (st->f == NULL) {
            PyMem_Free(st);
            return NULL;
        }
        st->root = v->run;
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    else if (ours && kept == 0 && (lv = level_find(v->base, 0)) != NULL &&
             !lv->resumed && le_pyframe_code(lv->frame) == co) {
        /* a snapshot written through, ceval's frame from now on, even
           where LeCode_Run runs a real frame of its own */
        st->f = level_resume(lv);
        Py_INCREF(st->f);
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    else if (own && v->frame != NULL &&
             (st->f = le_frame_object(v->frame)) != NULL)
        Py_INCREF(st->f);
#if LE_HAS_INTERPRETER_FRAME
    else if (frame == RESUME_THREAD_FRAME && ours &&
             (st->func = visited_function(v)) != NULL) {
        /* none was asked for: resume_fill makes the frame */
        st->f = NULL;
        st->builtins = builtins;
    }
#endif
    else {
        st->f = psyco_build_pyframe(co, globals,
                                    ours ? visited_function(v) : NULL);
        if (st->f == NULL) {
            PyMem_Free(st);
            return NULL;
        }
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    st->nvalues = 0;
#if !LE_HAS_EXCEPTION_TABLE
    st->iblock = 0;
#endif
    if (ours && rec_at(v->base) != NULL) {
        st->written_lv = &rec_at(v->base)->level[kept];
        st->written_base = v->base;
    }
    return st;
}

#if !LE_HAS_EXCEPTION_TABLE
DEFINEFN
void
psyco_resume_block(struct resume_s *st, long type, long handler, long level)
{
    PyTryBlock *b = &st->blocks[st->iblock++];
    b->b_type = type;
    b->b_handler = le_lasti_of((int)handler);
    b->b_level = level;
}
#endif

/* Stand-ins for the trace and profile functions while the resumed frame
   starts: ceval would give it a 'call' event, which CPython never gives a
   frame already running when tracing starts. Each puts its own function
   back on its first event, before any of the frame's code runs. Where the
   'call' event is RESUME's, a frame resumed past it gets none, and the
   first event may be a callee's 'call': no stand-in then. */
typedef struct {
    Py_tracefunc func;
    PyObject *obj;
} hook_t;

static int
skip_call_trace(PyObject *obj, PyFrameObject *frame, int what, PyObject *arg)
{
    hook_t *h = (hook_t *)obj;
    PyThreadState *ts = PyThreadState_GET();
    ts->c_tracefunc = h->func;
    ts->c_traceobj = h->obj;
    if (what == PyTrace_CALL)
        return 0;
    return h->func(h->obj, frame, what, arg);
}

static int
skip_call_profile(PyObject *obj, PyFrameObject *frame, int what, PyObject *arg)
{
    hook_t *h = (hook_t *)obj;
    PyThreadState *ts = PyThreadState_GET();
    ts->c_profilefunc = h->func;
    ts->c_profileobj = h->obj;
    if (what == PyTrace_CALL)
        return 0;
    return h->func(h->obj, frame, what, arg);
}

/* The compiled frame's locals go into the frame, each old one left in
   st->values for the caller to release once all the new ones are in: one
   may hold the last reference to another's value. */
static void
resume_locals(struct resume_s *st, le_frame_t *frame, int nlocals)
{
    frame_level_t *lv = st->written_lv;
    PyObject **written;
    int i;
    /* what Python wrote, in place of the compiled frame's */
    if (lv != NULL && lv->written != NULL &&
        level_code(lv) == le_frame_code(frame) &&
        (written = level_written_take(lv)) != NULL) {
        for (i = 0; i < nlocals; i++)
            if (written[i] != NOT_WRITTEN) {
                Py_XDECREF(st->values[i]);
                st->values[i] = written[i];
                written[i] = NOT_WRITTEN;
            }
        written_free(written, nlocals);
    }
    if (lv != NULL && lv->follow && level_code(lv) == le_frame_code(frame))
        lv->running = frame; /* till it returns */
    for (i = 0; i < nlocals; i++) {
        PyObject *old = le_frame_word_take(frame, i);
        le_frame_word_put(frame, i, st->values[i]);
        st->values[i] = old;
    }
}

#if LE_HAS_INTERPRETER_FRAME
/* The frame of the thread's a compiled callee goes on with in ceval when
   nothing stands for its call's frame (resume_begin_at), as CPython's
   call has it: no frame object, which is made only if asked for. Where
   ceval clears and pops the frames it runs, it is on the thread's data
   stack; else it is the caller's, given back by thread_frame_end. NULL if
   there is no memory. */
static le_frame_t *
thread_frame_new(PyThreadState *ts, struct resume_s *st)
{
    PyCodeObject *co = (PyCodeObject *)st->func->func_code;
    le_frame_t *f;
#if LE_HAS_EVAL_FRAME_POPS
    f = le_frame_push_room(ts, co->co_framesize);
#else
    (void)ts;
    f = PyMem_Malloc(offsetof(le_frame_t, localsplus) +
                     (co->co_nlocalsplus + co->co_stacksize) *
                         sizeof(PyObject *));
#endif
    if (f == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    le_frame_init(f, co, st->func, 0, FRAME_OWNED_BY_THREAD);
    le_frame_set_builtins(f, st->builtins);
    return f;
}

#if !LE_HAS_EVAL_FRAME_POPS
/* ceval has run it to its end: cleared as CPython clears a call's frame,
   a frame object that outlives it taking it, and freed */
static void
thread_frame_end(le_frame_t *f)
{
    PyCodeObject *co = LE_FRAME_CODE(f);
    le_frame_clear(f);
    Py_DECREF(co);
    PyMem_Free(f);
}
#endif
#endif

/* Before ceval runs a level (resume_eval): the frame is filled and its record
   hidden; false if there is no memory, 'st' freed */
static bool
resume_fill(struct resume_s *st, long lasti, long nstack)
{
    PyFrameObject *f = st->f;
    le_frame_t *frame;
    int nlocals = st->nvalues - nstack;
    int i;
    FrameRuntime *fr;
    run_entry_t e;
#if LE_HAS_INTERPRETER_FRAME
    if (f == NULL) {
        frame = thread_frame_new(PyThreadState_GET(), st);
        if (frame == NULL) {
            for (i = 0; i < nlocals; i++) Py_XDECREF(st->values[i]);
            for (i = 0; i < nstack; i++) {
                PyObject *v = st->values[nlocals + i];
#if LE_HAS_TAGGED_LASTI
                if (((uintptr_t)v & Py_INT_TAG) == Py_INT_TAG)
                    continue;
#endif
                Py_XDECREF(v);
            }
            if (st->throwflag)
                for (i = 0; i < 3; i++) Py_XDECREF(st->exc[i]);
            PyMem_Free(st);
            return false;
        }
    }
    else
#endif
        frame = le_frame_of(f);
    if (st->root != NULL)
        fr = (FrameRuntime *)GLUE_WORD(st->root, LE_GLUE_RUN_AT);
    else
        fr = st->base == NULL && run_of_frame(frame, &e) ? e.fr : NULL;
    extra_assert(nlocals == le_code_nlocalsplus(le_frame_code(frame)));
    extra_assert(nstack <= le_frame_code(frame)->co_stacksize);

    resume_locals(st, frame, nlocals);
    for (i = 0; i < nstack; i++) {
        PyObject *v = st->values[nlocals + i];
#if LE_HAS_TAGGED_LASTI
        if (((uintptr_t)v & Py_INT_TAG) == Py_INT_TAG)
            frame->localsplus[nlocals + i].bits = (uintptr_t)v;
        else
#endif
            le_frame_word_put(frame, nlocals + i, v);
    }
#if LE_HAS_INTERPRETER_FRAME
    le_gen_frame_set_depth(frame, (int)nstack);
#else
    le_frame_set_stack_depth(f, (int)nstack);
#endif
    le_frame_set_lasti(frame, le_lasti_of((int)lasti));
#if LE_HAS_FRAME_INSTR_PTR
    /* ceval goes on from the instruction at the place, not after it */
    LE_FRAME_PLACE(frame)++;
#endif
#if !LE_HAS_EXCEPTION_TABLE
    f->f_iblock = st->iblock;
    memcpy(f->f_blockstack, st->blocks, st->iblock * sizeof(PyTryBlock));
#endif
    for (i = 0; i < nlocals; i++) Py_XDECREF(st->values[i]);

    st->hidden.base = st->base;
    st->hidden.next = hidden_frames;
    if (st->base != NULL)
        hidden_frames = &st->hidden;
    if (fr != NULL) {
        fr->resumed = 1;
        fr->own_base = NULL;
    }
    st->frame = frame;
    st->fr = fr;
    st->nstack = (int)nstack;
    return true;
}

/* A standin's frame (Objects/ptypeobject.h:le_standin_code) that a
   hand-off gives ceval stands for C code, as compiled it does: the trace
   and profile functions see none of its events, and the traceback entry
   it adds is dropped as its exception leaves it. The thread's functions
   have a filter in front while it runs, which passes on every event but
   its frame's; their objects stay, which sys.gettrace() gives. From 3.12
   those functions are called from sys.monitoring's events, and its code
   is instrumented as any frame's that ceval runs past RESUME, since
   ceval reads the tools of a running frame's code; a sys.monitoring
   tool's own callables drop its events (settings.c:
   standin_events_dropped). */
static int
standin_trace(PyObject *obj, PyFrameObject *frame, int what, PyObject *arg)
{
    Py_tracefunc f = (Py_tracefunc)le_thread_state_get()->standin_trace;
    return le_standin_code(le_pyframe_code(frame)) ? 0
                                                   : f(obj, frame, what, arg);
}

static int
standin_profile(PyObject *obj, PyFrameObject *frame, int what, PyObject *arg)
{
    Py_tracefunc f = (Py_tracefunc)le_thread_state_get()->standin_profile;
    return le_standin_code(le_pyframe_code(frame)) ? 0
                                                   : f(obj, frame, what, arg);
}

/* the filters put in front, where none is yet: whether they were */
static bool
standin_hidden(PyThreadState *ts)
{
    le_thread_state *t = le_thread_state_get();
    if (ts->c_tracefunc == standin_trace ||
        ts->c_profilefunc == standin_profile)
        return false;
    t->standin_trace = (void *)ts->c_tracefunc;
    t->standin_profile = (void *)ts->c_profilefunc;
    if (ts->c_tracefunc != NULL)
        ts->c_tracefunc = standin_trace;
    if (ts->c_profilefunc != NULL)
        ts->c_profilefunc = standin_profile;
    return true;
}

/* the filters taken away, where a function wasn't set since */
static void
standin_shown(PyThreadState *ts)
{
    le_thread_state *t = le_thread_state_get();
    if (ts->c_tracefunc == standin_trace)
        ts->c_tracefunc = (Py_tracefunc)t->standin_trace;
    if (ts->c_profilefunc == standin_profile)
        ts->c_profilefunc = (Py_tracefunc)t->standin_profile;
    t->standin_trace = t->standin_profile = NULL;
}

/* the entries at the head of the traceback of the exception set, which
   standins' frames added, dropped */
static void
standin_traceback_dropped(void)
{
    PyObject *t, *v, *tb, *next;
    PyErr_Fetch(&t, &v, &tb);
    if (v != NULL && !PyExceptionInstance_Check(v))
        PyErr_NormalizeException(&t, &v, &tb);
    while (tb != NULL && le_standin_code(le_pyframe_code(
                             ((PyTracebackObject *)tb)->tb_frame))) {
        next = (PyObject *)((PyTracebackObject *)tb)->tb_next;
        Py_XINCREF(next);
        Py_DECREF(tb);
        tb = next;
    }
    if (v != NULL && PyExceptionInstance_Check(v))
        PyException_SetTraceback(v, tb != NULL ? tb : Py_None);
    PyErr_Restore(t, v, tb);
}

/* the second half: ceval runs the frame; its result, 'st' freed */
static PyObject *
resume_eval(struct resume_s *st)
{
    PyFrameObject *f = st->f, *cur;
    le_frame_t *frame = st->frame;
    FrameRuntime *fr = st->fr;
    PyThreadState *ts = PyThreadState_GET();
    int marked;
    PyObject *result;
    PyFrameObject *kept_back;
    bool standin = le_standin_code(le_frame_code(frame)),
         hidden = standin && standin_hidden(ts);
    hook_t trace = {ts->c_tracefunc, ts->c_traceobj};
    hook_t profile = {ts->c_profilefunc, ts->c_profileobj};
    /* ceval gives a frame it throws into a 'call' event too */
    if ((!LE_HAS_OPCODE_RESUME || st->throwflag) && !ts->tracing) {
        if (trace.func != NULL) {
            ts->c_tracefunc = skip_call_trace;
            ts->c_traceobj = (PyObject *)&trace;
        }
        if (profile.func != NULL) {
            ts->c_profilefunc = skip_call_profile;
            ts->c_profileobj = (PyObject *)&profile;
        }
    }
    /* ceval puts tstate->frame back to f_back: a kept frame's, an emulated
       frame, is given back after; frame_get_back finds it meanwhile */
    kept_back = f == NULL ? NULL : f->f_back;
    cur = f == NULL || le_frame_current(ts) == NULL
              ? NULL
              : le_frame_object(le_frame_current(ts));
    if (f != NULL && (st->base != NULL || st->root != NULL) &&
        kept_back != cur) {
        Py_XINCREF(cur);
        f->f_back = cur;
    }
    else
        kept_back = NULL;
#if LE_HAS_EVAL_FRAME_POPS
    (void)marked;
    /* the events of a frame that runs past RESUME, if the code gives
       none yet; without them it still runs */
    if (le_code_instrument(frame) < 0)
        PyErr_Clear();
    if (st->throwflag)
        PyErr_Restore(st->exc[0], st->exc[1], st->exc[2]);
    /* ceval clears and pops a frame of the thread's */
    result = f == NULL ? _PyEval_EvalFrameDefault(ts, frame, st->throwflag)
                       : le_pyframe_run_to_end(ts, f, st->throwflag);
    /* the real frame is gone: LeCode_Run returns the result as it is */
    if (fr != NULL && st->root == NULL)
        fr->popped = 1;
#elif LE_HAS_INTERPRETER_FRAME
    if (st->throwflag)
        PyErr_Restore(st->exc[0], st->exc[1], st->exc[2]);
    if (f == NULL) {
        (void)marked;
        result = le_eval_frame_default(frame, st->throwflag);
        thread_frame_end(frame);
    }
    else {
        marked = le_pyframe_eval_begin(ts, f) || st->executing;
        result = le_eval_frame_default(frame, st->throwflag);
        le_pyframe_eval_end(f, marked);
    }
#else
    if (st->throwflag)
        PyErr_Restore(st->exc[0], st->exc[1], st->exc[2]);
    marked = le_pyframe_eval_begin(ts, f);
    result = le_eval_frame_default(frame, st->throwflag);
    le_pyframe_eval_end(f, marked);
#endif
    if (kept_back != NULL) {
        PyFrameObject *b = f->f_back;
        f->f_back = kept_back;
        Py_XDECREF(b);
    }
    if (fr != NULL)
        fr->resumed = 0;
    /* not put back if the frame never started (RecursionError) */
    if (ts->c_tracefunc == skip_call_trace) {
        ts->c_tracefunc = trace.func;
        ts->c_traceobj = trace.obj;
    }
    if (ts->c_profilefunc == skip_call_profile) {
        ts->c_profilefunc = profile.func;
        ts->c_profileobj = profile.obj;
    }
    if (hidden)
        standin_shown(ts);
    if (standin && result == NULL)
        standin_traceback_dropped();
    if (st->base != NULL) {
        struct hidden_s **h = &hidden_frames;
        while (*h != &st->hidden) h = &(*h)->next;
        *h = st->hidden.next;
    }
    if (st->written_base != NULL)
        rec_snapshots_drop(rec_at(st->written_base));
    Py_XDECREF(f);
    PyMem_Free(st);
    return result;
}

/* A coroutine whose body runs as a call from its await
   (psyfunc.c:psyco_coro_start) and suspends: the body returns
   psyco_coro_suspended, and the coroutine made for it and the value it
   yielded wait here for that await (psyco_coro_taken). Only compiled code
   runs between the two. */
DEFINEVAR PyObject *psyco_coro_suspended = NULL;
static PyObject *suspended_coro = NULL, *suspended_value = NULL;
static int suspended_real = 0;

#if LE_HAS_EXCEPTION_TABLE
/* A body that goes on in its own handler: compiled code made the exception
   it handles current where its caller's handled exception is ('theirs'),
   keeping that one at stack position 'level', where the outermost handler
   saved it (psyco_handled_saved; -1 if none runs), as ceval keeps
   the coroutine's own. The exception moves to the coroutine's state 'mine',
   and the caller's goes back. */
static void
exc_take_at(PyObject **saved, _PyErr_StackItem *mine,
            _PyErr_StackItem *theirs);

static void
coro_exc_take(struct resume_s *st, long level, long nstack,
              _PyErr_StackItem *mine, _PyErr_StackItem *theirs)
{
    if (level >= 0)
        exc_take_at(&st->values[st->nvalues - nstack + level], mine, theirs);
}

/* the same, the exception saved at 'saved' */
static void
exc_take_at(PyObject **saved, _PyErr_StackItem *mine, _PyErr_StackItem *theirs)
{
#if LE_HAS_EXC_INFO_VALUE_ONLY
    Py_XSETREF(mine->exc_value, theirs->exc_value);
    /* none is NULL, as compiled code's POP_EXCEPT leaves it
       (pycompiler.c:cimpl_pop_exc_value) */
    theirs->exc_value = saved[0];
    if (saved[0] == Py_None) {
        theirs->exc_value = NULL;
        Py_DECREF(Py_None);
    }
    saved[0] = Py_NewRef(Py_None);
#else
    int i;
    Py_XDECREF(mine->exc_type);
    Py_XDECREF(mine->exc_value);
    Py_XDECREF(mine->exc_traceback);
    mine->exc_type = theirs->exc_type;
    mine->exc_value = theirs->exc_value;
    mine->exc_traceback = theirs->exc_traceback;
    theirs->exc_traceback = saved[0];
    theirs->exc_value = saved[1];
    theirs->exc_type = saved[2];
    for (i = 0; i < 3; i++) {
        Py_INCREF(Py_None);
        saved[i] = Py_None;
    }
#endif
}
#endif

static void
gen_frame_left(PyObject *g, PyCodeObject *co);
static void *
gen_marker(PyObject *g);
#if LE_HAS_INTERPRETER_FRAME
static inline _Py_CODEUNIT **
gen_place_at(PyObject *g);
static void
frame_obj_onto(PyFrameObject *f, le_frame_t *to);
#endif

DEFINEFN PyObject *
psyco_coro_suspend_keep(PyObject *coro, PyObject *value, int real)
{
    suspended_coro = coro;
    suspended_value = value;
    suspended_real = real;
    Py_INCREF(psyco_coro_suspended);
    return psyco_coro_suspended;
}

/* what the suspended body left, for the await that started it: out[0]
   the coroutine, out[1] the value */
DEFINEFN void
psyco_coro_taken(PyObject *out[])
{
    out[0] = suspended_coro;
    out[1] = suspended_value;
    out[2] = suspended_real ? Py_True : Py_False;
    Py_INCREF(out[2]);
    suspended_coro = suspended_value = NULL;
}

/***************************************************************/
/* Handing a running compiled frame to ceval (le_hand_off): the return
   address of the call it waits in is replaced by le_handoff_stub
   (x64/iprocessor.c), the original kept by the record its frame_obj
   word points to (handoff_ret), made for it if none was. When the call
   returns to the stub, which finds the frame's base at the stack
   pointer, le_handoff_returned builds the frame CPython would have
   from the call's record (frames.h:le_call_record_t), with the call's
   result where its level's 'takeover' says, lets go of what the compiled frame
   holds, runs ceval on it (resume_fill, resume_eval), and returns ceval's
   result to the frame's caller as the frame's own return would. Where
   the call fails, or the record can't give a value ceval needs, the frame
   goes on compiled. A generator's body goes on in ceval in its generator
   after the frames inlined in it, and returns to its resumer as a yield
   or an end does (gen_call_goes_on). */

/* the stub is in the return slot 'at' of the call a frame waits in: the
   frame's base is above it, and its record keeps the return address the
   stub replaced */
DEFINEFN code_t *
le_handoff_original(code_t **at)
{
    le_frame_rec_t *r;
    if (*at == le_walked_stub)
        return (code_t *)walked_owner(at)->walked_words[0];
    if (*at != le_handoff_stub)
        return *at;
    r = rec_at((char *)at[1]);
    return r != NULL && r->handoff_ret != NULL ? r->handoff_ret : *at;
}

/* the values a walk for the references a frame owns has seen: one list
   outside compact instances and links, another inside them */
struct owned_seen {
    vinfo_t **v;
    int n, size;
};

static bool
owned_seen_first(struct owned_seen *s, vinfo_t *vi, bool *failed)
{
    int i;
    for (i = 0; i < s->n; i++)
        if (s->v[i] == vi)
            return false;
    if (le_grow(&s->v, &s->size, s->n + 1, 32, sizeof *s->v) < 0) {
        *failed = true;
        return false;
    }
    s->v[s->n++] = vi;
    return true;
}

/* adds the run-time words in 'vi' and its fields that the frame owns a
   reference in, read against 'data', to 'fv': a compact block's word as
   LE_FORM_COMPACT. False if one is not on the stack, or, outside a compact
   instance ('inside' false), a compact instance's block is borrowed. A
   compact instance's fields may hold references of the frame's own, words
   read from its block and kept owned (a function's cell its inlined call
   holds): they are found apart, as a compact instance among them may
   borrow its block. */
static bool
owned_collect(vinfo_t *vi, char *data, frame_values_t *fv,
              struct owned_seen *seen, struct owned_seen *seen_inside,
              bool inside)
{
    int i;
    bool failed = false;
    vinfo_t *b = NULL;
    if (vi == NULL)
        return true;
    if (!owned_seen_first(inside ? seen_inside : seen, vi, &failed))
        return !failed;
    if (is_virtualtime(vi->source) &&
        (PsycoInstance_IsCompact(vi) || PsycoCompact_IsLink(vi))) {
        /* its block, read as its real object (handoff_values), owned */
        b = psyco_block_word(vi);
        if (b != NULL && is_runtime(b->source) && has_rtref(b->source) &&
            getstack(b->source) != RUNTIME_STACK_NONE) {
            fv_add(fv, (long)(data + getstack(b->source)),
                   *(void **)(data + getstack(b->source)), LE_FORM_COMPACT, 1);
            if (fv->failed)
                return false;
        }
        /* or one its caller gave it (codegen.c:owned_walk) */
        else if ((!inside &&
                  !(b != NULL && is_runtime(b->source) &&
                    !has_rtref(b->source) && PsycoCompact_Given(vi))) ||
                 (b != NULL && is_runtime(b->source) && has_rtref(b->source)))
            return false;
        inside = true;
    }
    else if (is_runtime(vi->source) && has_rtref(vi->source)) {
        if (getstack(vi->source) == RUNTIME_STACK_NONE)
            return false;
        fv_add(fv, (long)(data + getstack(vi->source)),
               *(void **)(data + getstack(vi->source)),
               Psyco_KnownType(vi) == &le_block_type ? LE_FORM_COMPACT
                                                     : LE_FORM_REAL,
               1);
        if (fv->failed)
            return false;
    }
    if (vi->array != NULL)
        for (i = 0; i < vi->array->count; i++)
            if (vi->array->items[i] != b &&
                !owned_collect(vi->array->items[i], data, fv, seen,
                               seen_inside, inside))
                return false;
    return true;
}

/* lets go of the references in 'fv' (handoff_owned) */
static void
owned_drop(frame_values_t *fv)
{
    int i;
    for (i = 0; i < fv->n; i++)
        if (fv->v[i].form == LE_FORM_COMPACT)
            Le_DECREF((uintptr_t)fv->v[i].value | LE_COMPACT_TAG);
        else
            Py_DECREF((PyObject *)fv->v[i].value);
    PyMem_Free(fv->v);
}

/* every reference the machine frame whose frame base is 'base' owns in
   the call of record 'r', into 'fv' (to free); false if one can't be
   had */
static bool
handoff_owned(le_call_record_t *r, char *base, frame_values_t *fv)
{
    vinfo_array_t *a = le_record_thaw(r);
    struct owned_seen seen = {NULL, 0, 0}, seen_inside = {NULL, 0, 0};
    int i;
    bool ok = true;
    for (i = 0; i < a->count && ok; i++)
        ok = owned_collect(a->items[i], le_record_data(r, base), fv, &seen,
                           &seen_inside, false);
    le_record_thaw_done(r, a);
    PyMem_Free(seen.v);
    PyMem_Free(seen_inside.v);
    return ok;
}

/* whether every value ceval goes on with in level 'level' of record 'r'
   can be read (handoff_values) */
static bool
handoff_readable(le_call_record_t *r, int level)
{
    vinfo_array_t *a = le_record_thaw(r);
    PyCodeObject *co = le_record_code(r, level);
    int n, i, stack_base, nlocals = le_code_nlocalsplus(co);
    int kept = r->frame[level].stacktop;
    vinfo_t **vl = le_record_level_vlocals(r, a, level, &n);
    bool ok = true;
    vl += INDEX_LOC_LOCALS_PLUS;
    n -= INDEX_LOC_LOCALS_PLUS;
    stack_base = n - co->co_stacksize;
    if (stack_base < nlocals)
        stack_base = nlocals;
    for (i = 0; i < nlocals + kept && ok; i++) {
        int at = i < nlocals ? i : stack_base + i - nlocals;
        vinfo_t *vi = at < n ? vl[at] : NULL;
        ok = vi != NULL ? record_readable(vi) : i < nlocals;
    }
    le_record_thaw_done(r, a);
    return ok;
}

/* whether ceval can take the frame whose frame base is 'base' over as the
   call of its record 'r' returns: every level waits in a call ceval can
   go on after, and every value ceval goes on with can be given */
static bool
handoff_takes_over(le_call_record_t *r, char *base)
{
    frame_values_t fv = {NULL, 0, 0, false};
    bool owned;
    int k;
    for (k = 0; k < r->count; k++)
        if (r->frame[k].takeover == LE_TAKEOVER_NONE ||
            !handoff_readable(r, k))
            return false;
    owned = handoff_owned(r, base, &fv);
    PyMem_Free(fv.v);
    return owned;
}

/* whether the code after the call of record 'r' can be compiled again to
   go on to the first instruction boundary where ceval can take the frame
   over, and hand it over there (dispatcher.c:psyco_replay_compile), a
   generator's body in its generator */
static bool
handoff_continues(le_call_record_t *r)
{
    return r->cont_from != NULL;
}

/* the frame the walk 'w' gives, its machine frame's own level, waits in
   its call, to go on in ceval as the call returns, if every level of its
   record can; 'for_tools' if only while a tool is on. -1 with MemoryError
   if there's no memory for it: the frame goes on compiled. */
static int
handoff_add(const le_walk_t *w, bool for_tools)
{
    le_call_record_t *r = w->rec;
    code_t **at = (code_t **)w->slot;
    le_frame_rec_t *fr;
    bool takes;
    le_compiling_t *c;
    if (compile_call(w->slot)) {
        /* the code being compiled for it is compiled again, to go on to
           where ceval can take it over, when the compile ends */
        if ((c = compiling_find(w->base)) != NULL)
            c->handed_off = true;
#if ALL_CHECKS
        else
            psyco_fatal_msg("a hand-off reached a compile it can't follow");
#endif
        return 0;
    }
    if (r->count == 0 || *at == le_handoff_stub ||
        (hidden_frames != NULL && is_hidden(w->base)))
        return 0;
    /* ceval takes over after the calls the levels wait in; or, where it
       can't, the frame goes on to the end of the instruction first */
    takes = handoff_takes_over(r, w->base);
    if (!takes && !handoff_continues(r))
        psyco_fatal_msg("a hand-off's call has no way to ceval");
    /* a body ceval can't take over here goes on compiled to where it can
       (or, run as its consumer's call, psyfunc.c:psyco_call_genexpr, to
       its end), its generator made real only there */
    if (takes && r->co != NULL && is_body_code(r->co) &&
        on_tiny_stack(w->base)) {
        /* a generator's body goes on in ceval in the generator, after the
           frames inlined in it (le_handoff_returned), for its locals
           written or a tool turned on */
        PyObject *g;
        le_gen_words_t *was = body_words(w->base);
        if ((g = le_gen_real_of_words(was)) == NULL ||
            !body_frame_made(body_words(w->base), g)) {
            if (PyErr_Occurred() && PyErr_ExceptionMatches(PyExc_MemoryError))
                return -1;
            PyErr_Clear();
            return 0;
        }
        if ((fr = rec_make(w->base)) == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        fr->body = 1;
        fr->gen = g;
        /* made real by this: the step running it reads its outcome from
           the block's words it called through */
        if (was != body_words(w->base))
            fr->step_words = was;
    }
    /* the original return address is kept by the frame's record, where
       the stub finds it */
    else if ((fr = rec_make(w->base)) == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    /* a count remembered for the callee is forgotten, so that the stub
       keeps the callee's real return address */
    if (*at == le_walked_stub)
        psyco_walked_forget(walked_owner(at));
    fr->handoff_ret = *at;
    fr->for_tools = for_tools;
    *at = le_handoff_stub;
    /* a value it shares with frames it called is built from its own
       record as it is handed off: the innermost of them, whose fields have
       every write, goes first */
    {
        vinfo_array_t *a = le_record_thaw(r);
        shared_words_hand_off(a, le_record_data(r, w->base), 0);
        le_record_thaw_done(r, a);
    }
    return 0;
}

DEFINEFN int
le_hand_off_caller(void)
{
    char **slot = (char **)le_thread_state_get()->current_frame - 1;
    return hand_off_frame(slot[1]) < 0 ? -1 : 0;
}

DEFINEFN PyFrameObject *
le_gen_calling_body_frame(void)
{
    char **slot = (char **)le_thread_state_get()->current_frame - 1;
    return le_gen_body_frame(body_words(slot[1]), NULL);
}

DEFINEFN int
le_hand_off_thread(le_thread_state *t)
{
    le_walk_t w;
    bool more;
    /* each machine frame once, at its own level, the outermost of its
       record; a standin's too, which le_walk_next passes over: a
       generator it steps goes on in ceval with it */
    for (walk_start(&w, t->tstate, t), more = walk_step(&w); more;
         more = walk_step(&w))
        if (w.rec != NULL && w.level == w.rec->count - 1 &&
            handoff_add(&w, true) < 0)
            return -1;
    return 0;
}

DEFINEFN int
le_hand_off_all(void)
{
    le_thread_state *t, *here = le_thread_state_get();
    PyObject *et, *ev, *etb;
    bool failed = false;
    PyErr_Fetch(&et, &ev, &etb);
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t))
        if (le_hand_off_thread(t) < 0) {
            PyErr_Clear();
            if (t == here)
                failed = true;
            else
                t->handoff_seen = 0; /* le_eval_breaker_run */
        }
    if (et != NULL || !failed) {
        PyErr_Restore(et, ev, etb);
        return 0;
    }
    PyErr_NoMemory();
    return -1;
}

/***************************************************************/
/* An object's class assigned. Compiled code keeps the classes it learnt
   of the objects it holds across calls and frees, so assigning
   __class__ hands every compiled frame, on every thread, to ceval at the
   call it waits in, and every paused generator body at its next resume.
   LeJIT's setter stands in for object's __class__ setter, which every
   assignment from Python goes through (object.__setattr__ and setattr
   included); C code that sets ob_type itself isn't seen. */

static setter cpython_class_set;
static PyGetSetDef class_getset;

/* the paused bodies' frame bases, found before any is handed off, as
   making a generator real can run Python */
typedef struct {
    char **bases;
    int n, size;
} paused_bases_t;

static void
paused_base(char *stack, void *arg)
{
    paused_bases_t *p = (paused_bases_t *)arg;
    le_gen_words_t *w = LE_GEN_TOP(stack)->owner;
    if (w == NULL || le_gen_state(w->call) != LE_GEN_SUSPENDED)
        return;
    if (le_grow(&p->bases, &p->size, p->n + 1, 8, sizeof *p->bases) < 0)
        p->n = -1;
    else if (p->n >= 0)
        p->bases[p->n++] = LE_GEN_FRAME_BASE(stack);
}

/* every compiled frame and paused body handed to ceval; -1 with
   MemoryError if one couldn't be */
static int
hand_off_everything(void)
{
    le_thread_state *t;
    le_walk_t w;
    bool more;
    paused_bases_t paused = {NULL, 0, 0};
    PyObject *et, *ev, *etb;
    int i, r = 0;
    PyErr_Fetch(&et, &ev, &etb);
    for (t = le_thread_state_next(NULL); t != NULL && r == 0;
         t = le_thread_state_next(t))
        /* every machine frame, a standin's too, which le_walk_next passes
           over: it would go on compiled with the classes it knew */
        for (walk_start(&w, t->tstate, t), more = walk_step(&w);
             more && r == 0; more = walk_step(&w))
            if (w.rec != NULL && w.level == w.rec->count - 1)
                r = handoff_add(&w, false);
    if (r == 0) {
        le_gen_stacks_each(paused_base, &paused);
        r = paused.n < 0 ? -1 : 0;
    }
    /* a body that can't go to ceval at its yield goes on compiled */
    for (i = 0; r == 0 && i < paused.n; i++)
        if (!gen_hand_off(paused.bases[i]) && PyErr_Occurred() &&
            PyErr_ExceptionMatches(PyExc_MemoryError))
            r = -1;
    PyMem_Free(paused.bases);
    PyErr_Clear();
    PyErr_Restore(et, ev, etb);
    if (r < 0)
        PyErr_NoMemory();
    return r;
}

static int
class_set(PyObject *self, PyObject *value, void *closure)
{
    PyTypeObject *was = Py_TYPE(self);
    int r;
    if (value == NULL || value == (PyObject *)was)
        return cpython_class_set(self, value, closure);
    /* before, so that out of memory leaves the class as it was; and
       after, for frames that began to wait meanwhile (an audit hook) */
    if (hand_off_everything() < 0)
        return -1;
    /* the old class, and what it holds, goes only once no compiled frame
       goes on with it */
    Py_INCREF(was);
    r = cpython_class_set(self, value, closure);
    if (r == 0 && Py_TYPE(self) != was && hand_off_everything() < 0)
        OUT_OF_MEMORY();
    Py_DECREF(was);
    return r;
}

/* A class compiled code checked changed. A path checks a class's state
   once and relies on it until the path ends, across calls and frees
   (pobject.c:type_changed). Where CPython has type watchers, a change to a
   class it watches while the class has a valid version tag, from Python or
   from C (PyType_Modified, a base's change reaching it), tells LeJIT. Each
   path's first check of the class is a spot (pobject.c:
   class_spot_or_check), made a jump here to where the path goes on with
   the class changed, so code entered later never relies on the old state;
   where a spot trips, every compiled frame and paused body goes to ceval
   as a __class__ assignment sends them. A class with no valid tag tells no
   one, but then no path relies on it: its first check fails. */
#if LE_HAS_TYPE_WATCHERS
DEFINEVAR int le_class_watcher = -1;

#if LE_HAS_SHARED_KEYS_GROWTH_TOLD
PyAPI_FUNC(uint32_t)
    _PyDictKeys_GetVersionForCurrentState(PyInterpreterState *,
                                          PyDictKeysObject *);

/* CPython tells of a change to a class as a new name goes into the
   class's shared keys, having set their version to 0, which nothing else
   does to them. No lookup on the class finds anything else, and compiled
   code reads the keys as they are (pobject.c:values_fixed_get), so that
   is no change to LeJIT. LeJIT gives the keys a version each time it
   relies on the class, and again as each new name goes in, so keys at 0
   while CPython tells of a change are a new name going in. */
static bool keys_versions_out; /* CPython has none left to give */

static PyDictKeysObject *
shared_keys(PyTypeObject *tp)
{
    le_dictkeys_t *keys;
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE))
        return NULL;
    keys = (le_dictkeys_t *)((PyHeapTypeObject *)tp)->ht_cached_keys;
    if (keys == NULL || keys->dk_kind != DICT_KEYS_SPLIT)
        return NULL;
    return (PyDictKeysObject *)keys;
}

static void
shared_keys_version(PyTypeObject *tp)
{
    PyDictKeysObject *keys = shared_keys(tp);
    if (keys != NULL && _PyDictKeys_GetVersionForCurrentState(
                            PyInterpreterState_Get(), keys) == 0)
        keys_versions_out = true;
}

static bool
shared_keys_growing(PyTypeObject *tp)
{
    PyDictKeysObject *keys = shared_keys(tp);
    if (keys == NULL || keys_versions_out ||
        ((le_dictkeys_t *)keys)->dk_version != 0)
        return false;
    shared_keys_version(tp);
    return true;
}
#endif

static int
class_changed(PyTypeObject *tp)
{
    /* CPython tells of a change only while the tag is valid, but of a
       class being freed whatever its tag */
    if (tp->tp_version_tag == 0)
        return 0;
#if LE_HAS_SHARED_KEYS_GROWTH_TOLD
    if (shared_keys_growing(tp))
        return 0;
#endif
#if LE_HAS_GC_COLLECTING_MARK && LE_HAS_GC_HEAD_INTERNAL
    /* the collector clearing a class it found garbage (type_clear) tells
       of a change too, and the class still has the collector's mark, bit 1
       of _gc_prev, the word before it. No path relies on that class: the
       code a frame runs holds each class its guards read, so a class it
       checked is never garbage */
    if (((uintptr_t *)tp)[-1] & 2)
        return 0;
#endif
#if LE_CLASS_SPOTS
    /* a path relies on the class only past a spot of it, listed until it
       trips: with none listed, no frame relies on the old state, as those
       past a spot were handed off when it tripped and later ones take its
       jump. A class that changed too often gets no spots again
       (pobject.c:class_watched), and needs watching no more */
    if (!le_class_spots_trip(tp)) {
        if (le_class_spot_trips(tp) >= LE_GLOBAL_SPOT_TRIPS)
            PyType_Unwatch(le_class_watcher, (PyObject *)tp);
        return 0;
    }
#endif
    if (hand_off_everything() < 0)
        OUT_OF_MEMORY();
    return 0;
}

DEFINEFN void
le_class_watch(PyTypeObject *tp)
{
#if LE_HAS_SHARED_KEYS_GROWTH_TOLD
    shared_keys_version(tp);
#endif
    if (le_class_watcher >= 0 &&
        PyType_Watch(le_class_watcher, (PyObject *)tp) < 0)
        OUT_OF_MEMORY(); /* only for a bad id or a non-type */
}
#else
DEFINEFN void
le_class_watch(PyTypeObject *tp)
{
    (void)tp;
}
#endif

static void
class_setter_init(void)
{
    PyGetSetDef *cpython;
#if LE_HAS_TYPE_WATCHERS
    le_class_watcher = PyType_AddWatcher(class_changed);
    if (le_class_watcher < 0)
        PyErr_Clear(); /* all taken: paths forget classes after calls */
#endif
    class_getset.set = class_set;
    cpython = getset_replace(&PyBaseObject_Type, "__class__", &class_getset);
    if (cpython == NULL || cpython->set == NULL)
        psyco_fatal_msg("object has no __class__ setter");
    cpython_class_set = cpython->set;
}

/***************************************************************/
/* A generator's block a compiled frame holds made real. Compiled code
   waiting in a call goes on after it with what it knew of the values it
   holds when it was compiled: a generator's block laid out as when it
   was made. Making such a block real makes that false, and nothing
   checks it after the call: instead, each compiled frame that holds the
   block (each machine frame once, its inlined levels with it) is handed
   to ceval at the call it waits in (handoff_add). A paused body checks
   its blocks as it is resumed (pycompiler.c:pause_blocks). */

/* the compiles open on every thread, by their frames' frame bases
   (le_compile_begin) */
static le_compiling_t *compiling;

DEFINEFN void
le_compile_begin(le_compiling_t *c, char *base)
{
    le_compiler_t *cm = le_compiler();
    c->base = base;
    c->handed_off = false;
    c->next = compiling;
    compiling = c;
    c->outer = cm->compiling;
    c->outer_handoff = cm->handoff_compile;
    cm->compiling = c;
    cm->handoff_compile = false;
}

DEFINEFN void
le_compile_end(le_compiling_t *c)
{
    le_compiler_t *cm = le_compiler();
    le_compiling_t **p = &compiling;
    while (*p != c) p = &(*p)->next;
    *p = c->next;
    cm->compiling = c->outer;
    cm->handoff_compile = c->outer_handoff;
}

/* the open compile of the frame of frame base 'base', or NULL */
static le_compiling_t *
compiling_find(char *base)
{
    le_compiling_t *c;
    for (c = compiling; c != NULL; c = c->next)
        if (c->base == base)
            return c;
    return NULL;
}

/* whether the machine frame the walk 'w' gives at its own level holds
   the block 'c' in the call it waits in; where that can't be read for
   lack of memory, it is taken to */
static bool
frame_holds(const le_walk_t *w, void *c)
{
    frame_values_t fv = {NULL, 0, 0, false};
    bool r;
    int i;
    record_values(w->rec, w->base, &fv);
    r = fv.failed;
    for (i = 0; i < fv.n && !r; i++)
        r = fv.v[i].form == LE_FORM_COMPACT && fv.v[i].value == c;
    PyMem_Free(fv.v);
    return r;
}

DEFINEFN void
le_holders_hand_off(void *c, char *maker)
{
    PyObject *et, *ev, *etb;
    le_thread_state *t;
    le_walk_t w;
    PyErr_Fetch(&et, &ev, &etb);
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t))
        for (walk_start(&w, t->tstate, t); walk_step(&w);)
            /* each machine frame once, at its own level; a standin's
               too, which walks pass over */
            if (w.rec != NULL && w.rec->count > 0 &&
                w.level == w.rec->count - 1 && w.base != maker &&
                frame_holds(&w, c) && handoff_add(&w, false) < 0)
                /* the block is real already, and the frame can't go on
                   compiled */
                OUT_OF_MEMORY();
    PyErr_Restore(et, ev, etb);
}

/* the builtins of a frame of 'func' (or, NULL, of code run in 'globals'),
   as CPython's frame takes them; borrowed */
static PyObject *
handoff_builtins(PyObject *globals, PyFunctionObject *func)
{
    static PyObject *key;
    PyObject *b;
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    if (func != NULL)
        return func->func_builtins;
#else
    (void)func;
#endif
    if (key == NULL &&
        (key = PyUnicode_InternFromString("__builtins__")) == NULL)
        PyErr_Clear();
    b = key == NULL ? NULL : PyDict_GetItem(globals, key);
    if (b != NULL && PyModule_Check(b))
        b = PyModule_GetDict(b);
    return b != NULL ? b : PyEval_GetBuiltins();
}

/* the values ceval goes on with in level 'level' of record 'r' of the
   machine frame whose frame base is 'base', new references in 'values':
   the frame's 'nlocals' locals, then its first 'kept' stack items, which
   may be NULL. A virtual value held in several places is built once. False if
   one can't be had, none taken then. */
static bool
handoff_values(le_call_record_t *r, int level, char *base, PyObject **values,
               int nlocals, int kept)
{
    vinfo_array_t *a = le_record_thaw(r);
    char *data = le_record_data(r, base);
    PyCodeObject *co = le_record_code(r, level);
    int n, i, k = 0, stack_base, once;
    vinfo_t **vl = le_record_level_vlocals(r, a, level, &n);
    bool ok = true;
    PyObject *t, *v, *tb;
    PyObject *(*reader_was)(vinfo_t *, char *) = le_direct_reader;
    le_frame_rec_t *fr = rec_at(base);
    frame_level_t *lv = fr != NULL ? &fr->level[r->count - 1 - level] : NULL;
    if (lv != NULL && (lv->written == NULL || level_code(lv) != co))
        lv = NULL;
    vl += INDEX_LOC_LOCALS_PLUS;
    n -= INDEX_LOC_LOCALS_PLUS;
    stack_base = n - co->co_stacksize;
    if (stack_base < nlocals)
        stack_base = nlocals;
    PyErr_Fetch(&t, &v, &tb);
    le_direct_reader = NULL;
    once = psyco_direct_once_begin();
    /* a value a proxy's hand-off built for a local is the object
       wherever else the frame holds it (le_proxy_place_value) */
    for (i = 0; lv != NULL && i < nlocals && i < n && i < 64; i++)
        if ((lv->read_built >> i) & 1 && vl[i] != NULL)
            psyco_direct_once_put(vl[i], lv->written[i]);
    for (i = 0; lv != NULL && i < lv->nstack_built && stack_base + i < n; i++)
        if (lv->stack_built[i] != NULL && vl[stack_base + i] != NULL)
            psyco_direct_once_put(vl[stack_base + i], lv->stack_built[i]);
    for (i = 0; i < nlocals + kept && ok; i++) {
        int at = i < nlocals ? i : stack_base + i - nlocals;
        vinfo_t *vi = at < n ? vl[at] : NULL;
        PyObject *o = NULL;
        if (vi == NULL)
            ok = i < nlocals;
        else if (is_compiletime(vi->source)) {
            o = (PyObject *)CompileTime_Get(vi->source)->value;
            Py_XINCREF(o);
        }
        else if (is_runtime(vi->source)) {
            if (getstack(vi->source) == RUNTIME_STACK_NONE)
                ok = false;
            else {
                o = (PyObject *)direct_read_vinfo(vi, data);
                Py_XINCREF(o);
            }
        }
        else if ((o = direct_xobj_vinfo(vi, data)) == NULL) {
            PyErr_Clear();
            ok = false;
        }
        values[k++] = o;
    }
    psyco_direct_once_end(once);
    le_direct_reader = reader_was;
    PyErr_Restore(t, v, tb);
    le_record_thaw_done(r, a);
    if (!ok)
        for (i = 0; i < k; i++) Py_XDECREF(values[i]);
    return ok;
}

/* what ceval goes on with in one level of a hand-off */
typedef struct {
    int level; /* the record's */
    PyCodeObject *co;
    PyObject *globals;
    PyFunctionObject *func;
    int nlocals, nstack;
    PyObject **values; /* the locals, then 'nstack' stack items */
    struct resume_s *st;
    int call_units; /* a level out from the innermost: its call's units */
    /* the frame object compiled code holds in the level (record_held), or
       NULL */
    PyFrameObject *held;
    /* a generator compiled into the loop of the level out: its real
       object, made for the hand-off, a tiny stack for it if it pauses in
       ceval, and publish's marker in its frame before the frame was
       built */
    PyObject *gen;
    char *gen_stack;
    void *marker;
} handoff_level_t;

/* the place ceval goes on from in level 'level' of record 'r' */
static int
handoff_lasti(le_call_record_t *r, int level)
{
    PyCodeObject *co = le_record_code(r, level);
    int at = r->frame[level].f_lasti;
    /* a step's place is moved where its generator's outcome says
       (step_outcome) */
    if (r->frame[level].takeover == LE_TAKEOVER_AFTER ||
        r->frame[level].takeover == LE_TAKEOVER_FREED ||
        r->frame[level].takeover == LE_TAKEOVER_STEP)
        return at;
#if LE_HAS_OPCODE_CALL
    /* ceval keeps KW_NAMES's names outside the frame, for the CALL after
       it: a CALL that has them is run from its KW_NAMES */
    {
        le_code_t c = le_code(co);
        if (le_instr(c, at).op == CALL) {
            int p = at;
            if (LE_HAS_OPCODE_PRECALL)
                le_prev(c, &p);
            if (le_prev(c, &p).op == KW_NAMES)
                at = p;
        }
    }
#else
    (void)co;
#endif
    return at - (int)sizeof(_Py_CODEUNIT);
}

/* the state for inlined level 'level' of the machine frame whose frame
   base is 'base': a new frame; NULL if there is no memory */
static struct resume_s *
level_begin(char *base, int level, handoff_level_t *lv, PyObject *builtins)
{
    struct resume_s *st =
        PyMem_Malloc(sizeof(struct resume_s) +
                     (lv->nlocals + lv->nstack) * sizeof(PyObject *));
    if (st == NULL)
        return NULL;
    memset(st, 0, offsetof(struct resume_s, values));
    if (rec_at(base) != NULL) {
        frame_level_t *kept = &rec_at(base)->level[level];
        st->written_lv = kept;
        if (kept->frame != NULL && !kept->resumed &&
            le_pyframe_code(kept->frame) == lv->co) {
            /* its snapshot written through */
            st->f = level_resume(kept);
            Py_INCREF(st->f);
            le_frame_set_builtins(le_frame_of(st->f), builtins);
            return st;
        }
    }
    /* the frame object compiled code holds */
    if ((st->f = held_resume(lv->held, builtins)) != NULL) {
        lv->held = NULL;
        return st;
    }
#if LE_HAS_INTERPRETER_FRAME
    if (lv->func != NULL) {
        /* as CPython's call has it: no frame object */
        st->func = lv->func;
        st->builtins = builtins;
        return st;
    }
#endif
    st->f = psyco_build_pyframe(lv->co, lv->globals, lv->func);
    if (st->f == NULL) {
        PyMem_Free(st);
        return NULL;
    }
    le_frame_set_builtins(le_frame_of(st->f), builtins);
    return st;
}

/* the inner level's result goes on the stack of 'st', filled */
static void
resume_push(struct resume_s *st, PyObject *v)
{
    le_frame_t *frame = st->frame;
    le_frame_word_put(
        frame, le_code_nlocalsplus(le_frame_code(frame)) + st->nstack, v);
    st->nstack++;
#if LE_HAS_INTERPRETER_FRAME
    le_gen_frame_set_depth(frame, st->nstack);
#else
    le_frame_set_stack_depth(st->f, st->nstack);
#endif
}

/* lets go of what 'lv' holds, d + 1 levels */
static void
handoff_levels_free(handoff_level_t *lv, int d)
{
    int j, i;
    for (j = 0; j <= d; j++) {
        if (lv[j].values != NULL) {
            for (i = 0; i < lv[j].nlocals + lv[j].nstack; i++)
                Py_XDECREF(lv[j].values[i]);
            PyMem_Free(lv[j].values);
        }
        if (lv[j].st != NULL) {
            Py_XDECREF(lv[j].st->f);
            PyMem_Free(lv[j].st);
        }
        Py_CLEAR(lv[j].held);
        if (lv[j].gen_stack != NULL)
            le_gen_stack_free(lv[j].gen_stack);
        lv[j].gen_stack = NULL;
        if (lv[j].gen != NULL)
            coro_finish(lv[j].gen);
        lv[j].gen = NULL;
    }
}

static le_handoff_return_t
gen_call_returned(le_frame_rec_t *fr, char *base, le_call_record_t *rec,
                  long *saved, long k, bool raised, le_handoff_return_t r);
static struct resume_s *
gen_frame_build(le_frame_rec_t *fr, char *base, PyObject *sent, bool raised,
                bool running);
static le_handoff_return_t
gen_call_goes_on(le_frame_rec_t *fr, char *base, char **out,
                 struct resume_s *st, void *marker, long *saved,
                 le_handoff_return_t r);
static void *
gen_marker(PyObject *g);

#if LE_HAS_FRAME_INSTR_PTR
/* how many units the place of level 'level' of record 'r', waiting in a
   call, is moved back to be at its call, as CPython's frame is while the
   callee runs, until it goes on after it */
static int
call_units(le_call_record_t *r, int level)
{
    le_code_t c = le_code(le_record_code(r, level));
    int next = le_record_lasti(r, level) + LE_UNIT, p = next;
    le_prev(c, &p);
    while (le_op(c, p) == EXTENDED_ARG) p += LE_UNIT;
    return (next - p) / LE_UNIT;
}
#endif

static PyObject *
gen_ceval_run(PyObject *g, struct resume_s *st, bool running, bool *paused);
#if !LE_HAS_EXCEPTION_TABLE
static void
handled_moved(PyGenObject *gen, PyObject **saved);
#endif

#if !LE_HAS_INTERPRETER_FRAME
static PyObject *
ceval_awaited(le_frame_t *frame, char *base);
#endif

/* the generator 'g', whose frame 'f' ceval has left paused, in ceval's
   hands from now on, as a handed-off generator is: its record on the tiny
   stack 'stack' of its own, which only that record needs, its frame object
   the record's (taken from 'lv', the level that kept it, if any), its later
   steps ceval's (le_gen_handoff_resumed); 'marker' publish's, put back
   in its frame's place, CPython's place then kept in the record */
static void
gen_in_ceval(PyObject *g, PyFrameObject *f, frame_level_t *lv, char *stack,
             void *marker)
{
    le_gen_words_t *w;
    le_frame_rec_t *fr;
#if LE_HAS_INTERPRETER_FRAME
    _Py_CODEUNIT *place = LE_FRAME_PLACE(le_frame_of(f));
    /* the words are found through the marker */
    *gen_place_at(g) = (_Py_CODEUNIT *)marker;
#else
    PyFrameObject *own = ((PyGenObject *)g)->gi_frame;
    (void)marker;
    Py_CLEAR(f->f_back);
    if (own != NULL && own != f) {
        /* CPython's own send (gen_send_ex, which ceval's YIELD_FROM
           calls) reads the generator's frame object, LeJIT's: paused
           where ceval paused it, its inner on its stack (borrowed), as
           publish leaves one paused by compiled code */
        PyObject *inner = ceval_awaited(le_frame_of(f), NULL);
        own->f_lasti = f->f_lasti;
        own->f_valuestack[0] = inner;
        le_frame_set_stack_depth(own, inner != NULL);
#if LE_HAS_FRAME_STATE
        own->f_state = FRAME_SUSPENDED;
#endif
    }
#endif
    w = le_gen_real_words(g);
    w->stack = stack;
    LE_GEN_TOP(stack)->owner = w;
    if (!level_carried(lv != NULL && lv->frame == f ? lv : NULL, f,
                       LE_GEN_FRAME_BASE(stack)) ||
        (fr = rec_at(LE_GEN_FRAME_BASE(stack))) == NULL)
        psyco_fatal_msg("a generator handed to ceval has no record");
    fr->gen = g;
    fr->in_ceval = 1;
#if LE_HAS_INTERPRETER_FRAME
    fr->place = place;
#endif
    w->call = le_gen_handoff_stub;
}

/* the generator 'g', whose frame 'f' of code 'co' ceval ran to its end,
   finished as gen_send_ex leaves it; 'stack' not needed */
static void
gen_ran_out(PyObject *g, PyFrameObject *f, PyCodeObject *co, char *stack,
            void *marker)
{
    le_gen_stack_free(stack);
#if LE_HAS_INTERPRETER_FRAME
    *gen_place_at(g) = (_Py_CODEUNIT *)marker;
    /* its frame the frame object's, where ceval hasn't given it */
    le_gen_frame_give_back((PyGenObject *)g);
#else
    (void)marker;
    f->f_gen = NULL;
#endif
    gen_frame_left(g, co);
    le_gen_real_finished(g);
}

/* ceval runs the frame of the generator 'g' that 'st' says, filled, as a
   step of it from where compiled code left it running ('lv' the level that
   kept its frame object, if any; 'stack' a tiny stack for it, 'marker'
   publish's, read before its frame was built): its result, and in
   '*paused' whether it yielded, the generator then in ceval's hands
   (gen_in_ceval), else finished. 'st' goes. */
static PyObject *
gen_level_run(PyObject *g, struct resume_s *st, frame_level_t *lv, char *stack,
              void *marker, bool *paused)
{
    PyFrameObject *f = st->f;
    PyCodeObject *co = le_frame_code(st->frame);
    PyObject *result;
    Py_INCREF(f);
    Py_INCREF(g); /* the run may drop every other reference */
    result = gen_ceval_run(g, st, true, paused);
    if (*paused)
        gen_in_ceval(g, f, lv, stack, marker);
    else
        gen_ran_out(g, f, co, stack, marker);
    Py_DECREF(f);
    Py_DECREF(g);
    return result;
}

/* the frame 'frame' to go on at the instruction after the one at 'lasti'
   (bytes), as resume_fill places it */
static void
frame_place(le_frame_t *frame, int lasti)
{
    le_frame_set_lasti(frame, le_lasti_of(lasti));
#if LE_HAS_FRAME_INSTR_PTR
    LE_FRAME_PLACE(frame)++;
#endif
}

/* the top item of the stack of 'st', filled, taken off: a new
   reference */
static PyObject *
resume_pop(struct resume_s *st)
{
    le_frame_t *frame = st->frame;
    PyObject *v;
    st->nstack--;
    v = le_frame_word_take(
        frame, le_code_nlocalsplus(le_frame_code(frame)) + st->nstack);
#if LE_HAS_INTERPRETER_FRAME
    le_gen_frame_set_depth(frame, st->nstack);
#else
    le_frame_set_stack_depth(st->f, st->nstack);
#endif
    return v;
}

DEFINEFN PyObject *
le_gen_paused_new(PyFunctionObject *func, int place, PyObject **values,
                  int depth)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    int i, nlocals = le_code_nlocalsplus(co), n = nlocals + depth;
    /* the yield's, or before a YIELD_FROM, which ceval runs again */
    int lasti = place - LE_UNIT;
    struct resume_s *st;
    PyObject *g = NULL;
    char *stack = NULL;
    void *marker;
    st = PyMem_Malloc(sizeof(struct resume_s) + n * sizeof(PyObject *));
    if (st == NULL || (g = le_gen_new_running(func)) == NULL ||
        (stack = le_gen_stack_new(LE_GEN_STACK_UNCOUNTED)) == NULL)
        goto error;
    memset(st, 0, offsetof(struct resume_s, values));
    st->f = psyco_build_pyframe(co, func->func_globals, func);
    if (st->f == NULL)
        goto error;
    le_frame_set_builtins(le_frame_of(st->f),
                          handoff_builtins(func->func_globals, func));
    marker = gen_marker(g);
#if LE_HAS_INTERPRETER_FRAME
    frame_obj_onto(st->f, (le_frame_t *)((char *)g + LE_GEN_FRAME_OFS));
#else
    st->f->f_gen = g; /* borrowed, as CPython's */
    {
        /* the loops around its yield, as its code fixes them */
        int blocks[3 * LE_MAXBLOCKS],
            nb = psyco_code_blocks(co, place, blocks);
        for (i = 0; i < nb; i++)
            psyco_resume_block(st, blocks[3 * i], blocks[3 * i + 1],
                               blocks[3 * i + 2]);
    }
#endif
    memcpy(st->values, values, n * sizeof(PyObject *));
    st->nvalues = n;
    if (!resume_fill(st, lasti, depth))
        OUT_OF_MEMORY(); /* resume_fill fails only making a frame */
#if LE_HAS_INTERPRETER_FRAME
    le_gen_frame_pause(st->frame, lasti / LE_UNIT, depth);
#elif LE_HAS_FRAME_STATE
    st->f->f_state = FRAME_SUSPENDED;
#endif
    gen_in_ceval(g, st->f, NULL, stack, marker);
    le_gen_publish(g);
    Py_DECREF(st->f);
    PyMem_Free(st);
    return g;
error:
    for (i = 0; i < n; i++) Py_XDECREF(values[i]);
    if (stack != NULL)
        le_gen_stack_free(stack);
    if (g != NULL)
        coro_finish(g);
    PyMem_Free(st);
    if (!PyErr_Occurred())
        PyErr_NoMemory();
    return NULL;
}

/* the generator compiled into level 'level' of record 'r' (thawed 'a'),
   running in the level inside it: its vinfo_t on that level's stack, or
   NULL */
static vinfo_t *
step_gen_vinfo(le_call_record_t *r, vinfo_array_t *a, int level)
{
    PyCodeObject *co = le_record_code(r, level);
    int n, i, stack_base;
    vinfo_t **vl = le_record_level_vlocals(r, a, level, &n);
    vl += INDEX_LOC_LOCALS_PLUS;
    n -= INDEX_LOC_LOCALS_PLUS;
    stack_base = n - co->co_stacksize;
    if (stack_base < le_code_nlocalsplus(co))
        stack_base = le_code_nlocalsplus(co);
    for (i = stack_base; i < n && vl[i] != NULL; i++)
        if (PsycoInlineGen_Check(vl[i]) &&
            PsycoInlineGen_Place(vl[i]) == INLGEN_RUNNING)
            return vl[i];
    return NULL;
}

/* UNPACK_SEQUENCE of 'n' finished as ceval's unpack_iterable finishes it,
   over the generator on the stack of 'st' under which are the items taken
   so far, which the generator then 'yielded' (NULL if it returned), as
   compiled code left it (pycompiler.c:unpack_iterated): the items pushed
   in their place, last first; false with the error set, the two taken
   off */
static bool
unpack_finished(struct resume_s *st, int n, PyObject *yielded)
{
    PyObject *gen = resume_pop(st), *got = resume_pop(st), *v;
    PyObject **items = PyMem_Malloc((n + 2) * sizeof(PyObject *));
    Py_ssize_t k = 0, i;
    bool ok = false;
    if (items == NULL) {
        PyErr_NoMemory();
        Py_XDECREF(yielded);
        goto done;
    }
    for (i = 0; i < PyTuple_GET_SIZE(got) && k <= n; i++) {
        items[k] = PyTuple_GET_ITEM(got, i);
        Py_INCREF(items[k++]);
    }
    if (yielded != NULL)
        items[k++] = yielded;
    while (yielded != NULL && k < n && (v = PyIter_Next(gen)) != NULL)
        items[k++] = v;
    if (k == n && yielded != NULL && (v = PyIter_Next(gen)) != NULL)
        items[k++] = v;
    if (PyErr_Occurred())
        ;
    else if (k < n)
        PyErr_Format(PyExc_ValueError, LE_MSG_UNPACK_NOT_ENOUGH, n, (int)k);
    else if (k > n)
        PyErr_Format(PyExc_ValueError, LE_MSG_UNPACK_TOO_MANY, n);
    else {
        for (i = n; i--;) resume_push(st, items[i]);
        k = 0;
        ok = true;
    }
    for (i = 0; i < k; i++) Py_DECREF(items[i]);
done:
    PyMem_Free(items);
    Py_DECREF(gen);
    Py_DECREF(got);
    return ok;
}

/* how level 'l' of record 'rec', which steps the generator compiled into
   its loop (LE_TAKEOVER_STEP), goes on in ceval after that generator's
   step, which yielded 'result' (with 'paused'), returned it, or raised
   (NULL, the error set): its frame, filled, set for ceval to go on, as
   CPython's instruction leaves it, 'result' taken. 1 to run it; 0 where it
   pauses at once as the generator's yield pauses it (a YIELD_FROM), the
   value its step yields in '*yielded'. */
static int
step_outcome(le_call_record_t *rec, handoff_level_t *l, PyObject *result,
             bool paused, PyObject **yielded)
{
    struct resume_s *st = l->st;
    le_code_t c = le_code(l->co);
    int start = rec->frame[l->level].f_lasti + LE_UNIT;
    le_instr_t in;
    le_prev(c, &start);
    in = le_instr(c, start);
    if (in.op == UNPACK_SEQUENCE) {
        if ((result != NULL && !paused) ||
            (result == NULL && !PyErr_Occurred())) {
            Py_XDECREF(result);
            result = NULL;
        }
        if (result == NULL && PyErr_Occurred()) {
            Py_XDECREF(resume_pop(st));
            Py_XDECREF(resume_pop(st));
        }
        else if (unpack_finished(st, in.arg, result))
            return 1;
        result = NULL;
    }
    if (result == NULL) {
        st->throwflag = 1;
        PyErr_Fetch(&st->exc[0], &st->exc[1], &st->exc[2]);
        return 1;
    }
    switch (in.op) {
#if LE_HAS_OPCODE_SEND
        case SEND:
            Py_XDECREF(resume_pop(st)); /* the value sent */
            if (!paused) {
                /* where CPython goes with what it returned */
                if (!LE_HAS_OPCODE_END_SEND)
                    Py_XDECREF(resume_pop(st));
                frame_place(st->frame, in.target - LE_UNIT);
            }
            resume_push(st, result);
            return 1;
#endif
#if LE_HAS_OPCODE_YIELD_FROM
        case YIELD_FROM:
            Py_XDECREF(resume_pop(st)); /* the value sent */
            if (paused) {
                /* paused at it, which ceval runs again when resumed */
                frame_place(st->frame, start - LE_UNIT);
                *yielded = result;
                return 0;
            }
            Py_XDECREF(resume_pop(st));
            resume_push(st, result);
            return 1;
#endif
        default:
            /* FOR_ITER: the value pushed; ended, run again over the
               finished generator, which ends the loop as ceval does */
            if (paused) {
                resume_push(st, result);
            }
            else {
                Py_DECREF(result);
                frame_place(st->frame, start - LE_UNIT);
            }
            return 1;
    }
}

/* level 'l', a generator compiled into its loop, begun (level_begin):
   its frame is its generator's, through a frame object; false if there is
   no memory */
static bool
gen_level_begin(handoff_level_t *l, PyObject *builtins)
{
    struct resume_s *st = l->st;
#if LE_HAS_INTERPRETER_FRAME
    if (st->f == NULL) {
        st->f = psyco_build_pyframe(l->co, l->globals, l->func);
        if (st->f == NULL)
            return false;
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    frame_obj_onto(st->f, (le_frame_t *)((char *)l->gen + LE_GEN_FRAME_OFS));
#else
    (void)builtins;
    st->f->f_gen = l->gen; /* borrowed, as CPython's */
#endif
    return true;
}

/* level 'l' of record 'rec', a generator compiled into its loop, running
   in a handler: the exception that handles, the thread's, moves into the
   generator, and the one the handler saved on its stack back to the
   thread, as ceval keeps a generator's (coro_exc_take) */
static void
gen_exc_take(le_call_record_t *rec, handoff_level_t *l)
{
    PyGenObject *gen = (PyGenObject *)l->gen;
#if LE_HAS_EXCEPTION_TABLE
    long at = psyco_handled_saved(l->co, rec->frame[l->level].f_lasti);
    if (at >= 0)
        exc_take_at(&l->values[l->nlocals + at], &gen->gi_exc_state,
                    PyThreadState_GET()->exc_info);
#else
    le_record_frame_t *rl = &rec->frame[l->level];
    int i;
    for (i = 0; i < rl->nblocks; i++)
        if (rl->blocks[3 * i] == EXCEPT_HANDLER) {
            handled_moved(gen, l->values + l->nlocals + rl->blocks[3 * i + 2]);
            break;
        }
#endif
}

DEFINEVAR bool le_gen_words_giving = false;

/* each generator made real for the hand-off (psyco_direct_once_get)
   among the values 'a' holds, read against 'data', given to the caller
   that shares it through its identity word, where one does
   (le_gen_word_give); the words given counted in 'given', to be taken
   back (words_taken_back) if one can't be. False with MemoryError. */
typedef struct {
    uintptr_t **v;
    int n, size;
} words_given_t;

static bool
words_given(vinfo_array_t *a, char *data, words_given_t *given, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i], *vw;
        PyObject *g;
        if (vi == NULL || !is_virtualtime(vi->source))
            continue;
        if ((vw = psyco_gen_word(vi)) != NULL &&
            (g = psyco_direct_once_get(vi)) != NULL) {
            uintptr_t *word = (uintptr_t *)direct_read_vinfo(vw, data);
            bool ok;
            int k;
            /* held in several places, given once */
            for (k = 0; k < given->n && given->v[k] != word; k++);
            if (k < given->n) {
                Py_DECREF(g);
                continue;
            }
            ok = *word == 0 &&
                 le_grow(&given->v, &given->size, given->n + 1, 8,
                         sizeof *given->v) >= 0 &&
                 le_gen_word_give(word, g) == 0;
            Py_DECREF(g);
            if (!ok) {
                if (!PyErr_Occurred())
                    PyErr_NoMemory();
                return false;
            }
            given->v[given->n++] = word;
        }
        if (depth < 8 && !words_given(vi->array, data, given, depth + 1))
            return false;
    }
    return true;
}

static void
words_taken_back(words_given_t *given)
{
    while (given->n > 0) {
        uintptr_t *word = given->v[--given->n];
        Le_DECREF(*word | LE_COMPACT_TAG);
        *word = 0;
    }
}

/* whether a tool is on for the code of a generator compiled into a
   frame's loop, or not yet stepped, among the values 'a' holds: ceval
   gives its events once the frame hands it over real */
static bool
gens_traced_in(PyThreadState *ts, vinfo_array_t *a, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        vinfo_t *code = NULL;
        if (vi == NULL || !is_virtualtime(vi->source))
            continue;
        if (PsycoInlineGen_Check(vi))
            code = vi->array->items[iINLGEN_CODE];
        else if (PsycoGenexpr_Check(vi) && vi->array->count > iGENEXPR_CODE)
            code = vi->array->items[iGENEXPR_CODE];
        if (code != NULL && is_compiletime(code->source) &&
            le_tracing_now(
                ts, (PyCodeObject *)CompileTime_Get(code->source)->value))
            return true;
        if (depth < 8 && gens_traced_in(ts, vi->array, depth + 1))
            return true;
    }
    return false;
}

static bool
gens_traced(PyThreadState *ts, le_call_record_t *rec)
{
    vinfo_array_t *a = le_record_thaw(rec);
    bool on = gens_traced_in(ts, a, 0);
    le_record_thaw_done(rec, a);
    return on;
}

DEFINEFN le_handoff_return_t
le_handoff_returned(long *sp, long *saved, long k)
{
    le_handoff_return_t r;
    /* the callee returned to the stub with its caller's frame base at the
       stack pointer, whose record keeps the return address the stub
       replaced, which gives the call's record */
    char **slot = (char **)sp - 1;
    char *base = (char *)sp[0];
    le_frame_rec_t *held = rec_at(base);
    code_t *ret;
    le_walk_t w;
    visited_frame_t v;
    FrameRuntime *run;
    long *rax = &saved[LE_RETURN_PARTS];
    PyObject *result = NULL, *exc[3] = {NULL, NULL, NULL};
    PyThreadState *ts = PyThreadState_GET();
    handoff_level_t lv[LE_INLINE_DEPTH + 1];
    frame_values_t fv = {NULL, 0, 0, false};
    le_call_record_t *rec;
    char **out;
    le_frame_t *orig;
    /* a generator's body: its level, 0, goes on in ceval in its
       generator (gen_frame_build), after the frames inlined in it */
    struct resume_s *body_st = NULL;
    void *marker = NULL;
    uintptr_t cf;
    vinfo_array_t *thawed;
    int i, j, d, from, once;
    bool raised, ok, direct, paused = false;
    if (held == NULL || held->handoff_ret == NULL)
        psyco_fatal_msg("a hand-off's call returned unknown");
    ret = held->handoff_ret;
    rec = psyco_call_record_at(ret);
    /* the return slot of the call the frame is in: its frame base's, or a
       body's resume's, above the words its call pushed */
    out = held->body ? (char **)sp + rec->body_above : (char **)base;
    /* the machine frame's own level, as the walk visits it */
    w.slot = slot;
    w.rec = rec;
    w.base = base;
    w.level = rec->count - 1;
    w.chain_next = w.chain_end = NULL;
    w.cf_after = NULL;
    w.state = WALK_COMPILED;
    w.partial = true;
    w.lost = false;
    walk_frame_found(&w);
    walk_visited(&w, &v);
    run = LE_WALK_RUN_OWN(&w)
              ? (FrameRuntime *)GLUE_WORD(w.glue, LE_GLUE_RUN_AT)
              : NULL;
    *slot = (char *)ret;
    held->handoff_ret = NULL;
    /* the frame waits in its call while its values are built, which may
       run Python (a standin's __real__): a walk from here finds it at
       that call, not in the callee's calls, which are gone */
    le_thread_state_get()->current_frame = (uintptr_t)sp;
    d = rec->count - 1;
    /* a level inner than the call's, which returned into it, goes on
       nowhere: what a gc lister built for it goes */
    for (j = d + 1; j <= LE_INLINE_DEPTH; j++)
        if (held->level[j].frame == NULL && held->level[j].written != NULL)
            written_free(level_written_take(&held->level[j]),
                         n_locals_plus(level_code(&held->level[j])));
    /* a C function leaves no context */
    if (!rec->site)
        k = 0;
    /* back in the frame, compiled: the return as it came */
    saved[LE_RETURN_PARTS + 1] = (long)sp;
    r.r10 = k;
    r.target = ret;
    /* an error, a compiled callee's in its error context, a C
       function's as 0 (or -1 from the eval breaker's handler), is
       raised in the innermost frame by ceval, as CPython's call raises
       it there; and at the eval breaker's, one a throw into a body's
       yield from set before it, which the body raises there */
    raised = k == LE_RETURN_ERROR ||
             (rec->frame[0].takeover == LE_TAKEOVER_AFTER ? k == 0 && *rax == 0
              : rec->frame[0].takeover == LE_TAKEOVER_AGAIN
                  ? (int)*rax != 0 || PyErr_Occurred() != NULL
                  : false);
    if (held->for_tools) {
        /* handed off for a tool that is off again */
        held->for_tools = 0;
        for (i = 0; i <= d; i++)
            if (le_tracing_now(ts, le_record_code(rec, i)))
                break;
        if (i > d && !gens_traced(ts, rec)) {
            rec_snapshots_drop(held);
            return r;
        }
    }
    if (!handoff_takes_over(rec, base) ||
        (raised && !PyErr_Occurred() && !(held->body && d == 0)))
        goto replayed;
    if (held->body && d == 0)
        return gen_call_returned(held, base, rec, saved, k, raised, r);
    from = held->body;
    /* a coroutine's body run as a call from its await (GENEXPR_DIRECT),
       the machine frame's own level: it goes on in ceval in its
       coroutine, as a generator compiled into its loop does */
    direct = !held->body && is_body_code(le_record_code(rec, d));
    if (raised)
        PyErr_Fetch(&exc[0], &exc[1], &exc[2]);

    /* each level's values, the machine frame's (level 0) first; a virtual
       value several levels hold (a list an inlined call was given) is
       built once for all of them */
    memset(lv, 0, (d + 1) * sizeof(handoff_level_t));
    thawed = le_record_thaw(rec);
    once = psyco_direct_once_begin();
    le_gen_words_giving = true;
    /* a generator compiled into a level's loop, running in the level
       inside it, is made real first: the level's frame becomes its
       generator's frame, and the level out holds that object */
    ok = true;
    for (j = from + 1; j <= d && ok; j++) {
        vinfo_t *vg;
        PyObject *func;
        if (rec->frame[d - j + 1].takeover != LE_TAKEOVER_STEP)
            continue;
        vg = step_gen_vinfo(rec, thawed, d - j + 1);
        func = vg == NULL ? NULL
                          : direct_xobj_vinfo(vg->array->items[iINLGEN_FUNC],
                                              le_record_data(rec, base));
        ok = func != NULL && PyFunction_Check(func) &&
             (lv[j].gen = le_gen_new_running((PyFunctionObject *)func)) !=
                 NULL &&
             (lv[j].gen_stack = le_gen_stack_new(LE_GEN_STACK_UNCOUNTED)) !=
                 NULL;
        Py_XDECREF(func);
        if (ok) {
            lv[j].marker = gen_marker(lv[j].gen);
            psyco_direct_once_put(vg, lv[j].gen);
        }
    }
    if (ok && direct) {
        /* the coroutine a frame read made (coro_realise), taken once
           nothing can fail, or one made now */
        frame_level_t *fl = level_find(base, 0);
        PyFunctionObject *func = visited_function(&v);
        if (fl == NULL || fl->coro == NULL)
            ok =
                func != NULL && (lv[0].gen = le_gen_new_running(func)) != NULL;
        ok = ok && (lv[0].gen_stack =
                        le_gen_stack_new(LE_GEN_STACK_UNCOUNTED)) != NULL;
    }
    for (j = ok ? from : d + 1; j <= d; j++) {
        handoff_level_t *l = &lv[j];
        int kept;
        l->level = d - j;
        l->co = le_record_code(rec, l->level);
        if (j == 0) {
            l->globals = visited_globals(&v);
            l->func = visited_function(&v);
        }
        else {
            /* held by the frame, or constants of its code */
            l->globals = le_record_globals(rec, l->level, base);
            Py_XDECREF(l->globals);
            l->func =
                (PyFunctionObject *)le_record_function(rec, l->level, base);
            Py_XDECREF(l->func);
            if (l->func != NULL && !PyFunction_Check(l->func))
                l->func = NULL;
        }
        kept = rec->frame[l->level].stacktop;
        l->nlocals = le_code_nlocalsplus(l->co);
        l->nstack = kept + (j == d && !raised &&
                            rec->frame[0].takeover == LE_TAKEOVER_AFTER);
        l->values =
            PyMem_Malloc((l->nlocals + l->nstack + 1) * sizeof(PyObject *));
        psyco_record_homes = true;
        shared_returned = true;
        ok = l->values != NULL && l->globals != NULL &&
             handoff_values(rec, l->level, base, l->values, l->nlocals, kept);
        psyco_record_homes = false;
        shared_returned = false;
        if (ok && j > 0)
            l->held = record_held(rec, l->level, base);
        if (!ok) {
            PyMem_Free(l->values);
            l->values = NULL;
            psyco_direct_once_end(once);
            le_gen_words_giving = false;
            le_record_thaw_done(rec, thawed);
            handoff_levels_free(lv, j);
            if (raised)
                PyErr_Restore(exc[0], exc[1], exc[2]);
            /* out of memory: raised from the frame, which ends, as from
               its call; else the code after the call goes on to where
               ceval can take the frame */
            if (!held->body && PyErr_Occurred() &&
                PyErr_ExceptionMatches(PyExc_MemoryError)) {
                PyErr_Clear();
                PyErr_NoMemory();
                if (handoff_owned(rec, base, &fv))
                    owned_drop(&fv);
                else
                    PyMem_Free(fv.v);
                result = NULL;
                goto returned;
            }
            goto replayed;
        }
    }
    if (ok) {
        words_given_t given = {NULL, 0, 0};
        ok = words_given(thawed, le_record_data(rec, base), &given, 0);
        if (!ok)
            words_taken_back(&given);
        PyMem_Free(given.v);
    }
    if (!ok) {
        /* a generator couldn't be made, or given to the caller sharing
           it: as a value that can't be had */
        psyco_direct_once_end(once);
        le_gen_words_giving = false;
        le_record_thaw_done(rec, thawed);
        handoff_levels_free(lv, d);
        if (raised)
            PyErr_Restore(exc[0], exc[1], exc[2]);
        if (!held->body && PyErr_Occurred() &&
            PyErr_ExceptionMatches(PyExc_MemoryError)) {
            PyErr_Clear();
            PyErr_NoMemory();
            if (handoff_owned(rec, base, &fv))
                owned_drop(&fv);
            else
                PyMem_Free(fv.v);
            result = NULL;
            goto returned;
        }
        PyErr_Clear();
        goto replayed;
    }
    psyco_direct_once_end(once);
    le_gen_words_giving = false;
    le_record_thaw_done(rec, thawed);
    if (lv[d].nstack > rec->frame[0].stacktop) {
        /* a compiled callee's return is in its context k, which may be a
           shape: a call from C has no slots, and returns an object */
        le_returns_t *callee =
            rec->site ? LE_RETURN_SITE_OF(rec)->callee : NULL;
        if (callee == NULL || k >= callee->count || callee->shapes[k] == NULL)
            result = (PyObject *)*rax;
        else {
            long slots[LE_RETURN_SLOTS];
            le_return_slots_kept(saved, slots);
            result = le_return_box(callee->shapes[k], slots);
        }
        if (result != NULL)
            lv[d].values[lv[d].nlocals + lv[d].nstack - 1] = result;
        else {
            /* raised in the frame */
            lv[d].nstack--;
            raised = true;
            PyErr_Fetch(&exc[0], &exc[1], &exc[2]);
        }
    }
    if (held->body) {
        held->handoff_ret = ret; /* where gen_frame_build reads */
        marker = gen_marker(held->gen);
        body_st = gen_frame_build(held, base, NULL, false, true);
        if (body_st == NULL) {
            /* the frame goes on compiled */
            held->handoff_ret = NULL;
            handoff_levels_free(lv, d);
            if (raised)
                PyErr_Restore(exc[0], exc[1], exc[2]);
            return r;
        }
        lv[0].st = body_st;
        lv[0].co = le_record_code(rec, d);
    }
    else if (!handoff_owned(rec, base, &fv)) {
        /* out of memory: raised from the frame, which ends, as from its
           call; what it owns past those found is lost */
        owned_drop(&fv);
        handoff_levels_free(lv, d);
        if (raised) {
            Py_XDECREF(exc[0]);
            Py_XDECREF(exc[1]);
            Py_XDECREF(exc[2]);
        }
        PyErr_NoMemory();
        result = NULL;
        goto returned;
    }
    /* nothing can fail from here: the frames are ceval's */
    for (j = from; j <= d; j++) {
        PyObject *builtins = handoff_builtins(lv[j].globals, lv[j].func);
        if (j == 0 && direct) {
            if (lv[0].gen == NULL) {
                frame_level_t *fl = level_find(base, 0);
                lv[0].gen = fl->coro;
                fl->coro = NULL;
            }
            lv[0].marker = gen_marker(lv[0].gen);
        }
        lv[j].st =
            j == 0 ? resume_begin_at(
                         &v, run, lv[0].co, lv[0].globals, builtins,
                         lv[0].nlocals + lv[0].nstack,
                         direct ? RESUME_FRAME_OBJECT : RESUME_THREAD_FRAME)
                   : level_begin(base, j, &lv[j], builtins);
        if (lv[j].st == NULL)
            break;
        if (lv[j].gen != NULL && !gen_level_begin(&lv[j], builtins))
            break;
    }
    for (i = from; i <= d; i++) Py_CLEAR(lv[i].held);
    owned_drop(&fv);
    /* no walk goes into the calls the frame made: one from ceval's calls
       starts at the return address of the call the frame is in, with its
       caller's frame base above it, as at a call the frame's caller
       makes */
    cf = le_thread_state_get()->current_frame;
    le_thread_state_get()->current_frame = (uintptr_t)(out + 1);
    if (j <= d) {
        if (held->body)
            OUT_OF_MEMORY();
        PyErr_NoMemory();
        for (i = 0; i < 3; i++) Py_XDECREF(exc[i]);
        handoff_levels_free(lv, d);
        result = NULL;
        goto returned;
    }
    /* the exception a generator's handler handles is its generator's,
       innermost first, as compiled code made each the thread's in turn */
    for (j = d; j >= from; j--)
        if (lv[j].gen != NULL)
            gen_exc_take(rec, &lv[j]);
    /* filled outermost first: a frame on the thread's data stack is
       popped by ceval before the next out */
#if LE_HAS_FRAME_INSTR_PTR
    if (held->body) {
        lv[0].call_units = call_units(rec, d);
        LE_FRAME_PLACE(body_st->frame) -= lv[0].call_units;
    }
#endif
    for (j = from; j <= d; j++) {
        handoff_level_t *l = &lv[j];
        struct resume_s *st = l->st;
        int n = l->nlocals + l->nstack;
        memcpy(st->values, l->values, n * sizeof(PyObject *));
        PyMem_Free(l->values);
        l->values = NULL;
        st->nvalues = n;
        if (j == d) {
            st->throwflag = raised;
            memcpy(st->exc, exc, sizeof exc);
        }
#if !LE_HAS_EXCEPTION_TABLE
        for (i = 0; i < rec->frame[l->level].nblocks; i++)
            psyco_resume_block(st, rec->frame[l->level].blocks[3 * i],
                               rec->frame[l->level].blocks[3 * i + 1],
                               rec->frame[l->level].blocks[3 * i + 2]);
#endif
        if (!resume_fill(st, handoff_lasti(rec, l->level), l->nstack)) {
            /* out of memory, 'st' freed: the level out raises MemoryError
               from its call, or the frame does, as from its own call */
            handoff_levels_free(lv + j + 1, d - j - 1);
            if (raised && j < d)
                for (i = 0; i < 3; i++) Py_XDECREF(exc[i]);
            PyErr_Clear();
            PyErr_NoMemory();
            result = NULL;
            if (j == 0)
                goto returned;
            d = j - 1;
            if (d >= from) {
                lv[d].st->throwflag = 1;
                PyErr_Fetch(&lv[d].st->exc[0], &lv[d].st->exc[1],
                            &lv[d].st->exc[2]);
            }
            break;
        }
#if LE_HAS_FRAME_INSTR_PTR
        if (j < d) {
            l->call_units = call_units(rec, l->level);
            LE_FRAME_PLACE(st->frame) -= l->call_units;
        }
#endif
    }
    /* each level's frame calls the next in, which ceval runs first: its
       result, or its exception, goes on in the level out */
    orig = le_frame_current(ts);
    /* the real frame LeCode_Run runs is the thread's already */
    if (orig != NULL && orig == lv[0].st->frame)
        orig = le_frame_back(orig);
#if LE_HAS_INTERPRETER_FRAME
    for (j = 0; j < d; j++) {
        struct resume_s *st = lv[j].st;
        st->frame->previous = j == 0 ? orig : lv[j - 1].st->frame;
#if !LE_HAS_EVAL_FRAME_POPS
        /* a frame object's own frame, which the levels in from it run
           above: a walk from them finds the frame object as its frame's,
           and CPython makes it no other */
        if (st->f != NULL && le_pyframe_owns(st->f) &&
            !le_frame_is_executing(st->f)) {
            le_pyframe_set_executing(st->f, 1);
            st->executing = 1;
        }
#endif
    }
#else
    for (j = 1; j <= d; j++) {
        PyFrameObject *back = lv[j].st->f->f_back;
        /* a generator's is linked as it runs (gen_ceval_run) */
        if (lv[j].gen != NULL)
            continue;
        Py_INCREF(lv[j - 1].st->f);
        lv[j].st->f->f_back = lv[j - 1].st->f;
        Py_XDECREF(back);
    }
    /* the generator's frame is linked to its resumer's while it runs
       (gen_ceval_run) */
    if (held->body) {
        PyFrameObject *back = body_st->f->f_back;
        body_st->f->f_back = orig != NULL ? le_frame_object(orig) : NULL;
        Py_XINCREF(body_st->f->f_back);
        Py_XDECREF(back);
    }
#endif
    for (j = d; j >= from; j--) {
        bool steps =
            j < d && rec->frame[lv[j].level].takeover == LE_TAKEOVER_STEP;
        frame_level_t *kept = rec_at(base) == held ? &held->level[j] : NULL;
        PyObject *yielded = NULL;
        if (j < d && !steps) {
            if (result != NULL)
                resume_push(lv[j].st, result);
            else {
                lv[j].st->throwflag = 1;
                PyErr_Fetch(&lv[j].st->exc[0], &lv[j].st->exc[1],
                            &lv[j].st->exc[2]);
            }
        }
        if (d > 0)
            le_frame_set_current(ts, j == 0 ? orig : lv[j - 1].st->frame);
#if LE_HAS_FRAME_INSTR_PTR
        LE_FRAME_PLACE(lv[j].st->frame) += lv[j].call_units;
#endif
        if (steps && !step_outcome(rec, &lv[j], result, paused, &yielded)) {
            /* paused at once where the generator's yield pauses it, in
               ceval's hands from now on */
#if LE_HAS_FRAME_STATE && !LE_HAS_INTERPRETER_FRAME
            lv[j].st->f->f_state = FRAME_SUSPENDED;
#endif
            gen_in_ceval(lv[j].gen, lv[j].st->f, kept, lv[j].gen_stack,
                         lv[j].marker);
            lv[j].gen_stack = NULL;
            le_gen_publish(lv[j].gen);
            Py_DECREF(lv[j].st->f);
            PyMem_Free(lv[j].st);
            result = yielded;
            paused = true;
        }
        else if (lv[j].gen != NULL) {
            result = gen_level_run(lv[j].gen, lv[j].st, kept, lv[j].gen_stack,
                                   lv[j].marker, &paused);
            lv[j].gen_stack = NULL;
        }
        else {
            result = resume_eval(lv[j].st);
            paused = false;
        }
        if (rec_at(base) == held) {
            held->level[lv[j].level].running = NULL;
            held->level[lv[j].level].follow = 0;
        }
    }
    /* a coroutine's body that suspended in ceval returns the marker to the
       await that started it, which takes the coroutine and the value */
    if (direct && paused) {
        Py_INCREF(lv[0].gen);
        result = psyco_coro_suspend_keep(lv[0].gen, result, 1);
    }
    for (j = from; j <= d; j++) Py_CLEAR(lv[j].gen);
    /* 'held' is read no more unless it is still the frame's: the frames
       ceval ran can have ended it, and its memory be another's */
    if (from) {
        le_frame_set_current(ts, orig);
        le_thread_state_get()->current_frame = cf;
#if !LE_HAS_INTERPRETER_FRAME
        Py_CLEAR(body_st->f->f_back);
#endif
#if LE_HAS_FRAME_INSTR_PTR
        LE_FRAME_PLACE(body_st->frame) += lv[0].call_units;
#endif
        if (rec->frame[d].takeover == LE_TAKEOVER_STEP) {
            /* its loop over a generator compiled into it, which can't
               pause it at once */
            PyObject *yielded = NULL;
            lv[0].level = d;
            (void)step_outcome(rec, &lv[0], result, paused, &yielded);
        }
        else if (result != NULL)
            resume_push(body_st, result);
        else {
            body_st->throwflag = 1;
            PyErr_Fetch(&body_st->exc[0], &body_st->exc[1], &body_st->exc[2]);
        }
        return gen_call_goes_on(held, base, out, body_st, marker, saved, r);
    }
returned:
    /* the machine frame ends here, not at its own exits: its frame
       objects are ceval's, and its record goes */
    if (rec_at(base) == held)
        rec_end(held);
    *rax = (long)result;
    /* the frame returns as its own return would, its caller left to
       remove its arguments: an object in its code's object context (its
       end's), an error in the error context */
    r.target = *(code_t **)base;
    r.r10 = result == NULL ? LE_RETURN_ERROR
                           : le_returns_end_object(le_returns_of(lv[0].co));
    saved[LE_RETURN_PARTS + 1] = (long)(base + sizeof(long));
    return r;
replayed:
    /* the code after the call, compiled again by a replay to it, goes on
       to the first instruction where ceval can take the frame over, and
       hands it over there */
    {
        PyObject *et, *ev, *etb;
        PyErr_Fetch(&et, &ev, &etb);
        r.target = psyco_replay_compile(rec, k, LE_RESPAWN_HANDOFF);
        PyErr_Restore(et, ev, etb);
    }
    return r;
}

/***************************************************************/
/*** Generators: records, frames, the hand-off and the code      ***/
/*** manager's roots (generators.h)                              ***/

/* A generator's body is a compiled machine frame on its tiny stack: its
   frame base b is the top's 'marker' (generators.h:le_gen_top_t), its
   values in slots below. Running, a walk
   reaches it as any frame: by the frame base the call it waits in stored
   above its return address, and on to its resumer from the marker at b
   by the stack pointer above it, at the resume's return address
   (walk_compiled_at). Paused, its call address is read as a return
   address, leading to the yield's record, whose values are read against
   b (paused_body). Its frame object is a snapshot, as any compiled
   frame's (le_gen_body_frame). */

DEFINEFN le_call_record_t *
le_gen_record(le_gen_words_t *w)
{
    code_t *at = w->call;
    if (at == le_gen_handoff_stub) {
        /* a write handed it to ceval, which hasn't run it yet */
        le_frame_rec_t *r = rec_at(LE_GEN_FRAME_BASE(w->stack));
        at = r != NULL && !r->in_ceval ? r->handoff_ret : NULL;
    }
    else if (le_gen_state(at) != LE_GEN_SUSPENDED)
        at = NULL;
    return at != NULL ? psyco_call_record_at(at) : NULL;
}

/* whether the yield whose place is 'lasti' (a record's f_lasti, or a
   frame's, in bytes) in 'co' is a yield from's or an await's, as
   CPython's genobject.c:_PyGen_yf tells: by the instruction after it */
DEFINEFN bool
le_yield_is_from(PyCodeObject *co, int lasti)
{
    le_code_t c = le_code(co);
    int next = lasti + LE_UNIT;
    if (lasti < 0 || next >= c.size)
        return false;
#if LE_HAS_OPCODE_YIELD_FROM
    return le_instr(c, next).op == YIELD_FROM;
#else
    return le_instr(c, next).op == RESUME && (le_instr(c, next).arg & 3) >= 2;
#endif
}

/* the generator handed to ceval whose body's frame base is 'base' and
   whose frame ceval has: that frame, else NULL */
static le_frame_t *
ceval_frame(char *base)
{
    le_frame_rec_t *r = rec_at(base);
    return r != NULL && r->in_ceval && r->level[0].frame != NULL
               ? le_frame_of(r->level[0].frame)
               : NULL;
}

/* the yield ceval's frame 'frame' of a generator handed to it, whose
   body's frame base is 'base', is paused at */
static int
ceval_lasti(le_frame_t *frame, char *base)
{
#if LE_HAS_INTERPRETER_FRAME
    /* the place ceval left it at, under publish's marker */
    return (int)((char *)rec_at(base)->place -
                 (char *)_PyCode_CODE(le_frame_code(frame))) -
           LE_HAS_FRAME_INSTR_PTR * LE_UNIT;
#else
    (void)base;
    return le_frame_resume_pos(frame) - LE_UNIT; /* in bytes, as a record's */
#endif
}

DEFINEFN int
le_gen_paused_lasti(le_gen_words_t *w, PyCodeObject **co)
{
    le_call_record_t *r = le_gen_record(w);
    le_frame_t *frame;
    char *base;
    if (r != NULL) {
        *co = r->frame[0].f_code;
        return r->frame[0].f_lasti;
    }
    if (w->call != le_gen_handoff_stub ||
        (frame = ceval_frame(base = LE_GEN_FRAME_BASE(w->stack))) == NULL)
        return -1;
    *co = le_frame_code(frame);
    return ceval_lasti(frame, base);
}

#define AWAITED_DEPTH LE_GEN_AWAITED_DEPTH
/* what the frame 'frame' ceval has of the generator whose body's frame
   base is 'base' awaits, paused in a yield from or an await (borrowed),
   else NULL */
static PyObject *
ceval_awaited(le_frame_t *frame, char *base)
{
    PyCodeObject *co = le_frame_code(frame);
    int n = ceval_lasti(frame, base), depth;
    depth = le_frame_stack_depth(frame);
    if (depth < AWAITED_DEPTH || !le_yield_is_from(co, n))
        return NULL;
    return LE_FRAME_WORD(frame,
                         le_code_nlocalsplus(co) + depth - AWAITED_DEPTH);
}

/* what the body paused at the yield of record 'r', its frame base
   'base', awaits in a yield from or an await (borrowed), else NULL; a
   compact one made real where 'make_real' */
static PyObject *
record_awaited(le_call_record_t *r, char *base, bool make_real)
{
    vinfo_array_t *a;
    vinfo_t **vl, *inner = NULL;
    PyObject *o;
    int n, nl, stack_base, at;
    if (!r->yield_from || r->frame[0].stacktop < AWAITED_DEPTH)
        return NULL;
    a = le_record_thaw(r);
    vl = le_record_level_vlocals(r, a, 0, &n) + INDEX_LOC_LOCALS_PLUS;
    n -= INDEX_LOC_LOCALS_PLUS;
    nl = le_code_nlocalsplus(r->frame[0].f_code);
    stack_base = n - r->frame[0].f_code->co_stacksize;
    if (stack_base < nl)
        stack_base = nl;
    at = stack_base + r->frame[0].stacktop - AWAITED_DEPTH;
    if (at < n)
        inner = vl[at];
    /* the frame holds it: a value read is borrowed, one a read would
       build is none the frame holds; a compact one is read as the real
       object its block then forwards to */
    o = inner != NULL && !read_builds(inner) &&
                (make_real || !is_virtualtime(inner->source))
            ? le_record_value(r, inner, base)
            : NULL;
    le_record_thaw_done(r, a);
    Py_XDECREF(o);
    return o;
}

DEFINEFN PyObject *
le_gen_awaited(le_gen_words_t *w, bool make_real)
{
    le_call_record_t *r = le_gen_record(w);
    le_frame_t *frame;
    char *base = LE_GEN_FRAME_BASE(w->stack);
    if (r != NULL)
        return record_awaited(r, base, make_real);
    if (w->call != le_gen_handoff_stub)
        return NULL;
    frame = ceval_frame(base);
    return frame != NULL ? ceval_awaited(frame, base) : NULL;
}

DEFINEFN bool
le_gen_yield_from(le_gen_words_t *w)
{
    le_call_record_t *r = psyco_call_record_at(w->call);
    return r == NULL || r->yield_from;
}

DEFINEFN bool
le_gen_awaits(le_gen_words_t *w)
{
    le_call_record_t *r = le_gen_record(w);
    if (r == NULL) /* handed to ceval, whose frame holds a real one */
        return le_gen_awaited(w, false) != NULL;
    return r->yield_from && r->frame[0].stacktop >= AWAITED_DEPTH;
}

DEFINEFN void
le_gen_refs(le_gen_words_t *w, void (*give)(PyObject *))
{
    int state = le_gen_state(w->call), i, k;
    char *base;
    le_call_record_t *r;
    le_frame_rec_t *fr;
    le_frame_t *frame;
    /* a running one's body: the frame objects its record holds, and, where
       the generator holds its frame (3.11+), what the call it is in holds,
       as CPython's traverse visits a running frame's locals, unless ceval
       hides a running frame's words; before, the frame object holds them */
    if (state == LE_GEN_RUNNING && w->stack == le_gen_no_stack) {
        /* a body running as a call or in its consumer's loop: its frame
           object */
        frame_level_t *lv = coro_level(w);
        if (lv != NULL)
            give((PyObject *)lv->frame);
        return;
    }
    if (state == LE_GEN_RUNNING) {
        r = NULL;
        if (LE_HAS_INTERPRETER_FRAME && !LE_HAS_RUNNING_STACK_HIDDEN)
            base_call(LE_GEN_FRAME_BASE(w->stack), &r);
    }
    else if (state != LE_GEN_SUSPENDED && state != LE_GEN_HANDED_OFF)
        return;
    else
        r = le_gen_record(w);
    base = LE_GEN_FRAME_BASE(w->stack);
    if (r != NULL) {
        char *data = le_record_data(r, base);
        rec_words_t spare = {NULL, 0, 0, false};
        const rec_words_t *words = record_words(r, &spare);
        /* what it counts; a block it holds uncounted something else
           holds */
        for (i = 0; i < words->n; i++) {
            void *value = *(void **)(data + words->v[i].off);
            if (!words->v[i].owned || value == NULL)
                continue;
            if (words->v[i].form == LE_FORM_COMPACT)
                give((PyObject *)((uintptr_t)value | LE_COMPACT_TAG));
            else
                give((PyObject *)value);
        }
        if (spare.v != NULL)
            PyMem_Free(spare.v);
    }
    /* ceval's frame; running, its locals alone: its stack depth is kept
       only while it is paused */
    if ((frame = ceval_frame(base)) != NULL &&
        !(state == LE_GEN_RUNNING && LE_HAS_RUNNING_STACK_HIDDEN)) {
        int n = le_code_nlocalsplus(le_frame_code(frame)) +
                (state == LE_GEN_RUNNING ? 0 : le_frame_stack_depth(frame));
        for (i = 0; i < n; i++)
            if (LE_FRAME_WORD(frame, i) != NULL)
                give(LE_FRAME_WORD(frame, i));
    }
    if ((fr = rec_at(base)) == NULL)
        return;
    for (k = 0; k <= LE_INLINE_DEPTH; k++) {
        frame_level_t *lv = &fr->level[k];
        if (lv->frame == NULL)
            continue;
        give((PyObject *)lv->frame);
#if LE_HAS_INTERPRETER_FRAME
        /* the locals mapping read of a frame object marked running, which
           its own traverse then leaves out, as CPython's generator visits
           its frame's */
        if (le_pyframe_owns(lv->frame) &&
            le_frame_of(lv->frame)->owner != FRAME_OWNED_BY_FRAME_OBJECT &&
            le_frame_of(lv->frame)->f_locals != NULL)
            give(le_frame_of(lv->frame)->f_locals);
#endif
        if (lv->written != NULL)
            for (i = 0; i < n_locals_plus(le_pyframe_code(lv->frame)); i++)
                if (lv->written[i] != NOT_WRITTEN && lv->written[i] != NULL)
                    give(lv->written[i]);
    }
}

/* the frame base of the running body of the generator whose words are
   'w', found on the thread running it, or NULL */
static char *
running_body_base(le_gen_words_t *w)
{
    le_thread_state *t;
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t)) {
        le_walk_t wk;
        bool more;
        for (more = le_walk_first(&wk, t->tstate, t); more;
             more = le_walk_next(&wk))
            if (wk.rec != NULL && wk.level == wk.rec->count - 1 &&
                wk.rec->co != NULL && is_body_code(wk.rec->co) &&
                body_words(wk.base) == w)
                return wk.base;
    }
    return NULL;
}

struct stack_find_s {
    le_gen_words_t *w;
    char *base;
};

static void
stack_find(char *stack, void *arg)
{
    struct stack_find_s *sf = (struct stack_find_s *)arg;
    if (LE_GEN_TOP(stack)->owner == sf->w)
        sf->base = LE_GEN_FRAME_BASE(stack);
}

/* the visited frame of the body of code 'co' of the generator whose
   words are 'w', paused on a tiny stack in use, at the yield its record
   says, in *v; false if none is paused now ('w' may be gone: only the
   stacks in use are trusted to say it is there) */
static bool
paused_visited(le_gen_words_t *w, PyCodeObject *co, visited_frame_t *v)
{
    struct stack_find_s sf = {w, NULL};
    char *base;
    le_call_record_t *r;
    if (!is_body_code(co))
        return false;
    le_gen_stacks_each(stack_find, &sf);
    if ((base = sf.base) == NULL || LE_GEN_FRAME_BASE(w->stack) != base ||
        LE_GEN_IS_RUNNING(w->call) || (r = le_gen_record(w)) == NULL ||
        le_record_code(r, r->count - 1) != co)
        return false;
    memset(v, 0, sizeof *v);
    v->code = (PyObject *)co;
    v->rec = r;
    v->level = r->count - 1;
    v->base = base;
    v->lasti = paused_lasti(r);
    return true;
}

/* the frame object ceval runs the body of a generator in, handed to it
   from compiled code, that the snapshot 'f' with a LOCALS_NOTE was made
   of while compiled code ran it (borrowed), or NULL */
static PyFrameObject *
noted_ceval_frame(PyFrameObject *f)
{
    long key = (long)le_pyframe_stack(f)[NOTE_KEY];
    struct stack_find_s sf = {NULL, NULL};
    frame_level_t *lv;
    if (key <= 0 || (key & 7) != 0 || !is_body_code(le_pyframe_code(f)) ||
        le_frame_records == NULL)
        return NULL;
    sf.w = first_words((char *)(key >> 3));
    if (sf.w == NULL)
        sf.w = (le_gen_words_t *)(key >> 3);
    le_gen_stacks_each(stack_find, &sf);
    if (sf.base == NULL || (lv = level_find(sf.base, 0)) == NULL ||
        lv->frame == NULL || lv->frame == f ||
        le_pyframe_code(lv->frame) != le_pyframe_code(f))
        return NULL;
    return lv->frame;
}

/* the frame base of the body of the generator whose words are 'w',
   running or paused, or NULL */
static char *
body_frame_base(le_gen_words_t *w)
{
    int state = le_gen_state(w->call);
    char *base;
    if (state == LE_GEN_RUNNING) {
        if (w->stack == le_gen_no_stack)
            return NULL;
        base = running_body_base(w);
        /* none compiled: handed to ceval, which runs its frame */
        if (base == NULL) {
            le_frame_rec_t *fr = rec_at(LE_GEN_FRAME_BASE(w->stack));
            if (fr != NULL && fr->in_ceval)
                base = LE_GEN_FRAME_BASE(w->stack);
        }
        return base;
    }
    if (state == LE_GEN_SUSPENDED || state == LE_GEN_HANDED_OFF)
        return LE_GEN_FRAME_BASE(w->stack);
    return NULL;
}

/* The frame object of the body of the generator whose words are 'w', of
   function 'func' where known: a snapshot, as any compiled frame's, of
   the body running or paused (its locals read when asked, emulate_frame),
   or the frame ceval runs it in; NULL if it has none (finished). New
   reference. */
DEFINEFN PyFrameObject *
le_gen_body_frame(le_gen_words_t *w, PyFunctionObject *func)
{
    int state = le_gen_state(w->call);
    char *base;
    frame_level_t *lv;
    le_walk_t wk;
    visited_frame_t v;
    le_code_extra_t *x;
    PyFrameObject *f;
    if (state == LE_GEN_RUNNING && w->stack == le_gen_no_stack) {
        lv = coro_level(w);
        if (lv == NULL)
            return NULL;
        Py_INCREF(lv->frame);
        return lv->frame;
    }
    if ((base = body_frame_base(w)) == NULL)
        return NULL;
    /* ceval's own once it has the frame */
    if ((lv = level_find(base, 0)) != NULL) {
        Py_INCREF(lv->frame);
        return lv->frame;
    }
    if (on_tiny_stack(base) && (f = ((le_gen_top_t *)base)->frame) != NULL) {
        Py_INCREF(f);
        return f;
    }
    if (state == LE_GEN_RUNNING) {
        if (!walk_at(&wk, base, 0))
            return NULL;
        walk_visited(&wk, &v);
        v.lasti = le_record_lasti(wk.rec, wk.level);
    }
    else {
        le_call_record_t *r = le_gen_record(w);
        if (r == NULL)
            return NULL;
        memset(&v, 0, sizeof v);
        v.code = (PyObject *)le_record_code(r, r->count - 1);
        v.rec = r;
        v.level = r->count - 1;
        v.base = base;
        v.lasti = paused_lasti(r);
    }
    /* without the function, the globals the body was compiled for */
    x = le_code_extra_get((PyCodeObject *)v.code);
    v.globals = func != NULL ? func->func_globals
                : x != NULL  ? x->body_globals
                             : NULL;
    f = emulate_frame(&v);
    /* a paused frame isn't running: frame.clear() may clear it */
    if (f != NULL && state != LE_GEN_RUNNING)
        le_pyframe_set_executing(f, 0);
    return f;
}

/*** An unstarted generator's frame object ***/

/* the frame objects gi_frame gave real generators not started yet, by
   their words; few, as few ask */
static struct {
    struct le_gen_words_s **words;
    PyFrameObject **frames;
    Py_ssize_t n, cap;
} unstarted;

static Py_ssize_t
unstarted_find(struct le_gen_words_s *w)
{
    Py_ssize_t i;
    for (i = 0; i < unstarted.n; i++)
        if (unstarted.words[i] == w)
            return i;
    return -1;
}

/* the frame object kept for 'w', taken out of the table, or NULL */
static PyFrameObject *
unstarted_take(struct le_gen_words_s *w)
{
    Py_ssize_t i = unstarted.n == 0 ? -1 : unstarted_find(w);
    PyFrameObject *f;
    if (i < 0)
        return NULL;
    f = unstarted.frames[i];
    unstarted.n--;
    unstarted.words[i] = unstarted.words[unstarted.n];
    unstarted.frames[i] = unstarted.frames[unstarted.n];
    return f;
}

/* 'frame' cleared: if it is a generator's not started yet, the generator
   ends, as CPython's clear ends the generator whose frame it is */
static void
unstarted_frame_cleared(PyFrameObject *frame)
{
    Py_ssize_t i;
    for (i = 0; i < unstarted.n; i++)
        if (unstarted.frames[i] == frame) {
            PyObject *gen = le_gen_real_of_words(unstarted.words[i]);
            Py_INCREF(gen);
            le_gen_unstarted_clear(gen);
            Py_DECREF(gen);
            return;
        }
}

DEFINEFN int
le_code_unstarted_lasti(PyCodeObject *co)
{
#if LE_HAS_OPCODE_RETURN_GENERATOR
    le_code_t c = le_code(co);
    int pos;
    for (pos = 0; pos < c.size; pos = le_instr(c, pos).next)
        if (le_op(c, pos) == RETURN_GENERATOR)
            return LE_HAS_FRAME_INSTR_PTR ? le_instr(c, pos).next : pos;
#else
    (void)co;
#endif
    return -1;
}

DEFINEFN PyFrameObject *
le_gen_unstarted_frame(struct le_gen_words_s *w, PyCodeObject *co,
                       PyObject *globals, PyFunctionObject *func,
                       le_frame_t *from)
{
    Py_ssize_t i = unstarted_find(w);
    PyFrameObject *f;
    le_frame_t *frame;
    int k, lasti;
    if (i >= 0) {
        Py_INCREF(unstarted.frames[i]);
        return unstarted.frames[i];
    }
    if (unstarted.n == unstarted.cap) {
        Py_ssize_t cap = unstarted.cap * 2 + 4;
        void *ws = PyMem_Realloc(unstarted.words, cap * sizeof(void *));
        void *fs = ws == NULL
                       ? NULL
                       : PyMem_Realloc(unstarted.frames, cap * sizeof(void *));
        if (ws != NULL)
            unstarted.words = ws;
        if (fs == NULL)
            return (PyFrameObject *)PyErr_NoMemory();
        unstarted.frames = fs;
        unstarted.cap = cap;
    }
#if !LE_HAS_CODE_LOCALSPLUS
    /* where the call makes the cells, an argument's moves into its cell,
       which the start takes (generators.c:start_from) */
    for (k = 0; k < le_code_ncells(co); k++) {
        int slot = le_code_cell_slot(co, k), arg = le_code_cell_arg(co, k);
        PyObject *cell;
        if (LE_FRAME_WORD(from, slot) != NULL)
            continue;
        cell = PyCell_New(arg >= 0 ? LE_FRAME_WORD(from, arg) : NULL);
        if (cell == NULL)
            return NULL;
        if (arg >= 0)
            Py_XDECREF(le_frame_word_take(from, arg));
        le_frame_word_set(from, slot, cell);
    }
#endif
    f = psyco_build_pyframe(co, globals, func);
    if (f == NULL)
        return NULL;
    frame = le_frame_of(f);
    for (k = 0; k < n_locals_plus(co); k++)
        if (LE_FRAME_WORD(from, k) != NULL) {
            Py_INCREF(LE_FRAME_WORD(from, k));
            le_frame_word_set(frame, k, LE_FRAME_WORD(from, k));
        }
    lasti = le_code_unstarted_lasti(co);
#if LE_HAS_INTERPRETER_FRAME
    /* before the first traceable instruction, which le_frame_set_lasti
       never goes */
    LE_FRAME_PLACE(frame) = _PyCode_CODE(co) + lasti / (int)LE_UNIT;
#else
    le_frame_set_lasti(frame, le_lasti_of(lasti));
#endif
    le_pyframe_set_executing(f, 0);
    unstarted.words[unstarted.n] = w;
    unstarted.frames[unstarted.n] = f;
    unstarted.n++;
    Py_INCREF(f);
    return f;
}

DEFINEFN void
le_gen_unstarted_frame_written(struct le_gen_words_s *w, le_frame_t *to)
{
    Py_ssize_t i = unstarted.n == 0 ? -1 : unstarted_find(w);
    le_frame_t *frame;
    int k;
    if (i < 0)
        return;
    frame = le_frame_of(unstarted.frames[i]);
    for (k = 0; k < n_locals_plus(le_pyframe_code(unstarted.frames[i])); k++) {
        PyObject *v = LE_FRAME_WORD(frame, k);
        Py_XINCREF(v);
        Py_XDECREF(le_frame_word_take(to, k));
        if (v != NULL)
            le_frame_word_set(to, k, v);
    }
}

DEFINEFN void
le_gen_unstarted_frame_start(struct le_gen_words_s *w, char *base)
{
    PyFrameObject *f = unstarted_take(w);
    int k;
    if (f == NULL)
        return;
    /* the body's values are read from its record from now on, as a
       snapshot's are (emulate_new) */
    for (k = 0; k < n_locals_plus(le_pyframe_code(f)); k++)
        Py_XDECREF(le_frame_word_take(le_frame_of(f), k));
    if (le_pyframe_code(f)->co_stacksize >= NOTE_WORDS) {
        le_pyframe_stack(f)[NOTE_KIND] = LOCALS_NOTE;
        le_pyframe_stack(f)[NOTE_KEY] = (PyObject *)body_key(base);
    }
    body_frame_kept(base, f);
    Py_DECREF(f);
}

/* the body whose frame base is 'base' has words of a new generator
   (made real): the frame object it keeps finds it by them */
DEFINEFN void
le_gen_body_rekey(char *base)
{
    PyFrameObject *f = ((le_gen_top_t *)base)->frame;
    if (f == NULL)
        return;
    if (le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
        le_pyframe_stack(f)[NOTE_KIND] == LOCALS_NOTE)
        le_pyframe_stack(f)[NOTE_KEY] = (PyObject *)body_key(base);
    framed_if_real(base, f);
}

DEFINEFN int
le_gen_unstarted_frame_visit(struct le_gen_words_s *w, visitproc visit,
                             void *arg)
{
    Py_ssize_t i = unstarted.n == 0 ? -1 : unstarted_find(w);
    if (i >= 0)
        Py_VISIT(unstarted.frames[i]);
    return 0;
}

DEFINEFN int
le_gen_running_frame_visit(struct le_gen_words_s *w, visitproc visit,
                           void *arg)
{
    char *base = le_gen_state(w->call) == LE_GEN_RUNNING ? running_body_base(w)
                 : ceval_frame(LE_GEN_FRAME_BASE(w->stack)) != NULL
                     ? LE_GEN_FRAME_BASE(w->stack)
                     : NULL;
    frame_level_t *lv = base != NULL ? level_find(base, 0) : NULL;
    if (lv != NULL)
        Py_VISIT(lv->frame);
    return 0;
}

DEFINEFN int
le_gen_kept_frame_visit(struct le_gen_words_s *w, visitproc visit, void *arg)
{
    PyFrameObject *f;
    if (w->stack == le_gen_no_stack ||
        (f = LE_GEN_TOP(w->stack)->frame) == NULL)
        return 0;
    Py_VISIT(f);
    return framed_traverse(f, visit, arg);
}

DEFINEFN void
le_gen_unstarted_frame_drop(struct le_gen_words_s *w)
{
    PyFrameObject *f = unstarted_take(w);
    Py_XDECREF(f);
}

/*** The hand-off of a paused generator (COMPILED_FRAMES Locals 9) ***/

/* A write to a paused generator's locals replaces its call address with
   le_gen_handoff_stub (x64/iprocessor.c), keeping the original in its
   record (gen_hand_off). The next resume
   calls the stub, which builds CPython's frame for the generator from the
   yield's record and what was written, with the value sent pushed or the
   exception thrown, and runs ceval on it as gen_send_ex runs a generator
   (gen_handoff_resumed); when ceval yields, the stub stays its call
   address and returns as a yield does, so every later resume goes
   straight to ceval. Where ceval can't go on from the yield's record (a
   generator compiled into the body on its stack, a handler's place, a
   value the record can't give), the resume goes on in the code after the
   yield compiled again by a replay to it, which hands the body to ceval
   at the first instruction boundary where it can (gen_resume_replayed).
   A body waiting in a call it makes is handed to ceval
   as any compiled frame is (handoff_add), and goes on in ceval in the
   same way once the call returns (le_handoff_returned). From 3.11 ceval
   runs the frame inside the generator, which the frame object made for
   the body is linked to; before, it runs that frame object. */

static bool
gen_hand_off(char *base)
{
    le_gen_words_t *w = body_words(base);
    le_call_record_t *rec;
    le_frame_rec_t *fr;
    PyObject *g;
    if (w->call == le_gen_handoff_stub)
        return true;
    if ((rec = le_gen_record(w)) == NULL)
        return false;
    /* ceval goes on after the yield only from a record of the body's own
       level alone that gives what the body owns */
    if (rec->count != 1 || rec->frame[0].takeover != LE_TAKEOVER_AFTER)
        goto replayed;
    {
        frame_values_t fv = {NULL, 0, 0, false};
        bool owned = handoff_owned(rec, base, &fv);
        PyMem_Free(fv.v);
        if (!owned)
            goto replayed;
    }
    if ((g = le_gen_real_of_words(w)) == NULL) {
        if (PyErr_ExceptionMatches(PyExc_MemoryError))
            return false;
        PyErr_Clear();
        goto replayed;
    }
    /* its words are the real one's now; its frame object is made as ceval
       first runs it, as CPython makes none till asked */
    w = body_words(base);
    if ((fr = rec_make(base)) == NULL)
        return false;
    fr->body = 1;
    fr->gen = g;
    fr->handoff_ret = w->call;
    w->call = le_gen_handoff_stub;
    return true;
replayed:
    /* every yield's resume is a return site a replay reaches */
    psyco_assert(rec->site);
    if ((fr = rec_make(base)) == NULL) {
        PyErr_NoMemory();
        return false;
    }
    fr->body = 1;
    fr->replay = 1;
    fr->handoff_ret = w->call;
    w->call = le_gen_handoff_stub;
    return true;
}

DEFINEFN bool
le_gen_hand_off(le_gen_words_t *w)
{
    /* the exception a throw set is kept; one the hand-off's own failure
       set (out of memory) is dropped, the body going on compiled */
    PyObject *t, *v, *tb;
    bool r;
    PyErr_Fetch(&t, &v, &tb);
    r = gen_hand_off(LE_GEN_FRAME_BASE(w->stack));
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return r;
}

DEFINEFN int
le_gen_locals_write(PyObject *g, int i, PyObject *v)
{
    le_gen_words_t *w = le_gen_words_of(g);
    int state = w != NULL ? le_gen_state(w->call) : LE_GEN_FINISHED;
    char *base;
    le_frame_t *frame;
    le_call_record_t *r;
    PyCodeObject *co;
    frame_level_t *lv;
    if (state != LE_GEN_SUSPENDED && state != LE_GEN_HANDED_OFF) {
        PyErr_SetString(PyExc_SystemError,
                        "a generator's locals written while it isn't paused");
        return -1;
    }
    base = LE_GEN_FRAME_BASE(w->stack);
    if ((frame = ceval_frame(base)) != NULL) {
        /* ceval's frame: its own words */
        Py_XINCREF(v);
        Py_XDECREF(le_frame_word_take(frame, i));
        le_frame_word_put(frame, i, v);
        return 0;
    }
    r = le_gen_record(w);
    co = r != NULL ? le_record_code(r, r->count - 1) : NULL;
    if (co == NULL || i < 0 || i >= n_locals_plus(co)) {
        PyErr_SetString(PyExc_SystemError, "no such local");
        return -1;
    }
    if ((lv = level_at(base, 0, co)) == NULL) {
        PyErr_SetString(PyExc_SystemError, "no such local");
        return -1;
    }
    Py_XINCREF(v);
    return level_write(lv, i, v);
}

#if LE_HAS_INTERPRETER_FRAME
/* frame object 'f' made for a body (body_frame_made) is the generator's frame
   'to''s from now on, as CPython's are linked: its own frame, which
   nothing runs, lets go of what it holds, and is filled again if 'to' is
   cleared while 'f' outlives it (frameobject.c:take_ownership) */
static void
frame_obj_onto(PyFrameObject *f, le_frame_t *to)
{
    le_frame_t *own = le_frame_of(f);
    int k, n = le_code_nlocalsplus(LE_FRAME_CODE(own)) +
               le_frame_stack_depth(own);
    for (k = 0; k < n; k++) Py_XDECREF(le_frame_word_take(own, k));
    le_gen_frame_set_depth(own, 0);
    /* the locals dict a reader was given goes with it: a write into it is
       taken by PyFrame_LocalsToFast from there */
    if (to->f_locals == NULL)
        to->f_locals = own->f_locals;
    else
        Py_XDECREF(own->f_locals);
    own->f_locals = NULL;
#if LE_HAS_FRAME_STACKREFS
    PyStackRef_CLEAR(own->f_funcobj);
    PyStackRef_CLEAR(own->f_executable);
#elif LE_HAS_FRAME_EXECUTABLE
    Py_CLEAR(own->f_funcobj);
    Py_CLEAR(own->f_executable);
#elif LE_HAS_FRAME_FUNCOBJ
    Py_CLEAR(own->f_funcobj);
    Py_CLEAR(own->f_code);
#else
    Py_CLEAR(own->f_func);
    Py_CLEAR(own->f_code);
#endif
    f->f_frame = to;
    to->frame_obj = (PyFrameObject *)Py_NewRef(f);
}
#endif

#if LE_HAS_GEN_SEND_CHAINS_THROWN && !LE_HAS_EXC_INFO_VALUE_ONLY
/* the exception thrown into the generator 'gen', its exception state the
   thread's, given the one that state handles as its context and its own
   traceback dropped, as gen_send_ex chains it (_PyErr_ChainStackItem) */
static void
thrown_chained(PyGenObject *gen)
{
    _PyErr_StackItem *state = &gen->gi_exc_state;
    PyObject *typ, *val, *tb;
    if (state->exc_type == NULL || state->exc_type == Py_None)
        return;
    PyErr_Fetch(&typ, &val, &tb);
    if (state->exc_traceback != NULL && state->exc_value != NULL &&
        PyExceptionInstance_Check(state->exc_value))
        PyException_SetTraceback(state->exc_value, state->exc_traceback);
    PyErr_SetObject(typ, val);
    Py_DECREF(typ);
    Py_XDECREF(val);
    Py_XDECREF(tb);
}
#endif

/* ceval runs the frame of the generator 'g' that 'st' says, as
   gen_send_ex runs it: running, its exception state the thread's; its
   result, and in *paused whether it yielded. A machine frame's own level
   (a coroutine's body run as a call) is hidden while it runs, as
   resume_eval hides it. 'st' goes. */
static PyObject *
gen_ceval_run(PyObject *g, struct resume_s *st, bool running, bool *paused)
{
    PyThreadState *ts = PyThreadState_GET();
    PyGenObject *gen = (PyGenObject *)g;
    PyFrameObject *f = st->f;
    le_frame_t *frame = st->frame;
    int throwflag = st->throwflag;
    PyObject *result;
    hook_t trace = {ts->c_tracefunc, ts->c_traceobj};
    hook_t profile = {ts->c_profilefunc, ts->c_profileobj};
    /* a body already running gets no 'call' event (resume_eval) */
    if (running && (!LE_HAS_OPCODE_RESUME || throwflag) && !ts->tracing) {
        if (trace.func != NULL) {
            ts->c_tracefunc = skip_call_trace;
            ts->c_traceobj = (PyObject *)&trace;
        }
        if (profile.func != NULL) {
            ts->c_profilefunc = skip_call_profile;
            ts->c_profileobj = (PyObject *)&profile;
        }
    }
#if LE_HAS_INTERPRETER_FRAME
    gen->gi_frame_state = FRAME_EXECUTING;
    frame->previous = le_frame_current(ts);
    /* a running frame's caller is its previous; CPython sets f_back
       without looking when the body ends and the frame object outlives it
       (take_ownership), so a link made while it was compiled goes now */
    if (f != NULL)
        Py_CLEAR(f->f_back);
#else
    {
        le_frame_t *cur = le_frame_current(ts);
        f->f_back = cur != NULL ? le_frame_object(cur) : NULL;
        Py_XINCREF(f->f_back);
    }
#if !LE_HAS_FRAME_STATE
    gen->gi_running = 1;
#endif
#endif
    gen->gi_exc_state.previous_item = ts->exc_info;
    ts->exc_info = &gen->gi_exc_state;
#if LE_HAS_EVAL_FRAME_POPS
    /* the events of a frame that runs past RESUME, if the code gives
       none yet; without them it still runs */
    if (le_code_instrument(frame) < 0)
        PyErr_Clear();
#endif
    if (throwflag)
        PyErr_Restore(st->exc[0], st->exc[1], st->exc[2]);
#if LE_HAS_GEN_SEND_CHAINS_THROWN && !LE_HAS_EXC_INFO_VALUE_ONLY
    if (throwflag)
        thrown_chained(gen);
#endif
    result = le_eval_frame_default(frame, throwflag);
    if (st->base != NULL) {
        struct hidden_s **h = &hidden_frames;
        while (*h != &st->hidden) h = &(*h)->next;
        *h = st->hidden.next;
    }
    if (st->written_base != NULL)
        rec_snapshots_drop(rec_at(st->written_base));
    PyMem_Free(st);
    if (ts->c_tracefunc == skip_call_trace) {
        ts->c_tracefunc = trace.func;
        ts->c_traceobj = trace.obj;
    }
    if (ts->c_profilefunc == skip_call_profile) {
        ts->c_profilefunc = profile.func;
        ts->c_profileobj = profile.obj;
    }
    /* where ceval unlinks the exception state itself as it yields or
       ends, it has */
    if (gen->gi_exc_state.previous_item != NULL) {
        ts->exc_info = gen->gi_exc_state.previous_item;
        gen->gi_exc_state.previous_item = NULL;
    }
#if LE_HAS_INTERPRETER_FRAME
    *paused = result != NULL && LE_GEN_PAUSED(gen->gi_frame_state);
    if (*paused)
        frame->previous = NULL;
#else
    Py_CLEAR(f->f_back);
#if LE_HAS_FRAME_STATE
    *paused = result != NULL && f->f_state == FRAME_SUSPENDED;
#else
    gen->gi_running = 0;
    *paused = result != NULL && f->f_stacktop != NULL;
#endif
#endif
#if !LE_HAS_OPCODE_CALL_INTRINSIC_1
    /* where the code has no handler of its own for it, a StopIteration
       leaving the body becomes RuntimeError, as gen_send_ex makes it */
    if (result == NULL && PyErr_ExceptionMatches(PyExc_StopIteration))
        _PyErr_FormatFromCause(PyExc_RuntimeError, "%s raised StopIteration",
                               PyCoro_CheckExact(g)       ? "coroutine"
                               : PyAsyncGen_CheckExact(g) ? "async generator"
                                                          : "generator");
    else if (result == NULL && PyAsyncGen_CheckExact(g) &&
             PyErr_ExceptionMatches(PyExc_StopAsyncIteration))
        _PyErr_FormatFromCause(PyExc_RuntimeError, "%s",
                               "async generator raised StopAsyncIteration");
#endif
    Py_DECREF(f);
    return result;
}

#if !LE_HAS_EXCEPTION_TABLE
/* A body's outermost handler running, whose compiled code handles its
   exception as the resumer's, the resumer's own saved in the handler's
   three stack items 'saved' (traceback, value, type): ceval keeps the
   exception handled in the generator 'gen' instead, whose own before it
   (none) the items then hold, and the resumer gets its own back. */
static void
handled_moved(PyGenObject *gen, PyObject **saved)
{
    PyThreadState *ts = PyThreadState_GET();
    PyObject *type, *value, *tb;
    int k;
    le_exc_info_get(ts, &type, &value, &tb);
    Py_XSETREF(gen->gi_exc_state.exc_type, type);
    Py_XSETREF(gen->gi_exc_state.exc_value, value);
    Py_XSETREF(gen->gi_exc_state.exc_traceback, tb);
    le_exc_info_put(ts, saved[2], saved[1], saved[0]);
    for (k = 0; k < 3; k++) {
        Py_INCREF(Py_None);
        saved[k] = Py_None;
    }
}
#endif

/* the generator's frame, from the record of the yield it is paused at,
   or of the call its body waits in, and what was written, ceval's from
   now on, with 'sent' pushed (borrowed; none if NULL) or, with 'raised',
   the exception set to be thrown in, and whether it was running (not
   paused): the state for gen_ceval_run, or NULL
   with the exception set (none if the frame can't be built: then it goes
   on compiled) */
static struct resume_s *
gen_frame_build(le_frame_rec_t *fr, char *base, PyObject *sent, bool raised,
                bool running)
{
    le_call_record_t *rec = psyco_call_record_at(fr->handoff_ret);
    /* the body's level: the outermost, below frames inlined in it */
    int body = rec->count - 1;
    PyCodeObject *co = le_record_code(rec, body);
    frame_level_t *lv = &fr->level[0];
    int i, nlocals = le_code_nlocalsplus(co), kept = rec->frame[body].stacktop;
    bool pushed = sent != NULL && !raised &&
                  rec->frame[body].takeover == LE_TAKEOVER_AFTER;
    int nstack = kept + pushed;
    struct resume_s *st;
    frame_values_t fv = {NULL, 0, 0, false};
    if (lv->frame == NULL || le_pyframe_code(lv->frame) != co)
        return NULL;
    st = PyMem_Malloc(sizeof(struct resume_s) +
                      (nlocals + nstack) * sizeof(PyObject *));
    if (st == NULL)
        return NULL;
    memset(st, 0, offsetof(struct resume_s, values));
    if (!handoff_values(rec, body, base, st->values, nlocals, kept)) {
        PyMem_Free(st);
        return NULL;
    }
    if (!handoff_owned(rec, base, &fv)) {
        for (i = 0; i < nlocals + kept; i++) Py_XDECREF(st->values[i]);
        PyMem_Free(fv.v);
        PyMem_Free(st);
        return NULL;
    }
    /* nothing can fail from here: the frame is ceval's */
    if (raised)
        PyErr_Fetch(&st->exc[0], &st->exc[1], &st->exc[2]);
    else if (pushed) {
        Py_INCREF(sent);
        st->values[nlocals + kept] = sent;
    }
    st->throwflag = raised;
    st->nvalues = nlocals + nstack;
    st->written_lv = lv;
#if !LE_HAS_EXCEPTION_TABLE
    for (i = 0; i < rec->frame[body].nblocks; i++)
        if (rec->frame[body].blocks[3 * i] == EXCEPT_HANDLER) {
            handled_moved(
                (PyGenObject *)fr->gen,
                st->values + nlocals + rec->frame[body].blocks[3 * i + 2]);
            break;
        }
    for (i = 0; i < rec->frame[body].nblocks; i++)
        psyco_resume_block(st, rec->frame[body].blocks[3 * i],
                           rec->frame[body].blocks[3 * i + 1],
                           rec->frame[body].blocks[3 * i + 2]);
#else
    /* running in a handler, the exception it handles becomes the
       generator's, as a coroutine's does (coro_exc_take); paused, its
       pause moved it already (pycompiler.c:pause_exc_swap) */
    if (running)
        coro_exc_take(st, psyco_handled_saved(co, rec->frame[body].f_lasti),
                      nstack, &((PyGenObject *)fr->gen)->gi_exc_state,
                      PyThreadState_GET()->exc_info);
#endif
    /* what the compiled frame owned goes, the values taken */
    owned_drop(&fv);
    st->f = level_resume(lv);
    Py_INCREF(st->f);
#if LE_HAS_INTERPRETER_FRAME
    frame_obj_onto(st->f, (le_frame_t *)((char *)fr->gen + LE_GEN_FRAME_OFS));
#else
    st->f->f_gen = fr->gen; /* borrowed, as CPython's */
#endif
    fr->in_ceval = 1;
    if (!resume_fill(st, handoff_lasti(rec, body), nstack))
        OUT_OF_MEMORY(); /* resume_fill fails only making a frame */
    fr->handoff_ret = NULL;
    return st;
}

/* the generator in ceval's hands resumed again: 'sent' (borrowed) pushed
   on its frame's stack, or with 'raised' the exception set thrown in, and
   its place put back from under publish's marker */
static struct resume_s *
gen_frame_again(le_frame_rec_t *fr, PyObject *sent, bool raised)
{
    PyFrameObject *f = fr->level[0].frame;
    le_frame_t *frame = le_frame_of(f);
    int depth = le_frame_stack_depth(frame);
    struct resume_s *st = PyMem_Malloc(sizeof(struct resume_s));
    if (st == NULL)
        return NULL;
    memset(st, 0, offsetof(struct resume_s, values));
#if LE_HAS_INTERPRETER_FRAME
    LE_FRAME_PLACE(frame) = fr->place;
#endif
    if (!raised) {
        Py_INCREF(sent);
        le_frame_word_put(
            frame, le_code_nlocalsplus(le_frame_code(frame)) + depth, sent);
#if LE_HAS_INTERPRETER_FRAME
        le_gen_frame_set_depth(frame, depth + 1);
#else
        le_frame_set_stack_depth(f, depth + 1);
#endif
    }
    else
        PyErr_Fetch(&st->exc[0], &st->exc[1], &st->exc[2]);
    st->throwflag = raised;
    Py_INCREF(f);
    st->f = f;
    st->frame = frame;
    return st;
}

#if LE_HAS_INTERPRETER_FRAME
/* the place in the frame inside generator 'g': publish's marker
   (genreal.c) while ceval isn't running it, which says it is ours */
static inline _Py_CODEUNIT **
gen_place_at(PyObject *g)
{
    return &LE_FRAME_PLACE((le_frame_t *)((char *)g + LE_GEN_FRAME_OFS));
}
#endif

/* the place in the frame inside generator 'g', publish's marker while
   ceval isn't running it; NULL where the generator has no frame inside */
static void *
gen_marker(PyObject *g)
{
#if LE_HAS_INTERPRETER_FRAME
    return *gen_place_at(g);
#else
    (void)g;
    return NULL;
#endif
}

/* the frame inside generator 'g' of code 'co' after ceval ended its
   body there: nothing in it is its own, as ceval cleared it, or gave it
   to the frame object (frame.c:take_ownership), which leaves the words in
   place */
static void
gen_frame_left(PyObject *g, PyCodeObject *co)
{
#if LE_HAS_INTERPRETER_FRAME
    le_frame_t *gf = (le_frame_t *)((char *)g + LE_GEN_FRAME_OFS);
    le_gen_frame_set_depth(gf, -le_code_nlocalsplus(co));
    gf->f_locals = NULL;
#if LE_HAS_FRAME_STACKREFS
    gf->f_funcobj = PyStackRef_NULL;
#elif LE_HAS_FRAME_EXECUTABLE || LE_HAS_FRAME_FUNCOBJ
    gf->f_funcobj = NULL;
#else
    gf->f_func = NULL;
#endif
#else
    (void)g;
    (void)co;
#endif
}

/* the body of the generator whose words are 'w' has ended in ceval: its
   kind's finished stub, its record's frame objects given what they keep,
   and its tiny stack back to the pool, whose words it keeps until this
   thread's next allocation. */
static void
gen_ended(le_gen_words_t *w, char *base)
{
    le_frame_rec_t *fr = rec_at(base);
    PyCodeObject *co = le_pyframe_code(fr->level[0].frame);
    w->call = LE_GEN_FINISHED_STUB(le_gen_kind_of(co));
#if !LE_HAS_INTERPRETER_FRAME
    fr->level[0].frame->f_gen = NULL;
#else
#if !LE_HAS_EVAL_FRAME_POPS
    /* where ceval leaves an ended generator's frame for its caller to
       clear (gen_send_ex2), it is cleared here */
    le_gen_frame_clear(fr->gen);
#endif
    gen_frame_left(fr->gen, co);
#endif
    rec_end(body_frame_to_record(base));
    le_gen_stack_free(w->stack);
    w->stack = le_gen_no_stack;
}

/* The context a yield of 'result' by ceval, of code 'co', returns in,
   'result' unwrapped where ceval wrapped an async generator's value
   (eval_hook.c:psyco_async_gen_wrapper): what an await in its body
   yields is returned as an await's pause (generators.h) */
static long
ceval_yield_context(PyCodeObject *co, PyObject **result)
{
    PyObject *r = *result;
    if (!(co->co_flags & CO_ASYNC_GENERATOR))
        return le_returns_object(le_returns_of(co));
    if (Py_TYPE(r) != psyco_async_gen_wrapper)
        return LE_GEN_AWAIT_PAUSE;
    *result = *(PyObject **)(r + 1);
    Py_INCREF(*result);
    Py_DECREF(r);
    return le_returns_object(le_returns_of(co));
}

#if !LE_HAS_INTERPRETER_FRAME
/* A throw into the generator of words 'w', handed to ceval and paused in
   a yield from or an await, goes into what it awaits first, as CPython's
   genobject.c:_gen_throw does, since ceval raises a throw at the yield
   from itself: 1 with what that yielded in '*yielded', the generator's
   yield; else 0, with the frame taken past its yield from where that
   ended, its value in '*sent' to go on with, or its exception set to be
   raised there; where closing it (GeneratorExit), the frame is left at
   the yield from. */
static int
ceval_throw_inner(le_gen_words_t *w, long k, PyObject **sent,
                  PyObject **yielded)
{
    char *base = LE_GEN_FRAME_BASE(w->stack);
    le_frame_t *frame = ceval_frame(base);
    PyObject *inner = frame != NULL ? ceval_awaited(frame, base) : NULL,
             *out[1];
    bool closing = PyErr_ExceptionMatches(PyExc_GeneratorExit);
    int r, depth;
    if (inner == NULL)
        return 0;
    Py_INCREF(inner);
    r = le_gen_throw_inner(inner, k, out);
    Py_DECREF(inner);
    if (r == 1) {
        *yielded = out[0];
        return 1;
    }
    if (r < 0 && closing && k == LE_RETURN_ERROR)
        return 0;
    /* the inner off the frame's stack, and past the yield from */
    depth = le_frame_stack_depth(frame);
    Py_XDECREF(le_frame_word_take(
        frame, le_code_nlocalsplus(le_frame_code(frame)) + depth - 1));
    le_frame_set_stack_depth(frame, depth - 1);
    le_frame_set_lasti(
        frame,
        le_frame_lasti(frame) + (LE_HAS_LASTI_IN_INSTRUCTIONS ? 1 : LE_UNIT));
    if (r == 0)
        *sent = out[0];
    return 0;
}
#endif

/* A throw into the generator whose body's record is 'fr' and frame base
   'base', handed to ceval but not yet run there, paused in a yield from or an
   await: it goes into what that awaits first, as genobject.c:_gen_throw does,
   since ceval raises a throw at the yield from itself. True with what the
   inner yielded in
   '*yielded', the generator's yield; else false, with the exception to
   raise at the yield from set: the inner's, or, where it returned, a
   StopIteration of its value, which ceval takes as the yield from's result
   where it handles a throw there (CLEANUP_THROW). */
static bool
built_throw_inner(le_frame_rec_t *fr, char *base, long k, PyObject **yielded)
{
    PyObject *inner, *out[1];
    int r;
    if (fr->handoff_ret == NULL ||
        (inner = record_awaited(psyco_call_record_at(fr->handoff_ret), base,
                                true)) == NULL)
        return false; /* raised at the yield itself */
    Py_INCREF(inner);
    r = le_gen_throw_inner(inner, k, out);
    Py_DECREF(inner);
    if (r == 1) {
        *yielded = out[0];
        return true;
    }
    if (r == 0) {
        _PyGen_SetStopIterationValue(out[0]);
        Py_DECREF(out[0]);
    }
    return false;
}

/* the paused body of words 'w', handed off at its yield 'fr', resumed in
   context 'k' with 'sent': it goes on in the code after the yield that a
   replay to it compiles (le_return_site_enter, given the context with
   LE_RESPAWN_HANDOFF through the resume's entry for other contexts),
   which hands it to ceval at the first boundary where it can */
static le_gen_handoff_t
gen_resume_replayed(le_frame_rec_t *fr, le_gen_words_t *w, PyObject *sent,
                    long k, long *out)
{
    le_gen_handoff_t to;
    w->call = fr->handoff_ret;
    fr->handoff_ret = NULL;
    fr->replay = 0;
    out[0] = (long)sent;
    to.target = w->call - LE_GEN_THROW_ENTRY;
    to.r10 = k | LE_RESPAWN_HANDOFF;
    return to;
}

DEFINEFN le_gen_handoff_t
le_gen_handoff_resumed(char *sp, PyObject *sent, long k, le_gen_words_t *w,
                       long *out)
{
    le_gen_handoff_t to = {NULL, 0};
    char *base = LE_GEN_FRAME_BASE(w->stack);
    le_frame_rec_t *fr = rec_at(base);
    bool raised = k == LE_RETURN_ERROR, paused;
    struct resume_s *st;
    PyObject *g, *result;
    PyCodeObject *co;
    uintptr_t cf;
#if LE_HAS_INTERPRETER_FRAME
    _Py_CODEUNIT *marker;
#endif
    out[1] = (long)w;
    if (fr != NULL && fr->replay)
        return gen_resume_replayed(fr, w, sent, k, out);
    if (fr == NULL || fr->gen == NULL)
        psyco_fatal_msg("a generator handed to ceval has no record");
    g = fr->gen;
    co =
        fr->level[0].frame != NULL
            ? le_pyframe_code(fr->level[0].frame)
            : le_record_code(psyco_call_record_at(fr->handoff_ret),
                             psyco_call_record_at(fr->handoff_ret)->count - 1);
#if LE_HAS_INTERPRETER_FRAME
    marker = *gen_place_at(g);
#else
    if (raised && fr->in_ceval) {
        PyObject *yielded = NULL, *value = NULL;
        if (ceval_throw_inner(w, k, &value, &yielded)) {
            to.r10 = ceval_yield_context(co, &yielded);
            out[0] = (long)yielded;
            w->call = le_gen_handoff_stub;
            return to;
        }
        if (value != NULL) {
            sent = value;
            raised = false;
        }
    }
#endif
    if (raised && !fr->in_ceval) {
        PyObject *yielded = NULL;
        if (built_throw_inner(fr, base, k, &yielded)) {
            to.r10 = ceval_yield_context(co, &yielded);
            out[0] = (long)yielded;
            return to;
        }
    }
    if (!fr->in_ceval && fr->level[0].frame == NULL) {
        /* made as the paused body's, which the stub's place says it is */
        code_t *running = w->call;
        bool made;
        w->call = le_gen_handoff_stub;
        made = body_frame_made(w, g);
        w->call = running;
        if (!made)
            psyco_fatal_msg("a generator handed to ceval has no frame");
    }
    if (fr->in_ceval)
        st = gen_frame_again(fr, sent, raised);
    else if ((st = gen_frame_build(fr, base, sent, raised, false)) == NULL &&
             !PyErr_Occurred())
        return gen_resume_replayed(fr, w, sent, k, out);
    /* the frame holds the value sent, pushed */
    if (!raised)
        Py_DECREF(sent);
    Py_INCREF(g); /* the run may drop every other reference */
    cf = le_thread_state_get()->current_frame;
    /* a walk from ceval's calls starts at the resume's return address,
       with the resumer's frame base above it */
    le_thread_state_get()->current_frame = (uintptr_t)(sp + sizeof(long));
    result = st != NULL ? gen_ceval_run(g, st, false, &paused) : NULL;
    le_thread_state_get()->current_frame = cf;
    if (st == NULL)
        paused = false;
    to.r10 = result == NULL ? LE_RETURN_ERROR
             : paused       ? ceval_yield_context(co, &result)
                            : le_returns_end_object(le_returns_of(co));
    if (paused) {
#if LE_HAS_INTERPRETER_FRAME
        fr->place = LE_FRAME_PLACE(le_frame_of(fr->level[0].frame));
#endif
        w->call = le_gen_handoff_stub;
    }
    else
        gen_ended(w, base);
#if LE_HAS_INTERPRETER_FRAME
    *gen_place_at(g) = marker;
#endif
    Py_DECREF(g);
    out[0] = (long)result;
    return to;
}

/* the generator's body whose frame base is 'base', its frame built in
   'st' (gen_frame_build) after the call it waited in returned to
   le_handoff_stub: ceval runs it in its generator, and it returns to its
   resumer as a yield or an end does, 'saved' the stub's saved registers.
   'marker' is the place in its generator's frame before the frame was
   built, publish's marker. */
static le_handoff_return_t
gen_call_goes_on(le_frame_rec_t *fr, char *base, char **out,
                 struct resume_s *st, void *marker, long *saved,
                 le_handoff_return_t r)
{
    le_gen_words_t *w = body_words(base);
    long *rax = &saved[LE_RETURN_PARTS];
    PyObject *result, *g = fr->gen;
    PyCodeObject *co = le_pyframe_code(fr->level[0].frame);
    uintptr_t cf;
    bool paused;
    le_gen_words_t *step_words = fr->step_words;
    fr->step_words = NULL;
    cf = le_thread_state_get()->current_frame;
    le_thread_state_get()->current_frame = (uintptr_t)(out + 1);
    Py_INCREF(g);
    result = gen_ceval_run(g, st, true, &paused);
    le_thread_state_get()->current_frame = cf;
    r.r10 = result == NULL ? LE_RETURN_ERROR
            : paused       ? ceval_yield_context(co, &result)
                           : le_returns_end_object(le_returns_of(co));
    if (paused) {
#if LE_HAS_INTERPRETER_FRAME
        fr->place = LE_FRAME_PLACE(le_frame_of(fr->level[0].frame));
#else
        {
            /* the generator's own frame says it has started and is paused,
               as gen_send_ex reads it: one handed off in its first run was
               never paused compiled */
            PyFrameObject *gf = ((PyGenObject *)g)->gi_frame;
            if (gf != NULL && gf != fr->level[0].frame) {
                gf->f_lasti = fr->level[0].frame->f_lasti;
#if LE_HAS_FRAME_STATE
                gf->f_state = FRAME_SUSPENDED;
#endif
            }
        }
#endif
        w->call = le_gen_handoff_stub;
    }
    else
        gen_ended(w, base);
    /* the step that ran it reads its outcome there */
    if (step_words != NULL)
        step_words->call = w->call;
#if LE_HAS_INTERPRETER_FRAME
    *gen_place_at(g) = (_Py_CODEUNIT *)marker;
#else
    (void)marker;
#endif
    Py_DECREF(g);
    /* back to the resumer, as a yield returns: on the resumer's stack */
    *rax = (long)result;
    saved[LE_RETURN_PARTS + 1] = (long)out;
    r.target = le_gen_handoff_ret;
    return r;
}

/* the call a generator's running body waits in, with no frame inlined in
   it, handed to ceval, has returned to le_handoff_stub, in context 'k',
   its result or exception as le_handoff_returned found it ('raised'),
   with 'saved' the stub's saved registers: the body goes on in ceval in
   its generator, after the call (gen_call_goes_on); or, where its frame
   can't be built, goes on compiled as 'r' says */
static le_handoff_return_t
gen_call_returned(le_frame_rec_t *fr, char *base, le_call_record_t *rec,
                  long *saved, long k, bool raised, le_handoff_return_t r)
{
    long *rax = &saved[LE_RETURN_PARTS];
    PyObject *result = NULL;
    /* the step that ran it, where it was made real for this, reads its
       outcome in the words it called through: kept only for the run */
    le_gen_words_t *step_words = fr->step_words;
    struct resume_s *st;
    void *marker;
    bool boxed = false;
    int i;
    fr->step_words = NULL;
    fr->handoff_ret = (code_t *)r.target; /* where gen_frame_build reads */
    if (!raised && rec->frame[0].takeover == LE_TAKEOVER_AFTER) {
        /* a compiled callee's return is in its context k, which may be a
           shape; a C function's is an object */
        le_returns_t *callee =
            rec->site ? LE_RETURN_SITE_OF(rec)->callee : NULL;
        if (callee == NULL || k >= callee->count || callee->shapes[k] == NULL)
            result = (PyObject *)*rax;
        else {
            long parts[LE_RETURN_PARTS];
            for (i = 0; i < LE_RETURN_PARTS; i++)
                parts[i] = saved[LE_RETURN_PARTS - 1 - i];
            result = le_return_box(callee->shapes[k], parts);
            boxed = true;
        }
        raised = result == NULL;
    }
    else if (raised && !PyErr_Occurred()) {
        fr->handoff_ret = NULL;
        return r;
    }
    marker = gen_marker(fr->gen);
    st = gen_frame_build(fr, base, result, raised, true);
    if (st == NULL) {
        /* the frame goes on compiled, with the call's return as it came */
        if (boxed)
            Py_XDECREF(result);
        fr->handoff_ret = NULL;
        return r;
    }
    Py_XDECREF(result); /* the frame's now, pushed */
    fr->step_words = step_words;
    /* the resume's return address, above the words the call pushed from
       the stack pointer it returned to */
    return gen_call_goes_on(
        fr, base, (char **)saved[LE_RETURN_PARTS + 1] + rec->body_above, st,
        marker, saved, r);
}

#if LE_HAS_INTERPRETER_FRAME
DEFINEFN void
le_gen_frame_obj_own(le_frame_t *frame)
{
    if (frame != NULL && frame->frame_obj != NULL) {
        PyFrameObject *f = frame->frame_obj;
        le_frame_t *own = (le_frame_t *)f->_f_frame_data;
        int k, n = le_code_nlocalsplus(le_frame_code(frame)) +
                   le_frame_stack_depth(frame);
        memcpy(own, frame, offsetof(le_frame_t, localsplus));
        for (k = 0; k < n; k++)
            le_frame_word_put(own, k, Py_XNewRef(LE_FRAME_WORD(frame, k)));
        le_gen_frame_set_depth(own,
                               n - le_code_nlocalsplus(le_frame_code(frame)));
#if LE_HAS_FRAME_STACKREFS
        own->f_executable = PyStackRef_DUP(frame->f_executable);
        own->f_funcobj = PyStackRef_DUP(frame->f_funcobj);
#elif LE_HAS_FRAME_EXECUTABLE
        Py_INCREF(own->f_executable);
        Py_INCREF(own->f_funcobj);
#elif LE_HAS_FRAME_FUNCOBJ
        Py_INCREF(own->f_code);
        Py_INCREF(own->f_funcobj);
#else
        Py_INCREF(own->f_code);
        Py_INCREF(own->f_func);
#endif
        Py_XINCREF(own->f_locals);
        own->owner = FRAME_OWNED_BY_FRAME_OBJECT;
        own->frame_obj = NULL;
        own->previous = NULL;
        f->f_frame = own;
        frame->frame_obj = NULL;
        /* the generator's frame lets go of its values, as CPython's clear
           of it does */
        for (k = 0; k < n; k++) Py_XDECREF(le_frame_word_take(frame, k));
        le_gen_frame_set_depth(frame, 0);
        Py_DECREF(f); /* the generator's frame's reference */
    }
}
#endif

DEFINEFN void
le_gen_frames_end(le_gen_words_t *w, bool cleared)
{
    char *base = LE_GEN_FRAME_BASE(w->stack);
    le_frame_rec_t *fr = body_frame_to_record(base);
    le_frame_t *frame = ceval_frame(base);
    PyObject *t, *v, *tb;
    if (fr == NULL)
        return;
    /* handed to ceval, which hasn't run it: its yield's record holds what
       it holds again */
    if (w->call == le_gen_handoff_stub && !fr->in_ceval &&
        fr->handoff_ret != NULL) {
        w->call = fr->handoff_ret;
        fr->handoff_ret = NULL;
    }
    PyErr_Fetch(&t, &v, &tb);
#if LE_HAS_INTERPRETER_FRAME
    if (cleared && frame != NULL) {
        int k, n = le_code_nlocalsplus(le_frame_code(frame)) +
                   le_frame_stack_depth(frame);
        for (k = 0; k < n; k++) Py_XDECREF(le_frame_word_take(frame, k));
        le_gen_frame_set_depth(frame, 0);
        Py_CLEAR(frame->f_locals);
    }
    le_gen_frame_obj_own(frame);
#else
    (void)frame;
#endif
    /* a frame object made for the paused body gets the locals the
       yield's record gives, as at an end: while the record is listed,
       which the yield's record is read through */
    if (!cleared) {
        int k;
        for (k = 0; k <= LE_INLINE_DEPTH; k++) {
            frame_level_t *lv = &fr->level[k];
            if (lv->frame != NULL && !lv->resumed && Py_REFCNT(lv->frame) > 1)
                level_final_locals(lv);
        }
    }
    rec_end(fr);
    PyErr_Restore(t, v, tb);
}

/*** Code freeing (GENERATORS_SIMPLE 23, CODE_MANAGEMENT 4) ***/

struct paused_each_s {
    void (*mark)(code_t *at, void *arg);
    void *arg;
};

static void
paused_stack(char *stack, void *arg)
{
    struct paused_each_s *p = (struct paused_each_s *)arg;
    le_gen_words_t *w = LE_GEN_TOP(stack)->owner;
    le_frame_rec_t *fr;
    if (w == NULL)
        return;
    if (le_gen_state(w->call) == LE_GEN_SUSPENDED)
        p->mark(w->call, p->arg);
    /* handed to ceval, not yet run there */
    else if (w->call == le_gen_handoff_stub &&
             (fr = rec_at(LE_GEN_FRAME_BASE(stack))) != NULL &&
             fr->handoff_ret != NULL)
        p->mark(fr->handoff_ret, p->arg);
}

DEFINEFN void
le_gen_paused_each(void (*mark)(code_t *at, void *arg), void *arg)
{
    struct paused_each_s p = {mark, arg};
    le_gen_stacks_each(paused_stack, &p);
}
