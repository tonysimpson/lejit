/*
 * Generator records (genrecord.h, mechanisms/frames.h:le_gen_record_t). A
 * record is laid out as a generator, with a header of its own type, never
 * deallocated, so that a run-time type test tells a record a frame word
 * holds. Anything that needs the generator gives the record a face: a real
 * generator made of the record, in the state it is in, its frame moved
 * there, which the record's block forwards to from then on.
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

static int
words_escape(le_frame_t *f);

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

/* its locals and stack; a running frame's stack is compiled code's
   (LE_HAS_RUNNING_STACK_HIDDEN: depth -1) */
static int
frame_nwords(le_frame_t *f)
{
    int depth = le_frame_stack_depth(f);
    return LE_FRAME_CODE(f)->co_nlocalsplus + (depth > 0 ? depth : 0);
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

/* a word of a record's frame let go: a record it holds is a link to its
   block */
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
#endif

/* whether word k of the frame 'f' is a record: one its body steps by
   yield from, held there while it is paused */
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
    if (r->gi_frame_state < FRAME_CLEARED) {
        LE_STAT(le_stat_gen_records[1]++);
        return face_of(r, frame_func(f), r->gi_frame_state);
    }
    if (func == NULL)
        return Py_NewRef(Py_None);
    LE_STAT(le_stat_gen_records[4]++);
    return ended_face(func);
}

#else
/* Here a record is a generator holding a frame object, which is linked to
   it as a generator's frame is (f_gen): neither is tracked. */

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

/* the records in the stack of the paused frame 'f' given faces (a
   yield from's), so that a generator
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
    LE_STAT(le_stat_gen_records[r->gi_frame == NULL ? 4 : 1]++);
    return face_of(r);
}

#endif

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
