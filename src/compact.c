/*
 * The compact heap: instances kept out of CPython's allocator (compact.h),
 * after Armin Rigo's compact objects in Psyco 1.5. Its collector is the
 * Boehm-Demers-Weiser collector (vendor/bdwgc), built without threads: it
 * scans the stack conservatively and never moves a block, so compiled code
 * needs no maps of where it keeps them.
 *
 * Only compiled code holds compact instances. Across a call that may run
 * Python it holds them, counted (le_compact_holds); otherwise only the
 * thread running compiled code holds any. A collection happens inside an
 * allocation or gc.collect(), on that thread, so its stack, from the stack
 * pointer to the top of the stack it runs on (a stack segment's, on one),
 * is the only root besides other blocks, unless a frame holds compact
 * instances across a call (collection_unsafe).
 *
 * A block holds references to real objects: its own real object once it
 * is made real, until compiled code holds no compact instance
 * (le_compact_forget), and its real slots. Most blocks die as the frame
 * that owns them returns, which frees them (le_compact_region_free). Every
 * block is listed, hidden from the collector, on its thread's list; when a
 * collection's marking ends, the blocks it didn't mark leave the lists and
 * their references are kept to be dropped where Python code may run: in
 * le_compact_collect, or in a pending call once many wait. A collector
 * that frees only what it doesn't reach never visits the dead blocks
 * itself.
 */
#include "compact.h"
#include "Objects/pobject.h"
#include "Objects/ptypeobject.h"
#include "segments.h"
#include "Python/frames.h"
#include <gc.h>
#include <gc_mark.h>
#include <pthread.h>

DEFINEVAR long le_compact_holds = 0;

static bool heap_ready = false;
static bool dropping = false;    /* in drop_dead */
static bool drop_asked = false;  /* the pending call is queued */
static char *scanned_top = NULL; /* the stack top the collector scans */

/* Dead references wait for gc.collect() or the gc functions that list
   objects, or until there are this many, when a pending call drops them:
   it sets the eval breaker, whose handler compiled code calls holding its
   compact instances (a call that may run Python) */
#define DROP_SOON 4096

DEFINEVAR uintptr_t le_compact_seq = 0;

/* a block, hidden (GC_HIDE_POINTER), and le_compact_seq once it was made,
   or, in 'made', once it was made real */
typedef struct {
    GC_hidden_pointer block;
    uintptr_t seq;
} listed_t;
/* a listed block freed early (le_compact_map_point) */
#define TOMB GC_HIDE_POINTER(NULL)

/* Each thread lists the blocks it made, oldest first, so that a frame's
   region is the end of its thread's list (le_compact_region_free), and
   the blocks it made real since le_compact_forget. A thread's lists stay
   after it ends, until a collection finds them empty. */
typedef struct thread_blocks_s {
    listed_t *blocks;
    size_t nblocks, blocks_cap;
    listed_t *made;
    size_t nmade, made_cap;
    int gone; /* its thread has ended */
    struct thread_blocks_s *next;
} thread_blocks_t;

static thread_blocks_t *all_threads = NULL;
/* in the static TLS block (initial-exec), read straight off %fs, not
   looked up through __tls_get_addr */
static _Thread_local thread_blocks_t *mine
    __attribute__((tls_model("initial-exec"))) = NULL;
static pthread_key_t gone_key;
/* the references dead blocks held, to drop */
static PyObject **dead_refs = NULL;
static size_t ndead = 0, dead_cap = 0;

/* the top of the stack this thread runs on */
static _Thread_local char *thread_lo, *thread_hi;

static char *
stack_top(void)
{
#if LE_STACK_SEGMENTS
    char here, *seg = le_stack_top(&here);
    if (seg != NULL)
        return seg;
#endif
    if (thread_hi == NULL) {
        pthread_attr_t attr;
        void *addr;
        size_t size;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            if (pthread_attr_getstack(&attr, &addr, &size) == 0) {
                thread_lo = (char *)addr;
                thread_hi = (char *)addr + size;
            }
            pthread_attr_destroy(&attr);
        }
    }
    return thread_hi;
}

/* the collector scans this thread's stack */
static void
scan_this_stack(void)
{
    char *top = stack_top();
    if (top != NULL && top != scanned_top) {
        struct GC_stack_base sb = {top};
        GC_set_stackbottom(NULL, &sb);
        scanned_top = top;
    }
}

static int
hooks_pending(void *unused);

static int
drop_pending(void *unused)
{
    drop_asked = false;
    le_compact_collect_dead();
    return hooks_pending(NULL);
}

DEFINEFN bool
le_compact_pending_is_own(int (*func)(void *))
{
    return func == drop_pending || func == hooks_pending;
}

static void
dead_ref(PyObject *o)
{
    if (ndead == dead_cap) {
        size_t more = dead_cap * 2 + 1024;
        PyObject **d = realloc(dead_refs, more * sizeof(*d));
        if (d == NULL)
            return; /* out of memory: kept alive */
        dead_refs = d;
        dead_cap = more;
    }
    dead_refs[ndead++] = o;
}

/* the references block c holds, given to dead_ref */
static void
block_refs(le_compact_t *c, void (*give)(PyObject *))
{
    Py_ssize_t s;
    if (c->head & LE_COMPACT_TAG) {
        PyObject *r = (PyObject *)LE_COMPACT_POINTER(c->head);
        if (r != NULL)
            give(r);
    }
    else
        for (s = 0; s < ((le_layout_t *)LE_COMPACT_POINTER(c->head))->nslots;
             s++) {
            uintptr_t w = c->slots[s];
            if (w != 0 && !(w & LE_COMPACT_TAG))
                give((PyObject *)w);
        }
}

static void
thread_free(thread_blocks_t *t)
{
    free(t->blocks);
    free(t->made);
    free(t);
}

/*** Deferred counts ***/

DEFINEVAR uintptr_t le_compact_dropped[LE_DROPPED_MAX];
DEFINEVAR long le_compact_nzero = 0; /* zero_n - zero_front */
static long zero_n = 0;

typedef struct {
    le_compact_t *block;
    thread_blocks_t *owner;
} zero_t;
/* not scanned by the collector: purged of what it frees */
static zero_t *zero_list = NULL;
static size_t zero_cap = 0;
/* the first zero_front entries were kept by a frame whose mark was at
   least their seq, the highest being front_max: a frame whose mark is at
   least that skips them all */
static size_t zero_front = 0;
static uintptr_t front_max = 0;
#define ZERO_SYNC() (le_compact_nzero = zero_n - (long)zero_front)
#define ZERO_DROP_AT(i)                                     \
    do {                                                    \
        zero_list[i] = zero_list[--zero_n];       \
        zero_front = 0;                                     \
        ZERO_SYNC();                                        \
    } while (0)

static void
zero_push(le_compact_t *c)
{
    if ((size_t)zero_n == zero_cap) {
        size_t more = zero_cap * 2 + 256;
        zero_t *z = realloc(zero_list, more * sizeof(*z));
        if (z == NULL)
            return; /* out of memory: freed later */
        zero_list = z;
        zero_cap = more;
    }
    c->head |= LE_COMPACT_ZERO;
    zero_list[zero_n].block = c;
    zero_list[zero_n++].owner = mine;
    ZERO_SYNC();
}

static void
zero_remove_at(size_t i)
{
    zero_list[i].block->head &= ~(uintptr_t)LE_COMPACT_ZERO;
    zero_list[i] = zero_list[--zero_n];
    if (i < zero_front || zero_front > (size_t)zero_n)
        zero_front = 0;
    ZERO_SYNC();
}

static void
zero_remove(le_compact_t *c)
{
    size_t i;
    for (i = 0; i < (size_t)zero_n; i++)
        if (zero_list[i].block == c) {
            zero_remove_at(i);
            return;
        }
}

static void
zero_purge_unmarked(void)
{
    size_t i;
    for (i = 0; i < (size_t)zero_n;)
        if (!GC_is_marked(zero_list[i].block))
            ZERO_DROP_AT(i);
        else
            i++;
}

DEFINEFN void
le_compact_link(uintptr_t w)
{
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return;
    c = (le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG);
    if (LE_COMPACT_COUNT(c) != LE_COUNT_MAX)
        c->meta++;
}

DEFINEFN void
le_compact_unlink(uintptr_t w)
{
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return;
    c = (le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG);
    if (LE_COMPACT_COUNT(c) == LE_COUNT_MAX)
        return; /* sticky: freed at the return or by the collector */
    c->meta--;
    if (LE_COMPACT_COUNT(c) == 0 &&
        !(c->head & (LE_COMPACT_TAG | LE_COMPACT_ZERO)))
        zero_push(c);
}

/* As a collection starts marking, it scans this thread's stack; when it
   has marked what is alive (the allocation lock held), the blocks it
   didn't mark leave the lists, their references kept to be dropped, before
   their memory is reused. */
static void
collection_event(GC_EventType event)
{
    thread_blocks_t **link, *t;
    size_t i, kept;
    if (event == GC_EVENT_MARK_START)
        scan_this_stack();
    if (event != GC_EVENT_MARK_END)
        return;
    for (link = &all_threads; (t = *link) != NULL;) {
        for (i = kept = 0; i < t->nblocks; i++) {
            le_compact_t *c =
                (le_compact_t *)GC_REVEAL_POINTER(t->blocks[i].block);
            if (t->blocks[i].block == TOMB)
                continue;
            if (GC_is_marked(c))
                t->blocks[kept++] = t->blocks[i];
            else
                block_refs(c, dead_ref);
        }
        t->nblocks = kept;
        /* a dead block's real object is dropped with it, not forgotten */
        for (i = kept = 0; i < t->nmade; i++)
            if (GC_is_marked(GC_REVEAL_POINTER(t->made[i].block)))
                t->made[kept++] = t->made[i];
        t->nmade = kept;
        if (t->nblocks == 0 && t->nmade == 0 &&
            __atomic_load_n(&t->gone, __ATOMIC_ACQUIRE)) {
            *link = t->next;
            thread_free(t);
        }
        else
            link = &t->next;
    }
    zero_purge_unmarked();
    if (ndead >= DROP_SOON && !drop_asked &&
        Py_AddPendingCall(drop_pending, NULL) == 0)
        drop_asked = true;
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
   collect the compact heap first, so that what only dead blocks held is
   gone, as it is in CPython. The listers first make real the live blocks
   that compiled frames hold (before_lister). They are wrapped once the program
   has imported gc, as any program calling them has: importing it here would
   run importlib's Python code, which LeJIT compiles, in every program. */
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
    PyErr_Clear(); /* not in: tried again at the next drop */
    Py_XDECREF(name);
    Py_XDECREF(gc);
    return 0;
}

static void
ignore_warning(char *msg, GC_word arg)
{
}

static void
heap_init(void)
{
    /* the roots are the stack and the heap: no static data holds a block */
    GC_set_no_dls(1);
    /* a collection once the heap has grown by half, not a third as by
       default: fewer collections in a loop that builds a list, for about
       the same memory */
    GC_set_free_space_divisor(2);
    GC_set_on_collection_event(collection_event);
    GC_set_warn_proc(ignore_warning);
    GC_INIT();
    /* a dropped block stays until its map point looks at it */
    GC_add_roots(le_compact_dropped, le_compact_dropped + LE_DROPPED_MAX);
    if (pthread_key_create(&gone_key, thread_gone) != 0)
        Py_FatalError("lejit: no thread key for the compact heap");
    heap_ready = true;
    Py_AddPendingCall(hooks_pending, NULL);
}

/* Whether a collection now could miss a live block: the stack scanned is
   this thread's from where it runs, but a frame in a compiled call holds
   its blocks across it (le_compact_holds), and that frame may be on
   another thread, which released the GIL, or on this thread's stack below
   the stack segment it runs on now. The heap then grows instead. */
static bool
collection_unsafe(void)
{
    PyThreadState *ts;
    if (le_compact_holds == 0)
        return false;
#if LE_STACK_SEGMENTS
    if (le_stack_on_segment())
        return true;
#endif
    ts = PyInterpreterState_ThreadHead(PyInterpreterState_Main());
    return ts != PyThreadState_GET() || PyThreadState_Next(ts) != NULL;
}

static le_layout_t **layouts = NULL;
static size_t nlayouts = 0;

DEFINEFN le_layout_t *
le_layout(PyTypeObject *tp, Py_ssize_t nslots, uintptr_t order)
{
    size_t i;
    le_layout_t *l, **more;
    for (i = 0; i < nlayouts; i++) {
        l = layouts[i];
        if (l->tp == tp && l->nslots == nslots && l->order == order)
            return l;
    }
    l = malloc(sizeof(*l));
    more = realloc(layouts, (nlayouts + 1) * sizeof(*layouts));
    if (l == NULL || more == NULL) {
        free(l);
        if (more != NULL)
            layouts = more;
        PyErr_NoMemory();
        return NULL;
    }
    layouts = more;
    l->tp = tp;
    l->nslots = nslots;
    l->order = order;
    layouts[nlayouts++] = l;
    return l;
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
    size = sizeof(le_compact_t) + layout->nslots * sizeof(uintptr_t);
    if (collection_unsafe()) {
        GC_disable();
        c = (le_compact_t *)GC_MALLOC(size);
        GC_enable();
    }
    else
        c = (le_compact_t *)GC_MALLOC(size);
    if (c == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    if (t->nblocks == t->blocks_cap) {
        size_t more = t->blocks_cap * 2 + 1024;
        listed_t *b = realloc(t->blocks, more * sizeof(*b));
        if (b == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        t->blocks = b;
        t->blocks_cap = more;
    }
    t->blocks[t->nblocks].block = GC_HIDE_POINTER(c);
    t->blocks[t->nblocks++].seq = ++le_compact_seq;
    c->head = (uintptr_t)layout;
    c->meta = le_compact_seq << LE_COUNT_BITS;
    return c;
}

/* the references of the dead blocks found so far are dropped: each may
   run any code, which may find more */
DEFINEFN void
le_compact_collect_dead(void)
{
    if (dropping)
        return;
    dropping = true;
    while (ndead > 0) Py_DECREF(dead_refs[--ndead]);
    dropping = false;
}

/* The collector's own frames lie where compiled code's frames were, and
   any slot they leave unwritten still holds what that code put there:
   often a block's address, which the collector would take for a root and
   keep, with its real object and all that object keeps, until another
   collection. This clears that part of the stack first. */
#define STACK_CLEARED (16 * 1024)

static __attribute__((noinline)) void
clear_stack_below(void)
{
    char area[STACK_CLEARED];
    memset(area, 0, sizeof(area));
    /* the stores are kept, though nothing reads them */
    __asm__ volatile("" : : "r"(area) : "memory");
}

DEFINEFN void
le_compact_collect(void)
{
    if (!heap_ready || dropping)
        return;
    if (!collection_unsafe()) {
        clear_stack_below();
        GC_gcollect();
    }
    le_compact_collect_dead();
}

/* a block made real whose slots are still to fill, with its layout */
typedef struct {
    le_compact_t *c;
    le_layout_t *layout;
} to_fill_t;

/* the real object of block c, made if it isn't yet, borrowed; NULL with
   an exception */
static PyObject *
real_of(le_compact_t *c, to_fill_t **stack, Py_ssize_t *n, Py_ssize_t *cap)
{
    PyObject *r;
    le_layout_t *layout;
    thread_blocks_t *t;
    if ((c->head & ~(uintptr_t)LE_COMPACT_FLAGS) == LE_COMPACT_TAG) {
        PyErr_SetString(PyExc_SystemError,
                        "lejit: a compact object used after it was forgotten");
        return NULL;
    }
    if (c->head & LE_COMPACT_TAG)
        return (PyObject *)LE_COMPACT_POINTER(c->head);
    t = this_thread();
    if (t == NULL)
        return NULL;
    if (t->nmade == t->made_cap) {
        size_t more = t->made_cap * 2 + 256;
        listed_t *m = realloc(t->made, more * sizeof(*m));
        if (m == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        t->made = m;
        t->made_cap = more;
    }
    if (*n == *cap) {
        Py_ssize_t more = *cap * 2 + 16;
        to_fill_t *s = realloc(*stack, more * sizeof(**stack));
        if (s == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        *stack = s;
        *cap = more;
    }
    layout = (le_layout_t *)LE_COMPACT_POINTER(c->head);
    r = psyco_object_new_checked(layout->tp);
    if (r == NULL)
        return NULL;
    /* the block keeps this reference: compact instances that refer to it
       find the real object through it */
    c->head = (uintptr_t)r | LE_COMPACT_TAG | (c->head & LE_COMPACT_FLAGS);
    t->made[t->nmade].block = GC_HIDE_POINTER(c);
    t->made[t->nmade++].seq = le_compact_seq;
    (*stack)[*n].c = c;
    (*stack)[*n].layout = layout;
    (*n)++;
    return r;
}

/* Where compiled code has made every compact instance it holds real
   (Objects/pobject.c:PsycoInstance_MakeReal), a block made real can be
   read again only by a frame that holds it across a compiled call, or
   through another block, and only while a frame is in such a call: the
   ones marked held or linked (compact.h) are then kept. Each other drops
   its real object, which then lives as long as it would in CPython, not until
   the collector finds the block dead. No block alive points to these (the
   heap is reached only from compiled code, and the blocks that frames hold
   and that blocks refer to are kept): when they are a good part of the heap,
   they are freed now, taken off the list of blocks in one pass. */
/* a real object's head, marked to be freed (as it is aligned) */
#define FREED ((uintptr_t)8)

DEFINEFN void
le_compact_forget(void)
{
    /* a block another refers to may be read through that one while a
       frame in a compiled call holds any */
    bool linked_too = le_compact_holds == 0;
    thread_blocks_t *t = mine;
    GC_hidden_pointer *drop;
    size_t i, kept = 0, n = 0;
    bool free_now;
    if (t == NULL || t->nmade == 0)
        return;
    drop = malloc(t->nmade * sizeof(*drop));
    if (drop == NULL)
        return; /* out of memory: forgotten later */
    for (i = 0; i < t->nmade; i++) {
        le_compact_t *c = (le_compact_t *)GC_REVEAL_POINTER(t->made[i].block);
        if ((c->head & ~(uintptr_t)LE_COMPACT_FLAGS) == LE_COMPACT_TAG)
            continue; /* its reference went with it (le_compact_real_own) */
        if (!linked_too &&
            ((c->head & LE_COMPACT_HELD) || LE_COMPACT_COUNT(c) != 0))
            t->made[kept++] = t->made[i];
        else
            drop[n++] = t->made[i].block;
    }
    /* taken first: dropping a real object may run code that makes more */
    t->nmade = kept;
    free_now = n >= 1024 && n >= t->nblocks / 4;
    if (free_now) {
        /* marked, taken off the list, then freed, before any code runs:
           the collector would free them too, as nothing reaches them */
        for (i = 0; i < n; i++)
            ((le_compact_t *)GC_REVEAL_POINTER(drop[i]))->head |= FREED;
        for (i = kept = 0; i < t->nblocks; i++)
            if (t->blocks[i].block != TOMB &&
                (((le_compact_t *)GC_REVEAL_POINTER(t->blocks[i].block))
                     ->head &
                 FREED) != FREED)
                t->blocks[kept++] = t->blocks[i];
        t->nblocks = kept;
        for (i = 0; i < (size_t)zero_n;)
            if ((zero_list[i].block->head & FREED) == FREED)
                ZERO_DROP_AT(i);
            else
                i++;
    }
    for (i = 0; i < n; i++) {
        le_compact_t *c = (le_compact_t *)GC_REVEAL_POINTER(drop[i]);
        uintptr_t r = LE_COMPACT_POINTER(c->head);
        if (free_now)
            GC_FREE(c);
        else
            c->head = LE_COMPACT_TAG;
        drop[i] = (GC_hidden_pointer)r; /* the real objects, to drop */
    }
    for (i = 0; i < n; i++) Py_DECREF((PyObject *)drop[i]);
    free(drop);
}

static PyObject **region_refs;
static size_t region_nrefs, region_cap;

static void
region_ref(PyObject *o)
{
    region_refs[region_nrefs++] = o;
}

/* The blocks this thread made after 'mark' are dead (compact.h): taken
   off the lists, then freed, before any code runs, then their references
   dropped. */
DEFINEFN void
le_compact_region_free(uintptr_t mark)
{
    thread_blocks_t *t = mine;
    size_t i, end, first, n = 0, base;
    bool made_real = false;
    /* the frames out from here look at all of the zero-count list again */
    zero_front = 0;
    ZERO_SYNC();
    if (t == NULL)
        return;
    end = t->nblocks;
    for (first = end; first > 0 && t->blocks[first - 1].seq > mark; first--);
    if (first == end)
        return;
    for (i = first; i < end; i++) {
        le_compact_t *c =
            (le_compact_t *)GC_REVEAL_POINTER(t->blocks[i].block);
        if (t->blocks[i].block == TOMB)
            continue;
        if (c->head & LE_COMPACT_TAG) {
            n++;
            made_real = true;
        }
        else
            n += ((le_layout_t *)LE_COMPACT_POINTER(c->head))->nslots;
    }
    /* shared with the frees that dropping these references runs: each
       takes its own part above 'base' */
    base = region_nrefs;
    if (base + n > region_cap) {
        size_t more = (base + n) * 2 + 256;
        PyObject **r = realloc(region_refs, more * sizeof(*r));
        if (r == NULL)
            return; /* out of memory: the collector finds them */
        region_refs = r;
        region_cap = more;
    }
    /* the zero-count list loses what is freed here */
    for (i = 0; i < (size_t)zero_n;)
        if (zero_list[i].owner == t &&
            LE_COMPACT_SEQ(zero_list[i].block) > mark)
            ZERO_DROP_AT(i);
        else
            i++;
    for (i = first; i < end; i++) {
        le_compact_t *c =
            (le_compact_t *)GC_REVEAL_POINTER(t->blocks[i].block);
        if (t->blocks[i].block == TOMB)
            continue;
        block_refs(c, region_ref);
        if (c->head & LE_COMPACT_TAG)
            c->head |= FREED;
    }
    /* a block made real may still be listed as made, after every block
       made real before the region began */
    if (made_real) {
        size_t from, kept;
        for (from = t->nmade; from > 0 && t->made[from - 1].seq > mark;
             from--);
        for (i = kept = from; i < t->nmade; i++)
            if (!(((le_compact_t *)GC_REVEAL_POINTER(t->made[i].block))->head &
                  FREED))
                t->made[kept++] = t->made[i];
        t->nmade = kept;
    }
    for (i = first; i < end; i++)
        if (t->blocks[i].block != TOMB)
            GC_FREE(GC_REVEAL_POINTER(t->blocks[i].block));
    t->nblocks = first;
    while (region_nrefs > base) Py_DECREF(region_refs[--region_nrefs]);
}

/* Every block reached is made real in one pass, with no recursion: each is
   given its real object, which its head then forwards to, before its slots
   are filled, so a cycle ends at a block already made. */
DEFINEFN PyObject *
le_compact_real(le_compact_t *c)
{
    to_fill_t *stack = NULL;
    Py_ssize_t n = 0, cap = 0, s;
    PyObject *r = real_of(c, &stack, &n, &cap);
    if (r == NULL)
        goto fail;
    Py_INCREF(r);
    while (n > 0) {
        le_compact_t *b = stack[--n].c;
        le_layout_t *l = stack[n].layout;
        PyObject *obj = (PyObject *)LE_COMPACT_POINTER(b->head);
        Py_ssize_t i, nset = 0;
        for (s = 0; s < l->nslots; s++) nset += b->slots[s] != 0;
        for (i = 0, s = -1; i < nset; i++) {
            uintptr_t w;
            PyObject *value;
            if (l->order != 0)
                s = (Py_ssize_t)((l->order >> (4 * i)) & 15);
            else
                while (b->slots[++s] == 0);
            w = b->slots[s];
            if (w & LE_COMPACT_TAG) {
                value =
                    real_of((le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG),
                            &stack, &n, &cap);
                if (value == NULL) {
                    Py_DECREF(r);
                    goto fail;
                }
            }
            else
                value = (PyObject *)w;
            Py_INCREF(value);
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
            if (w != 0 && !(w & LE_COMPACT_TAG))
                Py_DECREF((PyObject *)w);
        }
    }
    free(stack);
    return r;
fail:
    free(stack);
    return NULL;
}

DEFINEFN PyObject *
le_compact_real_own(le_compact_t *c)
{
    PyObject *r = le_compact_real(c);
    /* nothing else can read the block: its real object's reference goes
       with it */
    if (r != NULL && (c->head & LE_COMPACT_HELD) == 0 &&
        LE_COMPACT_COUNT(c) == 0) {
        c->head = LE_COMPACT_TAG;
        Py_DECREF(r);
    }
    return r;
}

/*** Freeing at map points ***/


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

/* block c, untagged, which nothing refers to, freed: its real slots kept
   to drop, its compact ones unlinked, its entry in the list a tomb */
static void
free_block(thread_blocks_t *t, le_compact_t *c)
{
    le_layout_t *l = (le_layout_t *)LE_COMPACT_POINTER(c->head);
    uintptr_t seq = LE_COMPACT_SEQ(c);
    size_t lo = 0, hi = t->nblocks;
    Py_ssize_t s;
    for (s = 0; s < l->nslots; s++) {
        uintptr_t w = c->slots[s];
        if (w & LE_COMPACT_TAG)
            le_compact_unlink(w);
        else if (w != 0)
            early_ref((PyObject *)w);
    }
    /* blocks are listed in order of seq, mostly without gaps: its place
       is at or after the one it would have without them */
    if (hi > 0) {
        uintptr_t back = t->blocks[hi - 1].seq - seq;
        if (back < hi)
            lo = hi - 1 - back;
    }
    if (lo < hi && t->blocks[lo].seq == seq)
        hi = lo;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (t->blocks[mid].seq < seq)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < t->nblocks && t->blocks[lo].seq == seq)
        t->blocks[lo].block = TOMB;
    GC_FREE(c);
}

static bool
is_live(le_compact_t *c, long nlive, uintptr_t *live)
{
    long i;
    for (i = 0; i < nlive; i++)
        if (live[i] == (uintptr_t)c)
            return true;
    return false;
}

DEFINEFN void
le_compact_map_point(uintptr_t mark, long ndropped, long nlive,
                     uintptr_t *live)
{
    thread_blocks_t *t = mine;
    size_t i, base = early_nrefs;
    long d;
    if (t == NULL)
        return;
    for (d = 0; d < ndropped; d++) {
        uintptr_t w = le_compact_dropped[d];
        le_compact_t *c = (le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG);
        le_compact_dropped[d] = 0;
        if (c == NULL || (c->head & LE_COMPACT_TAG) ||
            LE_COMPACT_COUNT(c) != 0)
            continue;
        /* one this frame didn't make: a caller may hold it */
        if ((w & LE_COMPACT_TAG) && LE_COMPACT_SEQ(c) <= mark)
            continue;
        if (is_live(c, nlive, live)) {
            if (!(c->head & LE_COMPACT_ZERO))
                zero_push(c);
            continue;
        }
        if (c->head & LE_COMPACT_ZERO)
            zero_remove(c);
        {
            long e;
            for (e = d + 1; e < ndropped; e++)
                if ((le_compact_dropped[e] & ~(uintptr_t)LE_COMPACT_TAG) ==
                    (uintptr_t)c)
                    le_compact_dropped[e] = 0;
        }
        free_block(t, c);
    }
    if (mark >= front_max)
        i = zero_front;
    else
        i = zero_front = front_max = 0;
    while (i < (size_t)zero_n) {
        le_compact_t *c = zero_list[i].block;
        if (zero_list[i].owner != t)
            i++;
        else if ((c->head & LE_COMPACT_TAG) || LE_COMPACT_COUNT(c) != 0)
            zero_remove_at(i);
        else if (LE_COMPACT_SEQ(c) <= mark) {
            zero_t kept = zero_list[i];
            zero_list[i] = zero_list[zero_front];
            zero_list[zero_front++] = kept;
            if (LE_COMPACT_SEQ(c) > front_max)
                front_max = LE_COMPACT_SEQ(c);
            i++;
        }
        else if (is_live(c, nlive, live))
            i++;
        else {
            zero_remove_at(i);
            free_block(t, c);
        }
    }
    ZERO_SYNC();
    while (early_nrefs > base) Py_DECREF(early_refs[--early_nrefs]);
}

/* experiment: freeing at the drop itself */
DEFINEFN void
le_compact_drop_now(le_compact_t *c, uintptr_t mark, long mine_block,
                    long nlive, uintptr_t *live)
{
    if ((c->head & LE_COMPACT_TAG) || LE_COMPACT_COUNT(c) != 0)
        return;
    if (mine_block) {
        le_compact_dropped[0] = (uintptr_t)c;
        le_compact_map_point(mark, 1, nlive, live);
        return;
    }
    if (LE_COMPACT_SEQ(c) <= mark)
        return;
    if (!(c->head & LE_COMPACT_ZERO))
        zero_push(c);
    le_compact_map_point(mark, 0, nlive, live);
}

DEFINEFN void
le_compact_relink_now(uintptr_t w, uintptr_t old, uintptr_t mark, long nlive,
                      uintptr_t *live)
{
    le_compact_link(w);
    if (!(old & LE_COMPACT_TAG)) {
        Py_DECREF((PyObject *)old);
        return;
    }
    le_compact_unlink(old);
    if (zero_n != 0)
        le_compact_map_point(mark, 0, nlive, live);
}
