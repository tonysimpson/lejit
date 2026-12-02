/*
 * The compact heap: instances kept out of CPython's allocator (compact.h),
 * after Armin Rigo's compact objects in Psyco 1.5. Blocks are allocated
 * from the Boehm-Demers-Weiser allocator (vendor/bdwgc) with its collector
 * off: every block is freed by LeJIT.
 *
 * Only compiled code and LeJIT's own C hold compact instances, and each
 * holder counts its reference in the block's count (compact.h), as an
 * object's reference count is kept. A block is freed as its count reaches
 * zero (le_compact_free). Cycles of blocks are found as CPython finds its
 * own, by trial deletion (cycles_find), and made real, so that CPython's
 * collector frees them, running finalisers and weakref callbacks as it
 * does for its own cycles and counting them in gc.collect()'s result.
 * Every block not made real is listed on its thread's list, so that the
 * finder finds them.
 */
#include "compact.h"
#include "Objects/pobject.h"
#include "Objects/ptypeobject.h"
#include "segments.h"
#include "Python/frames.h"
#include "idslots.h"
#include <gc.h>
#include <gc_mark.h>
#include <pthread.h>
#include <sys/mman.h>

static bool heap_ready = false;

/* Each thread lists the blocks it made, so that the cycle finder finds
   them: those from 'young' on were made since the finder last looked at
   this list, and 'at_whole' were listed after it last looked at every
   block. A block freed or made real leaves a hole, squeezed out when the
   finder looks or the list is full. A thread's list stays after it ends, until
   the finder finds it empty. */
typedef struct thread_blocks_s {
    /* compiled code reads these three (compact.h:LE_THREAD_BLOCKS...) */
    GC_hidden_pointer *blocks;
    size_t nblocks;
    size_t limit; /* where le_compact_new is called (limit_set) */
    size_t room;
    size_t young;
    size_t at_whole;
    size_t holes; /* entries of blocks freed or made real (HOLE) */
    int gone;     /* its thread has ended */
    struct thread_blocks_s *next;
} thread_blocks_t;

static thread_blocks_t *all_threads = NULL;
/* in the static TLS block (initial-exec), read straight off %fs, not
   looked up through __tls_get_addr */
static _Thread_local thread_blocks_t *mine
    __attribute__((tls_model("initial-exec"))) = NULL;
_Static_assert(offsetof(thread_blocks_t, blocks) == LE_THREAD_BLOCKS &&
                   offsetof(thread_blocks_t, nblocks) == LE_THREAD_NBLOCKS &&
                   offsetof(thread_blocks_t, limit) == LE_THREAD_LIMIT,
               "compact.h's thread list words");

DEFINEFN long
le_compact_mine_at(void)
{
    char *tp;
    __asm__("mov %%fs:0, %0" : "=r"(tp));
    return (char *)&mine - tp;
}
static pthread_key_t gone_key;

/* a real object's head, marked to be freed (as it is aligned) */
#define FREED ((uintptr_t)8)
/* the head of a block freed early (le_compact_free_dropped), kept for
   reuse */
#define TOMB LE_COMPACT_TOMB
/* a thread's list's entry for a block freed or made real */
#define HOLE GC_HIDE_POINTER(NULL)

/* Blocks freed early, kept for le_compact_new by size in words, as
   CPython's allocator reuses a freed object's memory at once: the next
   block made is the one freed last, still in cache. A generator's block
   is as big as its frame. */
#define FREE_SIZES LE_FREE_SIZES
DEFINEVAR le_compact_t *le_compact_free_blocks[FREE_SIZES];
/* and compact lists' item arrays of objects, by room (raw items' arrays
   are freed) */
#define FREE_ITEMS 64
static uintptr_t *free_items[FREE_ITEMS];
#if ALL_CHECKS
/* the word every block on a free list holds in its slots: untagged, and
   neither a layout nor an object */
#define POISON ((uintptr_t)0xDEADDEADDEADDEA0)
static void
poison(le_compact_t *c, size_t size);
static void
reused(le_compact_t *c, size_t size);
#endif

static void
items_free(uintptr_t *items, Py_ssize_t allocated, int kind)
{
    if (items == NULL)
        return;
    if (allocated < FREE_ITEMS && kind == LE_LIST_OBJECT) {
        items[0] = (uintptr_t)free_items[allocated];
        free_items[allocated] = items;
    }
    else
        GC_FREE(items);
}

static int
hooks_pending(void *unused);
static int
cycles_pending(void *unused);

DEFINEFN bool
le_compact_pending_is_own(int (*func)(void *))
{
    return func == cycles_pending || func == hooks_pending;
}

DEFINEVAR le_layout_t *le_list_layouts[LE_LIST_KINDS];

/* the layout of block c, not made real */
#define LAYOUT_OF(c) ((le_layout_t *)LE_COMPACT_POINTER((c)->head))

/* whether block c is a compact list, not made real */
static inline bool
is_list_block(le_compact_t *c)
{
    return !(c->head & LE_COMPACT_TAG) && LAYOUT_OF(c)->tp == &PyList_Type;
}

/* whether block c is a compact set or frozenset, not made real */
static inline bool
is_set_block(le_compact_t *c)
{
    if (c->head & LE_COMPACT_TAG)
        return false;
    return LAYOUT_OF(c)->container == LE_CONTAINER_SET;
}

/* the table and owners of set block c freed, as it is */
static void
set_arrays_free(le_compact_t *c)
{
    le_compact_set_t *b = (le_compact_set_t *)c;
    if (b->table != NULL)
        GC_FREE(b->table);
    if (b->owners != NULL)
        GC_FREE(b->owners);
    b->table = NULL;
    b->owners = NULL;
    b->used = 0;
    b->mask = 0;
}

/* how many references list block c holds: its items', where they are
   objects, or a repeat's value's; the first is then *first */
static inline Py_ssize_t
list_refs(le_compact_t *c, uintptr_t **first)
{
    le_compact_list_t *b = (le_compact_list_t *)c;
    int kind = LE_LIST_KIND(LAYOUT_OF(c));
    if (kind == LE_LIST_OBJECT) {
        *first = b->items;
        return b->size;
    }
    *first = &b->value;
    return LE_LIST_REPEATED(kind) == LE_SLOT_OBJECT && b->size > 0;
}

/* whether list block c holds its items in an array */
static inline bool
list_array(le_compact_t *c)
{
    return LE_LIST_REPEATED(LE_LIST_KIND(LAYOUT_OF(c))) < 0;
}

/*** Counts (compact.h) ***/

DEFINEFN void
le_compact_link(uintptr_t w)
{
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return;
    LE_VERIFY(le_verify_word(w, "link"));
    c = (le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG);
    c->meta++;
}

DEFINEFN void
le_compact_unlink(uintptr_t w)
{
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return;
    LE_VERIFY(le_verify_unlink(w, "unlink"));
    c = (le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG);
    if (--c->meta == 0)
        le_compact_free(c);
}

DEFINEFN void
le_compact_drop(le_compact_t *c)
{
    le_compact_unlink((uintptr_t)c | LE_COMPACT_TAG);
}

static void
thread_free(thread_blocks_t *t)
{
    free(t->blocks);
    free(t);
}

/* each link block c holds, given to 'see': a slot's, an item's or an
   owner's word, tagged where it is one */
static void
block_links(le_compact_t *c, void (*see)(uintptr_t, void *), void *arg)
{
    le_layout_t *l;
    Py_ssize_t s;
    if (c->head & LE_COMPACT_TAG)
        return;
    l = LAYOUT_OF(c);
    if (l->ops != NULL)
        return;
    if (l->container == LE_CONTAINER_LIST) {
        uintptr_t *w;
        Py_ssize_t n = list_refs(c, &w);
        for (s = 0; s < n; s++) see(w[s], arg);
    }
    else if (l->container == LE_CONTAINER_SET) {
        le_compact_set_t *b = (le_compact_set_t *)c;
        size_t i;
        for (i = 0; b->owners != NULL && i <= b->mask; i++)
            see(b->owners[i], arg);
    }
    else
        for (s = 0; s < l->nslots; s++)
            if (l->kinds[s] == LE_SLOT_OBJECT)
                see(c->slots[s], arg);
}

/*** The cycle finder ***/

/* Head bits the finder sets on the blocks it looks at, while no Python
   runs: one it looks at, and one it found held from outside the cycles */
#define LOOKED ((uintptr_t)1 << 61)
#define HELD ((uintptr_t)1 << 62)

/* The finder looks at every block once a thread's list has grown by half
   since it last did, and by this many at least, as Boehm's collector ran
   once its heap grew by half: cycles of blocks alone run no finaliser, so
   only memory needs them found sooner. What only a cycle of blocks holds
   that has a finaliser is a real object, whose making counts towards
   CPython's own collections, after which the finder looks at the blocks
   made since it last looked (cycle_clock). */
#define GROWN_MIN 2000

static bool finding = false;      /* in cycles_find */
static bool cycles_asked = false; /* cycles_pending is queued */
static bool whole_asked = false;  /* and is to look at every block */

static void
set_index(le_compact_t *c, size_t i);

/* a link to a block looked at taken off its count ('by' -1), or put back
   (+1) */
static void
count_by(uintptr_t w, void *by)
{
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return;
    c = (le_compact_t *)(w - LE_COMPACT_TAG);
    if ((c->head & (LE_COMPACT_TAG | LOOKED)) == LOOKED)
        c->meta += (uintptr_t)(long)by;
}

typedef struct {
    le_compact_t **stack;
    size_t n;
} held_t;

/* the block of word w, if looked at and not yet found held, found held,
   and pushed to find what it holds */
static void
hold(uintptr_t w, void *arg)
{
    held_t *h = arg;
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return;
    c = (le_compact_t *)(w - LE_COMPACT_TAG);
    if ((c->head & (LE_COMPACT_TAG | LOOKED | HELD)) != LOOKED)
        return;
    c->head |= HELD;
    h->stack[h->n++] = c;
}

static void
hold_reached(held_t *h)
{
    while (h->n > 0) block_links(h->stack[--h->n], hold, h);
}

/* A block a compiled frame of this thread holds is held: the frame may
   hold it without counting it */
static int
frame_holds(void *value, int form, int owned, void *arg)
{
    (void)owned;
    if (form == LE_FORM_COMPACT)
        hold((uintptr_t)value | LE_COMPACT_TAG, arg);
    return 0;
}

/* t's list from 'from' to 'to' without its holes, from 'at' on; where it
   ends */
static size_t
squeeze(thread_blocks_t *t, size_t from, size_t to, size_t at)
{
    size_t i;
    for (i = from; i < to; i++)
        if (t->blocks[i] != HOLE) {
            set_index((le_compact_t *)GC_REVEAL_POINTER(t->blocks[i]), at);
            t->blocks[at++] = t->blocks[i];
        }
    return at;
}

/* t's list without its holes: its young part, or all of it ('whole') */
static void
list_squeeze(thread_blocks_t *t, bool whole)
{
    size_t old = whole ? squeeze(t, 0, t->young, 0) : t->young;
    size_t end = squeeze(t, t->young, t->nblocks, old);
    t->holes -= t->nblocks - end;
    t->nblocks = end;
    t->young = old;
}

/* how many more blocks t lists before the finder looks at every block */
static size_t
growth(thread_blocks_t *t)
{
    return t->at_whole / 2 > GROWN_MIN ? t->at_whole / 2 : GROWN_MIN;
}

/* where le_compact_new is next called for t: once its list has grown, or
   is full; above its count but where it is full */
static void
limit_set(thread_blocks_t *t)
{
    size_t at = t->at_whole + growth(t) + t->holes;
    if (at <= t->nblocks)
        at = t->nblocks + growth(t);
    t->limit = at < t->room ? at : t->room;
}

static void
cycles_ask(bool whole)
{
    PyObject *t, *v, *tb;
    whole_asked |= whole;
    if (cycles_asked)
        return;
    /* some versions set an error when the call can't be added */
    PyErr_Fetch(&t, &v, &tb);
    if (Py_AddPendingCall(cycles_pending, NULL) == 0)
        cycles_asked = true;
    else
        PyErr_Clear();
    PyErr_Restore(t, v, tb);
}

/* Trial deletion, as CPython's collector does it (Neil Schemenauer's and
   Tim Peters's), over the blocks made since it last looked, or over every
   block ('whole'). A block whose count the links from the blocks looked at
   don't explain is held from outside them: by compiled code, C, or an
   older block. It is held, with every block it reaches, and so is every
   block a compiled frame of this thread holds, as the frame may not count
   it. The rest are cycles of blocks nothing else holds, and what only they
   hold: each is made real, then its own reference to its real object let
   go, so that only the real objects hold each other, as the garbage
   CPython's collector finds, which frees them, counting them in
   gc.collect()'s result. */
static void
cycles_find(bool whole)
{
    thread_blocks_t *t, **link;
    le_compact_t **looked;
    held_t held;
    size_t n = 0, i, ngarbage = 0;
    if (!heap_ready || finding)
        return;
    finding = true;
    le_signals_onstack();
    for (t = all_threads; t != NULL; t = t->next)
        n += t->nblocks - (whole ? 0 : t->young);
    /* out of memory: nothing found this time */
    looked = n > 0 ? malloc(2 * n * sizeof(*looked)) : NULL;
    if (looked != NULL) {
        held.stack = looked + n;
        held.n = 0;
        n = 0;
        for (t = all_threads; t != NULL; t = t->next)
            for (i = whole ? 0 : t->young; i < t->nblocks; i++)
                if (t->blocks[i] != HOLE) {
                    le_compact_t *c =
                        (le_compact_t *)GC_REVEAL_POINTER(t->blocks[i]);
                    c->head |= LOOKED;
                    looked[n++] = c;
                }
        for (i = 0; i < n; i++) block_links(looked[i], count_by, (void *)-1L);
        for (i = 0; i < n; i++)
            if (looked[i]->meta != 0)
                hold((uintptr_t)looked[i] | LE_COMPACT_TAG, &held);
        hold_reached(&held);
        for (i = 0; i < n && (looked[i]->head & HELD); i++);
        if (i < n) {
            psyco_frames_visit(frame_holds, &held);
            hold_reached(&held);
        }
        /* the counts as they were */
        for (i = 0; i < n; i++) block_links(looked[i], count_by, (void *)1L);
        for (i = 0; i < n; i++) {
            le_compact_t *c = looked[i];
            if (!(c->head & HELD))
                looked[ngarbage++] = c;
            c->head &= ~(LOOKED | HELD);
        }
        /* held while they are made real, which may run Python */
        for (i = 0; i < ngarbage; i++) looked[i]->meta++;
        for (i = 0; i < ngarbage; i++)
            if (!(looked[i]->head & LE_COMPACT_TAG)) {
                PyObject *r = le_compact_real(looked[i]);
                if (r == NULL)
                    PyErr_Clear(); /* left compact: found again later */
                Py_XDECREF(r);
            }
        for (i = 0; i < ngarbage; i++) le_compact_drop(looked[i]);
        free(looked);
    }
    for (link = &all_threads; (t = *link) != NULL;) {
        list_squeeze(t, whole);
        t->young = t->nblocks;
        if (whole)
            t->at_whole = t->nblocks;
        limit_set(t);
        if (t->nblocks == 0 && __atomic_load_n(&t->gone, __ATOMIC_ACQUIRE)) {
            *link = t->next;
            thread_free(t);
        }
        else
            link = &t->next;
    }
    finding = false;
}

/* The clock is a tracked object kept in CPython's youngest generation, so
   that each of CPython's collections looks at it, and asks the finder to
   run after it (cycles_pending), at the next eval breaker check: a
   collection may run inside any allocation, where compiled frames have no
   map. */
static PyObject *cycle_clock = NULL;

static int
clock_traverse(PyObject *self, visitproc visit, void *arg)
{
    (void)self;
    (void)visit;
    (void)arg;
    if (!le_is_finalizing())
        cycles_ask(false);
    return 0;
}

static PyTypeObject Clock_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit._core.cycle_clock",
    .tp_basicsize = sizeof(PyObject),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = clock_traverse,
};

/* the clock made, or put back in the youngest generation */
static void
clock_young(void)
{
    if (cycle_clock != NULL) {
        PyObject_GC_UnTrack(cycle_clock);
        PyObject_GC_Track(cycle_clock);
        return;
    }
    /* held for good */
    if (PyType_Ready(&Clock_Type) == 0 &&
        (cycle_clock = (PyObject *)PyObject_GC_New(PyObject, &Clock_Type)) !=
            NULL)
        PyObject_GC_Track(cycle_clock);
    PyErr_Clear(); /* out of memory: made at the next run */
}

static int
cycles_pending(void *unused)
{
    PyObject *t, *v, *tb;
    bool whole = whole_asked;
    (void)unused;
    cycles_asked = whole_asked = false;
    if (le_is_finalizing())
        return 0;
    PyErr_Fetch(&t, &v, &tb);
    hooks_pending(NULL);
    cycles_find(whole);
    clock_young();
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return 0;
}

/* run as a thread ends, without the GIL: its lists go at a collection */
static void
thread_gone(void *t)
{
    __atomic_store_n(&((thread_blocks_t *)t)->gone, 1, __ATOMIC_RELEASE);
}

/* this thread's lists, made on first use; NULL with a MemoryError */
static thread_blocks_t *
this_thread(void)
{
    thread_blocks_t *t = mine;
    if (t != NULL)
        return t;
    t = calloc(1, sizeof(*t));
    if (t == NULL || pthread_setspecific(gone_key, t) != 0) {
        free(t);
        PyErr_NoMemory();
        return NULL;
    }
    t->next = all_threads;
    all_threads = t;
    mine = t;
    return t;
}

/*** Hooks into gc ***/

/* gc.collect(), gc.get_objects(), gc.get_referrers() and gc.get_referents()
   run the cycle finder over every block first, so that dead cycles of
   blocks are real, as their twins are in CPython: gc.collect() frees and
   counts them, the listers list them. The listers first make real the live
   blocks that compiled frames hold (before_lister). They are wrapped once the
   program has imported gc, as any program calling them has: importing it here
   would run importlib's Python code, which LeJIT compiles, in every program.
 */
static const char *const gc_listers[] = {"collect", "get_objects",
                                         "get_referrers", "get_referents"};
#define NLISTERS 4
static PyMethodDef lister_defs[NLISTERS];
static bool hooks_in = false;

/* Before the functions that list objects (not gc.collect()), the compact
   instances that compiled frames hold across the calls they are in are
   made real, so that they are listed, and the real objects they refer to
   have them as referrers, as in CPython. */
static void
before_lister(PyObject *original)
{
    if (strcmp(((PyCFunctionObject *)original)->m_ml->ml_name, "collect") != 0)
        psyco_frames_compact_real();
    le_compact_collect();
}

/* called as the original is, so that it sees its own arguments: it skips
   them, which a tuple made here would not be */
static PyObject *
lister_call(PyObject *original, PyObject *args, PyObject *kwargs)
{
    before_lister(original);
    return PyObject_Call(original, args, kwargs);
}

#if LE_HAS_VECTORCALL
static PyObject *
lister_fastcall(PyObject *original, PyObject *const *args, Py_ssize_t nargs,
                PyObject *kwnames)
{
    before_lister(original);
    return PyObject_Vectorcall(original, args, nargs, kwnames);
}
#endif

static int
hooks_pending(void *unused)
{
    PyObject *gc = NULL, *name;
    int i;
    if (hooks_in)
        return 0;
    name = PyUnicode_FromString("gc");
    if (name != NULL)
        gc = PyImport_GetModule(name);
    if (gc == NULL)
        goto done;
    for (i = 0; i < NLISTERS; i++) {
        PyObject *original = PyObject_GetAttrString(gc, gc_listers[i]);
        PyObject *wrapper;
        if (original == NULL || !PyCFunction_Check(original)) {
            Py_XDECREF(original);
            goto done;
        }
        lister_defs[i].ml_name = gc_listers[i];
        lister_defs[i].ml_meth = (PyCFunction)(void (*)(void))lister_call;
        lister_defs[i].ml_flags = METH_VARARGS | METH_KEYWORDS;
#if LE_HAS_VECTORCALL
        if (((PyCFunctionObject *)original)->m_ml->ml_flags & METH_FASTCALL) {
            lister_defs[i].ml_meth =
                (PyCFunction)(void (*)(void))lister_fastcall;
            lister_defs[i].ml_flags = METH_FASTCALL | METH_KEYWORDS;
        }
#endif
        lister_defs[i].ml_doc = ((PyCFunctionObject *)original)->m_ml->ml_doc;
        /* held for good: the wrapper's self */
        wrapper = PyCFunction_NewEx(&lister_defs[i], original, name);
        Py_DECREF(original);
        if (wrapper == NULL ||
            PyObject_SetAttrString(gc, gc_listers[i], wrapper) < 0) {
            Py_XDECREF(wrapper);
            goto done;
        }
        Py_DECREF(wrapper);
    }
    hooks_in = true;
done:
    PyErr_Clear(); /* not in: tried again at the finder's next run */
    Py_XDECREF(name);
    Py_XDECREF(gc);
    return 0;
}

static void
ignore_warning(char *msg, GC_word arg)
{
}

static size_t
block_size(le_layout_t *l)
{
    return 2 + (size_t)(l->nslots + l->reserved);
}

static void
heap_init(void)
{
    /* LeJIT frees every block itself: the collector never runs, not even
       once as it starts */
    GC_set_dont_precollect(1);
    GC_set_warn_proc(ignore_warning);
    GC_INIT();
    GC_disable();
    if (pthread_key_create(&gone_key, thread_gone) != 0)
        Py_FatalError("lejit: no thread key for the compact heap");
    heap_ready = true;
    cycles_ask(false);
}

static le_layout_t **layouts = NULL;
static size_t nlayouts = 0;
/* where layouts are made: memory mapped below 2 GB, a chunk at a time */
static char *layout_next = NULL, *layout_end = NULL;
#define LAYOUT_CHUNK (64 * 1024)
#define LAYOUT_SIZE ((sizeof(le_layout_t) + 15) & ~(size_t)15)
#if ALL_CHECKS
/* the chunks made, for the checks to know a layout */
#define CHUNKS_MAX 4096
static char *chunks[CHUNKS_MAX];
static size_t nchunks = 0;
#endif

static le_layout_t *
layout_alloc(void)
{
    le_layout_t *l;
    if (layout_next == layout_end) {
        void *chunk = mmap(NULL, LAYOUT_CHUNK, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
        if (chunk == MAP_FAILED)
            return NULL;
#if ALL_CHECKS
        if (nchunks == CHUNKS_MAX)
            return NULL;
        chunks[nchunks++] = chunk;
#endif
        layout_next = chunk;
        layout_end = layout_next + LAYOUT_CHUNK / LAYOUT_SIZE * LAYOUT_SIZE;
    }
    l = (le_layout_t *)layout_next;
    layout_next += LAYOUT_SIZE;
    return l;
}

static le_layout_t *
layout_of(PyTypeObject *tp, Py_ssize_t nslots, uintptr_t order,
          const unsigned char *kinds, uintptr_t reserved)
{
    size_t i;
    le_layout_t *l, **more;
    int32_t id_taken = 0;
    for (i = 0; i < nlayouts; i++) {
        l = layouts[i];
        if (l->tp != tp)
            continue;
        if (l->nslots == nslots && l->order == order &&
            l->reserved == reserved && memcmp(l->kinds, kinds, nslots) == 0)
            return l;
        id_taken |= l->id_taken;
    }
    more = realloc(layouts, (nlayouts + 1) * sizeof(*layouts));
    if (more == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    layouts = more;
    l = layout_alloc();
    if (l == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    l->tp = tp;
    l->nslots = nslots;
    l->order = order;
    l->reserved = reserved;
    l->id_taken = id_taken;
    l->container = tp == &PyList_Type ? LE_CONTAINER_LIST
                   : tp == &PySet_Type || tp == &PyFrozenSet_Type
                       ? LE_CONTAINER_SET
                       : LE_CONTAINER_NONE;
    memset(l->kinds, LE_SLOT_UNSET, sizeof(l->kinds));
    memcpy(l->kinds, kinds, nslots);
    l->raw = l->container == LE_CONTAINER_NONE && !reserved && nslots > 0
                 ? 2 + (uintptr_t)nslots
                 : 0;
    for (i = 0; i < (size_t)nslots; i++)
        if (kinds[i] == LE_SLOT_OBJECT)
            l->raw = 0;
    memset(l->next, 0, sizeof(l->next));
    l->ops = NULL;
    layouts[nlayouts++] = l;
    return l;
}

/* memory in the compact heap, scanned by the collector; NULL with a
   MemoryError */
static inline void *
heap_alloc(size_t size)
{
    void *p = GC_MALLOC(size);
    if (p == NULL)
        PyErr_NoMemory();
    return p;
}

DEFINEFN le_layout_t *
le_layout(PyTypeObject *tp, Py_ssize_t nslots, uintptr_t order,
          const unsigned char *kinds)
{
    return layout_of(tp, nslots, order, kinds, 0);
}

/* the order of a block of layout l once its unset slot s is set, last */
static uintptr_t
order_after(le_layout_t *l, Py_ssize_t s)
{
    uintptr_t order = 0;
    Py_ssize_t i, k, n = 0, last = -1;
    bool sorted = true;
    for (i = 0; i < l->nslots; i++) n += LE_SLOT_SET(l, i);
    for (i = 0; i <= n; i++) {
        if (i == n)
            k = s;
        else if (l->order != 0)
            k = (Py_ssize_t)((l->order >> (4 * i)) & 15);
        else
            for (k = last + 1; !LE_SLOT_SET(l, k); k++);
        sorted &= k > last;
        last = k;
        order |= (uintptr_t)k << (4 * i);
    }
    return sorted ? 0 : order;
}

DEFINEFN le_layout_t *
le_layout_store(le_layout_t *l, Py_ssize_t s, int kind)
{
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    uintptr_t order = l->order;
    le_layout_t *next;
    if (l->next[s][kind] != 0)
        return (le_layout_t *)(uintptr_t)l->next[s][kind];
    if (!LE_SLOT_SET(l, s))
        order = order_after(l, s);
    memcpy(kinds, l->kinds, sizeof(kinds));
    kinds[s] = (unsigned char)kind;
    next = layout_of(l->tp, l->nslots, order, kinds, l->reserved);
    if (next != NULL)
        l->next[s][kind] = (uint32_t)(uintptr_t)next;
    return next;
}

DEFINEFN le_layout_t *
le_layout_reserved(le_layout_t *l)
{
    return layout_of(l->tp, l->nslots, l->order, l->kinds, 1);
}

/* the types of the layouts with ops (le_compact_type_own) */
#define OWN_TYPES_MAX 4
static PyTypeObject *own_types[OWN_TYPES_MAX];

DEFINEFN bool
le_compact_type_own(PyTypeObject *tp)
{
    int i;
    for (i = 0; i < OWN_TYPES_MAX && own_types[i] != NULL; i++)
        if (own_types[i] == tp)
            return true;
    return false;
}

DEFINEFN le_layout_t *
le_layout_words(PyTypeObject *tp, Py_ssize_t nwords, const le_block_ops_t *ops)
{
    static const unsigned char none[1] = {0};
    size_t i;
    le_layout_t *l;
    for (i = 0; i < nlayouts; i++) {
        l = layouts[i];
        if (l->ops == ops && l->tp == tp && l->nslots == nwords)
            return l;
    }
    if (!le_compact_type_own(tp)) {
        for (i = 0; i < OWN_TYPES_MAX && own_types[i] != NULL; i++);
        if (i == OWN_TYPES_MAX) {
            PyErr_NoMemory();
            return NULL;
        }
        own_types[i] = tp;
    }
    l = layout_of(tp, 0, 0, none, 0);
    if (l == NULL)
        return NULL;
    /* a layout of no slots, given its words: none is ever unset or stored */
    l->nslots = nwords;
    l->raw = 0;
    l->ops = ops;
    return l;
}

DEFINEFN uintptr_t
le_compact_address(le_compact_t *c)
{
    le_layout_t *l;
    size_t i;
    if (c->head & LE_COMPACT_TAG)
        return LE_COMPACT_POINTER(c->head);
    l = (le_layout_t *)LE_COMPACT_POINTER(c->head);
    if (l->reserved) {
        if (c->slots[l->nslots] == 0)
            c->slots[l->nslots] = (uintptr_t)le_slot_reserve(l->tp);
        return c->slots[l->nslots];
    }
    /* the class's blocks made from now on keep a word for it */
    if (l->container == LE_CONTAINER_NONE && l->tp != &PyTuple_Type)
        for (i = 0; i < nlayouts; i++)
            if (layouts[i]->tp == l->tp)
                layouts[i]->id_taken = 1;
    return 0;
}

DEFINEVAR void *le_compact_pending = NULL;

static void
set_index(le_compact_t *c, size_t i)
{
    if (!(c->head & LE_COMPACT_TAG))
        c->head =
            (c->head & ~LE_INDEX_MASK) | ((uintptr_t)i << LE_INDEX_SHIFT);
}

/* the thread whose list has c at i, this one most likely; NULL if none */
static thread_blocks_t *
listed_by(le_compact_t *c, size_t i)
{
    GC_hidden_pointer hidden = GC_HIDE_POINTER(c);
    thread_blocks_t *t = mine;
    if (t != NULL && i < t->nblocks && t->blocks[i] == hidden)
        return t;
    for (t = all_threads; t != NULL; t = t->next)
        if (i < t->nblocks && t->blocks[i] == hidden)
            return t;
    return NULL;
}

static void
unlist(thread_blocks_t *t, le_compact_t *c, size_t i, bool clear);

/* entry i of t's list let go: a hole, or gone where it was the last */
static void
list_hole(thread_blocks_t *t, size_t i)
{
    t->blocks[i] = HOLE;
    t->holes++;
    while (t->nblocks > 0 && t->blocks[t->nblocks - 1] == HOLE) {
        t->nblocks--;
        t->holes--;
    }
    if (t->young > t->nblocks)
        t->young = t->nblocks;
}

/* block c, about to be made real, leaves its thread's list: only blocks
   not made real hold links, which the cycle finder follows */
static void
list_leave(le_compact_t *c)
{
    size_t i = LE_COMPACT_INDEX(c->head);
    thread_blocks_t *t = listed_by(c, i);
    if (t != NULL)
        list_hole(t, i);
}

/* the blocks compiled code freed (le_compact_pending), off their lists
   and kept for reuse: before anything else reads or moves the lists */
static void
take_pending(void)
{
    le_compact_t *c = le_compact_pending, *next;
    le_compact_pending = NULL;
    for (; c != NULL; c = next) {
        size_t i = LE_COMPACT_INDEX(c->head);
        thread_blocks_t *t = listed_by(c, i);
        next = (le_compact_t *)c->slots[0];
        c->slots[0] = 0;
        c->head = TOMB;
        if (t != NULL)
            unlist(t, c, i, true);
    }
}

/* t's list at its limit: the finder asked to look at every block where
   the blocks listed grew by half since it last did, and, where the list is
   full, its holes squeezed out where they are half of it, else the list
   grown; 0, or -1 with a MemoryError */
static int
list_limit(thread_blocks_t *t)
{
    if (t->nblocks - t->holes >= t->at_whole + growth(t))
        cycles_ask(true);
    if (t->nblocks == t->room && t->holes >= t->room / 2)
        list_squeeze(t, true);
    if (t->nblocks == t->room) {
        size_t more = t->room * 2 + 1024;
        GC_hidden_pointer *b = realloc(t->blocks, more * sizeof(*b));
        if (b == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        t->blocks = b;
        t->room = more;
    }
    limit_set(t);
    return 0;
}

DEFINEFN le_compact_t *
le_compact_new(le_layout_t *layout)
{
    le_compact_t *c;
    thread_blocks_t *t;
    size_t size;
    if (!heap_ready)
        heap_init();
    t = this_thread();
    if (t == NULL)
        return NULL;
    size = block_size(layout);
    if (le_compact_pending != NULL)
        take_pending();
    if (t->nblocks == t->limit && list_limit(t) < 0)
        return NULL;
    if (size < FREE_SIZES && (c = le_compact_free_blocks[size]) != NULL) {
        /* its slots were cleared as it was freed */
        le_compact_free_blocks[size] = (le_compact_t *)c->meta;
#if ALL_CHECKS
        reused(c, size);
#endif
        goto made;
    }
    size *= sizeof(uintptr_t);
    c = (le_compact_t *)GC_MALLOC(size);
    if (c == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
made:
    c->head = (uintptr_t)layout | ((uintptr_t)t->nblocks << LE_INDEX_SHIFT);
    t->blocks[t->nblocks++] = GC_HIDE_POINTER(c);
    /* its maker's reference */
    c->meta = 1;
    return c;
}

DEFINEFN void
le_compact_collect(void)
{
    if (!heap_ready)
        return;
    LE_VERIFY(le_verify_heap("gc.collect()"));
    cycles_find(true);
}

/* a block made real whose slots are still to fill, with its layout */
typedef struct {
    le_compact_t *c;
    le_layout_t *layout;
} to_fill_t;
#define FILL_LOCAL 8

/* the real object of block c, made if it isn't yet, borrowed; NULL with
   an exception */
static PyObject *
real_of(le_compact_t *c, to_fill_t **stack, Py_ssize_t *n, Py_ssize_t *cap)
{
    PyObject *r;
    le_layout_t *layout;
    if ((c->head & LE_COMPACT_TAG) && LE_COMPACT_POINTER(c->head) == 0) {
        PyErr_SetString(PyExc_SystemError,
                        "lejit: a compact object used after it was forgotten");
        return NULL;
    }
    if (c->head & LE_COMPACT_TAG)
        return (PyObject *)LE_COMPACT_POINTER(c->head);
    if (*n == *cap) {
        /* the first FILL_LOCAL are le_compact_real's own */
        Py_ssize_t more = *cap * 2 + 16;
        to_fill_t *s = *cap == FILL_LOCAL
                           ? malloc(more * sizeof(**stack))
                           : realloc(*stack, more * sizeof(**stack));
        if (s == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        if (*cap == FILL_LOCAL)
            memcpy(s, *stack, *n * sizeof(**stack));
        *stack = s;
        *cap = more;
    }
    layout = (le_layout_t *)LE_COMPACT_POINTER(c->head);
    if (layout->ops != NULL)
        r = layout->ops->real(c);
    else if (layout->tp == &PyList_Type)
        r = PyList_New(0);
    else if (layout->tp == &PyTuple_Type)
        r = PyTuple_New(layout->nslots);
    else if (layout->tp == &PySet_Type)
        r = PySet_New(NULL);
    else if (layout->tp == &PyFrozenSet_Type)
        r = PyFrozenSet_New(NULL);
    else if (layout->reserved) {
        /* made at its address, the placeholder's reference taken */
        PyObject *reserved = (PyObject *)c->slots[layout->nslots];
        c->slots[layout->nslots] = 0;
        r = reserved != NULL ? le_slot_made_at(layout->tp, reserved)
                             : psyco_object_new_checked(layout->tp);
    }
    else
        r = psyco_object_new_checked(layout->tp);
    if (r == NULL)
        return NULL;
    list_leave(c);
    /* the block keeps this reference: compact instances that refer to it
       find the real object through it */
    c->head = (uintptr_t)r | LE_COMPACT_TAG;
    if (layout->ops != NULL)
        return r; /* nothing left to fill */
    (*stack)[*n].c = c;
    (*stack)[*n].layout = layout;
    (*n)++;
    return r;
}

DEFINEFN int
le_compact_made_real(le_compact_t *c, PyObject *r)
{
    list_leave(c);
    c->head = (uintptr_t)r | LE_COMPACT_TAG;
    return 0;
}

/* the links of the blocks made real, which each let go of once all are
   made: a block that went to zero then is freed, its real object kept by
   the real objects that refer to it */
static uintptr_t *filled_links;
static int filled_nlinks, filled_cap;

static void
filled_let_go(int base)
{
    while (filled_nlinks > base)
        le_compact_unlink(filled_links[--filled_nlinks]);
}

static PyObject *
slot_value(int kind, uintptr_t w, to_fill_t **stack, Py_ssize_t *n,
           Py_ssize_t *cap);

/* what an object word of block b, made real, held, which b lets go of: a
   real object's reference, which its real object holds too, or a link,
   let go once every block is made (filled_links) */
static void
filled_drop(void *b, uintptr_t w)
{
    (void)b;
    if (!(w & LE_COMPACT_TAG))
        Py_DECREF((PyObject *)w);
    else if (filled_nlinks < filled_cap ||
             le_grow(&filled_links, &filled_cap, filled_nlinks + 1, 64,
                     sizeof(*filled_links)) == 0)
        filled_links[filled_nlinks++] = w;
    /* out of memory: the block stays, counted, for good */
}

/* list_fill of a repeat list: its value made once, as CPython's list
   holds one object n times */
static int
repeat_fill(le_compact_list_t *b, le_layout_t *l, PyListObject *obj,
            to_fill_t **stack, Py_ssize_t *n, Py_ssize_t *cap)
{
    int kind = LE_LIST_REPEATED(LE_LIST_KIND(l));
    Py_ssize_t i, size = b->size;
    uintptr_t w = b->value;
    PyObject *value;
    if (size == 0)
        return 0;
    value = slot_value(kind, w, stack, n, cap);
    if (value == NULL)
        return -1;
    obj->ob_item = PyMem_New(PyObject *, size);
    if (obj->ob_item == NULL) {
        Py_DECREF(value);
        PyErr_NoMemory();
        return -1;
    }
    obj->allocated = size;
    for (i = 0; i < size; i++) {
        Py_INCREF(value);
        obj->ob_item[i] = value;
    }
    ((PyVarObject *)obj)->ob_size = size;
    Py_DECREF(value);
    b->value = 0;
    b->size = 0;
    if (kind == LE_SLOT_OBJECT)
        filled_drop(b, w);
    return 0;
}

/* the items of compact list b, of layout l, given to its real list, which
   has none yet: in CPython's own allocation, with the room b has, its
   size grown as each is stored, so that a collection meanwhile finds what
   is set; raw items boxed; then b drops them and its item array. 0, or -1
   with an exception. */
static int
list_fill(le_compact_list_t *b, le_layout_t *l, PyListObject *obj,
          to_fill_t **stack, Py_ssize_t *n, Py_ssize_t *cap)
{
    int kind = LE_LIST_KIND(l);
    Py_ssize_t i, size = b->size;
    int r = 0;
    if (LE_LIST_REPEATED(kind) >= 0)
        return repeat_fill(b, l, obj, stack, n, cap);
    if (b->allocated > 0) {
        obj->ob_item = PyMem_New(PyObject *, b->allocated);
        if (obj->ob_item == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        obj->allocated = b->allocated;
    }
    for (i = 0; i < size; i++) {
        uintptr_t w = b->items[i];
        PyObject *value;
        if (kind == LE_LIST_OBJECT && !(w & LE_COMPACT_TAG))
            value = (PyObject *)w; /* the block's reference, given */
        else if ((value = slot_value(kind, w, stack, n, cap)) == NULL) {
            r = -1;
            break;
        }
        obj->ob_item[i] = value;
        ((PyVarObject *)obj)->ob_size = i + 1;
        if (kind == LE_LIST_OBJECT && (w & LE_COMPACT_TAG))
            filled_drop(b, w);
    }
    /* those not given, where one failed */
    for (; i < size && kind == LE_LIST_OBJECT; i++)
        filled_drop(b, b->items[i]);
    items_free(b->items, b->allocated, kind);
    b->items = NULL;
    b->size = b->allocated = 0;
    return r;
}

/* the value slot word w of kind 'kind' holds, set, as a new reference:
   a raw value boxed, as CPython would make it (small ints from its cache);
   NULL with an exception */
static PyObject *
slot_value(int kind, uintptr_t w, to_fill_t **stack, Py_ssize_t *n,
           Py_ssize_t *cap)
{
    PyObject *value;
    double d;
    switch (kind) {
        case LE_SLOT_INT:
            return PyLong_FromLong((long)w);
        case LE_SLOT_FLOAT:
            memcpy(&d, &w, sizeof(d));
            return PyFloat_FromDouble(d);
        case LE_SLOT_NONE:
            Py_INCREF(Py_None);
            return Py_None;
        case LE_SLOT_TRUE:
            Py_INCREF(Py_True);
            return Py_True;
        case LE_SLOT_FALSE:
            Py_INCREF(Py_False);
            return Py_False;
    }
    if (w & LE_COMPACT_TAG) {
        value = real_of((le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG),
                        stack, n, cap);
        if (value == NULL)
            return NULL;
    }
    else
        value = (PyObject *)w;
    Py_INCREF(value);
    return value;
}

/* the items of compact tuple b, of layout l, given to its real tuple,
   whose items are all NULL yet; then b drops them. A tuple of no item
   the collector tracks is untracked, as CPython builds it. 0, or -1 with
   an exception. */
static int
tuple_fill(le_compact_t *b, le_layout_t *l, PyObject *obj, to_fill_t **stack,
           Py_ssize_t *n, Py_ssize_t *cap)
{
    Py_ssize_t s;
    int r = 0;
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
    bool tracked = false;
#endif
    for (s = 0; s < l->nslots; s++) {
        PyObject *value = slot_value(l->kinds[s], b->slots[s], stack, n, cap);
        if (value == NULL) {
            r = -1;
            break;
        }
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
        tracked |= PyType_IS_GC(Py_TYPE(value));
#endif
        PyTuple_SET_ITEM(obj, s, value);
    }
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
    if (r == 0 && !tracked)
        PyObject_GC_UnTrack(obj);
#endif
    for (s = 0; s < l->nslots; s++) {
        uintptr_t w = b->slots[s];
        b->slots[s] = 0;
        if (l->kinds[s] == LE_SLOT_OBJECT)
            filled_drop(b, w);
    }
    return r;
}

static int
set_fill(le_compact_set_t *b, PySetObject *so, to_fill_t **stack,
         Py_ssize_t *n, Py_ssize_t *cap);

/* Every block reached is made real in one pass, with no recursion: each is
   given its real object, which its head then forwards to, before its slots
   are filled, so a cycle ends at a block already made. */
DEFINEFN PyObject *
le_compact_real(le_compact_t *c)
{
    LE_VERIFY(le_verify_block(c, "make real"));
    to_fill_t local[FILL_LOCAL], *stack = local;
    Py_ssize_t n = 0, cap = FILL_LOCAL, s;
    int base = filled_nlinks;
    PyObject *r = real_of(c, &stack, &n, &cap);
    if (r == NULL)
        goto fail;
    Py_INCREF(r);
    while (n > 0) {
        le_compact_t *b = stack[--n].c;
        le_layout_t *l = stack[n].layout;
        PyObject *obj = (PyObject *)LE_COMPACT_POINTER(b->head);
        Py_ssize_t i, nset = 0;
        if (l->tp == &PyList_Type) {
            if (list_fill((le_compact_list_t *)b, l, (PyListObject *)obj,
                          &stack, &n, &cap) < 0) {
                Py_DECREF(r);
                goto fail;
            }
            continue;
        }
        if (l->tp == &PySet_Type || l->tp == &PyFrozenSet_Type) {
            if (set_fill((le_compact_set_t *)b, (PySetObject *)obj, &stack, &n,
                         &cap) < 0) {
                Py_DECREF(r);
                goto fail;
            }
            continue;
        }
        if (l->tp == &PyTuple_Type) {
            if (tuple_fill(b, l, obj, &stack, &n, &cap) < 0) {
                Py_DECREF(r);
                goto fail;
            }
            continue;
        }
        for (s = 0; s < l->nslots; s++) nset += LE_SLOT_SET(l, s);
        for (i = 0, s = -1; i < nset; i++) {
            uintptr_t w;
            PyObject *value;
            if (l->order != 0)
                s = (Py_ssize_t)((l->order >> (4 * i)) & 15);
            else
                do s++;
                while (!LE_SLOT_SET(l, s));
            w = b->slots[s];
            value = slot_value(l->kinds[s], w, &stack, &n, &cap);
            if (value == NULL) {
                Py_DECREF(r);
                goto fail;
            }
            if (le_instance_fill(obj, s, value) < 0) {
                Py_DECREF(r);
                goto fail;
            }
        }
        /* compiled code checks the head before each slot it reads, so the
           slots of a block made real are not read again: what they held
           lives as long as the real object keeps it, not as long as the
           block */
        for (s = 0; s < l->nslots; s++) {
            uintptr_t w = b->slots[s];
            b->slots[s] = 0;
            if (l->kinds[s] == LE_SLOT_OBJECT && w != 0)
                filled_drop(b, w);
        }
    }
    if (stack != local)
        free(stack);
    filled_let_go(base);
    return r;
fail:
    if (stack != local)
        free(stack);
    filled_let_go(base);
    return NULL;
}

/*** Freeing early ***/

static PyObject **early_refs;
static size_t early_nrefs, early_cap;

static void
early_ref(PyObject *o)
{
    if (early_nrefs == early_cap) {
        size_t more = early_cap * 2 + 256;
        PyObject **r = realloc(early_refs, more * sizeof(*r));
        if (r == NULL)
            return; /* out of memory: kept alive */
        early_refs = r;
        early_cap = more;
    }
    early_refs[early_nrefs++] = o;
}

/* block c, freed, at i in t's list, leaves it, a hole in its place, and
   is kept for reuse, its slots cleared where 'clear', or freed where it is
   too big to keep */
static void
unlist(thread_blocks_t *t, le_compact_t *c, size_t i, bool clear)
{
    size_t size = c->meta; /* a tomb's: its size */
    list_hole(t, i);
#if ALL_CHECKS
    poison(c, size);
#endif
    if (size < FREE_SIZES) {
        if (clear && !ALL_CHECKS)
            memset(c->slots, 0, (size - 2) * sizeof(uintptr_t));
        c->meta = (uintptr_t)le_compact_free_blocks[size];
        le_compact_free_blocks[size] = c;
    }
#if !ALL_CHECKS
    else
        GC_FREE(c);
#endif
}

/* block b of layout l, its slots cleared, freed: off its list (t's, most
   likely), kept for reuse */
static void
tomb(thread_blocks_t *t, le_compact_t *b, le_layout_t *l)
{
    size_t i = LE_COMPACT_INDEX(b->head);
    b->head = TOMB;
    b->meta = block_size(l);
    if (t == NULL || !(i < t->nblocks && t->blocks[i] == GC_HIDE_POINTER(b)))
        t = listed_by(b, i);
    if (t != NULL)
        unlist(t, b, i, false);
}

typedef struct {
    le_compact_t *c;
    Py_ssize_t s; /* the next slot to look at */
} freeing_t;

/* block b, made real, at count zero, freed, its real object let go of
   later (early_ref). Checked builds keep it, a tomb, to catch a late use. */
static void
real_gone(le_compact_t *b)
{
    PyObject *o = (PyObject *)LE_COMPACT_POINTER(b->head);
#if ALL_CHECKS
    b->head = TOMB;
    b->meta = 2;
#else
    GC_FREE(b);
#endif
    if (o != NULL)
        early_ref(o);
}

/* Block c of this thread, at count zero, freed, with each block it alone
   held, in the order CPython's deallocs would take them: each slot in
   turn, a list's and a tuple's items last to first, a set's owners in
   table order, a block's before the slot after it. The references they
   held are kept to drop (early_ref), as is a block laid out by its own
   code, closed as its last reference goes. A freed block's head is a
   tomb, its count its size in words. */
static void
free_block(thread_blocks_t *t, le_compact_t *c)
{
    freeing_t first[32], *stack = first, *more;
    size_t n = 0, cap = 32;
    le_compact_t *b = c, *child;
    le_layout_t *l = (le_layout_t *)LE_COMPACT_POINTER(b->head);
    Py_ssize_t s = 0, end, at;
    uintptr_t *words, w;
    bool list, backwards;
    LE_VERIFY(le_verify_free(c, "free"));
    for (;;) {
        if (l->ops != NULL) {
            /* closed as its last reference goes, then freed */
            early_ref((PyObject *)((uintptr_t)b | LE_COMPACT_TAG));
            if (n == 0)
                break;
            b = stack[--n].c;
            s = stack[n].s;
            l = (le_layout_t *)LE_COMPACT_POINTER(b->head);
            continue;
        }
        list = is_list_block(b);
        backwards = list || l->tp == &PyTuple_Type;
        if (list)
            end = list_refs(b, &words);
        else if (l->container == LE_CONTAINER_SET) {
            le_compact_set_t *sb = (le_compact_set_t *)b;
            words = sb->owners;
            end = words != NULL ? (Py_ssize_t)sb->mask + 1 : 0;
            list = true; /* every word an object's */
        }
        else {
            words = b->slots;
            end = l->nslots;
        }
        for (; s < end; s++) {
            at = backwards ? end - 1 - s : s;
            w = words[at];
            if (w == 0)
                continue;
            if (!list) {
                words[at] = 0;
                if (l->kinds[at] != LE_SLOT_OBJECT)
                    continue;
            }
            if (!(w & LE_COMPACT_TAG)) {
                early_ref((PyObject *)w);
                continue;
            }
            child = (le_compact_t *)(w - LE_COMPACT_TAG);
            LE_VERIFY(le_verify_unlink(w, "free of what a block held"));
            if (--child->meta != 0)
                continue;
            if (child->head & LE_COMPACT_TAG) {
                real_gone(child);
                continue;
            }
            if (n == cap) {
                more = malloc(cap * 2 * sizeof(*more));
                if (more == NULL) {
                    child->meta = 1; /* out of memory: kept for good */
                    continue;
                }
                memcpy(more, stack, n * sizeof(*more));
                if (stack != first)
                    free(stack);
                stack = more;
                cap *= 2;
            }
            stack[n].c = b;
            stack[n++].s = s + 1;
            break;
        }
        if (s < end) {
            /* into the child, as CPython's dealloc of this slot would */
            b = child;
            LE_VERIFY(le_verify_free(b, "free of what it alone held"));
            l = (le_layout_t *)LE_COMPACT_POINTER(b->head);
            s = 0;
            continue;
        }
        if (is_list_block(b)) {
            le_compact_list_t *lb = (le_compact_list_t *)b;
            if (list_array(b))
                items_free(lb->items, lb->allocated, LE_LIST_KIND(l));
            lb->items = NULL;
            lb->size = lb->allocated = 0;
        }
        else if (l->container == LE_CONTAINER_SET)
            set_arrays_free(b);
        else if (l->reserved) {
            if (b->slots[end] != 0)
                early_ref((PyObject *)b->slots[end]);
            b->slots[end] = 0;
        }
        tomb(t, b, l);
        if (n == 0)
            break;
        b = stack[--n].c;
        s = stack[n].s;
        l = (le_layout_t *)LE_COMPACT_POINTER(b->head);
    }
    if (stack != first)
        free(stack);
}

/* block c of t, of layout l with its own close: closed, then, unless code
   its close ran made it real, freed with its slots cleared, as le_compact_new
   gives every block */
static void
close_own(thread_blocks_t *t, le_compact_t *c, le_layout_t *l)
{
    l->ops->close(c);
    if (c->head & LE_COMPACT_TAG) {
        /* made real as it closed: its real object lives on alone */
        real_gone(c);
        return;
    }
    memset(c->slots, 0, (block_size(l) - 2) * sizeof(uintptr_t));
    tomb(t, c, l);
}

DEFINEFN void
le_compact_free(le_compact_t *c)
{
    thread_blocks_t *t = mine;
    size_t i, base = early_nrefs;
    if (le_compact_pending != NULL)
        take_pending();
    if (c->head & LE_COMPACT_TAG)
        real_gone(c);
    else if (LAYOUT_OF(c)->ops != NULL)
        early_ref((PyObject *)((uintptr_t)c | LE_COMPACT_TAG));
    else
        free_block(t, c);
    /* in the order taken; a nested free takes its own, above */
    for (i = base; i < early_nrefs; i++) {
        uintptr_t o = (uintptr_t)early_refs[i];
        if (o & LE_COMPACT_TAG) {
            le_compact_t *b = (le_compact_t *)(o - LE_COMPACT_TAG);
            if (b->head & LE_COMPACT_TAG)
                real_gone(b);
            else
                close_own(t, b, LAYOUT_OF(b));
        }
        else
            Py_DECREF((PyObject *)o);
    }
    early_nrefs = base;
}

/*** Compact lists ***/

/* CPython's list_resize grows a list's room for 'newsize' items by one of
   two rules (listobject.c), found at start-up by growing a real list */
static int list_rule = 0;

DEFINEFN Py_ssize_t
le_list_grown(Py_ssize_t size, Py_ssize_t allocated, Py_ssize_t newsize)
{
    size_t grown;
    if (allocated >= newsize)
        return allocated;
    if (list_rule == 1)
        grown = (size_t)newsize + (newsize >> 3) + (newsize < 9 ? 3 : 6);
    else {
        grown = ((size_t)newsize + (newsize >> 3) + 6) & ~(size_t)3;
        if (newsize - size > (Py_ssize_t)(grown - newsize))
            grown = ((size_t)newsize + 3) & ~(size_t)3;
    }
    return (Py_ssize_t)grown;
}

static bool
rule_matches(int rule)
{
    PyObject *l = PyList_New(0);
    Py_ssize_t i, allocated = 0;
    bool ok = l != NULL;
    list_rule = rule;
    for (i = 0; ok && i < 200; i++) {
        allocated = le_list_grown(i, allocated, i + 1);
        ok = PyList_Append(l, Py_None) == 0 &&
             ((PyListObject *)l)->allocated == allocated;
    }
    Py_XDECREF(l);
    PyErr_Clear();
    return ok;
}

DEFINEFN void
le_compact_list_init(void)
{
    /* a list block's three words, as its layout gives them: no objects */
    static const unsigned char words[3] = {LE_SLOT_INT, LE_SLOT_INT,
                                           LE_SLOT_INT};
    int kind;
    if (!rule_matches(1) && !rule_matches(2))
        return;
    for (kind = 0; kind < LE_LIST_KINDS; kind++) {
        le_list_layouts[kind] = le_layout(&PyList_Type, 3, kind, words);
        if (le_list_layouts[kind] == NULL) {
            PyErr_Clear();
            memset(le_list_layouts, 0, sizeof(le_list_layouts));
            return;
        }
    }
}

/* an item array of 'allocated' items of 'kind': only objects' is scanned
   by the collector */
static uintptr_t *
items_alloc(Py_ssize_t allocated, int kind)
{
    uintptr_t *items;
    void *p;
    size_t size;
    if (allocated == 0)
        return NULL;
    if (allocated < FREE_ITEMS && kind == LE_LIST_OBJECT &&
        (items = free_items[allocated]) != NULL) {
        free_items[allocated] = (uintptr_t *)items[0];
        return items;
    }
    if ((size_t)allocated > PY_SSIZE_T_MAX / sizeof(uintptr_t)) {
        PyErr_NoMemory();
        return NULL;
    }
    if (kind == LE_LIST_OBJECT)
        return (uintptr_t *)heap_alloc(allocated * sizeof(uintptr_t));
    size = allocated * sizeof(uintptr_t);
    p = GC_MALLOC_ATOMIC(size);
    if (p == NULL)
        PyErr_NoMemory();
    return (uintptr_t *)p;
}

DEFINEFN le_compact_list_t *
le_list_new(le_layout_t *layout, Py_ssize_t size, Py_ssize_t allocated,
            uintptr_t *words)
{
    le_compact_list_t *c;
    uintptr_t *items;
    Py_ssize_t i;
    int kind = LE_LIST_KIND(layout);
    if (!heap_ready)
        heap_init();
    items = items_alloc(allocated, kind);
    if (items == NULL && allocated > 0)
        return NULL;
    c = (le_compact_list_t *)le_compact_new(layout);
    if (c == NULL) {
        GC_FREE(items);
        return NULL;
    }
    c->items = items;
    c->allocated = allocated;
    for (i = 0; i < size; i++) {
        uintptr_t w = words[i];
        if (kind == LE_LIST_OBJECT) {
            if (w & LE_COMPACT_TAG)
                le_compact_link(w);
            else
                Py_INCREF((PyObject *)w);
        }
        items[i] = w;
    }
    c->size = size;
    return c;
}

/* only the block points to its item array: the old one is freed at once */
DEFINEFN int
le_list_resize(le_compact_list_t *c, Py_ssize_t newsize)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list resize"));
    Py_ssize_t allocated = le_list_grown(c->size, c->allocated, newsize);
    uintptr_t *items;
    if (allocated == c->allocated)
        return 0;
    items = items_alloc(allocated, LE_LIST_KIND(LAYOUT_OF(c)));
    if (items == NULL)
        return -1;
    if (c->size > 0)
        memcpy(items, c->items, c->size * sizeof(uintptr_t));
    items_free(c->items, c->allocated, LE_LIST_KIND(LAYOUT_OF(c)));
    c->items = items;
    c->allocated = allocated;
    return 0;
}

DEFINEFN le_compact_list_t *
le_list_repeat(le_layout_t *layout, Py_ssize_t n, uintptr_t value)
{
    le_compact_list_t *c;
    bool object = LE_LIST_REPEATED(LE_LIST_KIND(layout)) == LE_SLOT_OBJECT;
    if (n < 0)
        n = 0;
    /* list_repeat's limit, as a list of n items would take */
    if ((size_t)n > PY_SSIZE_T_MAX / sizeof(PyObject *)) {
        PyErr_NoMemory();
        return NULL;
    }
    if (!heap_ready)
        heap_init();
    c = (le_compact_list_t *)le_compact_new(layout);
    if (c == NULL)
        return NULL;
    c->allocated = 0;
    c->size = n;
    c->value = 0;
    if (n == 0 && object)
        return c; /* holding no item, it holds no value */
    if (object) {
        if (value & LE_COMPACT_TAG)
            le_compact_link(value);
        else
            Py_INCREF((PyObject *)value);
    }
    c->value = value;
    return c;
}

DEFINEFN le_compact_list_t *
le_list_slice(le_compact_list_t *c, Py_ssize_t start, Py_ssize_t stop)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list slice"));
    le_layout_t *l = LAYOUT_OF(c);
    Py_ssize_t n = PySlice_AdjustIndices(c->size, &start, &stop, 1);
    if (LE_LIST_REPEATED(LE_LIST_KIND(l)) >= 0)
        return le_list_repeat(l, n, c->value);
    return le_list_new(l, n, n, c->items + start);
}

DEFINEFN int
le_list_widen(le_compact_list_t *c, le_layout_t *to)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list widen"));
    int from = LE_LIST_KIND(LAYOUT_OF(c)), repeated = LE_LIST_REPEATED(from);
    int kind = LE_LIST_KIND(to);
    Py_ssize_t i;
    if (repeated >= 0) {
        /* the value, as many times as the list has items, in an array
           of the room CPython's list_repeat leaves: an object's word
           itself, a raw value's where the kind stays, else boxed once,
           as CPython's list holds one object n times */
        uintptr_t *items = items_alloc(c->size, kind), w = c->value;
        PyObject *value = NULL;
        if (items == NULL && c->size > 0)
            return -1;
        if (c->size > 0 && repeated == LE_SLOT_OBJECT) {
            if (!(w & LE_COMPACT_TAG))
                value = (PyObject *)w; /* the repeat's reference, given */
            else
                for (i = 1; i < c->size; i++) le_compact_link(w);
        }
        else if (c->size > 0 && kind == LE_LIST_OBJECT) {
            value = slot_value(repeated, w, NULL, NULL, NULL);
            if (value == NULL) {
                GC_FREE(items);
                return -1;
            }
            w = (uintptr_t)value;
        }
        for (i = 0; i < c->size; i++) {
            if (value != NULL)
                Py_INCREF(value);
            items[i] = w;
        }
        Py_XDECREF(value);
        c->items = items;
        c->allocated = c->size;
    }
    else if (kind == LE_LIST_OBJECT && c->allocated > 0) {
        /* raw items boxed, as CPython would have them, into an array
           the collector scans */
        uintptr_t *items = items_alloc(c->allocated, LE_LIST_OBJECT);
        if (items == NULL)
            return -1;
        for (i = 0; i < c->size; i++) {
            PyObject *value = slot_value(from, c->items[i], NULL, NULL, NULL);
            if (value == NULL) {
                while (i > 0) Py_DECREF((PyObject *)items[--i]);
                GC_FREE(items);
                return -1;
            }
            items[i] = (uintptr_t)value;
        }
        GC_FREE(c->items);
        c->items = items;
    }
    c->head = (uintptr_t)to | (c->head & LE_INDEX_MASK);
    return 0;
}

DEFINEFN PyObject *
le_list_item(le_compact_list_t *c, Py_ssize_t i)
{
    LE_VERIFY(le_verify_item((le_compact_t *)c, (long)i, "list item"));
    int kind = LE_LIST_KIND(LAYOUT_OF(c)), repeated = LE_LIST_REPEATED(kind);
    uintptr_t w = repeated >= 0 ? c->value : c->items[i];
    if (repeated >= 0)
        kind = repeated;
    if (kind == LE_LIST_OBJECT && (w & LE_COMPACT_TAG))
        return le_compact_real((le_compact_t *)(w - LE_COMPACT_TAG));
    return slot_value(kind, w, NULL, NULL, NULL);
}

DEFINEFN PyObject *
le_list_as_tuple(le_compact_list_t *c)
{
    LE_VERIFY(le_verify_word((uintptr_t)c | LE_COMPACT_TAG, "list as tuple"));
    PyObject *t, *r;
    Py_ssize_t i;
    bool object;
    if (c->head & LE_COMPACT_TAG) {
        r = le_compact_real((le_compact_t *)c);
        if (r == NULL)
            return NULL;
        t = PyList_AsTuple(r);
        Py_DECREF(r);
        return t;
    }
    t = PyTuple_New(c->size);
    object = LE_LIST_KIND(LAYOUT_OF(c)) == LE_LIST_OBJECT;
    for (i = 0; t != NULL && i < c->size; i++) {
        PyObject *item;
        if (object && !(c->items[i] & LE_COMPACT_TAG)) {
            item = (PyObject *)c->items[i];
            Py_INCREF(item);
        }
        else
            item = le_list_item(c, i);
        if (item == NULL)
            Py_CLEAR(t);
        else
            PyTuple_SET_ITEM(t, i, item);
    }
    return t;
}

DEFINEFN Py_ssize_t
le_list_sizeof(le_compact_list_t *c)
{
    return (Py_ssize_t)sizeof(*c) +
           c->allocated * (Py_ssize_t)sizeof(uintptr_t);
}

/*** Builtins on compact lists ***/

/* item i's raw value of a list of raw items, or a repeat of a raw value:
   the int an int, True or False is; a double's bits otherwise */
static inline uintptr_t
raw_word(le_compact_list_t *c, int repeated, Py_ssize_t i)
{
    switch (repeated) {
        case -1:
            return c->items[i];
        case LE_SLOT_TRUE:
            return 1;
        case LE_SLOT_FALSE:
        case LE_SLOT_NONE:
            return 0;
    }
    return c->value;
}

static inline double
word_double(uintptr_t w)
{
    double d;
    memcpy(&d, &w, sizeof(d));
    return d;
}

DEFINEFN long
le_list_sum_ints(le_compact_list_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list sum"));
    int repeated = LE_LIST_REPEATED(LE_LIST_KIND(LAYOUT_OF(c)));
    long total = 0;
    Py_ssize_t i;
    for (i = 0; i < c->size; i++)
        if (__builtin_add_overflow(total, (long)raw_word(c, repeated, i),
                                   &total) ||
            total == LONG_MIN)
            return LONG_MIN;
    return total;
}

DEFINEFN long
le_list_minmax_ints(le_compact_list_t *c, long is_min)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list min/max"));
    int repeated = LE_LIST_REPEATED(LE_LIST_KIND(LAYOUT_OF(c)));
    long best = (long)raw_word(c, repeated, 0);
    Py_ssize_t i;
    for (i = 1; i < c->size; i++) {
        long x = (long)raw_word(c, repeated, i);
        if (is_min ? x < best : x > best)
            best = x;
    }
    return best;
}

DEFINEFN double
le_list_minmax_floats(le_compact_list_t *c, long is_min)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list min/max"));
    int repeated = LE_LIST_REPEATED(LE_LIST_KIND(LAYOUT_OF(c)));
    double best = word_double(raw_word(c, repeated, 0));
    Py_ssize_t i;
    for (i = 1; i < c->size; i++) {
        double x = word_double(raw_word(c, repeated, i));
        if (is_min ? x < best : x > best)
            best = x;
    }
    return best;
}

DEFINEFN long
le_list_truth(le_compact_list_t *c, long all)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list all/any"));
    int kind = LE_LIST_KIND(LAYOUT_OF(c)), repeated = LE_LIST_REPEATED(kind);
    Py_ssize_t i;
    if (repeated >= 0)
        kind = repeated;
    for (i = 0; i < c->size; i++) {
        uintptr_t w =
            raw_word(c, LE_LIST_REPEATED(LE_LIST_KIND(LAYOUT_OF(c))), i);
        bool truth = kind == LE_LIST_FLOAT ? word_double(w) != 0.0 : w != 0;
        if (truth != (bool)all)
            return !all;
    }
    return all;
}

/* a stable merge sort of n words, through 'tmp' (room for n), by 'less':
   runs of SORT_RUN by insertion, then merged in pairs */
#define SORT_RUN 16
static inline __attribute__((always_inline)) void
words_sort(uintptr_t *w, uintptr_t *tmp, Py_ssize_t n,
           bool (*less)(uintptr_t, uintptr_t))
{
    Py_ssize_t width, i, j;
    for (i = 0; i < n; i += SORT_RUN) {
        Py_ssize_t end = i + SORT_RUN < n ? i + SORT_RUN : n;
        for (j = i + 1; j < end; j++) {
            uintptr_t x = w[j];
            Py_ssize_t k = j;
            for (; k > i && less(x, w[k - 1]); k--) w[k] = w[k - 1];
            w[k] = x;
        }
    }
    for (width = SORT_RUN; width < n; width *= 2) {
        for (i = 0; i < n; i += 2 * width) {
            Py_ssize_t a = i, mid = i + width < n ? i + width : n;
            Py_ssize_t b = mid, end = i + 2 * width < n ? i + 2 * width : n;
            Py_ssize_t k = i;
            while (a < mid && b < end)
                tmp[k++] = less(w[b], w[a]) ? w[b++] : w[a++];
            while (a < mid) tmp[k++] = w[a++];
            while (b < end) tmp[k++] = w[b++];
        }
        memcpy(w, tmp, n * sizeof(uintptr_t));
    }
}

static bool
int_less(uintptr_t a, uintptr_t b)
{
    return (long)a < (long)b;
}

static bool
float_less(uintptr_t a, uintptr_t b)
{
    return word_double(a) < word_double(b);
}

DEFINEFN int
le_list_sort(le_compact_list_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list sort"));
    int kind = LE_LIST_KIND(LAYOUT_OF(c));
    uintptr_t *tmp;
    if ((kind != LE_LIST_INT && kind != LE_LIST_FLOAT) || c->size < 2)
        return 0;
    tmp = PyMem_Malloc(c->size * sizeof(uintptr_t));
    if (tmp == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    if (kind == LE_LIST_INT)
        words_sort(c->items, tmp, c->size, int_less);
    else
        words_sort(c->items, tmp, c->size, float_less);
    PyMem_Free(tmp);
    return 0;
}

DEFINEFN le_compact_list_t *
le_list_sorted(le_compact_list_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list sorted"));
    le_layout_t *l = LAYOUT_OF(c);
    le_compact_list_t *r;
    if (LE_LIST_REPEATED(LE_LIST_KIND(l)) >= 0)
        return le_list_repeat(l, c->size, c->value);
    /* list(x) of a list, as PySequence_List makes it: one resize */
    r = le_list_new(l, c->size, le_list_grown(0, 0, c->size), c->items);
    if (r != NULL && le_list_sort(r) < 0)
        return NULL;
    return r;
}

/* the words of a, then of b, both of one array kind, or one of them
   empty: list_concat's list, of PyList_New's room */
DEFINEFN le_compact_list_t *
le_list_concat(le_compact_list_t *a, le_compact_list_t *b, le_layout_t *to)
{
    LE_VERIFY(le_verify_block((le_compact_t *)a, "list concat"));
    LE_VERIFY(le_verify_block((le_compact_t *)b, "list concat"));
    le_compact_list_t *r;
    Py_ssize_t n;
    if (a->size > PY_SSIZE_T_MAX - b->size) {
        PyErr_NoMemory();
        return NULL;
    }
    n = a->size + b->size;
    r = le_list_new(to, a->size, n, a->items);
    if (r == NULL || b->size == 0)
        return r;
    if (LE_LIST_KIND(to) == LE_LIST_OBJECT) {
        Py_ssize_t i;
        for (i = 0; i < b->size; i++) {
            uintptr_t w = b->items[i];
            if (w & LE_COMPACT_TAG)
                le_compact_link(w);
            else
                Py_INCREF((PyObject *)w);
        }
    }
    memcpy(r->items + a->size, b->items, b->size * sizeof(uintptr_t));
    r->size = n;
    return r;
}

/* list_repeat of a list of an array kind */
DEFINEFN le_compact_list_t *
le_list_mul(le_compact_list_t *c, Py_ssize_t n)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list repeat"));
    le_layout_t *l = LAYOUT_OF(c);
    le_compact_list_t *r;
    Py_ssize_t size = c->size, i;
    if (n < 0)
        n = 0;
    if (size > 0 && n > PY_SSIZE_T_MAX / size) {
        PyErr_NoMemory();
        return NULL;
    }
    if (LE_LIST_REPEATED(LE_LIST_KIND(l)) >= 0)
        return le_list_repeat(l, size * n, c->value);
    if (size * n == 0)
        return le_list_new(l, 0, 0, NULL);
    r = le_list_new(l, size, size * n, c->items);
    if (r == NULL)
        return NULL;
    for (i = 1; i < n; i++) {
        if (LE_LIST_KIND(l) == LE_LIST_OBJECT) {
            Py_ssize_t k;
            for (k = 0; k < size; k++) {
                uintptr_t w = c->items[k];
                if (w & LE_COMPACT_TAG)
                    le_compact_link(w);
                else
                    Py_INCREF((PyObject *)w);
            }
        }
        memcpy(r->items + i * size, c->items, size * sizeof(uintptr_t));
    }
    r->size = size * n;
    return r;
}

/* An iterator over a compact list's items, for CPython's own builtins
   given a list that stays compact: it reads the list as list_iterator
   reads a list, its size again at each step, and the real list instead
   once C code made it real. Each item is as le_list_item gives it. Only
   the C call that made it holds it, and compiled code holds the block
   across that call. */
typedef struct {
    PyObject_HEAD le_compact_list_t *list;
    Py_ssize_t index;
} block_iter_t;

static PyObject *
block_iter_next(block_iter_t *it)
{
    le_compact_list_t *c = it->list;
    PyObject *item;
    if (c == NULL)
        return NULL;
    if (c->head & LE_COMPACT_TAG) {
        PyObject *l = (PyObject *)LE_COMPACT_POINTER(c->head);
        if (it->index < PyList_GET_SIZE(l)) {
            item = PyList_GET_ITEM(l, it->index++);
            Py_INCREF(item);
            return item;
        }
    }
    else if (it->index < c->size)
        return le_list_item(c, it->index++);
    it->list = NULL;
    return NULL;
}

static void
block_iter_dealloc(block_iter_t *it)
{
    PyObject_Free(it);
}

static PyTypeObject block_iter_type = {
    PyVarObject_HEAD_INIT(NULL, 0) "list_iterator",
    sizeof(block_iter_t),
    0,
    (destructor)block_iter_dealloc,
};

DEFINEFN PyObject *
le_list_iter(le_compact_list_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list iter"));
    block_iter_t *it;
    if (block_iter_type.tp_iternext == NULL) {
        block_iter_type.tp_flags = Py_TPFLAGS_DEFAULT;
        block_iter_type.tp_iter = PyObject_SelfIter;
        block_iter_type.tp_iternext = (iternextfunc)block_iter_next;
        if (PyType_Ready(&block_iter_type) < 0) {
            block_iter_type.tp_iternext = NULL;
            return NULL;
        }
    }
    it = PyObject_New(block_iter_t, &block_iter_type);
    if (it == NULL)
        return NULL;
    it->list = c;
    it->index = 0;
    return (PyObject *)it;
}

/* one iterator kept for the next call, as CPython keeps freed objects */
static block_iter_t *spare_iter = NULL;

DEFINEFN PyObject *
le_list_call_with(PyObject *fn, le_compact_list_t *c, PyObject *arg)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list call"));
    block_iter_t *it = spare_iter;
    PyObject *r;
    if (it != NULL) {
        spare_iter = NULL;
        it->list = c;
        it->index = 0;
    }
    else if ((it = (block_iter_t *)le_list_iter(c)) == NULL)
        return NULL;
    r = PyObject_CallFunctionObjArgs(fn, (PyObject *)it, arg, NULL);
    it->list = NULL;
    if (Py_REFCNT(it) == 1 && spare_iter == NULL)
        spare_iter = it;
    else
        Py_DECREF(it);
    return r;
}

DEFINEFN PyObject *
le_list_sum_wide(le_compact_list_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list sum"));
    int repeated = LE_LIST_REPEATED(LE_LIST_KIND(LAYOUT_OF(c)));
    __int128 total = 0;
    unsigned __int128 magnitude;
    PyObject *hi, *lo, *shift, *r;
    Py_ssize_t i;
    for (i = 0; i < c->size; i++) total += (long)raw_word(c, repeated, i);
    if (total >= LONG_MIN && total <= LONG_MAX)
        return PyLong_FromLong((long)total);
    magnitude =
        total < 0 ? -(unsigned __int128)total : (unsigned __int128)total;
    hi = PyLong_FromUnsignedLongLong((unsigned long long)(magnitude >> 64));
    shift = PyLong_FromLong(64);
    r = hi == NULL || shift == NULL ? NULL : PyNumber_Lshift(hi, shift);
    Py_XDECREF(hi);
    Py_XDECREF(shift);
    hi = r;
    if (hi == NULL)
        return NULL;
    lo = PyLong_FromUnsignedLongLong((unsigned long long)magnitude);
    r = lo == NULL ? NULL : PyNumber_Add(hi, lo);
    Py_DECREF(hi);
    Py_XDECREF(lo);
    if (r != NULL && total < 0) {
        PyObject *neg = PyNumber_Negative(r);
        Py_DECREF(r);
        r = neg;
    }
    return r;
}

/*** Compact tuples ***/

DEFINEFN PyObject *
le_tuple_item(le_compact_t *c, Py_ssize_t i)
{
    LE_VERIFY(le_verify_block(c, "tuple item"));
    le_layout_t *l = (le_layout_t *)LE_COMPACT_POINTER(c->head);
    uintptr_t w = c->slots[i];
    if (l->kinds[i] == LE_SLOT_OBJECT && (w & LE_COMPACT_TAG))
        return le_compact_real((le_compact_t *)(w - LE_COMPACT_TAG));
    return slot_value(l->kinds[i], w, NULL, NULL, NULL);
}

/*** Compact sets ***/

DEFINEVAR le_layout_t *le_set_layouts[2];

/* setobject.c's probe: from the key's hash, LINEAR_PROBES entries after
   each, then on by the perturbed hash */
#define SET_LINEAR_PROBES 9
#define SET_PERTURB_SHIFT 5

/* the index of key's entry in 'table', or of the empty entry where it
   goes, as set_add_entry's and set_insert_clean's probes find it */
static size_t
set_find(le_set_entry_t *table, size_t mask, uintptr_t key, Py_hash_t hash)
{
    size_t perturb = (size_t)hash, i = (size_t)hash & mask;
    for (;;) {
        le_set_entry_t *e = &table[i];
        int probes = i + SET_LINEAR_PROBES <= mask ? SET_LINEAR_PROBES : 0;
        do {
            if (e->hash == -1 || (e->hash == hash && e->key == key))
                return (size_t)(e - table);
            e++;
        } while (probes--);
        perturb >>= SET_PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
}

/* a table of n entries, all empty, in the collector's heap where 'heap'
   (else malloc's, for the check at start-up); NULL with a MemoryError */
static le_set_entry_t *
set_table_alloc(size_t n, bool heap)
{
    le_set_entry_t *t;
    size_t i;
    if (n > PY_SSIZE_T_MAX / sizeof(*t)) {
        PyErr_NoMemory();
        return NULL;
    }
    if (!heap)
        t = malloc(n * sizeof(*t));
    else
        t = GC_MALLOC_ATOMIC(n * sizeof(*t));
    if (t == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    for (i = 0; i < n; i++) t[i].hash = -1;
    return t;
}

static void
set_table_free(le_set_entry_t *t, bool heap)
{
    if (heap)
        GC_FREE(t);
    else
        free(t);
}

/* set_table_resize: the smallest table above 'minused' entries, the keys
   put in it in the old table's order */
static int
set_resize(le_compact_set_t *c, Py_ssize_t minused, bool heap)
{
    size_t newsize = LE_SET_MINSIZE, i, j;
    le_set_entry_t *table;
    uintptr_t *owners = NULL;
    while (newsize <= (size_t)minused) newsize <<= 1;
    table = set_table_alloc(newsize, heap);
    if (table == NULL)
        return -1;
    if (c->owners != NULL) {
        owners = heap_alloc(newsize * sizeof(uintptr_t));
        if (owners == NULL) {
            set_table_free(table, heap);
            return -1;
        }
    }
    for (i = 0; i <= c->mask; i++) {
        if (c->table[i].hash == -1)
            continue;
        j = set_find(table, newsize - 1, c->table[i].key, c->table[i].hash);
        table[j] = c->table[i];
        if (owners != NULL)
            owners[j] = c->owners[i];
    }
    set_table_free(c->table, heap);
    if (c->owners != NULL)
        GC_FREE(c->owners);
    c->table = table;
    c->owners = owners;
    c->mask = newsize - 1;
    return 0;
}

/* set_add_entry, on a table with no dummies */
static int
set_add(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, uintptr_t owner,
        bool heap)
{
    size_t mask = c->mask, i = set_find(c->table, mask, key, hash);
    if (c->table[i].hash != -1)
        return 0;
    if (owner != 0 && c->owners == NULL) {
        c->owners = heap_alloc((mask + 1) * sizeof(uintptr_t));
        if (c->owners == NULL)
            return -1;
    }
    c->table[i].hash = hash;
    c->table[i].key = key;
    if (owner != 0) {
        c->owners[i] = owner;
        le_compact_link(owner);
    }
    c->used++;
    if ((size_t)c->used * 5 < mask * 3)
        return 0;
    return set_resize(c, c->used > 50000 ? c->used * 2 : c->used * 4, heap);
}

DEFINEFN le_compact_set_t *
le_set_new(le_layout_t *layout)
{
    le_compact_set_t *c;
    le_set_entry_t *table;
    if (!heap_ready)
        heap_init();
    table = set_table_alloc(LE_SET_MINSIZE, true);
    if (table == NULL)
        return NULL;
    c = (le_compact_set_t *)le_compact_new(layout);
    if (c == NULL) {
        GC_FREE(table);
        return NULL;
    }
    c->used = 0;
    c->mask = LE_SET_MINSIZE - 1;
    c->table = table;
    c->owners = NULL;
    return c;
}

DEFINEFN int
le_set_add(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, uintptr_t owner)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set add"));
    return set_add(c, key, hash, owner, true);
}

DEFINEFN int
le_set_lookup(le_compact_set_t *c, uintptr_t key, Py_hash_t hash)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set lookup"));
    return c->table[set_find(c->table, c->mask, key, hash)].hash != -1;
}

/* long_hash's, for an int of one C long: its value modulo the hash
   modulus, of its sign; -1 becomes -2 */
DEFINEFN Py_hash_t
le_long_hash(long v)
{
    uint64_t a = v < 0 ? -(uint64_t)v : (uint64_t)v;
    Py_hash_t h;
    a %= (uint64_t)_PyHASH_MODULUS;
    h = v < 0 ? -(Py_hash_t)a : (Py_hash_t)a;
    return h == -1 ? -2 : h;
}

DEFINEFN Py_ssize_t
le_set_next(le_compact_set_t *c, Py_ssize_t i)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set next"));
    for (; (size_t)i <= c->mask; i++)
        if (c->table[i].hash != -1)
            return i;
    return -1;
}

/* set_merge into an empty set: one resize first where the keys would
   fill it, then their entries at the same places where the tables are
   the same size, else each put in the new table in the old one's order */
DEFINEFN le_compact_set_t *
le_set_copy(le_compact_set_t *c, le_layout_t *layout)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set copy"));
    le_compact_set_t *r = le_set_new(layout);
    size_t i, j;
    if (r == NULL)
        return NULL;
    if (c->used == 0)
        return r;
    if ((size_t)c->used * 5 >= r->mask * 3 &&
        set_resize(r, c->used * 2, true) < 0)
        return NULL;
    if (c->owners != NULL) {
        r->owners = heap_alloc((r->mask + 1) * sizeof(uintptr_t));
        if (r->owners == NULL)
            return NULL;
    }
    for (i = 0; i <= c->mask; i++) {
        if (c->table[i].hash == -1)
            continue;
        j = r->mask == c->mask ? i
                               : set_find(r->table, r->mask, c->table[i].key,
                                          c->table[i].hash);
        r->table[j] = c->table[i];
        if (c->owners != NULL && c->owners[i] != 0) {
            r->owners[j] = c->owners[i];
            le_compact_link(c->owners[i]);
        }
    }
    r->used = c->used;
    return r;
}

DEFINEFN Py_ssize_t
le_set_sizeof(le_compact_set_t *c)
{
    Py_ssize_t n = (Py_ssize_t)(c->mask + 1);
    return (Py_ssize_t)sizeof(*c) + n * (Py_ssize_t)sizeof(le_set_entry_t) +
           (c->owners != NULL ? n * (Py_ssize_t)sizeof(uintptr_t) : 0);
}

/* The real set of block b, empty as PySet_New made it, given b's table:
   at the same places, so in the same order, each owner made real first
   at the address its key is; then b drops its arrays. 0, or -1 with an
   exception. */
static int
set_fill(le_compact_set_t *b, PySetObject *so, to_fill_t **stack,
         Py_ssize_t *n, Py_ssize_t *cap)
{
    size_t i, size = b->mask + 1;
    int r = 0;
    if (size > PySet_MINSIZE) {
        setentry *t = PyMem_New(setentry, size);
        if (t == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        memset(t, 0, size * sizeof(setentry));
        so->table = t;
        so->mask = (Py_ssize_t)size - 1;
    }
    for (i = 0; i < size; i++) {
        PyObject *key;
        if (b->table[i].hash == -1)
            continue;
        if (b->owners != NULL && b->owners[i] != 0 &&
            real_of((le_compact_t *)(b->owners[i] - LE_COMPACT_TAG), stack, n,
                    cap) == NULL) {
            r = -1;
            break;
        }
        key = PyLong_FromLong((long)b->table[i].key);
        if (key == NULL) {
            r = -1;
            break;
        }
        so->table[i].hash = b->table[i].hash;
        so->table[i].key = key;
        so->fill++;
        so->used++;
    }
    /* each owner's link goes once every block is made: the real set
       holds only the ints */
    for (i = 0; b->owners != NULL && i < size; i++)
        if (b->owners[i] != 0)
            filled_drop(b, b->owners[i]);
    set_arrays_free((le_compact_t *)b);
    return r;
}

/* Whether a set this file fills holds its keys at the places and in the
   order CPython's does: keys added one at a time (colliding, of both
   signs, past several resizes), and their hashes, against a real set's */
static bool
set_rule_matches(void)
{
    le_compact_set_t c = {0};
    PyObject *s = PySet_New(NULL), *it = NULL, *k;
    size_t i = 0;
    long j;
    bool ok = s != NULL;
    c.mask = LE_SET_MINSIZE - 1;
    c.table = set_table_alloc(LE_SET_MINSIZE, false);
    ok = ok && c.table != NULL;
    for (j = 0; ok && j < 600; j++) {
        long v = j % 3 == 0   ? j * 8
                 : j % 3 == 1 ? (j * 2654435761L) % 1000003 - 500000
                              : -(j << 40);
        PyObject *o = PyLong_FromLong(v);
        Py_hash_t h = le_long_hash(v);
        ok = o != NULL && PyObject_Hash(o) == h && PySet_Add(s, o) == 0 &&
             set_add(&c, (uintptr_t)v, h, 0, false) == 0;
        Py_XDECREF(o);
    }
    ok = ok && (size_t)((PySetObject *)s)->mask == c.mask &&
         PySet_GET_SIZE(s) == c.used && (it = PyObject_GetIter(s)) != NULL;
    while (ok && (k = PyIter_Next(it)) != NULL) {
        while (i <= c.mask && c.table[i].hash == -1) i++;
        ok = i <= c.mask && PyLong_AsLong(k) == (long)c.table[i].key;
        i++;
        Py_DECREF(k);
    }
    Py_XDECREF(it);
    Py_XDECREF(s);
    if (c.table != NULL)
        free(c.table);
    PyErr_Clear();
    return ok;
}

DEFINEFN void
le_compact_set_init(void)
{
    /* a set block's four words, as its layout gives them: no objects */
    static const unsigned char words[4] = {LE_SLOT_INT, LE_SLOT_INT,
                                           LE_SLOT_INT, LE_SLOT_INT};
    if (!set_rule_matches())
        return;
    le_set_layouts[0] = le_layout(&PySet_Type, 4, 0, words);
    le_set_layouts[1] = le_layout(&PyFrozenSet_Type, 4, 0, words);
    if (le_set_layouts[0] == NULL || le_set_layouts[1] == NULL) {
        PyErr_Clear();
        memset(le_set_layouts, 0, sizeof(le_set_layouts));
    }
}

/*** Checks of blocks, in checked builds (compact.h:le_verify_block) ***/

#if ALL_CHECKS

/* the slots of block c, of 'size' words, poisoned as it is freed */
static void
poison(le_compact_t *c, size_t size)
{
    size_t i;
    for (i = 2; i < size; i++) ((uintptr_t *)c)[i] = POISON;
}

static void __attribute__((noreturn))
fail(const char *op, le_compact_t *c, le_compact_t *other, const char *why,
     ...);

/* block c, of 'size' words, off its free list: still a tomb, its slots
   still poisoned, then cleared as le_compact_new gives every block */
static void
reused(le_compact_t *c, size_t size)
{
    size_t i;
    if (!LE_IS_TOMB(c->head))
        fail("reuse", c, NULL, "a block on a free list was written");
    for (i = 2; i < size; i++)
        if (((uintptr_t *)c)[i] != POISON)
            fail("reuse", c, NULL,
                 "word %lu of a freed block was written: %#lx",
                 (unsigned long)i, (unsigned long)((uintptr_t *)c)[i]);
    memset(c->slots, 0, (size - 2) * sizeof(uintptr_t));
}

static const char *const kind_names[LE_SLOT_KINDS] = {
    "object", "int", "float", "None", "True", "False", "unset"};

static bool
is_layout(uintptr_t a)
{
    size_t i;
    for (i = 0; i < nchunks; i++)
        if (a >= (uintptr_t)chunks[i] &&
            a < (uintptr_t)chunks[i] + LAYOUT_CHUNK)
            return (a - (uintptr_t)chunks[i]) % LAYOUT_SIZE == 0 &&
                   (i != nchunks - 1 || a < (uintptr_t)layout_next);
    return false;
}

/* whether o looks like a live object: aligned, counted and of a type */
static bool
is_object(PyObject *o)
{
    PyTypeObject *tp;
    if (o == NULL || ((uintptr_t)o & 7) != 0 ||
        (uintptr_t)o >= ((uintptr_t)1 << 48) || Py_REFCNT(o) <= 0)
        return false;
    tp = Py_TYPE(o);
    if (tp == NULL || ((uintptr_t)tp & 7) != 0 ||
        (uintptr_t)tp >= ((uintptr_t)1 << 48))
        return false;
    /* a static type C code never readied may have no type of its own */
    return Py_TYPE(tp) == NULL ||
           PyType_FastSubclass(Py_TYPE(tp), Py_TPFLAGS_TYPE_SUBCLASS);
}

static void
describe(const char *what, le_compact_t *c)
{
    uintptr_t head, a;
    fprintf(stderr, "  %s: block %p", what, (void *)c);
    if (c == NULL || ((uintptr_t)c & 15) != 0) {
        fprintf(stderr, " (not a block's address)\n");
        return;
    }
    head = c->head;
    fprintf(stderr, ", head %#lx, count %lu\n", (unsigned long)head,
            (unsigned long)c->meta);
    a = LE_COMPACT_POINTER(head);
    if (LE_IS_TOMB(head))
        fprintf(stderr, "    freed (a tomb)\n");
    else if (head & LE_COMPACT_TAG) {
        if (a == 0)
            fprintf(stderr, "    made real, then forgotten\n");
        else if (is_object((PyObject *)a))
            fprintf(stderr, "    made real: a %s at %#lx%s\n",
                    Py_TYPE((PyObject *)a)->tp_name, (unsigned long)a,
                    head & FREED ? ", freed with its region" : "");
        else
            fprintf(stderr, "    made real: no object at %#lx\n",
                    (unsigned long)a);
    }
    else if (is_layout(a)) {
        le_layout_t *l = (le_layout_t *)a;
        Py_ssize_t s;
        fprintf(stderr, "    layout %p: %s, %ld slots%s%s%s:", (void *)l,
                l->tp->tp_name, (long)l->nslots,
                l->ops != NULL ? ", its own words" : "",
                l->container == LE_CONTAINER_LIST  ? ", a list"
                : l->container == LE_CONTAINER_SET ? ", a set"
                                                   : "",
                l->reserved ? ", reserved" : "");
        for (s = 0; s < l->nslots && l->ops == NULL &&
                    l->container == LE_CONTAINER_NONE;
             s++)
            fprintf(stderr, " %s=%#lx", kind_names[l->kinds[s]],
                    (unsigned long)c->slots[s]);
        fprintf(stderr, "\n");
    }
    else
        fprintf(stderr, "    head is neither a layout nor an object\n");
}

static void __attribute__((noreturn))
fail(const char *op, le_compact_t *c, le_compact_t *other, const char *why,
     ...)
{
    va_list args;
    fprintf(stderr, "lejit: compact block check failed at %s: ", op);
    va_start(args, why);
    vfprintf(stderr, why, args);
    va_end(args);
    fprintf(stderr, "\n");
    describe("block", c);
    if (other != NULL)
        describe("it refers to", other);
    fflush(stderr);
    Py_FatalError("lejit: compact block check failed");
}

/* why block c can't be read now, or NULL */
static const char *
not_live(le_compact_t *c)
{
    uintptr_t head, a;
    if (c == NULL || ((uintptr_t)c & 15) != 0 ||
        (uintptr_t)c >= ((uintptr_t)1 << 48))
        return "not a block's address";
    head = c->head;
    if (LE_IS_TOMB(head))
        return "freed";
    a = LE_COMPACT_POINTER(head);
    if (head & LE_COMPACT_TAG) {
        if (head & FREED)
            return "made real and freed with its region";
        if (a == 0)
            return "forgotten";
        if (!is_object((PyObject *)a))
            return "made real, its object dead";
        return NULL;
    }
    if (!is_layout(a))
        return "its head is neither a layout nor an object";
    if (head & ~(LE_INDEX_MASK | (uintptr_t)0xFFFFFFFF))
        return "stray bits in its head";
    return NULL;
}

/* the block of tagged word w, which a slot or item of c holds */
static void
check_target(uintptr_t w, le_compact_t *c, const char *op)
{
    le_compact_t *b = (le_compact_t *)(w - LE_COMPACT_TAG);
    const char *why = not_live(b);
    if (why != NULL)
        fail(op, c, b, "refers to a block %s", why);
    if (LE_COMPACT_COUNT(b) == 0)
        fail(op, c, b, "refers to a block whose count is 0");
}

/* word w of an object slot or item of c, or of a repeat's value */
static void
check_object_word(uintptr_t w, le_compact_t *c, const char *op,
                  const char *where, Py_ssize_t i)
{
    if (w == 0)
        fail(op, c, NULL, "%s %ld holds no object", where, (long)i);
    if (w & LE_COMPACT_TAG)
        check_target(w, c, op);
    else if (!is_object((PyObject *)w))
        fail(op, c, NULL, "%s %ld holds %#lx, no live object", where, (long)i,
             (unsigned long)w);
}

static void
check_slot(le_compact_t *c, le_layout_t *l, Py_ssize_t s, const char *op)
{
    uintptr_t w = c->slots[s];
    switch (l->kinds[s]) {
        case LE_SLOT_OBJECT:
            check_object_word(w, c, op, "object slot", s);
            break;
        case LE_SLOT_INT:
        case LE_SLOT_FLOAT:
            if (w == POISON)
                fail(op, c, NULL, "slot %ld is poisoned", (long)s);
            break;
        default:
            if (w != 0)
                fail(op, c, NULL, "slot %ld, %s, holds %#lx", (long)s,
                     kind_names[l->kinds[s]], (unsigned long)w);
    }
}

static void
check_list(le_compact_list_t *b, le_layout_t *l, const char *op)
{
    le_compact_t *c = (le_compact_t *)b;
    int kind = LE_LIST_KIND(l), repeated = LE_LIST_REPEATED(kind);
    Py_ssize_t i;
    if (kind < 0 || kind >= LE_LIST_KINDS)
        fail(op, c, NULL, "list of kind %d", kind);
    if (b->size < 0)
        fail(op, c, NULL, "list of size %ld", (long)b->size);
    if (repeated >= 0) {
        if (repeated == LE_SLOT_OBJECT && b->size > 0)
            check_object_word(b->value, c, op, "repeat's value", 0);
        return;
    }
    if (b->allocated < b->size || (b->allocated > 0) != (b->items != NULL))
        fail(op, c, NULL, "list of size %ld has room %ld, items %p",
             (long)b->size, (long)b->allocated, (void *)b->items);
    if (kind == LE_LIST_EMPTY && b->size != 0)
        fail(op, c, NULL, "empty list of size %ld", (long)b->size);
    if (kind == LE_LIST_OBJECT)
        for (i = 0; i < b->size; i++)
            check_object_word(b->items[i], c, op, "item", i);
}

static void
check_set(le_compact_set_t *b, const char *op)
{
    le_compact_t *c = (le_compact_t *)b;
    size_t i;
    if (b->table == NULL ? b->used != 0 || b->owners != NULL
                         : b->used < 0 || (size_t)b->used > b->mask)
        fail(op, c, NULL, "set of %ld keys in a table of %lu", (long)b->used,
             (unsigned long)(b->table == NULL ? 0 : b->mask + 1));
    for (i = 0; b->owners != NULL && i <= b->mask; i++)
        if (b->owners[i] != 0) {
            if (!(b->owners[i] & LE_COMPACT_TAG))
                fail(op, c, NULL, "owner %lu untagged: %#lx", (unsigned long)i,
                     (unsigned long)b->owners[i]);
            check_target(b->owners[i], c, op);
        }
}

DEFINEFN void
le_verify_block(le_compact_t *c, const char *op)
{
    const char *why = not_live(c);
    le_layout_t *l;
    Py_ssize_t s;
    if (why != NULL)
        fail(op, c, NULL, "block %s", why);
    if (c->head & LE_COMPACT_TAG)
        return; /* its slots are its real object's */
    l = LAYOUT_OF(c);
    if (l->ops != NULL)
        return;
    if (l->container == LE_CONTAINER_LIST)
        check_list((le_compact_list_t *)c, l, op);
    else if (l->container == LE_CONTAINER_SET)
        check_set((le_compact_set_t *)c, op);
    else {
        for (s = 0; s < l->nslots; s++) check_slot(c, l, s, op);
        if (l->reserved && c->slots[s] != 0 &&
            !is_object((PyObject *)c->slots[s]))
            fail(op, c, NULL, "its reserved word holds %#lx",
                 (unsigned long)c->slots[s]);
    }
}

DEFINEFN void
le_verify_word(uintptr_t w, const char *op)
{
    le_compact_t *b;
    const char *why;
    if (!(w & LE_COMPACT_TAG))
        return;
    b = (le_compact_t *)(w - LE_COMPACT_TAG);
    why = not_live(b);
    if (why != NULL)
        fail(op, b, NULL, "block %s", why);
}

DEFINEFN void
le_verify_slot(le_compact_t *c, long s, const char *op)
{
    const char *why = not_live(c);
    le_layout_t *l;
    if (why != NULL)
        fail(op, c, NULL, "block %s", why);
    if (c->head & LE_COMPACT_TAG)
        fail(op, c, NULL, "slot %ld of a block made real", s);
    l = LAYOUT_OF(c);
    if (l->ops != NULL || l->container != LE_CONTAINER_NONE || s < 0 ||
        s >= l->nslots)
        fail(op, c, NULL, "no slot %ld in its layout", s);
    check_slot(c, l, s, op);
}

DEFINEFN void
le_verify_item(le_compact_t *c, long i, const char *op)
{
    const char *why = not_live(c);
    le_compact_list_t *b = (le_compact_list_t *)c;
    le_layout_t *l;
    int kind;
    if (why != NULL)
        fail(op, c, NULL, "block %s", why);
    if (c->head & LE_COMPACT_TAG)
        fail(op, c, NULL, "item %ld of a block made real", i);
    l = LAYOUT_OF(c);
    if (l->container != LE_CONTAINER_LIST)
        fail(op, c, NULL, "item %ld of a block not a list", i);
    if (i < 0 || i >= b->size)
        fail(op, c, NULL, "item %ld of a list of %ld", i, (long)b->size);
    kind = LE_LIST_KIND(l);
    if (LE_LIST_REPEATED(kind) == LE_SLOT_OBJECT)
        check_object_word(b->value, c, op, "repeat's value", 0);
    else if (kind == LE_LIST_OBJECT)
        check_object_word(b->items[i], c, op, "item", i);
}

DEFINEFN void
le_verify_unlink(uintptr_t w, const char *op)
{
    le_compact_t *b;
    const char *why;
    if (!(w & LE_COMPACT_TAG))
        return;
    b = (le_compact_t *)(w - LE_COMPACT_TAG);
    why = not_live(b);
    /* a block made real and forgotten still counts the slots that refer
       to it */
    if (why != NULL && !(b->head == LE_COMPACT_TAG))
        fail(op, b, NULL, "block %s", why);
    if (LE_COMPACT_COUNT(b) == 0)
        fail(op, b, NULL, "count goes below 0");
}

/* a block's count, read where it must be live */
DEFINEFN uintptr_t
le_verify_meta(le_compact_t *c)
{
    const char *why = not_live(c);
    if (why != NULL)
        fail("count read", c, NULL, "block %s", why);
    return c->meta;
}

DEFINEFN void
le_verify_free(le_compact_t *c, const char *op)
{
    const char *why = not_live(c);
    if (why != NULL)
        fail(op, c, NULL, "block %s", why);
    if (LE_COMPACT_COUNT(c) != 0)
        fail(op, c, NULL, "freed with count %lu",
             (unsigned long)LE_COMPACT_COUNT(c));
}

/* the blocks found referred to by slots, and how many times, in an open
   table */
typedef struct {
    le_compact_t *block;
    uintptr_t refs;
} refs_entry_t;
static refs_entry_t *refs_table = NULL;
static size_t refs_mask = 0;

static void
refs_count(uintptr_t w)
{
    le_compact_t *b;
    size_t i;
    if (!(w & LE_COMPACT_TAG))
        return;
    b = (le_compact_t *)(w - LE_COMPACT_TAG);
    for (i = ((uintptr_t)b >> 4) & refs_mask; refs_table[i].block != NULL;
         i = (i + 1) & refs_mask)
        if (refs_table[i].block == b)
            break;
    refs_table[i].block = b;
    refs_table[i].refs++;
}

static void
refs_see(uintptr_t w, void *unused)
{
    (void)unused;
    refs_count(w);
}

DEFINEFN void
le_verify_heap(const char *op)
{
    thread_blocks_t *t;
    size_t i, n = 0, size;
    for (t = all_threads; t != NULL; t = t->next) n += t->nblocks;
    for (size = 64; size < n * 4; size *= 2);
    refs_table = calloc(size, sizeof(*refs_table));
    if (refs_table == NULL)
        return;
    refs_mask = size - 1;
    for (t = all_threads; t != NULL; t = t->next)
        for (i = 0; i < t->nblocks; i++) {
            le_compact_t *c = (le_compact_t *)GC_REVEAL_POINTER(t->blocks[i]);
            if (t->blocks[i] == HOLE || LE_IS_TOMB(c->head))
                continue;
            /* one made real and forgotten waits for the collector */
            if (c->head != LE_COMPACT_TAG)
                le_verify_block(c, op);
            block_links(c, refs_see, NULL);
        }
    for (i = 0; i <= refs_mask; i++) {
        le_compact_t *b = refs_table[i].block;
        if (b != NULL && LE_COMPACT_COUNT(b) < refs_table[i].refs)
            fail(op, b, NULL, "count %lu, but %lu slots refer to it",
                 (unsigned long)LE_COMPACT_COUNT(b),
                 (unsigned long)refs_table[i].refs);
    }
    free(refs_table);
    refs_table = NULL;
}

#endif /* ALL_CHECKS */
