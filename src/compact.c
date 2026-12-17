/*
 * The compact heap: instances kept out of CPython's object layout
 * (compact.h), after Armin Rigo's compact objects in Psyco 1.5. Blocks
 * come from pages of LeJIT's own (blockmem.c); a block's
 * first id() reserves memory for its real object, which it is made in,
 * so that id() is the same before and after, and gives it a weak cell,
 * through which the id names it without holding it. Item arrays and set
 * tables
 * come from CPython's own allocator (PyMem_Malloc: pymalloc, with large
 * ones from the C library), and every one is freed by LeJIT. They are
 * not objects, so they are taken from the memory domain, not the object
 * one: hooks on that one count objects (testing.c).
 *
 * Only compiled code and LeJIT's own C hold compact instances, and each
 * holder counts its reference in the block's count (compact.h), as an
 * object's reference count is kept. A block is freed as its count reaches
 * zero (le_block_dealloc). Cycles of blocks are found as CPython finds its
 * own, by trial deletion (cycles_find), and freed as its collector would
 * free them, counted in gc.collect()'s result (dead_free); a cycle whose
 * death something can see is made real instead, so that CPython's
 * collector frees it, running finalisers and weakref callbacks as it
 * does for its own cycles. The finder finds blocks by walking their
 * pages (blockmem.c).
 */
#include "compact.h"
#include "Objects/pobject.h"
#include "Objects/ptypeobject.h"
#include "Objects/punicodeobject.h"
#include "segments.h"
#include "Python/frames.h"
#include "Python/frameproxy.h"
#include "blockmem.h"
#include "Python/pyruntime.h"
#include "mechanisms/store_gc.h"
#include "codemanager.h"
#include "eval_hook.h"
#include <sys/mman.h>
#include <dlfcn.h>

static bool heap_ready = false;

/* a real object's head, marked to be freed (as it is aligned) */
#define FREED ((uintptr_t)8)

#if ALL_CHECKS
/* the word every freed block holds in its slots, and its head: untagged,
   and neither a layout nor an object. Checked builds reuse no block: each
   one freed is kept, poisoned, so that a late use is caught, and given
   back to its class when the finder looks at every block or once many
   are kept, its poison checked first (quarantine). Its count word stays
   0, as every freed block's, so the walk of the pages passes over it. */
#define POISON ((uintptr_t)0xDEADDEADDEADDEA0)
static void
quarantine(le_compact_t *c, size_t size, le_block_class_t *k);
static void
quarantine_drain(void);
#endif

/* Arrays of fewer than FREE_WORDS words (list items, set tables and
   id marks) freed, kept for reuse by size, chained through their first
   word, as blocks are: CPython's allocator costs a call and a look-up of
   its state each time. array_take: an array of n words, NULL with a
   MemoryError (or where n is 0); array_give: one of n words freed. */
#define FREE_WORDS 128
static void *free_arrays[FREE_WORDS];

static void *
array_take(size_t n)
{
    void *p;
    if (n < FREE_WORDS && (p = free_arrays[n]) != NULL) {
        free_arrays[n] = *(void **)p;
        return p;
    }
    if (n == 0)
        return NULL;
    p = n <= PY_SSIZE_T_MAX / sizeof(uintptr_t)
            ? PyMem_Malloc(n * sizeof(uintptr_t))
            : NULL;
    if (p == NULL)
        PyErr_NoMemory();
    return p;
}

static void
array_give(void *p, size_t n)
{
    if (p == NULL)
        return;
    if (n < FREE_WORDS) {
        *(void **)p = free_arrays[n];
        free_arrays[n] = p;
    }
    else
        PyMem_Free(p);
}

/* the arrays and blocks kept for reuse given back to the allocator, as
   CPython empties its own free lists at a full collection */
static void
free_lists_release(void)
{
    size_t i;
    for (i = 0; i < FREE_WORDS; i++)
        while (free_arrays[i] != NULL) {
            void *p = free_arrays[i];
            free_arrays[i] = *(void **)p;
            PyMem_Free(p);
        }
#if ALL_CHECKS
    quarantine_drain();
#endif
    le_reserves_release();
}

#define SET_TABLE_WORDS(mask) \
    (((mask) + 1) * (sizeof(le_set_entry_t) / sizeof(uintptr_t)))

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

/*** Counts (compact.h) ***/

DEFINEFN void
Le_INCREF(uintptr_t w)
{
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return;
    LE_VERIFY(le_verify_word(w, "link"));
    c = (le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG);
    c->meta++;
}

DEFINEFN void
Le_DECREF(uintptr_t w)
{
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return;
    LE_VERIFY(le_verify_unlink(w, "unlink"));
    c = (le_compact_t *)(w & ~(uintptr_t)LE_COMPACT_TAG);
    if (--c->meta == 0)
        le_block_dealloc(c);
}

DEFINEFN void
le_compact_word_freed(uintptr_t w)
{
    le_block_dealloc((le_compact_t *)(w - LE_COMPACT_TAG));
}

DEFINEFN void
le_compact_drop(le_compact_t *c)
{
    Le_DECREF((uintptr_t)c | LE_COMPACT_TAG);
}

/*** The storage engine (compact.h:le_storage_t) ***/

/* the kind of word i of run r */
#define RUN_KIND(r, i) ((r)->kinds != NULL ? (r)->kinds[i] : (r)->kind)

/* a list's items: its array, or a repeat's one value */
static inline void
list_items(le_compact_t *c, le_layout_t *l, le_run_t *run)
{
    le_compact_list_t *b = (le_compact_list_t *)c;
    int kind = LE_LIST_KIND(l), repeated = LE_LIST_REPEATED(kind);
    run->kinds = NULL;
    run->stride = 1;
    if (repeated >= 0) {
        run->words = &b->value;
        run->n = b->size > 0;
        run->times = b->size;
        run->kind = repeated;
        return;
    }
    run->words = b->items;
    run->n = b->size;
    run->times = 0;
    run->kind = kind == LE_LIST_EMPTY ? LE_SLOT_UNSET : kind;
}

/* the variable part of block c, of layout l, not made real, as a run:
   a dict's entries' keys and values (0 where deleted); a set of objects'
   keys, every entry's (0 where it is empty or deleted); a set of ints'
   are none */
static inline void
var_run(le_compact_t *c, le_layout_t *l, le_run_t *run)
{
    le_compact_set_t *b = (le_compact_set_t *)c;
    if (l->storage->var == LE_VAR_ITEMS) {
        list_items(c, l, run);
        return;
    }
    if (l->storage->var == LE_VAR_SHARED) {
        run->words = LE_DICT_SHARED(c)->entries;
        run->stride = 1;
        run->kinds = l->rkinds;
        run->n = 2 * LE_DICT_SHARED(c)->used;
        run->times = 0;
        run->kind = LE_SLOT_UNSET;
        return;
    }
    run->kinds = NULL;
    if (l->storage->var == LE_VAR_DICT) {
        run->words = LE_DICT_TABLE(c)->entries;
        run->stride = 1;
        run->n = 2 * LE_DICT_TABLE(c)->nentries;
        run->times = 0;
        run->kind = LE_SLOT_OBJECT;
        return;
    }
    run->stride = 2;
    if (l->storage->var == LE_VAR_TABLE && LE_SET_OBJECTS(l) &&
        b->table != NULL) {
        run->words = &b->table[0].key;
        run->n = (Py_ssize_t)b->mask + 1;
        run->times = 0;
        run->kind = LE_SLOT_OBJECT;
        return;
    }
    run->words = NULL;
    run->n = 0;
    run->times = 0;
    run->kind = LE_SLOT_UNSET;
}

static inline void
list_release(le_compact_t *c, le_layout_t *l)
{
    le_compact_list_t *b = (le_compact_list_t *)c;
    if (LE_LIST_REPEATED(LE_LIST_KIND(l)) < 0)
        array_give(b->items, b->allocated);
    b->items = NULL;
    b->size = b->allocated = 0;
}

/* a cell an id mark held let go of */
static inline void
id_mark_drop(uintptr_t cell)
{
    if (cell != 0)
        Le_DECREF(cell | LE_COMPACT_TAG);
}

/* a set's id marks, n of them, freed, each cell let go of */
static void
ids_give(uintptr_t *ids, size_t n)
{
    size_t i;
    if (ids == NULL)
        return;
    for (i = 0; i < n; i++) id_mark_drop(ids[i]);
    array_give(ids, n);
}

/* the table and id marks of set block c freed, as it is */
static inline void
set_arrays_free(le_compact_t *c)
{
    le_compact_set_t *b = (le_compact_set_t *)c;
    if (b->table != NULL)
        array_give(b->table, SET_TABLE_WORDS(b->mask));
    ids_give(b->ids, b->mask + 1);
    b->table = NULL;
    b->ids = NULL;
    b->used = 0;
    b->mask = 0;
}

static void
dict_table_free(le_dict_table_t *t);
static void
shared_entries_free(le_compact_t *c);

/* the arrays of block c's variable part given back, the block left with
   none */
static inline void
var_release(le_compact_t *c, le_layout_t *l)
{
    if (l->storage->var == LE_VAR_ITEMS)
        list_release(c, l);
    else if (l->storage->var == LE_VAR_TABLE)
        set_arrays_free(c);
    else if (l->storage->var == LE_VAR_DICT) {
        dict_table_free(LE_DICT_TABLE(c));
        c->slots[0] = (uintptr_t)le_dict_empty;
    }
    else if (l->storage->var == LE_VAR_SHARED)
        shared_entries_free(c);
}

/* the parts of block c, of layout l, not made real: its fixed part, then
   its variable part where its type has one; how many runs */
static inline int
block_runs(le_compact_t *c, le_layout_t *l, le_run_t *run)
{
    run[0].words = c->slots;
    run[0].stride = 1;
    run[0].kinds = l->kinds;
    run[0].n = l->nslots;
    run[0].times = 0;
    run[0].kind = LE_SLOT_UNSET;
    if (l->storage->var != LE_VAR_ITEMS)
        return 1;
    var_run(c, l, &run[1]);
    return 2;
}

/* a new reference to what object word w holds: its block counted, or its
   object's */
static inline void
word_ref(uintptr_t w)
{
    if (w & LE_COMPACT_TAG)
        Le_INCREF(w);
    else
        Py_INCREF((PyObject *)w);
}

/* n words of kind 'kind' copied from 'from' to 'to', each taking a
   reference where they are objects' */
static void
words_copy(uintptr_t *to, const uintptr_t *from, Py_ssize_t n, int kind)
{
    Py_ssize_t i;
    if (kind == LE_SLOT_OBJECT)
        for (i = 0; i < n; i++) word_ref(from[i]);
    if (n > 0)
        memcpy(to, from, n * sizeof(uintptr_t));
}

/* what a block laid out by its own code gives (le_block_ops_t.refs) is
   passed on to block_links' 'see' */
static void (*ops_see)(uintptr_t, void *);
static void *ops_arg;

static void
ops_give(PyObject *o)
{
    ops_see((uintptr_t)o, ops_arg);
}

/* each link block c holds, given to 'see': every word of an object
   part, tagged where it is one; inlined so that the finder's own 'see'
   is too */
static inline __attribute__((always_inline)) void
block_links(le_compact_t *c, void (*see)(uintptr_t, void *), void *arg)
{
    le_layout_t *l;
    le_run_t run;
    uint32_t left;
    Py_ssize_t i;
    if (c->head & LE_COMPACT_TAG)
        return;
    l = LAYOUT_OF(c);
    if (l->ops != NULL) {
        ops_see = see;
        ops_arg = arg;
        l->ops->refs(c, ops_give);
        return;
    }
    for (left = l->refs; left != 0; left &= left - 1)
        if (c->slots[__builtin_ctz(left)] != 0)
            see(c->slots[__builtin_ctz(left)], arg);
    if (l->var_refs) {
        var_run(c, l, &run);
        if (run.kinds == NULL) {
            for (i = 0; i < run.n; i++)
                if (run.words[i * run.stride] != 0)
                    see(run.words[i * run.stride], arg);
        }
        else
            for (i = 0; i < run.n; i++)
                if (run.words[i * run.stride] != 0 &&
                    LE_SLOT_HOLDS(run.kinds[i]))
                    see(run.words[i * run.stride], arg);
    }
}

/* what each type's blocks are (le_storage_t), below */
static const le_storage_t instance_storage, tuple_storage, list_storage,
    set_storage, dict_storage, dict_table_storage, dict_shared_storage,
    function_storage, weakref_storage, str_storage;
static const le_block_ops_t str_block_ops;

/*** The cycle finder ***/

/* Head bits the finder sets on the blocks it looks at, while no Python
   runs: one it looks at, and one it found held from outside the cycles */
#define LOOKED ((uintptr_t)1 << 61)
#define HELD ((uintptr_t)1 << 62)

/* The finder looks at every block once the pages of blocks have grown by
   half since it last did, and by this many bytes at least: cycles of
   blocks alone run no finaliser, so only memory needs them found sooner.
   What only a cycle of blocks holds that has a finaliser is a real
   object, whose making counts towards CPython's own collections, after
   which the finder looks at the blocks made since it last looked
   (cycle_clock), and at every block after a full one. */
#define GROWN_MIN ((size_t)1 << 18)
/* where the pages' bytes have grown enough (heap_bytes) */
static size_t grown_at = GROWN_MIN;
#if ALL_CHECKS
/* the bytes of the blocks checked builds keep from reuse (quarantine),
   which a release build would have reused */
static size_t quarantined_bytes = 0;
#define heap_bytes() (le_block_bytes - quarantined_bytes)
#else
#define heap_bytes() le_block_bytes
#endif

static bool finding = false;      /* in cycles_find */
static bool cycles_asked = false; /* cycles_pending is queued */
static bool whole_asked = false;  /* and is to look at every block */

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

/* Dead blocks freed directly. A dead cycle of blocks whose death nothing
   can see is freed as CPython's collector frees its own (delete_garbage):
   each block in turn, unless freed already, held while what it holds is
   let go of (tp_clear), then dropped, so the rest go as their deallocs
   take them (le_block_dealloc). It is counted as the objects CPython's
   collector would count, had it been made real. Every dead block linked to
   one whose death can be seen is made real instead, with the cycle it is
   in, so that CPython's collector frees them, as before. */

/* a dead block: its group (dead blocks linked either way are one: the
   root's), its count while the finder keeps its place in 'meta', and
   whether its group is made real, or has a finaliser run first
   (final_groups) */
typedef struct {
    size_t up;
    uintptr_t meta;
    bool real, final;
} dead_t;

static size_t
dead_root(dead_t *dead, size_t i)
{
    while (dead[i].up != i) {
        dead[i].up = dead[dead[i].up].up;
        i = dead[i].up;
    }
    return i;
}

typedef struct {
    dead_t *dead;
    size_t at;
} dead_walk_t;

/* the dead block of word w, where it is one, joined to the group of the
   dead block the walk is at */
static void
dead_join(uintptr_t w, void *arg)
{
    dead_walk_t *walk = arg;
    le_compact_t *c;
    size_t a, b;
    if (!(w & LE_COMPACT_TAG))
        return;
    c = (le_compact_t *)(w - LE_COMPACT_TAG);
    if ((c->head & (LE_COMPACT_TAG | LOOKED)) != LOOKED)
        return;
    a = dead_root(walk->dead, walk->at);
    b = dead_root(walk->dead, (size_t)c->meta);
    walk->dead[b].up = a;
}

/* a dead block's reference to real object word w taken off its count
   ('by' -1), or put back (+1); immortal objects' counts too, which only
   comes back to what it was */
static void
real_count_by(uintptr_t w, void *by)
{
    if (w != 0 && !(w & LE_COMPACT_TAG))
        ((PyObject *)w)->ob_refcnt += (Py_ssize_t)(intptr_t)by;
}

/* whether real object o's death can be seen, or counted by CPython's
   collector: one it can track, a finaliser, or weak references */
static bool
real_death_seen(PyObject *o)
{
    PyTypeObject *tp = Py_TYPE(o);
    return PyObject_IS_GC(o) || tp->tp_finalize != NULL ||
           tp->tp_del != NULL ||
           (tp->tp_weaklistoffset > 0 &&
            *(PyObject **)((char *)o + tp->tp_weaklistoffset) != NULL);
}

/* real object word w, at count zero once the dead let go of it, whose
   death can be seen: the dead block's group made real */
static void
real_dies_seen(uintptr_t w, void *arg)
{
    dead_walk_t *walk = arg;
    PyObject *o = (PyObject *)w;
    if (w != 0 && !(w & LE_COMPACT_TAG) && o->ob_refcnt == 0 &&
        real_death_seen(o))
        walk->dead[walk->at].real = true;
}

static inline bool
weak_listed(le_compact_t *c);

/* whether dead block c's own death can be seen, other than by its class's
   finaliser: it is laid out by its own code (a generator's record), or it
   has compact weakrefs, which CPython's collector clears */
static bool
block_death_seen(le_compact_t *c)
{
    le_layout_t *l = LAYOUT_OF(c);
    return l->ops != NULL || weak_listed(c);
}

/* whether a dict CPython makes is tracked only once it holds a value the
   collector may track (dictobject.c:MAINTAIN_TRACKING), found at start-up */
static bool dicts_tracked_by_value = false;

/* the type of the real object word w is, or will be once its block is
   made real */
static PyTypeObject *
word_type(uintptr_t w)
{
    le_compact_t *b;
    if (!(w & LE_COMPACT_TAG))
        return Py_TYPE((PyObject *)w);
    b = (le_compact_t *)(w - LE_COMPACT_TAG);
    if (b->head & LE_COMPACT_TAG)
        return Py_TYPE((PyObject *)LE_COMPACT_POINTER(b->head));
    return LAYOUT_OF(b)->tp;
}

/* whether tuple block c, of layout l, made real now would be tracked:
   always, unless CPython leaves a tuple of no item it tracks untracked as
   it builds it (tuple_done) */
static bool
tuple_tracked(le_compact_t *c, le_layout_t *l)
{
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
    uint32_t left;
    for (left = l->refs; left != 0; left &= left - 1) {
        uintptr_t w = c->slots[__builtin_ctz(left)];
        if (w != 0 && PyType_IS_GC(word_type(w)))
            return true;
    }
    return false;
#else
    (void)c;
    (void)l;
    return true;
#endif
}

/* whether the value of object word w, made real, may be tracked, as
   CPython's _PyObject_GC_MAY_BE_TRACKED says */
static bool
word_may_track(uintptr_t w)
{
    le_compact_t *b;
    PyObject *o;
    if (w == 0)
        return false;
    if (w & LE_COMPACT_TAG) {
        b = (le_compact_t *)(w - LE_COMPACT_TAG);
        if (!(b->head & LE_COMPACT_TAG))
            return LAYOUT_OF(b)->storage == &tuple_storage
                       ? tuple_tracked(b, LAYOUT_OF(b))
                       : PyType_IS_GC(LAYOUT_OF(b)->tp);
        o = (PyObject *)LE_COMPACT_POINTER(b->head);
    }
    else
        o = (PyObject *)w;
    return PyObject_IS_GC(o) &&
           (!PyTuple_CheckExact(o) || LE_GC_IS_TRACKED(o));
}

/* whether a dict made of block c's fixed part, of layout l, from slot
   'first' on, would be tracked */
static bool
dict_tracked(le_compact_t *c, le_layout_t *l, int first)
{
    uint32_t left;
    if (!dicts_tracked_by_value)
        return true;
    for (left = l->refs & ~(((uint32_t)1 << first) - 1); left != 0;
         left &= left - 1)
        if (word_may_track(c->slots[__builtin_ctz(left)]))
            return true;
    return false;
}

/* whether table dict c's real dict would be tracked */
static bool
dict_table_tracked(le_compact_t *c)
{
    le_dict_table_t *t = LE_DICT_TABLE(c);
    Py_ssize_t i;
    if (!dicts_tracked_by_value)
        return true;
    for (i = 0; i < 2 * t->nentries; i++)
        if (t->entries[i] != 0 && word_may_track(t->entries[i]))
            return true;
    return false;
}

static bool
dict_shared_tracked(le_compact_t *c);

/* whether a block of layout l has a finaliser to run as it dies: only
   classes with no tp_del have blocks (pobject.c:PsycoInstance_TemplateOk) */
#define BLOCK_FINALISES(l) ((l)->closes && (l)->tp->tp_finalize != NULL)

/* how many objects CPython's collector would count for dead block c had
   it been made real: those of its real objects it tracks, as made now (an
   instance's dict is made at its first attribute) */
static inline __attribute__((always_inline)) Py_ssize_t
dead_counted(le_compact_t *c)
{
    le_layout_t *l = LAYOUT_OF(c);
    const le_storage_t *st = l->storage;
    if (st == &tuple_storage)
        return tuple_tracked(c, l);
    if (st == &dict_storage)
        return dict_tracked(c, l, 0);
    if (st == &dict_table_storage)
        return dict_table_tracked(c);
    if (st == &dict_shared_storage)
        return dict_shared_tracked(c);
    if (st == &instance_storage) {
        /* members __slots__ gave it come first, and are no dict's */
        int s, first;
        if (l->nset == 0 || !le_instance_fills_dict(l->tp))
            return PyType_IS_GC(l->tp);
        first = le_instance_members(l->tp);
        for (s = first; s < l->nslots && !LE_SLOT_SET(l, s); s++);
        return PyType_IS_GC(l->tp) +
               (s < l->nslots && dict_tracked(c, l, first));
    }
    return 1;
}

/* how many objects the finder freed directly have counted, for
   gc.collect() */
static Py_ssize_t freed_counted = 0;
/* the finder runs for a lister: dead blocks are made real, as CPython
   lists its garbage until a collection frees it */
static bool listing = false;

/* what dead block c held, object word w, let go of */
static inline void
dead_drop(uintptr_t w)
{
    if (w & LE_COMPACT_TAG)
        Le_DECREF(w);
    else
        Py_DECREF((PyObject *)w);
}

/* Dead block c, held, let go of what it holds, as CPython's collector
   clears an object (tp_clear): each part zeroed, then let go of, in the
   order its dealloc goes. CPython's tuples have no clear: one goes as what
   holds it lets go, unless 'tuples'. */
static void
weakref_unlink(le_compact_t *w);

static inline __attribute__((always_inline)) void
dead_clear_all(le_compact_t *c, bool tuples)
{
    le_layout_t *l = LAYOUT_OF(c);
    uint32_t left = l->refs;
    le_run_t run;
    Py_ssize_t i;
    if (l->storage == &tuple_storage && !tuples)
        return;
    if (l->storage == &weakref_storage)
        weakref_unlink(c);
    while (left != 0) {
        int s = l->storage->backwards ? 31 - __builtin_clz(left)
                                      : __builtin_ctz(left);
        uintptr_t w = c->slots[s];
        left &= ~((uint32_t)1 << s);
        c->slots[s] = 0;
        if (w != 0)
            dead_drop(w);
    }
    if (!l->var_refs)
        return;
    var_run(c, l, &run);
    for (i = 0; i < run.n; i++) {
        Py_ssize_t k =
            (l->storage->backwards ? run.n - 1 - i : i) * run.stride;
        uintptr_t w = run.words[k];
        if (run.kinds != NULL && !LE_SLOT_HOLDS(run.kinds[k / run.stride]))
            continue;
        run.words[k] = 0;
        if (w != 0)
            dead_drop(w);
    }
}

static void
dead_clear(le_compact_t *c)
{
    dead_clear_all(c, false);
}

static void
free_holding(le_compact_t *c, bool finalised);
static inline void
block_release(le_compact_t *c, le_layout_t *l);

/* dead block c, of a group no finaliser sees die, let go of by dead_free,
   which held it: freed where that was its last reference, as
   le_block_dealloc frees, with no finaliser to look for */
static inline void
dead_drop_last(le_compact_t *c)
{
    le_layout_t *l;
    if (--c->meta != 0)
        return;
    l = LAYOUT_OF(c);
    if (l->raw == 0 || weak_listed(c))
        free_holding(c, true);
    else {
        LE_VERIFY(le_verify_free(c, "free"));
        block_release(c, l);
    }
}

/* The n dead blocks 'dead' found: those whose death nothing can see freed
   directly, and counted (freed_counted); the rest left at the front of
   'dead', to be made real; how many those are. In 'finals', with room for
   n, the *nfinal blocks of groups whose deaths only their classes'
   finalisers see, to have them run (final_groups). Runs no Python: only real
   objects whose deaths can't be seen are let go of. Where there is no memory
   to tell, every one is left to be made real. */
static size_t
dead_free(le_compact_t **dead, size_t n, le_compact_t **finals, size_t *nfinal)
{
    dead_t *d;
    dead_walk_t walk;
    size_t i, nreal = 0;
    *nfinal = 0;
    if (n == 0 || listing || le_gc_seen() ||
        (d = malloc(n * sizeof(*d))) == NULL)
        return n;
    walk.dead = d;
    for (i = 0; i < n; i++) {
        d[i].up = i;
        d[i].meta = dead[i]->meta;
        d[i].real = block_death_seen(dead[i]);
        d[i].final = BLOCK_FINALISES(LAYOUT_OF(dead[i]));
        dead[i]->meta = i;
        dead[i]->head |= LOOKED;
    }
    for (walk.at = 0; walk.at < n; walk.at++)
        block_links(dead[walk.at], dead_join, &walk);
    for (i = 0; i < n; i++) block_links(dead[i], real_count_by, (void *)-1L);
    for (walk.at = 0; walk.at < n; walk.at++)
        block_links(dead[walk.at], real_dies_seen, &walk);
    for (i = 0; i < n; i++) block_links(dead[i], real_count_by, (void *)1L);
    for (i = 0; i < n; i++) {
        dead[i]->meta = d[i].meta;
        dead[i]->head &= ~LOOKED;
        if (d[i].real || d[i].final) {
            size_t r = dead_root(d, i);
            d[r].real |= d[i].real;
            d[r].final |= d[i].final;
        }
    }
    for (i = 0; i < n; i++) {
        size_t r = dead_root(d, i);
        d[i].real = d[r].real;
        d[i].final = !d[i].real && d[r].final;
        if (!d[i].real && !d[i].final)
            freed_counted += dead_counted(dead[i]);
    }
    /* no page is given back meanwhile: a block freed as another let go
       of it is at count 0 */
    for (i = 0; i < n; i++) {
        le_compact_t *c = dead[i];
        if (d[i].real || d[i].final || c->meta == 0)
            continue;
        c->meta++;
        dead_clear(c);
        dead_drop_last(c);
    }
    for (i = 0; i < n; i++)
        if (d[i].real)
            dead[nreal++] = dead[i];
        else if (d[i].final)
            finals[(*nfinal)++] = dead[i];
        else
            LE_VERIFY(dead[i]->meta == 0
                          ? (void)0
                          : Py_FatalError("lejit: a dead block not freed"));
    free(d);
    return nreal;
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
    if (le_pending_call_add(cycles_pending, NULL) == 0)
        cycles_asked = true;
    else
        PyErr_Clear();
    PyErr_Restore(t, v, tb);
}

/* the blocks the finder looks at: those not made real */
typedef struct {
    le_compact_t **at;
    size_t n, room;
    bool failed; /* out of memory */
} found_t;

static void
found_add(le_compact_t *c, void *arg)
{
    found_t *f = arg;
    if ((c->head & LE_COMPACT_TAG) || f->failed)
        return;
    if (f->n == f->room) {
        size_t more = f->room * 2 + 1024;
        le_compact_t **at = realloc(f->at, more * sizeof(*at));
        if (at == NULL) {
            f->failed = true;
            return;
        }
        f->at = at;
        f->room = more;
    }
    f->at[f->n++] = c;
}

static void
final_groups(le_compact_t **finals, size_t n);

/* Trial deletion, as CPython's collector does it (Neil Schemenauer's and
   Tim Peters's), over the blocks made since it last looked, as far as
   the pages tell (blockmem.h:le_blocks_visit), or over every block
   ('whole'). A block whose count the links from the blocks looked at
   don't explain is held from outside them: by compiled code, C, or an
   older block. It is held, with every block it reaches, and so is every
   block a compiled frame of this thread holds, as the frame may not count
   it. The rest are cycles of blocks nothing else holds, and what only they
   hold: freed directly where nothing can see their deaths (dead_free),
   else each is made real, then its own reference to its real object let
   go, so that only the real objects hold each other, as the garbage
   CPython's collector finds, which frees them, counting them in
   gc.collect()'s result. */
static void
cycles_find(bool whole)
{
    le_compact_t **looked;
    uintptr_t *counts;
    found_t found = {NULL, 0, 0, false};
    held_t held;
    size_t n, i, ngarbage = 0, nfinal;
    if (!heap_ready || finding)
        return;
    finding = true;
    le_signals_onstack();
    le_blocks_visit(!whole, found_add, &found);
    n = found.n;
    /* out of memory: nothing found this time */
    looked = n > 0 && !found.failed
                 ? realloc(found.at, 3 * n * sizeof(*looked))
                 : NULL;
    if (looked == NULL)
        free(found.at);
    else {
        held.stack = looked + n;
        held.n = 0;
        counts = (uintptr_t *)(looked + 2 * n);
        for (i = 0; i < n; i++) {
            looked[i]->head |= LOOKED;
            counts[i] = looked[i]->meta;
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
        for (i = 0; i < n; i++) looked[i]->meta = counts[i];
        for (i = 0; i < n; i++) {
            le_compact_t *c = looked[i];
            if (!(c->head & HELD))
                looked[ngarbage++] = c;
            c->head &= ~(LOOKED | HELD);
        }
        ngarbage = dead_free(looked, ngarbage, held.stack, &nfinal);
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
        final_groups(held.stack, nfinal);
        free(looked);
    }
#if ALL_CHECKS
    /* the pages settled see every freed block on its free list */
    if (whole)
        quarantine_drain();
#endif
    le_blocks_looked(whole);
    if (whole)
        grown_at =
            heap_bytes() +
            (heap_bytes() / 2 > GROWN_MIN ? heap_bytes() / 2 : GROWN_MIN);
    finding = false;
}

/* The clock is a tracked object kept in CPython's youngest generation, so
   that each of CPython's collections looks at it, and asks the finder to
   run after it (cycles_pending), at the next eval breaker check: a
   collection may run inside any allocation, where compiled frames have no
   map. After a full collection the free lists are emptied there too, as
   CPython empties its own. */
static PyObject *cycle_clock = NULL;
static bool release_asked = false;
/* a lister runs, which has looked at every block first (before_lister) */
static bool lister_looked = false;

static int
clock_traverse(PyObject *self, visitproc visit, void *arg)
{
    (void)self;
    (void)visit;
    (void)arg;
    if (le_is_finalizing())
        return 0;
    if (le_gc_collecting_all())
        release_asked = true;
    cycles_ask(release_asked && !lister_looked);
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
    le_proxy_sweep();
    cycles_find(whole);
    if (whole)
        le_classes_let_go();
    if (release_asked) {
        release_asked = false;
        free_lists_release();
    }
    clock_young();
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return 0;
}

/*** Hooks into gc ***/

/* gc.collect(), gc.get_objects(), gc.get_referrers() and gc.get_referents()
   run the cycle finder over every block first, so that dead cycles of
   blocks are freed, or listed, as their real objects are in CPython:
   gc.collect()
   counts what the finder freed directly with what it frees itself, as
   gc.get_stats() does, and for the listers dead blocks are made real. The
   listers first make real the live blocks that compiled frames hold
   (before_lister). gc.collect() of every generation first frees the code that
   holds the last references to what died
   (codemanager.h:le_collect_at_gc_collect). They are wrapped once the program
   has imported gc, as any program calling them has: importing it here would
   run importlib's Python code, which LeJIT compiles, in every program.
 */
static const char *const gc_listers[] = {
    "collect", "get_objects", "get_referrers", "get_referents", "get_stats"};
#define NLISTERS 5
#define LISTER_COLLECT 0
#define LISTER_STATS 4
/* what the finder freed directly inside gc.collect() of each generation
   counted, which gc.get_stats() adds to CPython's own */
static Py_ssize_t freed_stats[3];
static PyMethodDef lister_defs[NLISTERS];
/* gc's own, held for good; each wrapper's self is gc, as theirs is */
static PyObject *lister_originals[NLISTERS];
static bool hooks_in = false, hooks_asked = false;

/* Before the functions that list objects (not gc.collect()), the compact
   instances that compiled frames hold across the calls they are in are
   made real, so that they are listed, and the real objects they refer to
   have them as referrers, as in CPython. No collection starts while blocks
   are made real here: one would free garbage that was real already, before
   the lister runs, so gc.collect() would count less than CPython's, and
   gc.get_objects() would not list it. Where an allocation can start one,
   the collector's own flag says one runs meanwhile; gc.disable() would
   show in gc.isenabled(). */
static void
before_lister(int which, bool collect_all)
{
#if LE_GC_IN_ALLOCATION
    int *collecting = le_gc_collecting(), was = *collecting;
    *collecting = 1;
#endif
    if (collect_all)
        le_collect_at_gc_collect(true);
    le_proxy_sweep();
    if (which != LISTER_COLLECT)
        psyco_frames_compact_real();
    listing = which != LISTER_COLLECT;
    le_compact_collect();
    listing = false;
#if LE_GC_IN_ALLOCATION
    *collecting = was;
#endif
}

/* the generation gc.collect() is given as 'generation' (NULL if not
   given): 2 by default, -1 where it isn't one */
static long
collect_generation(PyObject *generation)
{
    long g = 2;
    if (generation != NULL) {
        g = PyLong_Check(generation) ? PyLong_AsLong(generation) : -1;
        if (g == -1 && PyErr_Occurred())
            PyErr_Clear();
    }
    return g >= 0 && g <= 2 ? g : -1;
}

/* before lister 'which' runs, given 'generation': what to tell
   lister_after, the generation gc.collect() collects */
static long
lister_before(int which, PyObject *generation)
{
    long g;
    if (which == LISTER_STATS)
        return -1;
    g = which == LISTER_COLLECT ? collect_generation(generation) : -1;
    freed_counted = 0;
    before_lister(which, g == 2);
    lister_looked = true;
    return g;
}

/* r, what lister 'which' returned, with what the finder freed directly
   added: to gc.collect()'s count and the stats of the generation g it
   collected, and to each generation's in gc.get_stats() */
static PyObject *
lister_after(int which, long g, PyObject *r)
{
    Py_ssize_t i;
    if (which != LISTER_STATS)
        lister_looked = false;
    if (which == LISTER_COLLECT && g == 2)
        le_collect_at_gc_collect(false);
    if (r == NULL)
        return NULL;
    if (which == LISTER_COLLECT && g >= 0 && freed_counted > 0) {
        Py_ssize_t n = PyLong_Check(r) ? PyLong_AsSsize_t(r) : -1;
        freed_stats[g] += freed_counted;
        if (n >= 0)
            Py_SETREF(r, PyLong_FromSsize_t(n + freed_counted));
        PyErr_Clear();
    }
    if (which == LISTER_STATS && PyList_Check(r))
        for (i = 0; i < PyList_GET_SIZE(r) && i < 3; i++) {
            PyObject *stats = PyList_GET_ITEM(r, i), *collected, *sum;
            if (freed_stats[i] == 0 || !PyDict_Check(stats) ||
                (collected = le_dict_item(stats, "collected")) == NULL ||
                !PyLong_Check(collected))
                continue;
            sum = PyLong_FromSsize_t(PyLong_AsSsize_t(collected) +
                                     freed_stats[i]);
            if (sum == NULL ||
                PyDict_SetItemString(stats, "collected", sum) < 0)
                Py_CLEAR(r);
            Py_XDECREF(sum);
            if (r == NULL)
                return NULL;
        }
    return r;
}

/* called as the original is, so that it sees its own arguments: it skips
   them, which a tuple made here would not be */
static PyObject *
lister_call(int which, PyObject *args, PyObject *kwargs)
{
    PyObject *generation = NULL;
    long g;
    if (PyTuple_GET_SIZE(args) > 0)
        generation = PyTuple_GET_ITEM(args, 0);
    else if (kwargs != NULL)
        generation = PyDict_GetItemString(kwargs, "generation");
    g = lister_before(which, generation);
    return lister_after(which, g,
                        PyObject_Call(lister_originals[which], args, kwargs));
}

static PyObject *
collect_call(PyObject *gc, PyObject *args, PyObject *kwargs)
{
    return lister_call(0, args, kwargs);
}

static PyObject *
get_objects_call(PyObject *gc, PyObject *args, PyObject *kwargs)
{
    return lister_call(1, args, kwargs);
}

static PyObject *
get_referrers_call(PyObject *gc, PyObject *args, PyObject *kwargs)
{
    return lister_call(2, args, kwargs);
}

static PyObject *
get_referents_call(PyObject *gc, PyObject *args, PyObject *kwargs)
{
    return lister_call(3, args, kwargs);
}

static PyObject *
get_stats_call(PyObject *gc, PyObject *args, PyObject *kwargs)
{
    return lister_call(4, args, kwargs);
}

typedef PyObject *(*lister_call_fn)(PyObject *, PyObject *, PyObject *);
static const lister_call_fn lister_calls[NLISTERS] = {
    collect_call, get_objects_call, get_referrers_call, get_referents_call,
    get_stats_call};

#if LE_HAS_VECTORCALL
static PyObject *
lister_fastcall(int which, PyObject *const *args, Py_ssize_t nargs,
                PyObject *kwnames)
{
    PyObject *generation = NULL;
    Py_ssize_t i;
    long g;
    if (nargs > 0)
        generation = args[0];
    else if (kwnames != NULL)
        for (i = 0; i < PyTuple_GET_SIZE(kwnames); i++)
            if (PyUnicode_CompareWithASCIIString(PyTuple_GET_ITEM(kwnames, i),
                                                 "generation") == 0)
                generation = args[nargs + i];
    g = lister_before(which, generation);
    return lister_after(
        which, g,
        PyObject_Vectorcall(lister_originals[which], args, nargs, kwnames));
}

static PyObject *
collect_fastcall(PyObject *gc, PyObject *const *args, Py_ssize_t nargs,
                 PyObject *kwnames)
{
    return lister_fastcall(0, args, nargs, kwnames);
}

static PyObject *
get_objects_fastcall(PyObject *gc, PyObject *const *args, Py_ssize_t nargs,
                     PyObject *kwnames)
{
    return lister_fastcall(1, args, nargs, kwnames);
}

static PyObject *
get_referrers_fastcall(PyObject *gc, PyObject *const *args, Py_ssize_t nargs,
                       PyObject *kwnames)
{
    return lister_fastcall(2, args, nargs, kwnames);
}

static PyObject *
get_referents_fastcall(PyObject *gc, PyObject *const *args, Py_ssize_t nargs,
                       PyObject *kwnames)
{
    return lister_fastcall(3, args, nargs, kwnames);
}

static PyObject *
get_stats_fastcall(PyObject *gc, PyObject *const *args, Py_ssize_t nargs,
                   PyObject *kwnames)
{
    return lister_fastcall(4, args, nargs, kwnames);
}

typedef PyObject *(*lister_fastcall_fn)(PyObject *, PyObject *const *,
                                        Py_ssize_t, PyObject *);
static const lister_fastcall_fn lister_fastcalls[NLISTERS] = {
    collect_fastcall, get_objects_fastcall, get_referrers_fastcall,
    get_referents_fastcall, get_stats_fastcall};
#endif

static int
hooks_pending(void *unused)
{
    PyObject *gc = NULL, *name;
    int i;
    hooks_asked = false;
    if (le_is_finalizing())
        return 0;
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
        /* wrapped already, at an earlier try that stopped part way */
        if (((PyCFunctionObject *)original)->m_ml == &lister_defs[i]) {
            Py_DECREF(original);
            continue;
        }
        Py_XSETREF(lister_originals[i], original);
        lister_defs[i].ml_name = gc_listers[i];
        lister_defs[i].ml_meth = (PyCFunction)(void (*)(void))lister_calls[i];
        lister_defs[i].ml_flags = METH_VARARGS | METH_KEYWORDS;
#if LE_HAS_VECTORCALL
        if (((PyCFunctionObject *)original)->m_ml->ml_flags & METH_FASTCALL) {
            lister_defs[i].ml_meth =
                (PyCFunction)(void (*)(void))lister_fastcalls[i];
            lister_defs[i].ml_flags = METH_FASTCALL | METH_KEYWORDS;
        }
#endif
        lister_defs[i].ml_doc = ((PyCFunctionObject *)original)->m_ml->ml_doc;
        wrapper = PyCFunction_NewEx(&lister_defs[i], gc, name);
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

static size_t
block_size(le_layout_t *l)
{
    return 3 + (size_t)l->nslots;
}

/* at the first block made: the finder's clock started */
static void
heap_init(void)
{
    heap_ready = true;
    cycles_ask(false);
}

/* a dict's layout has keys where shaped, none in the table form */
static const le_storage_t *
storage_of(PyTypeObject *tp, PyObject *keys)
{
    if (tp == &PyTuple_Type)
        return &tuple_storage;
    if (tp == &PyList_Type)
        return &list_storage;
    if (tp == &PySet_Type || tp == &PyFrozenSet_Type)
        return &set_storage;
    if (tp == &PyDict_Type)
        return keys != NULL ? &dict_storage : &dict_table_storage;
    if (tp == &PyFunction_Type)
        return &function_storage;
    if (tp == &_PyWeakref_RefType)
        return &weakref_storage;
    if (tp == &PyUnicode_Type)
        return &str_storage;
    return &instance_storage;
}

static le_layout_t **layouts = NULL;
static size_t nlayouts = 0;
/* Where layouts are made: memory mapped below 2 GB, a chunk of pages at a
   time, no layout across two pages. Code, snapshots and return shapes may
   still compare with the address of a dead layout (le_class_dies), so no
   address is ever used again: a dead layout is all 0, and once every one of
   a page is dead the page's memory goes back to the system, reading as 0
   from then on. */
#define LAYOUT_CHUNK (64 * 1024)
#define LAYOUT_PAGE 4096
#define LAYOUT_SIZE ((sizeof(le_layout_t) + 15) & ~(size_t)15)
#define PAGE_LAYOUTS ((LAYOUT_PAGE - sizeof(size_t)) / LAYOUT_SIZE)
/* how many layouts of the page of layout l are dead: the page's last word */
#define PAGE_DEAD(l) \
    ((size_t *)(((uintptr_t)(l) | (LAYOUT_PAGE - 1)) + 1 - sizeof(size_t)))
static char *layout_next = NULL, *layout_end = NULL;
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
        layout_end = layout_next + LAYOUT_CHUNK;
    }
    l = (le_layout_t *)layout_next;
    layout_next += LAYOUT_SIZE;
    if ((uintptr_t)layout_next % LAYOUT_PAGE == PAGE_LAYOUTS * LAYOUT_SIZE)
        layout_next += LAYOUT_PAGE - PAGE_LAYOUTS * LAYOUT_SIZE;
    return l;
}

/* the memory of layout l, whose class is dead, given up */
static void
layout_dead(le_layout_t *l)
{
    memset(l, 0, sizeof(*l));
    if (++*PAGE_DEAD(l) == PAGE_LAYOUTS)
        (void)madvise((void *)((uintptr_t)l & ~(uintptr_t)(LAYOUT_PAGE - 1)),
                      LAYOUT_PAGE, MADV_DONTNEED);
}

/* A class's formats (compact.h:le_layout_t): of an instance's class, or of
   a compact dict's keys; 'widened' counts the times one widened from a
   set format, 'bailed' is set past LE_WIDENINGS_MAX. Kept, as layouts are,
   until the class dies (le_class_dies). 'held': the class is
   (le_class_hold); 'blocks': a block of it was found
   (le_classes_let_go). */
typedef struct le_formats_s {
    PyTypeObject *tp;
    PyObject *keys;
    unsigned char formats[LE_LAYOUT_SLOTS_MAX];
    int widened;
    bool bailed;
    bool held, blocks;
} le_formats_t;
static le_formats_t **classes = NULL;
static size_t nclasses = 0, nheld = 0;

/* whether tp's layouts have a class: not tuples, lists and sets (a
   tuple never changes, and lists and sets widen their own items) */
static bool
has_formats(PyTypeObject *tp)
{
    return tp != &PyTuple_Type && tp != &PyList_Type && tp != &PySet_Type &&
           tp != &PyFrozenSet_Type && tp != &PyFunction_Type &&
           tp != &_PyWeakref_RefType && tp != &PyUnicode_Type;
}

/* the class of layouts of tp and keys, made where 'make'; NULL where
   there is none, or with no memory to make it */
static le_formats_t *
formats_of(PyTypeObject *tp, PyObject *keys, bool make)
{
    size_t i;
    le_formats_t *k, **more;
    for (i = 0; i < nclasses; i++)
        if (classes[i]->tp == tp && classes[i]->keys == keys)
            return classes[i];
    if (!make)
        return NULL;
    more = realloc(classes, (nclasses + 1) * sizeof(*classes));
    k = malloc(sizeof(*k));
    if (more == NULL || k == NULL) {
        free(k);
        if (more != NULL)
            classes = more;
        return NULL;
    }
    classes = more;
    k->tp = tp;
    k->keys = keys;
    memset(k->formats, LE_SLOT_UNSET, sizeof(k->formats));
    k->widened = 0;
    k->bailed = k->held = k->blocks = false;
    classes[nclasses++] = k;
    return k;
}

DEFINEFN void
le_class_hold(PyTypeObject *tp)
{
    le_formats_t *k;
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        (k = formats_of(tp, NULL, false)) == NULL)
        return;
    k->blocks = true; /* Python run by le_classes_let_go may have made one */
    if (k->held)
        return;
    Py_INCREF(tp);
    k->held = true;
    nheld++;
}

static void
class_has_block(le_compact_t *c, void *unused)
{
    le_formats_t *k = c->head & LE_COMPACT_TAG ? NULL : LAYOUT_OF(c)->formats;
    (void)unused;
    if (k != NULL)
        k->blocks = true;
}

DEFINEFN void
le_classes_let_go(void)
{
    size_t i;
    if (nheld == 0)
        return;
    for (i = 0; i < nclasses; i++) classes[i]->blocks = false;
    le_blocks_visit(false, class_has_block, NULL);
    /* from the last: a class that dies leaves the table */
    for (i = nclasses; i-- > 0;)
        if (i < nclasses && classes[i]->held && !classes[i]->blocks) {
            classes[i]->held = false;
            nheld--;
            Py_DECREF(classes[i]->tp);
        }
}

DEFINEFN void
le_class_dies(PyTypeObject *tp)
{
    le_formats_t *k = formats_of(tp, NULL, false);
    size_t i, n = 0;
    if (k == NULL)
        return;
    extra_assert(!k->held);
    for (i = 0; i < nlayouts; i++)
        if (layouts[i]->formats == k)
            layout_dead(layouts[i]);
        else
            layouts[n++] = layouts[i];
    nlayouts = n;
    for (i = 0; classes[i] != k; i++);
    classes[i] = classes[--nclasses];
    free(k);
}

/* whether layout l has a set slot of a format narrower than its class's,
   or an unset one its class has maybe unset */
static bool
layout_behind(le_layout_t *l)
{
    Py_ssize_t s;
    if (l->formats == NULL)
        return false;
    for (s = 0; s < l->nslots; s++) {
        int format = l->formats->formats[s];
        if (l->kinds[s] != format &&
            (LE_SLOT_SET(l, s) || format == LE_SLOT_MAYBE_UNSET))
            return true;
    }
    return false;
}

/* format f once class k has bailed: any object, where it is set */
static int
format_bailed(int f)
{
    return f == LE_SLOT_UNSET || f == LE_SLOT_MAYBE_UNSET ? f : LE_SLOT_OBJECT;
}

/* class k's formats widened to hold 'kinds' (n of them): each layout of k
   that is behind it then is deprecated. Past LE_WIDENINGS_MAX widenings
   of set formats every set format is any object, and stays so. */
static void
formats_widen(le_formats_t *k, Py_ssize_t n, const unsigned char *kinds)
{
    Py_ssize_t s;
    size_t i;
    bool widened = false;
    for (s = 0; s < n; s++) {
        int was = k->formats[s];
        int now = le_format_join(was, kinds[s]);
        if (k->bailed)
            now = format_bailed(now);
        if (now == was)
            continue;
        k->formats[s] = (unsigned char)now;
        if (was != LE_SLOT_UNSET)
            k->widened++;
        widened |= was != LE_SLOT_UNSET || now == LE_SLOT_MAYBE_UNSET;
    }
    if (!widened)
        return;
    if (k->widened > LE_WIDENINGS_MAX && !k->bailed) {
        k->bailed = true;
        for (s = 0; s < LE_LAYOUT_SLOTS_MAX; s++)
            k->formats[s] = (unsigned char)format_bailed(k->formats[s]);
    }
    for (i = 0; i < nlayouts; i++)
        if (layouts[i]->formats == k && !layouts[i]->deprecated)
            layouts[i]->deprecated = layout_behind(layouts[i]);
}

DEFINEFN int
le_class_format(PyTypeObject *tp, PyObject *keys, Py_ssize_t s)
{
    le_formats_t *k = formats_of(tp, keys, false);
    if (k == NULL || !has_formats(tp))
        return LE_SLOT_UNSET;
    if (k->bailed && k->formats[s] != LE_SLOT_MAYBE_UNSET)
        return LE_SLOT_OBJECT;
    return k->formats[s];
}

static void
layout_reserves(le_layout_t *l);

/* 'kinds' and *order (nslots slots) with each unset slot class k has maybe
   unset made maybe unset, last in the order where it isn't slot order */
static void
maybe_unset_fill(le_formats_t *k, Py_ssize_t nslots, unsigned char *kinds,
                 uintptr_t *order)
{
    Py_ssize_t s, n = 0;
    for (s = 0; s < nslots; s++) n += kinds[s] != LE_SLOT_UNSET;
    for (s = 0; s < nslots; s++) {
        if (kinds[s] != LE_SLOT_UNSET || k->formats[s] != LE_SLOT_MAYBE_UNSET)
            continue;
        kinds[s] = LE_SLOT_MAYBE_UNSET;
        if (*order != 0)
            *order |= (uintptr_t)s << (4 * n);
        n++;
    }
}

static le_layout_t *
layout_of(PyTypeObject *tp, Py_ssize_t nslots, uintptr_t order,
          const unsigned char *kinds, PyObject *keys)
{
    size_t i;
    Py_ssize_t s;
    le_layout_t *l, **more;
    le_formats_t *k = NULL;
    /* members keep no order */
    if (keys == NULL && storage_of(tp, NULL) == &instance_storage &&
        (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) && le_instance_in_members(tp))
        order = 0;
    if (has_formats(tp)) {
        k = formats_of(tp, keys, true);
        if (k == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        formats_widen(k, nslots, kinds);
    }
    for (i = 0; i < nlayouts; i++) {
        l = layouts[i];
        if (l->tp != tp)
            continue;
        if (l->nslots == nslots && l->order == order && l->keys == keys &&
            l->ops == NULL && memcmp(l->kinds, kinds, nslots) == 0)
            return l;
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
    l->storage = storage_of(tp, keys);
    /* now, so that a block moved to it has its class */
    if ((l->cls = le_block_class(block_size(l) * sizeof(uintptr_t))) == NULL)
        return NULL;
    memset(l->kinds, LE_SLOT_UNSET, sizeof(l->kinds));
    memcpy(l->kinds, kinds, nslots);
    l->objects = false;
    l->refs = 0;
    l->nset = 0;
    for (s = 0; s < nslots; s++) {
        if (LE_SLOT_HOLDS(kinds[s])) {
            l->refs |= (uint32_t)1 << s;
            l->objects = true;
        }
        l->nset += kinds[s] != LE_SLOT_UNSET;
    }
    l->var_refs =
        l->storage->var == LE_VAR_DICT ||
        (l->storage->var == LE_VAR_ITEMS
             ? LE_LIST_KIND(l) == LE_LIST_OBJECT ||
                   LE_LIST_REPEATED(LE_LIST_KIND(l)) == LE_SLOT_OBJECT
             : l->storage->var == LE_VAR_TABLE && LE_SET_OBJECTS(l));
    l->raw = l->storage->var == LE_VAR_NONE && nslots > 0 && !l->objects
                 ? 3 + (uintptr_t)nslots
                 : 0;
    memset(l->next, 0, sizeof(l->next));
    l->ops = NULL;
    l->closes = tp->tp_finalize != NULL || tp->tp_del != NULL ||
                (tp->tp_flags & Py_TPFLAGS_HEAPTYPE);
    l->keys = keys;
    l->formats = k;
    l->deprecated = layout_behind(l);
    layout_reserves(l);
    layouts[nlayouts++] = l;
    return l;
}

/* an array of n words, all 0; NULL with a MemoryError */
static inline uintptr_t *
words_alloc(size_t n)
{
    uintptr_t *p = array_take(n);
    if (p != NULL)
        memset(p, 0, n * sizeof(uintptr_t));
    return p;
}

DEFINEFN le_layout_t *
le_layout(PyTypeObject *tp, Py_ssize_t nslots, uintptr_t order,
          const unsigned char *kinds)
{
    return layout_of(tp, nslots, order, kinds, NULL);
}

DEFINEFN le_layout_t *
le_layout_dict(PyObject *keys, uintptr_t made, const unsigned char *kinds,
               Py_ssize_t room)
{
    return layout_of(&PyDict_Type, room, made, kinds, keys);
}

DEFINEFN le_layout_t *
le_layout_function(PyObject *co, Py_ssize_t nslots, const unsigned char *kinds)
{
    size_t before = nlayouts;
    le_layout_t *l = layout_of(&PyFunction_Type, nslots, 0, kinds, co);
    if (l != NULL && nlayouts > before)
        Py_INCREF(co);
    return l;
}

/* the order of a block of layout l with slot s out of it, and then, where
   'last', set after the others */
static uintptr_t
order_with(le_layout_t *l, Py_ssize_t s, bool last)
{
    uintptr_t order = 0;
    Py_ssize_t i, k = -1, n = 0, kept = 0, before = -1;
    bool sorted = true;
    for (i = 0; i < l->nslots; i++) n += LE_SLOT_SET(l, i);
    for (i = 0; i < n + last; i++) {
        if (i == n)
            k = s;
        else if (l->order != 0)
            k = (Py_ssize_t)((l->order >> (4 * i)) & 15);
        else
            for (k++; !LE_SLOT_SET(l, k); k++);
        if (k == s && i < n)
            continue;
        sorted &= k > before;
        before = k;
        order |= (uintptr_t)k << (4 * kept++);
    }
    return sorted ? 0 : order;
}

DEFINEFN le_layout_t *
le_layout_store(le_layout_t *l, Py_ssize_t s, int kind)
{
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    uintptr_t order = l->order;
    le_layout_t *next = (le_layout_t *)(uintptr_t)l->next[s][kind];
    if (next != NULL)
        return next;
    /* a dict's slots are its entries' order */
    if (!LE_SLOT_SET(l, s) && l->keys == NULL)
        order = order_with(l, s, true);
    memcpy(kinds, l->kinds, sizeof(kinds));
    kinds[s] = (unsigned char)kind;
    next = layout_of(l->tp, l->nslots, order, kinds, l->keys);
    if (next != NULL)
        l->next[s][kind] = (uint32_t)(uintptr_t)next;
    return next;
}

DEFINEFN le_layout_t *
le_layout_unset(le_layout_t *l, Py_ssize_t s)
{
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    memcpy(kinds, l->kinds, sizeof(kinds));
    kinds[s] = LE_SLOT_UNSET;
    return layout_of(l->tp, l->nslots, order_with(l, s, false), kinds,
                     l->keys);
}

DEFINEFN le_layout_t *
le_layout_last(le_layout_t *l, Py_ssize_t s)
{
    return layout_of(l->tp, l->nslots, order_with(l, s, true), l->kinds,
                     l->keys);
}

DEFINEFN le_layout_t *
le_layout_current(le_layout_t *l)
{
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    uintptr_t order = l->order;
    Py_ssize_t s;
    if (!l->deprecated)
        return l;
    if (l->shared != NULL)
        return l->shared->layout;
    memcpy(kinds, l->kinds, sizeof(kinds));
    for (s = 0; s < l->nslots; s++)
        if (LE_SLOT_SET(l, s))
            kinds[s] = l->formats->formats[s];
    maybe_unset_fill(l->formats, l->nslots, kinds, &order);
    return layout_of(l->tp, l->nslots, order, kinds, l->keys);
}

DEFINEFN bool
le_layouts_join(le_layout_t *a, le_layout_t *b)
{
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    Py_ssize_t s;
    bool differ = false;
    if (b == NULL || a == b || a->formats == NULL ||
        a->formats != b->formats || a->keys != NULL || a->ops != NULL ||
        a->order != 0 || b->order != 0 || a->nslots != b->nslots)
        return false;
    for (s = 0; s < a->nslots; s++) {
        bool set = LE_SLOT_SET(a, s);
        kinds[s] = LE_SLOT_UNSET;
        if (set == LE_SLOT_SET(b, s))
            continue;
        kinds[s] = LE_SLOT_MAYBE_UNSET;
        differ = true;
    }
    for (s = 0; s < a->nslots; s++)
        if (kinds[s] == LE_SLOT_UNSET && a->kinds[s] != b->kinds[s])
            return false;
    if (differ)
        formats_widen(a->formats, a->nslots, kinds);
    return differ;
}

static PyObject *
slot_value(int kind, uintptr_t w, le_fill_t *f);

/* word w of format 'from' as format 'to', which is wider: a new
   reference where 'to' holds one (a link's own is kept, and an object's
   for maybe unset); false with a MemoryError */
static bool
word_widen(uintptr_t w, int from, int to, uintptr_t *out)
{
    PyObject *o;
    if (from == to || from == LE_SLOT_UNSET || from == LE_SLOT_OBJECT ||
        from == LE_SLOT_LINK || (from == LE_SLOT_LINK_OR_NONE && w != 0)) {
        *out = w;
        return true;
    }
    if (to == LE_SLOT_LINK_OR_NONE) {
        /* from None */
        *out = 0;
        return true;
    }
    if (to == LE_SLOT_BOOL) {
        *out = from == LE_SLOT_TRUE ? 1 : from == LE_SLOT_FALSE ? 0 : w;
        return true;
    }
    o = slot_value(from, w, NULL);
    if (o == NULL)
        return false;
    *out = (uintptr_t)o;
    return true;
}

static int
shared_move(le_compact_t *c, le_layout_t *to);

#if ALL_CHECKS
DEFINEVAR long le_stat_block_moves = 0;
DEFINEVAR long le_stat_dels_on_block = 0, le_stat_dels_made_real = 0;
DEFINEVAR long le_stat_blocks_real = 0;
DEFINEVAR long le_stat_blocks_made = 0;
DEFINEVAR long le_stat_str_blocks[2];
DEFINEVAR long le_stat_shared_dicts[3];
#endif

DEFINEFN int
le_block_move(le_compact_t *c, le_layout_t *to)
{
    le_layout_t *from = LAYOUT_OF(c);
    uintptr_t words[LE_LAYOUT_SLOTS_MAX];
    Py_ssize_t s;
    LE_VERIFY(le_verify_block(c, "move"));
    LE_STAT(le_stat_block_moves++);
    if (from->shared != NULL)
        return shared_move(c, to);
    for (s = 0; s < from->nslots; s++) {
        if (word_widen(c->slots[s], from->kinds[s], to->kinds[s], &words[s]))
            continue;
        /* the references word_widen made: a value boxed */
        while (--s >= 0)
            if (words[s] != c->slots[s] && words[s] != 0 &&
                LE_SLOT_ANY_OBJECT(to->kinds[s]))
                Py_DECREF((PyObject *)words[s]);
        return -1;
    }
    memcpy(c->slots, words, from->nslots * sizeof(uintptr_t));
    c->head = (c->head & ~(uintptr_t)0xFFFFFFFF) | (uintptr_t)to;
    LE_VERIFY(le_verify_block(c, "moved"));
    return 0;
}

DEFINEFN int
le_block_current(le_compact_t *c)
{
    le_layout_t *to;
    if (c->head & LE_COMPACT_TAG || !LAYOUT_OF(c)->deprecated)
        return 0;
    to = le_layout_current(LAYOUT_OF(c));
    return to == NULL ? -1 : le_block_move(c, to);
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
    l = layout_of(tp, 0, 0, none, NULL);
    if (l == NULL)
        return NULL;
    /* a layout of no slots, given its words: none is ever unset or stored */
    l->nslots = nwords;
    l->raw = 0;
    l->ops = ops;
    l->closes = true;
    l->rsize = l->presize = 0;
    if ((l->cls = le_block_class(block_size(l) * sizeof(uintptr_t))) == NULL)
        return NULL;
    return l;
}

/* What the allocation of the real object of a block of layout l asks
   for now, and in *presize how far into that the object starts. An
   instance is made by tp_alloc; the rest as CPython makes them, or, where
   that takes one from a free list, by _PyObject_GC_New or
   _PyObject_GC_NewVar (reserved_move). An instance's can only shrink as
   its class's shared keys fill (3.13+ inline values), so memory reserved
   earlier has room. */
static size_t
real_size(le_layout_t *l, size_t *presize)
{
    if (l->storage == &instance_storage)
        return le_instance_alloc_size(l->tp, presize);
    return le_gc_alloc_size(
        l->tp, l->storage == &tuple_storage ? l->nslots : 0, presize);
}

/* Layout l's 'rsize' and 'presize' (compact.h). A block laid out by its
   own code (a generator's) reserves nothing, nor a standin's, whose real
   object __real__ makes, nor an empty tuple, which CPython has one of,
   nor a weakref, which CPython links into its target's list where it is
   made. */
static void
layout_reserves(le_layout_t *l)
{
    l->rsize = l->presize = 0;
    if (l->ops == NULL && !le_standin_builtin((PyObject *)l->tp) &&
        (l->storage != &tuple_storage || l->nslots > 0) &&
        l->storage != &weakref_storage)
        l->rsize = real_size(l, &l->presize);
    /* where there is no memory for its class, an id makes it real */
    if (l->rsize != 0 && (l->rcls = le_reserve_class(l->rsize)) == NULL) {
        PyErr_Clear();
        l->rsize = 0;
    }
}

/*** Weak cells (compact.h:LE_CELL_TARGET) ***/

/* the layout of every cell: three raw words, holding no reference, never
   made real; made once, kept for good, and in no class's list of layouts,
   so nothing widens or deprecates it */
static le_layout_t *cell_layout = NULL;
static PyTypeObject cell_type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit weak cell",
    .tp_flags = Py_TPFLAGS_DEFAULT,
};
static const le_storage_t cell_storage = {.slots = true};

static le_layout_t *
cell_layout_get(void)
{
    le_layout_t *l;
    if (cell_layout != NULL)
        return cell_layout;
    if ((l = layout_alloc()) == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    memset(l, 0, sizeof(*l));
    l->tp = &cell_type;
    l->nslots = 3;
    l->storage = &cell_storage;
    memset(l->kinds, LE_SLOT_UNSET, sizeof(l->kinds));
    l->kinds[LE_CELL_TARGET] = l->kinds[LE_CELL_ADDRESS] =
        l->kinds[LE_CELL_REFS] = LE_SLOT_INT;
    l->nset = 3;
    l->raw = block_size(l);
    if ((l->cls = le_block_class(block_size(l) * sizeof(uintptr_t))) == NULL)
        return NULL;
    cell_layout = l;
    return l;
}

DEFINEFN le_layout_t *
le_cell_layout(void)
{
    return cell_layout_get();
}

DEFINEFN bool
le_block_is_cell(le_compact_t *c)
{
    return c != NULL && !(c->head & LE_COMPACT_TAG) && cell_layout != NULL &&
           LAYOUT_OF(c) == cell_layout;
}

/* the id block c, not made real, has: its cell's address */
static inline uintptr_t
id_of(le_compact_t *c)
{
    return ((le_compact_t *)c->id)->slots[LE_CELL_ADDRESS];
}

static inline void
block_release(le_compact_t *c, le_layout_t *l);

/* block c's cell emptied and c's count on it let go, as c dies or is
   made real: an id int holding the cell then reads nothing of c */
static void __attribute__((noinline))
cell_let_go(le_compact_t *c)
{
    le_compact_t *cell = (le_compact_t *)c->id;
    c->id = 0;
    cell->slots[LE_CELL_TARGET] = 0;
    LE_VERIFY(le_verify_unlink((uintptr_t)cell | LE_COMPACT_TAG,
                               "a block's cell let go"));
    if (--cell->meta == 0)
        block_release(cell, cell_layout);
}

DEFINEFN int
le_compact_id_set(le_compact_t *c, uintptr_t address)
{
    le_layout_t *l = cell_layout_get();
    le_compact_t *cell;
    if (l == NULL || (cell = LeBlock_New(l)) == NULL) {
        PyErr_Clear();
        return -1;
    }
    cell->slots[LE_CELL_TARGET] = (uintptr_t)c;
    cell->slots[LE_CELL_ADDRESS] = address;
    c->id = (uintptr_t)cell; /* the block's count on it, LeBlock_New's */
    return 0;
}

DEFINEFN le_compact_t *
le_compact_cell(le_compact_t *c)
{
    le_layout_t *l;
    char *p;
    if (c->head & LE_COMPACT_TAG)
        return NULL;
    if (c->id != 0)
        return (le_compact_t *)c->id;
    l = LAYOUT_OF(c);
    if (l->rsize == 0 || (p = le_reserve(l->rcls)) == NULL)
        return NULL;
    if (le_compact_id_set(c, (uintptr_t)(p + l->presize)) < 0) {
        le_reserve_free(p);
        return NULL;
    }
    return (le_compact_t *)c->id;
}

/* block c's reservation, of layout l, armed for its real object */
static le_armed_t
reservation_arm(le_compact_t *c, le_layout_t *l)
{
    size_t presize, size = real_size(l, &presize);
    psyco_assert(presize == l->presize && size <= l->rsize);
    return le_build_arm((char *)id_of(c) - presize, size);
}

DEFINEFN uintptr_t
le_compact_address(le_compact_t *c)
{
    le_compact_t *cell;
    if (c->head & LE_COMPACT_TAG)
        return LE_COMPACT_POINTER(c->head);
    cell = le_compact_cell(c);
    return cell != NULL ? cell->slots[LE_CELL_ADDRESS] : 0;
}

DEFINEFN int
le_compact_id_real(le_compact_t *cell)
{
    PyObject *r;
    le_compact_t *c;
    if (cell == NULL ||
        (c = (le_compact_t *)cell->slots[LE_CELL_TARGET]) == NULL)
        return 0;
    r = le_compact_real(c);
    if (r == NULL)
        return -1;
    Py_DECREF(r);
    return 0;
}

/* block c, of layout l, its words anything, born: its slot words 0, of
   a count of one */
static le_compact_t *
block_born(le_compact_t *c, le_layout_t *layout)
{
    memset(c->slots, 0, (block_size(layout) - 3) * sizeof(uintptr_t));
    c->id = 0;
    c->head = (uintptr_t)layout;
    c->meta = 1;
    return c;
}

DEFINEFN le_compact_t *
LeBlock_New(le_layout_t *layout)
{
    le_compact_t *c;
    if (!heap_ready)
        heap_init();
    if ((c = le_block_alloc(layout->cls)) == NULL)
        return NULL;
    if (heap_bytes() >= grown_at)
        cycles_ask(true);
    LE_STAT(le_stat_blocks_made++);
    /* its maker's reference */
    return block_born(c, layout);
}

DEFINEFN void
le_gc_hooks_ask(void)
{
    PyObject *modules, *t, *v, *tb;
    if (hooks_in || hooks_asked || le_is_finalizing())
        return;
    modules = le_modules_dict();
    if (modules == NULL || le_dict_item(modules, "gc") == NULL)
        return;
    /* some versions set an error when the call can't be added */
    PyErr_Fetch(&t, &v, &tb);
    if (le_pending_call_add(hooks_pending, NULL) == 0)
        hooks_asked = true;
    else
        PyErr_Clear(); /* a full queue: asked again later */
    PyErr_Restore(t, v, tb);
}

DEFINEFN void
le_compact_collect(void)
{
    if (!heap_ready)
        return;
    LE_VERIFY(le_verify_heap("gc.collect()"));
    cycles_find(true);
    le_classes_let_go();
    free_lists_release();
}

/* a block made real whose parts are still to fill, with its layout */
typedef struct {
    le_compact_t *c;
    le_layout_t *layout;
} to_fill_t;
#define FILL_LOCAL 8
/* the blocks made real in one le_compact_real, still to fill */
struct le_fill_s {
    to_fill_t *stack;
    Py_ssize_t n, cap;
};

/* Face r, just made, moved into block c's reservation: a new object
   there, of the same size, given r's fields, and r freed, tracked by the
   collector where r was. The memory is reserved, so its allocation can't
   fail. */
static PyObject *
reserved_move(le_compact_t *c, PyObject *r)
{
    PyTypeObject *tp = Py_TYPE(r);
    bool tracked = LE_GC_IS_TRACKED(r);
    size_t head = tp->tp_itemsize ? sizeof(PyVarObject) : sizeof(PyObject);
    size_t size =
        (size_t)_PyObject_VAR_SIZE(tp, tp->tp_itemsize ? Py_SIZE(r) : 0);
    le_layout_t *l = LAYOUT_OF(c);
    le_armed_t was;
    PyObject *t;
    if (tracked)
        PyObject_GC_UnTrack(r);
    was = reservation_arm(c, l);
    t = tp->tp_itemsize ? (PyObject *)_PyObject_GC_NewVar(tp, Py_SIZE(r))
                        : _PyObject_GC_New(tp);
    psyco_assert(le_build_disarm(was) && (uintptr_t)t == id_of(c));
    memcpy((char *)t + head, (char *)r + head, size - head);
    if (tracked)
        PyObject_GC_Track(t);
    PyObject_GC_Del(r);
    return t;
}

/* The face of block c, of layout l, made in its reservation where an id
   was taken: CPython's own allocation is given it, or, where CPython
   takes the object from a free list, it is moved there. A face anywhere
   else would make the id given out wrong, so that stops. A face that
   failed after it was given the memory freed it: the block then has no
   id, as before its first, and its cell is let go. */
static PyObject *
face_at_id(le_compact_t *c, le_layout_t *l)
{
    PyObject *r;
    le_armed_t was;
    bool given;
    if (c->id == 0)
        return l->storage->face(c, l);
    was = reservation_arm(c, l);
    r = l->storage->face(c, l);
    given = le_build_disarm(was);
    if (r == NULL) {
        if (given)
            cell_let_go(c);
        return NULL;
    }
    if (given) {
        psyco_assert((uintptr_t)r == id_of(c));
        return r;
    }
    psyco_assert(l->storage->movable);
    return reserved_move(c, r);
}

/*** Compact weakrefs (compact.h:LE_WEAKREF_CELL) ***/

static le_layout_t *weakref_layout = NULL;

/* whether block c, not made real, has compact weakrefs */
static inline bool
weak_listed(le_compact_t *c)
{
    return c->id != 0 && ((le_compact_t *)c->id)->slots[LE_CELL_REFS] != 0;
}

static inline le_compact_t *
weakref_cell(le_compact_t *w)
{
    return (le_compact_t *)(w->slots[LE_WEAKREF_CELL] - LE_COMPACT_TAG);
}

DEFINEFN le_layout_t *
le_weakref_layout(void)
{
    static const unsigned char kinds[LE_WEAKREF_SLOTS] = {
        LE_SLOT_LINK, LE_SLOT_MAYBE_UNSET, LE_SLOT_INT, LE_SLOT_INT};
    if (weakref_layout == NULL)
        weakref_layout =
            le_layout(&_PyWeakref_RefType, LE_WEAKREF_SLOTS, 0, kinds);
    return weakref_layout;
}

DEFINEFN bool
le_weakref_target_ok(le_layout_t *l)
{
    return l->ops == NULL && l->rsize != 0 && l->tp->tp_weaklistoffset != 0 &&
           le_standin_builtin((PyObject *)l->tp) == NULL;
}

DEFINEFN le_compact_t *
le_weakref_new(le_compact_t *target, PyObject *callback)
{
    le_layout_t *l = le_weakref_layout();
    le_compact_t *cell, *w, *first;
    if (l == NULL)
        return NULL;
    if (callback == Py_None)
        callback = NULL;
    if ((cell = le_compact_cell(target)) == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    first = (le_compact_t *)cell->slots[LE_CELL_REFS];
    if (callback == NULL && first != NULL &&
        first->slots[LE_WEAKREF_CALLBACK] == 0) {
        first->meta++;
        return first;
    }
    if ((w = LeBlock_New(l)) == NULL)
        return NULL;
    cell->meta++;
    w->slots[LE_WEAKREF_CELL] = (uintptr_t)cell | LE_COMPACT_TAG;
    Py_XINCREF(callback);
    w->slots[LE_WEAKREF_CALLBACK] = (uintptr_t)callback;
    w->slots[LE_WEAKREF_HASH] = (uintptr_t)(Py_hash_t)-1;
    /* the basic weakref first, then the rest newest first, as CPython's
       list keeps them */
    if (callback == NULL || first == NULL ||
        first->slots[LE_WEAKREF_CALLBACK] != 0) {
        w->slots[LE_WEAKREF_NEXT] = (uintptr_t)first;
        cell->slots[LE_CELL_REFS] = (uintptr_t)w;
    }
    else {
        w->slots[LE_WEAKREF_NEXT] = first->slots[LE_WEAKREF_NEXT];
        first->slots[LE_WEAKREF_NEXT] = (uintptr_t)w;
    }
    return w;
}

/* weakref block w, dying, off its target's list, where it is on one */
static void
weakref_unlink(le_compact_t *w)
{
    le_compact_t *cell, *p;
    if (w->slots[LE_WEAKREF_CELL] == 0)
        return;
    cell = weakref_cell(w);
    p = (le_compact_t *)cell->slots[LE_CELL_REFS];
    if (p == w)
        cell->slots[LE_CELL_REFS] = w->slots[LE_WEAKREF_NEXT];
    else {
        while (p != NULL && (le_compact_t *)p->slots[LE_WEAKREF_NEXT] != w)
            p = (le_compact_t *)p->slots[LE_WEAKREF_NEXT];
        if (p != NULL)
            p->slots[LE_WEAKREF_NEXT] = w->slots[LE_WEAKREF_NEXT];
    }
    w->slots[LE_WEAKREF_NEXT] = 0;
}

/* An object that takes weak references and has none of its own: real
   weakrefs are made on one to be cleared, CPython's way, as a compact
   target dies (weak_close) or for a weakref made real once its target
   died (weakref_face). */
typedef struct {
    PyObject_HEAD PyObject *weaklist;
} stand_target_t;

static void
stand_target_dealloc(PyObject *o)
{
    if (((stand_target_t *)o)->weaklist != NULL)
        PyObject_ClearWeakRefs(o);
    PyObject_Free(o);
}

static PyTypeObject stand_target_type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit weakref target",
    .tp_basicsize = sizeof(stand_target_t),
    .tp_dealloc = stand_target_dealloc,
    .tp_weaklistoffset = offsetof(stand_target_t, weaklist),
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

static PyObject *
stand_target_new(void)
{
    stand_target_t *t;
    if (!(stand_target_type.tp_flags & Py_TPFLAGS_READY) &&
        PyType_Ready(&stand_target_type) < 0)
        return NULL;
    t = PyObject_New(stand_target_t, &stand_target_type);
    if (t != NULL)
        t->weaklist = NULL;
    return (PyObject *)t;
}

static inline void
head_real(le_compact_t *c, le_layout_t *l, PyObject *r);

/* weakref block w, not made real, made real as real weakref rw (taken),
   given its hash; it lets go of its cell and callback, which rw holds */
static void
weakref_forward(le_compact_t *w, PyObject *rw)
{
    uintptr_t cell = w->slots[LE_WEAKREF_CELL];
    PyObject *callback = (PyObject *)w->slots[LE_WEAKREF_CALLBACK];
    ((PyWeakReference *)rw)->hash = (Py_hash_t)w->slots[LE_WEAKREF_HASH];
    memset(w->slots, 0, LE_WEAKREF_SLOTS * sizeof(uintptr_t));
    LE_STAT(le_stat_blocks_real++);
    head_real(w, weakref_layout, rw);
    Py_XDECREF(callback);
    if (cell != 0)
        Le_DECREF(cell);
}

/* weakref block w made real on real object r's list; where there is no
   memory, it is left as one whose target died */
static void
weakref_real_onto(le_compact_t *w, PyObject *r)
{
    PyObject *rw =
        PyWeakref_NewRef(r, (PyObject *)w->slots[LE_WEAKREF_CALLBACK]);
    if (rw == NULL) {
        PyErr_Clear();
        return;
    }
    weakref_forward(w, rw);
}

/* the weakrefs on 'cell''s list, taken off it into *pws, each counted
   while the caller holds it: how many; *pws is malloc'd where they are
   more than 'local' holds */
static size_t
weak_list_take(le_compact_t *cell, le_compact_t **local, size_t nlocal,
               le_compact_t ***pws)
{
    le_compact_t *w = (le_compact_t *)cell->slots[LE_CELL_REFS], *next;
    le_compact_t **ws = local;
    size_t n = 0, cap = nlocal;
    cell->slots[LE_CELL_REFS] = 0;
    for (; w != NULL; w = next) {
        next = (le_compact_t *)w->slots[LE_WEAKREF_NEXT];
        w->slots[LE_WEAKREF_NEXT] = 0;
        if (n == cap) {
            size_t more = cap * 2;
            le_compact_t **m = ws == local ? malloc(more * sizeof(*m))
                                           : realloc(ws, more * sizeof(*m));
            if (m == NULL)
                continue; /* out of memory: left as dead */
            if (ws == local)
                memcpy(m, local, n * sizeof(*m));
            ws = m;
            cap = more;
        }
        w->meta++;
        ws[n++] = w;
    }
    *pws = ws;
    return n;
}

static void
weak_list_free(le_compact_t **ws, size_t n, le_compact_t **local)
{
    size_t i;
    for (i = 0; i < n; i++) le_compact_drop(ws[i]);
    if (ws != local)
        free(ws);
}

/* As block c is made real as r: each of its weakrefs made real on r's
   list. CPython puts a basic weakref first and a weakref with a callback
   after it, so the basic one is made first and the rest oldest first,
   and r's list is in the cell's order. */
static void
weak_made_real(le_compact_t *cell, PyObject *r)
{
    le_compact_t *local[16], **ws;
    size_t n = weak_list_take(cell, local, 16, &ws), i, first = 0;
    if (n > 0 && ws[0]->slots[LE_WEAKREF_CALLBACK] == 0) {
        weakref_real_onto(ws[0], r);
        first = 1;
    }
    for (i = n; i > first; i--) weakref_real_onto(ws[i - 1], r);
    weak_list_free(ws, n, local);
}

/* the weakrefs on 'cell''s list cleared, its target dying, where none has
   a callback; whether they were */
static bool
weak_clear(le_compact_t *cell)
{
    le_compact_t *w = (le_compact_t *)cell->slots[LE_CELL_REFS], *next;
    for (; w != NULL; w = (le_compact_t *)w->slots[LE_WEAKREF_NEXT])
        if (w->slots[LE_WEAKREF_CALLBACK] != 0)
            return false;
    for (w = (le_compact_t *)cell->slots[LE_CELL_REFS]; w != NULL; w = next) {
        next = (le_compact_t *)w->slots[LE_WEAKREF_NEXT];
        w->slots[LE_WEAKREF_NEXT] = 0;
    }
    cell->slots[LE_CELL_REFS] = 0;
    cell->slots[LE_CELL_TARGET] = 0;
    return true;
}

/* Block c, not made real, dying with compact weakrefs, held by the free
   (close_later): its cell emptied, so that each weakref gives None from
   now on, and each with a callback made real on a stand target, oldest
   first so that its list has them newest first, which is then let go:
   CPython clears them and calls each callback, newest first, as it does
   for a real object's weakrefs as it dies, its errors reported as
   unraisable. */
static void
weak_close(le_compact_t *c)
{
    le_compact_t *cell = (le_compact_t *)c->id, *local[16], **ws;
    PyObject *t, *v, *tb, *stand = NULL;
    size_t n, i, ncalls = 0;
    cell->slots[LE_CELL_TARGET] = 0;
    n = weak_list_take(cell, local, 16, &ws);
    for (i = 0; i < n; i++) ncalls += ws[i]->slots[LE_WEAKREF_CALLBACK] != 0;
    if (ncalls > 0) {
        PyErr_Fetch(&t, &v, &tb);
        stand = stand_target_new();
        for (i = n; stand != NULL && i > 0; i--)
            if (ws[i - 1]->slots[LE_WEAKREF_CALLBACK] != 0)
                weakref_real_onto(ws[i - 1], stand);
        if (stand == NULL)
            PyErr_WriteUnraisable(NULL);
        Py_XDECREF(stand);
        PyErr_Restore(t, v, tb);
    }
    weak_list_free(ws, n, local);
}

/* A weakref's real object: where its target lives, the target made real,
   which makes it real with it (weak_made_real), borrowed; else a weakref
   to nothing, made on a stand target and cleared, a new reference */
static PyObject *
weakref_face(le_compact_t *c, le_layout_t *l)
{
    le_compact_t *target =
        (le_compact_t *)weakref_cell(c)->slots[LE_CELL_TARGET];
    PyObject *stand, *rw;
    (void)l;
    if (target != NULL) {
        PyObject *r = le_compact_real(target);
        if (r == NULL)
            return NULL;
        Py_DECREF(r);
        if (!(c->head & LE_COMPACT_TAG))
            return PyErr_NoMemory();
        return (PyObject *)LE_COMPACT_POINTER(c->head);
    }
    if ((stand = stand_target_new()) == NULL)
        return NULL;
    rw = PyWeakref_NewRef(stand, (PyObject *)c->slots[LE_WEAKREF_CALLBACK]);
    if (rw != NULL) {
        _PyWeakref_ClearRef((PyWeakReference *)rw);
        ((PyWeakReference *)rw)->hash = (Py_hash_t)c->slots[LE_WEAKREF_HASH];
    }
    Py_DECREF(stand);
    return rw;
}

/* the face says all: what the block held is let go of after */
static int
weakref_fill(le_compact_t *c, le_layout_t *l, PyObject *face, le_fill_t *f)
{
    (void)c;
    (void)l;
    (void)face;
    (void)f;
    return 0;
}

static const le_storage_t weakref_storage = {
    .slots = true,
    .face = weakref_face,
    .fill = weakref_fill,
};

/* weakref block w's real object, made where it isn't, borrowed; NULL with
   an exception */
static PyObject *
weakref_real(le_compact_t *w)
{
    PyObject *r;
    if (w->head & LE_COMPACT_TAG)
        return (PyObject *)LE_COMPACT_POINTER(w->head);
    r = le_compact_real(w);
    Py_XDECREF(r); /* the block holds it */
    return r;
}

DEFINEFN Py_hash_t
le_weakref_hash(le_compact_t *w)
{
    le_compact_t *target;
    PyObject *r;
    if (!(w->head & LE_COMPACT_TAG)) {
        if ((Py_hash_t)w->slots[LE_WEAKREF_HASH] != -1)
            return (Py_hash_t)w->slots[LE_WEAKREF_HASH];
        target = (le_compact_t *)weakref_cell(w)->slots[LE_CELL_TARGET];
        /* object's hash is of the address alone: the target's id */
        if (target != NULL &&
            LAYOUT_OF(target)->tp->tp_hash == PyBaseObject_Type.tp_hash) {
            Py_hash_t h = PyBaseObject_Type.tp_hash(
                (PyObject *)le_compact_address(target));
            w->slots[LE_WEAKREF_HASH] = (uintptr_t)h;
            return h;
        }
    }
    r = weakref_real(w);
    return r != NULL ? PyObject_Hash(r) : -1;
}

DEFINEFN PyObject *
le_weakref_richcompare(le_compact_t *a, le_compact_t *b, int op)
{
    PyObject *ra, *rb, *res;
    if (!(a->head & LE_COMPACT_TAG) && !(b->head & LE_COMPACT_TAG)) {
        le_compact_t *ta =
            (le_compact_t *)weakref_cell(a)->slots[LE_CELL_TARGET];
        le_compact_t *tb =
            (le_compact_t *)weakref_cell(b)->slots[LE_CELL_TARGET];
        int same = -1;
        /* a dead one's are the weakrefs' own identities; object's
           comparison is the targets' */
        if (ta == NULL || tb == NULL)
            same = a == b;
        else if (LAYOUT_OF(ta)->tp->tp_richcompare ==
                     PyBaseObject_Type.tp_richcompare &&
                 LAYOUT_OF(tb)->tp->tp_richcompare ==
                     PyBaseObject_Type.tp_richcompare)
            same = ta == tb;
        if (same >= 0) {
            res = same == (op == Py_EQ) ? Py_True : Py_False;
            Py_INCREF(res);
            return res;
        }
    }
    if ((ra = weakref_real(a)) == NULL)
        return NULL;
    Py_INCREF(ra);
    rb = weakref_real(b);
    res = rb != NULL ? PyObject_RichCompare(ra, rb, op) : NULL;
    Py_DECREF(ra);
    return res;
}

/* block c, of layout l, made real as r: its weakrefs made real on r's
   list, its head forwards to r, its cell let go, as r lives at its id,
   and its id word holds its class, which it goes back to once freed */
static inline void
head_real(le_compact_t *c, le_layout_t *l, PyObject *r)
{
    if (c->id != 0) {
        if (weak_listed(c))
            weak_made_real((le_compact_t *)c->id, r);
        cell_let_go(c);
    }
    c->id = (uintptr_t)l->cls;
    c->head = (uintptr_t)r | LE_COMPACT_TAG;
}

DEFINEFN le_compact_t *
LeBlock_NewReal(le_layout_t *layout, PyObject *r)
{
    le_compact_t *c = LeBlock_New(layout);
    if (c == NULL)
        return NULL;
    Py_INCREF(r);
    head_real(c, layout, r);
    return c;
}

static PyObject *
standin_real(le_compact_t *c, le_layout_t *l);

/* While a view is made (le_compact_view), a block its parts reach is
   given as view_wrap gives it, kept in view_made, instead of made real */
static PyObject *(*view_wrap)(le_compact_t *c);
static PyObject *view_made;

/* block c as a part of the view being made, borrowed; NULL with an
   exception */
static PyObject *
view_part(le_compact_t *c)
{
    PyObject *w = view_wrap(c);
    if (w == NULL)
        return NULL;
    if (PyList_Append(view_made, w) < 0) {
        Py_DECREF(w);
        return NULL;
    }
    Py_DECREF(w);
    return w;
}

/* the real object of block c, made if it isn't yet, borrowed; NULL with
   an exception */
static PyObject *
real_of(le_compact_t *c, le_fill_t *f)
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
    if (view_wrap != NULL)
        return view_part(c);
    if (f->n == f->cap) {
        /* the first FILL_LOCAL are le_compact_real's own */
        Py_ssize_t more = f->cap * 2 + 16;
        to_fill_t *s = f->cap == FILL_LOCAL
                           ? malloc(more * sizeof(*f->stack))
                           : realloc(f->stack, more * sizeof(*f->stack));
        if (s == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        if (f->cap == FILL_LOCAL)
            memcpy(s, f->stack, f->n * sizeof(*f->stack));
        f->stack = s;
        f->cap = more;
    }
    layout = (le_layout_t *)LE_COMPACT_POINTER(c->head);
    if (layout->ops == NULL && le_standin_builtin((PyObject *)layout->tp))
        return standin_real(c, layout);
    r = layout->ops != NULL ? layout->ops->real(c) : face_at_id(c, layout);
    if (r == NULL)
        return NULL;
    /* made real by its own parts, which a block of its own layout makes
       real before itself (genreal.c:le_gen_make_real) */
    if (c->head & LE_COMPACT_TAG)
        return r;
    /* a str block made real for C is no container made real */
    LE_STAT(le_stat_blocks_real += layout->ops != &str_block_ops);
    /* the block keeps this reference: compact instances that refer to it
       find the real object through it */
    head_real(c, layout, r);
    if (layout->ops != NULL)
        return r; /* nothing left to fill */
    f->stack[f->n].c = c;
    f->stack[f->n].layout = layout;
    f->n++;
    return r;
}

DEFINEFN int
le_compact_made_real(le_compact_t *c, PyObject *r)
{
    LE_STAT(le_stat_blocks_real++);
    head_real(c, LAYOUT_OF(c), r);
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
    while (filled_nlinks > base) Le_DECREF(filled_links[--filled_nlinks]);
}

/* what an object word of a block made real held, which the block lets go
   of: a real object's reference, which its real object holds too, or a
   link, let go once every block is made (filled_links) */
static void
filled_drop(uintptr_t w)
{
    if (!(w & LE_COMPACT_TAG))
        Py_DECREF((PyObject *)w);
    else if (filled_nlinks < filled_cap ||
             le_grow(&filled_links, &filled_cap, filled_nlinks + 1, 64,
                     sizeof(*filled_links)) == 0)
        filled_links[filled_nlinks++] = w;
    /* out of memory: the block stays, counted, for good */
}

/* the value word w of kind 'kind' holds, set, as a new reference: a raw
   value boxed, as CPython would make it (small ints from its cache), a
   block's real object, made where it isn't (into f, or alone where f is
   NULL); NULL with an exception. */
static PyObject *
slot_value(int kind, uintptr_t w, le_fill_t *f)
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
        case LE_SLOT_BOOL:
            value = w ? Py_True : Py_False;
            Py_INCREF(value);
            return value;
        case LE_SLOT_LINK_OR_NONE:
            if (w == 0) {
                Py_INCREF(Py_None);
                return Py_None;
            }
            break;
    }
    if (!(w & LE_COMPACT_TAG))
        value = (PyObject *)w;
    else if (f == NULL)
        return le_compact_real((le_compact_t *)(w - LE_COMPACT_TAG));
    else if ((value = real_of((le_compact_t *)(w - LE_COMPACT_TAG), f)) ==
             NULL)
        return NULL;
    Py_INCREF(value);
    return value;
}

/* st's put of 'value' as part i of face 'obj': an instance's and a
   tuple's called directly, so that they are inlined */
static inline int
face_put(const le_storage_t *st, PyObject *obj, Py_ssize_t i, PyObject *value)
{
    if (st == &instance_storage)
        return le_instance_fill(obj, i, value);
    if (st == &tuple_storage) {
        PyTuple_SET_ITEM(obj, i, value);
        return 0;
    }
    return st->put(obj, i, value);
}

/* The face of block b, of layout l, given b's parts: each slot that is
   one, in the order it was set, then each item, a repeat's value made once
   and given as many times, as CPython's list holds one object n times.
   Then b lets go of what it held, and of its variable part's arrays:
   compiled code checks the head before each part it reads, so the parts
   of a block made real are not read again, and what they held lives as
   long as the real object keeps it. 0, or -1 with an exception. */
static int
face_parts(le_compact_t *b, le_layout_t *l, PyObject *obj, le_fill_t *f)
{
    const le_storage_t *st = l->storage;
    le_run_t run[2];
    int nruns = block_runs(b, l, run), r = 0;
    Py_ssize_t i, s, nset = st->slots ? l->nset : 0;
    if (st->fill != NULL)
        r = st->fill(b, l, obj, f);
    else {
        for (i = 0, s = -1; r == 0 && i < nset; i++) {
            PyObject *value;
            if (l->order != 0)
                s = (Py_ssize_t)((l->order >> (4 * i)) & 15);
            else
                do s++;
                while (!LE_SLOT_SET(l, s));
            if (l->kinds[s] == LE_SLOT_MAYBE_UNSET && b->slots[s] == 0)
                continue;
            value = slot_value(l->kinds[s], b->slots[s], f);
            r = value == NULL ? -1 : face_put(st, obj, s, value);
        }
        if (nruns > 1 && run[1].times > 0) {
            PyObject *value =
                r == 0 ? slot_value(run[1].kind, run[1].words[0], f) : NULL;
            r = value == NULL ? -1 : 0;
            for (i = 0; r == 0 && i < run[1].times; i++) {
                Py_INCREF(value);
                r = face_put(st, obj, i, value);
            }
            Py_XDECREF(value);
        }
        else if (nruns > 1)
            for (i = 0; r == 0 && i < run[1].n; i++) {
                PyObject *value =
                    slot_value(RUN_KIND(&run[1], i), run[1].words[i], f);
                r = value == NULL ? -1 : face_put(st, obj, i, value);
            }
        if (r == 0 && st->done != NULL)
            st->done(obj);
    }
    return r;
}

static int
face_fill(le_compact_t *b, le_layout_t *l, PyObject *obj, le_fill_t *f)
{
    le_run_t run[2];
    int r = face_parts(b, l, obj, f);
    Py_ssize_t i, s;
    uint32_t left;
    for (left = l->refs; left != 0; left &= left - 1)
        if (b->slots[__builtin_ctz(left)] != 0)
            filled_drop(b->slots[__builtin_ctz(left)]);
    if (l->var_refs) {
        var_run(b, l, &run[1]);
        for (i = 0; i < run[1].n; i++)
            if (run[1].words[i * run[1].stride] != 0 &&
                LE_SLOT_HOLDS(RUN_KIND(&run[1], i)))
                filled_drop(run[1].words[i * run[1].stride]);
    }
    var_release(b, l);
    for (s = 0; s < l->nslots; s++) b->slots[s] = 0;
    return r;
}

/* Every block reached is made real in one pass, with no recursion: each is
   given its real object, which its head then forwards to, before its parts
   are filled, so a cycle ends at a block already made. */
DEFINEFN PyObject *
le_compact_real(le_compact_t *c)
{
    LE_VERIFY(le_verify_block(c, "make real"));
    to_fill_t local[FILL_LOCAL];
    le_fill_t f = {local, 0, FILL_LOCAL};
    int base = filled_nlinks;
    PyObject *(*wrap)(le_compact_t *) = view_wrap, *r;
    /* a view being made may run code that makes a block real (a hash) */
    view_wrap = NULL;
    r = real_of(c, &f);
    if (r != NULL)
        Py_INCREF(r);
    while (r != NULL && f.n > 0) {
        le_compact_t *b = f.stack[--f.n].c;
        le_layout_t *l = f.stack[f.n].layout;
        if (face_fill(b, l, (PyObject *)LE_COMPACT_POINTER(b->head), &f) < 0)
            Py_CLEAR(r);
    }
    if (f.stack != local)
        free(f.stack);
    filled_let_go(base);
    view_wrap = wrap;
    return r;
}

static void
finalised(PyObject *o);

DEFINEFN PyObject *
le_compact_view(le_compact_t *c, PyObject *(*wrap)(le_compact_t *c))
{
    PyObject *(*was)(le_compact_t *) = view_wrap, *made_was = view_made, *v;
    to_fill_t local[FILL_LOCAL];
    le_fill_t f = {local, 0, FILL_LOCAL};
    le_layout_t *l;
    if (c->head & LE_COMPACT_TAG) {
        v = real_of(c, &f);
        Py_XINCREF(v);
        return v;
    }
    l = LAYOUT_OF(c);
    if (l->ops != NULL || le_standin_builtin((PyObject *)l->tp) != NULL)
        return NULL;
    if ((view_made = PyList_New(0)) == NULL) {
        view_made = made_was;
        return NULL;
    }
    view_wrap = wrap;
    v = l->storage->face(c, l);
    /* a view is not the block's object: the block's death runs that */
    if (v != NULL && PSYCO_TYPE_FINALISES(l->tp))
        finalised(v);
    if (v != NULL && face_parts(c, l, v, &f) < 0)
        Py_CLEAR(v);
    view_wrap = was;
    Py_DECREF(view_made);
    view_made = made_was;
    if (f.stack != local)
        free(f.stack);
    return v;
}

static PyObject *real_name;

/* A standin's block (ptypeobject.h) is made real as the builtin's object
   its __real__ gives: the standin's own object is made and filled, its
   parts with it, and __real__ called on it. That object is not in the
   block's reservation: its layout has none, so id() makes the block real
   first. Borrowed; NULL with an exception, the block
   then real as the standin's own object. */
static PyObject *
standin_real(le_compact_t *c, le_layout_t *l)
{
    to_fill_t local[FILL_LOCAL];
    le_fill_t f = {local, 1, FILL_LOCAL};
    int base = filled_nlinks;
    PyObject *own = face_at_id(c, l), *r = NULL;
    bool ok = own != NULL;
    if (!ok)
        return NULL;
    LE_STAT(le_stat_blocks_real++);
    head_real(c, l, own);
    local[0].c = c;
    local[0].layout = l;
    while (ok && f.n > 0) {
        le_compact_t *b = f.stack[--f.n].c;
        le_layout_t *bl = f.stack[f.n].layout;
        if (face_fill(b, bl, (PyObject *)LE_COMPACT_POINTER(b->head), &f) < 0)
            ok = false;
    }
    if (f.stack != local)
        free(f.stack);
    filled_let_go(base);
    /* by one name kept: a name made each call would be kept by the type's
       method cache, a new one each time, until the cache was full */
    if (ok && real_name == NULL &&
        (real_name = PyUnicode_InternFromString("__real__")) == NULL)
        ok = false;
    if (ok)
        r = PyObject_CallMethodObjArgs(own, real_name, NULL);
    if (r == NULL && ok && PyErr_ExceptionMatches(PyExc_AttributeError)) {
        /* made real before its __init__ set what __real__ reads (passed
           to an __init__ not inlined): it stays the standin's own object */
        PyErr_Clear();
        Py_INCREF(own);
        r = own;
    }
    if (r == NULL)
        return NULL;
    c->head = (uintptr_t)r | LE_COMPACT_TAG;
    Py_DECREF(own);
    return r;
}

/*** Freeing early ***/

static PyObject **early_refs;
static size_t early_nrefs, early_cap;

/* room for more references kept to drop; false where there is none */
static bool __attribute__((noinline))
early_grow(void)
{
    size_t more = early_cap * 2 + 256;
    PyObject **r = realloc(early_refs, more * sizeof(*r));
    if (r == NULL)
        return false;
    early_refs = r;
    early_cap = more;
    return true;
}

static inline void
early_ref(PyObject *o)
{
    if (early_nrefs == early_cap && !early_grow())
        return; /* out of memory: kept alive */
    early_refs[early_nrefs++] = o;
}

/* block c, at count zero and laid out by its own code, closed once the
   free has let go of what it holds before it (close_own), or with
   weakrefs, whose callbacks run then (weak_free). Its count is 1
   until then, as CPython holds an object while its finaliser runs: Python
   run meanwhile, the cycle finder's included, sees it held, not dead. */
static inline void
close_later(le_compact_t *c)
{
    c->meta = 1;
    early_ref((PyObject *)((uintptr_t)c | LE_COMPACT_TAG));
}

/* block c's reservation, of layout l, given back, and its cell let go */
static void __attribute__((noinline))
id_release(le_compact_t *c, le_layout_t *l)
{
    le_reserve_free((char *)id_of(c) - l->presize);
    cell_let_go(c);
}

/* block c, not made real, of layout l, its count zero and what it held
   let go: its reservation given back and its cell let go, and back to its
   class */
static inline void
block_release(le_compact_t *c, le_layout_t *l)
{
    if (c->id != 0)
        id_release(c, l);
#if ALL_CHECKS
    quarantine(c, block_size(l), l->cls);
#else
    c->id = 0;
    le_block_free(l->cls, c);
#endif
}

/* the frame has taken c's words, and with them what they refer to, which
   it may have let go of already (a link to a block made real): only c is
   checked */
DEFINEFN void
le_compact_release(le_compact_t *c)
{
    LE_VERIFY(le_verify_word((uintptr_t)c | LE_COMPACT_TAG, "take apart"));
    c->meta = 0;
    block_release(c, LAYOUT_OF(c));
}

/* block c, made real, at count zero: back to its class, which its id
   word holds now (its words past it are not looked at) */
static inline void
real_block_release(le_compact_t *c)
{
    le_block_class_t *k = (le_block_class_t *)c->id;
#if ALL_CHECKS
    quarantine(c, 3, k);
#else
    c->id = 0;
    le_block_free(k, c);
#endif
}

/* whether letting go of the last reference to an object of type t runs
   no Python and reaches nothing else: its dealloc frees only its own
   memory */
static inline bool
plain_type(PyTypeObject *t)
{
    return t == &PyFloat_Type || t == &PyLong_Type || t == &PyUnicode_Type ||
           t == &PyBytes_Type;
}

/* reference o, which a block being freed held, let go of now where that
   runs no Python (another holds it too, or its type is plain), else kept
   to drop once the free is done */
static inline void
drop_ref(PyObject *o)
{
    if (Py_REFCNT(o) > 1 || plain_type(Py_TYPE(o)))
        Py_DECREF(o);
    else
        early_ref(o);
}

/* block b, made real, at count zero, freed, its real object let go of
   (drop_ref). Checked builds keep it, poisoned, to catch a late use. */
static void
real_gone(le_compact_t *b)
{
    PyObject *o = (PyObject *)LE_COMPACT_POINTER(b->head);
    real_block_release(b);
    if (o != NULL)
        drop_ref(o);
}

/* what free_block does with object word w that a block it frees held:
   its reference let go of, or its block's count taken down; the block,
   where that freed it and its parts are to be looked at, else NULL */
static inline le_compact_t *
let_go(uintptr_t w)
{
    le_compact_t *child;
    if (!(w & LE_COMPACT_TAG)) {
        drop_ref((PyObject *)w);
        return NULL;
    }
    child = (le_compact_t *)(w - LE_COMPACT_TAG);
    LE_VERIFY(le_verify_unlink(w, "free of what a block held"));
    if (--child->meta != 0)
        return NULL;
    if (child->head & LE_COMPACT_TAG) {
        real_gone(child);
        return NULL;
    }
    LE_VERIFY(le_verify_free(child, "free of what it alone held"));
    return child;
}

/* Block c of this thread, at count zero, freed, with each block it alone
   held, in no promised order. Each block is looked at once, whole: its
   references that run no Python as they go are let go of at once
   (drop_ref), the others kept to drop after the free, as is a block laid
   out by its own code, closed as its last reference goes. Only the parts
   that may hold a reference are looked at: the fixed part's object slots,
   from the layout's mask of them, and a variable part of objects. The
   blocks still to look at are chained through their count words, as no
   Python runs until the free is done, and each count is 0 again before
   its block is looked at. Where 'finalised', c's finaliser has run
   (final_free), or it has none. */
static void
free_block(le_compact_t *c, bool finalised)
{
    le_compact_t *b = c, *child, *pending = NULL;
    LE_VERIFY(le_verify_free(c, "free"));
    for (;;) {
        le_layout_t *l = LAYOUT_OF(b);
        const le_storage_t *st = l->storage;
        uint32_t left = l->refs;
        if (l->closes && (l->ops != NULL || (l->tp->tp_finalize != NULL &&
                                             !(finalised && b == c)))) {
            /* closed as its last reference goes, then freed; one whose
               class has a finaliser has it run first (final_free) */
            close_later(b);
            goto next;
        }
        /* weakrefs to it cleared before it lets go of anything; where
           one has a callback, it is freed after the callbacks run
           (weak_free) */
        if (weak_listed(b) && !weak_clear((le_compact_t *)b->id)) {
            close_later(b);
            goto next;
        }
        if (st == &weakref_storage)
            weakref_unlink(b);
        while (left != 0) {
            int s = __builtin_ctz(left);
            uintptr_t w = b->slots[s];
            left &= left - 1;
            if (w != 0 && (child = let_go(w)) != NULL) {
                child->meta = (uintptr_t)pending;
                pending = child;
            }
        }
        if (st->var != LE_VAR_NONE) {
            if (l->var_refs) {
                le_run_t run;
                Py_ssize_t i;
                var_run(b, l, &run);
                for (i = 0; i < run.n; i++) {
                    uintptr_t w = run.words[i * run.stride];
                    if (w != 0 &&
                        (run.kinds == NULL || LE_SLOT_HOLDS(run.kinds[i])) &&
                        (child = let_go(w)) != NULL) {
                        child->meta = (uintptr_t)pending;
                        pending = child;
                    }
                }
            }
            var_release(b, l);
        }
        block_release(b, l);
    next:
        if (pending == NULL)
            break;
        b = pending;
        pending = (le_compact_t *)b->meta;
        b->meta = 0;
    }
}

/* block c, of layout l with its own close: closed, then, unless code its
   close ran made it real, freed */
static void
close_own(le_compact_t *c, le_layout_t *l)
{
    l->ops->close(c);
    LE_VERIFY(c->meta == 1
                  ? (void)0
                  : Py_FatalError("lejit: a block taken as it closed"));
    c->meta = 0;
    if (c->head & LE_COMPACT_TAG) {
        /* made real as it closed: its real object lives on alone */
        real_gone(c);
        return;
    }
    block_release(c, l);
}

static void
free_holding(le_compact_t *c, bool finalised);

/* a finaliser that does nothing, put in a class's place while one of its
   objects is marked (finalised) */
static void
finalize_none(PyObject *o)
{
    (void)o;
}

/* real object o, of a class with a finaliser, marked as CPython marks one
   whose finaliser has run (PEP 442), so that its death runs it no more:
   PyObject_CallFinalizer, which marks it, with its class's finaliser put
   aside meanwhile (only a class the collector tracks keeps the mark, as
   in CPython) */
DEFINEFN void
le_compact_finalised(PyObject *o)
{
    finalised(o);
}

static void
finalised(PyObject *o)
{
    PyTypeObject *tp = Py_TYPE(o);
    destructor finalize = tp->tp_finalize;
    tp->tp_finalize = finalize_none;
    PyObject_CallFinalizer(o);
    tp->tp_finalize = finalize;
}

/* an error from __del__ written as CPython's finaliser writes it */
static void
del_unraisable(PyObject *del)
{
#if LE_HAS_DEL_ERROR_MESSAGE
    PyErr_FormatUnraisable("Exception ignored while calling deallocator %R",
                           del);
#else
    PyErr_WriteUnraisable(del);
#endif
}

/* Block c, not made real, held by the free as it died (close_later), its
   class with a finaliser: the class's __del__, as CPython's finaliser
   finds it, entered with c as self on code compiled for it
   (eval_hook.c:le_del_call), its error written as unraisable and the
   error set before kept, as CPython's finaliser does. Where self escaped,
   c is real now; where something stored it, c is held again. False where
   it can't be run so: a __del__ that is no plain function, or a code that
   can't take a block. */
static bool
del_run(le_compact_t *c)
{
    PyObject *del, *res, *t, *v, *tb;
    t = PyErr_Occurred();
    if (t != NULL)
        PyErr_Fetch(&t, &v, &tb);
    if (!le_del_layout_call(LAYOUT_OF(c), c, &del, &res)) {
        if (t != NULL)
            PyErr_Restore(t, v, tb);
        return false;
    }
    LE_STAT(le_stat_dels_on_block++);
    if (res == NULL)
        del_unraisable(del);
    else
        Py_DECREF(res);
    if (t != NULL)
        PyErr_Restore(t, v, tb);
    Py_DECREF(del);
    return true;
}

/* Block c, not made real, held by the free as it died (close_later), its
   class with a finaliser: the finaliser run on it (del_run), then: where
   self escaped and c is real, its real object marked finalised and let
   go; where something holds c again, made real and marked, so that its
   death runs the finaliser no more; else its weakrefs cleared and their
   callbacks run, as CPython does after the finaliser, and c freed. Where
   the finaliser can't run on the block, c is made real and let go, and
   CPython's dealloc runs it on the real object, once, keeping the object
   where that resurrects it. Out of memory to make it real, an unraisable
   error, and c is kept. Blocks made real meanwhile, and blocks C code let
   go of meanwhile, are as any finaliser leaves them: compiled code finds
   them at its next check of their heads. */
static void
final_free(le_compact_t *c)
{
    PyObject *r;
    if (del_run(c)) {
        if (c->head & LE_COMPACT_TAG) {
            finalised((PyObject *)LE_COMPACT_POINTER(c->head));
            if (--c->meta == 0)
                real_gone(c);
            return;
        }
        if (c->meta == 1) {
            if (weak_listed(c) && !weak_clear((le_compact_t *)c->id))
                weak_close(c);
            c->meta = 0;
            free_holding(c, true);
            return;
        }
        /* made real, which may let go of links to it (a container it is
           in, made real with it) */
        r = le_compact_real(c);
        if (r == NULL)
            PyErr_WriteUnraisable(NULL);
        else {
            finalised(r);
            Py_DECREF(r);
        }
        if (--c->meta == 0)
            le_block_dealloc(c);
        return;
    }
    LE_STAT(le_stat_dels_made_real++);
    r = le_compact_real(c);
    if (r == NULL) {
        PyErr_WriteUnraisable(NULL);
        return;
    }
    LE_VERIFY(c->meta == 1 ? (void)0
                           : Py_FatalError("lejit: a block taken as it was "
                                           "made real to finalise"));
    c->meta = 0;
    real_gone(c);
    Py_DECREF(r);
}

/* The n blocks 'finals' of dead groups whose deaths only their classes'
   finalisers see (dead_free), held meanwhile: each one's finaliser run on
   it (del_run), as CPython's collector runs those of the garbage it finds
   (PEP 442); then, where they are still dead (no block made real, and
   each count explained by the links among them), each let go of what it
   holds and is dropped, as dead_free frees, its finaliser not run again;
   else they are left, as CPython leaves garbage a finaliser resurrected:
   each whose finaliser ran made real and marked finalised, so that it
   runs no more, and each whose finaliser can't run on its block made
   real, for CPython's to run, and the finder or CPython's collector finds
   them again. Out of memory to keep track, every one is made real. */
static void
final_groups(le_compact_t **finals, size_t n)
{
    bool *ran, alive;
    size_t i;
    if (n == 0)
        return;
    ran = malloc(n * sizeof(*ran));
    alive = ran == NULL;
    for (i = 0; i < n; i++) finals[i]->meta++;
    for (i = 0; i < n && ran != NULL; i++) {
        le_compact_t *c = finals[i];
        ran[i] = false;
        if (alive)
            continue;
        if (c->head & LE_COMPACT_TAG) {
            /* made real as another's finaliser ran: its own runs on the
               real object, as CPython's collector runs each one's */
            PyObject *r = (PyObject *)LE_COMPACT_POINTER(c->head);
            if (PSYCO_TYPE_FINALISES(Py_TYPE(r))) {
                Py_INCREF(r);
                PyObject_CallFinalizer(r);
                Py_DECREF(r);
            }
            continue;
        }
        if (BLOCK_FINALISES(LAYOUT_OF(c))) {
            ran[i] = del_run(c);
            alive |= !ran[i];
        }
    }
    for (i = 0; i < n && !alive; i++)
        alive = (finals[i]->head & LE_COMPACT_TAG) != 0;
    if (!alive) {
        for (i = 0; i < n; i++) finals[i]->head |= LOOKED;
        for (i = 0; i < n; i++) block_links(finals[i], count_by, (void *)-1L);
        for (i = 0; i < n; i++) alive |= finals[i]->meta != 1;
        for (i = 0; i < n; i++) block_links(finals[i], count_by, (void *)1L);
        for (i = 0; i < n; i++) finals[i]->head &= ~LOOKED;
    }
    if (alive) {
        for (i = 0; i < n; i++)
            if (!(finals[i]->head & LE_COMPACT_TAG) &&
                ((ran != NULL && ran[i]) ||
                 BLOCK_FINALISES(LAYOUT_OF(finals[i])))) {
                PyObject *r = le_compact_real(finals[i]);
                if (r == NULL)
                    PyErr_Clear(); /* left compact: found again later */
                Py_XDECREF(r);
            }
        for (i = 0; ran != NULL && i < n; i++)
            if (ran[i] && (finals[i]->head & LE_COMPACT_TAG))
                finalised((PyObject *)LE_COMPACT_POINTER(finals[i]->head));
        for (i = 0; i < n; i++) le_compact_drop(finals[i]);
    }
    else {
        /* each let go of what it holds, tuples too, so that none is freed
           as another lets go of it, which would run its finaliser
           again: then each holds nothing, and only the hold is left */
        for (i = 0; i < n; i++) {
            freed_counted += dead_counted(finals[i]);
            dead_clear_all(finals[i], true);
        }
        for (i = 0; i < n; i++) {
            le_compact_t *c = finals[i];
            LE_VERIFY(c->meta == 1
                          ? (void)0
                          : Py_FatalError("lejit: a dead block held again"));
            c->meta = 0;
            free_holding(c, true);
        }
    }
    free(ran);
}

/* block c, not made real, held by the free as it died with weakrefs
   (close_later): their callbacks run (weak_close), then it is freed */
static void
weak_free(le_compact_t *c)
{
    weak_close(c);
    LE_VERIFY(c->meta == 1 ? (void)0
                           : Py_FatalError("lejit: a block taken as its "
                                           "weakref callbacks ran"));
    c->meta = 0;
    free_holding(c, false);
}

static void
early_drop_all(size_t base);

/* the references kept to drop from 'base' on let go, and the blocks
   kept closed and freed; a nested free takes its own, above */
static inline void
early_drop(size_t base)
{
    if (early_nrefs != base)
        early_drop_all(base);
}

/* le_block_dealloc of block c, which holds something, has weakrefs or a
   finaliser: what it alone held freed with it, then the references kept
   let go. Where 'finalised', c's finaliser has run (final_free), or it
   has none. */
static void __attribute__((noinline))
free_holding(le_compact_t *c, bool finalised)
{
    size_t base = early_nrefs;
    free_block(c, finalised);
    early_drop(base);
}

static void __attribute__((noinline))
early_drop_all(size_t base)
{
    size_t i;
    for (i = base; i < early_nrefs; i++) {
        uintptr_t o = (uintptr_t)early_refs[i];
        if (o & LE_COMPACT_TAG) {
            le_compact_t *b = (le_compact_t *)(o - LE_COMPACT_TAG);
            if (b->head & LE_COMPACT_TAG)
                real_gone(b);
            else if (LAYOUT_OF(b)->ops != NULL)
                close_own(b, LAYOUT_OF(b));
            else if (BLOCK_FINALISES(LAYOUT_OF(b)))
                final_free(b);
            else
                weak_free(b);
        }
        else
            Py_DECREF((PyObject *)o);
    }
    early_nrefs = base;
}

/* le_block_dealloc of block c, made real: its real object let go */
static void __attribute__((noinline))
free_made_real(le_compact_t *c)
{
    PyObject *o = (PyObject *)LE_COMPACT_POINTER(c->head);
    real_block_release(c);
    Py_XDECREF(o);
}

DEFINEFN void
le_block_dealloc(le_compact_t *c)
{
    le_layout_t *l;
    if (c->head & LE_COMPACT_TAG) {
        free_made_real(c);
        return;
    }
    l = LAYOUT_OF(c);
    if (l->closes && l->ops == NULL && l->tp->tp_finalize != NULL) {
        /* its finaliser first, held meanwhile, as close_later holds it */
        size_t base = early_nrefs;
        c->meta = 1;
        final_free(c);
        early_drop(base);
        return;
    }
    if (l->raw == 0 || weak_listed(c)) {
        /* c has no finaliser to run */
        free_holding(c, true);
        return;
    }
    /* holding nothing: no walk, nothing to let go */
    LE_VERIFY(le_verify_free(c, "free"));
    block_release(c, l);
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
    PyObject *d = PyDict_New();
    dicts_tracked_by_value = d != NULL &&
                             PyDict_SetItemString(d, "a", Py_None) == 0 &&
                             !LE_GC_IS_TRACKED(d);
    Py_XDECREF(d);
    PyErr_Clear();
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

/* an item array of 'allocated' items; NULL with a MemoryError, or where
   'allocated' is 0 */
static inline uintptr_t *
items_alloc(Py_ssize_t allocated)
{
    return array_take((size_t)allocated);
}

DEFINEFN le_compact_list_t *
le_list_new(le_layout_t *layout, Py_ssize_t size, Py_ssize_t allocated,
            uintptr_t *words)
{
    le_compact_list_t *c;
    uintptr_t *items;
    if (!heap_ready)
        heap_init();
    items = items_alloc(allocated);
    if (items == NULL && allocated > 0)
        return NULL;
    c = (le_compact_list_t *)LeBlock_New(layout);
    if (c == NULL) {
        array_give(items, allocated);
        return NULL;
    }
    c->items = items;
    c->allocated = allocated;
    words_copy(items, words, size, LE_LIST_KIND(layout));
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
    items = items_alloc(allocated);
    if (items == NULL)
        return -1;
    if (c->size > 0)
        memcpy(items, c->items, c->size * sizeof(uintptr_t));
    array_give(c->items, c->allocated);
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
    c = (le_compact_list_t *)LeBlock_New(layout);
    if (c == NULL)
        return NULL;
    c->allocated = 0;
    c->size = n;
    c->value = 0;
    if (n == 0 && object)
        return c; /* holding no item, it holds no value */
    if (object)
        word_ref(value);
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

DEFINEFN le_compact_list_t *
le_list_slice_step(le_compact_list_t *c, Py_ssize_t start, Py_ssize_t stop,
                   Py_ssize_t step)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list slice"));
    le_layout_t *l = LAYOUT_OF(c);
    le_compact_list_t *r;
    Py_ssize_t n = PySlice_AdjustIndices(c->size, &start, &stop, step), i;
    if (LE_LIST_REPEATED(LE_LIST_KIND(l)) >= 0)
        return le_list_repeat(l, n, c->value);
    if (step == 1)
        return le_list_new(l, n, n, c->items + start);
    r = le_list_new(l, 0, n, NULL);
    if (r == NULL)
        return NULL;
    for (i = 0; i < n; i++, start += step) {
        uintptr_t w = c->items[start];
        if (LE_LIST_KIND(l) == LE_LIST_OBJECT)
            word_ref(w);
        r->items[i] = w;
    }
    r->size = n;
    return r;
}

DEFINEFN le_compact_list_t *
le_list_range(le_layout_t *layout, long start, long stop, long step)
{
    le_compact_list_t *r;
    Py_ssize_t n, i;
    if (step > 0 && start < stop)
        n = (Py_ssize_t)(1UL + (stop - 1UL - start) / step);
    else if (step < 0 && start > stop)
        n = (Py_ssize_t)(1UL + (start - 1UL - stop) / (0UL - step));
    else
        n = 0;
    r = le_list_new(layout, 0, n, NULL);
    if (r == NULL)
        return NULL;
    for (i = 0; i < n; i++, start += step) r->items[i] = (uintptr_t)start;
    r->size = n;
    return r;
}

DEFINEFN int
le_list_ass_slice(le_compact_list_t *c, Py_ssize_t lo, Py_ssize_t hi,
                  le_compact_list_t *v)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list slice store"));
    int kind = LE_LIST_KIND(LAYOUT_OF(c)), from, r;
    Py_ssize_t n = 0, i;
    uintptr_t local[8], *in = local;
    if (v != NULL) {
        LE_VERIFY(le_verify_block((le_compact_t *)v, "list slice store"));
        from = LE_LIST_KIND(LAYOUT_OF(v));
        n = v->size;
    }
    /* the new items, with their references, before anything changes: v
       may be c */
    if (n > 8 && (in = malloc(n * sizeof(uintptr_t))) == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (i = 0; i < n; i++) {
        uintptr_t w = v->items[i];
        if (kind == LE_LIST_OBJECT && from != LE_LIST_OBJECT) {
            PyObject *o = slot_value(from, w, NULL);
            if (o == NULL) {
                while (i > 0) Py_DECREF((PyObject *)in[--i]);
                if (in != local)
                    free(in);
                return -1;
            }
            w = (uintptr_t)o;
        }
        else if (kind == LE_LIST_OBJECT)
            word_ref(w);
        in[i] = w;
    }
    r = le_list_ass_words(c, lo, hi, in, n);
    if (in != local)
        free(in);
    return r;
}

/* an object word let go of: a block's, tagged, or a real object's */
static inline void
word_unref(uintptr_t w)
{
    if (w & LE_COMPACT_TAG)
        Le_DECREF(w);
    else
        Py_DECREF((PyObject *)w);
}

DEFINEFN int
le_list_ass_words(le_compact_list_t *c, Py_ssize_t lo, Py_ssize_t hi,
                  const uintptr_t *in, Py_ssize_t n)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list slice store"));
    int kind = LE_LIST_KIND(LAYOUT_OF(c));
    Py_ssize_t old, i, size = c->size;
    uintptr_t *out = NULL;
    PySlice_AdjustIndices(size, &lo, &hi, 1);
    if (hi < lo)
        hi = lo;
    old = hi - lo;
    if (kind == LE_LIST_OBJECT && old > 0) {
        out = malloc(old * sizeof(uintptr_t));
        if (out == NULL) {
            PyErr_NoMemory();
            goto fail;
        }
        memcpy(out, c->items + lo, old * sizeof(uintptr_t));
    }
    if (n > old && le_list_resize(c, size + n - old) < 0)
        goto fail;
    if (n != old && hi < size)
        memmove(c->items + lo + n, c->items + hi,
                (size - hi) * sizeof(uintptr_t));
    if (n > 0)
        memcpy(c->items + lo, in, n * sizeof(uintptr_t));
    c->size = size + n - old;
    /* list_ass_slice lets go of the old items last first */
    if (out != NULL) {
        for (i = old; i-- > 0;) word_unref(out[i]);
        free(out);
    }
    return 0;
fail:
    if (kind == LE_LIST_OBJECT)
        for (i = n; i-- > 0;) word_unref(in[i]);
    free(out);
    return -1;
}

DEFINEFN int
le_list_words(le_compact_list_t *c, Py_ssize_t start, Py_ssize_t n,
              Py_ssize_t step, int to, uintptr_t *out)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list gather"));
    int from = LE_LIST_KIND(LAYOUT_OF(c));
    Py_ssize_t i;
    if (from == to && step == 1) {
        words_copy(out, c->items + start, n, to);
        return 0;
    }
    for (i = 0; i < n; i++, start += step) {
        uintptr_t w = c->items[start];
        if (from != to) {
            PyObject *o = slot_value(from, w, NULL);
            if (o == NULL) {
                while (i > 0) Py_DECREF((PyObject *)out[--i]);
                return -1;
            }
            w = (uintptr_t)o;
        }
        else if (to == LE_LIST_OBJECT)
            word_ref(w);
        out[i] = w;
    }
    return 0;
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
        uintptr_t *items = items_alloc(c->size), w = c->value;
        PyObject *value = NULL;
        if (items == NULL && c->size > 0)
            return -1;
        if (c->size > 0 && repeated == LE_SLOT_OBJECT) {
            if (!(w & LE_COMPACT_TAG))
                value = (PyObject *)w; /* the repeat's reference, given */
            else
                for (i = 1; i < c->size; i++) Le_INCREF(w);
        }
        else if (c->size > 0 && kind == LE_LIST_OBJECT) {
            value = slot_value(repeated, w, NULL);
            if (value == NULL) {
                array_give(items, c->size);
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
        uintptr_t *items = items_alloc(c->allocated);
        if (items == NULL)
            return -1;
        for (i = 0; i < c->size; i++) {
            PyObject *value = slot_value(from, c->items[i], NULL);
            if (value == NULL) {
                while (i > 0) Py_DECREF((PyObject *)items[--i]);
                array_give(items, c->allocated);
                return -1;
            }
            items[i] = (uintptr_t)value;
        }
        array_give(c->items, c->allocated);
        c->items = items;
    }
    c->head = (uintptr_t)to;
    return 0;
}

/* an empty real list, with the room the block has (a repeat's, its
   size), so that its items go in CPython's own allocation, its size grown
   as each is put, so that a collection meanwhile finds what is set */
static PyObject *
list_face(le_compact_t *c, le_layout_t *l)
{
    le_compact_list_t *b = (le_compact_list_t *)c;
    Py_ssize_t room =
        LE_LIST_REPEATED(LE_LIST_KIND(l)) >= 0 ? b->size : b->allocated;
    PyListObject *obj = (PyListObject *)PyList_New(0);
    if (obj == NULL || room == 0)
        return (PyObject *)obj;
    obj->ob_item = PyMem_New(PyObject *, room);
    if (obj->ob_item == NULL) {
        Py_DECREF(obj);
        return PyErr_NoMemory();
    }
    obj->allocated = room;
    return (PyObject *)obj;
}

static int
list_put(PyObject *face, Py_ssize_t i, PyObject *value)
{
    ((PyListObject *)face)->ob_item[i] = value;
    ((PyVarObject *)face)->ob_size = i + 1;
    return 0;
}

#if ALL_CHECKS
static void
list_check(le_compact_t *c, le_layout_t *l, const char *op);
#endif

static const le_storage_t list_storage = {
    .movable = true,
    .backwards = true,
    .var = LE_VAR_ITEMS,
    .face = list_face,
    .put = list_put,
#if ALL_CHECKS
    .check = list_check,
#endif
};

DEFINEFN Py_ssize_t
le_list_sizeof(le_compact_list_t *c)
{
    return (Py_ssize_t)sizeof(*c) +
           c->allocated * (Py_ssize_t)sizeof(uintptr_t);
}

/*** Builtins on compact lists ***/

static inline double
word_double(uintptr_t w)
{
    double d;
    memcpy(&d, &w, sizeof(d));
    return d;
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

/* What a value is for sorting without running Python: an int that fits a
   C long, True or False; a float, never a NaN; an exact str; None; or
   anything else. */
enum { SORT_INT, SORT_FLOAT, SORT_STR, SORT_NONE, SORT_OTHER };

/* what the word w of slot format 'kind' is for sorting, its value in *pv
   (an int's, or a float's bits) */
static int
sort_class(int kind, uintptr_t w, uintptr_t *pv)
{
    PyObject *o = (PyObject *)w;
    double d;
    int overflow;
    switch (kind) {
        case LE_SLOT_INT:
        case LE_SLOT_BOOL:
            *pv = w;
            return SORT_INT;
        case LE_SLOT_TRUE:
        case LE_SLOT_FALSE:
            *pv = kind == LE_SLOT_TRUE;
            return SORT_INT;
        case LE_SLOT_FLOAT:
            d = word_double(w);
            memcpy(pv, &d, sizeof(d));
            return isnan(d) ? SORT_OTHER : SORT_FLOAT;
        case LE_SLOT_NONE:
            return SORT_NONE;
        case LE_SLOT_OBJECT:
            break;
        default:
            return SORT_OTHER;
    }
    if (w & LE_COMPACT_TAG)
        return SORT_OTHER;
    if (o == Py_None)
        return SORT_NONE;
    if (PyUnicode_CheckExact(o))
        return SORT_STR;
    if (PyLong_CheckExact(o) || PyBool_Check(o)) {
        *pv = (uintptr_t)PyLong_AsLongAndOverflow(o, &overflow);
        return overflow ? SORT_OTHER : SORT_INT;
    }
    if (PyFloat_CheckExact(o)) {
        d = PyFloat_AS_DOUBLE(o);
        memcpy(pv, &d, sizeof(d));
        return isnan(d) ? SORT_OTHER : SORT_FLOAT;
    }
    return SORT_OTHER;
}

/* a against b, two values of one sort class: -1, 0 or 1 */
static int
sort_cmp(int ka, uintptr_t a, int kb, uintptr_t b)
{
    uintptr_t va, vb;
    double x, y;
    switch (sort_class(ka, a, &va)) {
        case SORT_INT:
            sort_class(kb, b, &vb);
            return ((long)va > (long)vb) - ((long)va < (long)vb);
        case SORT_FLOAT:
            sort_class(kb, b, &vb);
            memcpy(&x, &va, sizeof(x));
            memcpy(&y, &vb, sizeof(y));
            return (x > y) - (x < y);
        case SORT_STR:
            return PyUnicode_Compare((PyObject *)a, (PyObject *)b);
    }
    return 0; /* None and None */
}

/* tuple blocks a and b, tagged, as tuple's < compares them: the first
   items that differ, else the lengths */
static bool
tuple_less(uintptr_t a, uintptr_t b)
{
    le_compact_t *x = (le_compact_t *)(a - LE_COMPACT_TAG);
    le_compact_t *y = (le_compact_t *)(b - LE_COMPACT_TAG);
    le_layout_t *lx = LAYOUT_OF(x), *ly = LAYOUT_OF(y);
    Py_ssize_t s, n = lx->nslots < ly->nslots ? lx->nslots : ly->nslots;
    for (s = 0; s < n; s++) {
        int r = sort_cmp(lx->kinds[s], x->slots[s], ly->kinds[s], y->slots[s]);
        if (r != 0)
            return r < 0;
    }
    return lx->nslots < ly->nslots;
}

static bool
str_less(uintptr_t a, uintptr_t b)
{
    return PyUnicode_Compare((PyObject *)a, (PyObject *)b) < 0;
}

/* How list c of objects sorts with no Python run and no exception
   possible, as CPython's sort would leave it: str_less where every item
   is an exact str; tuple_less where every item is a tuple block not made
   real, of items that are, at each index, all ints that fit a C long,
   True or False, all floats, all exact strs, or all None, raw or real;
   NULL otherwise. Any two of them
   then compare, so that any stable sort orders them as CPython's does. */
static bool (*objects_less(le_compact_list_t *c))(uintptr_t, uintptr_t)
{
    unsigned char column[LE_LAYOUT_SLOTS_MAX];
    Py_ssize_t i, s;
    if (c->size == 0)
        return str_less;
    if (!(c->items[0] & LE_COMPACT_TAG)) {
        for (i = 0; i < c->size; i++)
            if ((c->items[i] & LE_COMPACT_TAG) ||
                !PyUnicode_CheckExact((PyObject *)c->items[i]))
                return NULL;
        return str_less;
    }
    memset(column, SORT_OTHER, sizeof(column));
    for (i = 0; i < c->size; i++) {
        uintptr_t w = c->items[i];
        le_compact_t *b = (le_compact_t *)(w - LE_COMPACT_TAG);
        le_layout_t *l;
        if (!(w & LE_COMPACT_TAG) || (b->head & LE_COMPACT_TAG))
            return NULL;
        l = LAYOUT_OF(b);
        if (l->tp != &PyTuple_Type)
            return NULL;
        for (s = 0; s < l->nslots; s++) {
            uintptr_t value;
            int k = sort_class(l->kinds[s], b->slots[s], &value);
            if (k == SORT_OTHER || (column[s] != SORT_OTHER && column[s] != k))
                return NULL;
            column[s] = k;
        }
    }
    return tuple_less;
}

/* a stable sort of list c's words by 'less', where the items are raw or
   objects_less gives it: 0, 1 where they aren't, or -1 with a
   MemoryError */
static int
words_sorted(le_compact_list_t *c)
{
    int kind = LE_LIST_KIND(LAYOUT_OF(c));
    bool (*less)(uintptr_t, uintptr_t);
    uintptr_t *tmp;
    if (kind == LE_LIST_INT)
        less = int_less;
    else if (kind == LE_LIST_FLOAT)
        less = float_less;
    else if (kind == LE_LIST_OBJECT)
        less = objects_less(c);
    else
        return LE_LIST_REPEATED(kind) == LE_SLOT_OBJECT && c->size > 1;
    if (less == NULL)
        return 1;
    if (c->size < 2)
        return 0;
    tmp = PyMem_Malloc(c->size * sizeof(uintptr_t));
    if (tmp == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    if (less == int_less)
        words_sort(c->items, tmp, c->size, int_less);
    else if (less == float_less)
        words_sort(c->items, tmp, c->size, float_less);
    else if (less == str_less)
        words_sort(c->items, tmp, c->size, str_less);
    else
        words_sort(c->items, tmp, c->size, tuple_less);
    PyMem_Free(tmp);
    return 0;
}

DEFINEFN int
le_list_sort(le_compact_list_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list sort"));
    int r = words_sorted(c);
    PyObject *real;
    if (r != 1)
        return r;
    /* comparisons that may run Python: CPython's sort of the real list */
    real = le_compact_real((le_compact_t *)c);
    if (real == NULL)
        return -1;
    r = PyList_Sort(real);
    Py_DECREF(real);
    return r;
}

DEFINEFN le_compact_list_t *
le_list_sorted(le_compact_list_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list sorted"));
    le_layout_t *l = LAYOUT_OF(c);
    le_compact_list_t *r;
    /* list(x) of a list, as PySequence_List makes it: one resize */
    if (LE_LIST_REPEATED(LE_LIST_KIND(l)) >= 0)
        r = le_list_repeat(l, c->size, c->value);
    else
        r = le_list_new(l, c->size, le_list_grown(0, 0, c->size), c->items);
    if (r != NULL && le_list_sort(r) < 0) {
        le_compact_drop((le_compact_t *)r);
        return NULL;
    }
    return r;
}

DEFINEFN int
le_list_remove_int(le_compact_list_t *c, PyObject *v)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list remove"));
    static PyObject *remove;
    PyObject *real, *r;
    int overflow;
    long x = PyLong_AsLongAndOverflow(v, &overflow);
    Py_ssize_t i;
    if (LE_LIST_KIND(LAYOUT_OF(c)) == LE_LIST_INT && !overflow)
        for (i = 0; i < c->size; i++)
            if ((long)c->items[i] == x)
                return le_list_ass_slice(c, i, i + 1, NULL);
    /* none equal, or not raw ints: CPython's remove of the real list */
    if (remove == NULL &&
        (remove = PyUnicode_InternFromString("remove")) == NULL)
        return -1;
    real = le_compact_real((le_compact_t *)c);
    if (real == NULL)
        return -1;
    r = PyObject_CallMethodObjArgs(real, remove, v, NULL);
    Py_DECREF(real);
    Py_XDECREF(r);
    return r == NULL ? -1 : 0;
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
    words_copy(r->items + a->size, b->items, b->size, LE_LIST_KIND(to));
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
    for (i = 1; i < n; i++)
        words_copy(r->items + i * size, c->items, size, LE_LIST_KIND(l));
    r->size = size * n;
    return r;
}

/* An iterator over a compact list's items, for CPython's own builtins
   given a list that stays compact: it reads the list as list_iterator
   reads a list, its size again at each step, and the real list instead
   once C code made it real. Each item is as le_compact_item gives it. Only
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
    if (c == NULL)
        return NULL;
    if (it->index < le_compact_length((le_compact_t *)c))
        return le_compact_item((le_compact_t *)c, it->index++);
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

DEFINEFN PyObject *
le_list_call_with(PyObject *fn, le_compact_list_t *c, PyObject *arg)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list call"));
    block_iter_t *it = (block_iter_t *)le_list_iter(c);
    PyObject *r;
    if (it == NULL)
        return NULL;
    r = PyObject_CallFunctionObjArgs(fn, (PyObject *)it, arg, NULL);
    it->list = NULL;
    Py_DECREF(it);
    return r;
}

/*** Compact tuples and instances ***/

static PyObject *
tuple_face(le_compact_t *c, le_layout_t *l)
{
    (void)c;
    return PyTuple_New(l->nslots);
}

static int
tuple_put(PyObject *face, Py_ssize_t i, PyObject *value)
{
    PyTuple_SET_ITEM(face, i, value);
    return 0;
}

#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
/* a tuple of no item the collector tracks untracked, as CPython builds
   it */
static void
tuple_done(PyObject *face)
{
    Py_ssize_t i;
    for (i = 0; i < PyTuple_GET_SIZE(face); i++)
        if (PyType_IS_GC(Py_TYPE(PyTuple_GET_ITEM(face, i))))
            return;
    PyObject_GC_UnTrack(face);
}
#endif

static const le_storage_t tuple_storage = {
    .movable = true,
    .slots = true,
    .backwards = true,
    .face = tuple_face,
    .put = tuple_put,
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
    .done = tuple_done,
#endif
};

static PyObject *
instance_face(le_compact_t *c, le_layout_t *l)
{
    (void)c;
    return psyco_object_new_checked(l->tp);
}

static const le_storage_t instance_storage = {
    .slots = true,
    .face = instance_face,
    .put = le_instance_fill,
};

/*** Compact functions ***/

/* A compact function's face: the function MAKE_FUNCTION would have made,
   of its code, globals and qualified name, which are real objects */
static PyObject *
function_face(le_compact_t *c, le_layout_t *l)
{
    return PyFunction_NewWithQualName(l->keys,
                                      (PyObject *)c->slots[LE_FUNC_GLOBALS],
                                      (PyObject *)c->slots[LE_FUNC_QUALNAME]);
}

/* its closure, of its cells, then the fields set as ceval sets them,
   without the setters' checks */
static int
function_fill(le_compact_t *c, le_layout_t *l, PyObject *face, le_fill_t *f)
{
    PyFunctionObject *func = (PyFunctionObject *)face;
    PyObject **fields[3] = {&func->func_defaults, &func->func_kwdefaults,
                            &func->func_annotations};
    Py_ssize_t s, ncells = l->nslots - LE_FUNC_CELLS;
    if (ncells > 0) {
        PyObject *closure = PyTuple_New(ncells);
        if (closure == NULL)
            return -1;
        for (s = 0; s < ncells; s++) {
            PyObject *cell = slot_value(l->kinds[LE_FUNC_CELLS + s],
                                        c->slots[LE_FUNC_CELLS + s], f);
            if (cell == NULL) {
                Py_DECREF(closure);
                return -1;
            }
            PyTuple_SET_ITEM(closure, s, cell);
        }
        Py_XSETREF(func->func_closure, closure);
    }
    for (s = LE_FUNC_DEFAULTS; s < LE_FUNC_CELLS; s++) {
        PyObject *value;
        if (!LE_SLOT_SET(l, s))
            continue;
        value = slot_value(l->kinds[s], c->slots[s], f);
        if (value == NULL)
            return -1;
        Py_XSETREF(*fields[s - LE_FUNC_DEFAULTS], value);
    }
    return 0;
}

static const le_storage_t function_storage = {
    .movable = true,
    .slots = true,
    .face = function_face,
    .fill = function_fill,
};

/* A compact dict's face: the dict CPython makes of the same display,
   presized as it was, its values inserted in entry order, so its table and
   its entries' places are CPython's */
static PyObject *
compact_dict_face(le_compact_t *c, le_layout_t *l)
{
    (void)c;
    return le_dict_presized(l->keys, (long)l->order);
}

static int
compact_dict_fill(le_compact_t *c, le_layout_t *l, PyObject *face,
                  le_fill_t *f)
{
    Py_ssize_t s;
    for (s = 0; s < PyTuple_GET_SIZE(l->keys); s++) {
        PyObject *value = slot_value(l->kinds[s], c->slots[s], f);
        int r = value == NULL ? -1
                              : PyDict_SetItem(
                                    face, PyTuple_GET_ITEM(l->keys, s), value);
        Py_XDECREF(value);
        if (r < 0)
            return -1;
    }
    return 0;
}

static const le_storage_t dict_storage = {
    .movable = true,
    .slots = true,
    .face = compact_dict_face,
    .fill = compact_dict_fill,
};

/* the items of tuple or list block c, of layout l, not made real: a
   tuple's slots, a list's items */
static inline void
items_run(le_compact_t *c, le_layout_t *l, le_run_t *run)
{
    if (l->storage->slots)
        block_runs(c, l, run);
    else
        var_run(c, l, run);
}

DEFINEFN Py_ssize_t
le_compact_length(le_compact_t *c)
{
    le_run_t run[2];
    if (c->head & LE_COMPACT_TAG)
        return PySequence_Fast_GET_SIZE(
            (PyObject *)LE_COMPACT_POINTER(c->head));
    items_run(c, LAYOUT_OF(c), run);
    return run[0].times > 0 ? run[0].times : run[0].n;
}

/* item i of run r, in its bounds, as le_compact_item gives it */
static inline PyObject *
run_item(le_run_t *r, Py_ssize_t i)
{
    uintptr_t w;
    int kind;
    if (r->times > 0)
        i = 0;
    w = r->words[i];
    kind = RUN_KIND(r, i);
    if (kind == LE_SLOT_OBJECT && !(w & LE_COMPACT_TAG)) {
        Py_INCREF((PyObject *)w);
        return (PyObject *)w;
    }
    return slot_value(kind, w, NULL);
}

DEFINEFN PyObject *
le_compact_item(le_compact_t *c, Py_ssize_t i)
{
    LE_VERIFY(le_verify_word((uintptr_t)c | LE_COMPACT_TAG, "item"));
    le_run_t run[2];
    PyObject *item;
    if (c->head & LE_COMPACT_TAG) {
        item = PySequence_Fast_GET_ITEM(
            (PyObject *)LE_COMPACT_POINTER(c->head), i);
        Py_INCREF(item);
        return item;
    }
    items_run(c, LAYOUT_OF(c), run);
    return run_item(run, i);
}

/* t, as PyList_AsTuple leaves it: where CPython does, a tuple of no item
   the collector tracks untracked */
static PyObject *
as_tuple_done(PyObject *t)
{
#if LE_HAS_TUPLE_UNTRACKED_AT_BUILD
    Py_ssize_t i, n = PyTuple_GET_SIZE(t);
    for (i = 0; i < n; i++)
        if (PyType_IS_GC(Py_TYPE(PyTuple_GET_ITEM(t, i))))
            return t;
    if (n > 0)
        PyObject_GC_UnTrack(t);
#endif
    return t;
}

DEFINEFN PyObject *
le_compact_as_tuple(le_compact_t *c)
{
    Py_ssize_t i = 0, n;
    PyObject *t, *item;
    le_run_t run[2], r = {0};
    if (c->head & LE_COMPACT_TAG)
        n = le_compact_length(c);
    else {
        items_run(c, LAYOUT_OF(c), run);
        r = run[0];
        n = r.times > 0 ? r.times : r.n;
    }
    t = PyTuple_New(n);
    if (t == NULL)
        return NULL;
    /* a run of one kind copied straight, where nothing it does can run a
       finaliser that makes c real: real objects taken, raw ints and floats
       boxed (which makes no object the collector tracks) */
    if (!(c->head & LE_COMPACT_TAG) && r.kinds == NULL && r.times == 0) {
        PyObject **to = &PyTuple_GET_ITEM(t, 0);
        double d;
        switch (r.kind) {
            case LE_SLOT_OBJECT:
                for (; i < n && !(r.words[i] & LE_COMPACT_TAG); i++) {
                    to[i] = (PyObject *)r.words[i];
                    Py_INCREF(to[i]);
                }
                break;
            case LE_SLOT_INT:
                for (; i < n; i++)
                    if ((to[i] = PyLong_FromLong((long)r.words[i])) == NULL) {
                        Py_DECREF(t);
                        return NULL;
                    }
                return as_tuple_done(t);
            case LE_SLOT_FLOAT:
                for (; i < n; i++) {
                    memcpy(&d, &r.words[i], sizeof(d));
                    if ((to[i] = PyFloat_FromDouble(d)) == NULL) {
                        Py_DECREF(t);
                        return NULL;
                    }
                }
                return as_tuple_done(t);
        }
    }
    for (; i < n; i++) {
        /* an allocation may run a finaliser that makes c real */
        if (c->head & LE_COMPACT_TAG)
            item = le_compact_item(c, i);
        else
            item = run_item(&r, i);
        if (item == NULL) {
            Py_DECREF(t);
            return NULL;
        }
        PyTuple_SET_ITEM(t, i, item);
    }
    return as_tuple_done(t);
}

/*** Compact sets ***/

DEFINEVAR le_layout_t *le_set_layouts[4];
DEFINEVAR long le_set_paused;
DEFINEVAR bool le_pointer_hash_matches;
/* the key of a real set's deleted entries (setobject.c's dummy) */
static PyObject *set_dummy;
/* whether set_add_entry puts a new key in the last deleted entry its
   probe passed (3.9's never does) */
static bool set_reuses_deleted;
/* whether a frozenset none of whose keys may be tracked by the collector
   is left untracked */
static bool frozenset_untracks;

#define SET_LINEAR_PROBES 9
#define SET_PERTURB_SHIFT 5

/* the walk of setobject.c's probes: from the key's hash, LINEAR_PROBES
   entries after each, then on by the perturbed hash; 'at' the entry it
   is at */
typedef struct {
    size_t i, perturb, at;
    int left;
} set_walk_t;

static inline void
walk_start(set_walk_t *w, Py_hash_t hash, size_t mask)
{
    w->perturb = (size_t)hash;
    w->i = w->at = (size_t)hash & mask;
    w->left = w->i + SET_LINEAR_PROBES <= mask ? SET_LINEAR_PROBES : 0;
}

static inline void
walk_next(set_walk_t *w, size_t mask)
{
    if (w->left > 0) {
        w->left--;
        w->at++;
        return;
    }
    w->perturb >>= SET_PERTURB_SHIFT;
    w->i = w->at = (w->i * 5 + 1 + w->perturb) & mask;
    w->left = w->i + SET_LINEAR_PROBES <= mask ? SET_LINEAR_PROBES : 0;
}

/* whether entry e is a deleted one, in a set of objects or of ints */
static inline bool
entry_deleted(const le_set_entry_t *e, bool objects)
{
    return e->hash == 0 && e->key == (objects ? 0 : 1);
}

static inline bool
entry_live(const le_set_entry_t *e, bool objects)
{
    return e->hash != -1 && !entry_deleted(e, objects);
}

static inline bool
set_of_objects(le_compact_set_t *c)
{
    return LE_SET_OBJECTS(LAYOUT_OF((le_compact_t *)c));
}

/* a table of n entries, all empty, their keys 0 in a set of 'objects'
   (its walkers read them); NULL with a MemoryError */
static le_set_entry_t *
set_table_alloc(size_t n, bool objects)
{
    le_set_entry_t *t = array_take(SET_TABLE_WORDS(n - 1));
    size_t i;
    if (t == NULL)
        return NULL;
    if (objects)
        for (i = 0; i < n; i++) {
            t[i].hash = -1;
            t[i].key = 0;
        }
    else
        for (i = 0; i < n; i++) t[i].hash = -1;
    return t;
}

/* In a table with no deleted entries: the index of int key's entry, or
   of the empty entry where it goes, as set_add_entry's probe finds it;
   where 'clean', the empty entry set_insert_clean finds. The walk's loop
   as setobject.c writes it. */
static inline size_t
set_find_undeleted(le_set_entry_t *table, size_t mask, uintptr_t key,
                   Py_hash_t hash, bool clean)
{
    size_t perturb = (size_t)hash, i = (size_t)hash & mask;
    for (;;) {
        le_set_entry_t *e = &table[i];
        int probes = i + SET_LINEAR_PROBES <= mask ? SET_LINEAR_PROBES : 0;
        do {
            if (e->hash == -1 || (!clean && e->hash == hash && e->key == key))
                return (size_t)(e - table);
            e++;
        } while (probes--);
        perturb >>= SET_PERTURB_SHIFT;
        i = (i * 5 + 1 + perturb) & mask;
    }
}

/* set_insert_clean's place for a key of hash 'hash' in a table with no
   deleted entries: the first empty one its walk finds */
static size_t
set_find_clean(le_set_entry_t *table, size_t mask, Py_hash_t hash)
{
    return set_find_undeleted(table, mask, 0, hash, true);
}

/* set_table_resize: the smallest table above 'minused' entries, the live
   keys put in it in the old table's order */
static int
set_resize(le_compact_set_t *c, Py_ssize_t minused)
{
    size_t newsize = LE_SET_MINSIZE, i, j;
    le_set_entry_t *table;
    uintptr_t *ids = NULL;
    bool objects = set_of_objects(c);
    while (newsize <= (size_t)minused) newsize <<= 1;
    table = set_table_alloc(newsize, objects);
    if (table == NULL)
        return -1;
    if (c->ids != NULL) {
        ids = words_alloc(newsize);
        if (ids == NULL) {
            array_give(table, SET_TABLE_WORDS(newsize - 1));
            return -1;
        }
    }
    for (i = 0; i <= c->mask; i++) {
        if (!entry_live(&c->table[i], objects))
            continue;
        j = set_find_clean(table, newsize - 1, c->table[i].hash);
        table[j] = c->table[i];
        if (ids != NULL)
            ids[j] = c->ids[i];
    }
    array_give(c->table, SET_TABLE_WORDS(c->mask));
    if (c->ids != NULL)
        array_give(c->ids, c->mask + 1);
    c->table = table;
    c->ids = ids;
    c->mask = newsize - 1;
    c->fill = c->used;
    return 0;
}

/* the end of set_add_entry for a key put at entry i: grown where an
   empty entry filled the table past its limit */
static int
set_added(le_compact_set_t *c, bool was_empty)
{
    c->used++;
    if (!was_empty)
        return 0;
    c->fill++;
    if ((size_t)c->fill * 5 < c->mask * 3)
        return 0;
    return set_resize(c, c->used > 50000 ? c->used * 2 : c->used * 4);
}

/* In a set of ints, where no comparison runs code: the index of key's
   entry, *found, or else of where set_add_entry puts it (where 'add': the
   last deleted entry passed, where it reuses them) */
static size_t
set_find_int(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, bool add,
             bool *found)
{
    set_walk_t w;
    Py_ssize_t freeslot = -1;
    if (c->fill == c->used) {
        size_t i = set_find_undeleted(c->table, c->mask, key, hash, false);
        *found = c->table[i].hash != -1;
        return i;
    }
    walk_start(&w, hash, c->mask);
    for (;;) {
        le_set_entry_t *e = &c->table[w.at];
        if (e->hash == -1) {
            *found = false;
            return freeslot >= 0 ? (size_t)freeslot : w.at;
        }
        /* a deleted entry, hash 0 and key 1, is never an int's */
        if (e->hash == hash && e->key == key) {
            *found = true;
            return w.at;
        }
        if (add && set_reuses_deleted && entry_deleted(e, false))
            freeslot = (Py_ssize_t)w.at;
        walk_next(&w, c->mask);
    }
}

static int
set_add(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, uintptr_t id)
{
    bool found;
    size_t i = set_find_int(c, key, hash, true, &found);
    le_set_entry_t *e = &c->table[i];
    bool was_empty = e->hash == -1;
    if (found) {
        /* the block of that id now: the one before has died */
        if (id != 0 && c->ids != NULL) {
            Le_INCREF(id | LE_COMPACT_TAG);
            id_mark_drop(c->ids[i]);
            c->ids[i] = id;
        }
        return 0;
    }
    if (id != 0 && c->ids == NULL) {
        c->ids = words_alloc(c->mask + 1);
        if (c->ids == NULL)
            return -1;
    }
    e->hash = hash;
    e->key = key;
    if (id != 0)
        Le_INCREF(id | LE_COMPACT_TAG);
    if (c->ids != NULL)
        c->ids[i] = id;
    return set_added(c, was_empty);
}

DEFINEFN le_compact_set_t *
le_set_new(le_layout_t *layout)
{
    le_compact_set_t *c;
    le_set_entry_t *table;
    if (!heap_ready)
        heap_init();
    table = set_table_alloc(LE_SET_MINSIZE, LE_SET_OBJECTS(layout));
    if (table == NULL)
        return NULL;
    c = (le_compact_set_t *)LeBlock_New(layout);
    if (c == NULL) {
        array_give(table, SET_TABLE_WORDS(LE_SET_MINSIZE - 1));
        return NULL;
    }
    c->used = 0;
    c->fill = 0;
    c->mask = LE_SET_MINSIZE - 1;
    c->table = table;
    c->ids = NULL;
    return c;
}

DEFINEFN int
le_set_add(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, uintptr_t id)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set add"));
    return set_add(c, key, hash, id);
}

/* the resize set_add makes once an entry compiled code stored fills the
   table past its limit */
DEFINEFN int
le_set_grow(le_compact_set_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set grow"));
    return set_resize(c, c->used > 50000 ? c->used * 2 : c->used * 4);
}

/* key word w let go of, as a real set lets go of a key: it may run code */
static void
key_drop(uintptr_t w)
{
    if (w & LE_COMPACT_TAG)
        Le_DECREF(w);
    else
        Py_DECREF((PyObject *)w);
}

DEFINEFN int
le_set_clear(le_compact_set_t *c)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set clear"));
    le_set_entry_t small[LE_SET_MINSIZE], *old = c->table;
    size_t i, oldmask = c->mask;
    bool objects = set_of_objects(c);
    if (c->mask != LE_SET_MINSIZE - 1) {
        le_set_entry_t *table = set_table_alloc(LE_SET_MINSIZE, objects);
        if (table == NULL)
            return -1;
        c->table = table;
        c->mask = LE_SET_MINSIZE - 1;
    }
    else {
        memcpy(small, old, sizeof(small));
        old = small;
        for (i = 0; i < LE_SET_MINSIZE; i++) {
            c->table[i].hash = -1;
            c->table[i].key = 0;
        }
    }
    ids_give(c->ids, oldmask + 1);
    c->ids = NULL;
    c->used = 0;
    c->fill = 0;
    /* as set_clear_internal: the keys let go of once the set is empty, in
       the table's order */
    if (objects)
        for (i = 0; i <= oldmask; i++)
            if (entry_live(&old[i], true))
                key_drop(old[i].key);
    if (old != small)
        array_give(old, SET_TABLE_WORDS(oldmask));
    return 0;
}

DEFINEFN int
le_set_lookup(le_compact_set_t *c, uintptr_t key, Py_hash_t hash)
{
    bool found;
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set lookup"));
    set_find_int(c, key, hash, false, &found);
    return found;
}

/* entry i of c deleted, as set_discard_entry leaves it, its key let go
   of last */
static void
set_delete(le_compact_set_t *c, size_t i)
{
    le_set_entry_t *e = &c->table[i];
    uintptr_t w = e->key;
    bool objects = set_of_objects(c);
    e->hash = 0;
    e->key = objects ? 0 : 1;
    if (c->ids != NULL) {
        id_mark_drop(c->ids[i]);
        c->ids[i] = 0;
    }
    c->used--;
    if (objects)
        key_drop(w);
}

DEFINEFN int
le_set_discard_int(le_compact_set_t *c, uintptr_t key, Py_hash_t hash)
{
    bool found;
    size_t i;
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set discard"));
    i = set_find_int(c, key, hash, false, &found);
    if (found)
        set_delete(c, i);
    return found;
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

/* _Py_HashPointer's: the address rotated by 4 bits; -1 becomes -2 */
DEFINEFN Py_hash_t
le_pointer_hash(uintptr_t a)
{
    Py_hash_t h = (Py_hash_t)((a >> 4) | (a << (8 * sizeof(a) - 4)));
    return h == -1 ? -2 : h;
}

DEFINEFN Py_ssize_t
le_set_next(le_compact_set_t *c, Py_ssize_t i)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set next"));
    bool objects = set_of_objects(c);
    for (; (size_t)i <= c->mask; i++)
        if (entry_live(&c->table[i], objects))
            return i;
    return -1;
}

/* set_merge into an empty set: one resize first where the keys would
   fill it, then their entries at the same places where the tables are
   the same size and c has no deleted entries, else each put in the new
   table in the old one's order */
DEFINEFN le_compact_set_t *
le_set_copy(le_compact_set_t *c, le_layout_t *layout)
{
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set copy"));
    le_compact_set_t *r = le_set_new(layout);
    bool objects = set_of_objects(c);
    size_t i, j;
    if (r == NULL)
        return NULL;
    if (c->used == 0)
        return r;
    if ((size_t)c->used * 5 >= r->mask * 3 && set_resize(r, c->used * 2) < 0)
        goto error;
    if (c->ids != NULL) {
        r->ids = words_alloc(r->mask + 1);
        if (r->ids == NULL)
            goto error;
    }
    for (i = 0; i <= c->mask; i++) {
        if (!entry_live(&c->table[i], objects))
            continue;
        j = r->mask == c->mask && c->fill == c->used
                ? i
                : set_find_clean(r->table, r->mask, c->table[i].hash);
        r->table[j] = c->table[i];
        if (objects)
            word_ref(c->table[i].key);
        if (c->ids != NULL && (r->ids[j] = c->ids[i]) != 0)
            Le_INCREF(r->ids[j] | LE_COMPACT_TAG);
    }
    r->used = r->fill = c->used;
    return r;
error:
    le_compact_drop((le_compact_t *)r);
    return NULL;
}

DEFINEFN Py_ssize_t
le_set_sizeof(le_compact_set_t *c)
{
    Py_ssize_t n = (Py_ssize_t)(c->mask + 1);
    return (Py_ssize_t)sizeof(*c) + n * (Py_ssize_t)sizeof(le_set_entry_t) +
           (c->ids != NULL ? n * (Py_ssize_t)sizeof(uintptr_t) : 0);
}

/*** Keys that are objects ***/

/* the real object key word w holds, borrowed, or NULL where it is a block
   not made real */
static inline PyObject *
word_object(uintptr_t w)
{
    le_compact_t *b;
    if (!(w & LE_COMPACT_TAG))
        return (PyObject *)w;
    b = (le_compact_t *)(w - LE_COMPACT_TAG);
    return b->head & LE_COMPACT_TAG ? (PyObject *)LE_COMPACT_POINTER(b->head)
                                    : NULL;
}

DEFINEFN PyTypeObject *
le_set_word_type(uintptr_t w)
{
    PyObject *o = word_object(w);
    return o != NULL ? Py_TYPE(o)
                     : LAYOUT_OF((le_compact_t *)(w - LE_COMPACT_TAG))->tp;
}

DEFINEFN uintptr_t
le_set_word_shape(uintptr_t w)
{
    PyObject *o = word_object(w);
    if (o == NULL)
        return (uint32_t)((le_compact_t *)(w - LE_COMPACT_TAG))->head;
    return (uintptr_t)Py_TYPE(o);
}

DEFINEFN uintptr_t
le_set_word_ref(uintptr_t w)
{
    PyObject *o = word_object(w);
    if (o == NULL) {
        Le_INCREF(w);
        return w;
    }
    Py_INCREF(o);
    return (uintptr_t)o;
}

/* whether key words a and b are one object (a block and its real object
   included) */
static inline bool
same_key(uintptr_t a, uintptr_t b)
{
    PyObject *o;
    return a == b || ((o = word_object(a)) != NULL && o == word_object(b));
}

/* whether == of an object of type tp runs only CPython's C: of types whose
   comparisons are their own C, or object's, which compares identity */
static inline bool
compares_in_c(PyTypeObject *tp)
{
    return tp == &PyLong_Type || tp == &PyUnicode_Type ||
           tp == &PyFloat_Type || tp == &PyBytes_Type || tp == &PyBool_Type ||
           tp == &PyComplex_Type || tp == Py_TYPE(Py_None) ||
           tp->tp_richcompare == PyBaseObject_Type.tp_richcompare;
}

/* the object 'start' holds, a new reference: a set of ints' raw key
   boxed, a block made real */
static PyObject *
key_object(uintptr_t start, bool raw)
{
    return raw ? PyLong_FromLong((long)start)
               : slot_value(LE_SLOT_OBJECT, start, NULL);
}

/* start == key, a table's key (a set of ints' raw one where 'raw') and an
   object's word, where that runs no Python: true, the result in *eq (-1
   with an exception); false where it may run Python */
static bool
compare_in_c(uintptr_t start, bool raw, uintptr_t key, int *eq)
{
    PyObject *a, *b;
    if (!compares_in_c(raw ? &PyLong_Type : le_set_word_type(start)) ||
        !compares_in_c(le_set_word_type(key)))
        return false;
    b = word_object(key);
    if ((!raw && word_object(start) == NULL) || b == NULL) {
        /* a block, of a class that compares identity, and they differ */
        *eq = 0;
        return true;
    }
    /* two exact str, as set_lookkey compares them (unicode_eq) */
    if (!raw && PyUnicode_CheckExact(b) && (a = word_object(start)) != NULL &&
        PyUnicode_CheckExact(a)) {
        *eq = le_unicode_eq(a, b);
        return true;
    }
    a = key_object(start, raw);
    if (a == NULL) {
        *eq = -1;
        return true;
    }
    *eq = PyObject_RichCompareBool(a, b, Py_EQ);
    Py_DECREF(a);
    return true;
}

/* start == key compared by CPython, each made real where it is a block,
   'start' held while it runs, as set_lookkey holds it; 1, 0, or -1 with
   an exception */
static int
compare_real(uintptr_t start, bool raw, uintptr_t key)
{
    PyObject *a = key_object(start, raw), *b;
    int r;
    if (a == NULL)
        return -1;
    b = slot_value(LE_SLOT_OBJECT, key, NULL);
    if (b == NULL) {
        Py_DECREF(a);
        return -1;
    }
    r = PyObject_RichCompareBool(a, b, Py_EQ);
    Py_DECREF(b);
    Py_DECREF(a);
    return r;
}

/* the op on the real set C code made c into (CPython's own, which
   hashes key again) */
static long
set_real_op(le_compact_set_t *c, uintptr_t key, long op)
{
    PyObject *so = (PyObject *)LE_COMPACT_POINTER(c->head);
    PyObject *k = slot_value(LE_SLOT_OBJECT, key, NULL);
    int r;
    if (k == NULL)
        return -1;
    if (op == LE_SET_ADD) {
        Py_ssize_t before = PySet_GET_SIZE(so);
        r = PySet_Add(so, k);
        r = r < 0 ? -1 : PySet_GET_SIZE(so) == before;
    }
    else if (op == LE_SET_DISCARD)
        r = PySet_Discard(so, k);
    else
        r = PySet_Contains(so, k);
    Py_DECREF(k);
    return r < 0 ? -1 : r ? LE_SET_FOUND : LE_SET_ABSENT;
}

/* set c, of ints, made one of objects, as CPython's holds them: each
   key boxed, the instance at an id key made real first, where alive */
static int
set_widen(le_compact_set_t *c)
{
    size_t i, n = c->mask + 1;
    le_layout_t *to =
        le_set_layouts[LAYOUT_OF((le_compact_t *)c)->tp == &PySet_Type ? 2
                                                                       : 3];
    PyObject **boxed = PyMem_New(PyObject *, n);
    if (boxed == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (i = 0; i < n; i++) {
        le_set_entry_t *e = &c->table[i];
        boxed[i] = NULL;
        if (!entry_live(e, false))
            continue;
        if ((c->ids != NULL &&
             le_compact_id_real((le_compact_t *)c->ids[i]) < 0) ||
            (boxed[i] = PyLong_FromLong((long)e->key)) == NULL) {
            while (i > 0) Py_XDECREF(boxed[--i]);
            PyMem_Free(boxed);
            return -1;
        }
    }
    for (i = 0; i < n; i++) {
        le_set_entry_t *e = &c->table[i];
        /* an empty entry's key too, unset in a set of ints */
        e->key = (uintptr_t)boxed[i];
    }
    PyMem_Free(boxed);
    ids_give(c->ids, n);
    c->ids = NULL;
    c->head = (uintptr_t)to;
    return 0;
}

/* the result of an op that found key at entry i: a discard deletes it */
static long
set_found(le_compact_set_t *c, long op, size_t i)
{
    if (op == LE_SET_DISCARD)
        set_delete(c, i);
    return (long)(i * 4) + LE_SET_FOUND;
}

/* le_set_paused: where a paused probe is, k entries into its walk
   (from bit LE_SET_PAUSE_K), the last deleted entry it passed 'freeslot'
   plus 1 (below bit LE_SET_PAUSE_OP, 0 for none); le_set_after_compare's
   'at' is it with whether it may pause again, the op and the
   comparison's result plus 1, 5 bits from bit LE_SET_PAUSE_OP */
#define SET_SLOT_MASK (((long)1 << LE_SET_PAUSE_OP) - 1)
#define SET_K_MAX (((long)1 << (62 - LE_SET_PAUSE_K)) - 1)

/* CPython's probe of c for key, an object's word, of hash 'hash', for
   op, from walk w, k entries in, past the deleted entry 'freeslot' (or
   -1): set_lookkey's, or set_add_entry's, with the same comparisons. One
   that may run Python pauses it (le_set_find's result), unless 'here':
   then it is made here, and what CPython does after it, done. */
static long
set_probe(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, long op,
          set_walk_t *w, long k, Py_ssize_t freeslot, bool here)
{
    bool add = op == LE_SET_ADD;
    for (;;) {
        bool objects = set_of_objects(c);
        le_set_entry_t *table = c->table, *e = &table[w->at];
        int eq;
        if (e->hash == -1) {
            size_t at = freeslot >= 0 ? (size_t)freeslot : w->at;
            if (!add)
                return LE_SET_ABSENT;
            /* a comparison may have used the deleted entry since */
            if (freeslot >= 0 && !entry_deleted(&table[at], true))
                goto restart;
            word_ref(key);
            table[at].hash = hash;
            table[at].key = key;
            return set_added(c, freeslot < 0) < 0
                       ? -1
                       : (long)(at * 4) + LE_SET_ABSENT;
        }
        if (entry_deleted(e, objects)) {
            if (add && set_reuses_deleted)
                freeslot = (Py_ssize_t)w->at;
        }
        else if (e->hash == hash) {
            uintptr_t start = e->key;
            bool changed;
            if (objects && same_key(start, key))
                return set_found(c, op, w->at);
            if (compare_in_c(start, !objects, key, &eq)) {
                if (eq < 0)
                    return -1;
                if (eq > 0)
                    return set_found(c, op, w->at);
            }
            else if (!here && objects && k <= SET_K_MAX &&
                     freeslot < SET_SLOT_MASK) {
                le_set_paused = (k << LE_SET_PAUSE_K) | (freeslot + 1);
                return (long)(w->at * 4) + LE_SET_COMPARE;
            }
            else {
                eq = compare_real(start, !objects, key);
                changed = (c->head & LE_COMPACT_TAG) || c->table != table ||
                          table[w->at].key != start;
                /* set_add_entry: found first; set_lookkey: the error and
                   the change first */
                if (add && eq > 0)
                    return LE_SET_FOUND;
                if (eq < 0)
                    return -1;
                if (changed)
                    goto restart;
                if (eq > 0)
                    return set_found(c, op, w->at);
            }
        }
        walk_next(w, c->mask);
        k++;
        continue;
    restart:
        if (c->head & LE_COMPACT_TAG)
            return set_real_op(c, key, op);
        walk_start(w, hash, c->mask);
        k = 0;
        freeslot = -1;
    }
}

DEFINEFN long
le_set_find(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, long op)
{
    set_walk_t w;
    if (c->head & LE_COMPACT_TAG)
        return set_real_op(c, key, op);
    LE_VERIFY(le_verify_block((le_compact_t *)c, "set find"));
    if (op == LE_SET_ADD && !set_of_objects(c) && set_widen(c) < 0)
        return -1;
    walk_start(&w, hash, c->mask);
    return set_probe(c, key, hash, op, &w, 0, -1, false);
}

DEFINEFN long
le_set_after_compare(le_compact_set_t *c, uintptr_t key, Py_hash_t hash,
                     le_set_entry_t *table, uintptr_t start, long at)
{
    long k = at >> LE_SET_PAUSE_K, j;
    bool here = !(at >> LE_SET_PAUSE_OP & 16);
    long op = (at >> LE_SET_PAUSE_OP & 15) >> 2;
    long cmp = (at >> LE_SET_PAUSE_OP & 3) - 1;
    Py_ssize_t freeslot = (at & SET_SLOT_MASK) - 1;
    set_walk_t w;
    bool changed = (c->head & LE_COMPACT_TAG) || c->table != table;
    if (cmp < 0) {
        /* nothing ran since the pause: compared here */
        cmp = compare_real(start, !set_of_objects(c), key);
        changed = (c->head & LE_COMPACT_TAG) || c->table != table;
    }
    if (!changed) {
        walk_start(&w, hash, c->mask);
        for (j = 0; j < k; j++) walk_next(&w, c->mask);
        changed = c->table[w.at].key != start;
    }
    if (op == LE_SET_ADD && cmp > 0)
        return LE_SET_FOUND;
    if (cmp < 0)
        return -1;
    if (changed) {
        if (c->head & LE_COMPACT_TAG)
            return set_real_op(c, key, op);
        walk_start(&w, hash, c->mask);
        return set_probe(c, key, hash, op, &w, 0, -1, here);
    }
    if (cmp > 0)
        return set_found(c, op, w.at);
    walk_next(&w, c->mask);
    return set_probe(c, key, hash, op, &w, k + 1, freeslot, here);
}

/* The real set of block c, empty as PySet_New made it, given c's table:
   at the same places, so in the same order, a deleted entry CPython's
   dummy; in a set of ints, each instance whose id is a key made real
   first, where still alive, the real set holding only the ints; in one of
   objects, each block made real. 0, or -1 with an exception. */
static int
set_fill(le_compact_t *c, le_layout_t *l, PyObject *face, le_fill_t *f)
{
    le_compact_set_t *b = (le_compact_set_t *)c;
    PySetObject *so = (PySetObject *)face;
    bool objects = LE_SET_OBJECTS(l), track = false;
    size_t i, size = b->mask + 1;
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
        le_compact_t *cell, *owner;
        le_set_entry_t *e = &b->table[i];
        if (e->hash == -1)
            continue;
        if (entry_deleted(e, objects)) {
            so->table[i].hash = -1;
            so->table[i].key = set_dummy;
            so->fill++;
            continue;
        }
        if (objects) {
            /* from its word: a block made real here is filled later */
            track = track || word_may_track(e->key);
            key = word_object(e->key);
            if (key == NULL &&
                (key = real_of((le_compact_t *)(e->key - LE_COMPACT_TAG),
                               f)) == NULL)
                return -1;
            Py_INCREF(key);
        }
        else {
            cell = b->ids != NULL ? (le_compact_t *)b->ids[i] : NULL;
            owner = cell != NULL ? (le_compact_t *)cell->slots[LE_CELL_TARGET]
                                 : NULL;
            if (owner != NULL && real_of(owner, f) == NULL)
                return -1;
            key = PyLong_FromLong((long)e->key);
            if (key == NULL)
                return -1;
        }
        so->table[i].hash = e->hash;
        so->table[i].key = key;
        so->fill++;
        so->used++;
    }
    /* _PyFrozenSet_MaybeUntrack: tracked only where a key may be */
    if (l->tp == &PyFrozenSet_Type && frozenset_untracks) {
        PyObject_GC_UnTrack(face);
        if (track)
            PyObject_GC_Track(face);
    }
    return 0;
}

static PyObject *
set_face(le_compact_t *c, le_layout_t *l)
{
    (void)c;
    return l->tp == &PySet_Type ? PySet_New(NULL) : PyFrozenSet_New(NULL);
}

#if ALL_CHECKS
static void
set_check(le_compact_t *c, le_layout_t *l, const char *op);
#endif

static const le_storage_t set_storage = {
    .var = LE_VAR_TABLE,
    .face = set_face,
    .fill = set_fill,
#if ALL_CHECKS
    .check = set_check,
#endif
};

/* Whether a set this file fills holds its keys at the places and in the
   order CPython's does: a deleted entry reused or not, which is found
   here, with CPython's dummy; then keys added one at a time (colliding,
   of both signs, past several resizes), some deleted, against a real
   set's. 'layout': a set of ints'. */
static bool
set_rule_matches(le_layout_t *layout)
{
    le_compact_set_t c = {0};
    PyObject *s = PySet_New(NULL), *it = NULL, *k, *o;
    PyObject *k0 = PyLong_FromLong(0), *k8 = PyLong_FromLong(8);
    PyObject *k16 = PyLong_FromLong(16);
    PySetObject *so = (PySetObject *)s;
    size_t i = 0;
    long j;
    bool ok = s != NULL && k0 != NULL && k8 != NULL && k16 != NULL;
    c.head = (uintptr_t)layout;
    c.mask = LE_SET_MINSIZE - 1;
    c.table = set_table_alloc(LE_SET_MINSIZE, LE_SET_OBJECTS(layout));
    ok = ok && c.table != NULL;
    /* 0 and 8 at 0 and 1, 0 deleted; then 16 at 0 where deleted entries
       are reused, else at 2 */
    ok = ok && PySet_Add(s, k0) == 0 && PySet_Add(s, k8) == 0 &&
         PySet_Discard(s, k0) == 1 && so->table[0].hash == -1;
    set_dummy = ok ? so->table[0].key : NULL;
    ok = ok && set_dummy != NULL && PySet_Add(s, k16) == 0 &&
         so->table[1].hash == 8;
    if (ok && so->table[0].hash == 16)
        set_reuses_deleted = true;
    else
        ok = ok && so->table[2].hash == 16;
    ok = ok && PySet_Clear(s) == 0;
    for (j = 0; ok && j < 600; j++) {
        long v = j % 3 == 0   ? j * 8
                 : j % 3 == 1 ? (j * 2654435761L) % 1000003 - 500000
                              : -(j << 40);
        Py_hash_t h = le_long_hash(v);
        o = PyLong_FromLong(v);
        ok = o != NULL && PyObject_Hash(o) == h && PySet_Add(s, o) == 0 &&
             set_add(&c, (uintptr_t)v, h, 0) == 0;
        if (ok && j % 7 == 3) {
            bool found;
            size_t at = set_find_int(&c, (uintptr_t)v, h, false, &found);
            ok = found && PySet_Discard(s, o) == 1;
            if (ok)
                set_delete(&c, at);
        }
        Py_XDECREF(o);
    }
    ok = ok && (size_t)so->mask == c.mask && PySet_GET_SIZE(s) == c.used &&
         so->fill == c.fill && (it = PyObject_GetIter(s)) != NULL;
    while (ok && (k = PyIter_Next(it)) != NULL) {
        while (i <= c.mask && !entry_live(&c.table[i], false)) i++;
        ok = i <= c.mask && PyLong_AsLong(k) == (long)c.table[i].key;
        i++;
        Py_DECREF(k);
    }
    Py_XDECREF(it);
    Py_XDECREF(s);
    Py_XDECREF(k0);
    Py_XDECREF(k8);
    Py_XDECREF(k16);
    if (c.table != NULL)
        array_give(c.table, SET_TABLE_WORDS(c.mask));
    PyErr_Clear();
    return ok;
}

/* whether object.__hash__ is le_pointer_hash of the object's address */
static bool
pointer_hash_matches(void)
{
    PyObject *o = PyObject_CallObject((PyObject *)&PyBaseObject_Type, NULL);
    bool ok = o != NULL && PyObject_Hash(o) == le_pointer_hash((uintptr_t)o);
    Py_XDECREF(o);
    PyErr_Clear();
    return ok;
}

/* whether frozenset((1,)) is left untracked by the collector */
static bool
frozenset_untracked(void)
{
    PyObject *t = Py_BuildValue("(i)", 1), *f;
    bool untracked;
    f = t != NULL ? PyFrozenSet_New(t) : NULL;
    untracked = f != NULL && !LE_GC_IS_TRACKED(f);
    Py_XDECREF(f);
    Py_XDECREF(t);
    PyErr_Clear();
    return untracked;
}

DEFINEFN void
le_compact_set_init(void)
{
    /* a set block's five words, as its layout gives them: no objects */
    static const unsigned char words[5] = {
        LE_SLOT_INT, LE_SLOT_INT, LE_SLOT_INT, LE_SLOT_INT, LE_SLOT_INT};
    le_set_layouts[0] = le_layout(&PySet_Type, 5, 0, words);
    le_set_layouts[1] = le_layout(&PyFrozenSet_Type, 5, 0, words);
    le_set_layouts[2] = le_layout(&PySet_Type, 5, 1, words);
    le_set_layouts[3] = le_layout(&PyFrozenSet_Type, 5, 1, words);
    if (le_set_layouts[0] == NULL || le_set_layouts[1] == NULL ||
        le_set_layouts[2] == NULL || le_set_layouts[3] == NULL ||
        !set_rule_matches(le_set_layouts[0])) {
        PyErr_Clear();
        memset(le_set_layouts, 0, sizeof(le_set_layouts));
        return;
    }
    le_pointer_hash_matches = pointer_hash_matches();
    frozenset_untracks = frozenset_untracked();
}

/*** Compact dicts' tables (compact.h:le_dict_table_t) ***/

DEFINEVAR le_dict_table_t *le_dict_empty;
DEFINEVAR le_layout_t *le_dict_table_layouts[LE_LAYOUT_SLOTS_MAX + 1];

#define DICT_HEAD_WORDS \
    ((sizeof(le_dict_table_t) + sizeof(uintptr_t) - 1) / sizeof(uintptr_t))
#define DICT_PERTURB_SHIFT 5
#define DICT_USABLE(size) (((size) << 1) / 3)
#define DICT_GROWTH(t) ((t)->used * 3)

/* How CPython sizes a table it grows to hold 'minsize' (found at
   start-up): the smallest power of two from 8 up, or one more bit where
   calculate_log2_keysize computes the length of (minsize | 8) - 1 | 7 */
static bool dict_size_or_bits = false;
/* Where CPython grows a table of exact str keys to take another key (its
   keys kind, found at start-up): never; first, at any store of such a key
   (insertdict); or only as the key is added (insert_combined_dict) */
enum { UNICODE_NEVER, UNICODE_AT_STORE, UNICODE_AT_ADD };
static int dict_unicode_rule = UNICODE_NEVER;
/* the last version a table took (le_dict_table_t.version) */
static uint64_t dict_versions = 0;

static size_t
dict_size_for(Py_ssize_t minsize)
{
    size_t size = 8;
    if (dict_size_or_bits) {
        size_t m = (((size_t)minsize | 8) - 1) | 7;
        return (size_t)1 << (64 - __builtin_clzl(m));
    }
    while ((Py_ssize_t)size < minsize) size <<= 1;
    return size;
}

static size_t
dict_table_words(size_t size)
{
    return DICT_HEAD_WORDS + (size * sizeof(int32_t) + 7) / 8 +
           3 * DICT_USABLE(size);
}

/* an empty table of 'size' index slots; NULL with a MemoryError */
static le_dict_table_t *
dict_table_alloc(size_t size, uintptr_t unicode)
{
    size_t words = dict_table_words(size);
    le_dict_table_t *t;
    if (size > ((size_t)1 << 31)) {
        PyErr_NoMemory();
        return NULL;
    }
    t = array_take(words);
    if (t == NULL)
        return NULL;
    t->used = 0;
    t->nentries = 0;
    t->usable = (Py_ssize_t)DICT_USABLE(size);
    t->mask = size - 1;
    t->words = words;
    t->unicode = unicode;
    t->version = ++dict_versions;
    memset(t->indices, 0xff, size * sizeof(int32_t));
    t->hashes = (Py_hash_t *)((uintptr_t *)t + DICT_HEAD_WORDS +
                              (size * sizeof(int32_t) + 7) / 8);
    t->entries = (uintptr_t *)(t->hashes + DICT_USABLE(size));
    return t;
}

static void
dict_table_free(le_dict_table_t *t)
{
    if (t != NULL && t->words != 0)
        array_give(t, t->words);
}

/* the index slot a new entry of 'hash' takes: the first one empty or
   deleted on its probe (find_empty_slot) */
static size_t
dict_empty_slot(le_dict_table_t *t, Py_hash_t hash)
{
    size_t mask = t->mask, perturb = (size_t)hash, i = (size_t)hash & mask;
    while (t->indices[i] >= 0) {
        perturb >>= DICT_PERTURB_SHIFT;
        i = (i * 5 + perturb + 1) & mask;
    }
    return i;
}

/* entry key, value and hash appended to *pt, its references taken, the
   table first grown as CPython's insert grows it where full */
static int
dict_table_add(le_dict_table_t **pt, uintptr_t key, Py_hash_t hash,
               uintptr_t value);

/* *pt rebuilt in a table for 'minsize' (dictresize): its live entries in
   their order, keeping the str keys kind where 'unicode' */
static int
dict_table_resize(le_dict_table_t **pt, Py_ssize_t minsize, bool unicode)
{
    le_dict_table_t *old = *pt, *t;
    Py_ssize_t i, j = 0;
    t = dict_table_alloc(dict_size_for(minsize), unicode && old->unicode);
    if (t == NULL)
        return -1;
    for (i = 0; i < old->nentries; i++) {
        if (old->entries[2 * i] == 0)
            continue;
        t->hashes[j] = old->hashes[i];
        t->entries[2 * j] = old->entries[2 * i];
        t->entries[2 * j + 1] = old->entries[2 * i + 1];
        t->indices[dict_empty_slot(t, old->hashes[i])] = (int32_t)j;
        j++;
    }
    t->used = old->used;
    t->nentries = j;
    t->usable -= j;
    *pt = t;
    dict_table_free(old);
    return 0;
}

static inline bool
word_is_str(uintptr_t w)
{
    return word_type(w) == &PyUnicode_Type;
}

DEFINEFN uintptr_t
le_dict_resolve(uintptr_t w)
{
    le_compact_t *c;
    if (!(w & LE_COMPACT_TAG))
        return w;
    c = (le_compact_t *)(w - LE_COMPACT_TAG);
    return c->head & LE_COMPACT_TAG ? LE_COMPACT_POINTER(c->head) : w;
}

static int
dict_table_add(le_dict_table_t **pt, uintptr_t key, Py_hash_t hash,
               uintptr_t value)
{
    le_dict_table_t *t = *pt;
    Py_ssize_t n;
    bool str = word_is_str(key);
    if (t == le_dict_empty) {
        t = dict_table_alloc(8, str);
        if (t == NULL)
            return -1;
        *pt = t;
    }
    else {
        if (dict_unicode_rule == UNICODE_AT_ADD && t->unicode && !str &&
            dict_table_resize(pt, DICT_GROWTH(t), false) < 0)
            return -1;
        if ((*pt)->usable <= 0 &&
            dict_table_resize(pt, DICT_GROWTH(*pt), true) < 0)
            return -1;
        t = *pt;
    }
    n = t->nentries;
    t->version = ++dict_versions;
    t->indices[dict_empty_slot(t, hash)] = (int32_t)n;
    t->hashes[n] = hash;
    t->entries[2 * n] = key;
    t->entries[2 * n + 1] = value;
    word_ref(key);
    word_ref(value);
    t->usable--;
    t->nentries++;
    t->used++;
    if (!str)
        t->unicode = 0;
    return 0;
}

/* word w's reference let go */
static void
word_drop(uintptr_t w)
{
    if (w & LE_COMPACT_TAG)
        Le_DECREF(w);
    else
        Py_DECREF((PyObject *)w);
}

/* whether comparing object word w with == can run no Python: its type
   compares with CPython's own code for str, int, float, complex, bytes, or
   object's identity, or it is a real tuple of such items */
static bool
word_eq_plain(uintptr_t w, int depth)
{
    PyTypeObject *tp = word_type(w);
    richcmpfunc f = tp->tp_richcompare;
    Py_ssize_t i;
    PyObject *t;
    if (f == PyBaseObject_Type.tp_richcompare ||
        f == PyUnicode_Type.tp_richcompare ||
        f == PyLong_Type.tp_richcompare || f == PyFloat_Type.tp_richcompare ||
        f == PyComplex_Type.tp_richcompare || f == PyBytes_Type.tp_richcompare)
        return true;
    if (f != PyTuple_Type.tp_richcompare || depth > 4 ||
        (le_dict_resolve(w) & LE_COMPACT_TAG))
        return false;
    /* a tuple being made real has its items filled after this */
    t = (PyObject *)le_dict_resolve(w);
    for (i = 0; i < PyTuple_GET_SIZE(t); i++)
        if (PyTuple_GET_ITEM(t, i) == NULL ||
            !word_eq_plain((uintptr_t)PyTuple_GET_ITEM(t, i), depth + 1))
            return false;
    return true;
}

/* stored key a == key b, of equal hashes, not the same object: 1 or 0
   where no Python runs to tell, else -1 */
static int
dict_eq_plain(uintptr_t a, uintptr_t b)
{
    int r;
    if (!word_eq_plain(a, 0) || !word_eq_plain(b, 0))
        return -1;
    a = le_dict_resolve(a);
    b = le_dict_resolve(b);
    /* a block compares by identity alone */
    if ((a | b) & LE_COMPACT_TAG)
        return 0;
    r = PyObject_RichCompareBool((PyObject *)a, (PyObject *)b, Py_EQ);
    if (r < 0) {
        PyErr_Clear();
        return -1;
    }
    return r;
}

/* lookdict's probe for key, from the start or after the entry 'from'
   says it stopped at (compact.h:le_dict_lookup) */
static long
dict_probe(le_dict_table_t *t, uintptr_t key, Py_hash_t hash, long from)
{
    size_t mask = t->mask, perturb = (size_t)hash, i = (size_t)hash & mask;
    long step = 0;
    uintptr_t same = le_dict_resolve(key);
    if (from < -1) {
        long stopped = (long)(((uintptr_t)from >> 32) & 0x7FFFFFFF);
        for (; step <= stopped; step++) {
            perturb >>= DICT_PERTURB_SHIFT;
            i = (i * 5 + perturb + 1) & mask;
        }
    }
    for (;;) {
        int32_t ix = t->indices[i];
        if (ix == LE_DKIX_EMPTY)
            return -1;
        if (ix >= 0) {
            uintptr_t k = t->entries[2 * ix];
            if (k == key || le_dict_resolve(k) == same)
                return ix;
            if (t->hashes[ix] == hash) {
                int r = dict_eq_plain(k, key);
                if (r > 0)
                    return ix;
                if (r < 0)
                    return (long)(((uintptr_t)1 << 63) |
                                  ((uintptr_t)step << 32) | (uint32_t)ix);
            }
        }
        perturb >>= DICT_PERTURB_SHIFT;
        i = (i * 5 + perturb + 1) & mask;
        step++;
    }
}

/* the table CPython presizes for n keys made at once
   (_PyDict_NewPresized): its empty keys up to what its first table holds */
static le_dict_table_t *
dict_table_presized(Py_ssize_t n)
{
    if (n <= (Py_ssize_t)DICT_USABLE(8))
        return le_dict_empty;
    return dict_table_alloc(dict_size_for((n * 3 + 1) / 2), true);
}

DEFINEFN le_compact_t *
le_dict_new(le_layout_t *layout, long presize)
{
    le_dict_table_t *t = dict_table_presized(presize);
    le_compact_t *c = t == NULL ? NULL : LeBlock_New(layout);
    if (c != NULL)
        c->slots[0] = (uintptr_t)t;
    else
        dict_table_free(t);
    return c;
}

#if ALL_CHECKS
/* a dict's whole check, as each operation on it begins: only while it is
   small, as a big one built a key at a time would take the square of its
   size */
static void
dict_verify(le_compact_t *c, const char *op)
{
    if ((c->head & LE_COMPACT_TAG) || LE_DICT_TABLE(c)->used <= 256)
        le_verify_block(c, op);
}
#endif

DEFINEFN long
le_dict_lookup(le_compact_t *c, uintptr_t key, Py_hash_t hash, long from)
{
    LE_VERIFY(dict_verify(c, "dict lookup"));
    return dict_probe(LE_DICT_TABLE(c), key, hash, from);
}

DEFINEFN long
le_dict_lookup_store(le_compact_t *c, uintptr_t key, Py_hash_t hash, long from)
{
    le_dict_table_t *t = LE_DICT_TABLE(c);
    LE_VERIFY(dict_verify(c, "dict lookup"));
    if (from == 0 && dict_unicode_rule == UNICODE_AT_STORE && t->unicode &&
        t != le_dict_empty && !word_is_str(key)) {
        if (dict_table_resize(&t, DICT_GROWTH(t), false) < 0)
            return -3;
        c->slots[0] = (uintptr_t)t;
    }
    return dict_probe(t, key, hash, from);
}

DEFINEFN int
le_dict_insert(le_compact_t *c, uintptr_t key, Py_hash_t hash, uintptr_t value)
{
    le_dict_table_t *t = LE_DICT_TABLE(c);
    int r;
    LE_VERIFY(dict_verify(c, "dict insert"));
    r = dict_table_add(&t, key, hash, value);
    c->slots[0] = (uintptr_t)t;
    return r;
}

DEFINEFN void
le_dict_replace(le_compact_t *c, long ix, uintptr_t value)
{
    le_dict_table_t *t = LE_DICT_TABLE(c);
    uintptr_t old = t->entries[2 * ix + 1];
    LE_VERIFY(dict_verify(c, "dict replace"));
    word_ref(value);
    t->entries[2 * ix + 1] = value;
    word_drop(old);
}

DEFINEFN void
le_dict_word_drop(uintptr_t w)
{
    word_drop(w);
}

DEFINEFN bool
le_dict_store_grows(void)
{
    return dict_unicode_rule == UNICODE_AT_STORE;
}

/* entry ix taken out of t as delitem_common does: its index slot marked
   deleted (found by lookdict_index), its key's word in *pkey and its
   value's returned, with their references */
static uintptr_t
dict_table_take(le_dict_table_t *t, long ix, uintptr_t *pkey)
{
    Py_hash_t hash = t->hashes[ix];
    size_t mask = t->mask, perturb = (size_t)hash, i = (size_t)hash & mask;
    uintptr_t value;
    while (t->indices[i] != ix) {
        perturb >>= DICT_PERTURB_SHIFT;
        i = (i * 5 + perturb + 1) & mask;
    }
    t->indices[i] = LE_DKIX_DUMMY;
    t->version = ++dict_versions;
    *pkey = t->entries[2 * ix];
    value = t->entries[2 * ix + 1];
    t->entries[2 * ix] = 0;
    t->entries[2 * ix + 1] = 0;
    t->used--;
    return value;
}

DEFINEFN uintptr_t
le_dict_pop(le_compact_t *c, long ix)
{
    uintptr_t key, value;
    LE_VERIFY(dict_verify(c, "dict pop"));
    value = dict_table_take(LE_DICT_TABLE(c), ix, &key);
    word_drop(key);
    return value;
}

DEFINEFN void
le_dict_delete(le_compact_t *c, long ix)
{
    word_drop(le_dict_pop(c, ix));
}

DEFINEFN long
le_dict_next(le_compact_t *c, long i)
{
    le_dict_table_t *t = LE_DICT_TABLE(c);
    LE_VERIFY(dict_verify(c, "dict next"));
    if (LAYOUT_OF(c)->shared != NULL)
        return i < LE_DICT_SHARED(c)->used ? i : -1;
    for (; i < t->nentries; i++)
        if (t->entries[2 * i + 1] != 0)
            return i;
    return -1;
}

/* The table CPython gives the keys and values of shaped block c of
   layout l: a display of its first l->order keys presized for them, then
   the others added, raw values boxed. */
DEFINEFN int
le_dict_to_table(le_compact_t *c, le_layout_t *to)
{
    le_layout_t *l = LAYOUT_OF(c);
    Py_ssize_t made = (Py_ssize_t)l->order, s, n = PyTuple_GET_SIZE(l->keys);
    le_dict_table_t *t;
    uintptr_t values[LE_LAYOUT_SLOTS_MAX];
    LE_VERIFY(le_verify_block(c, "dict to table"));
    t = dict_table_presized(made);
    if (t == NULL)
        return -1;
    for (s = 0; s < n; s++) {
        int kind = l->kinds[s];
        values[s] = LE_SLOT_HOLDS(kind) && c->slots[s] != 0
                        ? c->slots[s]
                        : (uintptr_t)slot_value(kind, c->slots[s], NULL);
        if (values[s] == 0)
            goto fail;
    }
    for (s = 0; s < n; s++) {
        PyObject *key = PyTuple_GET_ITEM(l->keys, s);
        if (dict_table_add(&t, (uintptr_t)key, PyObject_Hash(key), values[s]) <
            0)
            goto undo;
    }
    /* the table took its own references: the slots' and boxes' go */
    for (s = 0; s < n; s++) word_drop(values[s]);
    c->head = (c->head & ~(uintptr_t)0xFFFFFFFF) | (uintptr_t)to;
    c->slots[0] = (uintptr_t)t;
    for (s = 1; s < l->nslots; s++) c->slots[s] = 0;
    return 0;
undo:
    for (s = 0; t != le_dict_empty && s < 2 * t->nentries; s++)
        word_drop(t->entries[s]);
    s = n;
fail:
    while (s-- > 0)
        if (values[s] != c->slots[s])
            word_drop(values[s]);
    dict_table_free(t);
    return -1;
}

/* the real dict of table block c, given its entries in order with their
   hashes */
/* whether entry i's key may run Python to compare with another key of
   its hash, which CPython compared when it was stored and the table did
   without */
static bool
dict_entry_compares(le_dict_table_t *t, Py_ssize_t i)
{
    Py_hash_t hash = t->hashes[i];
    size_t perturb = (size_t)hash, j = (size_t)hash & t->mask;
    if (word_eq_plain(t->entries[2 * i], 0))
        return false;
    for (;;) {
        int32_t ix = t->indices[j];
        if (ix == LE_DKIX_EMPTY)
            return false;
        if (ix >= 0 && ix != i && t->hashes[ix] == hash)
            return true;
        perturb >>= DICT_PERTURB_SHIFT;
        j = (j * 5 + perturb + 1) & t->mask;
    }
}

/* A stand-in for a deleted entry, put in where its key was and deleted
   once the real dict is filled, so that the entries after it keep their
   places: a new str where the table holds only str keys, else a new
   object(); either is equal to no other key. */
static PyObject *
dict_hole(PyObject *face, bool str)
{
    static Py_ssize_t made = 0;
    PyObject *h;
    if (!str)
        return PyBaseObject_Type.tp_alloc(&PyBaseObject_Type, 0);
    for (;;) {
        int in;
        h = PyUnicode_FromFormat("%c%zd", 0, made++);
        if (h == NULL)
            return NULL;
        in = PyDict_Contains(face, h);
        if (in == 0)
            return h;
        Py_DECREF(h);
        if (in < 0)
            return NULL;
    }
}

/* the first entry after i whose key compares by C alone, or -1 */
static Py_ssize_t
dict_plain_after(le_dict_table_t *t, Py_ssize_t i)
{
    for (i++; i < t->nentries; i++)
        if (t->entries[2 * i] != 0 && word_eq_plain(t->entries[2 * i], 0))
            return i;
    return -1;
}

/* The real dict, filled in entry order, a deleted entry's place held by a
   stand-in and deleted. Where the real dict is already its full size, the
   stand-in is a key put in later, put in and deleted at once; else it is
   new (dict_hole), deleted once all are in, as growing the real dict drops
   what is deleted. A key that would run Python to
   compare with another of its hash is put in first as a stand-in, a new
   object(), which compares by identity alone, and then put in its entry's
   place: filling runs no __eq__ the table didn't. Nothing is deleted while
   it fills, so the real dict's entries are in the order put in. */
static int
dict_table_fill(le_compact_t *c, le_layout_t *l, PyObject *face, le_fill_t *f)
{
    le_dict_table_t *t = LE_DICT_TABLE(c);
    Py_ssize_t i, m = 0;
    /* the keys stood in for, and their places */
    PyObject **held = NULL, *holes = NULL;
    Py_ssize_t *at = NULL;
    int r = 0;
    bool sized =
        t->mask + 1 == 8 ||
        le_dict_size((le_dictkeys_t *)((PyDictObject *)face)->ma_keys) ==
            (Py_ssize_t)(t->mask + 1);
    Py_ssize_t end = t->nentries;
    (void)l;
    /* deleted entries after the last live one hold no place that shows */
    while (end > 0 && t->entries[2 * (end - 1)] == 0) end--;
    for (i = 0; r == 0 && i < end; i++) {
        PyObject *key, *value, *put;
        Py_ssize_t later;
        if (t->entries[2 * i] == 0 && sized &&
            (later = dict_plain_after(t, i)) >= 0) {
            put = slot_value(LE_SLOT_OBJECT, t->entries[2 * later], f);
            r = put == NULL ||
                        _PyDict_SetItem_KnownHash(face, put, Py_None,
                                                  t->hashes[later]) < 0 ||
                        PyDict_DelItem(face, put) < 0
                    ? -1
                    : 0;
            Py_XDECREF(put);
            continue;
        }
        if (t->entries[2 * i] == 0) {
            put = dict_hole(face, t->unicode != 0);
            if (holes == NULL && put != NULL)
                holes = PyList_New(0);
            r = put == NULL || holes == NULL ||
                        PyList_Append(holes, put) < 0 ||
                        PyDict_SetItem(face, put, Py_None) < 0
                    ? -1
                    : 0;
            Py_XDECREF(put);
            continue;
        }
        key = slot_value(LE_SLOT_OBJECT, t->entries[2 * i], f);
        if (key == NULL) {
            r = -1;
            break;
        }
        put = key;
        if (dict_entry_compares(t, i)) {
            if (held == NULL) {
                held = PyMem_New(PyObject *, t->nentries);
                at = PyMem_New(Py_ssize_t, t->nentries);
            }
            put = held == NULL || at == NULL
                      ? NULL
                      : PyBaseObject_Type.tp_alloc(&PyBaseObject_Type, 0);
            if (put == NULL) {
                Py_DECREF(key);
                PyErr_NoMemory();
                r = -1;
                break;
            }
            Py_INCREF(key);
            held[m] = key;
            at[m++] = i;
        }
        value = slot_value(LE_SLOT_OBJECT, t->entries[2 * i + 1], f);
        r = value == NULL
                ? -1
                : _PyDict_SetItem_KnownHash(face, put, value, t->hashes[i]);
        if (put != key)
            Py_DECREF(put);
        Py_DECREF(key);
        Py_XDECREF(value);
    }
    for (i = 0; i < m; i++) {
        if (r == 0) {
            le_dictkeys_t *keys =
                (le_dictkeys_t *)((PyDictObject *)face)->ma_keys;
            PyObject **slot = le_dict_key_slot(keys, at[i]), *old = *slot;
            *slot = held[i];
            Py_DECREF(old);
        }
        else
            Py_DECREF(held[i]);
    }
    if (holes != NULL)
        for (i = 0; r == 0 && i < PyList_GET_SIZE(holes); i++)
            r = PyDict_DelItem(face, PyList_GET_ITEM(holes, i));
    Py_XDECREF(holes);
    PyMem_Free(held);
    PyMem_Free(at);
    return r;
}

/* _PyDict_NewPresized, where exported: an empty dict of general keys of
   the size it presizes for */
static PyObject *(*dict_new_presized)(Py_ssize_t);

/* The real dict, empty, its table already of the size of c's where
   that is past the first and its keys are general: filling it then
   leaves it CPython's size, not the size its entries alone grow it to. A
   table of str keys may come out smaller. */
static PyObject *
dict_table_face(le_compact_t *c, le_layout_t *l)
{
    le_dict_table_t *t = LE_DICT_TABLE(c);
    size_t size = t->mask + 1;
    PyObject *d;
    (void)l;
    if (dict_new_presized == NULL || size <= 8 ||
        (t->unicode && dict_unicode_rule != UNICODE_NEVER))
        return PyDict_New();
    d = dict_new_presized((Py_ssize_t)DICT_USABLE(size));
    if (d == NULL ||
        le_dict_size((le_dictkeys_t *)((PyDictObject *)d)->ma_keys) ==
            (Py_ssize_t)size)
        return d;
    Py_DECREF(d);
    return PyDict_New();
}

#if ALL_CHECKS
static void
dict_table_check(le_compact_t *c, le_layout_t *l, const char *op);
#endif

static const le_storage_t dict_table_storage = {
    .movable = true,
    .var = LE_VAR_DICT,
    .face = dict_table_face,
    .fill = dict_table_fill,
#if ALL_CHECKS
    .check = dict_table_check,
#endif
};

/* the size and entries a real dict has after inserting 'n' keys (strs
   where 'strs', else ints) and deleting all but the first and last
   'keep', then inserting 'key' */
static bool
dict_real_shape(Py_ssize_t n, Py_ssize_t keep, bool strs, PyObject *key,
                Py_ssize_t *size, Py_ssize_t *nentries)
{
    PyObject *d = PyDict_New(), *k;
    Py_ssize_t i;
    bool ok = d != NULL;
    for (i = 0; ok && i < n; i++) {
        k = strs ? PyUnicode_FromFormat("k%zd", i) : PyLong_FromSsize_t(i);
        ok = k != NULL && PyDict_SetItem(d, k, Py_None) == 0;
        if (ok && i >= keep && i < n - keep)
            ok = PyDict_DelItem(d, k) == 0;
        Py_XDECREF(k);
    }
    ok = ok && PyDict_SetItem(d, key, Py_None) == 0;
    if (ok) {
        le_dictkeys_t *keys = (le_dictkeys_t *)((PyDictObject *)d)->ma_keys;
        *size = le_dict_size(keys);
        *nentries = keys->dk_nentries;
    }
    Py_XDECREF(d);
    PyErr_Clear();
    return ok;
}

/* CPython's rules for growing a dict found by growing real ones
   (dict_size_or_bits, dict_unicode_rule), then a table filled and emptied
   in many ways checked against a real dict: the same size, entries and
   order */
static bool
dict_rule_matches(void)
{
    PyObject *one = PyLong_FromLong(1), *a = PyUnicode_FromString("k0");
    PyObject *sub = NULL, *d = NULL, *it = NULL, *k;
    PyTypeObject *t;
    Py_ssize_t size, nentries, i;
    le_dict_table_t *table = le_dict_empty;
    bool ok = one != NULL && a != NULL;
    /* 5 entries, 1 live: grown for 3 */
    ok = ok && dict_real_shape(5, 1, false, one, &size, &nentries);
    if (ok)
        dict_size_or_bits = size == 16;
    ok = ok && dict_size_for(3) == (size_t)size;
    /* str keys and a hole, then an int */
    ok = ok && dict_real_shape(3, 1, true, one, &size, &nentries);
    if (ok && nentries == 4)
        dict_unicode_rule = UNICODE_NEVER;
    else if (ok && nentries == 3)
        dict_unicode_rule = UNICODE_AT_ADD;
    else
        ok = false;
    /* the same, then a str subclass equal to a str key there */
    t = (PyTypeObject *)PyObject_CallFunction((PyObject *)&PyType_Type,
                                              "s(O){}", "S", &PyUnicode_Type);
    sub = t == NULL ? NULL : PyObject_CallFunction((PyObject *)t, "s", "k0");
    /* t is held for good: a class is in reference cycles, which dropping
       it would leave to the user's next gc.collect() */
    if (ok && dict_unicode_rule == UNICODE_AT_ADD) {
        ok = sub != NULL && dict_real_shape(3, 1, true, sub, &size, &nentries);
        if (ok && nentries == 2)
            dict_unicode_rule = UNICODE_AT_STORE;
        else if (!ok || nentries != 3)
            ok = false;
    }
    /* many keys of both kinds added and deleted, against a real dict */
    d = PyDict_New();
    ok = ok && d != NULL;
    for (i = 0; ok && i < 3000; i++) {
        long v = (i * 2654435761L) % 1000;
        Py_hash_t h;
        long ix;
        k = i % 7 == 3 ? PyUnicode_FromFormat("s%ld", v % 50)
                       : PyLong_FromLong(v % 300 - 100);
        h = k == NULL ? -1 : PyObject_Hash(k);
        ok = h != -1;
        if (!ok)
            break;
        ix = dict_probe(table, (uintptr_t)k, h, 0);
        if (i % 3 == 2 && ix >= 0) {
            uintptr_t key, value = dict_table_take(table, ix, &key);
            Py_DECREF((PyObject *)key);
            Py_DECREF((PyObject *)value);
            ok = PyDict_DelItem(d, k) == 0;
        }
        else if (ix < 0) {
            ok = ix == -1 &&
                 dict_table_add(&table, (uintptr_t)k, h, (uintptr_t)k) == 0 &&
                 PyDict_SetItem(d, k, k) == 0;
        }
        Py_DECREF(k);
    }
    if (ok) {
        le_dictkeys_t *keys = (le_dictkeys_t *)((PyDictObject *)d)->ma_keys;
        ok = le_dict_size(keys) == (Py_ssize_t)table->mask + 1 &&
             keys->dk_nentries == table->nentries &&
             PyDict_GET_SIZE(d) == table->used &&
             (it = PyObject_GetIter(d)) != NULL;
    }
    i = 0;
    while (ok && (k = PyIter_Next(it)) != NULL) {
        while (i < table->nentries && table->entries[2 * i] == 0) i++;
        ok = i < table->nentries && (uintptr_t)k == table->entries[2 * i];
        i++;
        Py_DECREF(k);
    }
    if (table != le_dict_empty) {
        for (i = 0; i < 2 * table->nentries; i++)
            if (table->entries[i] != 0)
                Py_DECREF((PyObject *)table->entries[i]);
        dict_table_free(table);
    }
    Py_XDECREF(it);
    Py_XDECREF(d);
    Py_XDECREF(sub);
    Py_XDECREF(a);
    Py_XDECREF(one);
    PyErr_Clear();
    return ok;
}

DEFINEFN void
le_compact_dict_init(void)
{
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    int room;
    le_dict_empty = array_take(DICT_HEAD_WORDS + 1);
    if (le_dict_empty == NULL) {
        PyErr_Clear();
        return;
    }
    memset(le_dict_empty, 0, (DICT_HEAD_WORDS + 1) * sizeof(uintptr_t));
    dict_new_presized = (PyObject * (*)(Py_ssize_t))
        dlsym(RTLD_DEFAULT, "_PyDict_NewPresized");
    le_dict_empty->indices[0] = LE_DKIX_EMPTY;
    le_dict_empty->unicode = 1;
    if (!dict_rule_matches()) {
#if ALL_CHECKS
        fprintf(stderr,
                "lejit: dict tables differ from CPython's here: "
                "dicts with keys known at run time stay real\n");
#endif
        return;
    }
    memset(kinds, LE_SLOT_UNSET, sizeof(kinds));
    /* the table's address */
    kinds[0] = LE_SLOT_INT;
    for (room = 1; room <= LE_LAYOUT_SLOTS_MAX; room++) {
        le_dict_table_layouts[room] =
            layout_of(&PyDict_Type, room, 0, kinds, NULL);
        if (le_dict_table_layouts[room] == NULL) {
            PyErr_Clear();
            memset(le_dict_table_layouts, 0, sizeof(le_dict_table_layouts));
            return;
        }
    }
}

/*** The shared-keys form (compact.h:le_dict_keys_t) ***/

#define SHARED_HEAD_WORDS \
    ((sizeof(le_dict_shared_t) + sizeof(uintptr_t) - 1) / sizeof(uintptr_t))
#define SHARED_WORDS(room) (SHARED_HEAD_WORDS + 2 * (size_t)(room))
/* the table form's code reads these of a shared dict as of a table */
_Static_assert(offsetof(le_dict_shared_t, used) ==
                       offsetof(le_dict_table_t, used) &&
                   offsetof(le_dict_shared_t, nentries) ==
                       offsetof(le_dict_table_t, nentries) &&
                   offsetof(le_dict_shared_t, entries) ==
                       offsetof(le_dict_table_t, entries),
               "a shared dict's entries are found as a table's");
/* the entries of a shared dict that holds none any more (made real) */
static le_dict_shared_t shared_none;

/* Free-threaded builds change a keys object under this lock */
/* exact strs a and b, ready, equal */
static inline bool
shared_str_same(PyObject *a, PyObject *b)
{
    return a == b || le_unicode_eq(a, b);
}

/*** Str blocks (compact.h:le_str_block_new) ***/

/* the layout of str blocks of each size in words, made as first wanted */
#define STR_BLOCK_WORDS_MAX ((LE_STR_BLOCK_BYTES_MAX - 24) / 8)
static le_layout_t *str_layouts[STR_BLOCK_WORDS_MAX + 1];
/* the count word every block's str has: an immortal's, or a large one */
static Py_ssize_t str_pinned_count;

static PyObject *
str_block_real(le_compact_t *c);

/* a str block's words are its own (str_block_ops): no part, no face to
   fill */
static const le_storage_t str_storage = {.slots = false};

static void
str_block_refs(le_compact_t *c, void (*give)(PyObject *))
{
    (void)c;
    (void)give;
}

static void
str_block_close(le_compact_t *c)
{
    (void)c;
}

static const le_block_ops_t str_block_ops = {str_block_refs, str_block_close,
                                             str_block_real};

/* the words a str of 'len' characters of 'kind' takes in a block, after
   its head, count and id: CPython's compact header, the characters and
   their NUL */
static inline Py_ssize_t
str_block_words(Py_ssize_t len, int kind, bool ascii)
{
    size_t header =
        ascii ? sizeof(PyASCIIObject) : sizeof(PyCompactUnicodeObject);
    return (Py_ssize_t)((header + (size_t)(len + 1) * kind + 7) / 8);
}

DEFINEFN bool
le_str_block_fits(Py_ssize_t len, Py_UCS4 maxchar)
{
    int kind = maxchar < 256 ? 1 : maxchar < 65536 ? 2 : 4;
    return len >= 0 && len <= LE_STR_BLOCK_BYTES_MAX &&
           str_block_words(len, kind, maxchar < 128) <= STR_BLOCK_WORDS_MAX;
}

static le_layout_t *
str_layout(Py_ssize_t nwords)
{
    le_layout_t *l = str_layouts[nwords];
    if (l != NULL)
        return l;
    if (str_pinned_count == 0) {
#if LE_HAS_IMMORTAL_OBJECTS
        str_pinned_count = Py_None->ob_refcnt;
#else
        str_pinned_count = PY_SSIZE_T_MAX / 2;
#endif
    }
    l = le_layout_words(&PyUnicode_Type, nwords, &str_block_ops);
    if (l == NULL)
        return NULL;
    /* it holds no reference and nothing runs as it goes */
    l->closes = false;
    l->raw = block_size(l);
    str_layouts[nwords] = l;
    return l;
}

DEFINEFN le_compact_t *
le_str_block_new(Py_ssize_t len, Py_UCS4 maxchar)
{
    int kind = maxchar < 256 ? 1 : maxchar < 65536 ? 2 : 4;
    bool ascii = maxchar < 128;
    le_layout_t *l;
    le_compact_t *c;
    PyASCIIObject *s;
    void *data;
    if (!le_str_block_fits(len, maxchar)) {
        PyErr_NoMemory();
        return NULL;
    }
    if ((l = str_layout(str_block_words(len, kind, ascii))) == NULL)
        return NULL;
    if (!heap_ready)
        heap_init();
    if ((c = le_block_alloc(l->cls)) == NULL)
        return NULL;
    c->id = 0;
    c->head = (uintptr_t)l;
    c->meta = 1;
    s = (PyASCIIObject *)LE_STR_FACE(c);
    /* as PyUnicode_New writes a compact str's header */
    memset(s, 0,
           ascii ? sizeof(PyASCIIObject) : sizeof(PyCompactUnicodeObject));
    ((PyObject *)s)->ob_refcnt = str_pinned_count;
    ((PyObject *)s)->ob_type = &PyUnicode_Type;
    s->length = len;
    s->hash = -1;
    s->state.kind = kind;
    s->state.compact = 1;
    s->state.ascii = ascii;
#if LE_HAS_STR_WSTR
    s->state.ready = 1;
#endif
    data = ascii ? (void *)(s + 1) : (void *)((PyCompactUnicodeObject *)s + 1);
#if LE_HAS_STR_WSTR
    /* a wchar_t form shares the characters where it is as wide */
    if (kind == sizeof(wchar_t)) {
        s->wstr = (wchar_t *)data;
        ((PyCompactUnicodeObject *)s)->wstr_length = len;
    }
#endif
    PyUnicode_WRITE(kind, data, len, 0);
    return c;
}

/* block c's real object: a copy of its str, its hash kept */
static PyObject *
str_block_real(le_compact_t *c)
{
    PyObject *s = LE_STR_FACE(c), *r;
    Py_ssize_t len = PyUnicode_GET_LENGTH(s);
    int kind = PyUnicode_KIND(s);
    r = PyUnicode_New(len, PyUnicode_IS_ASCII(s) ? 127
                           : kind == 1           ? 255
                           : kind == 2           ? 65535
                                                 : 0x10FFFF);
    if (r == NULL)
        return NULL;
    memcpy(PyUnicode_DATA(r), PyUnicode_DATA(s), (size_t)len * kind);
    ((PyASCIIObject *)r)->hash = ((PyASCIIObject *)s)->hash;
    return r;
}

/*** The str table (compact.h:le_str_kept) ***/

#ifdef Py_GIL_DISABLED
static PyMutex shared_lock;
#define SHARED_LOCK() PyMutex_Lock(&shared_lock)
#define SHARED_UNLOCK() PyMutex_Unlock(&shared_lock)
#else
#define SHARED_LOCK() ((void)0)
#define SHARED_UNLOCK() ((void)0)
#endif

/* One str for each short Latin-1 str seen recently: those compiled code
   kept, the str constants it names, and the keys of keys objects and of
   C code giving keys as bytes; so equal strs are one object while the
   table holds it, hashed once and made real once. Each entry is a word,
   a real str or a str block, tagged, which the table holds a reference
   to. Direct-mapped by a cheap hash of the characters, as orjson's key
   cache is: an entry taking a slot lets go of the one there. */
#define STR_TABLE_SIZE 1024
static uintptr_t str_table[STR_TABLE_SIZE];

static inline size_t
str_table_slot(const Py_UCS1 *s, Py_ssize_t n)
{
    uint64_t h = (uint64_t)n * 0x9E3779B97F4A7C15ull, x;
    for (; n >= 8; n -= 8, s += 8) {
        memcpy(&x, s, 8);
        h = (h ^ x) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    }
    for (x = 0; n > 0; n--) x = (x << 8) | s[n - 1];
    h = (h ^ x) * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 54) & (STR_TABLE_SIZE - 1);
}

/* the str word w stands for, read in place */
static inline PyObject *
str_word_face(uintptr_t w)
{
    return w & LE_COMPACT_TAG
               ? LE_STR_FACE((le_compact_t *)(w - LE_COMPACT_TAG))
               : (PyObject *)w;
}

/* the entry at slot i where it is the n Latin-1 characters at s, else 0 */
static inline uintptr_t
str_table_match(size_t i, const Py_UCS1 *s, Py_ssize_t n)
{
    uintptr_t w = str_table[i];
    PyObject *o;
    if (w == 0)
        return 0;
    o = str_word_face(w);
    return PyUnicode_GET_LENGTH(o) == n && PyUnicode_KIND(o) == 1 &&
                   memcmp(PyUnicode_DATA(o), s, n) == 0
               ? w
               : 0;
}

/* slot i's entry replaced by w, whose reference the table takes */
static inline void
str_table_put(size_t i, uintptr_t w)
{
    uintptr_t old = str_table[i];
    str_table[i] = w;
    if (old & LE_COMPACT_TAG)
        Le_DECREF(old);
    else if (old != 0)
        Py_DECREF((PyObject *)old);
}

/* the word w, a new reference */
static inline uintptr_t
str_word_ref(uintptr_t w)
{
    if (w & LE_COMPACT_TAG)
        le_compact_count(w);
    else
        Py_INCREF((PyObject *)w);
    return w;
}

DEFINEFN uintptr_t
le_str_kept(le_compact_t *b)
{
    PyObject *s = LE_STR_FACE(b);
    Py_ssize_t n = PyUnicode_GET_LENGTH(s);
    const Py_UCS1 *data;
    uintptr_t w;
    size_t i;
    if (PyUnicode_KIND(s) != 1 || n < LE_STR_TABLE_LEN_MIN ||
        n > LE_STR_TABLE_LEN_MAX) {
        LE_STAT(le_stat_str_blocks[0]++);
        return (uintptr_t)b | LE_COMPACT_TAG;
    }
    data = PyUnicode_1BYTE_DATA(s);
    SHARED_LOCK();
    i = str_table_slot(data, n);
    if ((w = str_table_match(i, data, n)) != 0) {
        LE_STAT(le_stat_str_blocks[1]++);
        w = str_word_ref(w);
        SHARED_UNLOCK();
        /* nothing but this frame saw b */
        b->meta = 0;
        block_release(b, LAYOUT_OF(b));
        return w;
    }
    LE_STAT(le_stat_str_blocks[0]++);
    b->meta++;
    str_table_put(i, (uintptr_t)b | LE_COMPACT_TAG);
    SHARED_UNLOCK();
    return (uintptr_t)b | LE_COMPACT_TAG;
}

DEFINEFN void
le_str_table_seed(PyObject *s)
{
    Py_ssize_t n;
    size_t i;
    if (!PyUnicode_CheckExact(s) || !PyUnicode_IS_COMPACT(s) ||
        PyUnicode_KIND(s) != 1 ||
        (n = PyUnicode_GET_LENGTH(s)) < LE_STR_TABLE_LEN_MIN ||
        n > LE_STR_TABLE_LEN_MAX)
        return;
    SHARED_LOCK();
    i = str_table_slot(PyUnicode_1BYTE_DATA(s), n);
    if (str_table[i] != (uintptr_t)s) {
        Py_INCREF(s);
        str_table_put(i, (uintptr_t)s);
    }
    SHARED_UNLOCK();
}

/* the real str of the n Latin-1 characters at s, at most KEY_LEN_MAX:
   the table's, made real where it is a block; else made, hashed, and
   kept in the table. Borrowed; NULL with an exception. For keys, whose
   hash is wanted. */
#define KEY_LEN_MAX 64
static PyObject *
str_table_real(const Py_UCS1 *s, Py_ssize_t n, Py_UCS4 maxchar)
{
    size_t i = str_table_slot(s, n);
    uintptr_t w = str_table_match(i, s, n);
    PyObject *k;
    if (w != 0 && !(w & LE_COMPACT_TAG))
        return (PyObject *)w;
    if (w != 0) {
        /* the block holds its real object from now on */
        if ((k = le_compact_real((le_compact_t *)(w - LE_COMPACT_TAG))) ==
            NULL)
            return NULL;
        Py_DECREF(k);
        return k;
    }
    if ((k = PyUnicode_New(n, maxchar)) == NULL)
        return NULL;
    memcpy(PyUnicode_DATA(k), s, n);
    if (PyObject_Hash(k) == -1) {
        Py_DECREF(k);
        return NULL;
    }
    str_table_put(i, (uintptr_t)k);
    return k;
}

static inline bool
bytes_ascii(const char *s, Py_ssize_t n)
{
    uint64_t x, any = 0;
    for (; n >= 8; n -= 8, s += 8) {
        memcpy(&x, s, 8);
        any |= x;
    }
    while (n-- > 0) any |= (unsigned char)*s++;
    return !(any & 0x8080808080808080ull);
}

DEFINEFN PyObject *
le_key_utf8(const char *s, Py_ssize_t n)
{
    PyObject *k;
    if (n >= 2 && n <= KEY_LEN_MAX && bytes_ascii(s, n)) {
        SHARED_LOCK();
        k = str_table_real((const Py_UCS1 *)s, n, 127);
        Py_XINCREF(k);
        SHARED_UNLOCK();
        return k;
    }
    return PyUnicode_DecodeUTF8(s, n, NULL);
}

/* the index slot a new entry of 'hash' takes in k's index */
static size_t
keys_slot(le_dict_keys_t *k, Py_hash_t hash)
{
    size_t perturb = (size_t)hash, i = (size_t)hash & k->mask;
    while (k->index[i] >= 0) {
        perturb >>= DICT_PERTURB_SHIFT;
        i = (i * 5 + perturb + 1) & k->mask;
    }
    return i;
}

static Py_ssize_t
keys_find(le_dict_keys_t *k, PyObject *key, Py_hash_t hash)
{
    size_t perturb = (size_t)hash, i = (size_t)hash & k->mask;
    for (;;) {
        int32_t e = k->index[i];
        if (e < 0)
            return -1;
        if (k->hashes[e] == hash && shared_str_same(k->keys[e], key))
            return e;
        perturb >>= DICT_PERTURB_SHIFT;
        i = (i * 5 + perturb + 1) & k->mask;
    }
}

/* k's arrays grown to 'room' keys, its index rebuilt; the current
   layout's formats copied into a new array, which replaces its own, or,
   where it has none yet, goes in *prk; -1 with a MemoryError */
static int
keys_grow(le_dict_keys_t *k, Py_ssize_t room, unsigned char **prk)
{
    size_t size = 8;
    Py_ssize_t e, n = k->nentries;
    PyObject **keys = PyMem_Malloc(room * sizeof(*keys));
    Py_hash_t *hashes = PyMem_Malloc(room * sizeof(*hashes));
    unsigned char *rk = PyMem_Malloc(2 * room);
    int32_t *index;
    while (size < 2 * (size_t)room) size <<= 1;
    index = PyMem_Malloc(size * sizeof(*index));
    if (keys == NULL || hashes == NULL || rk == NULL || index == NULL) {
        PyMem_Free(keys);
        PyMem_Free(hashes);
        PyMem_Free(rk);
        PyMem_Free(index);
        PyErr_NoMemory();
        return -1;
    }
    if (n > 0) {
        memcpy(keys, k->keys, n * sizeof(*keys));
        memcpy(hashes, k->hashes, n * sizeof(*hashes));
    }
    memset(rk, LE_SLOT_UNSET, 2 * room);
    if (k->layout != NULL)
        memcpy(rk, k->layout->rkinds, 2 * n);
    memset(index, 0xff, size * sizeof(*index));
    PyMem_Free(k->keys);
    PyMem_Free(k->hashes);
    PyMem_Free(k->index);
    k->keys = keys;
    k->hashes = hashes;
    k->index = index;
    k->mask = size - 1;
    k->room = room;
    for (e = 0; e < n; e++) k->index[keys_slot(k, hashes[e])] = (int32_t)e;
    if (k->layout != NULL) {
        PyMem_Free(k->layout->rkinds);
        k->layout->rkinds = rk;
    }
    else
        *prk = rk;
    return 0;
}

static const le_storage_t dict_shared_storage;

/* a new layout of keys object k, of entry formats rk (taken); NULL with
   a MemoryError */
static le_layout_t *
shared_layout(le_dict_keys_t *k, unsigned char *rk)
{
    le_layout_t *l = layout_alloc();
    if (l == NULL) {
        PyMem_Free(rk);
        PyErr_NoMemory();
        return NULL;
    }
    memset(l, 0, sizeof(*l));
    l->tp = &PyDict_Type;
    l->nslots = 1;
    l->storage = &dict_shared_storage;
    if ((l->cls = le_block_class(block_size(l) * sizeof(uintptr_t))) == NULL) {
        PyMem_Free(rk);
        return NULL;
    }
    memset(l->kinds, LE_SLOT_UNSET, sizeof(l->kinds));
    /* the entries' address */
    l->kinds[0] = LE_SLOT_INT;
    l->nset = 1;
    l->var_refs = true;
    l->shared = k;
    l->rkinds = rk;
    layout_reserves(l);
    return l;
}

/* k's layout made one of formats rk (taken), the old one deprecated;
   past LE_WIDENINGS_MAX of them every value is an object from then on;
   -1 with a MemoryError */
static int
keys_relayout(le_dict_keys_t *k, unsigned char *rk)
{
    le_layout_t *l;
    Py_ssize_t e;
    if (++k->widened > LE_WIDENINGS_MAX)
        k->bailed = true;
    if (k->bailed)
        for (e = 0; e < k->room; e++)
            rk[2 * e + 1] = (unsigned char)format_bailed(rk[2 * e + 1]);
    l = shared_layout(k, rk);
    if (l == NULL)
        return -1;
    k->layout->deprecated = true;
    k->layout = l;
    return 0;
}

/* k's formats, copied */
static unsigned char *
keys_formats(le_dict_keys_t *k)
{
    unsigned char *rk = PyMem_Malloc(2 * k->room);
    if (rk == NULL)
        PyErr_NoMemory();
    else
        memcpy(rk, k->layout->rkinds, 2 * k->room);
    return rk;
}

static le_dict_keys_t *
keys_new(le_dict_keys_t *root, Py_ssize_t room)
{
    le_dict_keys_t *k = PyMem_Calloc(1, sizeof(*k));
    unsigned char *rk = NULL;
    if (k == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    k->root = root != NULL ? root : k;
    k->budget = root != NULL ? 0 : SHARED_ROOT_BUDGET;
    if (keys_grow(k, room < 4 ? 4 : room, &rk) < 0 ||
        (k->layout = shared_layout(k, rk)) == NULL) {
        PyMem_Free(k->keys);
        PyMem_Free(k->hashes);
        PyMem_Free(k->index);
        PyMem_Free(k);
        return NULL;
    }
    return k;
}

/* key, of hash 'hash', added to k as its last entry, its value's format
   unset: 'copy', or a str equal to key of its own; -1 with a
   MemoryError */
static int
keys_add(le_dict_keys_t *k, PyObject *key, Py_hash_t hash, PyObject *copy)
{
    Py_ssize_t n = k->nentries;
    if (n == k->room && keys_grow(k, 2 * k->room, NULL) < 0)
        return -1;
    if (copy != NULL)
        Py_INCREF(copy);
    else if (PyUnicode_CHECK_INTERNED(key)) {
        Py_INCREF(key);
        copy = key;
    }
    else if (PyUnicode_IS_COMPACT(key) && PyUnicode_KIND(key) == 1 &&
             PyUnicode_GET_LENGTH(key) >= 2 &&
             PyUnicode_GET_LENGTH(key) <= KEY_LEN_MAX) {
        if ((copy = str_table_real(
                 PyUnicode_1BYTE_DATA(key), PyUnicode_GET_LENGTH(key),
                 PyUnicode_IS_ASCII(key) ? 127 : 255)) == NULL)
            return -1;
        Py_INCREF(copy);
    }
    else if ((copy = PyUnicode_FromKindAndData(
                  PyUnicode_KIND(key), PyUnicode_DATA(key),
                  PyUnicode_GET_LENGTH(key))) == NULL)
        return -1;
    k->keys[n] = copy;
    k->hashes[n] = hash;
    k->layout->rkinds[2 * n] = LE_SLOT_OBJECT;
    k->layout->rkinds[2 * n + 1] = LE_SLOT_UNSET;
    k->index[keys_slot(k, hash)] = (int32_t)n;
    k->nentries = n + 1;
    return 0;
}

/* the slot of k's branch table where the branch at entry n with key hash
   'hash' is, or would go */
static size_t
branch_slot(le_dict_keys_t *k, Py_ssize_t n, Py_hash_t hash, PyObject *key)
{
    size_t i = ((size_t)hash ^ (size_t)n * 0x9E3779B97F4A7C15ull) & k->bmask;
    for (;; i = (i + 1) & k->bmask) {
        struct le_dict_branch_s *s = &k->branches[i];
        if (s->to == NULL || (s->at == n && s->to->hashes[n] == hash &&
                              shared_str_same(s->to->keys[n], key)))
            return i;
    }
}

/* k's branch table given room for one more; -1 with a MemoryError */
static int
branches_room(le_dict_keys_t *k)
{
    struct le_dict_branch_s *old = k->branches, *s;
    size_t size = k->branches == NULL ? 8 : 2 * (k->bmask + 1), i;
    if (k->branches != NULL && 2 * (size_t)(k->nbranches + 1) <= k->bmask + 1)
        return 0;
    if ((k->branches = PyMem_Calloc(size, sizeof(*s))) == NULL) {
        k->branches = old;
        PyErr_NoMemory();
        return -1;
    }
    k->bmask = size - 1;
    for (i = 0; old != NULL && i < size / 2; i++)
        if (old[i].to != NULL) {
            s = &old[i];
            k->branches[branch_slot(k, s->at, s->to->hashes[s->at],
                                    s->to->keys[s->at])] = *s;
        }
    PyMem_Free(old);
    return 0;
}

/* The branch of k at its entry n that has key next: found, or made with
   k's first n keys and their formats, then key; NULL where the place
   has SHARED_BRANCHES_MAX branches or the root's budget is spent (its
   site then makes table dicts), or with a MemoryError. */
static le_dict_keys_t *
keys_branch(le_dict_keys_t *k, Py_ssize_t n, PyObject *key, Py_hash_t hash)
{
    le_dict_keys_t *b, *root = k->root;
    size_t i;
    int here = 0;
    Py_ssize_t e;
    if (k->branches != NULL &&
        (b = k->branches[branch_slot(k, n, hash, key)].to) != NULL)
        return b;
    for (i = 0; k->branches != NULL && i <= k->bmask; i++)
        here += k->branches[i].to != NULL && k->branches[i].at == n;
    if (here >= SHARED_BRANCHES_MAX)
        return NULL;
    if (root->budget < n + 1) {
        root->spent = true;
        return NULL;
    }
    if (branches_room(k) < 0)
        return NULL;
    b = keys_new(root, n + 1);
    if (b == NULL)
        return NULL;
    for (e = 0; e < n; e++)
        if (keys_add(b, k->keys[e], k->hashes[e], k->keys[e]) < 0)
            return NULL;
    memcpy(b->layout->rkinds, k->layout->rkinds, 2 * n);
    if (keys_add(b, key, hash, NULL) < 0)
        return NULL;
    i = branch_slot(k, n, hash, key);
    k->branches[i].at = n;
    k->branches[i].to = b;
    k->nbranches++;
    LE_STAT(le_stat_shared_dicts[2]++);
    root->budget -= n + 1;
    return b;
}

/* the sites' roots */
static struct {
    PyObject *code;
    long at;
    le_dict_keys_t *root;
} *shared_sites = NULL;
static size_t nshared_sites = 0;

DEFINEFN le_dict_keys_t *
le_dict_root(PyObject *code, long at)
{
    size_t i;
    le_dict_keys_t *root;
    void *more;
    for (i = 0; i < nshared_sites; i++)
        if (shared_sites[i].code == code && shared_sites[i].at == at)
            return shared_sites[i].root;
    more = PyMem_Realloc(shared_sites,
                         (nshared_sites + 1) * sizeof(*shared_sites));
    if (more == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    shared_sites = more;
    root = keys_new(NULL, 4);
    if (root == NULL)
        return NULL;
    shared_sites[nshared_sites].code = code;
    shared_sites[nshared_sites].at = at;
    shared_sites[nshared_sites++].root = root;
    return root;
}

DEFINEFN long
le_shared_keys_find(le_dict_keys_t *k, PyObject *key)
{
    Py_hash_t hash = PyObject_Hash(key);
    if (hash == -1) {
        PyErr_Clear();
        return -1;
    }
    return keys_find(k, key, hash);
}

/* an entries array of 'room' entries, empty; NULL with a MemoryError */
static le_dict_shared_t *
shared_entries(Py_ssize_t room)
{
    le_dict_shared_t *d = array_take(SHARED_WORDS(room));
    if (d == NULL)
        return NULL;
    d->used = d->nentries = 0;
    d->room = room;
    d->mask = 0;
    d->entries = d->words;
    return d;
}

static void
shared_entries_free(le_compact_t *c)
{
    le_dict_shared_t *d = LE_DICT_SHARED(c);
    if (d != NULL && d != &shared_none)
        array_give(d, SHARED_WORDS(d->room));
    c->slots[0] = (uintptr_t)&shared_none;
}

DEFINEFN le_compact_t *
le_shared_new(le_layout_t *layout)
{
    Py_ssize_t n = layout->shared->nentries;
    le_dict_shared_t *d = shared_entries(n > 4 ? n : 4);
    le_compact_t *c = d == NULL ? NULL : LeBlock_New(layout);
    if (c == NULL) {
        if (d != NULL)
            array_give(d, SHARED_WORDS(d->room));
        return NULL;
    }
    c->slots[0] = (uintptr_t)d;
    layout->shared->root->made++;
    LE_STAT(le_stat_shared_dicts[0]++);
    return c;
}

/* shared dict c's entries given room for 'need'; -1 with a MemoryError */
static int
shared_room(le_compact_t *c, Py_ssize_t need)
{
    le_dict_shared_t *d = LE_DICT_SHARED(c), *to;
    Py_ssize_t room = 2 * d->room, n = LAYOUT_OF(c)->shared->nentries;
    if (room < n)
        room = n;
    if (room < need)
        room = need;
    to = shared_entries(room);
    if (to == NULL)
        return -1;
    memcpy(to->words, d->words, 2 * d->used * sizeof(uintptr_t));
    to->used = to->nentries = d->used;
    array_give(d, SHARED_WORDS(d->room));
    c->slots[0] = (uintptr_t)to;
    return 0;
}

static int
shared_move(le_compact_t *c, le_layout_t *to)
{
    le_layout_t *from = LAYOUT_OF(c);
    le_dict_shared_t *d = LE_DICT_SHARED(c);
    uintptr_t *words = NULL;
    Py_ssize_t e;
    for (e = 0; e < d->used; e++) {
        int a = from->rkinds[2 * e + 1], b = to->rkinds[2 * e + 1];
        if (a == b)
            continue;
        if (words == NULL &&
            (words = PyMem_Malloc(d->used * sizeof(*words))) == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        if (!word_widen(d->entries[2 * e + 1], a, b, &words[e])) {
            /* the values boxed so far let go */
            while (--e >= 0)
                if (from->rkinds[2 * e + 1] != to->rkinds[2 * e + 1] &&
                    words[e] != 0 && LE_SLOT_ANY_OBJECT(to->rkinds[2 * e + 1]))
                    Py_DECREF((PyObject *)words[e]);
            PyMem_Free(words);
            return -1;
        }
    }
    for (e = 0; words != NULL && e < d->used; e++)
        if (from->rkinds[2 * e + 1] != to->rkinds[2 * e + 1])
            d->entries[2 * e + 1] = words[e];
    PyMem_Free(words);
    c->head = (c->head & ~(uintptr_t)0xFFFFFFFF) | (uintptr_t)to;
    LE_VERIFY(le_verify_block(c, "moved"));
    return 0;
}

/* shared dict c, of keys k, with entry e's format widened to j, moved to
   k's new layout */
static int
shared_widen(le_compact_t *c, Py_ssize_t e, int j)
{
    le_dict_keys_t *k = LAYOUT_OF(c)->shared;
    unsigned char *rk = keys_formats(k);
    if (rk == NULL)
        return -1;
    rk[2 * e + 1] = (unsigned char)j;
    if (keys_relayout(k, rk) < 0)
        return -1;
    return shared_move(c, k->layout);
}

/* shared dict c moved to branch b, which has its keys: b's formats
   widened to hold its values first */
static int
shared_rebase(le_compact_t *c, le_dict_keys_t *b)
{
    le_layout_t *l = LAYOUT_OF(c);
    unsigned char *rk = NULL;
    Py_ssize_t e;
    for (e = 0; e < LE_DICT_SHARED(c)->used; e++) {
        int had = b->layout->rkinds[2 * e + 1];
        int j = le_format_join(had, l->rkinds[2 * e + 1]);
        if (b->bailed)
            j = format_bailed(j);
        if (j == had)
            continue;
        if (rk == NULL && (rk = keys_formats(b)) == NULL)
            return -1;
        rk[2 * e + 1] = (unsigned char)j;
    }
    if (rk != NULL && keys_relayout(b, rk) < 0)
        return -1;
    return shared_move(c, b->layout);
}

/* the word w of format 'kind' as format 'to', which holds it, with a
   reference of its own where 'to' holds one; false with a MemoryError */
static bool
shared_word(uintptr_t w, int kind, int to, uintptr_t *out)
{
    if (LE_SLOT_HOLDS(kind) && w != 0) {
        word_ref(w);
        *out = w;
        return true;
    }
    return word_widen(w, kind, to, out);
}

/* the format entry e of keys k takes to hold one of 'kind' too */
static int
shared_format(le_dict_keys_t *k, int had, int kind)
{
    int j = le_format_join(had, kind);
    return k->bailed ? format_bailed(j) : j;
}

/* key and value w (of format 'kind') put in shared dict c as its entry
   n, its keys' entry n */
static long
shared_put(le_compact_t *c, Py_ssize_t n, PyObject *key, uintptr_t w, int kind)
{
    le_layout_t *l = LAYOUT_OF(c);
    le_dict_shared_t *d;
    int had = l->rkinds[2 * n + 1], j = shared_format(l->shared, had, kind);
    uintptr_t out;
    if (n >= LE_DICT_SHARED(c)->room && shared_room(c, n + 1) < 0)
        return -1;
    /* the first value its keys' entry holds sets its format */
    if (had == LE_SLOT_UNSET)
        l->rkinds[2 * n + 1] = (unsigned char)j;
    else if (j != had && shared_widen(c, n, j) < 0)
        return -1;
    if (!shared_word(w, kind, j, &out))
        return -1;
    Py_INCREF(key);
    d = LE_DICT_SHARED(c);
    d->entries[2 * n] = (uintptr_t)key;
    d->entries[2 * n + 1] = out;
    d->used = d->nentries = n + 1;
    return 0;
}

/* entry e's value replaced by w of format 'kind': the old value's word,
   for the caller to let go of, or 0 */
static long
shared_replace(le_compact_t *c, Py_ssize_t e, uintptr_t w, int kind)
{
    le_layout_t *l = LAYOUT_OF(c);
    int had = l->rkinds[2 * e + 1], j = shared_format(l->shared, had, kind);
    uintptr_t out, old;
    if (j != had && shared_widen(c, e, j) < 0)
        return -1;
    if (!shared_word(w, kind, j, &out))
        return -1;
    old = LE_DICT_SHARED(c)->entries[2 * e + 1];
    LE_DICT_SHARED(c)->entries[2 * e + 1] = out;
    return LE_SLOT_HOLDS(j) && old != 0 ? (long)old : 0;
}

DEFINEFN int
le_shared_to_table(le_compact_t *c)
{
    le_layout_t *l = LAYOUT_OF(c);
    le_dict_shared_t *d = LE_DICT_SHARED(c);
    le_dict_table_t *t = le_dict_empty;
    Py_ssize_t e;
    LE_VERIFY(le_verify_block(c, "shared to table"));
    for (e = 0; e < d->used; e++) {
        int kind = l->rkinds[2 * e + 1], r;
        uintptr_t v = d->entries[2 * e + 1];
        PyObject *box = NULL;
        /* its face's table finds a key's hash in the str */
        if (PyObject_Hash((PyObject *)d->entries[2 * e]) == -1)
            goto fail;
        if (!LE_SLOT_HOLDS(kind) || v == 0) {
            box = slot_value(kind, v, NULL);
            if (box == NULL)
                goto fail;
            v = (uintptr_t)box;
        }
        r = dict_table_add(&t, d->entries[2 * e], l->shared->hashes[e], v);
        Py_XDECREF(box);
        if (r < 0)
            goto fail;
    }
    /* the table took its own references: the entries' go */
    for (e = 0; e < d->used; e++) {
        word_drop(d->entries[2 * e]);
        if (LE_SLOT_HOLDS(l->rkinds[2 * e + 1]) && d->entries[2 * e + 1] != 0)
            word_drop(d->entries[2 * e + 1]);
    }
    shared_entries_free(c);
    c->head = (c->head & ~(uintptr_t)0xFFFFFFFF) |
              (uintptr_t)le_dict_table_layouts[1];
    c->slots[0] = (uintptr_t)t;
    LE_VERIFY(le_verify_block(c, "made a table"));
    LE_STAT(le_stat_shared_dicts[1]++);
    return 0;
fail:
    for (e = 0; t != le_dict_empty && e < 2 * t->nentries; e++)
        word_drop(t->entries[e]);
    dict_table_free(t);
    return -1;
}

/* key, of hash 'hash', and value w of format 'kind' inserted into shared
   dict c moved to the table form */
static long
shared_table_insert(le_compact_t *c, PyObject *key, Py_hash_t hash,
                    uintptr_t w, int kind)
{
    PyObject *box = NULL;
    int r;
    if (le_shared_to_table(c) < 0)
        return -1;
    if (!LE_SLOT_HOLDS(kind) || w == 0) {
        box = slot_value(kind, w, NULL);
        if (box == NULL)
            return -1;
        w = (uintptr_t)box;
    }
    r = le_dict_insert(c, (uintptr_t)key, hash, w);
    Py_XDECREF(box);
    return r < 0 ? -1 : 0;
}

static long
shared_store(le_compact_t *c, PyObject *key, uintptr_t w, int kind)
{
    le_layout_t *l;
    le_dict_keys_t *k, *b;
    Py_ssize_t n, e;
    Py_hash_t hash;
    LE_VERIFY(dict_verify(c, "shared store"));
    if (PyUnicode_READY(key) < 0 || le_block_current(c) < 0)
        return -1;
    l = LAYOUT_OF(c);
    k = l->shared;
    n = LE_DICT_SHARED(c)->used;
    /* the key its keys expect next: new to the dict, as they hold none
       twice */
    if (n < k->nentries && shared_str_same(k->keys[n], key))
        return shared_put(c, n, key, w, kind);
    hash = PyObject_Hash(key);
    if (hash == -1)
        return -1;
    e = keys_find(k, key, hash);
    if (e >= 0 && e < n)
        return shared_replace(c, e, w, kind);
    if (n == k->nentries) {
        if (k->root->budget > 0) {
            if (keys_add(k, key, hash, NULL) < 0)
                return -1;
            k->root->budget--;
            return shared_put(c, n, key, w, kind);
        }
        k->root->spent = true;
    }
    else if ((b = keys_branch(k, n, key, hash)) != NULL) {
        if (shared_rebase(c, b) < 0)
            return -1;
        return shared_put(c, n, key, w, kind);
    }
    else if (PyErr_Occurred())
        return -1;
    return shared_table_insert(c, key, hash, w, kind);
}

DEFINEFN long
le_shared_store(le_compact_t *c, PyObject *key, uintptr_t w, long kind)
{
    long r;
    SHARED_LOCK();
    r = shared_store(c, key, w, (int)kind);
    SHARED_UNLOCK();
    return r;
}

DEFINEFN long
le_shared_find(le_compact_t *c, PyObject *key, Py_hash_t hash)
{
    Py_ssize_t e;
    LE_VERIFY(le_verify_block(c, "shared find"));
    e = keys_find(LAYOUT_OF(c)->shared, key, hash);
    return e < LE_DICT_SHARED(c)->used ? (long)e : -1;
}

DEFINEFN uintptr_t
le_shared_value(le_compact_t *c, long e)
{
    int kind = LAYOUT_OF(c)->rkinds[2 * e + 1];
    uintptr_t w = LE_DICT_SHARED(c)->entries[2 * e + 1];
    LE_VERIFY(le_verify_block(c, "shared value"));
    if (LE_SLOT_HOLDS(kind) && w != 0) {
        word_ref(w);
        return w;
    }
    return (uintptr_t)slot_value(kind, w, NULL);
}

DEFINEVAR uintptr_t le_mega_keys[4 * LE_MEGA_KEYS];

/* The operations of a site that sees too many dicts' layouts to promote
   them (compact.h:le_dict_any_store) */
DEFINEFN long
le_dict_any_store(le_compact_t *c, PyObject *key, uintptr_t w, long kind)
{
    PyObject *real = NULL, *box = NULL;
    Py_hash_t hash;
    long ix;
    int r;
    /* a shaped dict: the table form of its room first */
    if (!(c->head & LE_COMPACT_TAG) && LAYOUT_OF(c)->keys != NULL &&
        le_dict_to_table(c, le_dict_table_layouts[LAYOUT_OF(c)->nslots]) < 0)
        return -1;
    if (!(c->head & LE_COMPACT_TAG) && LAYOUT_OF(c)->shared != NULL) {
        long old = le_shared_store(c, key, w, kind);
        if (old != 0 && old != -1)
            word_drop((uintptr_t)old);
        return old == -1 ? -1 : 0;
    }
    if (!(c->head & LE_COMPACT_TAG)) {
        hash = PyObject_Hash(key);
        if (hash == -1)
            return -1;
        ix = le_dict_lookup_store(c, (uintptr_t)key, hash, 0);
        if (ix == -3)
            return -1;
        if (ix >= -1) {
            if (!LE_SLOT_HOLDS(kind) || w == 0) {
                if ((box = slot_value((int)kind, w, NULL)) == NULL)
                    return -1;
                w = (uintptr_t)box;
            }
            if (ix >= 0)
                le_dict_replace(c, ix, w);
            else if (le_dict_insert(c, (uintptr_t)key, hash, w) < 0) {
                Py_XDECREF(box);
                return -1;
            }
            Py_XDECREF(box);
            return 0;
        }
        /* a comparison that may run Python: CPython's own */
        if ((real = le_compact_real(c)) == NULL)
            return -1;
    }
    else {
        real = (PyObject *)LE_COMPACT_POINTER(c->head);
        Py_INCREF(real);
    }
    box = slot_value((int)kind, w, NULL);
    r = box == NULL ? -1 : PyDict_SetItem(real, key, box);
    Py_XDECREF(box);
    Py_DECREF(real);
    return r;
}

DEFINEFN long
le_dict_any_find(le_compact_t *c, PyObject *key, Py_hash_t hash, long take)
{
    PyObject *real, *v;
    uintptr_t w;
    long ix;
    if (!(c->head & LE_COMPACT_TAG) && LAYOUT_OF(c)->keys != NULL) {
        /* shaped: its keys in its layout, entry i's value in slot i; a
           str not ready (3.7 to 3.11) is CPython's to look up */
        ix = le_shape_find(LAYOUT_OF(c)->keys, key);
        if (ix == -2) {
            if ((real = le_compact_real(c)) == NULL)
                return -1;
            goto real;
        }
        if (ix < 0 || !take)
            return ix >= 0;
        v = le_compact_item(c, ix);
        return v == NULL ? -1 : (long)v;
    }
    if (!(c->head & LE_COMPACT_TAG) && LAYOUT_OF(c)->shared != NULL) {
        le_dict_keys_t *k = LAYOUT_OF(c)->shared;
        ix = le_shared_keys_find(k, key);
        if (ix >= 0 && k->keys[ix] == key) {
            /* the entry, for compiled code's next read of this key */
            uintptr_t *at = le_mega_keys + le_mega_index(k, key);
            at[0] = (uintptr_t)k;
            at[1] = (uintptr_t)key;
            at[2] = (uintptr_t)ix;
        }
        if (ix >= LE_DICT_SHARED(c)->used)
            ix = -1;
        if (ix < 0 || !take)
            return ix >= 0;
        w = le_shared_value(c, ix);
        return w == 0 ? -1 : (long)w;
    }
    if (!(c->head & LE_COMPACT_TAG)) {
        ix = le_dict_lookup(c, (uintptr_t)key, hash, 0);
        if (ix == -1)
            return 0;
        if (ix >= 0) {
            if (!take)
                return 1;
            w = LE_DICT_TABLE(c)->entries[2 * ix + 1];
            word_ref(w);
            return (long)w;
        }
        /* a comparison that may run Python: CPython's own */
        if ((real = le_compact_real(c)) == NULL)
            return -1;
    }
    else {
        real = (PyObject *)LE_COMPACT_POINTER(c->head);
        Py_INCREF(real);
    }
real:
    v = PyDict_GetItemWithError(real, key);
    Py_XINCREF(v);
    Py_DECREF(real);
    if (v == NULL)
        return PyErr_Occurred() ? -1 : 0;
    if (take)
        return (long)v;
    Py_DECREF(v);
    return 1;
}

DEFINEFN long
le_dict_any_len(le_compact_t *c)
{
    if (c->head & LE_COMPACT_TAG)
        return (long)PyDict_GET_SIZE((PyObject *)LE_COMPACT_POINTER(c->head));
    if (LAYOUT_OF(c)->keys != NULL)
        return (long)PyTuple_GET_SIZE(LAYOUT_OF(c)->keys);
    /* a shared dict's length is read as a table's */
    return (long)LE_DICT_TABLE(c)->used;
}

/* whether the n bytes at a and b are the same: a word at a time, as
   keys are short */
static inline bool
bytes_same(const char *a, const char *b, Py_ssize_t n)
{
    uint64_t x, y;
    for (; n >= 8; n -= 8, a += 8, b += 8) {
        memcpy(&x, a, 8);
        memcpy(&y, b, 8);
        if (x != y)
            return false;
    }
    while (n-- > 0)
        if (*a++ != *b++)
            return false;
    return true;
}

/* whether str s, a keys object's, is the 'len' bytes of UTF-8 at 'key' */
static inline bool
str_is_bytes(PyObject *s, const char *key, Py_ssize_t len)
{
    const char *utf8;
    Py_ssize_t n;
    if (PyUnicode_IS_COMPACT_ASCII(s))
        return PyUnicode_GET_LENGTH(s) == len &&
               bytes_same(PyUnicode_DATA(s), key, len);
    if ((utf8 = PyUnicode_AsUTF8AndSize(s, &n)) == NULL) {
        PyErr_Clear();
        return false;
    }
    return n == len && memcmp(utf8, key, len) == 0;
}

DEFINEFN int
le_dict_store_bytes(le_compact_t *c, const char *key, Py_ssize_t len,
                    uintptr_t w, long kind)
{
    PyObject *k;
    long r;
    if (!(c->head & LE_COMPACT_TAG) && LAYOUT_OF(c)->shared != NULL &&
        !LAYOUT_OF(c)->deprecated) {
        le_dict_keys_t *keys;
        Py_ssize_t n;
        SHARED_LOCK();
        keys = LAYOUT_OF(c)->shared;
        n = LE_DICT_SHARED(c)->used;
        /* the key its keys expect next, compared as bytes: no str made */
        if (n < keys->nentries && str_is_bytes(keys->keys[n], key, len)) {
            le_dict_shared_t *d = LE_DICT_SHARED(c);
            /* where the entry has room and already holds values of this
               format, stored in place */
            if (n < d->room && LAYOUT_OF(c)->rkinds[2 * n + 1] == kind) {
                Py_INCREF(keys->keys[n]);
                if (LE_SLOT_HOLDS(kind))
                    word_ref(w);
                d->entries[2 * n] = (uintptr_t)keys->keys[n];
                d->entries[2 * n + 1] = w;
                d->used = d->nentries = n + 1;
                SHARED_UNLOCK();
                return 0;
            }
            r = shared_put(c, n, keys->keys[n], w, (int)kind);
            SHARED_UNLOCK();
            return (int)r;
        }
        SHARED_UNLOCK();
    }
    if ((k = PyUnicode_DecodeUTF8(key, len, NULL)) == NULL)
        return -1;
    r = le_dict_any_store(c, k, w, kind);
    Py_DECREF(k);
    return (int)r;
}

DEFINEFN int
le_list_append_word(le_compact_list_t *c, uintptr_t w, long kind)
{
    int had = LE_LIST_KIND(LAYOUT_OF(c)), item = (int)kind, to;
    PyObject *box = NULL;
    double d;
    LE_VERIFY(le_verify_block((le_compact_t *)c, "list append"));
    if (kind == LE_SLOT_FLOAT) {
        memcpy(&d, &w, sizeof(d));
        /* a list's raw floats are never NaNs */
        if (d != d)
            item = LE_LIST_OBJECT;
    }
    to = had == LE_LIST_EMPTY || had == item ? item : LE_LIST_OBJECT;
    if (to != had && le_list_widen(c, le_list_layouts[to]) < 0)
        return -1;
    if (to == LE_LIST_OBJECT && kind != LE_SLOT_OBJECT) {
        if ((box = slot_value((int)kind, w, NULL)) == NULL)
            return -1;
        w = (uintptr_t)box;
    }
    if (le_list_resize(c, c->size + 1) < 0) {
        Py_XDECREF(box);
        return -1;
    }
    /* the box's reference is the item's */
    if (to == LE_LIST_OBJECT && box == NULL)
        word_ref(w);
    c->items[c->size++] = w;
    return 0;
}

DEFINEFN uintptr_t
le_dict_build(le_dict_keys_t *root, PyObject *src)
{
    le_compact_t *c;
    PyObject *real, *key, *value;
    Py_ssize_t pos = 0;
    bool str_keys = !root->spent && !root->real_site;
    /* a dict of exact str keys only: else CPython's merge */
    while (str_keys && PyDict_Next(src, &pos, &key, &value))
        str_keys = PyUnicode_CheckExact(key);
    if (str_keys) {
        if ((c = le_shared_new(root->layout)) == NULL)
            return 0;
        pos = 0;
        while (PyDict_Next(src, &pos, &key, &value))
            if (le_dict_any_store(c, key, (uintptr_t)value, LE_SLOT_OBJECT) <
                0) {
                le_dict_word_drop((uintptr_t)c | LE_COMPACT_TAG);
                return 0;
            }
        return (uintptr_t)c | LE_COMPACT_TAG;
    }
    if ((real = PyDict_New()) == NULL)
        return 0;
    if (PyDict_Merge(real, src, 1) < 0) {
        Py_DECREF(real);
        return 0;
    }
    return (uintptr_t)real;
}

/* The real dict CPython has after these inserts into an empty one: the
   same table, grown as they grow it. A key put in with no hash taken
   has it taken now: a table of str keys keeps no hashes, and finds a
   key's in the str. */
static PyObject *
dict_shared_face(le_compact_t *c, le_layout_t *l)
{
    le_dict_keys_t *root = l->shared->root;
    (void)c;
    /* most of its site's dicts made real: the site makes real ones */
    if (++root->reals * 2 > root->made && root->made >= SHARED_REAL_AFTER)
        root->real_site = 1;
    return PyDict_New();
}

static int
dict_shared_fill(le_compact_t *c, le_layout_t *l, PyObject *face, le_fill_t *f)
{
    le_dict_shared_t *d = LE_DICT_SHARED(c);
    Py_ssize_t e;
    for (e = 0; e < d->used; e++) {
        PyObject *value =
            PyObject_Hash((PyObject *)d->entries[2 * e]) == -1
                ? NULL
                : slot_value(l->rkinds[2 * e + 1], d->entries[2 * e + 1], f);
        int r = value == NULL ? -1
                              : _PyDict_SetItem_KnownHash(
                                    face, (PyObject *)d->entries[2 * e], value,
                                    l->shared->hashes[e]);
        Py_XDECREF(value);
        if (r < 0)
            return -1;
    }
    return 0;
}

/* whether shared dict c's real dict would be tracked */
static bool
dict_shared_tracked(le_compact_t *c)
{
    le_layout_t *l = LAYOUT_OF(c);
    le_dict_shared_t *d = LE_DICT_SHARED(c);
    Py_ssize_t e;
    if (!dicts_tracked_by_value)
        return true;
    for (e = 0; e < d->used; e++)
        if (LE_SLOT_HOLDS(l->rkinds[2 * e + 1]) &&
            d->entries[2 * e + 1] != 0 &&
            word_may_track(d->entries[2 * e + 1]))
            return true;
    return false;
}

#if ALL_CHECKS
static void
dict_shared_check(le_compact_t *c, le_layout_t *l, const char *op);
#endif

static const le_storage_t dict_shared_storage = {
    .movable = true,
    .var = LE_VAR_SHARED,
    .face = dict_shared_face,
    .fill = dict_shared_fill,
#if ALL_CHECKS
    .check = dict_shared_check,
#endif
};

/*** Checks of blocks, in checked builds (compact.h:le_verify_block) ***/

#if ALL_CHECKS

static void __attribute__((noreturn))
fail(const char *op, le_compact_t *c, le_compact_t *other, const char *why,
     ...);

/* the freed blocks kept, with their sizes in words and their classes */
typedef struct {
    le_compact_t *c;
    size_t size;
    le_block_class_t *cls;
} kept_t;
static kept_t *kept = NULL;
static size_t nkept = 0, kept_room = 0;
#define KEPT_MAX ((size_t)1 << 18)

/* block c, of 'size' words, freed: its head and slots poisoned, kept */
static void
quarantine(le_compact_t *c, size_t size, le_block_class_t *k)
{
    size_t i;
    c->head = POISON;
    for (i = 2; i < size; i++) ((uintptr_t *)c)[i] = POISON;
    if (nkept == KEPT_MAX)
        quarantine_drain();
    if (nkept == kept_room) {
        size_t more = kept_room * 2 + 1024;
        kept_t *k = realloc(kept, more * sizeof(*k));
        if (k == NULL)
            return; /* out of memory: never given back */
        kept = k;
        kept_room = more;
    }
    kept[nkept].c = c;
    kept[nkept].cls = k;
    quarantined_bytes += k->size;
    kept[nkept++].size = size;
}

/* each block kept, its poison checked, given back */
static void
quarantine_drain(void)
{
    size_t i, j;
    for (j = 0; j < nkept; j++) {
        le_compact_t *c = kept[j].c;
        if (c->head != POISON)
            fail("reuse", c, NULL, "a freed block was written");
        for (i = 2; i < kept[j].size; i++)
            if (((uintptr_t *)c)[i] != POISON)
                fail("reuse", c, NULL,
                     "word %lu of a freed block was written: %#lx",
                     (unsigned long)i, (unsigned long)((uintptr_t *)c)[i]);
        c->id = 0;
        le_block_free(kept[j].cls, c);
    }
    nkept = 0;
    quarantined_bytes = 0;
}

static const char *const kind_names[LE_SLOT_KINDS] = {
    "object", "int",  "float",        "None",  "True",       "False",
    "bool",   "link", "link or None", "unset", "maybe unset"};

static bool
is_layout(uintptr_t a)
{
    size_t i;
    for (i = 0; i < nchunks; i++)
        if (a >= (uintptr_t)chunks[i] &&
            a < (uintptr_t)chunks[i] + LAYOUT_CHUNK)
            return (a - (uintptr_t)chunks[i]) % LAYOUT_PAGE % LAYOUT_SIZE ==
                       0 &&
                   ((le_layout_t *)a)->tp != NULL &&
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
    if (head == POISON)
        fprintf(stderr, "    freed\n");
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
        fprintf(stderr, "    layout %p: %s, %ld slots%s:", (void *)l,
                l->tp->tp_name, (long)l->nslots,
                l->ops != NULL ? ", its own words" : "");
        for (s = 0; s < l->nslots && l->ops == NULL; s++)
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
    if (head == POISON)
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
    if (head & ~(uintptr_t)0xFFFFFFFF)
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

/* word i of run r of block c */
static void
check_part(le_compact_t *c, le_run_t *r, Py_ssize_t i, const char *op)
{
    uintptr_t w = r->words[i];
    int kind = RUN_KIND(r, i);
    const char *where = r->kinds != NULL ? "slot" : "item";
    switch (kind) {
        case LE_SLOT_OBJECT:
            check_object_word(w, c, op, where, i);
            break;
        case LE_SLOT_INT:
        case LE_SLOT_FLOAT:
            if (w == POISON)
                fail(op, c, NULL, "%s %ld is poisoned", where, (long)i);
            break;
        case LE_SLOT_MAYBE_UNSET:
            if (w != 0)
                check_object_word(w, c, op, where, i);
            break;
        case LE_SLOT_LINK_OR_NONE:
            if (w == 0)
                break;
            /* fall through */
        case LE_SLOT_LINK:
            if (!(w & LE_COMPACT_TAG))
                fail(op, c, NULL, "%s %ld, a link, untagged: %#lx", where,
                     (long)i, (unsigned long)w);
            check_object_word(w, c, op, where, i);
            break;
        case LE_SLOT_BOOL:
            if (w > 1)
                fail(op, c, NULL, "%s %ld, bool, holds %#lx", where, (long)i,
                     (unsigned long)w);
            break;
        default:
            if (w != 0)
                fail(op, c, NULL, "%s %ld, %s, holds %#lx", where, (long)i,
                     kind_names[kind], (unsigned long)w);
    }
}

static void
list_check(le_compact_t *c, le_layout_t *l, const char *op)
{
    le_compact_list_t *b = (le_compact_list_t *)c;
    int kind = LE_LIST_KIND(l);
    if (kind < 0 || kind >= LE_LIST_KINDS)
        fail(op, c, NULL, "list of kind %d", kind);
    if (b->size < 0)
        fail(op, c, NULL, "list of size %ld", (long)b->size);
    if (LE_LIST_REPEATED(kind) >= 0)
        return;
    if (b->allocated < b->size || (b->allocated > 0) != (b->items != NULL))
        fail(op, c, NULL, "list of size %ld has room %ld, items %p",
             (long)b->size, (long)b->allocated, (void *)b->items);
    if (kind == LE_LIST_EMPTY && b->size != 0)
        fail(op, c, NULL, "empty list of size %ld", (long)b->size);
}

static void
set_check(le_compact_t *c, le_layout_t *l, const char *op)
{
    le_compact_set_t *b = (le_compact_set_t *)c;
    if (b->table == NULL
            ? b->used != 0 || b->ids != NULL
            : b->used < 0 || b->fill < b->used || (size_t)b->fill > b->mask ||
                  (b->ids != NULL && LE_SET_OBJECTS(l)))
        fail(op, c, NULL, "set of %ld keys in a table of %lu", (long)b->used,
             (unsigned long)(b->table == NULL ? 0 : b->mask + 1));
}

static void
dict_table_check(le_compact_t *c, le_layout_t *l, const char *op)
{
    le_dict_table_t *t = LE_DICT_TABLE(c);
    Py_ssize_t i, live = 0;
    (void)l;
    if (t == NULL || t->nentries < 0 || t->used > t->nentries ||
        (t != le_dict_empty &&
         t->nentries + t->usable != (Py_ssize_t)DICT_USABLE(t->mask + 1)))
        fail(op, c, NULL, "dict table %p of %ld entries", (void *)t,
             t == NULL ? 0L : (long)t->nentries);
    for (i = 0; i < t->nentries; i++) {
        uintptr_t k = t->entries[2 * i], v = t->entries[2 * i + 1];
        if ((k == 0) != (v == 0))
            fail(op, c, NULL, "dict entry %ld half deleted", (long)i);
        if (k == 0)
            continue;
        live++;
        le_verify_word(k, op);
        le_verify_word(v, op);
    }
    if (live != t->used)
        fail(op, c, NULL, "dict of %ld live entries, used %ld", (long)live,
             (long)t->used);
}

static void
dict_shared_check(le_compact_t *c, le_layout_t *l, const char *op)
{
    le_dict_shared_t *d = LE_DICT_SHARED(c);
    le_dict_keys_t *k = l->shared;
    Py_ssize_t e;
    if (d == NULL || d->used != d->nentries || d->used > d->room ||
        d->used > k->nentries || d->entries != d->words)
        fail(op, c, NULL, "shared dict of %ld entries in %ld, keys %ld",
             d == NULL ? 0L : (long)d->used, d == NULL ? 0L : (long)d->room,
             (long)k->nentries);
    for (e = 0; e < d->used; e++) {
        PyObject *key = (PyObject *)d->entries[2 * e];
        int kind = l->rkinds[2 * e + 1];
        if ((d->entries[2 * e] & LE_COMPACT_TAG) ||
            !PyUnicode_CheckExact(key) || !shared_str_same(k->keys[e], key))
            fail(op, c, NULL, "shared dict entry %ld not its keys'", (long)e);
        if (kind == LE_SLOT_UNSET || kind == LE_SLOT_MAYBE_UNSET)
            fail(op, c, NULL, "shared dict entry %ld of no format", (long)e);
        if (LE_SLOT_HOLDS(kind))
            le_verify_word(d->entries[2 * e + 1], op);
    }
}

DEFINEFN void
le_verify_block(le_compact_t *c, const char *op)
{
    const char *why = not_live(c);
    le_layout_t *l;
    le_run_t run[2];
    int k, nruns;
    Py_ssize_t i;
    if (why != NULL)
        fail(op, c, NULL, "block %s", why);
    if (c->head & LE_COMPACT_TAG)
        return; /* its parts are its real object's */
    l = LAYOUT_OF(c);
    if (l->ops != NULL)
        return;
    if (l->storage->check != NULL)
        l->storage->check(c, l, op);
    nruns = block_runs(c, l, run);
    for (k = 0; k < nruns; k++)
        for (i = 0; i < run[k].n; i++) check_part(c, &run[k], i, op);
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
    le_run_t run[2];
    if (why != NULL)
        fail(op, c, NULL, "block %s", why);
    if (c->head & LE_COMPACT_TAG)
        fail(op, c, NULL, "slot %ld of a block made real", s);
    l = LAYOUT_OF(c);
    if (l->ops != NULL || !l->storage->slots || s < 0 || s >= l->nslots)
        fail(op, c, NULL, "no slot %ld in its layout", s);
    block_runs(c, l, run);
    check_part(c, &run[0], s, op);
}

DEFINEFN void
le_verify_item(le_compact_t *c, long i, const char *op)
{
    const char *why = not_live(c);
    le_layout_t *l;
    le_run_t run[2];
    Py_ssize_t n;
    if (why != NULL)
        fail(op, c, NULL, "block %s", why);
    /* made real by a finaliser the old item's free ran */
    if (c->head & LE_COMPACT_TAG)
        return;
    l = LAYOUT_OF(c);
    if (l->ops != NULL || l->storage->slots || block_runs(c, l, run) < 2)
        fail(op, c, NULL, "item %ld of a block with no items", i);
    n = run[1].times > 0 ? run[1].times : run[1].n;
    if (i < 0 || i >= n)
        fail(op, c, NULL, "item %ld of %ld", i, (long)n);
    check_part(c, &run[1], run[1].times > 0 ? 0 : i, op);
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

static void
count_block(le_compact_t *c, void *n)
{
    if (!(c->head & LE_COMPACT_TAG))
        ++*(size_t *)n;
}

static void
verify_links(le_compact_t *c, void *op)
{
    if (c->head & LE_COMPACT_TAG)
        return;
    le_verify_block(c, op);
    block_links(c, refs_see, NULL);
}

DEFINEFN void
le_verify_heap(const char *op)
{
    size_t i, n = 0, size;
    le_blocks_visit(false, count_block, &n);
    for (size = 64; size < n * 4; size *= 2);
    refs_table = calloc(size, sizeof(*refs_table));
    if (refs_table == NULL)
        return;
    refs_mask = size - 1;
    le_blocks_visit(false, verify_links, (void *)op);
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
