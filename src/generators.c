/* Generators' compact form, their states and their tiny stacks
   (generators.h). */
#include "generators.h"
#include "returns.h"
#include "eval_hook.h"
#include "codemanager.h"
#include "mergepoints.h"
#include "Python/pycompiler.h"
#include "Python/threadstate.h"
#include "Python/frames.h"
#include "Python/genreal.h"
#include "codegen.h"
#include "dispatcher.h"
#include "Python/pyruntime.h"
#include "Python/settings.h"
#include "bytecode.h"
#include "mechanisms/exc.h"
#include "mechanisms/recursion.h"
#include "mechanisms/tracing.h"
#include "Objects/pfuncobject.h"
#include <pthread.h>

PyAPI_FUNC(int) _PyGen_SetStopIterationValue(PyObject *);
PyAPI_FUNC(int) _PyGen_FetchStopIterationValue(PyObject **);

DEFINEFN le_gen_kind_t
le_gen_kind_of(PyCodeObject *co)
{
    if (co->co_flags & CO_COROUTINE)
        return LE_GEN_COROUTINE;
    if (co->co_flags & CO_ASYNC_GENERATOR)
        return LE_GEN_ASYNC;
    return LE_GEN_GENERATOR;
}

DEFINEFN int
le_gen_state(code_t *call)
{
    if (call == le_gen_start_stub)
        return LE_GEN_CREATED;
    if (LE_GEN_IS_RUNNING(call))
        return LE_GEN_RUNNING;
    if (LE_GEN_IS_FINISHED(call))
        return LE_GEN_FINISHED;
    if (call == le_gen_handoff_stub)
        return LE_GEN_HANDED_OFF;
    return LE_GEN_SUSPENDED;
}

DEFINEFN le_gen_words_t *
le_gen_words_of(PyObject *g)
{
    le_compact_t *c;
    if ((uintptr_t)g & LE_COMPACT_TAG) {
        c = (le_compact_t *)((uintptr_t)g - LE_COMPACT_TAG);
        if (!(c->head & LE_COMPACT_TAG))
            return LE_GEN_BLOCK_WORDS(c);
        g = (PyObject *)LE_COMPACT_POINTER(c->head);
    }
    return le_gen_is_ours(g) ? le_gen_real_words(g) : NULL;
}

/*** The pool of tiny stacks ***/

/* generators.h says how stacks are kept; the code manager's mark walks
   the ring (le_gen_stacks_each) */
typedef le_gen_pool_head_t pool_head_t;
#define POOL_HEAD LE_GEN_POOL_HEAD

DEFINEVAR le_gen_pool_head_t le_gen_handed_out = {&le_gen_handed_out,
                                                  &le_gen_handed_out, -1};
/* initial-exec: at a fixed place from the thread pointer, which the
   start stub reads */
static __thread pool_head_t *free_lists[LE_GEN_POOL_CLASSES]
    __attribute__((tls_model("initial-exec")));
DEFINEVAR long le_gen_free_lists_at;
static void __attribute__((constructor))
free_lists_find(void)
{
    char *tp;
    __asm__("mov %%fs:0, %0" : "=r"(tp));
    le_gen_free_lists_at = (char *)free_lists - tp;
}
static pthread_key_t free_key;
static pthread_once_t free_key_once = PTHREAD_ONCE_INIT;

static void
free_lists_drop(void *unused)
{
    int k;
    pool_head_t *h, *next;
    (void)unused;
    for (k = 0; k < LE_GEN_POOL_CLASSES; k++) {
        for (h = free_lists[k]; h != NULL; h = next) {
            next = h->next;
            PyMem_RawFree(h);
        }
        free_lists[k] = NULL;
    }
}

static void
free_key_make(void)
{
    if (pthread_key_create(&free_key, free_lists_drop) != 0)
        psyco_fatal_msg("LeJIT: no thread key for generator stacks");
}

static char *
stack_of(pool_head_t *h)
{
    return (char *)h + ((size_t)LE_GEN_POOL_MIN << h->cls);
}

static pool_head_t *
head_of(char *stack)
{
    size_t size = LE_GEN_TOP(stack)->size;
    return (pool_head_t *)(stack - size);
}

DEFINEFN char *
le_gen_stack_new(size_t size)
{
    size_t need = POOL_HEAD + size + sizeof(le_gen_top_t);
    int cls = 0;
    pool_head_t *h;
    char *stack;
    while (((size_t)LE_GEN_POOL_MIN << cls) < need)
        if (++cls == LE_GEN_POOL_CLASSES) {
            PyErr_NoMemory();
            return NULL;
        }
    h = free_lists[cls];
    if (h != NULL)
        free_lists[cls] = h->next;
    else {
        pthread_once(&free_key_once, free_key_make);
        /* a thread that gives stacks back has them dropped as it ends */
        if (pthread_getspecific(free_key) == NULL)
            pthread_setspecific(free_key, (void *)1);
        h = PyMem_RawMalloc((size_t)LE_GEN_POOL_MIN << cls);
        if (h == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        h->cls = cls;
    }
    h->next = le_gen_handed_out.next;
    h->prev = &le_gen_handed_out;
    le_gen_handed_out.next->prev = h;
    le_gen_handed_out.next = h;
    stack = stack_of(h);
    memset(LE_GEN_TOP(stack), 0, sizeof(le_gen_top_t));
    LE_GEN_TOP(stack)->marker = le_gen_marker;
    LE_GEN_TOP(stack)->size = stack - (char *)h;
    return stack;
}

DEFINEFN void
le_gen_stack_free(char *stack)
{
    pool_head_t *h = head_of(stack);
    h->prev->next = h->next;
    h->next->prev = h->prev;
    h->next = free_lists[h->cls];
    h->prev = NULL;
    free_lists[h->cls] = h;
}

DEFINEFN void
le_gen_stacks_each(void (*fn)(char *stack, void *arg), void *arg)
{
    pool_head_t *h, *next;
    for (h = le_gen_handed_out.next; h != &le_gen_handed_out; h = next) {
        next = h->next;
        fn(stack_of(h), arg);
    }
}

/* the top an unstarted generator's resume writes its two words in */
static le_gen_top_t no_stack_top;
DEFINEVAR char *le_gen_no_stack = (char *)(&no_stack_top + 1);

/*** The stubs' C halves (x64/iprocessor.c) ***/

DEFINEFN void
le_gen_stub_raise(le_gen_words_t *w, PyObject *sent, long k, long which)
{
    static const char *const running[LE_GEN_KINDS] = {
        "generator already executing", "coroutine already executing",
        "async generator already executing"};
    le_gen_kind_t kind = (le_gen_kind_t)(which % LE_GEN_KINDS);
    bool thrown = k == LE_RETURN_ERROR || k >= LE_RETURN_CONTEXTS;
    if (!thrown)
        Py_DECREF(sent);
    if (which < LE_GEN_KINDS) {
        /* the outer resume puts the call address back as it pauses */
        if (thrown)
            PyErr_Clear();
        PyErr_SetString(PyExc_ValueError, running[kind]);
        return;
    }
    /* the resume stored the running stub: finished again */
    w->call = LE_GEN_FINISHED_STUB(kind);
    /* CPython's throw() into a finished generator raises what it got; a
       coroutine refuses a send and a throw alike */
    if (kind == LE_GEN_COROUTINE) {
        if (thrown)
            PyErr_Clear();
        PyErr_SetString(PyExc_RuntimeError,
                        "cannot reuse already awaited coroutine");
    }
    else if (!thrown)
        PyErr_SetNone(PyExc_StopIteration);
}

DEFINEFN void
le_gen_body_stack_free(char *frame_base)
{
    le_gen_top_t *top = (le_gen_top_t *)frame_base;
    le_gen_words_t *w = top->owner;
    /* the memory stays as it is until this thread takes a stack again:
       the end still reads its frame */
    le_gen_stack_free((char *)(top + 1));
    w->stack = le_gen_no_stack;
}

#if LE_HAS_EXC_INFO_VALUE_ONLY
DEFINEFN int
le_gen_exc_take(char *frame_base, PyObject *saved)
{
    PyThreadState *ts = PyThreadState_GET();
    PyGenObject *gen = (PyGenObject *)le_gen_real_of_words(
        ((le_gen_top_t *)frame_base)->owner);
    if (gen == NULL)
        return -1;
    Py_XSETREF(gen->gi_exc_state.exc_value, le_exc_info_value(ts));
    /* none is NULL, as compiled code's POP_EXCEPT leaves it */
    le_exc_info_put_value(ts, saved == Py_None ? NULL : Py_NewRef(saved));
    return 0;
}

DEFINEFN PyObject *
le_gen_exc_give(char *frame_base)
{
    PyThreadState *ts = PyThreadState_GET();
    PyGenObject *gen = (PyGenObject *)le_gen_real_of_words(
        ((le_gen_top_t *)frame_base)->owner);
    PyObject *theirs = le_exc_info_value(ts), *typ, *val, *tb;
    le_exc_info_put_value(ts, gen->gi_exc_state.exc_value);
    gen->gi_exc_state.exc_value = NULL;
    /* an exception thrown in has the one handled as its context, as
       gen_send_ex2 chains it (_PyErr_ChainStackItem) */
    if (PyErr_Occurred()) {
        PyErr_Fetch(&typ, &val, &tb);
        PyErr_NormalizeException(&typ, &val, &tb);
        if (tb != NULL)
            PyException_SetTraceback(val, tb);
        PyErr_SetObject(typ, val);
        Py_DECREF(typ);
        Py_DECREF(val);
        Py_XDECREF(tb);
    }
    return theirs != NULL ? theirs : Py_NewRef(Py_None);
}
#endif

/*** The compact form ***/

/* A block's words after its two: the function, held for the
   generator's life, then, until its first run, the parameters of its
   call, each a real object or a block's tagged word */
#define BLOCK_FUNC(c) ((PyFunctionObject *)(c)->slots[2])
#define BLOCK_PARAMS(c) (&(c)->slots[3])
#define BLOCK_OF(w) \
    ((le_compact_t *)((char *)(w) - offsetof(le_compact_t, slots)))

/* a word a block holds let go: a real object's reference, or a block's
   count */
static void
word_drop(uintptr_t word)
{
    if (word & LE_COMPACT_TAG)
        Le_DECREF(word);
    else
        Py_XDECREF((PyObject *)word);
}

static void
block_refs(le_compact_t *c, void (*give)(PyObject *))
{
    le_gen_words_t *w = LE_GEN_BLOCK_WORDS(c);
    Py_ssize_t k, n = ((le_layout_t *)LE_COMPACT_POINTER(c->head))->nslots;
    for (k = 2; k < n; k++)
        if (c->slots[k] != 0)
            give((PyObject *)c->slots[k]);
    if (le_gen_state(w->call) == LE_GEN_SUSPENDED ||
        le_gen_state(w->call) == LE_GEN_HANDED_OFF)
        le_gen_refs(w, give);
}

/* its count reached zero: closed (area d's), then what it still holds let
   go, unless closing made it real */
static void
block_close(le_compact_t *c)
{
    Py_ssize_t k, n = ((le_layout_t *)LE_COMPACT_POINTER(c->head))->nslots;
    le_gen_drop(c);
    if (c->head & LE_COMPACT_TAG)
        return;
    for (k = 2; k < n; k++) {
        uintptr_t word = c->slots[k];
        c->slots[k] = 0;
        word_drop(word);
    }
}

static const le_block_ops_t block_ops = {block_refs, block_close,
                                         le_gen_make_real};

static PyTypeObject *const kind_types[LE_GEN_KINDS] = {
    &PyGen_Type, &PyCoro_Type, &PyAsyncGen_Type};

/* the parameters a call of 'co' binds */
static int
params_of(PyCodeObject *co)
{
    return co->co_argcount + co->co_kwonlyargcount +
           ((co->co_flags & CO_VARARGS) != 0) +
           ((co->co_flags & CO_VARKEYWORDS) != 0);
}

DEFINEFN int
le_gen_iter_start(PyCodeObject *co)
{
#if LE_HAS_OPCODE_RETURN_GENERATOR
    le_code_t c = le_code(co);
    int pos;
    if (co->co_argcount != 1 || params_of(co) != 1)
        return 0;
    for (pos = 0; pos < c.size;) {
        le_instr_t in = le_instr(c, pos);
        if (in.op == LOAD_FAST && in.arg == 0 && in.next < c.size) {
            le_instr_t get = le_instr(c, in.next);
            if (get.op != GET_ITER || get.next >= c.size ||
                le_instr(c, get.next).op != RETURN_GENERATOR)
                return 0;
            return get.next;
        }
        if (in.op != RESUME && in.op != NOP && in.op != MAKE_CELL &&
            in.op != COPY_FREE_VARS)
            return 0;
        pos = in.next;
    }
#else
    (void)co;
#endif
    return 0;
}

DEFINEFN le_layout_t *
le_gen_layout(PyCodeObject *co)
{
    return le_layout_words(kind_types[le_gen_kind_of(co)],
                           3 + params_of(co) + (le_gen_iter_start(co) != 0),
                           &block_ops);
}

/* whether the body of 'co' runs compiled on its tiny stack, for the
   globals and builtins 'globals' and 'builtins'; false with no exception
   where CPython runs it, -1 with one */
static int
body_runs_compiled(PyCodeObject *co, PyObject *globals, PyObject *builtins)
{
    le_code_extra_t *x;
    co_report_t *mp;
    if (!(co->co_flags & CO_OPTIMIZED) ||
        le_code_nlocalsplus(co) + co->co_stacksize > LE_FRAME_WORDS_MAX)
        return 0;
    x = le_code_extra(co);
    if (x == NULL)
        return -1;
    mp = x->merge_points != NULL ? x->merge_points : psyco_analyse_code(co, x);
    /* a body that runs as its own, not only fused into its consumer */
    if (mp == NULL || !(psyco_mp_flags(mp) & MP_FLAGS_RESUMABLE))
        return 0;
    /* the entry, once compiled, is for one function's globals */
    return x->body_entry[0] == NULL ||
           (x->body_globals == globals && x->body_builtins == builtins);
}

DEFINEFN int
le_gen_code_compiled(PyCodeObject *co)
{
    le_code_extra_t *x;
    co_report_t *mp;
    if (!(co->co_flags & CO_OPTIMIZED) ||
        le_code_nlocalsplus(co) + co->co_stacksize > LE_FRAME_WORDS_MAX)
        return 0;
    x = le_code_extra(co);
    if (x == NULL)
        return -1;
    mp = x->merge_points != NULL ? x->merge_points : psyco_analyse_code(co, x);
    /* a body that runs as its own, not only fused into its consumer */
    return mp != NULL && (psyco_mp_flags(mp) & MP_FLAGS_RESUMABLE) != 0;
}

DEFINEFN int
le_gen_compiled_for(PyCodeObject *co, PyObject *globals, PyObject *builtins)
{
    return body_runs_compiled(co, globals, builtins);
}

DEFINEFN int
le_gen_compiled(PyFunctionObject *func)
{
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    PyObject *builtins = func->func_builtins;
#else
    PyObject *builtins = psy_get_builtins(func->func_globals);
#endif
    if (builtins == NULL)
        return -1;
    return body_runs_compiled((PyCodeObject *)func->func_code,
                              func->func_globals, builtins);
}

DEFINEFN le_compact_t *
le_gen_create(PyFunctionObject *func, PyObject *const *args, Py_ssize_t nargs)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    le_layout_t *layout;
    le_compact_t *c;
    le_gen_words_t *w;
    PyObject *iter = NULL;
    Py_ssize_t i;
    int r = le_gen_compiled(func);
    if (r <= 0) {
        if (r == 0)
            PyErr_SetString(PyExc_SystemError,
                            "LeJIT: this generator's body runs in ceval");
        return NULL;
    }
    psyco_assert(nargs == params_of(co));
    /* the iterator CPython's call takes, before anything is made */
    if (le_gen_iter_start(co)) {
        PyObject *arg = args[0];
        if ((uintptr_t)arg & LE_COMPACT_TAG) {
            arg = le_compact_real(
                (le_compact_t *)((uintptr_t)arg - LE_COMPACT_TAG));
            if (arg == NULL)
                return NULL;
            Py_DECREF(arg); /* the caller's word holds it */
        }
        if ((iter = PyObject_GetIter(arg)) == NULL)
            return NULL;
    }
    if ((layout = le_gen_layout(co)) == NULL ||
        (c = LeBlock_New(layout)) == NULL) {
        Py_XDECREF(iter);
        return NULL;
    }
    c->meta = 0;
    w = LE_GEN_BLOCK_WORDS(c);
    w->call = le_gen_start_stub;
    w->stack = le_gen_no_stack;
    Py_INCREF(func);
    c->slots[2] = (uintptr_t)func;
    for (i = 0; i < nargs; i++) {
        Le_INCREF((uintptr_t)args[i]);
        if (!((uintptr_t)args[i] & LE_COMPACT_TAG))
            Py_INCREF(args[i]);
        BLOCK_PARAMS(c)[i] = (uintptr_t)args[i];
    }
    if (iter != NULL)
        BLOCK_PARAMS(c)[nargs] = (uintptr_t)iter;
    return c;
}

/*** The body's start ***/

/* the real object whose words 'w' are, or NULL for a block's */
static PyObject *
real_of(le_gen_words_t *w)
{
    uintptr_t after = ((uintptr_t *)(w + 1))[0];
    return (after & LE_COMPACT_TAG) ? (PyObject *)(after - LE_COMPACT_TAG)
                                    : NULL;
}

/* the code of the generator whose words are 'w' */
static PyCodeObject *
code_of(le_gen_words_t *w)
{
    PyObject *g = real_of(w);
    if (g == NULL)
        return (PyCodeObject *)BLOCK_FUNC(BLOCK_OF(w))->func_code;
#if LE_HAS_GEN_CODE_FIELD || !LE_HAS_INTERPRETER_FRAME
    return (PyCodeObject *)((PyGenObject *)g)->gi_code;
#else
    return LE_FRAME_CODE(
        (le_frame_t *)((char *)g + offsetof(PyGenObject, gi_iframe)));
#endif
}

DEFINEFN PyFunctionObject *
le_gen_function(le_gen_words_t *w)
{
    PyObject *g = real_of(w);
    if (g == NULL)
        return BLOCK_FUNC(BLOCK_OF(w));
#if LE_HAS_INTERPRETER_FRAME
    return le_frame_function(
        (le_frame_t *)((char *)g + offsetof(PyGenObject, gi_iframe)));
#else
    return NULL;
#endif
}

static le_gen_kind_t
kind_of(le_gen_words_t *w)
{
    PyObject *g = real_of(w);
    if (g != NULL)
        return Py_TYPE(g) == &PyCoro_Type       ? LE_GEN_COROUTINE
               : Py_TYPE(g) == &PyAsyncGen_Type ? LE_GEN_ASYNC
                                                : LE_GEN_GENERATOR;
    return le_gen_kind_of(code_of(w));
}

/* where an unstarted generator's call left its parameters: a block's
   slots, or the frame of the real object 'g' */
typedef struct {
    PyObject *g;
    uintptr_t *block_params;
    PyObject **frame_params; /* 3.7-3.10 */
    PyObject *globals, *builtins, *closure;
    /* the frame holds the cells: adopted (le_gen_real_adopted), or, where
       the call makes them, made for its frame object
       (frames.c:le_gen_unstarted_frame) */
    bool frame_cells;
} start_from_t;

/* parameter i, a reference taken from where it was: real, or where
   'word_kept' a block's word as it was, which the body's entry reads
   (pycompiler.c:params_words_read) */
static PyObject *
param_take(start_from_t *s, int i, bool word_kept)
{
    PyObject *v;
    if (s->block_params != NULL) {
        uintptr_t word = s->block_params[i];
        s->block_params[i] = 0;
        if (!(word & LE_COMPACT_TAG) || word_kept)
            return (PyObject *)word;
        v = le_compact_real((le_compact_t *)(word - LE_COMPACT_TAG));
        Le_DECREF(word);
        return v;
    }
#if LE_HAS_INTERPRETER_FRAME
    return le_frame_word_take(
        (le_frame_t *)((char *)s->g + offsetof(PyGenObject, gi_iframe)), i);
#else
    v = s->frame_params[i];
    s->frame_params[i] = NULL;
    return v;
#endif
}

/* free variable k's cell, a new reference */
static PyObject *
free_cell(start_from_t *s, PyCodeObject *co, int k)
{
    PyObject *cell;
#if !LE_HAS_INTERPRETER_FRAME
    if (s->frame_params != NULL)
        cell = s->frame_params[le_code_free_slot(co, k)];
    else
#endif
        cell = PyTuple_GET_ITEM(s->closure, k);
    (void)co;
    Py_INCREF(cell);
    return cell;
}

/* the frame of the real object 'g', where its call left its parameters */
static le_frame_t *
real_frame(PyObject *g)
{
#if LE_HAS_INTERPRETER_FRAME
    return (le_frame_t *)((char *)g + offsetof(PyGenObject, gi_iframe));
#else
    return le_frame_of(((PyGenObject *)g)->gi_frame);
#endif
}

static void
start_from(le_gen_words_t *w, start_from_t *s)
{
    PyFunctionObject *func;
    memset(s, 0, sizeof *s);
    s->g = real_of(w);
    if (s->g == NULL) {
        func = BLOCK_FUNC(BLOCK_OF(w));
        s->block_params = BLOCK_PARAMS(BLOCK_OF(w));
    }
    else {
        s->frame_cells = le_gen_real_adopted(s->g);
#if LE_HAS_INTERPRETER_FRAME
        le_frame_t *f =
            (le_frame_t *)((char *)s->g + offsetof(PyGenObject, gi_iframe));
        func = le_frame_function(f);
#else
        PyFrameObject *f = ((PyGenObject *)s->g)->gi_frame;
        s->frame_cells = true;
        s->frame_params = f->f_localsplus;
        s->globals = f->f_globals;
        s->builtins = f->f_builtins;
        return;
#endif
    }
    s->globals = func->func_globals;
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    s->builtins = func->func_builtins;
#else
    s->builtins = psy_get_builtins(func->func_globals);
#endif
    s->closure = func->func_closure;
}

/* the body's entry for 'co', compiled for these globals the first time,
   or NULL with an exception */
static code_t *
body_entry(PyCodeObject *co, start_from_t *s, int thrown)
{
    le_code_extra_t *x = le_code_extra(co);
    PyObject *entry;
    if (x == NULL || s->builtins == NULL)
        return NULL;
    if (x->body_globals != s->globals || x->body_builtins != s->builtins) {
        /* another function's globals: compiled again for these */
        Py_CLEAR(x->body_entry[0]);
        Py_CLEAR(x->body_entry[1]);
        x->body_globals = s->globals;
        x->body_builtins = s->builtins;
    }
    entry = x->body_entry[thrown];
    if (entry == NULL) {
        entry = le_gen_body_compile(co, x, s->globals, s->builtins, thrown);
        if (entry == NULL)
            return NULL;
        x->body_entry[thrown] = entry;
    }
    if (entry == Py_None) {
        PyErr_SetString(PyExc_SystemError,
                        "LeJIT: a generator's body failed to compile");
        return NULL;
    }
    LE_CODE_ENTERED(x);
    return (code_t *)((CodeBufferObject *)entry)->codestart;
}

/* what the start stub reads to start blocks of 'co' with no C
   (psyco.h:le_code_extra_t.body_fast), once a start from 's' found the
   entry compiled for its globals and builtins */
static void
start_fast_set(PyCodeObject *co, le_code_extra_t *x, start_from_t *s)
{
    x->body_fast = le_code_ncells(co) == 0;
    x->body_nparams = params_of(co);
    x->body_nfrees = le_code_nfrees(co);
    x->body_nempty =
        le_code_nlocalsplus(co) - x->body_nparams - x->body_nfrees;
    x->body_depth = LE_GEN_START_DEPTH(co, le_gen_iter_start(co));
    x->body_iter =
        le_gen_iter_start(co) ? (long)sizeof(long) * (3 + x->body_nparams) : 0;
#if !LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    /* a real one's frame took its builtins when it was made */
    if (s->g == NULL)
        x->body_globals_version = ((PyDictObject *)s->globals)->ma_version_tag;
#else
    (void)s;
#endif
}

static const char *const just_started[LE_GEN_KINDS] = {
    "can't send non-None value to a just-started generator",
    "can't send non-None value to a just-started coroutine",
    "can't send non-None value to a just-started async generator"};

DEFINEFN code_t *
le_gen_start_enter(le_gen_words_t *w, PyObject *sent, long k)
{
    int thrown = k == LE_RETURN_ERROR || k == LE_GEN_THROW_IN;
    PyCodeObject *co = code_of(w);
    le_code_extra_t *x;
    start_from_t s;
    code_t *entry;
    char *stack;
    int i, n = le_code_nlocalsplus(co), iter = le_gen_iter_start(co) != 0;
    if (!thrown) {
        Py_DECREF(sent);
        if (sent != Py_None) {
            PyErr_SetString(PyExc_TypeError, just_started[kind_of(w)]);
            w->call = le_gen_start_stub;
            return NULL;
        }
    }
    /* where the call took the iterator, the local it came from is no
       longer read */
    if (real_of(w) != NULL && !le_gen_iter_taken_at_call(co))
        le_gen_unstarted_frame_written(w, real_frame(real_of(w)));
    start_from(w, &s);
    entry = body_entry(co, &s, thrown);
    if (entry == NULL) {
        w->call = le_gen_start_stub;
        return NULL;
    }
    x = le_code_extra(co);
    start_fast_set(co, x, &s);
    stack = le_gen_stack_new(x->body_stack - sizeof(le_gen_top_t) +
                             LE_GEN_STACK_UNCOUNTED);
    if (stack == NULL) {
        w->call = le_gen_start_stub;
        return NULL;
    }
    LE_GEN_TOP(stack)->owner = w;
    LE_GEN_TOP(stack)->sp = stack - LE_GEN_START_DEPTH(co, iter);
    ((PyObject **)(stack - LE_GEN_FRAME_DEPTH))[0] = NULL; /* frame_obj */
    for (i = 0; i < n; i++) {
        PyObject *v = NULL;
        switch (le_gen_body_slot(co, i)) {
            case LE_GEN_SLOT_PARAM:
                v = param_take(&s, i, !thrown);
                break;
            case LE_GEN_SLOT_FREE: {
                int f;
                for (f = 0; le_code_free_slot(co, f) != i; f++);
                v = free_cell(&s, co, f);
                break;
            }
            default:
                break;
        }
        *LE_GEN_LOCAL(stack, i) = v;
    }
    /* each cell, made from its parameter where it is one, as CPython's
       call makes them (psyfunc.c:bind_cells) */
    for (i = 0; i < le_code_ncells(co); i++) {
        int slot = le_code_cell_slot(co, i), arg = le_code_cell_arg(co, i);
        PyObject *start = NULL, *cell = NULL;
        if (s.frame_cells) {
            /* the frame's own, taken as a parameter is */
            cell = param_take(&s, slot, false);
            if (cell != NULL && !PyCell_Check(cell)) {
                start = cell;
                cell = NULL;
            }
        }
        if (cell == NULL) {
            if (arg >= 0 && start == NULL)
                start = param_take(&s, arg, false);
            cell = PyCell_New(start);
            if (cell == NULL)
                OUT_OF_MEMORY();
            Py_XDECREF(start);
        }
        *LE_GEN_LOCAL(stack, slot) = cell;
    }
    if (iter) {
        /* the iterator taken at the call: a block's after its parameters,
           a real one's on its frame's stack, as CPython's frame has it */
#if LE_HAS_INTERPRETER_FRAME
        if (s.g != NULL) {
            le_frame_t *f =
                (le_frame_t *)((char *)s.g + offsetof(PyGenObject, gi_iframe));
            *LE_GEN_LOCAL(stack, n) = le_frame_word_take(f, n);
            le_gen_frame_set_depth(f, 0);
        }
        else
#endif
            *LE_GEN_LOCAL(stack, n) = param_take(&s, params_of(co), false);
    }
    w->stack = stack;
    le_gen_unstarted_frame_start(w, LE_GEN_FRAME_BASE(stack));
    return entry;
}

/*** A virtual coroutine made compact where it pauses ***/

/* where a block's words are made and kept between le_gen_pause_new and
   le_gen_pause_end: only compiled code runs between the two */
static le_compact_t *pausing = NULL;
static PyObject *pausing_real = NULL;

/* the depth below the stack's address of the paused body's lowest word,
   the last stack item under the value yielded */
#define PAUSE_DEPTH(co, p) \
    (LE_GEN_ENTRY_DEPTH(co) + (long)sizeof(long) * (p)->nstack)

DEFINEVAR code_t **psyco_gen_resume_only_at = NULL;

/* the entry of 'p' for the function 'func', compiled the first time;
   NULL with an exception */
static code_t *
pause_entry(PyCodeObject *co, le_code_extra_t *x, le_gen_pause_t *p,
            PyFunctionObject *func)
{
#if LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    PyObject *builtins = func->func_builtins;
#else
    PyObject *builtins = psy_get_builtins(func->func_globals);
#endif
    PyObject *found, *entry, *kept, *key = p->key;
    code_t *at = NULL;
    static uint64_t epochs = 0;
    if (p->func != NULL && p->entry != NULL && x->body_pauses != NULL &&
        p->epoch == x->body_pauses_epoch)
        return p->entry;
    if (builtins == NULL)
        return NULL;
    if (p->func == NULL && p->last_at != NULL && x->body_pauses != NULL &&
        p->epoch == x->body_pauses_epoch &&
        p->last_globals == func->func_globals && p->last_builtins == builtins)
        return p->last_at;
    if (p->func == NULL) {
        /* the function known only now: its globals and builtins head the
           key */
        long head[2] = {(long)func->func_globals, (long)builtins};
        key = PyBytes_FromStringAndSize(PyBytes_AS_STRING(p->key),
                                        PyBytes_GET_SIZE(p->key));
        if (key == NULL)
            return NULL;
        memcpy(PyBytes_AS_STRING(key), head, sizeof head);
    }
    if (x->body_pauses == NULL) {
        if ((x->body_pauses = PyDict_New()) == NULL)
            goto done;
        x->body_pauses_epoch = ++epochs;
    }
    /* what a frame object of a real one without its function is made
       with (Python/frames.c:le_gen_body_frame) */
    if (x->body_globals == NULL) {
        x->body_globals = func->func_globals;
        x->body_builtins = builtins;
    }
    found = PyDict_GetItem(x->body_pauses, key);
    if (found != NULL) {
        at = (code_t *)PyLong_AsVoidPtr(PyTuple_GET_ITEM(found, 1));
        goto done;
    }
    entry = le_gen_pause_compile(co, x, func->func_globals, builtins, p, &at);
    if (entry == NULL)
        goto done;
    if (entry == Py_None) {
        Py_DECREF(entry);
        PyErr_SetString(PyExc_SystemError,
                        "LeJIT: a paused body's entry failed to compile");
        at = NULL;
        goto done;
    }
    kept = Py_BuildValue("(NN)", entry, PyLong_FromVoidPtr(at));
    if (kept == NULL || PyDict_SetItem(x->body_pauses, key, kept) < 0)
        at = NULL;
    Py_XDECREF(kept);
done:
    if (key != p->key) {
        Py_DECREF(key);
        if (at != NULL) {
            p->last_globals = func->func_globals;
            p->last_builtins = builtins;
            p->last_at = at;
            p->epoch = x->body_pauses_epoch;
        }
    }
    else if (at != NULL) {
        p->entry = at;
        p->epoch = x->body_pauses_epoch;
    }
    return at;
}

/* the words of a body of 'func' paused as 'p' says: those of the real
   object 'real' asked for while it ran, else those of a new block, in
   '*pc'; its tiny stack allocated, its words zeroed at '*words', listed
   highest first, and its call address the entry. NULL with an
   exception. */
static le_gen_words_t *
pause_words(le_gen_pause_t *p, PyFunctionObject *func, PyObject *real,
            le_compact_t **pc, PyObject ***words)
{
    PyCodeObject *co = (PyCodeObject *)func->func_code;
    le_code_extra_t *x = le_code_extra(co);
    le_layout_t *layout;
    le_compact_t *c = NULL;
    le_gen_words_t *w;
    code_t *at;
    char *stack;
    long depth = PAUSE_DEPTH(co, p);
    if (x == NULL || (at = pause_entry(co, x, p, func)) == NULL)
        return NULL;
    if (real == NULL &&
        ((layout = p->layout != NULL
                       ? p->layout
                       : (p->layout = le_gen_layout(co))) == NULL ||
         (c = LeBlock_New(layout)) == NULL))
        return NULL;
    LE_CODE_ENTERED(x);
    stack = le_gen_stack_new(x->body_stack - sizeof(le_gen_top_t) +
                             LE_GEN_STACK_UNCOUNTED);
    if (stack == NULL) {
        if (c != NULL)
            le_compact_drop(c);
        return NULL;
    }
    if (real != NULL)
        w = le_gen_real_words(real);
    else {
        w = LE_GEN_BLOCK_WORDS(c);
        Py_INCREF(func);
        c->slots[2] = (uintptr_t)func;
    }
    w->call = at;
    w->stack = stack;
    LE_GEN_TOP(stack)->owner = w;
    LE_GEN_TOP(stack)->sp = stack - depth;
    ((PyObject **)(stack - LE_GEN_FRAME_DEPTH))[0] = NULL; /* frame_obj */
    memset(stack - depth, 0, depth - LE_GEN_FRAME_DEPTH);
    *pc = c;
    *words = (PyObject **)(stack - depth);
    return w;
}

/* the words written at 'words' of the generator of words 'w' each given
   a reference of its own; -1 with an exception */
static int
pause_words_own(le_gen_pause_t *p, le_gen_words_t *w, PyObject **words)
{
    int i;
    /* the first listed is the highest */
    for (i = 0; i < p->nwords; i++) {
        PyObject *v = words[p->nwords - 1 - i];
        if (p->kinds[i] == LE_GEN_PAUSE_GEN)
            Le_INCREF((uintptr_t)v | LE_COMPACT_TAG);
        else
            Py_XINCREF(v);
    }
#if LE_HAS_EXC_INFO_VALUE_ONLY
    if (p->handled >= 0) {
        PyObject **saved = &words[p->nwords - 1 - p->handled];
        /* out of memory, the block is left: closing it would run it */
        if (le_gen_exc_take(LE_GEN_FRAME_BASE(w->stack), *saved) < 0)
            return -1;
        Py_SETREF(*saved, Py_NewRef(Py_None));
    }
#else
    (void)w;
#endif
    return 0;
}

DEFINEFN PyObject **
le_gen_pause_new(le_gen_pause_t *p, char *call_base)
{
    PyObject **words;
    le_compact_t *c;
    /* the real object something asked for while the body ran is filled
       instead of a block */
    PyObject *real = le_frame_coro_take(call_base);
    le_gen_words_t *w = pause_words(p, p->func, real, &c, &words);
    if (w == NULL) {
        if (real != NULL) {
            /* it can't pause: ended where it is, as an error there ends
               it */
            le_gen_real_finished(real);
            Py_DECREF(real);
        }
        return NULL;
    }
    le_frame_carried(call_base, LE_GEN_FRAME_BASE(w->stack));
    pausing = c;
    pausing_real = real;
    return words;
}

DEFINEFN PyObject *
le_gen_pause_end(le_gen_pause_t *p, PyObject *value)
{
    PyCodeObject *co = (PyCodeObject *)p->func->func_code;
    le_compact_t *c = pausing;
    PyObject *real = pausing_real;
    le_gen_words_t *w =
        real != NULL ? le_gen_real_words(real) : LE_GEN_BLOCK_WORDS(c);
    pausing = NULL;
    pausing_real = NULL;
    if (pause_words_own(p, w, (PyObject **)(w->stack - PAUSE_DEPTH(co, p))) <
        0)
        return NULL;
    Py_INCREF(value);
    if (real != NULL) {
        le_gen_publish(real);
        return psyco_coro_suspend_keep(real, value, 1);
    }
    return psyco_coro_suspend_keep((PyObject *)c, value, 0);
}

/* le_gen_pause_inlined's words of 'real' where something asked for it,
   else of a new block in '*pc'; false with an exception */
static bool
pause_inlined(le_gen_pause_t *p, PyFunctionObject *func, PyObject **words,
              PyFrameObject *frame, PyObject *real, le_compact_t **pc)
{
    PyObject **at;
    le_gen_words_t *w = pause_words(p, func, real, pc, &at);
    int i;
    if (w == NULL) {
        Py_XDECREF(frame);
        return false;
    }
    for (i = 0; i < p->nwords; i++)
        if (p->kinds[i] != LE_GEN_PAUSE_NULL)
            at[p->nwords - 1 - i] = words[i];
    if (pause_words_own(p, w, at) < 0) {
        Py_XDECREF(frame);
        if (*pc != NULL)
            le_compact_drop(*pc);
        return false;
    }
    if (frame != NULL)
        le_frame_body_given(frame, LE_GEN_FRAME_BASE(w->stack));
    if (real != NULL)
        le_gen_publish(real);
    return true;
}

DEFINEFN le_compact_t *
le_gen_pause_inlined(le_gen_pause_t *p, PyFunctionObject *func,
                     PyObject **words, PyFrameObject *frame)
{
    le_compact_t *c;
    return pause_inlined(p, func, words, frame, NULL, &c) ? c : NULL;
}

DEFINEFN PyObject *
le_gen_pause_inlined_real(le_gen_pause_t *p, PyFunctionObject *func,
                          PyObject **words, PyFrameObject *frame)
{
    le_compact_t *c;
    PyObject *real = le_frame_left_coro_take(frame);
    if (real == NULL) {
        Py_DECREF(frame);
        PyErr_SetString(PyExc_SystemError,
                        "LeJIT: a generator's object was not kept");
        return NULL;
    }
    if (!pause_inlined(p, func, words, frame, real, &c)) {
        le_gen_real_finished(real);
        Py_DECREF(real);
        return NULL;
    }
    return real;
}

/*** Steps from C ***/

/* ceval tests eval_breaker as a body starts, and as it resumes but at a
   yield from or an await (pyruntime.c:le_eval_breaker_due_at_entry): a
   step from C does too, as any entry from C does. With an event that may
   raise, a paused body goes on in ceval, which handles it where ceval would,
   in the frame it is due in; else the handler runs here, and what it raises is
   thrown into the body. The step's context, LE_RETURN_ERROR for a throw. */
static long
breaker_at_step(le_gen_words_t *w, PyThreadState *ts, int state, long k)
{
    le_call_record_t *r = NULL;
    int pos = 0, h;
    if (k != 0 || (state != LE_GEN_CREATED && state != LE_GEN_SUSPENDED) ||
        !le_eval_breaker_due_at_entry(ts, code_of(w), -1))
        return k;
    if (state == LE_GEN_SUSPENDED) {
        if ((r = le_gen_record(w)) == NULL)
            return k; /* in ceval's hands */
        pos = r->frame[0].f_lasti + LE_UNIT;
    }
    h = le_eval_breaker_handle_quiet();
    if (h == 0 && r != NULL && le_gen_hand_off(w))
        return k;
    if (h == 0 && le_eval_breaker_due_at_entry(ts, code_of(w), pos))
        h = le_eval_breaker_handler();
    return h < 0 ? LE_RETURN_ERROR : k;
}

/* A step is a call (GS 8): one compare of the stack pointer with the
   thread's threshold, which a changed setting or a level near the
   recursion limit trips. Past it, where the call's guard says to take the
   checked way (Python/settings.c:le_call_guard), a paused body with a
   tool on goes on in ceval, and a level at the limit raises
   RecursionError. True where it raised. */
static bool
step_refused(le_gen_words_t *w, PyThreadState *ts, int state)
{
    if (__builtin_expect((uintptr_t)__builtin_frame_address(0) >=
                             le_thread_state_get()->c_stack_soft_limit,
                         1))
        return false;
    if (le_call_guard() == 0)
        return false;
    if (state == LE_GEN_SUSPENDED && le_tracing_now(ts, code_of(w)) &&
        le_gen_hand_off(w))
        return false;
    return le_depth_test(ts) != 0;
}

/* C's own level count, taken and tested as ceval's entry takes it, where
   CPython keeps one apart from Python's; true where it raised */
static inline bool
c_levels_enter(PyThreadState *ts)
{
#if LE_HAS_C_RECURSION_REMAINING || LE_HAS_C_STACK_SOFT_LIMIT
    LE_C_RECURSION_TAKE(ts);
    if (LE_C_RECURSION_ENTER(ts)) {
        LE_C_RECURSION_GIVE(ts);
        return true;
    }
#endif
    (void)ts;
    return false;
}

static inline void
c_levels_leave(PyThreadState *ts)
{
#if LE_HAS_C_RECURSION_REMAINING || LE_HAS_C_STACK_SOFT_LIMIT
    LE_C_RECURSION_LEAVE(ts);
    LE_C_RECURSION_GIVE(ts);
#endif
    (void)ts;
}

/* one step: the body resumed in context 'k' with 'sent' (a new reference,
   NULL in the error context) */
static le_send_t
step_c(le_gen_words_t *w, PyObject *sent, long k, int state, PyObject **out)
{
    PyThreadState *ts = PyThreadState_GET();
    /* a frameless run, as the entry glue's are, so walks find the body
       from the frame it is stepped from */
    FrameRuntime run = {.ts = ts, .step = 1};
    PyObject *r;
    le_thread_state *t;
    uintptr_t low;
    int limit;
    bool block = real_of(w) == NULL;
    bool runs = state == LE_GEN_SUSPENDED || state == LE_GEN_CREATED;
    PyCodeObject *co = code_of(w);
    /* refused, the generator ends, as ceval clears the frame it refuses.
       Where CPython counts C's levels apart from Python's, the step takes
       C's share as ceval's entry does, or C nesting through generators
       (sum() of a generator that sums another) runs off the stack where
       CPython raises RecursionError. */
    if (runs && (step_refused(w, ts, state) || c_levels_enter(ts))) {
        Py_XDECREF(sent);
        le_gen_end_unrun(real_of(w), w);
        *out = NULL;
        return LE_SEND_ERROR;
    }
    if ((k = breaker_at_step(w, ts, state, k)) == LE_RETURN_ERROR)
        Py_CLEAR(sent);
    le_thread_state_enter();
    t = le_thread_state_get();
    low = t->depth_low;
    limit = t->depth_limit;
    r = le_gen_step_glue(w, sent, k,
                         psyco_complete_frame(le_frame_current(ts)),
                         LE_GEN_RUNNING_STUB(kind_of(w)), &run);
    if (runs)
        c_levels_leave(ts);
    /* the recursion mark put back, as an entry from C puts back its own:
       where the body's calls moved it on, it holds only while they run */
    if (t->depth_low != low) {
        t->depth_limit = limit;
        le_thread_depth_low_set(low);
        le_depth_limit_seen(ts);
    }
    /* a block made real while it ran: the body paused or ended through
       the real one's words, which the block's are made to match for
       whoever reads them after the step */
    if (block && (BLOCK_OF(w)->head & LE_COMPACT_TAG)) {
        le_gen_words_t *now = le_gen_real_words(
            (PyObject *)LE_COMPACT_POINTER(BLOCK_OF(w)->head));
        w->call = now->call;
        w->stack = now->stack;
    }
    if (r == (PyObject *)1)
        r = le_return_from_c(co, r);
    *out = r;
    if (r == NULL)
        return LE_SEND_ERROR;
    return LE_GEN_IS_FINISHED(w->call) ? LE_SEND_RETURN : LE_SEND_NEXT;
}

DEFINEFN le_send_t
le_gen_send_c(le_gen_words_t *w, PyObject *sent, PyObject **out)
{
    return le_gen_send_c_at(w, sent, le_gen_state(w->call), out);
}

DEFINEFN le_send_t
le_gen_send_c_at(le_gen_words_t *w, PyObject *sent, int state, PyObject **out)
{
    *out = NULL;
    if (state == LE_GEN_FINISHED) {
        /* as gen_send_ex2 answers, running nothing */
        if (kind_of(w) == LE_GEN_COROUTINE) {
            PyErr_SetString(PyExc_RuntimeError,
                            "cannot reuse already awaited coroutine");
            return LE_SEND_ERROR;
        }
        Py_INCREF(Py_None);
        *out = Py_None;
        return LE_SEND_RETURN;
    }
    Py_INCREF(sent);
    return step_c(w, sent, 0, state, out);
}

DEFINEFN le_send_t
le_gen_throw_c(le_gen_words_t *w, PyObject **out)
{
    *out = NULL;
    LE_STAT(le_stat_gen_throws++);
    return step_c(w, NULL, LE_RETURN_ERROR, le_gen_state(w->call), out);
}

DEFINEFN le_send_t
le_gen_throw_in_c(le_gen_words_t *w, PyObject **out)
{
    *out = NULL;
    LE_STAT(le_stat_gen_throws++);
    return step_c(w, NULL, LE_GEN_THROW_IN, le_gen_state(w->call), out);
}

/*** The stack a body's code uses ***/

DEFINEFN void
psyco_stack_seen(PsycoObject *po)
{
    long *need;
    if (!LE_BODY_CODE(po))
        return;
    need = (long *)CompileTime_Get(LOC_SEGMENT->source)->value;
    if ((long)need != 1 && po->stack_depth > *need)
        *need = po->stack_depth;
}

/* After a compile or a patch called out from compiled code: if that code
   is a body's whose stack is now smaller than its compiles need, the
   stack moves to one big enough. 'base_word' and 'rsp_word', on the
   thread's stack, hold the body's frame base and the stack pointer it
   goes back to; 'body_word', if not NULL, is a copy of the frame base,
   on either stack. The body's own frame is all there is on its stack,
   and these are the only words that point into it. */
/* how many words above the stack pointer, on the thread's stack, may point
   into a body's stack: a call's frame base and arguments, its padding and
   the word holding the body's frame base, below what a stub saves */
#define LE_GEN_FIT_SCAN 64

static void
word_moved(char **word, char *lo, char *hi, long d)
{
    if (word == NULL)
        return;
    if ((char *)word >= lo && (char *)word < hi)
        word = (char **)((char *)word + d);
    if (*word >= lo && *word < hi)
        *word += d;
}

/* a copy of the stack 'old' (its top included) in a new one of 'need'
   bytes and more, the old one's words moved by the new one's address
   less the old one's, in '*pd'; the old one is left as it was */
static char *
stack_copy(char *old, long need, char **plo, long *pd)
{
    le_gen_top_t *top = LE_GEN_TOP(old);
    char *stack = le_gen_stack_new(need), *lo;
    long size;
    if (stack == NULL)
        Py_FatalError("lejit: no memory to grow a generator's stack");
    lo = old - (top->size - POOL_HEAD);
    size = LE_GEN_TOP(stack)->size;
    *pd = stack - old;
    memcpy(lo + *pd, lo, old - lo);
    LE_GEN_TOP(stack)->size = size;
    *plo = lo;
    return stack;
}

/* the paused generators of 'co' other than the one on 'running', on
   stacks smaller than 'need', moved to stacks big enough: the code that
   grew the need is reached from their bodies by jumps already patched,
   with no stub to move them */
static void
paused_fit(PyCodeObject *co, long need, char *running)
{
    pool_head_t *h, *next;
    for (h = le_gen_handed_out.next; h != &le_gen_handed_out; h = next) {
        char *old = stack_of(h), *stack, *lo;
        le_gen_top_t *top = LE_GEN_TOP(old);
        le_gen_words_t *w = top->owner;
        long d;
        next = h->next;
        if (old == running || (long)POOL_HEAD + need <= (long)top->size ||
            top->marker != le_gen_marker || w == NULL || w->stack != old ||
            le_gen_state(w->call) != LE_GEN_SUSPENDED || code_of(w) != co)
            continue;
        stack = stack_copy(old, need, &lo, &d);
        /* the stack pointer it resumes with */
        word_moved(&top->sp, lo, old, d);
        le_frame_moved(LE_GEN_FRAME_BASE(old), LE_GEN_FRAME_BASE(stack));
        w->stack = stack;
        le_gen_stack_free(old);
    }
}

DEFINEFN void
le_gen_stack_fit(char **base_word, char **rsp_word, char **body_word)
{
    le_gen_top_t *top = (le_gen_top_t *)*base_word;
    le_gen_words_t *w;
    PyCodeObject *co;
    le_code_extra_t *x;
    char *old, *stack, *lo;
    long need, d;
    if (top == NULL || top->marker != le_gen_marker)
        return;
    w = top->owner;
    co = code_of(w);
    x = le_code_extra(co);
    old = (char *)(top + 1);
    need = x->body_stack - (long)sizeof(le_gen_top_t) + LE_GEN_STACK_UNCOUNTED;
    if (x->body_stack_fitted < x->body_stack) {
        x->body_stack_fitted = x->body_stack;
        paused_fit(co, need, old);
    }
    if ((long)POOL_HEAD + need <= (long)top->size)
        return;
    /* all of it: the stack pointer may be on the thread's stack, in a
       call from the body */
    stack = stack_copy(old, need, &lo, &d);
    word_moved(body_word, lo, old, d);
    word_moved(rsp_word, lo, old, d);
    word_moved(base_word, lo, old, d);
    if (*rsp_word < lo + d || *rsp_word >= stack) {
        /* stopped on the thread's stack, back from a call the body made
           (x64/iencoding.c:body_call_words): the call's frame base, which
           the body's R12 is restored from, sits above that stack pointer,
           with the registers the stub saved */
        char **at = (char **)*rsp_word;
        int k;
        for (k = 0; k < LE_GEN_FIT_SCAN; k++)
            if (at[k] >= lo && at[k] < old)
                at[k] += d;
    }
    le_frame_moved(LE_GEN_FRAME_BASE(old), LE_GEN_FRAME_BASE(stack));
    w->stack = stack;
    le_gen_stack_free(old);
}

/* whether a coroutine of 'func' made now would record its origin or be
   given to a wrapper */
static bool
coro_watched_now(PyFunctionObject *func)
{
    PyThreadState *ts = PyThreadState_GET();
    if (!(((PyCodeObject *)func->func_code)->co_flags & CO_COROUTINE))
        return false;
#if LE_HAS_COROUTINE_WRAPPER
    if (ts->coroutine_wrapper != NULL)
        return true;
#endif
    return ts->coroutine_origin_tracking_depth != 0;
}

DEFINEFN PyObject *
le_gen_new_real(PyObject *func, PyObject **params, long n)
{
    le_compact_t *c;
    PyObject *g;
    int r = le_gen_compiled((PyFunctionObject *)func);
    if (r < 0)
        return NULL;
    /* CPython's own call, which leaves it to ceval, or records a
       coroutine's origin or gives it to a wrapper */
    if (r == 0 || coro_watched_now((PyFunctionObject *)func)) {
        PyObject *t = PyTuple_New(n);
        long i;
        if (t == NULL)
            return NULL;
        for (i = 0; i < n; i++) {
            Py_INCREF(params[i]);
            PyTuple_SET_ITEM(t, i, params[i]);
        }
        g = le_call_with_params(func, t);
        Py_DECREF(t);
        return g;
    }
    c = le_gen_create((PyFunctionObject *)func, params, n);
    if (c == NULL)
        return NULL;
    Le_INCREF((uintptr_t)c | LE_COMPACT_TAG);
    g = le_compact_real(c);
    le_compact_drop(c);
    return g;
}

DEFINEFN PyObject *
le_gen_new_real_tuple(PyObject *func, PyObject *params)
{
    return le_gen_new_real(func, &PyTuple_GET_ITEM(params, 0),
                           (long)PyTuple_GET_SIZE(params));
}

/*** A yield from's or await's loop thrown into (GS 24) ***/

/* the inner's method 'name' (a new reference), looked up by the name
   interned once in '*interned', as CPython looks it up: NULL with nothing
   raised where it has none, else with the error */
static PyObject *
inner_method(PyObject *inner, const char *name, PyObject **interned)
{
    PyObject *meth = NULL;
    if (*interned == NULL &&
        (*interned = PyUnicode_InternFromString(name)) == NULL)
        return NULL;
    (void)le_lookup_attr(inner, *interned, &meth);
    return meth;
}

/* the inner closed as CPython's gen_close_iter closes it: -1 with the
   error its close() raised */
static int
inner_close(PyObject *inner)
{
    static PyObject *close_name;
    le_gen_words_t *w;
    PyObject *meth, *r;
    if ((PyGen_CheckExact(inner) || PyCoro_CheckExact(inner)) &&
        (w = le_gen_words_of(inner)) != NULL)
        r = le_gen_close(inner, w);
    else {
        meth = inner_method(inner, "close", &close_name);
        if (meth == NULL) {
            if (PyErr_Occurred())
                PyErr_WriteUnraisable(inner);
            return 0;
        }
        r = PyObject_CallFunctionObjArgs(meth, NULL);
        Py_DECREF(meth);
    }
    if (r == NULL)
        return -1;
    Py_DECREF(r);
    return 0;
}

DEFINEFN int
le_gen_throw_inner(PyObject *inner, long k, PyObject *out[])
{
    static PyObject *throw_name;
    PyObject *typ, *val, *tb, *meth, *r;
    le_gen_words_t *w;
    out[0] = NULL;
    if (le_gen_inner_thrown) {
        le_gen_inner_thrown = false;
        goto raised;
    }
    PyErr_Fetch(&typ, &val, &tb);
    if (k == LE_RETURN_ERROR &&
        PyErr_GivenExceptionMatches(typ, PyExc_GeneratorExit)) {
        /* closed, its error, if any, raised in place of GeneratorExit,
           which goes on as it was, made an object only where a handler
           takes it, as CPython's close leaves it */
        if (inner_close(inner) < 0) {
            Py_DECREF(typ);
            Py_XDECREF(val);
            Py_XDECREF(tb);
            return -1;
        }
        PyErr_Restore(typ, val, tb);
        return -1;
    }
    PyErr_NormalizeException(&typ, &val, &tb);
    if (tb != NULL)
        PyException_SetTraceback(val, tb);
    if ((PyGen_CheckExact(inner) || PyCoro_CheckExact(inner)) &&
        (w = le_gen_words_of(inner)) != NULL) {
        le_send_t s =
            le_gen_throw(inner, w, k == LE_RETURN_ERROR, typ, val, tb, &r);
        Py_DECREF(typ);
        Py_XDECREF(val);
        Py_XDECREF(tb);
        if (s == LE_SEND_NEXT) {
            out[0] = r;
            return 1;
        }
        if (s == LE_SEND_RETURN)
            goto returned;
        goto raised;
    }
    meth = inner_method(inner, "throw", &throw_name);
    if (meth == NULL) {
        /* none: raised in the body itself */
        if (PyErr_Occurred()) {
            Py_DECREF(typ);
            Py_XDECREF(val);
            Py_XDECREF(tb);
            return -1;
        }
        PyErr_Restore(typ, val, tb);
        return -1;
    }
#if LE_HAS_GEN_THROW_ARGS_DEPRECATED
    r = PyObject_CallFunctionObjArgs(meth, val, NULL);
#else
    r = PyObject_CallFunctionObjArgs(meth, typ, val, tb, NULL);
#endif
    Py_DECREF(meth);
    Py_DECREF(typ);
    Py_XDECREF(val);
    Py_XDECREF(tb);
    if (r != NULL) {
        out[0] = r;
        return 1;
    }
raised:
    if (!PyErr_ExceptionMatches(PyExc_StopIteration))
        return -1;
    if (_PyGen_FetchStopIterationValue(&r) < 0)
        return -1;
returned:
#if LE_HAS_OPCODE_CLEANUP_THROW
    /* the body's handler around the yield takes the value from it */
    if (r == Py_None)
        PyErr_SetNone(PyExc_StopIteration);
    else
        _PyGen_SetStopIterationValue(r);
    Py_DECREF(r);
    return -1;
#else
    out[0] = r;
    return 0;
#endif
}
