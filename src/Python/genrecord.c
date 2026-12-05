/*
 * Generator blocks (genrecord.h). A generator that only compiled code can
 * reach is a virtual object there (psyfunc.c:psyco_vgen_start), whose
 * paused state between steps is a compact block (compact.h) of the
 * generator layout: after the block's head and meta, its record, laid out
 * as a generator, so that the same compiled entries run its frame as a
 * generator's (psyfunc.c:gen_send). The record has a header of its own
 * type, never deallocated, so that a run-time type test tells a record a
 * frame word holds. Compiled code holds the block as it holds a compact
 * instance: its locals aren't counted, a frame word holding it is a link
 * (pycompiler.c:records_held), and as the last goes the block is closed
 * as CPython closes a generator whose last reference goes, then freed
 * (block_close). Anything else that needs the generator gives the block a
 * face: a real generator made of the record, in the state it is in, its
 * frame moved there, which the block forwards to from then on. A block
 * paused at a yield from that steps another names it in its record's
 * gi_weakreflist (pycompiler.c:chain_word_store), so that a step of the
 * chain's top can step its innermost directly
 * (eval_hook.c:le_gen_chain_send_status).
 */
#include "genrecord.h"
#include "../vcompiler.h"
#include "pycinternal.h"
#include "../bytecode.h"
#include "../compact.h"
#include "../mechanisms/frames.h"
#include "../mechanisms/store_gc.h"
#include "pyruntime.h"
#include "../segments.h"
#include "../processor.h"
#include "../codegen.h"
#include "../codemanager.h"
#include "../mechanisms/tracing.h"
#include "../mechanisms/recursion.h"

PyAPI_FUNC(PyObject *)
    _PyErr_FormatFromCause(PyObject *exception, const char *format, ...);

#if ALL_CHECKS
DEFINEVAR long le_stat_gen_records[6];
#endif

/* a record's references: never all dropped, as its block's life is
   counted by the compact heap */
#define RECORD_REFS ((Py_ssize_t)1 << 29)

static int
record_type_ready(void);

static const le_block_ops_t block_ops;

/* a record's size in bytes, for a generator of 'co' */
static size_t
record_size(PyCodeObject *co)
{
#if LE_HAS_INTERPRETER_FRAME
    return (size_t)_PyObject_VAR_SIZE(&le_gen_record_type,
                                      co->co_nlocalsplus + co->co_stacksize);
#else
    (void)co;
    return (size_t)le_gen_record_type.tp_basicsize;
#endif
}

DEFINEFN le_layout_t *
le_gen_block_layout(PyCodeObject *co)
{
    size_t words =
        (record_size(co) + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    return le_layout_words(&le_gen_record_type, (Py_ssize_t)words, &block_ops);
}

/* the record's header, as a generator's, of the record's type, in a new
   block, whose slots are clear */
static void
record_init(le_gen_record_t *r)
{
    ((PyObject *)r)->ob_type = &le_gen_record_type;
    ((PyObject *)r)->ob_refcnt = RECORD_REFS;
    LE_STAT(le_stat_gen_records[0]++);
}

static int
words_escape(le_frame_t *f);
static void
word_clear(PyObject *o);

#if LE_HAS_INTERPRETER_FRAME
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

/* the frame's function, borrowed */
static PyFunctionObject *
frame_func(le_frame_t *f)
{
#if LE_HAS_FRAME_STACKREFS
    return (PyFunctionObject *)PyStackRef_AsPyObjectBorrow(f->f_funcobj);
#elif LE_HAS_FRAME_FUNCOBJ
    return (PyFunctionObject *)f->f_funcobj;
#else
    return f->f_func;
#endif
}

/* the frame's code, the reference it holds taken (NULL for none) */
static PyObject *
frame_code_take(le_frame_t *f)
{
    PyObject *code;
#if LE_HAS_FRAME_STACKREFS
    if (PyStackRef_IsNull(f->f_executable))
        return NULL;
    code = PyStackRef_AsPyObjectSteal(f->f_executable);
    f->f_executable = PyStackRef_NULL;
#elif LE_HAS_FRAME_EXECUTABLE
    code = f->f_executable;
    f->f_executable = NULL;
#else
    code = (PyObject *)f->f_code;
    f->f_code = NULL;
#endif
    return code;
}

/* its locals and stack; a running frame's stack is compiled code's
   (LE_HAS_RUNNING_STACK_HIDDEN: depth -1) */
static int
frame_nwords(le_frame_t *f)
{
    int depth = le_frame_stack_depth(f);
    return LE_FRAME_CODE(f)->co_nlocalsplus + (depth > 0 ? depth : 0);
}

DEFINEFN le_compact_t *
le_gen_block_new(PyObject *func, long start, long nstack, le_layout_t *layout)
{
    PyCodeObject *co = (PyCodeObject *)((PyFunctionObject *)func)->func_code;
    le_compact_t *c = LeBlock_New(layout);
    le_gen_record_t *r;
    long i;
    if (c == NULL)
        return NULL;
    r = LE_GEN_RECORD(c);
    record_init(r);
    r->gi_frame_state = FRAME_CREATED;
    le_frame_init_gen(le_record_frame(r), (PyFunctionObject *)func, (int)start,
                      LE_FRAME_OWNED_BY_RECORD);
    for (i = 0; i < nstack; i++)
        le_frame_word_put(le_record_frame(r), co->co_nlocalsplus + i, NULL);
    le_gen_frame_set_depth(le_record_frame(r), (int)nstack);
    return c;
}

DEFINEFN uintptr_t *
le_gen_record_template(PyCodeObject *co, long start, long nstack,
                       size_t *nwords, long at[4], bool *code_ref)
{
    size_t n = (record_size(co) + sizeof(uintptr_t) - 1) / sizeof(uintptr_t);
    uintptr_t *w = PyMem_Calloc(n, sizeof(uintptr_t));
    PyFunctionObject func;
    Py_ssize_t refs = Py_REFCNT(co);
    le_gen_record_t *r = (le_gen_record_t *)w;
    le_frame_t *f;
    long i;
    if (w == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    /* a function of no globals or builtins, whose own words are cleared
       below */
    memset(&func, 0, sizeof func);
    Py_SET_TYPE((PyObject *)&func, &PyFunction_Type);
    Py_SET_REFCNT((PyObject *)&func, 1 << 20);
    func.func_code = (PyObject *)co;
    ((PyObject *)r)->ob_type = &le_gen_record_type;
    ((PyObject *)r)->ob_refcnt = RECORD_REFS;
    r->gi_frame_state = FRAME_CREATED;
    f = le_record_frame(r);
    le_frame_init_gen(f, &func, (int)start, LE_FRAME_OWNED_BY_RECORD);
    for (i = 0; i < nstack; i++)
        le_frame_word_put(f, co->co_nlocalsplus + i, NULL);
    le_gen_frame_set_depth(f, (int)nstack);
    *code_ref = Py_REFCNT(co) != refs;
    if (*code_ref)
        Py_DECREF(co);
    at[0] = (long)((char *)&f->LE_FRAME_CODE_WORD - (char *)r);
#if LE_HAS_FRAME_STACKREFS || LE_HAS_FRAME_FUNCOBJ
    at[1] = (long)((char *)&f->f_funcobj - (char *)r);
#else
    at[1] = (long)((char *)&f->f_func - (char *)r);
#endif
    at[2] = (long)((char *)&f->f_globals - (char *)r);
    at[3] = (long)((char *)&f->f_builtins - (char *)r);
    for (i = 1; i < 4; i++) memset((char *)r + at[i], 0, sizeof(uintptr_t));
    *nwords = n;
    return w;
}

/* the instructions before RETURN_GENERATOR: MAKE_CELL, COPY_FREE_VARS */
DEFINEFN int
le_gen_record_start(PyObject *rec, PyObject *func)
{
    le_frame_t *f = &*le_record_frame((le_gen_record_t *)rec);
    PyCodeObject *co = LE_FRAME_CODE(f);
    le_code_t c = le_code(co);
    int pos, i;
    (void)func; /* the frame holds it */
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        if (in.op == RETURN_GENERATOR)
            break;
        if (in.op == MAKE_CELL) {
            PyObject *cell = PyCell_New(LE_FRAME_WORD(f, in.arg));
            if (cell == NULL)
                return -1;
            le_frame_word_set(f, in.arg, cell);
        }
        else if (in.op == COPY_FREE_VARS) {
            PyObject *closure = frame_func(f)->func_closure;
            int ofs = co->co_nlocalsplus - in.arg;
            for (i = 0; i < in.arg; i++)
                le_frame_word_put(f, ofs + i,
                                  Py_NewRef(PyTuple_GET_ITEM(closure, i)));
        }
        pos = in.next;
    }
    return 0;
}

/* The frame object 'fo', a view of the record's frame 'f', takes the frame
   as its own, as frameobject.c's take_ownership does when a frame it
   outlives is cleared: its words, locals mapping and function move to it;
   the record keeps its code. A place before the first traceable
   instruction becomes that one, and the frame's caller, if it is still
   linked, becomes the frame object's. */
static void
frame_give(PyFrameObject *fo, le_frame_t *f)
{
    le_frame_t *own = (le_frame_t *)fo->_f_frame_data, *p;
    PyCodeObject *co = LE_FRAME_CODE(f);
    int k, n = frame_nwords(f);
    if (fo->f_back == NULL) {
        for (p = f->previous; p != NULL && !le_frame_complete(p);)
            p = p->previous;
        if (p != NULL) {
            fo->f_back = (PyFrameObject *)Py_XNewRef(le_frame_object(p));
            psyco_frame_stands(fo->f_back);
        }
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
        word_clear(le_frame_word_take(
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

#if LE_HAS_GEN_CLOSE_UNRUN
/* CPython closes a generator paused at a yield in no try block of the
   body's own (the one around the body is PEP 479's) without running it,
   unless a tool would see the unwinding (block_close). A block closes so
   only while no tool is on at all; otherwise its face is made and
   CPython chooses. */
static bool
closes_unrun(PyCodeObject *co, le_instr_t in)
{
    if (le_monitoring_on(PyThreadState_GET()) || le_code_monitored(co))
        return false;
    return in.op == RESUME && (in.arg & RESUME_OPARG_DEPTH1_MASK) != 0;
}
static bool
record_closes_unrun(le_gen_record_t *r)
{
    le_frame_t *f = le_record_frame(r);
    PyCodeObject *co = LE_FRAME_CODE(f);
    return closes_unrun(
        co, le_instr(le_code(co), (int)((char *)LE_FRAME_PLACE(f) -
                                        (char *)_PyCode_CODE(co))));
}
#endif

/* whether word k of the frame 'f' is a record: one its body steps by
   yield from, held there while it is paused (pycompiler.c:yield_resumable) */
static bool
word_is_record(le_frame_t *f, int k)
{
    PyObject *o;
#if LE_HAS_TAGGED_LASTI
    if ((f->localsplus[k].bits & Py_INT_TAG) == Py_INT_TAG)
        return false; /* a handler's lasti */
#endif
    o = LE_FRAME_WORD(f, k);
    return o != NULL && Py_TYPE(o) == &le_gen_record_type;
}

/* the records in the stack of the frame 'f' given faces, which the frame
   holds in their place, so that a generator made of the frame holds only
   real ones; -1 with an exception */
static int
words_escape(le_frame_t *f)
{
    int k, n = frame_nwords(f);
    for (k = LE_FRAME_CODE(f)->co_nlocalsplus; k < n; k++)
        if (word_is_record(f, k)) {
            PyObject *gen = le_gen_record_take(LE_FRAME_WORD(f, k));
            if (gen == NULL)
                return -1;
            le_frame_word_put(f, k, gen);
        }
    return 0;
}

/* The face of the record 'r', of the function 'func', in the state
   'state', paused or new, or running where ceval goes on with it: a
   generator of its own, the record's frame moved into it, its words,
   function and code, and any frame object that is a view of it. The
   record is left holding nothing. A new reference, or NULL with an
   exception. */
static PyObject *
face_of(le_gen_record_t *r, PyFunctionObject *func, int8_t state)
{
    le_frame_t *f = le_record_frame(r), *g;
    PyThreadState *ts = PyThreadState_GET();
    PyGenObject *gen;
    int n;
    le_gen_chain_known = NULL;
    if (words_escape(f) < 0)
        return NULL;
    gen = (PyGenObject *)le_gen_make(func);
    if (gen == NULL)
        return NULL;
    gen->gi_exc_state = r->gi_exc_state;
    r->gi_exc_state.exc_value = NULL;
    r->gi_exc_state.previous_item = NULL;
    if (ts->exc_info == &r->gi_exc_state)
        ts->exc_info = &gen->gi_exc_state;
    gen->gi_frame_state = state;
    g = (le_frame_t *)((char *)gen + offsetof(PyGenObject, gi_iframe));
    n = frame_nwords(f);
    memcpy(g, f, (char *)&f->localsplus[n] - (char *)f);
#if LE_HAS_FRAME_STACKREFS
    g->stackpointer = g->localsplus + (f->stackpointer - f->localsplus);
#endif
    g->owner = FRAME_OWNED_BY_GENERATOR;
    if (g->frame_obj != NULL)
        g->frame_obj->f_frame = g;
    /* the record keeps nothing */
    memset(f, 0, (char *)&f->localsplus[n] - (char *)f);
    /* but its code, borrowed, which compiled code reads before it sees
       the record has its face */
#if LE_HAS_FRAME_STACKREFS || LE_HAS_FRAME_EXECUTABLE
    f->f_executable = g->f_executable;
#else
    f->f_code = g->f_code;
#endif
    r->gi_frame_state = FRAME_CLEARED;
    r->gi_weakreflist = NULL; /* the chain word: steps go to the face */
    PyObject_GC_Track(gen);
    return (PyObject *)gen;
}

/* a generator of 'func' that has ended, a new reference: the face of a
   record of it that has ended, its words long freed */
static PyObject *
ended_face(PyFunctionObject *func)
{
    PyGenObject *gen = (PyGenObject *)le_gen_make(func);
    if (gen == NULL)
        return NULL;
    le_frame_init_gen(
        (le_frame_t *)((char *)gen + offsetof(PyGenObject, gi_iframe)), func,
        0, FRAME_OWNED_BY_GENERATOR);
    gen->gi_frame_state = LE_GEN_ENDED_STATE;
    PyObject_GC_Track(gen);
    return (PyObject *)gen;
}

/* the face of the live record 'r', made now, a new reference: an ended
   one is a generator of 'func' that has ended (None where 'func' is NULL:
   only the word that held it until END_SEND pops it can still see it,
   which nothing reads) */
static PyObject *
record_face(le_gen_record_t *r, PyFunctionObject *func)
{
    le_frame_t *f = le_record_frame(r);
    if (*le_gen_seg_word(r) != NULL) /* it may hold a segment */
        le_gen_seg_spill((PyObject *)r);
    if (r->gi_frame_state < FRAME_CLEARED) {
        LE_STAT(le_stat_gen_records[1]++);
        return face_of(r, frame_func(f), r->gi_frame_state);
    }
    if (func == NULL)
        return Py_NewRef(Py_None);
    LE_STAT(le_stat_gen_records[4]++);
    return ended_face(func);
}

/* A run of the record's body from compiled code that did not pause in
   the usual way, ended: as le_gen_record_finish */
static PyObject *
record_finish(PyThreadState *ts, le_gen_record_t *r, PyObject *result,
              int *paused)
{
    *paused = 0;
    le_gen_frame_end(le_record_frame(r), result);
    ts->exc_info = r->gi_exc_state.previous_item;
    r->gi_exc_state.previous_item = NULL;
    if (LE_GEN_PAUSED(r->gi_frame_state)) {
        le_record_frame(r)->previous = NULL;
        *paused = 1;
        return result;
    }
#if LE_HAS_FINISHED_GENERATOR_UNLINKED
    le_record_frame(r)->previous = NULL;
#endif
#if !LE_HAS_OPCODE_CALL_INTRINSIC_1
    /* PEP 479, as gen_send_ex2 does it once the frame is left */
    if (result == NULL && PyErr_ExceptionMatches(PyExc_StopIteration))
        _PyErr_FormatFromCause(PyExc_RuntimeError, "%s",
                               LE_MSG_GENERATOR_STOP_ITERATION);
#endif
    r->gi_frame_state = FRAME_CLEARED;
#if LE_HAS_EVAL_FRAME_POPS
    /* ceval's clear_gen_frame */
    le_frame_clear(le_record_frame(r));
    Py_CLEAR(r->gi_exc_state.exc_value);
#else
    /* gen_send_ex2's */
    Py_CLEAR(r->gi_exc_state.exc_value);
    le_frame_clear(le_record_frame(r));
#endif
    le_record_frame(r)->previous = NULL;
    return result;
}

DEFINEFN PyObject *
le_gen_record_finish(PyThreadState *ts, PyObject *rec, PyObject *result,
                     int *paused)
{
    return record_finish(ts, (le_gen_record_t *)rec, result, paused);
}

DEFINEFN int
le_gen_record_ran_in_ceval(PyObject *rec)
{
    return le_record_frame((le_gen_record_t *)rec)->owner ==
           FRAME_OWNED_BY_GENERATOR;
}

DEFINEFN int
le_gen_record_after_ceval(PyObject *rec)
{
    le_gen_record_t *r = (le_gen_record_t *)rec;
    le_frame_t *f = le_record_frame(r);
    PyObject *gen;
    f->owner = LE_FRAME_OWNED_BY_RECORD;
    if (r->gi_frame_state == FRAME_CLEARED && LE_FRAME_CODE(f) != NULL) {
        /* ended there: CPython's clear released what the frame held but
           left it pointing at it */
        int k, n = LE_FRAME_CODE(f)->co_nlocalsplus;
        for (k = 0; k < n; k++) le_frame_word_put(f, k, NULL);
        le_gen_frame_set_depth(f, 0);
        f->f_locals = NULL;
        f->frame_obj = NULL;
        (void)frame_func_take(f);
#if !LE_HAS_GEN_KEEPS_CODE
        /* its code too, which the record drops as it closes */
        Py_INCREF(LE_FRAME_CODE(f));
#endif
    }
    if (!LE_GEN_PAUSED(r->gi_frame_state) || f->frame_obj == NULL)
        return 0;
    /* a frame object ceval made: a paused record has none */
    gen = le_gen_record_real(rec);
    if (gen == NULL)
        return -1;
    Py_DECREF(gen);
    return 0;
}

DEFINEFN PyGenObject *
le_gen_record_escape_running(le_frame_t *f)
{
    le_gen_record_t *r = le_frame_record(f);
    LE_STAT(le_stat_gen_records[3]++);
    le_gen_chain_known = NULL;
    /* ceval goes on with the frame in place, the record as its generator,
       its exception state in the thread's chain already, its stack still
       compiled code's; the step's end gives the record back
       (le_gen_record_after_ceval) */
    f->owner = FRAME_OWNED_BY_GENERATOR;
    return r;
}

/* The record 'r' paused on its segment 's' closed there as CPython's
   close and finaliser close it: GeneratorExit raised at its yield
   (segments.c:le_gen_seg_throw), an exception other than that or
   StopIteration, or a yield, written as unraisable, and a body that
   yields let go without running, as CPython's dealloc lets it go. 0 where
   CPython's close does more than that, which its face does: at a yield
   from, whose inner it closes first; at a yield it closes without running
   (LE_HAS_GEN_CLOSE_UNRUN); a tool watching, frame locals made, or the
   recursion limit reached. */
static int
record_seg_close(le_gen_record_t *r, le_gen_seg_t *s)
{
    le_frame_t *f = le_record_frame(r);
    PyCodeObject *co = LE_FRAME_CODE(f);
    PyThreadState *ts = PyThreadState_GET();
    le_call_record_t *yield = psyco_call_record_at(s->call);
    PyFunctionObject *func;
    PyObject *t, *v, *tb, *result;
    le_instr_t in;
    int ended;
    if (yield == NULL || le_tracing_now(ts, co) || le_frame_locals(f) != NULL)
        return 0;
    in = le_instr(le_code(co), yield->lasti + LE_UNIT);
    if (in.op != RESUME || (in.arg & 3) >= 2)
        return 0;
#if LE_HAS_GEN_CLOSE_UNRUN
    if (closes_unrun(co, in))
        return 0;
#endif
    PyErr_Fetch(&t, &v, &tb);
    if (le_recursion_enter(ts)) {
        PyErr_Clear();
        PyErr_Restore(t, v, tb);
        return 0;
    }
    LE_STAT(le_stat_gen_records[2]++);
    func = frame_func(f);
    Py_INCREF(func); /* for the generator an error is written with */
    PyErr_SetNone(PyExc_GeneratorExit);
    result = le_gen_seg_throw((PyObject *)r, s, &ended);
    le_recursion_leave(ts);
    if (result != NULL) {
        Py_DECREF(result);
        if (!ended)
            PyErr_SetString(PyExc_RuntimeError,
                            "generator ignored GeneratorExit");
    }
    else if (PyErr_ExceptionMatches(PyExc_GeneratorExit) ||
             PyErr_ExceptionMatches(PyExc_StopIteration))
        PyErr_Clear();
    if (PyErr_Occurred()) {
#if LE_HAS_GEN_CLOSE_ERROR_MESSAGE
        /* the generator's repr, as CPython's gen_repr writes it, at the
           record's own address: its block's id is gone as it closes */
        PyErr_FormatUnraisable(
            "Exception ignored while closing generator "
            "<generator object %S at %p>",
            func->func_qualname, (void *)r);
#else
        /* written with a generator, a new one of the same function */
        PyObject *et, *ev, *etb, *gen;
        PyErr_Fetch(&et, &ev, &etb);
        gen = ended_face(func);
        if (gen == NULL)
            PyErr_Clear();
        PyErr_Restore(et, ev, etb);
        PyErr_WriteUnraisable(gen != NULL ? gen : Py_None);
        Py_XDECREF(gen);
#endif
    }
    if (!ended) {
        le_gen_seg_spill((PyObject *)r);
        r->gi_frame_state = FRAME_CLEARED;
        le_frame_clear(f);
    }
    Py_DECREF(func);
    PyErr_Restore(t, v, tb);
    return 1;
}

/* Closed as its last reference goes, as CPython drops a generator in the
   same state. Not started, its close only marks it ended, so its frame is
   cleared here; paused, its face is made and dropped, which closes it,
   or on its segment, it is closed there. */
static void
record_close(le_gen_record_t *r)
{
    le_frame_t *f = le_record_frame(r);
    PyObject *code;
    le_gen_seg_t *s = le_gen_seg_paused((PyObject *)r);
    if (s != NULL && record_seg_close(r, s))
        goto closed;
    if (*le_gen_seg_word(r) != NULL) /* it may hold a segment */
        le_gen_seg_spill((PyObject *)r);
    if (r->gi_frame_state == FRAME_CREATED) {
        r->gi_frame_state = FRAME_CLEARED;
        le_frame_clear(f);
    }
#if LE_HAS_GEN_CLOSE_UNRUN
    else if (r->gi_frame_state != FRAME_CLEARED && record_closes_unrun(r)) {
        /* as CPython's close, then its dealloc */
        LE_STAT(le_stat_gen_records[5]++);
        if (LE_HAS_GEN_CLOSE_LOCALS_ONLY)
            frame_clear_locals(f);
        r->gi_frame_state = FRAME_CLEARED;
        le_frame_clear(f);
        Py_CLEAR(r->gi_exc_state.exc_value);
    }
#endif
    else if (r->gi_frame_state != FRAME_CLEARED) {
        PyObject *t, *v, *tb, *gen;
        PyErr_Fetch(&t, &v, &tb);
        LE_STAT(le_stat_gen_records[2]++);
        gen = face_of(r, frame_func(f), r->gi_frame_state);
        if (gen == NULL) {
            PyErr_WriteUnraisable(Py_None);
            r->gi_frame_state = FRAME_CLEARED;
            le_frame_clear(f);
        }
        else
            Py_DECREF(gen); /* the generator's dealloc, which closes it */
        PyErr_Restore(t, v, tb);
        if (gen != NULL)
            return;
    }
closed:
    Py_CLEAR(r->gi_exc_state.exc_value);
    code = frame_code_take(f);
    Py_XDECREF(code);
}

/* the references the record holds, given to 'give', nothing changed */
static void
record_refs(le_gen_record_t *r, void (*give)(PyObject *))
{
    le_frame_t *f = le_record_frame(r);
    PyObject *o;
    int k, n = frame_nwords(f);
    for (k = 0; k < n; k++) {
#if LE_HAS_TAGGED_LASTI
        if ((f->localsplus[k].bits & Py_INT_TAG) == Py_INT_TAG)
            continue;
#endif
        o = LE_FRAME_WORD(f, k);
        if (o != NULL && Py_TYPE(o) != &le_gen_record_type)
            give(o);
    }
    if (f->f_locals != NULL)
        give(f->f_locals);
    if ((o = (PyObject *)frame_func(f)) != NULL)
        give(o);
    if ((o = (PyObject *)LE_FRAME_CODE(f)) != NULL)
        give(o);
    if (r->gi_exc_state.exc_value != NULL)
        give(r->gi_exc_state.exc_value);
}

#else
/* Here a record is a generator holding a frame object, which is linked to
   it as a generator's frame is (f_gen): neither is tracked. A run of its
   body that ends is finished as a generator's (eval_hook.c:
   le_gen_step_end), which lets its frame go (gi_frame NULL). */

/* the instructions before RETURN_GENERATOR: none here, the record's
   frame is made at its call */
DEFINEFN long
le_gen_record_start_unit(PyCodeObject *co, bool *takes_iter)
{
    (void)co;
    *takes_iter = false;
    if (!(le_gen_record_type.tp_flags & Py_TPFLAGS_READY) &&
        record_type_ready() < 0) {
        PyErr_Clear();
        return -1;
    }
    return 0;
}

DEFINEFN le_compact_t *
le_gen_block_new(PyObject *func, long start, long nstack, le_layout_t *layout)
{
    PyFunctionObject *fn = (PyFunctionObject *)func;
    PyCodeObject *co = (PyCodeObject *)fn->func_code;
    PyThreadState *ts = PyThreadState_GET();
    le_compact_t *c;
    le_gen_record_t *r;
    PyFrameObject *f;
    (void)start;
    (void)nstack; /* none: a body takes nothing before its start */
    /* the frame CPython's call makes, with its builtins, and no caller
       until it runs */
    f = le_pyframe_new_by_cpython(ts, co, fn->func_globals);
    if (f == NULL)
        return NULL;
    Py_CLEAR(f->f_back);
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    le_frame_set_builtins(f, fn->func_builtins);
#endif
    PyObject_GC_UnTrack(f);
    c = LeBlock_New(layout);
    if (c == NULL) {
        Py_DECREF(f);
        return NULL;
    }
    r = LE_GEN_RECORD(c);
    record_init(r);
    r->gi_frame = f;
    f->f_gen = (PyObject *)r;
    Py_INCREF(co);
    r->gi_code = (PyObject *)co;
    Py_INCREF(fn->func_name);
    r->gi_name = fn->func_name;
    Py_INCREF(fn->func_qualname);
    r->gi_qualname = fn->func_qualname;
    return c;
}

/* its arguments are in its words: its cells are made, a cell of an
   argument taking the argument's value, and its free variables are its
   function's closure's, as CPython's call fills a new frame */
DEFINEFN int
le_gen_record_start(PyObject *rec, PyObject *func)
{
    le_frame_t *f = le_record_frame((le_gen_record_t *)rec);
    PyCodeObject *co = le_frame_code(f);
    PyObject *closure = ((PyFunctionObject *)func)->func_closure;
    int ncells = le_code_ncells(co), nfrees = le_code_nfrees(co), i;
    for (i = 0; i < ncells; i++) {
        int arg = le_code_cell_arg(co, i);
        PyObject *cell = PyCell_New(arg >= 0 ? LE_FRAME_WORD(f, arg) : NULL);
        if (cell == NULL)
            return -1;
        if (arg >= 0)
            le_frame_word_set(f, arg, NULL);
        le_frame_word_put(f, co->co_nlocals + i, cell);
    }
    for (i = 0; i < nfrees; i++) {
        PyObject *o = PyTuple_GET_ITEM(closure, i);
        Py_INCREF(o);
        le_frame_word_put(f, co->co_nlocals + ncells + i, o);
    }
    return 0;
}

/* the records in the stack of the paused frame 'f' given faces (as
   yield_resumable leaves one a yield from steps), so that a generator
   made of the frame holds only real ones; -1 with an exception */
static int
words_escape(le_frame_t *f)
{
    int k, base = le_code_nlocalsplus(le_frame_code(f));
    int n = base + le_frame_stack_depth(f);
    for (k = base; k < n; k++) {
        PyObject *o = LE_FRAME_WORD(f, k);
        if (o != NULL && Py_TYPE(o) == &le_gen_record_type) {
            PyObject *gen = le_gen_record_take(o);
            if (gen == NULL)
                return -1;
            LE_FRAME_WORD(f, k) = gen;
        }
    }
    return 0;
}

/* The face of the record 'r', in the state it is in, running too: a
   generator of its own holding the record's frame object, which is the
   generator's frame from then on, tracked, and the record's names and
   exception state. The record is left holding nothing. A new reference,
   or NULL with an exception. */
static PyObject *
face_of(le_gen_record_t *r)
{
    PyFrameObject *f = r->gi_frame;
    PyThreadState *ts = PyThreadState_GET();
    PyGenObject *gen;
    bool mid_step;
    PyCodeObject *co = (PyCodeObject *)r->gi_code;
    PyTypeObject *tp = (co->co_flags & CO_COROUTINE)         ? &PyCoro_Type
                       : (co->co_flags & CO_ASYNC_GENERATOR) ? &PyAsyncGen_Type
                                                             : &PyGen_Type;
    le_gen_chain_known = NULL;
    if (f != NULL && !le_frame_is_executing(f) && words_escape(f) < 0)
        return NULL;
    gen = PyObject_GC_New(PyGenObject, tp);
    if (gen == NULL)
        return NULL;
    memcpy((char *)gen + sizeof(PyObject), (char *)r + sizeof(PyObject),
           (size_t)tp->tp_basicsize - sizeof(PyObject));
    gen->gi_weakreflist = NULL; /* a generator's weak references from now */
    mid_step = ts->exc_info == &r->gi_exc_state;
    if (f != NULL) {
        f->f_gen = (PyObject *)gen;
        if (!LE_GC_IS_TRACKED(f))
            PyObject_GC_Track(f);
    }
    memset((char *)r + sizeof(PyObject), 0,
           (size_t)le_gen_record_type.tp_basicsize - sizeof(PyObject));
    if (mid_step) {
        /* made at its pause (pycompiler.c:record_seen_escape), whose end
           compiled code goes on to write in the record, as gen_send_ex
           ends a step: the face is left as that leaves it */
        r->gi_exc_state.previous_item = gen->gi_exc_state.previous_item;
        gen->gi_exc_state.previous_item = NULL;
#if !LE_HAS_FRAME_STATE
        gen->gi_running = 0;
#endif
    }
    /* but its code, borrowed, which compiled code reads before it sees
       the record has its face */
    r->gi_code = gen->gi_code;
    PyObject_GC_Track(gen);
    return (PyObject *)gen;
}

static PyObject *
record_face(le_gen_record_t *r, PyFunctionObject *func)
{
    (void)func;
    if (*le_gen_seg_word(r) != NULL) /* it may hold a segment */
        le_gen_seg_spill((PyObject *)r);
    LE_STAT(le_stat_gen_records[r->gi_frame == NULL ? 4 : 1]++);
    return face_of(r);
}

DEFINEFN PyGenObject *
le_gen_record_escape_running(le_frame_t *f)
{
    /* ceval goes on with its frame object, the record its generator,
       which is laid out as one and finished as one */
    LE_STAT(le_stat_gen_records[3]++);
    le_gen_chain_known = NULL;
    return le_frame_record(f);
}

DEFINEFN int
le_gen_record_ran_in_ceval(PyObject *rec)
{
    (void)rec;
    return 0;
}

DEFINEFN int
le_gen_record_after_ceval(PyObject *rec)
{
    (void)rec;
    return 0;
}

/* the record's frame let go, as a generator's dealloc lets it go: its
   words, those of its stack too, then the rest, as frame_dealloc frees */
static void
record_frame_drop(le_gen_record_t *r)
{
    PyFrameObject *f = r->gi_frame;
    int k, n = le_code_nlocalsplus(le_frame_code(f));
    if (f->f_lasti >= 0)
        n += le_frame_stack_depth(f);
    f->f_gen = NULL;
    r->gi_frame = NULL;
    for (k = 0; k < n; k++) word_clear(le_frame_word_take(f, k));
    if (f->f_lasti >= 0)
        le_frame_set_stack_depth(f, 0);
    if (Py_REFCNT(f) > 1 && !LE_GC_IS_TRACKED(f))
        PyObject_GC_Track(f);
    Py_DECREF(f);
}

/* a generator of the record 'r' that has ended, for an error's message: a
   new reference, or NULL with an exception */
static PyObject *
ended_face(le_gen_record_t *r)
{
    PyGenObject *gen = PyObject_GC_New(PyGenObject, &PyGen_Type);
    if (gen == NULL)
        return NULL;
    memset((char *)gen + sizeof(PyObject), 0,
           sizeof(PyGenObject) - sizeof(PyObject));
    Py_INCREF(r->gi_code);
    gen->gi_code = r->gi_code;
    Py_INCREF(r->gi_name);
    gen->gi_name = r->gi_name;
    Py_INCREF(r->gi_qualname);
    gen->gi_qualname = r->gi_qualname;
    PyObject_GC_Track(gen);
    return (PyObject *)gen;
}

/* the exception set written as unraisable with the generator 'gen', as
   from the frame Python sees as the innermost, which CPython's writer
   reads from the thread */
static int
unraisable_write(void *gen)
{
    PyErr_WriteUnraisable(gen);
    return 0;
}

/* The record 'r' paused on its segment 's' closed there as CPython's
   close and finaliser close it: GeneratorExit raised at its yield
   (segments.c:le_gen_seg_throw), an exception other than that or
   StopIteration, or a yield, written as unraisable with a generator of
   it, and a body that yields let go without running, as CPython's dealloc
   lets it go. 0 where CPython's close does more, which its face does: at
   a yield from, whose inner it closes first; a tool watching, frame
   locals made, or the recursion limit reached. */
static int
record_seg_close(le_gen_record_t *r, le_gen_seg_t *s)
{
    PyFrameObject *f = r->gi_frame;
    PyThreadState *ts = PyThreadState_GET();
    le_call_record_t *yield = psyco_call_record_at(s->call);
    PyObject *t, *v, *tb, *result;
    int ended;
    if (yield == NULL || le_tracing_now(ts, le_frame_code(f)) ||
        le_frame_locals(f) != NULL ||
        le_instr(le_code(le_frame_code(f)), yield->lasti).op == YIELD_FROM)
        return 0;
    PyErr_Fetch(&t, &v, &tb);
    if (le_recursion_enter(ts)) {
        PyErr_Clear();
        PyErr_Restore(t, v, tb);
        return 0;
    }
    LE_STAT(le_stat_gen_records[2]++);
    PyErr_SetNone(PyExc_GeneratorExit);
    result = le_gen_seg_throw((PyObject *)r, s, &ended);
    le_recursion_leave(ts);
    if (result != NULL) {
        Py_DECREF(result);
        if (!ended)
            PyErr_SetString(PyExc_RuntimeError,
                            "generator ignored GeneratorExit");
    }
    else if (PyErr_ExceptionMatches(PyExc_GeneratorExit) ||
             PyErr_ExceptionMatches(PyExc_StopIteration))
        PyErr_Clear();
    if (PyErr_Occurred()) {
        PyObject *et, *ev, *etb, *gen;
        PyErr_Fetch(&et, &ev, &etb);
        gen = ended_face(r);
        if (gen == NULL)
            PyErr_Clear();
        PyErr_Restore(et, ev, etb);
        le_with_frames_current(unraisable_write, gen != NULL ? gen : Py_None);
        Py_XDECREF(gen);
    }
    if (!ended) {
        le_gen_seg_spill((PyObject *)r);
        record_frame_drop(r);
    }
    PyErr_Restore(t, v, tb);
    return 1;
}

/* Closed as its last reference goes, as CPython drops a generator in the
   same state. Not started, its close only unwinds it at once, so its frame
   goes here; paused, its face is made and dropped, which closes it, or on
   its segment, it is closed there. */
static void
record_close(le_gen_record_t *r)
{
    PyFrameObject *f = r->gi_frame;
    le_gen_seg_t *s = le_gen_seg_paused((PyObject *)r);
    if (s != NULL && record_seg_close(r, s))
        f = NULL;
    else if (*le_gen_seg_word(r) != NULL) { /* it may hold a segment */
        le_gen_seg_spill((PyObject *)r);
        f = r->gi_frame;
    }
    if (f != NULL && f->f_lasti >= 0) {
        PyObject *t, *v, *tb, *gen;
        PyErr_Fetch(&t, &v, &tb);
        LE_STAT(le_stat_gen_records[2]++);
        gen = face_of(r);
        if (gen == NULL)
            PyErr_WriteUnraisable(Py_None);
        else
            Py_DECREF(gen); /* the generator's dealloc, which closes it */
        PyErr_Restore(t, v, tb);
        if (gen != NULL)
            return;
    }
    if (f != NULL)
        record_frame_drop(r); /* never run */
    Py_CLEAR(r->gi_code);
    Py_CLEAR(r->gi_name);
    Py_CLEAR(r->gi_qualname);
}

/* the references the record holds, given to 'give', nothing changed but
   its frame's link back to it */
static void
record_refs(le_gen_record_t *r, void (*give)(PyObject *))
{
    if (r->gi_frame != NULL) {
        r->gi_frame->f_gen = NULL;
        give((PyObject *)r->gi_frame);
    }
    if (r->gi_code != NULL)
        give(r->gi_code);
    if (r->gi_name != NULL)
        give(r->gi_name);
    if (r->gi_qualname != NULL)
        give(r->gi_qualname);
}
#endif

/* a word of a record's frame let go: a record a yield from steps is a
   link to its block (pycompiler.c:records_held) */
static void
word_clear(PyObject *o)
{
    if (o == NULL)
        return;
    if (Py_TYPE(o) == &le_gen_record_type)
        le_compact_drop(LE_GEN_BLOCK(o));
    else
        Py_DECREF(o);
}

DEFINEFN PyObject *
le_gen_record_real(PyObject *rec)
{
    return le_gen_record_escape(rec, NULL);
}

DEFINEFN PyObject *
le_gen_record_escape(PyObject *rec, PyObject *func)
{
    le_gen_record_t *r = (le_gen_record_t *)rec;
    le_compact_t *c = LE_GEN_BLOCK(r);
    PyObject *gen;
    if (c->head & LE_COMPACT_TAG) {
        gen = (PyObject *)LE_COMPACT_POINTER(c->head);
        if (gen == NULL) {
            PyErr_SetString(
                PyExc_SystemError,
                "lejit: a generator block used after it was freed");
            return NULL;
        }
        Py_INCREF(gen);
        return gen;
    }
    gen = record_face(r, (PyFunctionObject *)func);
    if (gen == NULL)
        return NULL;
    Py_INCREF(gen);
    if (le_compact_made_real(c, gen) < 0) {
        Py_DECREF(gen);
        return NULL;
    }
    return gen;
}

DEFINEFN PyObject *
le_gen_record_take(PyObject *rec)
{
    le_compact_t *c = LE_GEN_BLOCK(rec);
    PyObject *gen = le_gen_record_real(rec);
    if (gen == NULL)
        return NULL;
    /* the word's link goes with it; where it was the last, the block is
       freed, and its reference to the face goes too */
    le_compact_drop(c);
    return gen;
}

DEFINEFN PyObject *
le_gen_record_escape_frame(le_frame_t *f)
{
    return le_gen_record_real((PyObject *)le_frame_record(f));
}

/* the chain kept with the record 'r' as its top forgotten, as 'r' goes */
static inline void
known_forget(le_gen_record_t *r)
{
    if (le_gen_chain_known == (PyObject *)r)
        le_gen_chain_known = NULL;
}

static void
block_refs(le_compact_t *c, void (*give)(PyObject *))
{
    known_forget(LE_GEN_RECORD(c));
    record_refs(LE_GEN_RECORD(c), give);
}

/* what is left of it is cleared as it is freed (compact.c:close_own) */
static void
block_close(le_compact_t *c)
{
    le_gen_record_t *r = LE_GEN_RECORD(c);
    known_forget(r);
    record_close(r);
}

/* whether the record's body runs: compiled code runs its frame where it is */
static bool
record_running(le_gen_record_t *r)
{
    /* on its segment, its call address says: its frame is left as its
       start left it */
    le_gen_seg_t *s = (le_gen_seg_t *)*le_gen_seg_word(r);
    if (s != NULL)
        return s->call == le_gen_seg_running;
#if LE_HAS_INTERPRETER_FRAME
    return r->gi_frame_state == FRAME_EXECUTING;
#else
    return r->gi_frame != NULL && le_frame_is_executing(r->gi_frame);
#endif
}

static PyObject *
block_real(le_compact_t *c)
{
    le_gen_record_t *r = LE_GEN_RECORD(c);
    if (record_running(r)) {
        PyErr_SetString(PyExc_SystemError,
                        "lejit: no generator made of a running block");
        return NULL;
    }
    return record_face(r, NULL);
}

static const le_block_ops_t block_ops = {block_refs, block_close, block_real};

/* sized as a generator, for the generator it stands for; the sizes are
   set when the type is made ready (le_gen_record_start_unit). Only ever a
   block's record, whose references are never all dropped. */
PyTypeObject le_gen_record_type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "generator record",
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

/* the record's type made ready, as big as the biggest of the types a
   record can become */
static int
record_type_ready(void)
{
    PyTypeObject *types[] = {&PyGen_Type, &PyCoro_Type, &PyAsyncGen_Type};
    int i;
    for (i = 0; i < 3; i++) {
        if (le_gen_record_type.tp_basicsize < types[i]->tp_basicsize)
            le_gen_record_type.tp_basicsize = types[i]->tp_basicsize;
        if (le_gen_record_type.tp_itemsize < types[i]->tp_itemsize)
            le_gen_record_type.tp_itemsize = types[i]->tp_itemsize;
    }
    return PyType_Ready(&le_gen_record_type);
}

DEFINEFN bool
le_gen_record_ready(void)
{
    if (!(le_gen_record_type.tp_flags & Py_TPFLAGS_READY) &&
        record_type_ready() < 0) {
        PyErr_Clear();
        return false;
    }
    return true;
}

#if LE_HAS_INTERPRETER_FRAME
/* the unit of RETURN_GENERATOR in the code of a generator function, -1 if
   it has none or something before it a record's start doesn't do
   (le_gen_record_start) other than the iterator a generator expression
   takes of its argument just before it (LOAD_FAST 0, GET_ITER): then
   '*takes_iter' is set. The record's type is made ready here, when code
   that makes records is first compiled, not before. */
DEFINEFN long
le_gen_record_start_unit(PyCodeObject *co, bool *takes_iter)
{
    le_code_t c = le_code(co);
    int pos;
    *takes_iter = false;
    if (!(le_gen_record_type.tp_flags & Py_TPFLAGS_READY) &&
        record_type_ready() < 0) {
        PyErr_Clear();
        return -1;
    }
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        if (in.op == RETURN_GENERATOR)
            return pos / LE_UNIT;
        if (*takes_iter)
            return -1;
        if (in.op == LOAD_FAST && in.arg == 0 && co->co_argcount == 1 &&
            in.next < c.size) {
            le_instr_t get = le_instr(c, in.next);
            if (get.op != GET_ITER)
                return -1;
            *takes_iter = true;
            pos = get.next;
            continue;
        }
        if (in.op != MAKE_CELL && in.op != COPY_FREE_VARS && in.op != RESUME &&
            in.op != NOP)
            return -1;
        pos = in.next;
    }
    return -1;
}
#endif
