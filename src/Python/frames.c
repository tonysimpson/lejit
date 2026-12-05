/*
 * Makes compiled frames visible to Python. stack_frame_info_t records (code,
 * globals) for each compiled call, and the machine stack is walked through the
 * finfo slot that each Psyco frame keeps (x64/iprocessor.c). sys._getframe
 * is replaced by le_getframe, which counts compiled frames and emulates
 * them. Each real frame LeCode_Run runs has a record on LeCode_Run's C
 * stack (FrameRuntime), which its entry glue keeps, found by its frame
 * (psyco_frame_start_get) or from the thread's chain of entry glues
 * (entry_at). A compiled frame's frame object
 * is held from when it is first asked for until the frame ends, by the
 * record its machine frame's frame_obj word points to, which each exit
 * tests (kept_frame, le_frame_take_ownership): one object for the call's
 * life, as CPython's, so f_trace and identity stay and ceval goes on with
 * it when tracing starts; it is running for frame.clear(), and its line
 * and locals are read again when asked for. An
 * emulated frame's f_lasti is the call it is in: each record says where the
 * frame out of it called (back_lasti), and the innermost frame notes its place
 * in its slot before a residual call that may run Python
 * (codegen.c:psyco_note_call_site); before its first, f_lineno is the
 * first line. The note and the record also name a map of where the
 * frame's locals are during that call (struct locals_map_s), read when
 * f_locals is asked for (slot_locals): a stack slot, a constant, a
 * virtual value's parts; at a call that can run Python none is only in a
 * register. Code naming locals, vars, dir, eval or exec
 * is not compiled; reached by another name, they run with the frame
 * emulated and current (cimpl_with_frame). Every read of a frame's
 * locals (f_locals, those builtins, gc.get_referents) writes them in
 * first, as they are then (view_sync). A traceback's frame gets
 * the locals when the exception leaves the frame (psyco_frame_write_locals);
 * the frame that catches it takes the entry's frame as its own
 * (psyco_frame_catch), which reads them while it runs and gets them at
 * the end (le_frame_take_ownership); a
 * virtual list becomes real as it becomes one of its locals
 * (end_local_readable). Known gaps: virtual lists in other frames,
 * inlined frames' locals, a read from another thread or
 * from Python run outside a call that may run it (a finaliser), which
 * see the last written.
 * frame.f_back, frame.f_lineno, frame.f_lasti, frame.f_locals and
 * frame.clear are replaced in PyFrame_Type's dict: a real frame entered
 * through C from compiled code keeps the f_back ceval gave it, which the
 * evaluators put tstate->frame back to, and the getter gives the compiled
 * frames it skips (frame_get_back); a real frame LeCode_Run runs gets its
 * current line from LeJIT's chain (frame_get_lineno). A traceback frame gets
 * the entry's over it as f_back (psyco_frame_link_callee); the one that
 * catches is the frame's own, which finds its caller. C code reading f_back,
 * f_lasti or f_localsplus itself bypasses the getters: _warnings.warn runs
 * with every frame linked and placed (le_warn), a warning C raises is
 * given its place when shown (le_showwarnmsg), gc.get_referents runs with
 * its frames' locals written (le_get_referents); other such C code
 * (PyEval_GetFrame, a freshly imported _warnings, a C extension's
 * PyFrame_FastToLocals) still skips compiled frames, and reads the locals
 * last written.
 * When tracing starts, a compiled frame goes on in ceval
 * (psyco_resume_run), in its frame object if it has one;
 * pvisitframes then
 * hides its compiled record, since the real frame now stands for it. A real
 * frame LeCode_Run runs is marked resumed instead: its locals and line are
 * then ceval's, and a trace function's f_locals must not hand ceval the locals
 * compiled code had at the call, which PyFrame_LocalsToFast would write back.
 */
#include "frames.h"
#include "pyruntime.h"
#include "../eval_hook.h"
#include "genrecord.h"
#include "../Objects/pfuncobject.h"
#include "../Objects/pobject.h"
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
#include "../processor.h"
#include "../mechanisms/recursion.h"
#include "../segments.h"
#include "settings.h"
#include "../initialize.h"
#include "../returns.h"
/* dlsym */
#include <dlfcn.h>
#include <ipatch.h>

/***************************************************************/
/*** Reading records (frames.h:le_call_record_t)               ***/

DEFINEFN vinfo_array_t *
le_record_thaw(le_call_record_t *r)
{
    return psyco_thaw(r->frozen);
}

DEFINEFN vinfo_t **
le_record_level_vlocals(le_call_record_t *r, vinfo_array_t *thawed, int level,
                        int *n)
{
    vinfo_t **items = thawed->items;
    int k, count = thawed->count, depth = 0;
    /* the levels newer than the record's, which ceval runs during its
       call (vcompiler.h:call_in_ceval) */
    while (items[INDEX_LOC_INLINING] != NULL) {
        items = items[INDEX_LOC_INLINING]->array->items + TOTAL_LOC_INLINE;
        depth++;
    }
    items = thawed->items;
    for (k = 0; k < level + depth + 1 - r->count; k++) {
        vinfo_array_t *a = items[INDEX_LOC_INLINING]->array;
        items = a->items + TOTAL_LOC_INLINE;
        count = a->count - TOTAL_LOC_INLINE;
    }
    *n = count;
    return items;
}

/* whether 'vi' can be read in a frame: each run-time part has a place,
   and each virtual one a compute function, a few levels deep */
static bool
record_readable(vinfo_t *vi, int depth)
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
            if (VirtualTime_Get(vi->source)->direct_compute_fn == NULL ||
                depth > 3)
                return false;
            for (i = 0; i < vi->array->count; i++)
                if (!record_readable(vi->array->items[i], depth + 1))
                    return false;
            return true;
    }
}

DEFINEFN PyObject *
le_record_value(le_call_record_t *r, vinfo_t *vi, char *base)
{
    PyObject *t, *v, *tb, *o;
    if (vi == NULL || !record_readable(vi, 0))
        return NULL;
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
    array_delete(a, NULL);
    return o;
}

DEFINEFN PyObject *
le_record_globals(le_call_record_t *r, int level, char *base)
{
    vinfo_array_t *a = le_record_thaw(r);
    int n;
    vinfo_t **vl = le_record_level_vlocals(r, a, level, &n);
    PyObject *o = le_record_value(r, vl[INDEX_LOC_GLOBALS], base);
    array_delete(a, NULL);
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
        if ((f >> 1) < n)
            o = le_record_value(r, parent[f >> 1], base);
    }
    else if (f != 0) {
        o = (PyObject *)f;
        Py_INCREF(o);
    }
    array_delete(a, NULL);
    return o;
}

/***************************************************************/
/*** Walks (frames.h:le_walk_t)                                ***/

#define GLUE_WORD(g, at) ((g)[(at) / (long)sizeof(long)])

/* the header of the generator segment 'p' is on (segments.h) */
static le_gen_seg_t *
le_gen_seg_of(char *p)
{
    char *top = (char *)((uintptr_t)p & ~(uintptr_t)(LE_GEN_SEG_SIZE - 1)) +
                LE_GEN_SEG_SIZE;
    return (le_gen_seg_t *)(top - LE_GEN_SEG_HEAD -
                            LE_GEN_SEG_STAGGER(top - LE_GEN_SEG_SIZE));
}

/* the glue whose call returns to 'ret', -1 if none (processor.h:
   le_glue_returns) */
static int
glue_of(code_t *ret)
{
    int i;
    for (i = 0; i < 4; i++)
        if (ret == le_glue_returns[i])
            return i;
    return -1;
}

/* the slot holding the return address of the frame whose own return
   address is in 'slot', after a body on a generator's segment: its
   return address is the segment's exit (segments.h), and the code
   stepping it is the return slot at its consumer's stack pointer */
static char **
slot_out(char **slot)
{
    while ((code_t *)*slot == le_gen_seg_exit_code) {
        le_gen_seg_t *seg = le_gen_seg_of((char *)slot);
        slot = (char **)seg->consumer_sp;
    }
    return slot;
}

/* the chain frame the glue at 'g' entered from, and whether the run it
   started was that frame's, ran compiled */
static le_frame_t *
glue_chain(long *g, bool *consumed)
{
    FrameRuntime *fr = (FrameRuntime *)GLUE_WORD(g, LE_GLUE_RUN_AT);
    *consumed = fr != NULL && fr->frame != NULL && !fr->resumed;
    if (fr == NULL)
        return NULL;
    if (fr->frame != NULL)
        return fr->resumed ? le_frame_back(fr->frame) : fr->frame;
    return fr->back;
}

/* from compiled frames whose innermost return slot is 'slot' out, the
   glue that entered them; NULL if none (a walk from no known call) */
static long *
glue_out(char **slot)
{
    while (slot != NULL) {
        slot = slot_out(slot);
        if (glue_of((code_t *)slot[0]) >= 0)
            return (long *)slot[1];
        slot = (char **)slot[1];
    }
    return NULL;
}

enum { WALK_CHAIN, WALK_COMPILED, WALK_DONE };
static int walk_debug;
/* the old walk visits a frameless run not yet started, which the new one
   never sees: the check is off while one is made a frame */
static int walk_check_skip;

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

/* the chain part, up to the end the next glue out from the compiled part
   'cf' recorded */
static void
walk_chain_from(le_walk_t *w, le_frame_t *f, char **cf)
{
    long *g = glue_out(cf);
    bool consumed;
    w->chain_next = chain_complete(f);
    w->chain_end = g != NULL ? chain_complete(glue_chain(g, &consumed)) : NULL;
    w->cf_after = cf;
    w->state = WALK_CHAIN;
}

DEFINEFN bool
le_walk_first(le_walk_t *w, PyThreadState *ts, le_thread_state *t)
{
    uintptr_t cf = t != NULL ? le_thread_walk_from(t) : 0;
    walk_chain_from(w, le_frame_current(ts), cf != 0 ? (char **)cf - 1 : NULL);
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
    slot = slot_out(slot);
    if (glue_of((code_t *)slot[0]) < 0) {
        w->slot = slot;
        w->rec = psyco_call_record_at(le_handoff_original((code_t **)slot));
        w->base = slot[1];
        w->level = 0;
        w->state = WALK_COMPILED;
        if (walk_debug)
            fprintf(stderr, "  at slot %p ret %p rec %p count %d co %s\n",
                    (void *)slot, (void *)slot[0], (void *)w->rec,
                    w->rec ? w->rec->count : -1,
                    w->rec && w->rec->co
                        ? PyUnicode_AsUTF8(w->rec->co->co_name)
                        : "-");
        if (w->rec == NULL || w->rec->count == 0)
            return walk_compiled_at(w, (char **)w->base);
        return true;
    }
    /* the glue: the chain again from its frame, the next compiled part
       from the current_frame it saved */
    g = (long *)slot[1];
    if (walk_debug) {
        FrameRuntime *fr = (FrameRuntime *)GLUE_WORD(g, LE_GLUE_RUN_AT);
        fprintf(stderr,
                "  glue %p fr %p frame %p back %p resumed %d popped %d\n",
                (void *)g, (void *)fr, fr ? (void *)fr->frame : NULL,
                fr ? (void *)fr->back : NULL, fr ? fr->resumed : -1,
                fr ? fr->popped : -1);
    }
    chain = glue_chain(g, &consumed);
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
    char **own = slot_out((char **)w->base);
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

DEFINEFN bool
le_walk_next(le_walk_t *w)
{
    switch (w->state) {
        case WALK_CHAIN:
            if (walk_debug && w->chain_next != NULL)
                fprintf(stderr, "  chain %p end %p view %d\n",
                        (void *)w->chain_next, (void *)w->chain_end,
                        (int)chain_view(w->chain_next));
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
            if (!walk_compiled_at(w, (char **)w->base))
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
            char **slot = slot_out((char **)cf - 1);
            while (glue_of((code_t *)slot[0]) < 0 && slot[1] != NULL) {
                if (slot[1] == base) {
                    *rec = psyco_call_record_at(
                        le_handoff_original((code_t **)slot));
                    return slot;
                }
                slot = slot_out((char **)slot[1]);
            }
            if (glue_of((code_t *)slot[0]) < 0)
                break;
            cf = GLUE_WORD((long *)slot[1], LE_GLUE_CF_AT);
        }
    }
    *rec = NULL;
    return NULL;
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

/* the place of inlined level 'level''s parent while it calls it, or -1 */
static int
inline_parent_lasti(PsycoObject *po, int level)
{
    vinfo_t **rec = psyco_level_record(po, level);
    if (rec[LOC_INLINE_NEXT_INSTR] == NULL)
        return -1;
    return psyco_call_lasti(
        (PyCodeObject *)CompileTime_Get(rec[LOC_INLINE_CO]->source)->value,
        (int)CompileTime_Get(rec[LOC_INLINE_NEXT_INSTR]->source)->value);
}

/* the function of inlined level 'level', where the call knows it */
static PyFunctionObject *
inlined_function(PsycoObject *po, int level)
{
    vinfo_t **rec = psyco_level_record(po, level);
    long f = CompileTime_Get(rec[LOC_INLINE_FUNC]->source)->value;
    return (f & 1) != 0 ? NULL : (PyFunctionObject *)f;
}

/* the entry of a record for inlined level 'level' of 'po' */
static void
finfo_inlined(stack_frame_info_t *p, PsycoObject *po, int level)
{
    Source sglobals =
        psyco_level_vlocals(po, level)[INDEX_LOC_GLOBALS]->source;
    p->co = psyco_level_code(po, level);
    p->func = inlined_function(po, level);
    p->nargs = -1;
    p->own_lasti = -1;
    p->back_lasti = inline_parent_lasti(po, level);
    if (is_compiletime(sglobals))
        p->globals = (PyObject *)CompileTime_Get(sglobals)->value;
    else
        p->globals = NULL; /* uncommon */
}

/* held by the code that passes it, so it lives as long as that code's
   piece (codemanager.h). Each entry says where the frame out of it is,
   for f_lineno: the innermost compiled frame's own place isn't known.
   A call's record: the callee's entry, then one for each frame inlined in
   'caller', innermost first. With 'caller' NULL, the record of the frames
   inlined in 'callee' (frames.h:finfo_inlined_first). */
DEFINEFN
stack_frame_info_t *
psyco_finfo(PsycoObject *caller, PsycoObject *callee)
{
    Source sglobals;
    stack_frame_info_t *p;
    int k, n;

    if (caller == NULL)
        return psyco_finfo_inlined(callee, callee->pr.inline_depth);
    n = caller->pr.inline_depth + 1;
    p = le_piece_alloc(n * sizeof(stack_frame_info_t));
    memset(p, 0, n * sizeof(stack_frame_info_t));
    p->link_stack_depth = 1 - n;
    p->ret_below = psyco_ret_below(caller);
    p->nargs = -1;
    p->own_lasti = -1;
    p->co = callee->pr.co;
    p->back_lasti = psyco_call_lasti(caller->pr.co, caller->pr.next_instr);
    sglobals = callee->vlocals.items[INDEX_LOC_GLOBALS]->source;
    if (is_compiletime(sglobals))
        p->globals = (PyObject *)CompileTime_Get(sglobals)->value;
    else
        p->globals = NULL; /* uncommon */
    for (k = 1; k < n; k++) finfo_inlined(p + k, caller, n - k);
    return p;
}

DEFINEFN
stack_frame_info_t *
psyco_finfo_inlined(PsycoObject *po, int levels)
{
    stack_frame_info_t *p;
    int k;
    p = le_piece_alloc(levels * sizeof(stack_frame_info_t));
    memset(p, 0, levels * sizeof(stack_frame_info_t));
    p->ret_below = psyco_ret_below(po);
    for (k = 0; k < levels; k++) finfo_inlined(p + k, po, levels - k);
    p->link_stack_depth = 1 - levels;
    return p;
}

/* its globals are its frame's (pvisitframes) */
DEFINEFN
stack_frame_info_t *
psyco_finfo_gen(PsycoObject *caller, PyCodeObject *co)
{
    stack_frame_info_t *p;
    int k, n = caller->pr.inline_depth + 1;
    p = le_piece_alloc(n * sizeof(stack_frame_info_t));
    memset(p, 0, n * sizeof(stack_frame_info_t));
    p->link_stack_depth = 1 - n;
    p->nargs = -1;
    p->own_lasti = -1;
    p->co = co;
    p->ret_below = psyco_ret_below(caller);
    p->back_lasti = psyco_call_lasti(caller->pr.co, caller->pr.next_instr);
    p->on_gen_frame = 1;
    for (k = 1; k < n; k++) finfo_inlined(p + k, caller, n - k);
    return p;
}

/* Read and written at every entry into compiled code, so kept in the
   static TLS block (initial-exec), read straight off %fs, not looked up
   through __tls_get_addr. Both take a few bytes of glibc's reserve for
   modules loaded later. */
#define LE_FAST_TLS __attribute__((tls_model("initial-exec")))

/* this thread's runs, from their start to their end */
static _Thread_local int nruns LE_FAST_TLS;
/* this thread's first run started */
static _Thread_local char runs_started LE_FAST_TLS;

/* Runs found from the stack. Each glue that enters compiled code from C
   keeps, below its frame base (processor.h:LE_GLUE_*), its run, the
   thread's entry and current_frame from before it (threadstate.h): from
   the thread's entry, the innermost glue, the glues go out one by one.
   The innermost compiled frame of each is in a C call, whose return
   address is just below where the thread's current_frame (or the one the
   next glue in saved) says, unless that is still the one from before the
   glue: its code has made no such call. A run's compiled code is on the
   stack from its glue's start to its return, while its root slot is not
   psyco_no_frames; one being started or ended is found by its frame
   alone. */
typedef struct {
    FrameRuntime *fr; /* NULL: a glue resuming a generator's segment */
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

/* this thread's innermost run with compiled code on the stack, or NULL */
static FrameRuntime *
runs_first(void)
{
    run_entry_t e;
    return run_entry_first(le_thread_state_get(), &e) ? e.fr : NULL;
}

/* the next run out from 'fr' on its thread, or NULL; from a run not
   started yet, the innermost on the stack */
static FrameRuntime *
run_next(FrameRuntime *fr)
{
    run_entry_t e;
    long *g;
    if (fr->root == &psyco_no_frames)
        return fr->thread == le_thread_state_get() ? runs_first() : NULL;
    g = (long *)fr->root - LE_GLUE_ROOT_AT / (long)sizeof(long);
    e.glue = g;
    return run_entry_next(&e) ? e.fr : NULL;
}

/* A run's slots go from its root slot in, one for each frame making a
   compiled call, which holds that call's record; the innermost holds a
   note or tag (odd), or the record of an inlined frame on top. */

/* the record in 'slot', or NULL if it holds a note or tag */
static inline stack_frame_info_t *
slot_record(stack_frame_info_t **slot)
{
    return (((long)*slot) & 1) == 0 ? *slot : NULL;
}

/* the locals map of the note in 'slot', or NULL if it holds a record or a
   tag (-1, or FINFO_RETURNING_AT). A note may be left from a call that
   has returned (slot_at_call). */
static inline struct locals_map_s *
slot_note_map(stack_frame_info_t **slot)
{
    long v = (long)*slot;
    if ((v & 1) == 0 || v < 0)
        return NULL;
    return psyco_note_map(v);
}

/* the slot of the frame that 'slot''s record calls, or NULL if 'slot' is
   its run's innermost */
static inline stack_frame_info_t **
run_slot_next(stack_frame_info_t **slot)
{
    stack_frame_info_t *rec = slot_record(slot);
    return rec == NULL || !finfo_is_call(rec) ? NULL
                                              : psyco_next_stack_frame(slot);
}

/* the innermost slot of the run whose root slot is 'slot' */
static stack_frame_info_t **
run_inner_slot(stack_frame_info_t **slot)
{
    stack_frame_info_t **next;
    while ((next = run_slot_next(slot)) != NULL) slot = next;
    return slot;
}

/* Every thread's runs by frame, for psyco_frame_start_get: a frame that
   isn't a run's is looked up too, often, as a traceback's are when a deep
   one has its locals written, and a search of this thread's list goes all
   through it then */
#define RUN_HASHES 1024
static FrameRuntime *runs_by_frame[RUN_HASHES];

static FrameRuntime **
runs_hashed(le_frame_t *f)
{
    uintptr_t a = (uintptr_t)f;
    return &runs_by_frame[((a >> 4) ^ (a >> 14)) % RUN_HASHES];
}

/* the run on the generator's frame 'f', or NULL: such a run starts and
   ends at every step of a generator from C, so it isn't hashed, and is
   found among this thread's runs on the stack instead */
static FrameRuntime *
gen_run_of(le_frame_t *f)
{
    FrameRuntime *fr;
    if (!le_frame_is_gen(f))
        return NULL;
    for (fr = runs_first(); fr != NULL; fr = run_next(fr))
        if (fr->frame == f && fr->on_gen)
            return fr;
    return NULL;
}

/* a run with no real frame of its own, not one whose frame ceval popped */
static bool
run_frameless(const FrameRuntime *fr)
{
    return fr->frame == NULL && !fr->popped;
}

/* a frameless run entered while 'f' was the current thread state's
   current frame */
static bool
frameless_entered_at(const FrameRuntime *fr, le_frame_t *f)
{
    return run_frameless(fr) && fr->back == f && fr->ts == PyThreadState_GET();
}

/* the frame a run is found by: its own, or a frameless run's back */
static le_frame_t *
run_key(const FrameRuntime *fr)
{
    return fr->frame != NULL ? fr->frame : fr->back;
}

/* the run is no longer found by its frame */
static void
run_unhash(FrameRuntime *fr)
{
    FrameRuntime **p;
    if (fr->popped || fr->on_gen)
        return;
    for (p = runs_hashed(run_key(fr)); *p != fr;) p = &(*p)->same_hash;
    *p = fr->same_hash;
}

/* how many of this thread's runs are frameless: while none is, a run is
   found by its frame alone */
static _Thread_local int nframeless LE_FAST_TLS;

/* the innermost run of this thread at 'f': its own run, or a frameless
   run entered while f was the current frame, which is inside it. NULL if
   none. */
static FrameRuntime *
run_at(le_frame_t *f)
{
    FrameRuntime *fr;
    if (nframeless == 0)
        return f == NULL ? NULL : psyco_frame_start_get(f);
    for (fr = *runs_hashed(f); fr != NULL; fr = fr->same_hash)
        if (fr->thread == le_thread_state_get() &&
            ((fr->frame != NULL && fr->frame == f) ||
             frameless_entered_at(fr, f)))
            return fr;
    return f == NULL ? NULL : gen_run_of(f);
}

static le_frame_t *
complete_frame(le_frame_t *f);

/* the innermost of the frameless runs entered while 'f' was the current
   frame, which are inside it and come next in this thread's list: 'run'
   if it is one, as a walk out through the frames and runs finds them,
   else looked up; NULL if none */
static FrameRuntime *
frameless_at(FrameRuntime *run, le_frame_t *f)
{
    if (nframeless == 0)
        return NULL;
    if (run != NULL && frameless_entered_at(run, f))
        return run;
    run = run_at(f);
    return run != NULL && run_frameless(run) ? run : NULL;
}

/* the one after 'run' entered at the same frame, or NULL */
static FrameRuntime *
frameless_next(FrameRuntime *run)
{
    FrameRuntime *n = run_next(run);
    return n != NULL && run_frameless(n) && n->back == run->back &&
                   n->ts == run->ts
               ? n
               : NULL;
}

/* A walk out through this thread's runs from its current frame, as they
   nest: at each frame, the frameless runs entered at it, innermost first,
   then its own run if it is executing. */
typedef struct {
    le_frame_t *f;           /* the frame whose own run comes next */
    FrameRuntime *run;       /* the next run out in this thread's list */
    FrameRuntime *frameless; /* the next frameless run entered at f */
} runs_out_t;

static void
runs_out_start(runs_out_t *w)
{
    w->f = le_frame_current(PyThreadState_GET());
    w->run = runs_first();
    w->frameless = frameless_at(w->run, w->f);
}

/* the next run out, or NULL */
static FrameRuntime *
runs_out_next(runs_out_t *w)
{
    for (;;) {
        FrameRuntime *fr = w->frameless;
        le_frame_t *f = w->f;
        if (fr != NULL) {
            w->run = run_next(fr);
            w->frameless = frameless_next(fr);
            return fr;
        }
        if (f == NULL)
            return NULL;
        fr = psyco_frame_start_get(f);
        if (fr != NULL)
            w->run = run_next(fr);
        w->f = le_frame_back(f);
        w->frameless = frameless_at(w->run, w->f);
        if (fr != NULL && le_frame_executing(f))
            return fr;
    }
}

/* the run whose compiled code this thread runs innermost, if Python's
   innermost frame is that run's: its real frame, or the frame a frameless
   run was entered at. NULL if none. */
static FrameRuntime *
innermost_run(void)
{
    le_frame_t *f = le_frame_current(PyThreadState_GET());
    FrameRuntime *fr = run_at(complete_frame(f));
    return fr != NULL && fr->frame != NULL && fr->frame != f ? NULL : fr;
}

/* inlined in each: it runs at every step of a generator from C */
static inline __attribute__((always_inline)) void
run_register(FrameRuntime *fr, le_frame_t *f, le_frame_t *back,
             PyFunctionObject *func, PyCodeObject *co, PyObject *globals,
             bool on_gen)
{
    fr->root = &psyco_no_frames;
    fr->thread = le_thread_state_get();
    fr->frame = f;
    fr->back = back;
    fr->func = func;
    fr->popped = 0;
    fr->on_gen = on_gen;
    fr->psy_code = co;
    fr->psy_globals = globals;
    fr->entry_locals = NULL;
    fr->n_entry_locals = 0;
    fr->resumed = 0;
    fr->exposed = 0;
    fr->end_place = -1;
    if (!on_gen) {
        fr->same_hash = *runs_hashed(run_key(fr));
        *runs_hashed(run_key(fr)) = fr;
    }
    nruns++;
    if (!runs_started) {
        runs_started = 1;
        le_signal_stack_init();
#if LE_STACK_SEGMENTS
        le_stack_init();
#endif
    }
}

DEFINEFN void
psyco_frame_start_register(FrameRuntime *fr, le_frame_t *f)
{
    run_register(fr, f, NULL, NULL, le_frame_code(f), le_frame_globals(f),
                 false);
}

DEFINEFN void
psyco_frame_start_register_gen(FrameRuntime *fr, le_frame_t *f)
{
    run_register(fr, f, NULL, NULL, le_frame_code(f), le_frame_globals(f),
                 true);
}

DEFINEFN void
psyco_frame_start_register_frameless(FrameRuntime *fr, PyThreadState *ts,
                                     PyFunctionObject *func)
{
    fr->ts = ts;
    run_register(fr, NULL, complete_frame(le_frame_current(fr->ts)), func,
                 (PyCodeObject *)func->func_code, func->func_globals, false);
    nframeless++;
}

#if LE_STACK_SEGMENTS
DEFINEFN long
psyco_direct_calls_size(const char *lo, const char *hi,
                        const le_direct_entry_t *e)
{
    FrameRuntime *fr, *next;
    long size = 0;
    bool spanned = false;
#define ON_STACK(p) \
    ((p) != NULL && (const char *)(p) >= lo && (const char *)(p) < hi)
    for (fr = runs_first(); ON_STACK(fr); fr = next) {
        stack_frame_info_t **f1;
        bool inside = spanned;
        next = run_next(fr);
        /* a run that le_call_as_direct entered: all from the run it was
           called from, whose own calls that leaves no need to count */
        while (ON_STACK(e) && (const char *)e < (const char *)fr) e = e->next;
        spanned = false;
        if (ON_STACK(e)) {
            if (!ON_STACK(next))
                size += (const char *)e - (const char *)fr;
            else if ((const char *)e < (const char *)next) {
                size += (const char *)next - (const char *)fr;
                spanned = true;
            }
        }
        if (inside || fr->resumed)
            continue;
        for (f1 = fr->root; slot_record(f1) != NULL;
             f1 = psyco_next_stack_frame(f1)) {
            stack_frame_info_t *last = finfo_last(*f1);
            if (last->link_stack_depth == 0)
                break; /* stack top is an inline frame */
            if (!last->through_c)
                size += last->link_stack_depth;
        }
    }
    return size;
#undef ON_STACK
}
#endif

DEFINEFN FrameRuntime *
psyco_frame_start_get(le_frame_t *f)
{
    FrameRuntime *fr;
    for (fr = *runs_hashed(f); fr != NULL; fr = fr->same_hash)
        if (fr->frame == f && f != NULL && fr->thread == le_thread_state_get())
            return fr;
    return f == NULL ? NULL : gen_run_of(f);
}

DEFINEFN void
psyco_frame_run_returned(FrameRuntime *fr)
{
    long word = psyco_run_end_word;
    fr->end_place = FINFO_IS_RETURNING(word) ? FINFO_RETURN_PLACE(word) : -1;
}

/* the end of what walkers gave the run 'fr' that ends */
static __attribute__((noinline)) void
run_given_end(FrameRuntime *fr)
{
    int i;
#ifdef PyFrameLocalsProxy_Check
    if (fr->exposed)
        psyco_frames_exposed--;
#endif
    if (fr->entry_locals == NULL)
        return;
    psyco_frames_written--;
    for (i = 0; i < fr->n_entry_locals; i++) Py_XDECREF(fr->entry_locals[i]);
    PyMem_Free(fr->entry_locals);
}

DEFINEFN void
psyco_frame_start_unregister(FrameRuntime *fr)
{
    nruns--;
    /* a run on a generator's frame has no end place: it never returns
       through psyco_frame_run_returned */
    if (!fr->on_gen) {
        run_unhash(fr);
        if (run_frameless(fr))
            nframeless--;
        else if (fr->end_place >= 0 && fr->frame != NULL && !fr->resumed &&
                 le_frame_object_made(fr->frame) != NULL &&
                 le_frame_object_made(fr->frame)->f_trace == NULL)
            /* left at the return it took, as ceval leaves it */
            le_frame_set_lasti(fr->frame, le_lasti_of(fr->end_place));
    }
    /* what walkers gave the run, seldom: tested at once */
    if (((uintptr_t)fr->entry_locals | (unsigned)fr->exposed) != 0)
        run_given_end(fr);
}

static PyObject ***
gen_keep_of(le_frame_t *f, int **n);

/* where what the compiled code running the real frame 'f' borrows from it
   is kept alive (psyco_frame_write_locals): its FrameRuntime's, or the
   level's of a generator's body called directly on it; NULL if it
   has neither */
static PyObject ***
run_keep_of(le_frame_t *f, int **n)
{
    FrameRuntime *fr = psyco_frame_start_get(f);
    if (fr != NULL) {
        *n = &fr->n_entry_locals;
        return &fr->entry_locals;
    }
    if (le_frame_is_gen(f))
        return gen_keep_of(f, n);
    return NULL;
}

DEFINEVAR int psyco_frames_written = 0;

/* The real frame's f_localsplus holds what compiled code was started
   with, which it borrows (arguments, cells) until it returns: the first
   write keeps those alive in its FrameRuntime, released with it. */
DEFINEFN
void
psyco_frame_write_locals(PyFrameObject *f, int start, PyObject **values,
                         int count)
{
    PyCodeObject *co = le_pyframe_code(f);
    le_frame_t *frame = le_frame_of(f);
    int n = le_code_nlocalsplus(co);
    int i, *nkeep = NULL;
    /* an emulated frame isn't executing, and the first write is from 0 */
    PyObject ***kept = start == 0 && le_frame_is_executing(f)
                           ? run_keep_of(le_frame_of(f), &nkeep)
                           : NULL;
    if (kept != NULL && *kept == NULL) {
        PyObject **keep = PyMem_Malloc(n * sizeof(PyObject *) + 1);
        if (keep == NULL)
            return; /* the locals stay as they were */
        for (i = 0; i < n; i++) {
            keep[i] = LE_FRAME_WORD(frame, i);
            Py_XINCREF(keep[i]);
        }
        *kept = keep;
        *nkeep = n;
        psyco_frames_written++;
    }
    for (i = 0; i < count && start + i < n; i++) {
        if (values[i] == LE_LOCAL_UNKNOWN)
            continue;
        /* NULL: unbound, or deleted since the last write */
        Py_XINCREF(values[i]);
        le_frame_word_set(frame, start + i, values[i]);
    }
}

/* What Python wrote in the locals the run holds while the body ran
   (psyco_frame_write_locals) is released as the run ends
   (psyco_frame_start_unregister), not here, where it could run code: the
   slots take the compiled code's values after this. */
DEFINEFN void
psyco_gen_take_written(le_frame_t *f, const le_gen_taken_t *t)
{
    int *nkeep = NULL;
    PyObject ***kept = run_keep_of(f, &nkeep);
    int i;
    PyObject **keep;
    if (kept == NULL || *kept == NULL)
        return;
    keep = PyMem_Realloc(*kept, (*nkeep + t->ntaken) * sizeof(PyObject *));
    for (i = 0; i < t->ntaken; i++) {
        PyObject *o = le_frame_word_take(f, t->taken[i]);
        if (o == NULL)
            continue;
        if (keep != NULL)
            keep[(*nkeep)++] = o;
        else
            Py_DECREF(o); /* out of memory */
    }
    if (keep != NULL)
        *kept = keep;
}

/* the slot of the innermost compiled frame of the run entry 'e': where
   the record of the C call it is in says the frame keeps its slot, from
   its frame base (set in '*base' if given, else left), or, for a call with
   no record, as the run's slots go */
static stack_frame_info_t **
entry_inner_slot(const run_entry_t *e, code_t ***base)
{
    le_call_record_t *r;
    stack_frame_info_t **slot;
    code_t *ret =
        e->call == NULL ? NULL : le_handoff_original((code_t **)e->call);
    if (ret == NULL || (r = psyco_call_record_at(ret)) == NULL ||
        r->locals == NULL || r->locals->retaddr != ret)
        return run_inner_slot(e->fr->root);
    if (base != NULL)
        *base = (code_t **)e->call[1];
    slot = (stack_frame_info_t **)(e->call[1] + (r->inlined != NULL
                                                     ? r->inlined->ret_below
                                                     : r->locals->ret_below));
    return slot;
}

/* the levels of the run whose entry is 'e' that ceval's count lacks */
static int
run_levels(run_entry_t *e)
{
    stack_frame_info_t **slot, **next, *rec;
    le_call_record_t *r;
    int n = 0;
    if (e->fr == NULL || e->fr->resumed || e->fr->root == &psyco_no_frames)
        return 0;
    /* each frame making a compiled call: its inlined frames and the
       callee */
    for (slot = e->fr->root; (next = run_slot_next(slot)) != NULL; slot = next)
        n += 1 + finfo_inlined_count(*slot);
    /* the innermost's inlined frames at its C call, as its record says,
       or as the record of them its slot holds */
    if (e->call != NULL &&
        (r = psyco_call_record_at((code_t *)e->call[0])) != NULL &&
        r->locals->retaddr == (code_t *)e->call[0]) {
        if (r->inlined != NULL)
            n += finfo_inlined_count(r->inlined);
    }
    else if ((rec = slot_record(slot)) != NULL)
        n += finfo_inlined_count(rec);
    return n;
}

DEFINEFN int
psyco_levels_uncounted(void)
{
    le_thread_state *t = le_thread_state_get();
    uintptr_t g = t->entry, cf = t->current_frame;
    run_entry_t e;
    int n = 0;
    /* each run out to the one whose C call the count was brought up to
       date in, which counted it all */
    while (cf != t->counted_frame && entry_at(g, cf, &e)) {
        n += run_levels(&e);
        g = GLUE_WORD(e.glue, LE_GLUE_ENTRY_AT);
        cf = GLUE_WORD(e.glue, LE_GLUE_CF_AT);
    }
    return n;
}

/* the return address of the C call that the compiled frame whose slot is
   'slot' is in, if it is the innermost of one of this thread's runs on
   the stack; else NULL */
static code_t *
slot_c_call(stack_frame_info_t **slot)
{
    run_entry_t e;
    bool found;
    for (found = run_entry_first(le_thread_state_get(), &e); found;
         found = run_entry_next(&e))
        if (e.call != NULL && !e.fr->resumed &&
            entry_inner_slot(&e, NULL) == slot)
            return le_handoff_original((code_t **)e.call);
    return NULL;
}

/* the value at *p in a map whose stack top is 'below' (frames.h:
   locals_map_s), moving *p past it */
static vinfo_t *
lm_vinfo(long **p, long below)
{
    long w = *(*p)++, payload = LM_PAYLOAD(w);
    vinfo_t *vi;
    int i;
    switch (LM_KIND(w)) {
        case LM_STACK:
            return vinfo_new(RunTime_NewStack(
                (int)(below + INITIAL_STACK_DEPTH - payload), false, false));
        case LM_CONST:
            return vinfo_new(CompileTime_New(*(*p)++));
        case LM_VIRTUAL:
            vi = vinfo_new(VirtualTime_New((source_virtual_t *)*(*p)++));
            vi->array = array_new((int)payload);
            for (i = 0; i < payload; i++)
                vi->array->items[i] = lm_vinfo(p, below);
            return vi;
        default:
            return NULL;
    }
}

static int
n_locals_plus(PyCodeObject *co)
{
    return le_code_nlocalsplus(co);
}

/* the call the frame whose slot is 'slot' is in returns where 'map's
   does */
static bool
slot_at_call(stack_frame_info_t **slot, struct locals_map_s *map)
{
    return slot_c_call(slot) == map->retaddr;
}

/* The map of the call that the compiled frame whose slot is 'slot' is
   in, or NULL if none says: a compiled call's, from its record; a C
   call's, from its note or record where the call's return address is
   the map's, else the map found from that address (psyco_note_at). In
   *inlined, the record of the frames inlined in the slot's frame at
   that call, with each one's own_locals, or NULL. */
static struct locals_map_s *
slot_call_map(stack_frame_info_t **slot, stack_frame_info_t **inlined)
{
    stack_frame_info_t *rec = slot_record(slot);
    struct locals_map_s *map = slot_note_map(slot);
    code_t *ip;
    *inlined = NULL;
    if (rec != NULL && finfo_is_call(rec)) {
        *inlined = rec;
        return rec->back_locals;
    }
    if (map == NULL && rec != NULL)
        map = rec->back_locals;
    if (map != NULL && map->retaddr == NULL)
        return NULL;
    if ((ip = slot_c_call(slot)) == NULL)
        return NULL;
    if (map == NULL || map->retaddr != ip)
        map = psyco_note_at(ip);
    if (map != NULL)
        *inlined = map->inlined;
    return map;
}

/* The locals of the compiled frame of code 'co' whose stack slot is
   'slot', as new references in values[n_locals_plus(co)], NULL where
   unknown (unbound, dead, or a virtual value not computable here). False
   if the slot doesn't say: the frame is between calls. Read while the
   frame is in that call. With 'own', the frame is inlined at that level
   in the frame whose slot it is, and its entry in the record of the
   frames inlined at the call says. */
static bool
slot_locals(stack_frame_info_t **slot, PyCodeObject *co, PyObject **values,
            int own)
{
    stack_frame_info_t *inl;
    struct locals_map_s *map;
    PyObject *t, *val, *tb;
    long *p;
    char *data;
    vinfo_t **vis;
    int i, n = n_locals_plus(co);
    map = slot_call_map(slot, &inl);
    if (map == NULL)
        return false;
    if (own) {
        stack_frame_info_t *in;
        if (inl == NULL || finfo_inlined_count(inl) < own)
            return false;
        in = finfo_last(inl) + 1 - own;
        if (in->co != co || in->own_locals == NULL)
            return false;
        map = in->own_locals;
    }
    if (map->nvalues != n)
        return false;
    data = (char *)slot - map->below;
    vis = PyMem_Malloc((n + 1) * sizeof(*vis));
    if (vis == NULL)
        return false;
    p = map->items;
    for (i = 0; i < n; i++) vis[i] = lm_vinfo(&p, map->below);
    PyErr_Fetch(&t, &val, &tb);
    for (i = 0; i < n; i++) {
        vinfo_t *vi = vis[i];
        values[i] = NULL;
        if (vi == NULL)
            continue;
        values[i] = direct_xobj_vinfo(vi, data);
        vinfo_decref(vi, NULL);
        if (values[i] == NULL)
            PyErr_Clear();
        else if (i >= le_code_nlocals(co) && !PyCell_Check(values[i]))
            Py_CLEAR(values[i]);
    }
    PyErr_Restore(t, val, tb);
    PyMem_Free(vis);
    return true;
}

/* What psyco_frame_visit has found in one machine frame: each run-time
   word once, by where it is ('key': its address, or minus one less the
   register), owned if any map says so. */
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

/* the value of the run-time word 'w' of a map in the frame whose slot is
   'slot' in *value and where it is in *key; false if not run-time */
static bool
lm_word(long w, stack_frame_info_t **slot, long *key, void **value)
{
    switch (LM_KIND(w)) {
        case LM_STACK:
            *key = (long)((char *)slot + INITIAL_STACK_DEPTH - LM_PAYLOAD(w));
            *value = *(void **)*key;
            return true;
        default:
            return false;
    }
}

/* adds the run-time words of 'vi', in the frame whose record's data is
   at 'data', to 'fv': a Python value where 'object' or owned */
static void
record_collect(vinfo_t *vi, char *data, bool object, frame_values_t *fv)
{
    int i;
    if (vi == NULL)
        return;
    switch (gettime(vi->source)) {
        case RunTime:
            if (getstack(vi->source) != RUNTIME_STACK_NONE &&
                (object || !(vi->source & RunTime_NoRef))) {
                char *at = data + getstack(vi->source);
                fv_add(fv, (long)at, *(void **)at, LE_FORM_REAL,
                       !(vi->source & RunTime_NoRef));
            }
            return;
        case VirtualTime:
            if (vi->array == NULL)
                return;
            if (VirtualTime_Get(vi->source) == &psyco_compact_instance) {
                vinfo_t *b = iCOMPACT_BLOCK < vi->array->count
                                 ? vi->array->items[iCOMPACT_BLOCK]
                                 : NULL;
                if (b != NULL && is_runtime(b->source) &&
                    getstack(b->source) != RUNTIME_STACK_NONE) {
                    char *at = data + getstack(b->source);
                    fv_add(fv, (long)at, *(void **)at, LE_FORM_COMPACT,
                           !(b->source & RunTime_NoRef));
                }
                return;
            }
            for (i = 0; i < vi->array->count; i++)
                record_collect(vi->array->items[i], data, false, fv);
            return;
        default:
            return;
    }
}

/* adds every value of every level of the record 'r' of the machine frame
   whose frame base is 'base' to 'fv': each level's locals, the
   compiler's own words between them and its value stack (only those it
   owns: the rest may be raw), and its value stack up to its first
   unset item */
static void
record_values(le_call_record_t *r, char *base, frame_values_t *fv)
{
    vinfo_array_t *a = le_record_thaw(r);
    char *data = le_record_data(r, base);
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
            record_collect(vl[i], data, i < nl || i >= stack_base, fv);
        }
    }
    array_delete(a, NULL);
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

/* a generator's, coroutine's or async generator's frame keeps its own
   locals, needing no record to be given them */
static bool
keeps_own_locals(PyCodeObject *co)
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

/* The locals of level 'level' of record 'r' of the machine frame whose
   frame base is 'base', for code 'co', as new references in
   values[n_locals_plus(co)], NULL where unknown (unbound, dead, or a
   virtual value not computable here). False if the record has no such
   level. */
static bool
record_locals(le_call_record_t *r, int level, char *base, PyCodeObject *co,
              PyObject **values)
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
        values[i] = i < n ? le_record_value(r, vl[i], base) : NULL;
        if (values[i] != NULL && i >= le_code_nlocals(co) &&
            !PyCell_Check(values[i]))
            Py_CLEAR(values[i]);
    }
    array_delete(a, NULL);
    return true;
}

/* f's locals now, 'values' (n_locals_plus of them, as slot_locals gives
   them): an unknown cell or free variable is left as it is */
static void
locals_put(PyFrameObject *f, PyObject **values)
{
    int i, n = n_locals_plus(le_pyframe_code(f));
#ifdef PyFrameLocalsProxy_Check
    view_read_t *r = view_save(f, n);
#endif
    for (i = le_code_nlocals(le_pyframe_code(f)); i < n; i++)
        if (values[i] == NULL)
            values[i] = LE_LOCAL_UNKNOWN;
    psyco_frame_write_locals(f, 0, values, n);
#ifdef PyFrameLocalsProxy_Check
    if (r != NULL)
        for (i = 0; i < n; i++) r->after[i] = LE_FRAME_WORD(le_frame_of(f), i);
#endif
    for (i = 0; i < n; i++)
        if (values[i] != LE_LOCAL_UNKNOWN)
            Py_XDECREF(values[i]);
}

/* f's locals now, from the compiled frame whose slot is 'slot', if it
   says (slot_locals) */
static void
locals_from_slot(PyFrameObject *f, stack_frame_info_t **slot, int own)
{
    int n = n_locals_plus(le_pyframe_code(f));
    PyObject *small[32];
    PyObject **values =
        n <= 32 ? small : PyMem_Malloc(n * sizeof(PyObject *) + 1);
    if (values == NULL)
        return;
    if (slot_locals(slot, le_pyframe_code(f), values, own))
        locals_put(f, values);
    if (values != small)
        PyMem_Free(values);
}

/* f's locals now, as kept level 'kept' (0 the machine frame, then each
   frame inlined in it) of the machine frame whose frame base is 'base',
   as the record of the call it is in says */
static void
locals_from_base(PyFrameObject *f, char *base, int kept)
{
    le_call_record_t *r;
    int n = n_locals_plus(le_pyframe_code(f));
    PyObject *small[32];
    PyObject **values;
    if (base_call(base, &r) == NULL || r == NULL)
        return;
    values = n <= 32 ? small : PyMem_Malloc(n * sizeof(PyObject *) + 1);
    if (values == NULL)
        return;
    if (record_locals(r, r->count - 1 - kept, base, le_pyframe_code(f),
                      values))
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

/* one frame pvisitframes visits: a real frame of its own ('code' NULL), a
   compiled frame ('frame' NULL: its code, globals, where it is and the
   place it is at), or the real frame whose code LeCode_Run runs (its code,
   globals, frame and place); all borrowed. A real frame's object is
   'object', or NULL if none is made yet (visited_object makes it). A
   compiled frame is entry 'entry' of the record in slot 'slot' (0 for the
   first, then one per frame inlined in it), or the own frame of the
   frameless run 'run'. */
typedef struct {
    PyObject *code, *globals;
    le_frame_t *frame;
    PyFrameObject *object;
    stack_frame_info_t **slot;
    int entry;
    FrameRuntime *run;
    int lasti;
} visited_frame_t;

/* the visited compiled frame's key in its frame object's note: its run
   negated, or its slot less its entry, which no other frame visited then
   has */
static long
visited_key(const visited_frame_t *v)
{
    if (v->run != NULL)
        return -(long)v->run;
    return (long)v->slot - v->entry;
}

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
    if (v->frame == NULL && v->code == (PyObject *)le_pyframe_code(n->frame) &&
        visited_key(v) == (long)le_pyframe_stack(n->frame)[NOTE_KEY]) {
        n->found = *v;
        Py_INCREF(Py_True);
        return Py_True;
    }
    return NULL;
}

/* the compiled frame, running now, that the frame object 'f' with a
   LOCALS_NOTE stands for, in *found; false if none is */
static bool
noted_running(PyFrameObject *f, visited_frame_t *found)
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

/* the slot that says where the locals of the visited compiled frame 'v'
   are, and its inlined level in the frame whose slot that is, or 0
   (slot_locals); NULL for a frameless run's own frame */
static stack_frame_info_t **
visited_locals_slot(const visited_frame_t *v, int *own)
{
    stack_frame_info_t *rec;
    *own = 1;
    if (v->run != NULL)
        return NULL;
    rec = *v->slot;
    if (v->entry != 0 || !finfo_is_call(rec)) {
        *own = finfo_level(rec, v->entry);
        return v->slot;
    }
    *own = 0;
    return psyco_next_stack_frame(v->slot);
}

static void
fill_noted_locals(PyFrameObject *f)
{
    visited_frame_t found;
    stack_frame_info_t **slot;
    int own;
    if (le_frame_is_executing(f) || !le_frame_stack_empty(f) ||
        le_pyframe_code(f)->co_stacksize < NOTE_WORDS ||
        le_pyframe_stack(f)[NOTE_KIND] != LOCALS_NOTE)
        return;
    if (!noted_running(f, &found)) {
        le_pyframe_stack(f)[NOTE_KIND] = le_pyframe_stack(f)[NOTE_KEY] = NULL;
        return;
    }
    slot = visited_locals_slot(&found, &own);
    if (slot != NULL)
        locals_from_slot(f, slot, own);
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

static PyFrameObject *
le_pyframe_new(PyThreadState *ts, PyCodeObject *co, PyObject *globals,
               PyFunctionObject *func)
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
    return le_pyframe_new_by_cpython(ts, co, globals);
}

DEFINEFN PyFrameObject *
psyco_build_pyframe(PyCodeObject *co, PyObject *globals,
                    PyFunctionObject *func)
{
    PyThreadState *tstate = PyThreadState_GET();
    le_frame_t *back = le_frame_current(tstate);
    PyFrameObject *result;

    /* frame objects are not made in stack order, so none is linked to the
       thread's current frame */
    le_frame_set_current(tstate, NULL);
    result = le_pyframe_new(tstate, co, globals, func);
    le_frame_set_current(tstate, back);
    if (result == NULL)
        return NULL;
    le_frame_set_lasti(le_frame_of(result), -1);
    /* a frame reused from the code's free one may hold a note */
    if (co->co_stacksize > NOTE_KIND)
        le_pyframe_stack(result)[NOTE_KIND] = NULL;
    return result;
}

/* The frame objects of a running compiled machine frame and of the frames
   inlined in it, as CPython's frame_obj: made when something first asks
   for one, the same object for the level's whole run, as CPython's is
   (f_trace, f_back, identity and what is stored in f_locals stay; ceval
   goes on with it when the frame is handed over, psyco_resume_begin).
   The machine frame has one word for them, its frame_obj word
   (codegen.h:psyco_frame_obj_word), NULL at entry, placed by the map of
   each call it makes (word_at). The first ask makes the record the word
   points to, a slot for each level (0 the machine frame, then each frame
   inlined in it), each holding its level's object. Nothing is stored
   while none is asked for; each exit of the frame tests the word and
   takes ownership (le_frame_take_ownership), each end of an inlined
   level tests it and lets its own level's go (psyco_inline_frame_left),
   and a hand-off to ceval takes the objects into the frames it builds.
   An object's locals and line are read from the frame when asked for
   (view_sync, kept_lasti). It finds its level through the note in its
   empty value stack, or, where it has none, through the list of every
   record. */
typedef struct {
    PyFrameObject *frame; /* the record's reference; NULL: none asked for */
    le_frame_rec_t *rec;
    int level;
    int exposed; /* expose */
    /* the coroutine of a body started by its await, made when something
       could see it (psyco_coros_realise): the record's reference */
    PyObject *coro;
    /* the call runs a generator's body on its frame (on_gen_frame), whose
       frame object this is; what Python wrote in the locals the body
       holds is kept until the call ends, as a FrameRuntime's
       entry_locals are (psyco_frame_write_locals, psyco_gen_take_written) */
    int gen;
    PyObject **keep;
    int nkeep;
    /* the real frame LeCode_Run runs, whose run's own frame the machine
       frame is (psyco_frame_stands): it is ceval's to end, and only gets
       the locals the run ends with */
    int real;
    /* ceval goes on with the frame (psyco_resume_begin): no longer read
       from the compiled frame, which only ends; 'suspended', a coroutine's
       ceval paused, which its coroutine then owns */
    int resumed;
    int suspended;
} frame_level_t;

struct le_frame_rec_s {
    char *base;               /* the machine frame's frame base */
    stack_frame_info_t **own; /* its own slot, where known */
    /* the run whose own frame the machine frame is, or NULL */
    FrameRuntime *root;
    le_frame_rec_t *prev, *next;
    frame_level_t level[LE_INLINE_DEPTH + 1];
    /* taken (le_frame_take_ownership): no longer on the list, and only
       its frame objects that don't outlive the frame are left, to go
       after its locals (le_frame_release) */
    int taken;
    PyFrameObject *left[LE_INLINE_DEPTH + 1];
};

/* every record, for frame objects with no note and for the gc functions */
static le_frame_rec_t *records = NULL;
/* records let go, kept for the next (most are made and freed again
   soon), linked by 'next' */
#define RECS_SPARE_MAX 16
static le_frame_rec_t *recs_spare = NULL;
static int nrecs_spare = 0;

/* in a frame object's empty value stack while it is a running frame's,
   with its level (frame_level_t) after it */
static char frame_obj_note;
#define FRAME_OBJ_NOTE ((PyObject *)&frame_obj_note)

/* the frame_obj word of the compiled machine frame whose frame base is
   'base': every compiled machine frame keeps it just below its return
   address */
static le_frame_rec_t **
word_at(char *base)
{
    return (le_frame_rec_t **)(base - sizeof(long));
}

/* the frame base of the compiled machine frame whose own slot is 'own', as
   the map of the call its slot names places its frame_obj word, or NULL */
static char *
slot_base(stack_frame_info_t **own)
{
    stack_frame_info_t *rec = slot_record(own);
    struct locals_map_s *map =
        rec != NULL ? rec->back_locals : slot_note_map(own);
    run_entry_t e;
    if (map == NULL && run_entry_first(le_thread_state_get(), &e) &&
        e.call != NULL && entry_inner_slot(&e, NULL) == own) {
        /* the innermost frame, whose record of the frames inlined in it
           as they start has no map: its C call's */
        code_t *ret = le_handoff_original((code_t **)e.call);
        le_call_record_t *r = psyco_call_record_at(ret);
        if (r != NULL && r->locals != NULL && r->locals->retaddr == ret)
            map = r->locals;
    }
    if (map == NULL || map->word < 0)
        return NULL;
    return (char *)own - map->below + map->word + sizeof(long);
}

/* that frame's frame_obj word, or NULL */
static le_frame_rec_t **
slot_word(stack_frame_info_t **own)
{
    char *base = slot_base(own);
    return base != NULL ? word_at(base) : NULL;
}

/* the record of that frame, or NULL if none is made */
static le_frame_rec_t *
rec_at(char *base)
{
    le_frame_rec_t *r;
    if (records == NULL || base == NULL)
        return NULL;
    r = *word_at(base);
    return r != NULL && r->base == base && !r->taken ? r : NULL;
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

/* the same for the machine frame whose own slot is 'own', found by its
   frame_obj word where a map places it, else from the list of every
   record */
static frame_level_t *
level_find_slot(stack_frame_info_t **own, int level)
{
    char *base = slot_base(own);
    le_frame_rec_t *r;
    if (base != NULL)
        return level_find(base, level);
    for (r = records; r != NULL; r = r->next)
        if (r->own == own)
            return r->level[level].frame != NULL ? &r->level[level] : NULL;
    return NULL;
}

/* the record in the word at 'word', made if need be, for the machine
   frame whose frame base is 'base'; NULL if there is no memory */
static le_frame_rec_t *
rec_make(le_frame_rec_t **word, char *base, stack_frame_info_t **own)
{
    le_frame_rec_t *r = *word;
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
    r->own = own;
    for (k = 0; k <= LE_INLINE_DEPTH; k++) {
        r->level[k].rec = r;
        r->level[k].level = k;
    }
    r->next = records;
    if (records != NULL)
        records->prev = r;
    records = r;
    *word = r;
    return r;
}

/* the record is no longer on the list of every record */
static void
rec_unlist(le_frame_rec_t *r)
{
    if (r->taken)
        return;
    r->taken = 1;
    if (r->prev != NULL)
        r->prev->next = r->next;
    else
        records = r->next;
    if (r->next != NULL)
        r->next->prev = r->prev;
}

/* the record goes, its levels let go already; its word is NULL */
static void
rec_free(le_frame_rec_t **word)
{
    le_frame_rec_t *r = *word;
    *word = NULL;
    rec_unlist(r);
    if (nrecs_spare < RECS_SPARE_MAX) {
        r->next = recs_spare;
        recs_spare = r;
        nrecs_spare++;
    }
    else
        PyMem_Free(r);
}

/* 'f' is level 'lv''s frame object from now on, its reference taken */
static void
level_set(frame_level_t *lv, PyFrameObject *f)
{
    lv->frame = f;
    if (!lv->gen && !lv->real &&
        le_pyframe_code(f)->co_stacksize >= NOTE_WORDS) {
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
    if (!lv->gen && !lv->real &&
        le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
        le_pyframe_stack(f)[NOTE_KIND] == FRAME_OBJ_NOTE)
        le_pyframe_stack(f)[NOTE_KIND] = le_pyframe_stack(f)[NOTE_KEY] = NULL;
#ifdef PyFrameLocalsProxy_Check
    if (lv->exposed)
        psyco_frames_exposed--;
#endif
    lv->frame = NULL;
    lv->exposed = 0;
    lv->gen = 0;
    lv->real = 0;
    lv->resumed = 0;
    lv->suspended = 0;
    return f;
}

/* the level's frame object, which ceval goes on with: borrowed, still
   held by the record until the machine frame ends; *keep_locals set if
   what was written in its locals is to stay (expose) */
static PyFrameObject *
level_resume(frame_level_t *lv, int *keep_locals)
{
    PyFrameObject *f = lv->frame;
    lv->resumed = 1;
    if (!lv->gen && le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
        le_pyframe_stack(f)[NOTE_KIND] == FRAME_OBJ_NOTE)
        le_pyframe_stack(f)[NOTE_KIND] = le_pyframe_stack(f)[NOTE_KEY] = NULL;
#ifdef PyFrameLocalsProxy_Check
    if (lv->exposed) {
        lv->exposed = 0;
        psyco_frames_exposed--;
        *keep_locals = 1;
    }
#else
    (void)keep_locals;
#endif
    return f;
}

/* the level whose frame object is 'f', if it is a running frame's */
static frame_level_t *
level_of(PyFrameObject *f)
{
    le_frame_rec_t *r;
    int k;
    if (records == NULL)
        return NULL;
    /* a generator's frame holds its own stack, and no note */
    if (le_pyframe_code(f)->co_stacksize >= NOTE_WORDS &&
        !le_frame_is_gen(le_frame_of(f))) {
        frame_level_t *lv;
        if (le_pyframe_stack(f)[NOTE_KIND] != FRAME_OBJ_NOTE)
            return NULL;
        lv = (frame_level_t *)le_pyframe_stack(f)[NOTE_KEY];
        return lv->frame == f ? lv : NULL;
    }
    for (r = records; r != NULL; r = r->next)
        for (k = 0; k <= LE_INLINE_DEPTH; k++)
            if (r->level[k].frame == f && !r->level[k].real)
                return &r->level[k];
    return NULL;
}

/* the frame object asked for of the compiled callee whose record is in
   'slot' (a call record's first entry), for code 'co', if any */
static frame_level_t *
level_at(stack_frame_info_t **slot, PyCodeObject *co)
{
    stack_frame_info_t *rec = slot_record(slot);
    frame_level_t *lv;
    if (records == NULL || rec == NULL || rec->nargs < 0 || rec->co != co)
        return NULL;
    lv = level_find_slot((psyco_next_stack_frame(slot)), 0);
    return lv != NULL && !lv->real && !lv->resumed &&
                   le_pyframe_code(lv->frame) == co
               ? lv
               : NULL;
}

/* the level of the compiled callee whose record is in 'slot' whose frame
   object is 'f', resumed or not, or NULL */
static frame_level_t *
level_holding(stack_frame_info_t **slot, PyFrameObject *f)
{
    frame_level_t *lv;
    if (slot == NULL || slot_record(slot) == NULL || !finfo_is_call(*slot))
        return NULL;
    lv = level_find_slot((psyco_next_stack_frame(slot)), 0);
    return lv != NULL && lv->frame == f ? lv : NULL;
}

static frame_level_t *
gen_level_find(PyFrameObject *f);

/* whether the generator's frame 'f' may be running its body as a direct
   call from compiled code (psyfunc.c:psyco_gen_step): running, but
   neither run from C (with a FrameRuntime) nor in the thread's chain,
   where ceval or face_run put the frames they run */
static bool
gen_runs_direct(le_frame_t *f)
{
    le_frame_t *t;
    if (!le_frame_is_gen(f) || !le_frame_executing(f) ||
        psyco_frame_start_get(f) != NULL)
        return false;
    for (t = le_frame_current(PyThreadState_GET()); t != NULL;
         t = le_frame_back(t))
        if (t == f)
            return false;
    return true;
}

/* the level whose frame object 'f' is, the compiled code running it,
   not ceval */
static frame_level_t *
live_level(PyFrameObject *f)
{
    frame_level_t *lv = level_of(f);
    if (lv == NULL && gen_runs_direct(le_frame_of(f)))
        lv = gen_level_find(f);
    return lv != NULL && !lv->resumed ? lv : NULL;
}

static bool
chain_view(le_frame_t *f)
{
    PyFrameObject *fo = le_frame_object_made(f);
    return fo != NULL && live_level(fo) != NULL;
}

/* where the level is now: as the record of the call its machine frame is
   in says; -1 if it is in none, or the level runs in ceval during it */
static int
kept_lasti(frame_level_t *lv)
{
    le_call_record_t *r;
    int newest;
    if (base_call(lv->rec->base, &r) == NULL || r == NULL)
        return -1;
    newest = r->count - 1 - lv->level;
    return newest >= 0 ? le_record_lasti(r, newest) : -1;
}

/* the calls whose frames are handed to ceval as they return
   (le_hand_off_thread) */
typedef struct {
    code_t **at; /* where the call's return address was: the stub's now */
    long *sp;    /* the stack pointer the call returns with, below its
                    arguments where the callee pops them */
    code_t *ret; /* the call's return address */
    stack_frame_info_t **slot; /* the slot whose record calls the frame,
                                  or NULL for its run's own frame */
    stack_frame_info_t **own;  /* the frame's own slot */
    FrameRuntime *run;
    struct locals_map_s *map; /* the map of the call */
    long ret_below; /* where the frame keeps its own return address */
    /* the record of the frames inlined in it at the call, whose
       entries' own_locals are theirs (psyco_resume_mark), and how many */
    stack_frame_info_t *levels;
    int depth;
} handoff_t;

static handoff_t *handoffs = NULL;
static int nhandoffs = 0, handoffs_size = 0;
/* if not NULL, only frames of this code are handed over */
static PyCodeObject *handoff_only = NULL;

/* Every return address of every thread's compiled frames, by the frame
   base rule from current_frame, each glue's part from the current_frame
   it saved (Walks). A return address a hand-off replaced is the
   stub's; the address it stands for is given. While a compile stub runs
   the compiler, current_frame is 0 with compiled code under it, whose
   frames are not found: -1. */
DEFINEFN int
le_frames_running(int (*found)(code_t *at, void *arg), void *arg)
{
    le_thread_state *t;
    size_t i;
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
            slot = slot_out((char **)cf - 1);
            while (glue_of((code_t *)slot[0]) < 0) {
                if (found(le_handoff_original((code_t **)slot), arg) < 0)
                    return -1;
                if (slot[1] == NULL)
                    return -1;
                slot = slot_out((char **)slot[1]);
            }
            entry = GLUE_WORD((long *)slot[1], LE_GLUE_ENTRY_AT);
            cf = GLUE_WORD((long *)slot[1], LE_GLUE_CF_AT);
        }
    }
    /* the calls whose frames are handed to ceval as they return */
    for (i = 0; i < (size_t)nhandoffs; i++)
        if (found(handoffs[i].ret, arg) < 0)
            return -1;
    return 0;
}

/* Where the return address of the compiled callee whose slot is 'own' may
   be: between the slot and the callee's own callee, or the next run of
   compiled code nearer here (or here), down from the slot. */
#define RET_SEARCH_MAX 8192
static code_t **
return_search_end(stack_frame_info_t **own)
{
    code_t **lo;
    runs_out_t w;
    FrameRuntime *fr;
    if (slot_record(own) != NULL)
        return (code_t **)psyco_next_stack_frame(own) + 1;
    lo = (code_t **)&lo;
    runs_out_start(&w);
    while ((fr = runs_out_next(&w)) != NULL) {
        code_t **root = (code_t **)fr->root;
        if (!fr->resumed && root < (code_t **)own && root + 1 > lo)
            lo = root + 1;
    }
    return lo;
}

/* Where the return address of the compiled callee whose slot is 'own' is:
   where the record or note in that slot says the callee keeps it, or after
   the arguments the call pushed if the slot says nothing. A unification
   may have moved it, and the word it left still holds it. A note may be
   left from an earlier call: if the word doesn't hold the address, it is
   looked for as return_search_end says: NULL if it isn't there once, so
   that nothing but it is replaced. */
static code_t **
return_address(stack_frame_info_t **own, stack_frame_info_t *rec)
{
    long below = (rec->nargs + 1) * (long)sizeof(long);
    stack_frame_info_t *in = slot_record(own);
    struct locals_map_s *note = slot_note_map(own);
    code_t **p, **lo, **q, **found = NULL;
    code_t *want = rec->ret_addr;
    le_gen_seg_t *seg = le_gen_seg_at(own);
    if (seg != NULL) {
        p = (code_t **)seg->consumer_sp;
        return *p == want ? p : NULL;
    }
    if (in != NULL)
        below = in->ret_below;
    else if (note != NULL)
        below = note->ret_below;
    p = (code_t **)((char *)own - below);
    if (le_handoff_original(p) == want)
        return p;
    lo = return_search_end(own);
    if ((code_t **)own - lo > RET_SEARCH_MAX)
        lo = (code_t **)own - RET_SEARCH_MAX;
    for (q = (code_t **)own - 1; q >= lo; q--)
        if (le_handoff_original(q) == want) {
            if (found != NULL)
                return NULL;
            found = q;
        }
    return found;
}

/* the generator's frame the call whose record is in 'slot' runs on, if
   the record says it runs on one (on_gen_frame): the word above the
   callee's own slot, which its caller pushed (psyco_call_psyco_gen) */
static le_frame_t *
gen_frame_at(stack_frame_info_t **slot)
{
    stack_frame_info_t *rec = slot_record(slot);
    le_frame_t *f;
    if (rec == NULL || !rec->on_gen_frame)
        return NULL;
    f = *(le_frame_t **)(psyco_next_stack_frame(slot) + 1);
    return f;
}

/* The frame object of that call: the generator's own, held by the
   callee's record as an asked-for frame is until the call returns, so that
   what Python writes in its locals is kept meanwhile
   (psyco_frame_write_locals); its place is set from the call's if 'lasti'
   gives it. A new reference, or NULL. */
static PyFrameObject *
gen_kept_frame(stack_frame_info_t **slot, int lasti)
{
    stack_frame_info_t **own = psyco_next_stack_frame(slot);
    le_frame_t *gf = gen_frame_at(slot);
    le_frame_rec_t **word = slot_word(own), *r;
    frame_level_t *lv;
    PyFrameObject *f;
    if (word == NULL ||
        (*word != NULL && ((*word)->base != slot_base(own) || (*word)->taken)))
        return NULL;
    if (*word != NULL && (*word)->level[0].frame != NULL) {
        lv = &(*word)->level[0];
        if (!lv->gen || lv->resumed)
            return NULL;
        if (lasti >= 0)
            le_frame_set_lasti(gf, le_lasti_of(lasti));
        Py_INCREF(lv->frame);
        return lv->frame;
    }
    /* complete, or the frame object made would be its caller's */
    if (lasti >= 0 || !le_frame_complete(gf))
        le_frame_set_lasti(gf, le_lasti_of(lasti));
    f = le_frame_object(gf);
    if (f == NULL || (r = rec_make(word, slot_base(own), own)) == NULL)
        return NULL;
    lv = &r->level[0];
    lv->gen = 1;
    Py_INCREF(f); /* the record's reference */
    level_set(lv, f);
    Py_INCREF(f);
    return f;
}

/* the generator's frame a frame walk's item for a compiled frame stands
   for (pvisitframes), or NULL */
static le_frame_t *
visited_gen_frame(const visited_frame_t *v)
{
    if (v->frame != NULL || v->entry != 0 || v->run != NULL)
        return NULL;
    return gen_frame_at(v->slot);
}

/* where Python's writes into the locals a generator's body holds are kept
   while the body runs on its frame 'f' as a direct call, or NULL */
static PyObject ***
gen_keep_of(le_frame_t *f, int **n)
{
    PyFrameObject *fo = le_frame_object_made(f);
    frame_level_t *lv = fo == NULL ? NULL : level_of(fo);
    if (lv == NULL || !lv->gen)
        return NULL;
    *n = &lv->nkeep;
    return &lv->keep;
}
static PyFrameObject *
emulate_frame(const visited_frame_t *v);

static PyObject *
visit_gen_frame(const visited_frame_t *v, void *f)
{
    if (visited_gen_frame(v) == le_frame_of((PyFrameObject *)f))
        return (PyObject *)emulate_frame(v);
    return NULL;
}

/* the level of a generator's frame 'f' that runs its body as a direct
   call, its frame object made now if the call is found, or NULL */
static frame_level_t *
gen_level_find(PyFrameObject *f)
{
    PyObject *k = pvisitframes(visit_gen_frame, f);
    if (k == NULL) {
        PyErr_Clear();
        return NULL;
    }
    Py_DECREF(k);
    return level_of(f);
}

/* a level's frame object no running frame stands for any more goes */
static void
level_drop(frame_level_t *lv)
{
    PyObject *t, *v, *tb;
    PyFrameObject *f;
    if (!lv->gen && !lv->real)
        le_pyframe_set_executing(lv->frame, 0);
    if (lv->keep != NULL) {
        int i;
        psyco_frames_written--;
        for (i = 0; i < lv->nkeep; i++) Py_XDECREF(lv->keep[i]);
        PyMem_Free(lv->keep);
        lv->keep = NULL;
        lv->nkeep = 0;
    }
    f = level_take(lv);
    PyErr_Fetch(&t, &v, &tb);
    Py_DECREF(f);
    PyErr_Restore(t, v, tb);
}

static stack_frame_info_t **
innermost_slot(FrameRuntime **run);

/* the slot of the innermost compiled frame, as innermost_slot gives it */
static stack_frame_info_t **
innermost_own(stack_frame_info_t **slot, FrameRuntime *run)
{
    if (slot != NULL)
        return !finfo_is_call(*slot) ? slot : psyco_next_stack_frame(slot);
    return run == NULL ? NULL : run->root;
}

/* the frame object of the innermost frame inlined in the innermost
   compiled frame, if one was asked for, of code 'co' */
static frame_level_t *
inline_level_at(stack_frame_info_t **slot, FrameRuntime *run, PyCodeObject *co)
{
    stack_frame_info_t **own = innermost_own(slot, run), *rec;
    frame_level_t *lv;
    if (records == NULL || own == NULL || (rec = slot_record(own)) == NULL ||
        finfo_is_call(rec) ||
        (lv = level_find_slot((own), finfo_inlined_count(rec))) == NULL ||
        lv->gen || lv->real || lv->resumed || le_pyframe_code(lv->frame) != co)
        return NULL;
    return lv;
}

static void
coro_set_running(PyObject *coro, int on);
static void
coro_finish(PyObject *coro);
static PyFunctionObject *
record_function(stack_frame_info_t **slot, long entry);

DEFINEFN PyObject *
psyco_inline_frame_left(le_frame_rec_t **word, long paused, long level,
                        long place)
{
    le_frame_rec_t *r = *word;
    frame_level_t *lv;
    PyObject *gen;
    if (r == NULL || (lv = &r->level[level])->frame == NULL)
        return NULL;
    gen = lv->coro;
    lv->coro = NULL;
    if (gen != NULL && !paused) {
        /* its body returned or raised: closed as gen_send_ex closes it */
        coro_finish(gen);
        gen = NULL;
    }
    if (place >= 0 && lv->frame->f_trace == NULL)
        le_frame_set_lasti(le_frame_of(lv->frame), le_lasti_of((int)place));
    level_drop(lv);
    return gen;
}

/* The generator CPython would have of a generator's body inlined in its
   consumer's loop (psyfunc.c:psyco_gen_inline_next), made around its frame
   object 'f' as coro_realise makes a coroutine, running, so that the frame
   is its frame. Only while the body makes a call that may run Python:
   the code leaving the body then asks for it (psyco_inline_frame_left),
   and at the yield goes on with it. Its names are its code's where the
   function isn't known. */
static void
inline_gen_realise(stack_frame_info_t **slot, long entry, PyFrameObject *f)
{
    frame_level_t *lv =
        level_find_slot((slot), finfo_level(*slot, (int)entry));
    PyObject *gen, *t, *v, *tb;
    if (lv == NULL || lv->frame != f || lv->coro != NULL ||
        (entry == 0 && (*slot)->own_lasti < 0))
        return;
    PyErr_Fetch(&t, &v, &tb);
    Py_INCREF(f);
    Py_CLEAR(f->f_back); /* found by f_back's getter while it runs */
    gen = le_gen_of_frame(f, record_function(slot, entry));
    if (gen == NULL)
        PyErr_Clear();
    else {
        coro_set_running(gen, 1);
        lv->coro = gen;
    }
    PyErr_Restore(t, v, tb);
}

#if !LE_HAS_INTERPRETER_FRAME
/* the blocks of a frame of code 'co' paused at its yield at 'pos': the
   loops around it (SETUP_LOOP), each over the iterators of the for loops
   around it. No others: no try or with is around a yield
   (mergepoints.c:inlinable_generator). */
static int
yield_blocks(PyCodeObject *co, int pos, PyTryBlock *blocks)
{
    le_code_t c = le_code(co);
    int at, q, n = 0;
    for (at = 0; at < pos;) {
        le_instr_t in = le_instr(c, at);
        if (in.op == SETUP_LOOP && in.target > pos && n < CO_MAXBLOCKS) {
            blocks[n].b_type = SETUP_LOOP;
            blocks[n].b_handler = le_lasti_of(in.target);
            blocks[n].b_level = 0;
            for (q = 0; q < at;) {
                le_instr_t it = le_instr(c, q);
                if (it.op == FOR_ITER && it.target > pos)
                    blocks[n].b_level++;
                q = it.next;
            }
            n++;
        }
        at = in.next;
    }
    return n;
}
#endif

/* The generator's frame 'f' paused at its yield at 'pos', as CPython
   leaves it, with the words of its body compiled into its consumer's
   loop: its locals, then the 'nstack' stack items under the value
   yielded. They are borrowed: the code lets its own go. */
static void
gen_frame_fill(le_frame_t *f, int pos, int nstack, PyObject **words)
{
    PyCodeObject *co = le_frame_code(f);
    int nplus = le_code_nlocalsplus(co), k;
    for (k = 0; k < nplus; k++) {
        Py_XINCREF(words[k]);
        le_frame_word_set(f, k, words[k]);
    }
    for (k = 0; k < nstack; k++) {
        Py_XINCREF(words[nplus + k]);
        le_frame_word_put(f, nplus + k, words[nplus + k]);
    }
#if LE_HAS_INTERPRETER_FRAME
    if (f->frame_obj != NULL)
        Py_CLEAR(f->frame_obj->f_back);
    le_gen_frame_pause(f, le_lasti_of(pos), nstack);
#else
    {
        PyTryBlock blocks[CO_MAXBLOCKS];
        int n = yield_blocks(co, pos, blocks);
        Py_CLEAR(f->f_back);
#if !LE_HAS_FRAME_STATE
        f->f_executing = 0;
#endif
        le_gen_frame_pause(f, le_lasti_of(pos), nstack, n, blocks);
    }
#endif
}

DEFINEFN void
psyco_inline_gen_pause(PyObject *gen, long pos, long nstack, PyObject **words)
{
    coro_set_running(gen, 0);
    gen_frame_fill(le_record_frame((le_gen_record_t *)gen), (int)pos,
                   (int)nstack, words);
}

DEFINEFN PyObject *
psyco_inline_gen_new(PyObject *func, long pos, long nstack, PyObject **words)
{
    PyObject *gen = le_gen_new((PyFunctionObject *)func, 0);
    if (gen == NULL)
        return NULL;
    gen_frame_fill(le_record_frame((le_gen_record_t *)gen), (int)pos,
                   (int)nstack, words);
    return gen;
}

/* Level 'level''s frame object of the machine frame whose own slot is
   'own', of code 'co' in 'globals' and of the function 'func' where known,
   at 'lasti': the one asked for already, else one made now and held by
   the frame's record, in its frame_obj word 'word' (NULL: where its map
   says). A frameless run's own frame's record says it is 'root''s. A new
   reference, or NULL where the frame's word isn't found. */
static PyFrameObject *
keep_level(stack_frame_info_t **own, int level, le_frame_rec_t **word,
           PyObject *co, PyObject *globals, PyFunctionObject *func, int lasti,
           FrameRuntime *root)
{
    le_frame_rec_t *r;
    frame_level_t *lv;
    PyFrameObject *f;
    if (word == NULL && (word = slot_word(own)) == NULL)
        return NULL;
    r = *word;
    if (r != NULL && (r->base != slot_base(own) || r->taken))
        return NULL;
    if (r != NULL && r->level[level].frame != NULL) {
        lv = &r->level[level];
        if (lv->gen || lv->real || lv->resumed ||
            le_pyframe_code(lv->frame) != (PyCodeObject *)co)
            return NULL;
        f = lv->frame;
        Py_INCREF(f);
        le_frame_set_lasti(le_frame_of(f), le_lasti_of(lasti));
        return f;
    }
    if ((r = rec_make(word, slot_base(own), own)) == NULL)
        return NULL;
    f = psyco_build_pyframe((PyCodeObject *)co, globals, func);
    if (f == NULL)
        OUT_OF_MEMORY();
    le_frame_set_lasti(le_frame_of(f), le_lasti_of(lasti));
    /* running, as CPython's: frame.clear() refuses it */
    le_pyframe_set_executing(f, 1);
    if (root != NULL)
        r->root = root;
    level_set(&r->level[level], f); /* the record's reference */
    Py_INCREF(f);
    return f;
}

/* the function of code 'co' that 'map' of the call in 'slot' holds after
   its locals (frames.h:locals_map_s), else NULL; borrowed, as the frame
   that makes the call holds it */
static PyFunctionObject *
map_function(stack_frame_info_t **slot, struct locals_map_s *map,
             PyCodeObject *co)
{
    long *p;
    vinfo_t *vi;
    PyObject *o, *t, *val, *tb;
    int i;
    if (map == NULL || !map->func)
        return NULL;
    p = map->items;
    for (i = 0; i < map->nvalues; i++)
        vinfo_xdecref(lm_vinfo(&p, map->below), NULL);
    vi = lm_vinfo(&p, map->below);
    if (vi == NULL)
        return NULL;
    PyErr_Fetch(&t, &val, &tb);
    o = direct_xobj_vinfo(vi, (char *)slot - map->below);
    vinfo_decref(vi, NULL);
    if (o == NULL)
        PyErr_Clear();
    PyErr_Restore(t, val, tb);
    if (o == NULL)
        return NULL;
    Py_DECREF(o);
    if (!PyFunction_Check(o) ||
        ((PyFunctionObject *)o)->func_code != (PyObject *)co)
        return NULL;
    return (PyFunctionObject *)o;
}

/* the function of entry 'entry' of the record in 'slot' while its call
   runs, where it is known: the record's, or one the caller holds at run
   time (map_function); else NULL */
static PyFunctionObject *
record_function(stack_frame_info_t **slot, long entry)
{
    stack_frame_info_t *rec = *slot, *in;
    if (rec[entry].func != NULL)
        return rec[entry].func;
    if (entry == 0 && rec->nargs >= 0 && finfo_is_call(rec))
        /* a compiled callee: its caller's map, at the call */
        return rec->back_locals == NULL || rec->back_locals->retaddr != NULL
                   ? NULL
                   : map_function(slot, rec->back_locals, rec->co);
    /* an inlined frame, in the compiled call the innermost makes or in
       their own record (as slot_locals reads its locals) */
    in = rec + entry;
    if (finfo_level(rec, entry) <= 0 || in > finfo_last(rec) ||
        in->own_locals == NULL)
        return NULL;
    if (!finfo_is_call(rec) && rec->back_locals != NULL &&
        rec->back_locals->retaddr != NULL) {
        if (!slot_at_call(slot, rec->back_locals))
            return NULL;
    }
    return map_function(slot, in->own_locals, in->co);
}

/* the frame object of the frameless run 'fr''s own frame, at 'lasti',
   held by its record as keep_level says. A new reference. */
static PyFrameObject *
keep_root(FrameRuntime *fr, int lasti, le_frame_rec_t **word)
{
    return keep_level(fr->root, 0, word, (PyObject *)fr->psy_code,
                      fr->psy_globals, fr->func, lasti, fr);
}

static PyFrameObject *
linked_frame(int depth, PyObject *undo);

DEFINEFN PyFrameObject *
psyco_frameless_frame(FrameRuntime *fr)
{
    PyFrameObject *f;
    PyObject *t, *v, *tb;
    if (fr->root != &psyco_no_frames)
        return keep_root(fr, -1, NULL);
    /* not started: a frame of its own, linked to the run's caller, the
       frame out of the one a walk gives it */
    f = psyco_build_pyframe(fr->psy_code, fr->psy_globals, fr->func);
    if (f == NULL)
        OUT_OF_MEMORY();
    PyErr_Fetch(&t, &v, &tb);
    walk_check_skip++;
    f->f_back = linked_frame(1, NULL);
    walk_check_skip--;
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return f;
}

/* the frame object asked for of the frameless run 'fr''s own frame, if
   any */
static frame_level_t *
root_level(FrameRuntime *fr)
{
    frame_level_t *lv = level_find_slot((fr->root), 0);
    return lv != NULL && lv->rec->root == fr && !lv->real && !lv->resumed
               ? lv
               : NULL;
}

/* the function of the visited compiled frame 'v' where it is known, else
   NULL */
static PyFunctionObject *
visited_function(const visited_frame_t *v)
{
    if (v->run != NULL)
        return v->run->func;
    return record_function(v->slot, v->entry);
}

/* the frame object of the visited compiled frame 'v', held by its frame's
   record (keep_level) */
static PyFrameObject *
kept_frame(const visited_frame_t *v)
{
    stack_frame_info_t **slot = v->slot;
    stack_frame_info_t *rec;
    PyObject *co = v->code, *globals = v->globals;
    int entry = v->entry, lasti = v->lasti, level;
    if (v->run != NULL)
        return keep_root(v->run, lasti, NULL);
    rec = *slot;
    if (entry == 0 && rec->nargs >= 0 && rec->co == (PyCodeObject *)co) {
        /* a compiled callee */
        if (gen_frame_at(slot) != NULL)
            return gen_kept_frame(slot, lasti);
        return keep_level(psyco_next_stack_frame(slot), 0, NULL, co, globals,
                          record_function(slot, 0), lasti, NULL);
    }
    level = finfo_level(rec, entry);
    if (level > 0 && rec + entry <= finfo_last(rec) &&
        rec[entry].co == (PyCodeObject *)co) {
        /* an inlined frame, in the compiled call the innermost makes or in
           their own record: the slot of the frame they are inlined in is
           the one holding them */
        PyFrameObject *f =
            keep_level(slot, level, NULL, co, globals,
                       record_function(slot, entry), lasti, NULL);
        if (f != NULL && (((PyCodeObject *)co)->co_flags & CO_GENERATOR))
            inline_gen_realise(slot, entry, f);
        return f;
    }
    return NULL;
}

/* CPython's public constructors make the generator around a frame object,
   copying the frame object's own frame into the generator where the
   generator holds its frame: the frame object is then its frame object,
   which holds the reference given. The origin a coroutine records now is
   dropped: it stands for one made at a call where the origin depth was 0
   (psyfunc.c:psyco_coro_start). */
DEFINEFN PyObject *
le_gen_of_frame(PyFrameObject *f, PyFunctionObject *func)
{
#if LE_HAS_GEN_NEW_AROUND_FRAME
    int flags = le_pyframe_code(f)->co_flags;
    PyObject *name = func != NULL ? func->func_name : NULL;
    PyObject *qualname = func != NULL ? func->func_qualname : NULL;
    PyObject *gen;
#if LE_HAS_INTERPRETER_FRAME
    /* what the constructor checks: f->f_frame owned by f and not yet
       linked to it, and the frame it copies (f's own) linked to f; it reads
       f->f_frame only for the code, before pointing it at the copy. A
       frame compiled code runs is marked as the thread's
       (le_pyframe_set_executing): the coroutine's frame is marked so
       instead (coro_set_running). */
    le_frame_t *own = le_frame_of(f), unlinked;
    PyFrameObject *own_obj = own->frame_obj;
    char own_owner = own->owner;
    extra_assert(le_pyframe_owns(f));
    own->owner = FRAME_OWNED_BY_FRAME_OBJECT;
    memcpy(&unlinked, own, offsetof(le_frame_t, localsplus));
    unlinked.frame_obj = NULL;
    /* a collection as the constructor allocates visits f's words through
       f->f_frame: the copy has none */
#if LE_HAS_FRAME_STACKREFS
    unlinked.stackpointer = unlinked.localsplus;
#else
    unlinked.stacktop = 0;
#endif
    f->f_frame = &unlinked;
    own->frame_obj = f;
    Py_INCREF(f);
#endif
    if (flags & CO_COROUTINE)
        gen = PyCoro_New(f, name, qualname);
    else if (flags & CO_ASYNC_GENERATOR)
        gen = PyAsyncGen_New(f, name, qualname);
    else
        gen = PyGen_NewWithQualName(f, name, qualname);
#if LE_HAS_INTERPRETER_FRAME
    if (gen == NULL) {
        f->f_frame = own;
        own->frame_obj = own_obj;
        own->owner = own_owner;
        Py_DECREF(f);
    }
    else if (flags & CO_COROUTINE)
        Py_CLEAR(((PyCoroObject *)gen)->cr_origin_or_finalizer);
#else
    if (gen != NULL && (flags & CO_COROUTINE))
        Py_CLEAR(((PyCoroObject *)gen)->cr_origin);
#endif
    return gen;
#else
    /* not called: no body starts without it
       (mergepoints.c:psyco_is_startable_coroutine) */
    (void)func;
    Py_DECREF(f);
    PyErr_SetString(PyExc_SystemError,
                    "no generator can be made around a frame object");
    return NULL;
#endif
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

DEFINEFN PyObject *
le_gen_make(PyFunctionObject *func)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyGenObject *gen = PyObject_GC_NewVar(
        PyGenObject, le_gen_type(co), co->co_nlocalsplus + co->co_stacksize);
    if (gen == NULL)
        return NULL;
    le_gen_init_names(gen, func);
    gen->gi_exc_state.exc_value = NULL;
    gen->gi_exc_state.previous_item = NULL;
    gen->gi_frame_state = FRAME_CLEARED;
    return (PyObject *)gen;
}

DEFINEFN PyObject *
le_gen_new(PyFunctionObject *func, long start)
{
    PyObject *gen = le_gen_make(func);
    if (gen == NULL)
        return NULL;
    le_frame_init_gen(
        (le_frame_t *)((char *)gen + offsetof(PyGenObject, gi_iframe)), func,
        (int)start, FRAME_OWNED_BY_GENERATOR);
    ((PyGenObject *)gen)->gi_frame_state = FRAME_CREATED;
    PyObject_GC_Track(gen);
    return gen;
}
#else
DEFINEFN PyObject *
le_gen_new(PyFunctionObject *func, long start)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyFrameObject *f =
        le_pyframe_new_by_cpython(PyThreadState_GET(), co, func->func_globals);
    (void)start;
    if (f == NULL)
        return NULL;
    /* as CPython's call leaves a generator's frame: no caller until it
       runs */
    Py_CLEAR(f->f_back);
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    le_frame_set_builtins(f, func->func_builtins);
#endif
    return le_gen_of_frame(f, func);
}
#endif

/* whether CPython must make the generator of 'co' that a call on thread
   'ts' makes: a tool would see it, or a coroutine's origin is recorded or
   it is given to a wrapper */
static bool
face_refused(PyThreadState *ts, PyCodeObject *co)
{
    if (le_tracing_now(ts, co))
        return true;
    if (!(co->co_flags & CO_COROUTINE))
        return false;
    return ts->coroutine_origin_tracking_depth != 0
#if LE_HAS_COROUTINE_WRAPPER
           || ts->coroutine_wrapper != NULL
#endif
        ;
}

/* the face of 'func' whose first 'n' words are taken from 'words' (each a
   reference it takes) at code unit 'start', its cells made */
static PyObject *
face_fill(PyFunctionObject *func, long start, PyObject **words, int n)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    PyObject *gen = le_gen_new(func, start);
    le_frame_t *f;
    int i;
    if (gen == NULL) {
        for (i = 0; i < n; i++) Py_XDECREF(words[i]);
        return NULL;
    }
    f = le_record_frame((le_gen_record_t *)gen);
    for (i = 0; i < n; i++) le_frame_word_put(f, i, words[i]);
    if ((le_code_ncells(co) > 0 || le_code_nfrees(co) > 0) &&
        le_gen_record_start(gen, (PyObject *)func) < 0) {
        Py_DECREF(gen);
        return NULL;
    }
    return gen;
}

DEFINEFN PyObject *
le_face_new(PyObject *func, PyObject *args)
{
    PyFunctionObject *fn = (PyFunctionObject *)func;
    PyCodeObject *co = (PyCodeObject *)fn->func_code;
    PyThreadState *ts = PyThreadState_GET();
    int i, n = (int)PyTuple_GET_SIZE(args);
    PyObject *words[LE_FRAME_WORDS_MAX];
    bool takes_iter;
    long start;
    if (n != co->co_argcount || co->co_kwonlyargcount != 0 ||
        (co->co_flags & (CO_VARARGS | CO_VARKEYWORDS)) ||
        face_refused(ts, co) ||
        (start = le_gen_record_start_unit(co, &takes_iter)) < 0 || takes_iter)
        return le_function_tp_call()(func, args, NULL);
#if LE_HAS_INTERPRETER_FRAME
    /* the depth CPython tests as the call's frame starts */
    if (le_depth_test(ts))
        return NULL;
#endif
    for (i = 0; i < n; i++) {
        words[i] = PyTuple_GET_ITEM(args, i);
        Py_INCREF(words[i]);
    }
    return face_fill(fn, start, words, n);
}

#if LE_HAS_INTERPRETER_FRAME
DEFINEFN PyObject *
le_face_of_call(PyThreadState *ts, le_frame_t *f, PyObject *done, bool *made)
{
    PyCodeObject *co = le_frame_code(f);
    PyFunctionObject *func = le_frame_function(f);
    int i, n = le_code_nlocalsplus(co);
    PyObject *words[LE_FRAME_WORDS_MAX], *gen;
    bool takes_iter;
    long start;
    *made = false;
    if (func == NULL || n > LE_FRAME_WORDS_MAX || f->frame_obj != NULL ||
        le_frame_locals(f) != NULL || face_refused(ts, co) ||
        (start = le_gen_record_start_unit(co, &takes_iter)) < 0 || takes_iter)
        return NULL;
    *made = true;
    if (le_depth_test(ts))
        return le_frame_finish(ts, f, NULL, done);
    for (i = 0; i < n; i++) words[i] = le_frame_word_take(f, i);
    gen = face_fill(func, start, words, n);
    return le_frame_finish(ts, f, gen, done);
}
#endif

/* a realised coroutine runs (psyco_coros_realise) or not, as gen_send_ex
   marks it: on a frame with no state its own flag says so, and its frame
   has no stack top while it runs */
static void
coro_set_running(PyObject *coro, int on)
{
#if LE_HAS_INTERPRETER_FRAME
    /* off, it has paused or ended, which set its state */
    if (on)
        ((PyGenObject *)coro)->gi_frame_state = FRAME_EXECUTING;
#elif LE_HAS_FRAME_STATE
    (void)coro;
    (void)on;
#else
    ((PyGenObject *)coro)->gi_running = (char)on;
    if (on)
        ((PyGenObject *)coro)->gi_frame->f_stacktop = NULL;
#endif
}

/* the body of a realised coroutine has returned or raised: as gen_send_ex
   leaves it, closed, with no frame; the table's reference goes */
static void
coro_finish(PyObject *coro)
{
    PyGenObject *gen = (PyGenObject *)coro;
#if LE_HAS_INTERPRETER_FRAME
    le_gen_frame_give_back(gen);
#else
    PyFrameObject *f = gen->gi_frame;
    coro_set_running(coro, 0);
    if (f != NULL) {
        f->f_gen = NULL;
        gen->gi_frame = NULL;
        Py_DECREF(f);
    }
#endif
    Py_DECREF(coro);
}

/* the bodies ceval goes on with as their coroutines, while it runs them
   (psyco_resume_run_coro), by the slot of their compiled call: the call's
   record stays on the stack, and its coroutine is that one */
struct coro_run_s {
    stack_frame_info_t **slot;
    PyObject *coro;
    struct coro_run_s *next;
};
static struct coro_run_s *coro_runs = NULL;

/* The coroutine of the body whose call's record is in 'slot' (its
   record's coro_func set), made as CPython made it at the call, around the
   call's frame object, and running: the same object each time. Borrowed;
   NULL if it can't be made. */
static PyObject *
coro_realise(stack_frame_info_t **slot)
{
    stack_frame_info_t *rec = *slot;
    PyFunctionObject *func = rec->coro_func;
    frame_level_t *lv = level_find_slot((psyco_next_stack_frame(slot)), 0);
    visited_frame_t callee = {NULL, NULL, NULL, NULL, slot, 0, NULL, -1};
    PyFrameObject *f;
    PyObject *coro;
    struct coro_run_s *r;
    for (r = coro_runs; r != NULL; r = r->next)
        if (r->slot == slot)
            return r->coro;
    if (lv != NULL && lv->coro != NULL)
        return lv->coro;
    callee.code = (PyObject *)rec->co;
    callee.globals = func->func_globals;
    f = kept_frame(&callee);
    if (f == NULL)
        return NULL;
    lv = level_find_slot((psyco_next_stack_frame(slot)), 0);
    if (lv == NULL || lv->frame != f || lv->gen) {
        Py_DECREF(f);
        return NULL;
    }
    Py_CLEAR(
        f->f_back); /* a running frame's caller is found by f_back's getter */
    coro = le_gen_of_frame(f, func);
    if (coro == NULL) {
        PyErr_Clear();
        return NULL;
    }
    coro_set_running(coro, 1);
    lv->coro = coro;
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
    le_thread_state *lts;
    run_entry_t e;
    bool found;
    PyObject *t, *v, *tb;
    if (realising)
        return;
    realising = 1;
    PyErr_Fetch(&t, &v, &tb);
    FOR_EACH_RUN(lts, e, found)
    {
        stack_frame_info_t **f1;
        if (e.fr->resumed)
            continue;
        for (f1 = e.fr->root; f1 != NULL; f1 = run_slot_next(f1)) {
            stack_frame_info_t *rec = slot_record(f1);
            if (rec != NULL && rec->coro_func != NULL && rec->nargs >= 0)
                coro_realise(f1);
        }
    }
    PyErr_Restore(t, v, tb);
    realising = 0;
}

static PyFrameObject *
level_caller(frame_level_t *lv);

/* what level 'lv''s frame object ends with as its frame ends at 'place'
   (bytes, or -1), as CPython's frame takes ownership of its object as it
   is cleared: the locals, from the call its machine frame is in, linked to its
   caller if it outlives the frame, no longer running; or, a real frame's, the
   locals if anything but its frame and the record holds it. The record's
   reference is let go, or, for one that doesn't outlive the frame, returned,
   to go after the frame's locals. */
static PyFrameObject *
level_end(frame_level_t *lv, long place)
{
    int outlives;
    PyFrameObject *f = lv->frame;
    PyObject *coro = lv->coro, **keep = lv->keep;
    int nkeep = lv->nkeep, i, real = lv->real, gen = lv->gen;
    int resumed = lv->resumed, suspended = lv->suspended;
    lv->coro = NULL;
    lv->keep = NULL;
    lv->nkeep = 0;
    if (real) {
        if (Py_REFCNT(f) > 2 && !resumed)
            locals_from_base(f, lv->rec->base, lv->level);
    }
    else if (!gen && !suspended) {
        if (Py_REFCNT(f) > 1) {
            if (!resumed)
                locals_from_base(f, lv->rec->base, lv->level);
            if (f->f_back == NULL && lv->level == 0 &&
                !(LE_HAS_FINISHED_GENERATOR_UNLINKED &&
                  (le_pyframe_code(f)->co_flags &
                   (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)))) {
                /* it outlives its call: linked to its caller, as
                   CPython's is; where CPython leaves an ended generator's
                   without one, so is this */
                f->f_back = level_caller(lv);
                PyErr_Clear();
            }
        }
        /* left at the return it took, as ceval leaves it */
        if (place >= 0 && !resumed && f->f_trace == NULL)
            le_frame_set_lasti(le_frame_of(f), le_lasti_of((int)place));
    }
    f = level_take(lv);
    if (!real && !gen && !suspended)
        le_pyframe_set_executing(f, 0);
    if (keep != NULL) {
        psyco_frames_written--;
        for (i = 0; i < nkeep; i++) Py_XDECREF(keep[i]);
        PyMem_Free(keep);
    }
    if (coro != NULL)
        coro_finish(coro);
    outlives = Py_REFCNT(f) > 1 || real || gen || suspended;
    if (!outlives)
        return f;
    Py_DECREF(f);
    return NULL;
}

DEFINEFN void
le_frame_take_ownership(le_frame_rec_t **word, long place)
{
    le_frame_rec_t *r = *word;
    PyObject *t, *v, *tb;
    int k;
    if (r == NULL)
        return;
    PyErr_Fetch(&t, &v, &tb);
    rec_unlist(r);
    for (k = LE_INLINE_DEPTH; k >= 0; k--)
        if (r->level[k].frame != NULL)
            r->left[k] = level_end(&r->level[k], k == 0 ? place : -1);
    PyErr_Restore(t, v, tb);
}

DEFINEFN void
le_frame_release(le_frame_rec_t **word)
{
    le_frame_rec_t *r = *word;
    PyFrameObject *left[LE_INLINE_DEPTH + 1];
    PyObject *t, *v, *tb;
    int k;
    if (r == NULL)
        return;
    memcpy(left, r->left, sizeof left);
    rec_free(word);
    PyErr_Fetch(&t, &v, &tb);
    for (k = LE_INLINE_DEPTH; k >= 0; k--) Py_XDECREF(left[k]);
    PyErr_Restore(t, v, tb);
}

static stack_frame_info_t **
innermost_slot(FrameRuntime **run);

/* the frame object asked for of the innermost compiled frame, or the
   frame inlined in it, if it is of code 'co' (borrowed), else NULL */
static PyFrameObject *
innermost_kept(PyCodeObject *co)
{
    FrameRuntime *run;
    PyFrameObject *g;
    stack_frame_info_t **slot;
    frame_level_t *lv;
    slot = innermost_slot(&run);
    /* the frame inlined in it, until its code leaves it */
    if ((lv = inline_level_at(slot, run, co)) != NULL)
        return lv->frame;
    if (slot == NULL) {
        /* a frameless run's own frame, if asked for */
        lv = run == NULL || !run_frameless(run) || run->resumed ||
                     run->psy_code != co
                 ? NULL
                 : root_level(run);
        return lv == NULL ? NULL : lv->frame;
    }
    /* a generator's frame stands for its body's call from the start */
    if (gen_frame_at(slot) != NULL && (*slot)->co == co &&
        (g = gen_kept_frame(slot, -1)) != NULL)
        Py_DECREF(g); /* the record holds it */
    lv = level_at(slot, co);
    return lv == NULL ? NULL : lv->frame;
}

/* the own slot of a generator's body on its segment, resumed from C (a
   glue with no run, which walks skip), if it is the innermost compiled
   frame, in a C call, and its frame_obj word is 'word'; else NULL */
static stack_frame_info_t **
seg_body_own(le_frame_rec_t **word)
{
    le_thread_state *t = le_thread_state_get();
    run_entry_t e;
    le_call_record_t *r;
    stack_frame_info_t **own;
    code_t *ret;
    if (!entry_at(t->entry, le_thread_walk_from(t), &e) || e.fr != NULL ||
        e.call == NULL)
        return NULL;
    ret = le_handoff_original((code_t **)e.call);
    if ((r = psyco_call_record_at(ret)) == NULL || r->locals == NULL ||
        r->locals->retaddr != ret || r->locals->word < 0)
        return NULL;
    own = (stack_frame_info_t **)(e.call[1] + (r->inlined != NULL
                                                   ? r->inlined->ret_below
                                                   : r->locals->ret_below));
    if (le_gen_seg_at(own) == NULL ||
        (le_frame_rec_t **)((char *)own - r->locals->below +
                            r->locals->word) != word)
        return NULL;
    return own;
}

/* the frame object of the innermost compiled frame, a compiled callee, a
   frameless run's own frame or a body on its segment resumed from C
   (seg_body_own), of code 'co' in 'globals', made now and
   held until the frame ends by its record, in its frame_obj word 'word'
   if given (a new reference); else NULL */
static PyFrameObject *
innermost_view(PyCodeObject *co, PyObject *globals, le_frame_rec_t **word)
{
    FrameRuntime *run;
    stack_frame_info_t **slot, *rec, **own;
    if ((own = seg_body_own(word)) != NULL)
        return keep_level(own, 0, word, (PyObject *)co, globals, NULL, -1,
                          NULL);
    slot = innermost_slot(&run);
    if (slot == NULL)
        return run != NULL && run_frameless(run) && !run->resumed &&
                       run->psy_code == co
                   ? keep_root(run, -1, word)
                   : NULL;
    rec = *slot;
    if (rec->nargs < 0 || rec->co != co)
        return NULL;
    if (gen_frame_at(slot) != NULL)
        return gen_kept_frame(slot, -1);
    return keep_level(psyco_next_stack_frame(slot), 0, word, (PyObject *)co,
                      globals, record_function(slot, 0), -1, NULL);
}

DEFINEFN PyFrameObject *
psyco_inline_frame_kept(PyCodeObject *co, PyObject *globals)
{
    FrameRuntime *run;
    stack_frame_info_t **slot = innermost_slot(&run);
    stack_frame_info_t **own = innermost_own(slot, run), *rec;
    PyFrameObject *f;
    int level;
    if (own == NULL || (rec = slot_record(own)) == NULL ||
        finfo_is_call(rec) || (level = finfo_level(rec, 0)) <= 0 ||
        rec->co != co)
        return NULL;
    f = keep_level(own, level, NULL, (PyObject *)co, globals,
                   record_function(own, 0), -1, NULL);
    if (f != NULL && (co->co_flags & CO_GENERATOR))
        inline_gen_realise(own, 0, f);
    return f;
}

/* the function of the innermost compiled frame, if it is of code 'co'
   (any if NULL) and LeJIT knows it; a real frame's only if 'real'
   (borrowed), else NULL */
static PyFunctionObject *
innermost_function(PyCodeObject *co, bool real)
{
    FrameRuntime *run;
    stack_frame_info_t **slot = innermost_slot(&run);
    if (slot != NULL)
        return co == NULL || (*slot)->co == co ? record_function(slot, 0)
                                               : NULL;
    if (run == NULL || (co != NULL && run->psy_code != co))
        return NULL;
    if (run->frame == NULL)
        return run->func;
    return real ? le_frame_function(run->frame) : NULL;
}

DEFINEFN
PyFunctionObject *
psyco_innermost_function(PyCodeObject *co)
{
    return innermost_function(co, true);
}

/* A frame object for a frame pvisitframes visits: a real frame, or a new
   emulated frame for a compiled one. New reference. */
static PyFrameObject *
emulate_frame(const visited_frame_t *v)
{
    if (v->frame != NULL) {
        /* a real Python frame, or the one whose code LeCode_Run runs */
        PyFrameObject *o = visited_object(v);
        if (o == NULL)
            return NULL;
        psyco_frame_stands(o);
        Py_INCREF(o);
        return o;
    }
    else {
        /* a Psyco frame: emulate it */
        PyObject *co = v->code;
        PyObject *globals = v->globals;
        PyFrameObject *result;
        int lasti = v->lasti;
        extra_assert(co != NULL);
        extra_assert(globals != NULL);
        if ((result = kept_frame(v)) != NULL)
            return result;
        result = psyco_build_pyframe((PyCodeObject *)co, globals,
                                     visited_function(v));
        if (result == NULL)
            OUT_OF_MEMORY();
        le_frame_set_lasti(le_frame_of(result), le_lasti_of(lasti));
        if (((PyCodeObject *)co)->co_stacksize >= NOTE_WORDS) {
            le_pyframe_stack(result)[NOTE_KIND] = LOCALS_NOTE;
            le_pyframe_stack(result)[NOTE_KEY] = (PyObject *)visited_key(v);
        }
        else {
            int own;
            stack_frame_info_t **slot = visited_locals_slot(v, &own);
            if (slot != NULL &&
                slot_locals(slot, (PyCodeObject *)co,
                            le_frame_args(le_frame_of(result)), own))
                le_frame_words_own(le_frame_of(result),
                                   n_locals_plus((PyCodeObject *)co));
        }
        return result;
    }
}

struct sfitmp_s {
    stack_frame_info_t **fi;
    struct sfitmp_s *next;
};

/* The compiled frames now running interpreted (psyco_resume_run): each is
   the first entry of the record in a stack slot, which pvisitframes skips,
   since the real frame stands for it. Slots are stack addresses, so the
   list can mix threads. */
struct hidden_s {
    stack_frame_info_t **slot;
    struct hidden_s *next;
};
static struct hidden_s *hidden_frames = NULL;

static bool
is_hidden(stack_frame_info_t **slot)
{
    struct hidden_s *h;
    for (h = hidden_frames; h != NULL; h = h->next)
        if (h->slot == slot)
            return true;
    return false;
}

/* the next frame out of 'f', whose frame object is '*fo' or NULL if it
   has none, as le_frame_object_back gives it, without making a frame
   object: the one its object was linked to, else its caller Python sees */
static void
walk_back(le_frame_t **f, PyFrameObject **fo)
{
    PyFrameObject *o = *fo != NULL ? *fo : le_frame_object_made(*f);
    le_frame_t *p;
    if (o != NULL && o->f_back != NULL) {
        *fo = o->f_back;
        *f = le_frame_of(*fo);
        return;
    }
    p = le_frame_back(o != NULL ? le_frame_of(o) : *f);
    while (p != NULL && !le_frame_complete(p)) p = le_frame_back(p);
    *f = p;
    *fo = p != NULL ? le_frame_object_made(p) : NULL;
}

/* A chain's step (eval_hook.c:le_gen_chain_send_status) runs one level,
   from C or by a direct call from compiled code (psyfunc.c:gen_send), its
   word tagged with the chain's top: the levels between,
   which it skips, are as CPython has them while their yield froms' sends
   run. Each is marked so as a walk passes it: running, at its send, its
   caller the level above (the top's the run's caller). The step puts
   them back as it ends (psyco_gen_chain_unmark). */
typedef struct {
    PyGenObject *gen;
    PyObject *top;
    /* marked: as a walk left it, its own state kept below; held: put back
       after a run with a frame made for it, a reference kept, so that the
       step's end makes it its generator */
    bool marked, held;
#if LE_HAS_INTERPRETER_FRAME
    _Py_CODEUNIT *place;
    int8_t state;
#else
    int lasti, running;
#endif
} chain_mark_t;
static chain_mark_t *chain_marks;
static int chain_marks_room;
DEFINEVAR int psyco_gen_chain_marks = 0;

#if LE_HAS_INTERPRETER_FRAME
#define CHAIN_FRAME(g) ((le_frame_t *)((char *)(g) + LE_GEN_FRAME_OFS))
/* the place of a frame paused at a yield from's yield while the send
   before it runs, as CPython gives it */
static int
chain_send_lasti(le_frame_t *f)
{
    PyCodeObject *co = le_frame_code(f);
    le_code_t c = le_code(co);
    int yield = (int)((char *)LE_FRAME_PLACE(f) - (char *)_PyCode_CODE(co)) -
                LE_HAS_FRAME_INSTR_PTR * LE_UNIT;
    int pos, send = -1;
    for (pos = 0; pos < yield && pos < c.size; pos = le_instr(c, pos).next)
        if (le_instr(c, pos).op == SEND)
            send = pos;
    return send < 0 ? le_frame_lasti(f)
                    : le_lasti_of(psyco_call_lasti(co, send));
}
#else
#define CHAIN_FRAME(g) ((g)->gi_frame)
#endif

static void
chain_mark(PyGenObject *g, PyObject *top, le_frame_t *back)
{
    le_frame_t *f = CHAIN_FRAME(g);
    chain_mark_t *m;
    int i;
    for (i = 0; i < psyco_gen_chain_marks; i++)
        if (chain_marks[i].gen == g)
            break;
    if (i < psyco_gen_chain_marks) {
        m = &chain_marks[i];
        if (m->marked)
            return;
    }
    else {
        if (psyco_gen_chain_marks == chain_marks_room) {
            int room = chain_marks_room * 2 + 16;
            chain_mark_t *more =
                PyMem_Realloc(chain_marks, room * sizeof(chain_mark_t));
            if (more == NULL)
                OUT_OF_MEMORY();
            chain_marks = more;
            chain_marks_room = room;
        }
        m = &chain_marks[psyco_gen_chain_marks++];
        m->gen = g;
        m->top = top;
        m->held = false;
    }
    m->marked = true;
#if LE_HAS_INTERPRETER_FRAME
    m->place = LE_FRAME_PLACE(f);
    m->state = g->gi_frame_state;
    le_frame_set_lasti(f, chain_send_lasti(f));
    g->gi_frame_state = FRAME_EXECUTING;
    f->previous = back;
#else
    /* the YIELD_FROM itself, as ceval runs it */
    m->lasti = f->f_lasti;
    m->running = le_pyframe_mark_running(f);
    f->f_lasti += LE_HAS_LASTI_IN_INSTRUCTIONS ? 1 : LE_UNIT;
    Py_XINCREF(back);
    f->f_back = back;
#endif
}

/* whether a frame object was made for the level 'g' that outlives a run:
   a generator's, if it hasn't ended */
static bool
chain_frame_made(PyGenObject *g)
{
#if LE_HAS_INTERPRETER_FRAME
    return CHAIN_FRAME(g)->frame_obj != NULL;
#else
    return g->gi_frame != NULL && Py_REFCNT(g->gi_frame) > 1;
#endif
}

DEFINEFN void
psyco_gen_chain_unmark(PyObject *top, int escape)
{
    PyGenObject *released[LE_GEN_CHAIN_MAX + 1];
    int i, n = 0, nreleased = 0;
    /* all put back first: on 3.7-3.10 a marked level's frame holds the
       frame of the level above */
    for (i = 0; i < psyco_gen_chain_marks; i++) {
        chain_mark_t *m = &chain_marks[i];
        le_frame_t *f;
        if (m->top != top || !m->marked)
            continue;
        f = CHAIN_FRAME(le_gen_level(m->gen));
#if LE_HAS_INTERPRETER_FRAME
        LE_FRAME_PLACE(f) = m->place;
        le_gen_level(m->gen)->gi_frame_state = m->state;
        f->previous = NULL;
#else
        f->f_lasti = m->lasti;
        le_pyframe_unmark_running(f, m->running);
        Py_CLEAR(f->f_back);
#endif
        m->marked = false;
    }
    for (i = 0; i < psyco_gen_chain_marks; i++) {
        chain_mark_t *m = &chain_marks[i];
        PyGenObject *g = m->gen;
        PyObject *gen;
        if (m->top != top) {
            chain_marks[n++] = *m;
            continue;
        }
        if (chain_frame_made(g) && !escape) {
            /* kept until the step ends: it may run, end and be dropped
               before then */
            if (!m->held)
                Py_INCREF(g);
            m->held = true;
            chain_marks[n++] = *m;
            continue;
        }
        if (chain_frame_made(g)) {
            /* a frame made for it: it becomes its generator, as a record
               does at a pause with one */
            gen = le_gen_record_real((PyObject *)g);
            if (gen == NULL)
                PyErr_Clear();
            Py_XDECREF(gen);
        }
        if (m->held)
            released[nreleased++] = g;
    }
    psyco_gen_chain_marks = n;
    /* once the list is whole: a level that ended is freed here */
    while (nreleased > 0) Py_DECREF(released[--nreleased]);
}

/* the skipped levels above the level whose frame 'f' a chain's step runs,
   marked, visited innermost first; the callback's result, or NULL */
static PyObject *
visit_skipped(le_frame_t *f,
              PyObject *(*callback)(const visited_frame_t *, void *),
              void *data)
{
    PyGenObject *g, *lv[LE_GEN_CHAIN_MAX + 1], *c;
    PyObject *result = NULL;
    uintptr_t w;
    int n = 0, i;
    if (!le_frame_is_gen(f))
        return NULL;
    g = le_frame_gen(f);
    w = (uintptr_t)g->gi_weakreflist;
    if (Py_TYPE(g) != &le_gen_record_type || !(w & LE_GEN_CHAIN_TOP))
        return NULL;
    for (c = (PyGenObject *)(w & ~(uintptr_t)LE_GEN_CHAIN_TOP); c != g;
         c = (PyGenObject *)c->gi_weakreflist) {
        if (c == NULL || ((uintptr_t)c & LE_GEN_CHAIN_TOP) ||
            Py_TYPE(c) != &le_gen_record_type ||
            le_gen_record_face((PyObject *)c) != NULL || n == LE_GEN_CHAIN_MAX)
            return NULL;
        lv[n++] = c;
    }
    for (i = 0; i < n; i++)
        chain_mark(lv[i], (PyObject *)lv[0],
                   i == 0 ? le_frame_back(f) : CHAIN_FRAME(lv[i - 1]));
    while (result == NULL && n-- > 0) {
        le_frame_t *lf = CHAIN_FRAME(lv[n]);
        visited_frame_t real = {NULL, NULL, lf,   le_frame_object_made(lf),
                                NULL, 0,    NULL, -1};
        result = callback(&real, data);
    }
    return result;
}

/* the run 'fstart''s compiled frames, innermost first, then its own: the
   real frame 'f' (with frame object 'fo') or a frameless run's. The
   callback's result, or NULL; *returning: its own frame is clearing its
   locals on the way out (ABOUT_TO_RETURN), and was skipped. */
static PyObject *
visit_run(FrameRuntime *fstart, le_frame_t *f, PyFrameObject *fo,
          PyObject *(*callback)(const visited_frame_t *, void *), void *data,
          bool *returning)
{
    PyObject *result = NULL;
    struct sfitmp_s *revlist;
    struct sfitmp_s *p;
    visited_frame_t v;
    PyObject *g;
    stack_frame_info_t **f1, **next;
    stack_frame_info_t *fdata;
    stack_frame_info_t *flimit;
    int lasti = -1; /* the place of the frame visited next */

    /* Enumerate the frames and store them in a last-in first-out linked
       list. The end is marked by a pointer with an odd integer value
       (real pointers cannot be odd at all because they are aligned
       anyway). */
    revlist = NULL;
    for (f1 = fstart->root;; f1 = next) {
        if (slot_record(f1) != NULL) {
            p = (struct sfitmp_s *)PyMem_MALLOC(sizeof(struct sfitmp_s));
            if (p == NULL)
                OUT_OF_MEMORY();
            p->fi = f1;
            p->next = revlist;
            revlist = p;
        }
        if ((next = run_slot_next(f1)) == NULL)
            break;
    }
    /* the innermost frame's place, if it noted one */
    *returning = FINFO_IS_RETURNING((long)*f1);
    if (slot_record(f1) != NULL)
        lasti = (*f1)->own_lasti;
    else if (slot_note_map(f1) != NULL)
        lasti = slot_note_map(f1)->lasti;

    /* now actually visit them in the correct order */
    while (revlist) {
        bool skip = *returning;
        p = revlist;
        /* a compiled frame is visited as its code, globals, slot, entry
           and place */
        if (result == NULL) {
            v.slot = p->fi;
            v.entry = 0;
            v.run = NULL;
            fdata = *p->fi;
            flimit = finfo_last(fdata);
            if (skip || (hidden_frames != NULL && is_hidden(p->fi))) {
                *returning = false;
                lasti = fdata->back_lasti;
                if (fdata == flimit)
                    goto next_record;
                fdata++, v.entry++;
            }
            while (1) {
                le_frame_t *gf = fdata == *p->fi ? gen_frame_at(p->fi) : NULL;
                g = fdata->globals;
                if (g == NULL)
                    g = gf != NULL ? le_frame_globals(gf)
                                   : fstart->psy_globals;
                v.code = (PyObject *)fdata->co;
                v.globals = g;
                v.frame = NULL;
                v.object = NULL;
                v.lasti = lasti;
                lasti = fdata->back_lasti;
                result = callback(&v, data);
                /* a chain's innermost run by a direct call: the levels it
                   skips, then its caller */
                if (result == NULL && gf != NULL)
                    result = visit_skipped(gf, callback, data);
                if (result != NULL)
                    break;
                if (fdata == flimit)
                    break;
                fdata++, v.entry++;
            }
        }
    next_record:
        revlist = p->next;
        PyMem_FREE(p);
    }
    if (result != NULL || *returning)
        return result;

    /* the run's own frame, visited as its code, globals, frame and place:
       a real frame's, or a frameless run's as the run */
    v.code = (PyObject *)fstart->psy_code;
    v.globals = fstart->psy_globals;
    v.frame = f;
    v.object = fo;
    v.slot = NULL;
    v.entry = 0;
    v.run = f == NULL ? fstart : NULL;
    v.lasti = lasti;
    result = callback(&v, data);
    if (result == NULL && f != NULL)
        result = visit_skipped(f, callback, data);
    return result;
}

#if ALL_CHECKS
/* the old walk's frames' code objects, against the new walk's */
typedef struct {
    PyObject *codes[512];
    int n;
} walk_seen_t;

static PyObject *
walk_check_visit(const visited_frame_t *v, void *data)
{
    walk_seen_t *w = data;
    if (w->n < 512)
        w->codes[w->n] = v->code != NULL ? v->code
                         : v->frame != NULL
                             ? (PyObject *)le_frame_code(v->frame)
                             : NULL;
    w->n++;
    return NULL;
}

static PyObject *
pvisitframes_old(PyObject *(*callback)(const visited_frame_t *, void *),
                 void *data);

static void
walk_check(void)
{
    static int checking = 0;
    walk_seen_t old;
    le_walk_t w;
    int i = 0;
    bool more;
    if (checking || getenv("LEJIT_NO_WALK_CHECK") != NULL)
        return;
    if (walk_check_skip)
        return;
    /* compiling: the stubs leave current_frame 0 */
    if (le_thread_state_get()->current_frame == 0 &&
        le_thread_state_get()->entry != 0)
        return;
    checking = 1;
    old.n = 0;
    pvisitframes_old(walk_check_visit, &old);
    for (more = le_walk_first(&w, PyThreadState_GET(), le_thread_state_get());
         more; more = le_walk_next(&w), i++) {
        PyObject *co = w.rec != NULL
                           ? (PyObject *)le_record_code(w.rec, w.level)
                           : (PyObject *)le_frame_code(w.frame);
        if (i >= 512 && old.n > 512)
            break;
        if (i >= old.n || old.codes[i] != co)
            break;
    }
    if (old.n > 512 ? i < 512 : (more || i != old.n)) {
        int k;
        fprintf(
            stderr,
            "walk check: old %d frames, new differs at %d; cf %p stub %p\n",
            old.n, i, (void *)le_thread_state_get()->current_frame,
            (void *)le_handoff_stub);
        {
            le_thread_state *t = le_thread_state_get();
            fprintf(stderr, "  entry %lx released %lx %lx %lx\n",
                    (long)t->entry, (long)t->released_call[0],
                    (long)t->released_call[1], (long)t->released_call[2]);
        }
        for (k = 0; k < old.n && k < 512; k++)
            fprintf(
                stderr, "  old %d %s\n", k,
                old.codes[k] != NULL
                    ? PyUnicode_AsUTF8(((PyCodeObject *)old.codes[k])->co_name)
                    : "?");
        walk_debug = 1;
        for (k = 0, more = le_walk_first(&w, PyThreadState_GET(),
                                         le_thread_state_get());
             more; more = le_walk_next(&w), k++) {
            PyCodeObject *co = w.rec != NULL ? le_record_code(w.rec, w.level)
                                             : le_frame_code(w.frame);
            fprintf(stderr,
                    "  new %d %s%s%s slot %p [%p] base %p lv %d/%d f %p\n", k,
                    co != NULL ? PyUnicode_AsUTF8(co->co_name) : "?",
                    w.rec != NULL ? " compiled" : "",
                    w.glue != NULL ? " own" : "", (void *)w.slot,
                    w.slot ? (void *)*w.slot : NULL, (void *)w.base, w.level,
                    w.rec ? w.rec->count : 0, (void *)w.frame);
            if (k > 600)
                break;
        }
        psyco_fatal_msg("the new walk differs");
    }
    checking = 0;
}
#endif

static PyObject *
pvisitframes(PyObject *(*callback)(const visited_frame_t *, void *),
             void *data)
{
#if ALL_CHECKS
    walk_check();
#endif
    return pvisitframes_old(callback, data);
}

static PyObject *
pvisitframes_old(PyObject *(*callback)(const visited_frame_t *, void *),
                 void *data)
{
    /* Whenever we run Psyco-produced machine code, we mark the current
       Python frame as the starting point of a chained list of Psyco
       frames. The machine code will update this chained list so that
       psyco_next_stack_frame() can be used to visit the list from
       the outermost to the innermost frames. Note that the list does
       not contain the first Psyco frame, the one directly run by a
       call to psyco_processor_run(). This still gives the expected
       result, because psyco_processor_run() is only called on a real
       Python frame (eval_hook.c:LeCode_Run), which replaces the missing
       Psyco frame, or for a frameless run (eval_hook.c:le_run_frameless),
       whose own frame is visited in its place. */

    PyObject *result = NULL;
    FrameRuntime *fstart;
    /* the next run out, as the runs nest */
    FrameRuntime *run = runs_first();
    le_frame_t *f = le_frame_current(PyThreadState_Get());
    /* f's frame object, or NULL if it has none: none is made for a frame
       the walk only passes */
    PyFrameObject *fo = NULL;
    bool linked = false; /* the previous frame was emulated, so the compiled
                            frames up to this one are already in the chain
                            (linked_frame) */
    bool returning;
    le_recursion_suspend();
    f = complete_frame(f);
    if (f != NULL)
        fo = le_frame_object_made(f);
    /* each frame's caller is as frame.f_back gives it: an emulated frame
       made current (le_warn) is linked to the next only by f_back */
    for (;;) {
        /* the frameless runs entered while f was current, innermost
           first, are inside it */
        if (!linked)
            for (fstart = frameless_at(run, f); fstart != NULL;
                 fstart = frameless_next(fstart)) {
                run = run_next(fstart);
                if (fstart->resumed)
                    continue;
                result =
                    visit_run(fstart, NULL, NULL, callback, data, &returning);
                if (result != NULL)
                    goto done;
            }
        if (f == NULL)
            break;
        /* is this Python frame the starting point of a chained
           list of Psyco frames ? */
        fstart = NULL;
        if (!linked) {
            fstart = run != NULL && run->frame == f ? run
                                                    : psyco_frame_start_get(f);
            if (fstart != NULL)
                run = run_next(fstart);
        }
        linked = fo != NULL &&
                 (!le_frame_is_executing(fo) || live_level(fo) != NULL);
        if (fstart != NULL && !fstart->resumed) {
            result = visit_run(fstart, f, fo, callback, data, &returning);
            if (result == NULL && returning) {
                walk_back(&f, &fo);
                continue;
            }
        }
        else {
            /* a real unshadowed Python frame */
            visited_frame_t real = {NULL, NULL, f, fo, NULL, 0, NULL, -1};
            result = callback(&real, data);
        }
        if (result != NULL)
            break;
        walk_back(&f, &fo);
    }
done:
    le_recursion_resume();
    return result;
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
/* a compiled machine frame's frame object held while it runs, which
   finds its caller when asked (frame_get_back) */
static bool
kept_callee(PyFrameObject *f)
{
    frame_level_t *lv = live_level(f);
    return lv != NULL && lv->level == 0 && !lv->gen && !lv->real;
}

struct link_s {
    int depth;
    PyFrameObject *top, *prev;
    PyObject *undo;
    bool prev_real; /* prev is a real frame, not an emulated one */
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
    f = emulate_frame(v);
    if (l->undo != NULL && v->code != NULL && v->frame != NULL &&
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
    if (l->undo == NULL && (visited_gen_frame(v) != NULL || kept_callee(f)))
        return Py_None;
    l->prev = f;
    l->prev_real = v->frame != NULL;
    return NULL;
}

static PyFrameObject *
linked_frame(int depth, PyObject *undo)
{
    struct link_s l = {depth, NULL, NULL, undo, false};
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
    FrameRuntime *fr = le_frame_is_executing(f)
                           ? psyco_frame_start_get(le_frame_of(f))
                           : NULL;
    return fr != NULL && !fr->resumed;
}

/* the real frame object 'f', if compiled code runs its code, is that
   run's own frame's frame object, held by its record, so that it gets the
   locals the run ends with (le_frame_take_ownership) */
DEFINEFN void
psyco_frame_stands(PyFrameObject *f)
{
    FrameRuntime *fr;
    le_frame_rec_t **word, *r;
    if (f == NULL || keeps_own_locals(le_pyframe_code(f)) || !runs_compiled(f))
        return;
    fr = psyco_frame_start_get(le_frame_of(f));
    if (fr->psy_code != le_pyframe_code(f) || fr->root == &psyco_no_frames ||
        (word = slot_word(fr->root)) == NULL)
        return;
    if (*word != NULL && ((*word)->base != slot_base(fr->root) ||
                          (*word)->taken || (*word)->level[0].frame != NULL))
        return;
    if ((r = rec_make(word, slot_base(fr->root), fr->root)) == NULL)
        return;
    r->level[0].real = 1;
    Py_INCREF(f);
    level_set(&r->level[0], f);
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
    /* with 'frame' NULL: the compiled callee to find, by its own slot, or
       with 'own' NULL the frameless run's own frame */
    stack_frame_info_t **own;
    PyCodeObject *co;
    FrameRuntime *root;
};

static PyObject *
visit_back_frame(const visited_frame_t *v, void *data)
{
    struct back_s *b = (struct back_s *)data;
    PyFrameObject *f;
    if (!b->found) {
        if (b->frame == NULL && b->root != NULL)
            b->found = v->run == b->root;
        else if (b->frame == NULL)
            b->found = v->frame == NULL && v->code == (PyObject *)b->co &&
                       v->entry == 0 && v->run == NULL && v->slot != b->own &&
                       psyco_next_stack_frame(v->slot) == b->own;
        else
            b->found = v->frame != NULL
                           ? v->frame == le_frame_of(b->frame)
                           : visited_gen_frame(v) == le_frame_of(b->frame);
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
    if (v->frame != NULL) {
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
    /* a generator's frame its body runs on finds its own caller when
       asked, and keeps none; so does a compiled callee's kept frame
       (frame_get_back), whose callers get frame objects only then, as
       CPython's do */
    if (visited_gen_frame(v) != NULL || kept_callee(f))
        return Py_None;
    b->prev = f;
    return NULL;
}

/* the run of this thread the compiled callee whose own slot is 'own' is
   in, or whose own frame it is, if a frameless run; or NULL */
static FrameRuntime *
run_holding(stack_frame_info_t **own)
{
    FrameRuntime *fr;
    stack_frame_info_t **f1, **next;
    for (fr = runs_first(); fr != NULL; fr = run_next(fr)) {
        if (fr->resumed || fr->popped ||
            (fr->frame != NULL && !le_frame_executing(fr->frame)))
            continue;
        if (fr->frame == NULL && fr->root == own)
            return fr;
        for (f1 = fr->root; (next = run_slot_next(f1)) != NULL; f1 = next)
            if (next == own)
                return fr;
    }
    return NULL;
}

/* the caller of the innermost compiled frame, a compiled callee whose own
   slot is 'own', as a walk visits it, found from the slots of the calls
   out of it without a walk; *found false if they don't say */
static PyFrameObject *
caller_in_walk(FrameRuntime *fr, stack_frame_info_t **last,
               stack_frame_info_t **own, bool *found);
static stack_frame_info_t **
slot_caller(stack_frame_info_t **own, code_t **base, FrameRuntime *run);

static PyFrameObject *
innermost_caller(stack_frame_info_t **own, bool *found)
{
    FrameRuntime *run;
    stack_frame_info_t **last = innermost_slot(&run);
    *found = false;
    if (last == NULL || last == own || hidden_frames != NULL ||
        !finfo_is_call(*last) || psyco_next_stack_frame(last) != own)
        return NULL;
    return caller_in_walk(run, last, own, found);
}

/* the caller of a compiled callee whose own slot is 'own' as a walk
   visits it, its record in slot 'last' of run 'fr'; *found false if the
   slots don't say */
static PyFrameObject *
caller_in_walk(FrameRuntime *fr, stack_frame_info_t **last,
               stack_frame_info_t **own, bool *found)
{
    stack_frame_info_t **p;
    stack_frame_info_t *rec, *in;
    le_frame_t *gf = NULL;
    visited_frame_t v;
    PyFrameObject *f;
    rec = *last;
    v.frame = NULL;
    v.object = NULL;
    v.slot = NULL;
    v.entry = 0;
    v.run = NULL;
    v.lasti = rec->back_lasti;
    if (finfo_last(rec) != rec) {
        /* an inlined frame of the frame whose slot is 'last' */
        in = rec + 1;
        v.slot = last;
        v.entry = 1;
    }
    else if (last == fr->root) {
        v.code = (PyObject *)fr->psy_code;
        v.globals = fr->psy_globals;
        *found = true;
        if (fr->frame == NULL) {
            v.run = fr;
            return emulate_frame(&v);
        }
        v.frame = fr->frame;
        v.object = le_frame_object(fr->frame);
        return v.object == NULL ? NULL : emulate_frame(&v);
    }
    else {
        if ((p = slot_caller(last, NULL, fr)) == NULL)
            return NULL;
        in = *p;
        v.slot = p;
        gf = gen_frame_at(p);
    }
    v.code = (PyObject *)in->co;
    v.globals = in->globals;
    if (v.globals == NULL)
        v.globals = gf != NULL ? le_frame_globals(gf) : fr->psy_globals;
    f = emulate_frame(&v);
    /* a frame that won't find its own caller when asked is left to a
       walk, which links it */
    if (f != NULL && visited_gen_frame(&v) == NULL && !kept_callee(f)) {
        Py_DECREF(f);
        return NULL;
    }
    *found = f != NULL;
    return f;
}

static PyFrameObject *
root_caller(FrameRuntime *fr);

/* the caller of the compiled callee of code 'co' whose own slot is 'own',
   on this thread: emulated, or NULL. A callee 'returning' is the
   innermost frame, which walks skip. */
static PyFrameObject *
caller_at(stack_frame_info_t **own, PyCodeObject *co, bool returning)
{
    struct back_s b = {NULL, NULL, NULL, NULL, returning, NULL, co, NULL};
    PyFrameObject *top;
    FrameRuntime *fr;
    bool found;
    top = innermost_caller(own, &found);
    if (found) {
        PyErr_Clear();
        return top;
    }
    if ((fr = run_holding(own)) == NULL)
        return NULL;
    if (fr->frame == NULL && fr->root == own)
        return root_caller(fr);
    b.own = own;
    b.back = fr->frame == NULL ? NULL : le_frame_object(fr->frame);
    pvisitframes(visit_back_frame, &b);
    PyErr_Clear();
    if (b.top == NULL && b.found && b.back != NULL) {
        psyco_frame_stands(b.back);
        Py_INCREF(b.back);
        return b.back;
    }
    return b.top;
}

/* the frameless run 'fr''s own frame's caller, as a walk links it:
   emulated and linked, or NULL */
static PyFrameObject *
root_caller(FrameRuntime *fr)
{
    struct back_s b = {NULL, NULL, NULL, NULL, false, NULL, fr->psy_code, fr};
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
    if (lv->rec->root != NULL)
        return root_caller(lv->rec->root);
    return caller_at(lv->rec->own, le_pyframe_code(lv->frame),
                     FINFO_IS_RETURNING((long)*lv->rec->own));
}

#ifdef PyFrameLocalsProxy_Check
DEFINEVAR int psyco_frames_exposed = 0;

/* the exposed flag of the compiled frame frame object f stands for, if
   it is one that can go on in ceval (psyco_resume_begin finds it): the
   real frame LeCode_Run runs, or one a compiled frame's record holds */
static int *
exposed_flag(PyFrameObject *f)
{
    FrameRuntime *fr;
    frame_level_t *lv;
    if (runs_compiled(f)) {
        fr = psyco_frame_start_get(le_frame_of(f));
        if (fr->psy_code == le_pyframe_code(f) && !fr->resumed)
            return &fr->exposed;
        return NULL;
    }
    if ((lv = live_level(f)) != NULL)
        return &lv->exposed;
    return NULL;
}
#endif

/* A frame object that stands for a compiled frame, brought up to date
   with it for each way Python reads it (its getters; locals and vars by
   another name, cimpl_with_frame; gc.get_referents, le_get_referents; the
   C API's readers). VIEW_PLACE: where the compiled frame is now (bytes),
   returned, or -1 where it doesn't say or the frame is traced; a kept
   frame's f_lasti is set there too, not the real frame's, which ceval
   resumes from. VIEW_LOCALS: its locals, read while the compiled frame is
   in a call that says where they are (slot_locals); a real frame compiled
   code runs, a kept frame and an emulated frame. Else they stay as last
   written. An exposed frame's are
   its frame object's already (expose). */
#define VIEW_PLACE 1
#define VIEW_LOCALS 2
static int
root_lasti(PyFrameObject *frame);

static int
view_sync(PyFrameObject *f, int what)
{
    frame_level_t *lv;
    FrameRuntime *fr;
    int lasti = -1;
#ifdef PyFrameLocalsProxy_Check
    int *exposed = exposed_flag(f);
    if (exposed != NULL && *exposed)
        what &= ~VIEW_LOCALS;
#endif
    if (f->f_trace != NULL)
        what &= ~VIEW_PLACE;
    if ((what & VIEW_PLACE) && (lv = live_level(f)) != NULL) {
        if ((lasti = kept_lasti(lv)) >= 0)
            le_frame_set_lasti(le_frame_of(f), le_lasti_of(lasti));
    }
    else if ((what & VIEW_PLACE) && runs_compiled(f))
        lasti = root_lasti(f);
    if (!(what & VIEW_LOCALS))
        return lasti;
    if (runs_compiled(f)) {
        fr = psyco_frame_start_get(le_frame_of(f));
        if (fr->psy_code == le_pyframe_code(f))
            locals_from_slot(f, fr->root, 0);
    }
    else if ((lv = live_level(f)) != NULL) {
        locals_from_base(f, lv->rec->base, lv->level);
    }
    else {
        fill_noted_locals(f);
    }
    return lasti;
}

#ifdef PyFrameLocalsProxy_Check
/* PEP 667's frame-locals proxy reads and writes the frame object's locals
   directly. Each use brings them up to date first, and puts them back
   after unless it wrote (view_begin, view_end). A write makes them the
   compiled frame's (exposed): they are left to the proxy from then on, and
   the compiled frame goes on in ceval with them at its next resume test,
   which follows the instruction (pycompiler.c:resume_if_tracing). A frame
   that can't go on there (an emulated or inlined frame) does not see what
   is written. */
static void
expose(PyFrameObject *f, int write)
{
    int *exposed = exposed_flag(f);
    if (exposed != NULL && *exposed)
        return;
    view_sync(f, VIEW_LOCALS);
    if (write)
        view_keep(f);
    if (write && exposed != NULL) {
        *exposed = 1;
        psyco_frames_exposed++;
        /* the compiled frame goes on in ceval, with what was written */
        le_hand_off_code(le_pyframe_code(f));
#if LE_HAS_MONITORING
        le_quiet_version = (uint64_t)-1; /* compiled code's test fails */
#endif
        le_settings_changed();
    }
}

/* the compiled frame for code 'co' that a resume would go on with
   (psyco_resume_begin) is exposed */
static int
exposed_here(PyCodeObject *co)
{
    FrameRuntime *run;
    stack_frame_info_t **slot = innermost_slot(&run);
    frame_level_t *lv;
    if ((lv = inline_level_at(slot, run, co)) != NULL)
        return lv->exposed;
    if (slot == NULL && run != NULL && run->psy_code == co) {
        if (run->frame != NULL)
            return run->exposed;
        lv = root_level(run);
        return lv != NULL && lv->exposed;
    }
    if (slot != NULL && (lv = level_at(slot, co)) != NULL)
        return lv->exposed;
    return 0;
}

DEFINEFN int
psyco_frame_goes_interpreted(PyCodeObject *co)
{
    return le_tracing_now(PyThreadState_GET(), co) || exposed_here(co);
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

static PyObject *
frame_get_back(PyFrameObject *frame, void *closure)
{
    PyFrameObject *back = le_frame_object_back(frame);
    frame_level_t *lv;
    if (back == NULL && kept_callee(frame))
        back = frame->f_back = level_caller(live_level(frame));
    /* a generator's frame its body runs on as a direct call is linked
       only to the frame the call was made from; a frame entered through
       C from a frameless run is in that run, entered at 'back' (none for
       a thread's first) */
    if (le_frame_is_executing(frame) &&
        (back == NULL ? frameless_at(NULL, NULL) != NULL
                      : runs_compiled(back) ||
                            frameless_at(NULL, le_frame_of(back)) != NULL) &&
        ((lv = live_level(frame)) == NULL || lv->gen)) {
        struct back_s b = {frame, back, NULL, NULL, false, NULL, NULL, NULL};
        pvisitframes(visit_back_frame, &b);
        PyErr_Clear();
        if (b.top != NULL)
            return (PyObject *)b.top;
    }
    if (back == NULL)
        Py_RETURN_NONE;
    Py_INCREF(back);
    return (PyObject *)back;
}

static PyGetSetDef back_getset = {NULL, (getter)frame_get_back};

/* frame.f_generator, where frames have it, replaced too: a running
   coroutine's frame gives the coroutine, so those of the bodies started
   by their awaits are made first (psyco_coros_realise) */
static PyGetSetDef *generator_cpython;

static PyObject *
frame_get_generator(PyFrameObject *frame, void *closure)
{
    psyco_coros_realise();
    return generator_cpython->get((PyObject *)frame,
                                  generator_cpython->closure);
}

static PyGetSetDef generator_getset = {NULL, (getter)frame_get_generator};

/* frame.f_lineno, replaced too: a frame LeCode_Run runs doesn't keep its
   f_lasti, so its place comes from LeJIT's chain, which visits it with
   it. The setter (a jump, under tracing) is ceval's. */
static PyGetSetDef *lineno_cpython;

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

static PyObject *
frame_get_lineno(PyFrameObject *frame, void *closure)
{
    int lasti = view_sync(frame, VIEW_PLACE);
    if (lasti >= 0 && runs_compiled(frame))
        return line_object(PyCode_Addr2Line(le_pyframe_code(frame), lasti));
    return line_object(PyFrame_GetLineNumber(frame));
}

static int
frame_set_lineno(PyFrameObject *frame, PyObject *v, void *c)
{
    return lineno_cpython->set((PyObject *)frame, v, lineno_cpython->closure);
}

static PyGetSetDef lineno_getset = {NULL, (getter)frame_get_lineno,
                                    (setter)frame_set_lineno};

/* frame.f_lasti, replaced too, from the same place as f_lineno */
static PyGetSetDef *lasti_cpython;

static PyObject *
frame_get_lasti(PyFrameObject *frame, void *closure)
{
    int lasti = view_sync(frame, VIEW_PLACE);
    if (lasti >= 0 && runs_compiled(frame))
        return PyLong_FromLong(lasti);
    return lasti_cpython->get((PyObject *)frame, lasti_cpython->closure);
}

static PyGetSetDef lasti_getset = {NULL, (getter)frame_get_lasti};

/* frame.f_locals, replaced too: PyFrame_FastToLocals
   reads f_localsplus, which view_sync brings up to date */
static PyGetSetDef *locals_cpython;

static PyObject *
frame_get_locals(PyFrameObject *frame, void *closure)
{
    PyObject *locals;
#ifdef PyFrameLocalsProxy_Check
    view_begin();
#endif
    view_sync(frame, VIEW_LOCALS);
    locals = locals_cpython->get((PyObject *)frame, locals_cpython->closure);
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
    return noted_running(f, &found);
}

static PyObject *
frame_clear(PyFrameObject *frame, PyObject *unused)
{
    PyObject *result;
    int old = 0, mark;
    le_frame_t *f = le_frame_of(frame);
    /* a record's frame: running, CPython's method refuses it as the
       thread's; paused, its generator's, which the clear closes */
#if LE_HAS_INTERPRETER_FRAME
    if (le_frame_is_record(f) && le_frame_executing(f)) {
        f->owner = FRAME_OWNED_BY_THREAD;
        result = clear_cpython->ml_meth((PyObject *)frame, NULL);
        f->owner = LE_FRAME_OWNED_BY_RECORD;
        return result;
    }
#endif
    if (le_frame_is_record(f) && !le_frame_executing(f)) {
        PyObject *gen = le_gen_record_escape_frame(f);
        if (gen == NULL)
            return NULL;
        Py_DECREF(gen);
    }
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
   left as it is, except the emulated frame of a fused one that has ended,
   where CPython keeps an ended one's caller: as CPython's, its f_back is
   the frame that ran it. */
DEFINEFN
void
psyco_frame_link_callee(PyFrameObject *callee, PyFrameObject *f)
{
    PyFrameObject *back = callee->f_back;
    FrameRuntime *fr;
    if (callee == f || back == f || le_frame_is_executing(callee))
        return;
    if (le_pyframe_code(callee)->co_flags &
        (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) {
        if (LE_HAS_FINISHED_GENERATOR_UNLINKED || back != NULL ||
            le_frame_is_gen(le_frame_of(callee)))
            return;
        goto link;
    }
    if (back != NULL && !(le_pyframe_code(back) == le_pyframe_code(f) &&
                          !le_frame_is_executing(back))) {
        /* or a frameless run entered at it made the call */
        fr = run_at(le_frame_of(back));
        if (fr != NULL && run_frameless(fr) && !fr->resumed)
            goto link;
        if (!runs_compiled(back))
            return;
        /* the root slot is even while that code is in a compiled callee or
           inlined frame (running_real_frame) */
        fr = psyco_frame_start_get(le_frame_of(back));
        if (slot_record(fr->root) == NULL)
            return;
    }
link:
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
    FrameRuntime *fr = run_at(f);
    /* a frameless run entered at it made the call, or the root slot is
       even while the code is in a compiled callee or inlined frame
       (running_real_frame) */
    if (fr != NULL && run_frameless(fr))
        return !fr->resumed;
    if (f != back)
        fr = back == NULL ? NULL : psyco_frame_start_get(back);
    return fr != NULL && !fr->resumed && le_frame_executing(back) &&
           slot_record(fr->root) != NULL;
}

DEFINEFN
PyFrameObject *
psyco_frame_callee_back(void)
{
    PyFrameObject *top;
    PyObject *t, *v, *tb;
    PyErr_Fetch(&t, &v, &tb);
    top = linked_frame(0, NULL);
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
psyco_frame_back_stands(le_frame_t *back)
{
    PyFrameObject *fo;
    back = complete_frame(back);
    if (back == NULL)
        return;
#if LE_HAS_INTERPRETER_FRAME
    fo = back->frame_obj;
#else
    fo = back;
#endif
    if (fo != NULL && Py_REFCNT(fo) > 1)
        psyco_frame_stands(fo);
}

DEFINEFN
void
psyco_frame_returned(le_frame_t *f)
{
    PyFrameObject *top;
    le_frame_t *back = le_frame_back(f);
    if (!psyco_frame_called_from_callee(back)) {
        /* the frame it was called from is its f_back */
        back = complete_frame(back);
        if (back != NULL)
            psyco_frame_stands(le_frame_object(back));
        return;
    }
    top = psyco_frame_callee_back();
    if (top != NULL)
        le_frame_set_back_at_exit(f, top);
}

/* the own slot of the innermost compiled machine frame, making the
   current C call, if it runs code 'co' and no frame is inlined in it;
   *root is its run if it is a frameless run's own frame. Else NULL. */
static stack_frame_info_t **
innermost_own_slot(PyCodeObject *co, FrameRuntime **root)
{
    FrameRuntime *run;
    stack_frame_info_t **slot = innermost_slot(&run);
    *root = NULL;
    if (slot == NULL) {
        if (run == NULL || run->resumed || run->psy_code != co)
            return NULL;
        if (run_frameless(run))
            *root = run;
        return run->root;
    }
    if (!finfo_is_call(*slot) || (*slot)->co != co)
        return NULL;
    return psyco_next_stack_frame(slot);
}

DEFINEFN
void
psyco_frame_catch(PyFrameObject *f, le_frame_rec_t **word)
{
    stack_frame_info_t **own;
    le_frame_rec_t *r = *word;
    frame_level_t *lv;
    FrameRuntime *root;
    if (runs_compiled(f)) {
        /* the real frame the run's code has: it stands for the call */
        psyco_frame_stands(f);
        return;
    }
    if ((r != NULL && (r->taken || r->level[0].frame != NULL)) ||
        keeps_own_locals(le_pyframe_code(f)) || level_of(f) != NULL ||
        (own = innermost_own_slot(le_pyframe_code(f), &root)) == NULL ||
        slot_word(own) != word)
        return;
    /* the frame of the call's first entry, made for the frame's code
       before it caught: from now on its own */
    if ((r = rec_make(word, slot_base(own), own)) == NULL)
        return;
    lv = &r->level[0];
    if (root != NULL)
        r->root = root;
    le_pyframe_set_executing(f, 1);
    Py_INCREF(f);
    level_set(lv, f);
}

/* the real frame, if the compiled code 'co' making the current C call is
   the one LeCode_Run runs (not a compiled callee); borrowed, or NULL */
static PyFrameObject *
running_real_frame(PyCodeObject *co)
{
    le_frame_t *f = le_frame_current(PyThreadState_GET());
    FrameRuntime *fstart;
    if (f == NULL || le_frame_code(f) != co)
        return NULL;
    /* not a frameless run entered at f */
    fstart = innermost_run();
    /* the top compiled frame's finfo slot is odd (-1) except while it is in a
       compiled sub-call (ABOUT_TO_CALL_SUBFUNCTION) */
    if (fstart == NULL || fstart->frame != f || fstart->resumed ||
        slot_record(fstart->root) != NULL)
        return NULL;
    return le_frame_object(f);
}

DEFINEFN PyFrameObject *
psyco_innermost_frame(PyCodeObject *co, PyObject *globals,
                      le_frame_rec_t **word, int make)
{
    PyFrameObject *f = running_real_frame(co);
    if (f == NULL && make && word != NULL &&
        (f = innermost_view(co, globals, word)) != NULL)
        return f; /* found or made, in one walk */
    if (f == NULL)
        f = innermost_kept(co);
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
    if (form == LE_FORM_COMPACT)
        Py_XDECREF(le_compact_real((le_compact_t *)value));
    return 0;
}

DEFINEFN void
psyco_frames_compact_real(void)
{
    PyObject *t, *val, *tb;
    PyErr_Fetch(&t, &val, &tb);
    psyco_frames_visit(visit_compact_real, NULL);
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
static PyObject *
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
        PyFrameObject *cur = linked_frame(0, NULL);
        int err = PySys_Audit("sys._getframe", "O",
                              cur != NULL ? (PyObject *)cur : Py_None);
        Py_XDECREF(cur);
        if (err < 0)
            return NULL;
    }
#endif
    top = linked_frame(depth, NULL);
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
    f = linked_frame(depth < 0 ? 0 : depth, NULL);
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
} linked_t;

static void
frames_linked(linked_t *l, int how)
{
    PyThreadState *ts = PyThreadState_GET();
    PyObject *t, *v, *tb;
    l->saved = le_frame_current(ts);
    l->top = NULL;
    l->undo = NULL;
    PyErr_Fetch(&t, &v, &tb);
    capi_finding = 1;
    if (!(how & LINK_ALL))
        l->top = (PyFrameObject *)pvisitframes(visit_innermost, NULL);
    else if ((l->undo = PyList_New(0)) != NULL)
        l->top = linked_frame(0, l->undo);
    if (l->top != NULL && (how & LINK_COPY_ROOT) && runs_compiled(l->top))
        l->top = root_copy(l->top);
    else if (l->top != NULL)
        view_sync(l->top, VIEW_PLACE | (how & (LINK_LOCALS | LINK_COPY_ROOT)
                                            ? VIEW_LOCALS
                                            : 0));
    if (l->top != NULL && le_frame_of(l->top) != l->saved)
        le_pyframe_make_current(ts, l->top);
    capi_finding = 0;
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
}

static void
frames_unlinked(linked_t *l)
{
    le_frame_set_current(PyThreadState_GET(), l->saved);
    if (l->top != NULL && le_frame_of(l->top) != l->saved)
        le_pyframe_current_end(l->top);
    if (l->undo != NULL) {
        restore_links(l->undo);
        Py_DECREF(l->undo);
    }
}

/* fn(arg) run with every frame linked and the innermost current
   (frames_linked), for the signal handlers ceval would run here
   (pyruntime.c:le_eval_breaker_handler): a handler is given the frame the
   signal landed in */
int
le_with_frames_linked(int (*fn)(void *), void *arg)
{
    linked_t l = {NULL, NULL, NULL};
    bool compiled = nruns > 0 && capi_compiled_innermost(PyThreadState_GET());
    int r;
    if (compiled)
        frames_linked(&l, LINK_ALL);
    r = fn(arg);
    if (compiled)
        frames_unlinked(&l);
    Py_XDECREF(l.top);
    return r;
}

/* the same, for C that reads the innermost frame from the thread, called
   where compiled code may run a frame the thread does not name (a frame
   ceval handed to the eval hook): the innermost frame Python sees */
int
le_with_frames_current(int (*fn)(void *), void *arg)
{
    linked_t l = {NULL, NULL, NULL};
    int r;
    if (nruns > 0)
        frames_linked(&l, LINK_ALL);
    r = fn(arg);
    if (nruns > 0)
        frames_unlinked(&l);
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
    frames_unlinked(&l);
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
        in->globals = v->globals;
    }
    if (in->frame != NULL)
        in->line = frame_get_lineno(in->frame, NULL);
    else if (v->lasti >= 0)
        in->line = line_object(PyCode_Addr2Line(in->code, v->lasti));
    else
        Py_INCREF(Py_None), in->line = Py_None;
    return Py_None;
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
    FrameRuntime *fr = psyco_frame_start_get(le_frame_of(f));
    struct root_lasti_s r = {f, -1};
    PyFrameObject *c;
    bool found;
    if (fr->psy_code != le_pyframe_code(f))
        return f;
    c = psyco_build_pyframe(le_pyframe_code(f),
                            le_frame_globals(le_frame_of(f)),
                            le_frame_function(le_frame_of(f)));
    if (c == NULL)
        OUT_OF_MEMORY();
    if (!slot_locals(fr->root, le_pyframe_code(f),
                     le_frame_args(le_frame_of(c)), 0)) {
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
    if (reads)
        frames_unlinked(&l);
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
static void *const frame_metas[N_FRAME_BUILTINS] = {
    meta_with_frame0, meta_with_frame1, meta_with_frame2, meta_with_frame3,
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
        for (r = records; r != NULL && lv == NULL; r = r->next)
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
    PyObject **held; /* NOT_LENT where the word stays the frame's */
} lent_t;
static char not_lent;
#define NOT_LENT ((PyObject *)&not_lent)

#if !LE_HAS_RUNNING_STACK_HIDDEN
static void
lend_locals(lent_t **lent, int *nlent, int *cap, le_frame_t *frame,
            stack_frame_info_t **slot, int own)
{
    PyCodeObject *co = le_frame_code(frame);
    int i, n = le_code_nlocals(co);
    PyObject **values;
    if (n == 0)
        return;
    if (le_grow(lent, cap, *nlent + 1, 8, sizeof **lent) < 0)
        return;
    values = PyMem_Malloc(n_locals_plus(co) * sizeof(PyObject *) + 1);
    if (values == NULL)
        return;
    if (!slot_locals(slot, co, values, own)) {
        PyMem_Free(values);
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
        FrameRuntime *fr = e.fr;
        if (!fr->resumed && fr->frame != NULL && le_frame_is_gen(fr->frame) &&
            fr->psy_code == le_frame_code(fr->frame))
            lend_locals(&lent, nlent, &cap, fr->frame, fr->root, 0);
    }
    for (r = records; r != NULL; r = r->next)
        for (k = 0; k <= LE_INLINE_DEPTH; k++) {
            frame_level_t *lv = &r->level[k];
            if (lv->frame != NULL && (lv->gen || lv->coro != NULL))
                lend_locals(&lent, nlent, &cap, le_frame_of(lv->frame), r->own,
                            k);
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
    PyObject *result;
    lent_t *lent;
    int nlent;
    int *old = PyMem_Malloc(n * sizeof(int) + 1);
    if (old == NULL)
        return PyErr_NoMemory();
    for (i = 0; i < n; i++) {
        PyFrameObject *f = (PyFrameObject *)PyTuple_GET_ITEM(args, i);
        old[i] = INT_MIN; /* not marked */
        if (!PyFrame_Check(f))
            continue;
        view_sync(f, VIEW_LOCALS);
        if (stands_for_running(f))
            old[i] = le_pyframe_mark_running(f);
    }
    lent = running_locals_lend(&nlent);
    coros_exc_lend(args, 1);
    result = PyObject_Call(original_get_referents, args, NULL);
    coros_exc_lend(args, 0);
    running_locals_return(lent, nlent);
    for (i = 0; i < n; i++)
        if (old[i] != INT_MIN)
            le_pyframe_unmark_running(
                (PyFrameObject *)PyTuple_GET_ITEM(args, i), old[i]);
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
   exposes its frame first (expose): the proxy itself reads
   and writes the frame object's locals. Its methods' functions are read
   from their PyMethodDef at each call, so they are replaced there. */
static void
expose_proxy(PyObject *o, int write)
{
    if (PyFrameLocalsProxy_Check(o))
        expose(((PyFrameLocalsProxyObject *)o)->frame, write);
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
   read (view_begin, view_end) */
#define PROXY_CALL(type, exposes, call) \
    do {                                \
        type result;                    \
        view_begin();                   \
        exposes;                        \
        result = call;                  \
        view_end();                     \
        return result;                  \
    } while (0)

static PyObject *
proxy_repr(PyObject *self)
{
    PROXY_CALL(PyObject *, expose_proxy(self, 0), proxy_slots.tp_repr(self));
}
static PyObject *
proxy_richcompare(PyObject *self, PyObject *other, int op)
{
    PROXY_CALL(PyObject *, (expose_proxy(self, 0), expose_proxy(other, 0)),
               proxy_slots.tp_richcompare(self, other, op));
}
static PyObject *
proxy_iter(PyObject *self)
{
    PROXY_CALL(PyObject *, expose_proxy(self, 0), proxy_slots.tp_iter(self));
}
static PyObject *
proxy_or(PyObject *a, PyObject *b)
{
    PROXY_CALL(PyObject *, (expose_proxy(a, 0), expose_proxy(b, 0)),
               proxy_slots.nb_or(a, b));
}
static PyObject *
proxy_inplace_or(PyObject *a, PyObject *b)
{
    PROXY_CALL(PyObject *, (expose_proxy(a, 1), expose_proxy(b, 0)),
               proxy_slots.nb_inplace_or(a, b));
}
static int
proxy_contains(PyObject *self, PyObject *key)
{
    PROXY_CALL(int, expose_proxy(self, 0), proxy_slots.sq_contains(self, key));
}
static Py_ssize_t
proxy_length(PyObject *self)
{
    PROXY_CALL(Py_ssize_t, expose_proxy(self, 0), proxy_slots.mp_length(self));
}
static PyObject *
proxy_subscript(PyObject *self, PyObject *key)
{
    PROXY_CALL(PyObject *, expose_proxy(self, 0),
               proxy_slots.mp_subscript(self, key));
}
static int
proxy_ass_subscript(PyObject *self, PyObject *key, PyObject *v)
{
    PROXY_CALL(int, expose_proxy(self, 1),
               proxy_slots.mp_ass_subscript(self, key, v));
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
        PROXY_CALL(PyObject *, expose_proxy(self, proxy_writes[i]),        \
                   proxy_methods[i](self, arg));                           \
    }                                                                      \
    static PyObject *proxy_fast_##i(PyObject *self, PyObject *const *args, \
                                    Py_ssize_t n)                          \
    {                                                                      \
        PROXY_CALL(PyObject *, expose_proxy(self, proxy_writes[i]),        \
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
   locals are its compiled frame's now (view_sync). Each then runs
   CPython's own function, with that frame current if need be, as
   le_warn_with_frames does for _warnings.warn. A function the build
   doesn't export, or whose entry can't be replaced, stays CPython's; so
   does a caller that has it inlined (a build with link-time optimisation
   inlines CPython's own uses of them). A frame's line, writes to its
   locals (PyFrame_LocalsToFast) and another thread's frame
   (PyThreadState_GetFrame) are CPython's. */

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
   Python sees may be another than the thread's */
static bool
capi_compiled_innermost(PyThreadState *ts)
{
    le_frame_t *f;
    FrameRuntime *fr;
    if (capi_finding || ts == NULL || nruns == 0)
        return false;
    f = complete_frame(le_frame_current(ts));
    fr = run_at(f);
    return fr != NULL && !fr->resumed;
}

static PyObject *
visit_innermost(const visited_frame_t *v, void *unused)
{
    (void)unused;
    return (PyObject *)emulate_frame(v);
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
    capi_finding = 1;
    f = linked_frame(0, NULL);
    if (f != NULL)
        view_sync(f, VIEW_PLACE);
    capi_finding = 0;
    PyErr_Restore(t, v, tb);
    return f;
}

/* brings the frame's locals up to date. Any exception set stays. */
static void
capi_sync(PyFrameObject *f)
{
    PyObject *t, *v, *tb;
    if (capi_finding || f == NULL || nruns == 0)
        return;
    PyErr_Fetch(&t, &v, &tb);
    capi_finding = 1;
    view_sync(f, VIEW_PLACE | VIEW_LOCALS);
    capi_finding = 0;
    PyErr_Restore(t, v, tb);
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
    if (compiled)
        frames_unlinked(&l);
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
    if (compiled)
        frames_unlinked(&l);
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
    if (capi_finding || nruns == 0 || !capi_may_make_objects())
        return frame_getback_cpython(f);
    PyErr_Fetch(&t, &v, &tb);
    capi_finding = 1;
    back = frame_get_back(f, NULL);
    capi_finding = 0;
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
    capi_sync(f);
    return frame_getlocals_cpython(f);
}

static PyObject *
capi_frame_getvar(PyFrameObject *f, PyObject *name)
{
    capi_sync(f);
    return frame_getvar_cpython(f, name);
}

static PyObject *
capi_frame_getvarstring(PyFrameObject *f, const char *name)
{
    capi_sync(f);
    return frame_getvarstring_cpython(f, name);
}

static int
capi_frame_fasttolocalswitherror(PyFrameObject *f)
{
    capi_sync(f);
    return frame_fasttolocalswitherror_cpython(f);
}

static void
capi_frame_fasttolocals(PyFrameObject *f)
{
    capi_sync(f);
    frame_fasttolocals_cpython(f);
}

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

static void
capi_warn_end(linked_t *l, bool compiled)
{
    if (compiled)
        frames_unlinked(l);
    Py_XDECREF(l->top);
}

static int
capi_err_warnex(PyObject *category, const char *text, Py_ssize_t level)
{
    linked_t l = {NULL, NULL, NULL};
    bool compiled = capi_warn_begin(&l);
    int r = err_warnex_cpython(category, text, level);
    capi_warn_end(&l, compiled);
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
    capi_warn_end(&l, compiled);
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
    capi_warn_end(&l, compiled);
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
    capi_warn_end(&l, compiled);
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
    if (d == NULL || nruns == 0)
        return d;
    f = linked_frame(0, NULL);
    if (f == NULL) {
        if (!PyErr_Occurred())
            return d;
        Py_DECREF(d);
        return NULL;
    }
    id = PyLong_FromUnsignedLong(PyThreadState_GET()->thread_id);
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
#ifdef PyFrameLocalsProxy_Check
    frame_locals_proxy_init();
#endif
    frame_builtins_init();
    getset_replace(&PyFrame_Type, "f_back", &back_getset);
    generator_cpython =
        getset_replace(&PyFrame_Type, "f_generator", &generator_getset);
    lineno_cpython = getset_replace(&PyFrame_Type, "f_lineno", &lineno_getset);
    locals_cpython = getset_replace(&PyFrame_Type, "f_locals", &locals_getset);
    lasti_cpython = getset_replace(&PyFrame_Type, "f_lasti", &lasti_getset);
    clear_cpython =
        method_replace(&PyFrame_Type, "clear", METH_NOARGS,
                       (PyCFunction)(void (*)(void))frame_clear, &clear_def);
    capi_init();
}

/***************************************************************/
/* A compiled frame going on interpreted (pycompiler.c:resume_if_tracing):
   its locals, value stack and blocks are copied into a frame object, the
   real one LeCode_Run runs, the one asked for, or a new one, and ceval's
   own loop resumes it after f_lasti, as it resumes a generator. The
   record that holds its frame object marks it resumed (level_resume):
   ceval keeps the frame's locals from then on, and the compiled frame's,
   which its end would give it, would be stale. */

struct resume_s {
    /* NULL: ceval goes on with a frame of the thread's of 'func' made by
       psyco_resume_run, with 'builtins' (borrowed, as the call holds
       them) */
    PyFrameObject *f;
    PyFunctionObject *func;
    PyObject *builtins;
    stack_frame_info_t **slot; /* the compiled frame's record, or NULL */
    /* the inlined frame's level whose frame object 'f' is, let go at its
       end */
    frame_level_t *inline_lv;
    int nvalues;
    /* 'f' keeps its locals, not the compiled frame's: they were exposed
       (expose) */
    int keep_locals;
    /* 'f' is the generator's frame the call runs its body on */
    int gen;
    /* ceval goes on with exception 'exc' (PyErr_Fetch's), raised where
       the frame is, as generator.throw() resumes a frame */
    int throwflag;
    PyObject *exc[3];
    FrameRuntime *root;
    /* set by resume_fill: the frame ceval runs, the run it is the own
       frame of, its record hidden meanwhile, and its stack's depth */
    le_frame_t *frame;
    FrameRuntime *fr;
    struct hidden_s hidden;
    int nstack; /* the frameless run whose own frame 'f' is, or NULL */
#if !LE_HAS_EXCEPTION_TABLE
    int iblock;
    PyTryBlock blocks[CO_MAXBLOCKS];
#endif
    PyObject *values[1];
};

/* the slot of the call that the compiled machine frame whose own slot is
   'own' is the callee of, in run 'run': where its frame base 'base' (the
   address of its return address) is known, found from the return
   address, with its caller's frame base above it, and checked; else by
   the run's slots from its root. NULL if 'own' is the root. (A frame's
   note may be left from a call in another block, whose frame base was
   elsewhere, so the base is not found from it.) */
/* the last caller slot_caller found by its frame base, and that base: a
   walk out from it goes on from there (checked as any base is) */
static stack_frame_info_t **found_slot = NULL;
static code_t **found_base = NULL;

static stack_frame_info_t **
slot_caller(stack_frame_info_t **own, code_t **base, FrameRuntime *run)
{
    stack_frame_info_t **p, **next;
    if (base == NULL && own == found_slot)
        base = found_base;
    if (base != NULL && run != NULL) {
        /* the caller's compiled call, whose slot, above this frame's,
           holds its record (a frame entered at a block that keeps its
           return address elsewhere has no caller's base above it) */
        code_t *ret = le_handoff_original(base);
        le_call_record_t *r = ret == NULL ? NULL : psyco_call_record_at(ret);
        if (r != NULL && r->locals != NULL && r->inlined != NULL &&
            finfo_is_call(r->inlined)) {
            char *at = (char *)((long *)base)[1] + r->inlined->ret_below;
            p = (stack_frame_info_t **)at;
            if (at > (char *)own && at <= (char *)run->root &&
                ((long)at & (sizeof(long) - 1)) == 0 && *p == r->inlined &&
                psyco_next_stack_frame(p) == own) {
                found_slot = p;
                found_base = (code_t **)((long *)base)[1];
                return p;
            }
        }
    }
    if (run == NULL)
        return NULL;
    for (p = run->root; (next = run_slot_next(p)) != NULL; p = next)
        if (next == own)
            return p;
    return NULL;
}

/* the slot of the record whose first entry is the innermost compiled
   frame, NULL when that frame is the own frame of the run '*run' is set to
   (NULL if there is none): from the innermost call to C, where its
   machine frame's map says its own slot is */
static stack_frame_info_t **
innermost_slot(FrameRuntime **run)
{
    FrameRuntime *fstart = innermost_run();
    stack_frame_info_t **own;
    run_entry_t e;
    code_t **base = NULL;
    *run = fstart;
    if (fstart == NULL)
        return NULL;
    if (run_entry_first(le_thread_state_get(), &e) && e.fr == fstart)
        own = entry_inner_slot(&e, &base);
    else
        own = run_inner_slot(fstart->root);
    if (slot_record(own) != NULL)
        return own;
    if (own == fstart->root)
        return NULL;
    return slot_caller(own, base, fstart);
}

/* psyco_resume_begin for the compiled frame of code 'co' that the
   record in 'slot' calls, or with 'slot' NULL the own frame of 'run' */
static struct resume_s *
resume_begin_at(stack_frame_info_t **slot, FrameRuntime *run, PyCodeObject *co,
                PyObject *globals, PyObject *builtins, long nvalues,
                long frame, bool inline_kept);

DEFINEFN
struct resume_s *
psyco_resume_begin(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                   long nvalues, le_frame_rec_t **word, long frame)
{
    FrameRuntime *run;
    stack_frame_info_t **slot = innermost_slot(&run);
    (void)word; /* found from the slots */
    return resume_begin_at(slot, run, co, globals, builtins, nvalues, frame,
                           true);
}

static struct resume_s *
resume_begin_at(stack_frame_info_t **slot, FrameRuntime *run, PyCodeObject *co,
                PyObject *globals, PyObject *builtins, long nvalues,
                long frame, bool inline_kept)
{
    PyFrameObject *g = NULL;
    frame_level_t *lv;
    struct resume_s *st =
        PyMem_Malloc(sizeof(struct resume_s) + nvalues * sizeof(PyObject *));
    if (st == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    st->keep_locals = 0;
    st->gen = 0;
    st->throwflag = 0;
    st->inline_lv = NULL;
    st->root = NULL;
    st->slot = slot;
    if (inline_kept && (lv = inline_level_at(st->slot, run, co)) != NULL) {
        /* the inlined frame, asked for while it ran */
        st->inline_lv = lv;
        st->f = level_resume(lv, &st->keep_locals);
        Py_INCREF(st->f);
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    else if (st->slot != NULL && gen_frame_at(st->slot) != NULL &&
             (*st->slot)->co == co &&
             (g = gen_kept_frame(st->slot, -1)) != NULL) {
        /* the generator's own frame, which ceval goes on with as it
           resumes it: it is linked and has its builtins already. A
           record's is made a generator's first. */
        if (le_frame_is_record(le_frame_of(g)) &&
            le_gen_record_escape_running(le_frame_of(g)) == NULL) {
            Py_DECREF(g);
            PyMem_Free(st);
            return NULL;
        }
        level_resume(level_find_slot((psyco_next_stack_frame(st->slot)), 0),
                     &st->keep_locals);
        st->f = g;
        st->gen = 1;
    }
#if LE_HAS_INTERPRETER_FRAME
    else if (frame == RESUME_THREAD_FRAME && st->slot == NULL && run != NULL &&
             run->frame == NULL && run->psy_code == co && run->func != NULL &&
             level_find_slot((run->root), 0) == NULL) {
        /* a frameless run's own frame, none asked for: psyco_resume_run
           makes the frame, as CPython's call has it */
        st->f = NULL;
        st->func = run->func;
        st->builtins = builtins;
        st->root = run;
    }
#endif
    else if (st->slot == NULL && run != NULL && run->frame == NULL &&
             run->psy_code == co &&
             (st->f = keep_root(run, -1, NULL)) != NULL) {
        /* a frameless run's own frame: ceval goes on with its frame
           object, made now if need be */
        level_resume(root_level(run), &st->keep_locals);
        st->root = run;
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    else if (st->slot == NULL && run != NULL && run->frame != NULL &&
             le_frame_code(run->frame) == co &&
             (st->f = le_frame_object(run->frame)) != NULL) {
        Py_INCREF(st->f);
        if ((lv = level_find_slot((run->root), 0)) != NULL && lv->real)
            lv->resumed = 1;
#ifdef PyFrameLocalsProxy_Check
        if (run->exposed) {
            run->exposed = 0;
            psyco_frames_exposed--;
            st->keep_locals = 1;
        }
#endif
    }
    else if (st->slot != NULL && (lv = level_at(st->slot, co)) != NULL) {
        /* the frame asked for while compiled code ran the call */
        st->f = level_resume(lv, &st->keep_locals);
        Py_INCREF(st->f);
        le_frame_set_builtins(le_frame_of(st->f), builtins);
    }
    else if (frame == RESUME_NO_FRAME)
        st->f = NULL; /* the caller makes the frame it needs */
#if LE_HAS_INTERPRETER_FRAME
    else if (frame == RESUME_THREAD_FRAME && st->slot != NULL &&
             (*st->slot)->co == co && (*st->slot)->func != NULL) {
        /* none was asked for: psyco_resume_run makes the frame */
        st->f = NULL;
        st->func = (*st->slot)->func;
        st->builtins = builtins;
    }
#endif
    else {
        st->f = psyco_build_pyframe(co, globals,
                                    st->slot != NULL && (*st->slot)->co == co
                                        ? record_function(st->slot, 0)
                                        : NULL);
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
    return st;
}

DEFINEVAR const long psyco_resume_values_offset =
    offsetof(struct resume_s, values);

DEFINEFN
void
psyco_resume_values(struct resume_s *st, long n)
{
    long i;
    for (i = 0; i < n; i++) {
        PyObject *v = st->values[i];
        if (v == NULL)
            continue;
#if LE_HAS_TAGGED_LASTI
        /* a handler's lasti, as the frame holds it (pycompiler.c:offset_int)
         */
        if (((uintptr_t)v & Py_INT_TAG) == Py_INT_TAG)
            continue;
#endif
        /* a record yield from steps: ceval steps its real generator */
        if (Py_TYPE(v) == &le_gen_record_type) {
            st->values[i] = le_gen_record_real(v);
            if (st->values[i] == NULL)
                OUT_OF_MEMORY();
        }
        else
            Py_INCREF(v);
    }
    st->nvalues = (int)n;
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
   may hold the last reference to another's value. A frame that keeps its
   locals (keep_locals) takes only those it has none for, which its
   frame-locals proxy could not read (a virtual value) and cannot have
   deleted. */
static void
resume_locals(struct resume_s *st, le_frame_t *frame, int nlocals)
{
    int i;
    for (i = 0; i < nlocals; i++) {
        PyObject *old;
        if (st->keep_locals && LE_FRAME_WORD(frame, i) != NULL)
            continue;
        old = le_frame_word_take(frame, i);
        le_frame_word_put(frame, i, st->values[i]);
        st->values[i] = old;
    }
}

#if LE_HAS_INTERPRETER_FRAME
/* The frame of the thread's a compiled callee goes on with in ceval when
   nothing stands for its call's frame (psyco_resume_begin), as CPython's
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

/* psyco_resume_run's first half: the frame is filled and its record
   hidden; false if there is no memory, 'st' freed */
static bool
resume_fill(struct resume_s *st, long lasti, long nstack)
{
    PyFrameObject *f = st->f;
    le_frame_t *frame;
    int nlocals = st->nvalues - nstack;
    int i;
    FrameRuntime *fr;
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
    fr = st->root != NULL   ? st->root
         : st->slot == NULL ? psyco_frame_start_get(frame)
                            : NULL;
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

    st->hidden.slot = st->slot;
    st->hidden.next = hidden_frames;
    if (st->slot != NULL)
        hidden_frames = &st->hidden;
    if (fr != NULL)
        fr->resumed = 1;
    st->frame = frame;
    st->fr = fr;
    st->nstack = (int)nstack;
    return true;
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
    if (f != NULL && (st->slot != NULL || st->root != NULL) && !st->gen &&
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
    if (fr != NULL && fr->frame != NULL) {
        run_unhash(fr);
        fr->frame = NULL;
        fr->popped = 1;
    }
#elif LE_HAS_INTERPRETER_FRAME
    if (st->throwflag)
        PyErr_Restore(st->exc[0], st->exc[1], st->exc[2]);
    if (f == NULL) {
        (void)marked;
        result = le_eval_frame_default(frame, st->throwflag);
        thread_frame_end(frame);
    }
    else {
        marked = le_pyframe_eval_begin(ts, f);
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
    if (st->slot != NULL) {
        struct hidden_s **h = &hidden_frames;
        while (*h != &st->hidden) h = &(*h)->next;
        *h = st->hidden.next;
    }
    if (st->inline_lv != NULL && st->inline_lv->frame == f &&
        st->inline_lv->resumed)
        level_drop(st->inline_lv);
    Py_XDECREF(f);
    PyMem_Free(st);
    return result;
}

DEFINEFN
PyObject *
psyco_resume_run(struct resume_s *st, long lasti, long nstack)
{
    if (!resume_fill(st, lasti, nstack))
        return NULL;
    return resume_eval(st);
}

/* A coroutine whose body runs as a call from its await
   (psyfunc.c:psyco_coro_start) and suspends: the body returns
   psyco_coro_suspended, and the coroutine made for it and the value it
   yielded wait here for that await (psyco_coro_taken). Only compiled code
   runs between the two. */
DEFINEVAR PyObject *psyco_coro_suspended = NULL;
static PyObject *suspended_coro = NULL, *suspended_value = NULL;

/* A body that goes on in its own handler: compiled code made the exception
   it handles current where its caller's handled exception is ('theirs'),
   keeping that one at stack position 'level', where the outermost handler
   saved it (pycompiler.c:handled_level; -1 if none runs), as ceval keeps
   the coroutine's own. The exception moves to the coroutine's state 'mine',
   and the caller's goes back. */
static void
coro_exc_take(struct resume_s *st, long level, long nstack,
              _PyErr_StackItem *mine, _PyErr_StackItem *theirs)
{
    PyObject **saved;
    if (level < 0)
        return;
    saved = &st->values[st->nvalues - nstack + level];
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

/* the coroutine's state 'to' takes what 'from' holds (coro_exc_take's,
   while the coroutine was being made) */
static void
coro_exc_give(_PyErr_StackItem *to, _PyErr_StackItem *from)
{
#if LE_HAS_EXC_INFO_VALUE_ONLY
    Py_XSETREF(to->exc_value, from->exc_value);
#else
    Py_XSETREF(to->exc_type, from->exc_type);
    Py_XSETREF(to->exc_value, from->exc_value);
    Py_XSETREF(to->exc_traceback, from->exc_traceback);
#endif
}

/* As psyco_resume_run, but the frame, with what psyco_resume_begin and
   psyco_resume_values gave it, is paused at 'at' as ceval leaves it at the
   await's yield, and becomes the coroutine 'func' made, as CPython made it at
   the call: its origin is not recorded (psyco_coro_start), whatever the
   depth is now. 'value' is what it yielded. The marker the body returns,
   or NULL with an exception. */
DEFINEFN PyObject *
psyco_resume_suspend(struct resume_s *st, long at, long nstack, long level,
                     PyFunctionObject *func, PyObject *value)
{
    PyFrameObject *f = st->f;
    le_frame_t *frame;
    int nlocals = st->nvalues - (int)nstack;
    int i;
    PyObject *coro = NULL;
    frame_level_t *lv;
    _PyErr_StackItem held = {0};
#if LE_HAS_INTERPRETER_FRAME
    if (f == NULL) {
        /* nothing stands for the call's frame: the coroutine is made with
           its frame inside it, as RETURN_GENERATOR makes it, and no frame
           object */
        coro = le_gen_make(func);
        if (coro == NULL) {
            for (i = 0; i < st->nvalues; i++) Py_XDECREF(st->values[i]);
            PyMem_Free(st);
            return NULL;
        }
        frame =
            (le_frame_t *)((char *)coro + offsetof(PyGenObject, gi_iframe));
        le_frame_init_gen(frame, func, 0, FRAME_OWNED_BY_GENERATOR);
    }
    else
#endif
        frame = le_frame_of(f);
    /* suspending in its own handler */
    coro_exc_take(st, level, nstack, &held, PyThreadState_GET()->exc_info);
    if (f == NULL) {
        /* a new frame's words are empty */
        for (i = 0; i < st->nvalues; i++)
            le_frame_word_put(frame, i, st->values[i]);
    }
    else {
        resume_locals(st, frame, nlocals);
        for (i = 0; i < nstack; i++)
            le_frame_word_put(frame, nlocals + i, st->values[nlocals + i]);
        for (i = 0; i < nlocals; i++) Py_XDECREF(st->values[i]);
    }
    if (f != NULL) {
        if ((lv = level_holding(st->slot, f)) != NULL) {
            lv->suspended = 1;
            /* realised already: that coroutine suspends */
            coro = lv->coro;
            lv->coro = NULL;
        }
        Py_CLEAR(f->f_back);
        /* the words to the stack's top go into the coroutine */
        le_frame_set_stack_depth(f, (int)nstack);
        if (coro != NULL) {
            coro_set_running(coro, 0);
            Py_DECREF(f);
        }
        else if ((coro = le_gen_of_frame(f, func)) == NULL) {
            _PyErr_StackItem none = {0};
            coro_exc_give(&held, &none); /* it goes with the body */
            PyMem_Free(st);
            return NULL;
        }
        /* the coroutine holds the frame now */
        frame = le_frame_of(f);
    }
    coro_exc_give(&((PyGenObject *)coro)->gi_exc_state, &held);
    /* paused once the coroutine exists, which holds the state where the
       frame is inside it */
#if LE_HAS_EXCEPTION_TABLE
    le_gen_frame_pause(frame, le_lasti_of((int)at), (int)nstack);
#else
    le_gen_frame_pause(f, le_lasti_of((int)at), (int)nstack, st->iblock,
                       st->blocks);
#endif
    le_gen_frame_end(frame, value);
    if (f == NULL)
        PyObject_GC_Track(coro); /* made whole */
    PyMem_Free(st);
#if !LE_HAS_INTERPRETER_FRAME
    if (psyco_trace_yield(f, value) < 0) {
        Py_DECREF(coro);
        return NULL;
    }
#endif
    Py_INCREF(value);
    suspended_coro = coro;
    suspended_value = value;
    Py_INCREF(psyco_coro_suspended);
    return psyco_coro_suspended;
}

/* As psyco_resume_run, for a coroutine's body started by its await
   (GENEXPR_DIRECT): ceval goes on with it as the coroutine 'func' made
   (realised now, if it isn't yet), as gen_send_ex runs it. What the body
   returns: the marker, if it suspended, else the result. */
DEFINEFN PyObject *
psyco_resume_run_coro(struct resume_s *st, long lasti, long nstack, long level,
                      PyFunctionObject *func)
{
    PyFrameObject *f = st->f;
    stack_frame_info_t **slot = st->slot;
    PyThreadState *ts = PyThreadState_GET();
    PyObject *coro = NULL, *result;
    PyGenObject *gen;
    frame_level_t *lv;
    int suspended;
    struct coro_run_s run, **r;
    if ((lv = level_holding(slot, f)) != NULL) {
        coro = lv->coro;
        lv->coro = NULL;
    }
    if (coro == NULL) {
        Py_INCREF(f);
        coro = le_gen_of_frame(f, func);
        if (coro == NULL) {
            Py_DECREF(f);
            PyMem_Free(st);
            return NULL;
        }
    }
    gen = (PyGenObject *)coro;
    Py_INCREF(f); /* for after the run, which may close the coroutine */
    coro_set_running(coro, 1);
    coro_exc_take(st, level, nstack, &gen->gi_exc_state, ts->exc_info);
    gen->gi_exc_state.previous_item = ts->exc_info;
    ts->exc_info = &gen->gi_exc_state;
    run.slot = slot;
    run.coro = coro;
    run.next = coro_runs;
    coro_runs = &run;
    result = psyco_resume_run(st, lasti, nstack); /* frees st */
    /* other threads' runs may have begun and ended meanwhile */
    for (r = &coro_runs; *r != &run; r = &(*r)->next);
    *r = run.next;
    /* where ceval unlinks a generator's exception state and frame itself
       as it yields or ends, it has */
    if (gen->gi_exc_state.previous_item != NULL) {
        ts->exc_info = gen->gi_exc_state.previous_item;
        gen->gi_exc_state.previous_item = NULL;
    }
#if LE_HAS_INTERPRETER_FRAME
    ((le_frame_t *)((char *)gen + offsetof(PyGenObject, gi_iframe)))
        ->previous = NULL;
#endif
    coro_set_running(coro, 0);
#if LE_HAS_INTERPRETER_FRAME
    suspended = result != NULL && LE_GEN_PAUSED(gen->gi_frame_state);
#elif LE_HAS_FRAME_STATE
    suspended = result != NULL && f->f_state == FRAME_SUSPENDED;
#else
    suspended = result != NULL && f->f_stacktop != NULL;
#endif
    if ((lv = level_holding(slot, f)) != NULL)
        lv->suspended = suspended;
    if (!suspended) {
        coro_finish(coro);
        Py_DECREF(f);
        return result;
    }
    Py_CLEAR(f->f_back);
    Py_DECREF(f);
    suspended_coro = coro;
    suspended_value = result;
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
    suspended_coro = suspended_value = NULL;
}

/***************************************************************/
/* Handing a running compiled frame to ceval (le_hand_off): the return
   address of the call it waits in is replaced by le_handoff_stub
   (x64/iprocessor.c), the original kept here. When the call returns
   to the stub, le_handoff_returned builds the frame CPython would have
   from the call's map (frames.h:locals_map_s), with the call's result
   where the map's 'resume' says, lets go of what the compiled frame
   holds, runs ceval on it as psyco_resume_run does, and returns ceval's
   result to the frame's caller as the frame's own return would. Where
   the call fails, or the map can't give a value ceval needs, the frame
   goes on compiled. Frames with frames inlined in them at the call, and
   generators' bodies, are not handed over. */

/* the hand-off whose stub is in the word at 'at', or NULL */
static handoff_t *
handoff_at(code_t **at)
{
    int i;
    for (i = 0; i < nhandoffs; i++)
        if (handoffs[i].at == at)
            return &handoffs[i];
    return NULL;
}

/* the hand-off whose call returned with stack pointer 'sp', or NULL */
static handoff_t *
handoff_returned_at(long *sp)
{
    int i;
    for (i = 0; i < nhandoffs; i++)
        if (handoffs[i].sp == sp)
            return &handoffs[i];
    return NULL;
}

DEFINEFN code_t *
le_handoff_original(code_t **at)
{
    handoff_t *h;
    if (*at != le_handoff_stub)
        return *at;
    h = handoff_at(at);
    return h != NULL ? h->ret : *at;
}

/* the frame whose own slot is 'own' waits in the call whose map is 'map',
   whose return address is in the word at 'at' */
static void
handoff_add(stack_frame_info_t **slot, stack_frame_info_t **own,
            FrameRuntime *run, struct locals_map_s *map, code_t **at, long *sp,
            long ret_below, stack_frame_info_t *levels)
{
    handoff_t *h;
    int k, depth = levels == NULL ? 0 : finfo_inlined_count(levels);
    if (handoff_only != NULL &&
        (slot != NULL ? (*slot)->co : run->psy_code) != handoff_only) {
        /* or one of the frames inlined in it */
        for (k = 1; k <= depth; k++)
            if ((finfo_last(levels) + 1 - k)->co == handoff_only)
                break;
        if (k > depth)
            return;
    }
    if (map == NULL || map->resume == LM_RESUME_NONE || at == NULL ||
        *at == le_handoff_stub ||
        (slot != NULL && hidden_frames != NULL && is_hidden(slot)))
        return;
    /* an inlined frame's globals are known as it compiles, but for
       uncommon cases (finfo_inlined) */
    for (k = 1; k <= depth; k++)
        if ((finfo_last(levels) + 1 - k)->globals == NULL ||
            (finfo_last(levels) + 1 - k)->own_locals == NULL)
            return;
    if (nhandoffs == handoffs_size) {
        int size = handoffs_size == 0 ? 8 : 2 * handoffs_size;
        handoff_t *t = PyMem_Realloc(handoffs, size * sizeof(handoff_t));
        if (t == NULL)
            return; /* the frame goes on compiled */
        handoffs = t;
        handoffs_size = size;
    }
    h = &handoffs[nhandoffs++];

    h->at = at;
    h->sp = sp;
    h->ret = *at;
    h->slot = slot;
    h->own = own;
    h->run = run;
    h->map = map;
    h->ret_below = ret_below;
    h->levels = levels;
    h->depth = depth;
    *at = le_handoff_stub;
}

/* the map of the C call of the innermost frame of entry 'e', whose slot
   is 'own', or NULL; '*ret_below' where the frame keeps its return
   address, '*levels' the record of the frames inlined in it, or NULL */
static struct locals_map_s *
entry_call_map(run_entry_t *e, stack_frame_info_t **own, long *ret_below,
               stack_frame_info_t **levels)
{
    struct locals_map_s *map;
    stack_frame_info_t *rec = slot_record(own);
    if (e->call == NULL || (rec != NULL && finfo_is_call(rec)))
        return NULL;
    map = psyco_note_at(le_handoff_original((code_t **)e->call));
    if (map == NULL || map->inlined != rec)
        return NULL;
    *levels = rec;
    *ret_below = rec != NULL ? rec->ret_below : map->ret_below;
    if ((stack_frame_info_t **)(e->call[1] + *ret_below) != own)
        return NULL;
    return map;
}

/* every compiled frame of the run of entry 'e' that can go on in ceval */
static void
handoff_run_frames(run_entry_t *e)
{
    FrameRuntime *fr = e->fr;
    stack_frame_info_t **caller = NULL, **own = fr->root, **next;
    struct locals_map_s *map;

    if (fr->resumed || own == &psyco_no_frames)
        return;
    for (;;) {
        stack_frame_info_t *rec = slot_record(own);
        if (rec != NULL && finfo_is_call(rec)) {
            next = psyco_next_stack_frame(own);
            /* a compiled call, the frames inlined in the caller in the
               record after the callee's entry */
            if (!rec->on_gen_frame && gen_frame_at(own) == NULL &&
                le_gen_seg_at(next) == NULL) {
                /* the callee in a C call keeps its return address where
                   that call's map says: a note in its slot may be old */
                code_t **at;
                long below;
                stack_frame_info_t *inner;
                stack_frame_info_t *levels =
                    rec == finfo_last(rec) ? NULL : rec;
                map = entry_call_map(e, next, &below, &inner);
                at = map != NULL ? (code_t **)((char *)next - below)
                                 : return_address(next, rec);
                /* below the innermost call the stack is dead */
                if (at != NULL && e->call != NULL && (long *)at < e->call)
                    at = NULL;
                if (at != NULL && *at == rec->ret_addr)
                    handoff_add(caller, own, fr, rec->back_locals, at,
                                (long *)next, rec->ret_below, levels);
            }
            caller = own;
            own = next;
            continue;
        }
        /* the innermost, in a C call */
        {
            long below;
            stack_frame_info_t *levels;
            map = entry_call_map(e, own, &below, &levels);
            if (map != NULL)
                handoff_add(caller, own, fr, map, (code_t **)e->call,
                            e->call + 1, below, levels);
        }
        return;
    }
}

DEFINEFN void
le_hand_off_thread(le_thread_state *t)
{
    run_entry_t e;
    bool found;
    for (found = run_entry_first(t, &e); found; found = run_entry_next(&e))
        handoff_run_frames(&e);
}

DEFINEFN void
le_hand_off_code(PyCodeObject *co)
{
    handoff_only = co;
    le_hand_off_thread(le_thread_state_get());
    handoff_only = NULL;
}

DEFINEFN void
le_hand_off_all(void)
{
    le_thread_state *t;
    for (t = le_thread_state_next(NULL); t != NULL;
         t = le_thread_state_next(t))
        le_hand_off_thread(t);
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

/* the map's values ceval goes on with, new references in 'values': the
   frame's locals, then its first 'kept' stack items, which may be NULL.
   False if one can't be had, none taken then. */
static bool
handoff_values(struct locals_map_s *map, stack_frame_info_t **own,
               PyObject **values, int nlocals, int kept)
{
    char *data = (char *)own - map->below;
    long *p = map->items;
    int i, n = map->nvalues + map->func + map->nextra + kept, k = 0;
    bool ok = true;
    PyObject *t, *v, *tb;
    if (map->nvalues != nlocals)
        return false;
    PyErr_Fetch(&t, &v, &tb);
    for (i = 0; i < n && ok; i++) {
        vinfo_t *vi = lm_vinfo(&p, map->below);
        bool stack = i >= map->nvalues + map->func + map->nextra;
        PyObject *o = NULL;
        if (i >= map->nvalues && !stack) {
            vinfo_xdecref(vi, NULL);
            continue;
        }
        if (vi == NULL)
            ok = !stack;
        else if (is_compiletime(vi->source)) {
            o = (PyObject *)CompileTime_Get(vi->source)->value;
            Py_XINCREF(o);
        }
        else if (is_runtime(vi->source)) {
            o = (PyObject *)direct_read_vinfo(vi, data);
            Py_XINCREF(o);
        }
        else if ((o = direct_xobj_vinfo(vi, data)) == NULL) {
            PyErr_Clear();
            ok = false;
        }
        vinfo_xdecref(vi, NULL);
        values[k++] = o;
    }
    PyErr_Restore(t, v, tb);
    if (!ok)
        for (i = 0; i < k; i++) Py_XDECREF(values[i]);
    return ok;
}

/* what ceval goes on with in one level of a hand-off */
typedef struct {
    struct locals_map_s *map;
    PyCodeObject *co;
    PyObject *globals;
    PyFunctionObject *func;
    int nlocals, nstack;
    PyObject **values; /* the locals, then 'nstack' stack items */
    struct resume_s *st;
    int call_units; /* a level out from the innermost: its call's units */
} handoff_level_t;

/* the place ceval goes on from in a level whose map is 'map' */
static int
handoff_lasti(struct locals_map_s *map, PyCodeObject *co)
{
    int at = map->resume_at;
    if (map->resume == LM_RESUME_AFTER)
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

/* the state for inlined level 'level' of the frame whose own slot is
   'own': its frame object if one was asked for while it ran, else a new
   frame; NULL if there is no memory */
static struct resume_s *
level_begin(stack_frame_info_t **own, int level, handoff_level_t *lv,
            PyObject *builtins)
{
    frame_level_t *kept = level_find_slot((own), level);
    struct resume_s *st =
        PyMem_Malloc(sizeof(struct resume_s) +
                     (lv->nlocals + lv->nstack) * sizeof(PyObject *));
    if (st == NULL)
        return NULL;
    memset(st, 0, offsetof(struct resume_s, values));
    if (kept != NULL && !kept->resumed && !kept->gen &&
        le_pyframe_code(kept->frame) == lv->co) {
        st->inline_lv = kept;
        st->f = level_resume(kept, &st->keep_locals);
        Py_INCREF(st->f);
        le_frame_set_builtins(le_frame_of(st->f), builtins);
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
    }
}

DEFINEFN le_handoff_return_t
le_handoff_returned(long *sp, long *saved, long k)
{
    le_handoff_return_t r;
    handoff_t h, *hp = handoff_returned_at(sp);
    long *rax = &saved[LE_RETURN_PARTS];
    PyObject *result = NULL, *exc[3] = {NULL, NULL, NULL};
    le_frame_rec_t **word = NULL;
    PyThreadState *ts = PyThreadState_GET();
    handoff_level_t lv[LE_INLINE_DEPTH + 1];
    struct locals_map_s *inner;
    le_frame_t *orig;
    int i, j, d;
    bool raised;
    if (hp == NULL)
        psyco_fatal_msg("a hand-off's call returned unknown");
    h = *hp;
    *hp = handoffs[--nhandoffs];
    d = h.depth;
    inner = d == 0 ? h.map : (finfo_last(h.levels) + 1 - d)->own_locals;
    saved[LE_RETURN_PARTS + 1] = (long)sp;
    r.r10 = (long)h.ret;
    r.target =
        k == 0 ? h.ret
               : LE_RETURN_SLOTS_OF(psyco_call_record_at(h.ret))->slot[k - 1];
    /* an error, a compiled callee's in its error context, a C
       function's as 0 (or -1 from the eval breaker's handler), is
       raised in the innermost frame by ceval, as CPython's call raises
       it there */
    raised = k == LE_RETURN_ERROR ||
             (inner->resume == LM_RESUME_AFTER ? k == 0 && *rax == 0
                                               : (int)*rax != 0);
    if (raised) {
        if (!PyErr_Occurred())
            return r;
        PyErr_Fetch(&exc[0], &exc[1], &exc[2]);
    }

    /* each level's values, the machine frame's (level 0) first */
    memset(lv, 0, (d + 1) * sizeof(handoff_level_t));
    for (j = 0; j <= d; j++) {
        handoff_level_t *l = &lv[j];
        int kept;
        if (j == 0) {
            l->map = h.map;
            if (h.slot != NULL) {
                l->co = (*h.slot)->co;
                l->globals = (*h.slot)->globals != NULL ? (*h.slot)->globals
                                                        : h.run->psy_globals;
                l->func = record_function(h.slot, 0);
            }
            else {
                l->co = h.run->psy_code;
                l->globals = h.run->psy_globals;
                l->func = h.run->frame != NULL
                              ? le_frame_function(h.run->frame)
                              : h.run->func;
            }
        }
        else {
            stack_frame_info_t *e = finfo_last(h.levels) + 1 - j;
            l->map = e->own_locals;
            l->co = e->co;
            l->globals = e->globals;
            l->func = e->func;
        }
        kept = l->map->resume_kept;
        l->nlocals = le_code_nlocalsplus(l->co);
        l->nstack =
            kept + (j == d && !raised && l->map->resume == LM_RESUME_AFTER);
        l->values =
            PyMem_Malloc((l->nlocals + l->nstack + 1) * sizeof(PyObject *));
        if (l->values == NULL ||
            !handoff_values(l->map, h.own, l->values, l->nlocals, kept)) {
            PyMem_Free(l->values);
            l->values = NULL;
            /* the frame goes on compiled */
            handoff_levels_free(lv, j);
            if (raised)
                PyErr_Restore(exc[0], exc[1], exc[2]);
            return r;
        }
    }
    if (lv[d].nstack > lv[d].map->resume_kept) {
        /* a compiled callee's return is in its context k, which may be a
           shape: a call from C has no slots, and returns an object */
        le_call_record_t *rec =
            h.sp == (long *)h.at + 1 ? NULL : psyco_call_record_at(h.ret);
        le_returns_t *callee =
            rec == NULL ? NULL : LE_RETURN_SLOTS_OF(rec)->callee;
        if (callee == NULL || k >= callee->count || callee->shapes[k] == NULL)
            result = (PyObject *)*rax;
        else {
            long parts[LE_RETURN_PARTS];
            for (i = 0; i < LE_RETURN_PARTS; i++)
                parts[i] = saved[LE_RETURN_PARTS - 1 - i];
            result = le_return_box(callee->shapes[k], parts);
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
    if (h.map->word >= 0)
        word = (le_frame_rec_t **)((char *)h.own - h.map->below + h.map->word);
    /* nothing can fail from here: the frames are ceval's */
    for (j = 0; j <= d; j++) {
        PyObject *builtins = handoff_builtins(lv[j].globals, lv[j].func);
        lv[j].st =
            j == 0 ? resume_begin_at(h.slot, h.run, lv[0].co, lv[0].globals,
                                     builtins, lv[0].nlocals + lv[0].nstack,
                                     RESUME_THREAD_FRAME, d == 0)
                   : level_begin(h.own, j, &lv[j], builtins);
        if (lv[j].st == NULL)
            break;
    }
    for (i = 0; i < h.map->nowned; i++) {
        long key;
        void *value;
        if (lm_word(h.map->owned[i], h.own, &key, &value))
            Py_XDECREF((PyObject *)value);
    }
    /* no walk goes into the calls the frame made: one from ceval's calls
       starts at the frame's own return address, with its caller's frame
       base above it, as at a call the frame's caller makes */
    *h.own = (stack_frame_info_t *)-1;
    le_thread_state_get()->current_frame =
        (uintptr_t)((char *)h.own - h.ret_below + sizeof(long));
    if (j <= d) {
        PyErr_NoMemory();
        for (i = 0; i < 3; i++) Py_XDECREF(exc[i]);
        handoff_levels_free(lv, d);
        result = NULL;
        goto returned;
    }
    /* filled outermost first: a frame on the thread's data stack is
       popped by ceval before the next out */
    for (j = 0; j <= d; j++) {
        handoff_level_t *l = &lv[j];
        struct resume_s *st = l->st;
        int n = l->nlocals + l->nstack;
        for (i = 0; i < n; i++) {
            PyObject *v = l->values[i];
            /* a record yield from steps: ceval steps its real generator */
            if (v != NULL && Py_TYPE(v) == &le_gen_record_type) {
                l->values[i] = le_gen_record_real(v);
                Py_DECREF(v);
                if (l->values[i] == NULL)
                    OUT_OF_MEMORY();
            }
        }
        memcpy(st->values, l->values, n * sizeof(PyObject *));
        PyMem_Free(l->values);
        l->values = NULL;
        st->nvalues = n;
        if (j == d) {
            st->throwflag = raised;
            memcpy(st->exc, exc, sizeof exc);
        }
#if !LE_HAS_EXCEPTION_TABLE
        for (i = 0; i < l->map->nblocks; i++)
            psyco_resume_block(st, l->map->blocks[3 * i],
                               l->map->blocks[3 * i + 1],
                               l->map->blocks[3 * i + 2]);
#endif
        if (!resume_fill(st, handoff_lasti(l->map, l->co), l->nstack)) {
            if (d == 0) {
                result = NULL;
                goto returned;
            }
            OUT_OF_MEMORY();
        }
#if LE_HAS_FRAME_INSTR_PTR
        if (j < d) {
            /* seen at its call, as CPython's frame is while the callee
               runs, until it goes on after it */
            le_code_t c = le_code(l->co);
            int next = l->map->resume_at + LE_UNIT, p = next;
            le_prev(c, &p);
            while (le_op(c, p) == EXTENDED_ARG) p += LE_UNIT;
            l->call_units = (next - p) / LE_UNIT;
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
    for (j = 0; j < d; j++)
        lv[j].st->frame->previous = j == 0 ? orig : lv[j - 1].st->frame;
#else
    for (j = 1; j <= d; j++) {
        PyFrameObject *back = lv[j].st->f->f_back;
        Py_INCREF(lv[j - 1].st->f);
        lv[j].st->f->f_back = lv[j - 1].st->f;
        Py_XDECREF(back);
    }
#endif
    for (j = d; j >= 0; j--) {
        if (j < d) {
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
        result = resume_eval(lv[j].st);
    }
returned:
    /* the machine frame ends here, not at its own exits: its frame
       objects are ceval's, and its record goes */
    if (word != NULL && *word != NULL) {
        le_frame_take_ownership(word, -1);
        le_frame_release(word);
    }
    *rax = (long)result;
    /* the frame returns as its own return would, its arguments popped:
       an object in its code's object context, an error in the error
       context */
    r.r10 = *(long *)((char *)h.own - h.ret_below);
    r.target = (code_t *)r.r10;
    k = result == NULL ? LE_RETURN_ERROR
                       : le_returns_object(le_returns_of(lv[0].co));
    if (k > 0)
        r.target =
            LE_RETURN_SLOTS_OF(psyco_call_record_at(r.target))->slot[k - 1];
    saved[LE_RETURN_PARTS + 1] = (long)h.own;
    return r;
}
