/*
 * LeJIT's own allocator, for blocks (compact.h) and, once LeJIT is
 * imported, for CPython's small objects too: arenas, each holding the
 * places of one class (arenas.h), a place being a block and its twin, the
 * slot its real object is made in. An arena's twins are one CHUNK, its
 * blocks, 'stride' bytes apart, as many CHUNKs as they need, each cut in
 * turn from 2 MB regions of their own, twins from one, blocks from the
 * other, shared by every class: real objects, which only use twins, are
 * then close together, whatever their size, and away from blocks. Twins
 * and blocks are mapped with MAP_NORESERVE, which uses no memory until a
 * page is written. Block i's id is its twin's address plus its layout's
 * presize, worked out, not stored: id() gives it from the block's birth,
 * and making the block real builds its real object there
 * (compact.c:face_at_twin), so the id is the object's address before and
 * after. Blocks never move.
 *
 * The object allocator is hooked, at start-up: an allocation of up to
 * SMALL_MAX bytes (pymalloc's limit) is given the twin of a free place of
 * the class of its size, rounded up to 16, whose stride is room for the
 * largest block a real object of that size can have, so that the object
 * can later become a block at the same place, with the same id. Bigger
 * ones go to the allocator the hook found ('under'), as does a free of an
 * address not in a twin (objects made before the hook went in). A place is
 * free only when both its block and its twin are dead: each place has two
 * bits, side by side, LIVE where its twin holds an object, GONE where its
 * block side is not in use while its twin is live.
 *
 * Each arena keeps its free places, a stack of their blocks' addresses,
 * and a class takes places from one arena until it has none, then from
 * the one last given a free place, as pymalloc does with its pools, so
 * that objects made together are close together; a new arena's places are
 * cut in address order. An arena's header (its bits, stack and page
 * counts) is outside its twins and blocks, so that nothing there is
 * written for a place that isn't in use. Each arena counts the live twins
 * on each of its twin pages. A page that comes to hold none is queued,
 * and once GIVE_BACK_BATCH pages are, those that still hold none are given
 * back to the kernel (madvise) together: a page emptied is often filled
 * again soon, and giving it back each time costs a system call and a page
 * fault. Block pages are kept.
 *
 * The hook is not put in where tracemalloc traces at start-up (a
 * tracemalloc.stop() would put back the allocator it found, without this
 * hook, and a twin's object would be freed by pymalloc); objects are then
 * made where CPython makes them and id() of a block makes it real. Started
 * after it, tracemalloc is above it and sees an object's allocation in its
 * twin and its free as any other. It is never taken out, as objects in
 * twins may outlive anything.
 *
 * sys.getallocatedblocks counts pymalloc's blocks, and an object in a twin
 * isn't one, so it counts fewer than CPython would.
 *
 * Any address in an arena's twins or blocks finds the arena through a
 * two-level table by CHUNK. Arenas are kept for good, and their free
 * places reused.
 */
#include "arenas.h"
#include "codemanager.h"
#include "Python/pyruntime.h"
#include <sys/mman.h>

#define CHUNK_SHIFT 16
#define CHUNK ((size_t)1 << CHUNK_SHIFT)
#define REGION ((size_t)2 << 20)
#define ADDRESS_BITS 47
#define TOP_SHIFT 33
#define LEAF_COUNT ((size_t)1 << (TOP_SHIFT - CHUNK_SHIFT))
#define PAGE_SHIFT 12
#define PAGE ((size_t)1 << PAGE_SHIFT)
/* a twin page's count's top bit: the page is queued to be given back */
#define PAGE_QUEUED ((uint16_t)0x8000)
/* the empty twin pages queued before they are given back, at most 2 MB
   held: fewer gave more page faults on the async benchmarks */
#define GIVE_BACK_BATCH 512
/* the biggest allocation pymalloc takes, and so the hook */
#define SMALL_MAX 512
/* the biggest block an instance's layout can have */
#define INSTANCE_BLOCK_MAX ((2 + LE_LAYOUT_SLOTS_MAX) * sizeof(uintptr_t))

typedef struct le_arena_s {
    le_block_class_t *cls;
    char *blocks;
    char *twins; /* NULL where the class has none */
    size_t cut;  /* places cut from it so far */
    /* its free places, while it isn't its class's 'cur' */
    le_compact_t **free, **free_base;
    struct le_arena_s *partial; /* the next on its class's list */
    uint64_t *bits;             /* LIVE and GONE of each place */
    uint16_t *pages; /* live twins on each twin page, and PAGE_QUEUED */
} le_arena_t;

DEFINEVAR bool le_twins_on = false;

static le_block_class_t *classes = NULL;
/* the class of each small allocation size, by its size rounded up to 16,
   / 16 (that of 16 for size 0), made before the hook goes in */
static le_block_class_t *small_classes[SMALL_MAX / 16 + 1];

static le_arena_t **table[(size_t)1 << (ADDRESS_BITS - TOP_SHIFT)];

/* the arena an address of its twins or blocks is in, else NULL */
static inline le_arena_t *
arena_at(const void *p)
{
    uintptr_t a = (uintptr_t)p;
    le_arena_t **leaf;
    if (a >> ADDRESS_BITS)
        return NULL;
    leaf = table[a >> TOP_SHIFT];
    if (leaf == NULL)
        return NULL;
    return leaf[(a >> CHUNK_SHIFT) & (LEAF_COUNT - 1)];
}

static bool
table_set(char *start, size_t size, le_arena_t *a)
{
    uintptr_t p;
    for (p = (uintptr_t)start; p < (uintptr_t)start + size; p += CHUNK) {
        le_arena_t ***leaf;
        if (p >> ADDRESS_BITS)
            return false;
        leaf = &table[p >> TOP_SHIFT];
        if (*leaf == NULL && (*leaf = PyMem_RawCalloc(
                                  LEAF_COUNT, sizeof(le_arena_t *))) == NULL)
            return false;
        (*leaf)[(p >> CHUNK_SHIFT) & (LEAF_COUNT - 1)] = a;
    }
    return true;
}

#define LIVE 1
#define GONE 2

static inline bool
bit_get(le_arena_t *a, size_t i, unsigned bit)
{
    return (a->bits[i / 32] >> (2 * (i % 32))) & bit;
}

static inline void
bits_on(le_arena_t *a, size_t i, unsigned bits)
{
    a->bits[i / 32] |= (uint64_t)bits << (2 * (i % 32));
}

static inline void
bits_off(le_arena_t *a, size_t i, unsigned bits)
{
    a->bits[i / 32] &= ~((uint64_t)bits << (2 * (i % 32)));
}

static inline size_t
chunks_round(size_t size)
{
    return (size + CHUNK - 1) & ~(CHUNK - 1);
}

/* the bytes of a class's twins in one arena, a whole number of CHUNKs */
static inline size_t
twins_size(le_block_class_t *k)
{
    return chunks_round(k->n * k->tsize);
}

/* 'size' bytes of memory aligned to 'size', a power of two at least
   CHUNK; NULL where there is none */
static char *
aligned_map(size_t size)
{
    char *m = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    char *start;
    if (m == MAP_FAILED)
        return NULL;
    start = (char *)(((uintptr_t)m + size - 1) & ~(uintptr_t)(size - 1));
    if (start > m)
        munmap(m, start - m);
    if (start + size < m + 2 * size)
        munmap(start + size, m + 2 * size - (start + size));
    return start;
}

/* where arenas' twins, or blocks, are cut from: the rest of a region */
typedef struct {
    char *at, *end;
} space_t;
static space_t twin_space, block_space;

/* 'size' bytes, a whole number of CHUNKs, cut from s: from the rest of its
   region, else from a new one (the rest of the old one never used); NULL
   where there is no memory */
static char *
space_cut(space_t *s, size_t size)
{
    char *p;
    if ((size_t)(s->end - s->at) < size) {
        size_t region = REGION;
        while (region < size) region *= 2;
        if ((p = aligned_map(region)) == NULL)
            return NULL;
        /* a region's blocks are few and far apart: a huge page there
           would be memory mostly unused */
        if (s == &block_space)
            madvise(p, region, MADV_NOHUGEPAGE);
        s->at = p;
        s->end = p + region;
    }
    p = s->at;
    s->at += size;
    return p;
}

/* a new arena of class k, which places are then taken from; NULL where
   there is no memory, with no exception set (what was cut for it stays
   unused) */
static le_arena_t *
arena_new(le_block_class_t *k)
{
    size_t n = k->n, words = (n + 31) / 32;
    size_t npages = k->tsize ? twins_size(k) / PAGE : 0;
    size_t bsize = chunks_round(n * k->stride);
    /* LeJIT's own, from the C library as its arenas' memory is from the
       system, so tracemalloc doesn't see it */
    le_arena_t *a =
        malloc(sizeof(le_arena_t) + n * sizeof(le_compact_t *) +
               words * sizeof(uint64_t) + npages * sizeof(uint16_t));
    if (a == NULL)
        return NULL;
    /* the header, bits and page counts start at zero; the free stack is
       written before it is read */
    memset(a, 0, sizeof(le_arena_t));
    a->cls = k;
    a->free_base = a->free = (le_compact_t **)(a + 1);
    a->bits = (uint64_t *)(a->free_base + n);
    a->pages = (uint16_t *)(a->bits + words);
    memset(a->bits, 0, words * sizeof(uint64_t) + npages * sizeof(uint16_t));
    if ((k->tsize &&
         ((a->twins = space_cut(&twin_space, twins_size(k))) == NULL ||
          !table_set(a->twins, twins_size(k), a))) ||
        (a->blocks = space_cut(&block_space, bsize)) == NULL ||
        !table_set(a->blocks, bsize, a)) {
        if (a->twins != NULL)
            table_set(a->twins, twins_size(k), NULL);
        if (a->blocks != NULL)
            table_set(a->blocks, bsize, NULL);
        free(a);
        return NULL;
    }
    return a;
}

/* ceil(2^32 / d), or 0 where an arena has one place or d is 0 */
static uint64_t
recip(size_t d, size_t n)
{
    return n == 1 || d == 0 ? 0 : (((uint64_t)1 << 32) + d - 1) / d;
}

/* the class of twins of tsize bytes and blocks 'stride' apart, both
   multiples of 16; NULL where there is no memory, with no exception set */
static le_block_class_t *
class_find(size_t stride, size_t tsize)
{
    le_block_class_t *k;
    for (k = classes; k != NULL; k = k->next)
        if (k->stride == stride && k->tsize == tsize)
            return k;
    k = PyMem_RawCalloc(1, sizeof(*k));
    if (k == NULL)
        return NULL;
    k->stride = stride;
    k->tsize = tsize;
    /* an index by reciprocal is exact for offsets under n * d where
       n * d * d is at most 2^32; twins, at most a CHUNK, always are */
    k->n = tsize ? CHUNK / tsize : CHUNK / stride;
    if (k->n > ((uint64_t)1 << 32) / ((uint64_t)stride * stride))
        k->n = ((uint64_t)1 << 32) / ((uint64_t)stride * stride);
    if (k->n == 0)
        k->n = 1;
    k->stride_recip = recip(stride, k->n);
    k->tsize_recip = recip(tsize, k->n);
    k->next = classes;
    classes = k;
    return k;
}

/* the stride of the class of twins of tsize bytes (a multiple of 16) that
   holds a block of bsize bytes: room for the largest block a real object
   of that size can have (an instance's, with every slot; any other's
   block is smaller than its real object), as CPython's objects of that
   size go there */
static size_t
stride_for(size_t bsize, size_t tsize)
{
    size_t stride = tsize > INSTANCE_BLOCK_MAX ? tsize : INSTANCE_BLOCK_MAX;
    if (tsize == 0 || bsize > stride)
        stride = bsize;
    return (stride + 15) & ~(size_t)15;
}

DEFINEFN le_block_class_t *
le_block_class(size_t bsize, size_t tsize)
{
    le_block_class_t *k;
    bsize = (bsize + 15) & ~(size_t)15;
    tsize = (tsize + 15) & ~(size_t)15;
    k = class_find(stride_for(bsize, tsize), tsize);
    if (k == NULL)
        PyErr_NoMemory();
    return k;
}

static inline size_t
index_of(size_t offset, uint64_t recip)
{
    return (offset * recip) >> 32;
}

static inline size_t
block_index(le_arena_t *a, le_compact_t *c)
{
    return index_of((char *)c - a->blocks, a->cls->stride_recip);
}

static inline le_compact_t *
block_at(le_arena_t *a, size_t i)
{
    return (le_compact_t *)(a->blocks + i * a->cls->stride);
}

/* a free place of class k when its arena 'cur' has none on its stack and
   none left to cut, its block's address, k->cur then its arena; NULL where
   there is no memory, with no exception set */
static __attribute__((noinline)) le_compact_t *
place_take_more(le_block_class_t *k)
{
    le_arena_t *a = k->cur;
    if (a != NULL)
        a->free = a->free_base; /* full, on no list */
    if ((a = k->partial) != NULL)
        k->partial = a->partial;
    else if ((a = arena_new(k)) == NULL)
        return NULL;
    k->cur = a;
    k->cur_blocks = a->blocks;
    k->free = a->free;
    k->free_base = a->free_base;
    if (k->free != k->free_base)
        return *--k->free;
    return block_at(a, a->cut++);
}

/* a free place of class k, its block's address, k->cur its arena; NULL
   where there is no memory, with no exception set */
static inline le_compact_t *
place_take(le_block_class_t *k)
{
    le_arena_t *a = k->cur;
    if (k->free != k->free_base)
        return *--k->free;
    if (a != NULL && a->cut < k->n)
        return block_at(a, a->cut++);
    return place_take_more(k);
}

/* block c's place, of arena a, free: on its arena's stack, the arena on
   its class's list where it had none free */
static inline void
place_give(le_arena_t *a, le_compact_t *c)
{
    le_block_class_t *k = a->cls;
    if (a == k->cur) {
        *k->free++ = c;
        return;
    }
    if (a->free == a->free_base) {
        a->partial = k->partial;
        k->partial = a;
    }
    *a->free++ = c;
}

DEFINEFN le_compact_t *
le_arena_block(le_block_class_t *k)
{
    le_compact_t *c = place_take(k);
    if (c == NULL)
        PyErr_NoMemory();
    return c;
}

DEFINEFN void
le_arena_release(le_compact_t *c)
{
    le_arena_t *a = arena_at(c);
    if (a->twins != NULL && bit_get(a, block_index(a, c), LIVE)) {
        /* its place waits for its real object */
        bits_on(a, block_index(a, c), GONE);
        return;
    }
    place_give(a, c);
}

DEFINEFN uintptr_t
le_twin_of(le_compact_t *c, size_t presize)
{
    le_arena_t *a = arena_at(c);
    if (a->twins == NULL)
        return 0;
    return (uintptr_t)(a->twins + block_index(a, c) * a->cls->tsize + presize);
}

/*** The object allocator's hook ***/

static PyMemAllocatorEx under;
/* the twin the next allocation of 'size' bytes is given, while a real
   object is made in it: 'arena' NULL where none is armed, 'size' SIZE_MAX,
   which PyObject_Malloc never asks the allocator for, where none is armed
   or its twin is taken */
typedef struct {
    le_arena_t *arena;
    size_t index;
    size_t size;
    bool taken;
} handover_t;
static handover_t handover = {NULL, 0, SIZE_MAX, false};
/* The handovers armed around this one, last innermost. A twin's object
   is made before any Python can run, but a collection that allocation
   starts can run Python (a gc callback, a finaliser) that makes another
   block real while the outer handover is still armed. Collections don't
   nest, so two deep is the most seen. */
#define HANDOVER_OUTER_MAX 4
static handover_t handover_outer[HANDOVER_OUTER_MAX];
static int handover_nouter = 0;
DEFINEFN bool
le_twin_arm(le_compact_t *c, size_t size)
{
    le_arena_t *a = arena_at(c);
    if (!le_twins_on || a->twins == NULL || size == 0)
        return false;
    psyco_assert(size <= a->cls->tsize);
    if (handover.arena != NULL) {
        psyco_assert(handover_nouter < HANDOVER_OUTER_MAX);
        handover_outer[handover_nouter++] = handover;
    }
    handover.arena = a;
    handover.index = block_index(a, c);
    handover.size = size;
    handover.taken = false;
    return true;
}

DEFINEFN bool
le_twin_disarm(void)
{
    bool taken = handover.taken;
    if (handover_nouter > 0) {
        handover = handover_outer[--handover_nouter];
        return taken;
    }
    handover.arena = NULL;
    handover.size = SIZE_MAX;
    handover.taken = false;
    return taken;
}

DEFINEFN bool
le_twin_handed(void *p)
{
    le_arena_t *a = handover.arena;
    return handover.taken &&
           (char *)p == a->twins + handover.index * a->cls->tsize;
}

#if ALL_CHECKS
/* objects in twins, for tests/jit's leak check (testing.c) */
DEFINEVAR long le_twins_live = 0;
#endif

/* twin i of arena a holds an object now, its place's bits 'bits' (LIVE,
   and GONE where its block side is unused): its pages hold one more */
static inline void
twin_held(le_arena_t *a, size_t i, unsigned bits)
{
    size_t t = a->cls->tsize, at = i * t;
    size_t p = at >> PAGE_SHIFT, last = (at + t - 1) >> PAGE_SHIFT;
    bits_on(a, i, bits);
    a->pages[p]++;
    while (p < last) a->pages[++p]++;
#if ALL_CHECKS
    le_twins_live++;
#endif
}

/* the twin pages queued to be given back, each its address */
static char *queued[GIVE_BACK_BATCH];
static size_t nqueued = 0;

static int
address_order(const void *x, const void *y)
{
    char *p = *(char *const *)x, *q = *(char *const *)y;
    return p < q ? -1 : p > q;
}

/* the queued pages that still hold no object given back, runs of
   neighbours in one call */
static void
queued_give_back(void)
{
    size_t i, run = 0;
    char *start = NULL;
    qsort(queued, nqueued, sizeof(char *), address_order);
    for (i = 0; i < nqueued; i++) {
        le_arena_t *a = arena_at(queued[i]);
        uint16_t *count = &a->pages[(queued[i] - a->twins) / PAGE];
        bool empty = *count == PAGE_QUEUED;
        *count &= ~PAGE_QUEUED;
        if (!empty)
            continue;
        if (start != NULL && start + run * PAGE == queued[i]) {
            run++;
            continue;
        }
        if (start != NULL)
            madvise(start, run * PAGE, MADV_DONTNEED);
        start = queued[i];
        run = 1;
    }
    if (start != NULL)
        madvise(start, run * PAGE, MADV_DONTNEED);
    nqueued = 0;
}

/* twin page p of arena a, which holds no object now: queued */
static void
page_emptied(le_arena_t *a, size_t p)
{
    a->pages[p] = PAGE_QUEUED;
    queued[nqueued++] = a->twins + p * PAGE;
    if (nqueued == GIVE_BACK_BATCH)
        queued_give_back();
}

/* twin pages 'first' to 'last' of arena a hold one object fewer */
static __attribute__((noinline)) void
pages_freed(le_arena_t *a, size_t first, size_t last)
{
    size_t p;
    for (p = first; p <= last; p++)
        if (--a->pages[p] == 0)
            page_emptied(a, p);
}

/* the twin 'offset' bytes into arena a's twins, place i, whose object is
   freed: its pages hold one fewer, queued where they hold none, and the
   place free again where its block side is unused */
static inline void
twin_freed(le_arena_t *a, size_t offset, size_t i)
{
    size_t p = offset >> PAGE_SHIFT;
    size_t last = (offset + a->cls->tsize - 1) >> PAGE_SHIFT;
    uint64_t *word = &a->bits[i / 32];
    unsigned shift = 2 * (i % 32);
    uint64_t bits = *word;
#if ALL_CHECKS
    le_twins_live--;
#endif
    *word = bits & ~((uint64_t)(LIVE | GONE) << shift);
    if ((bits >> shift) & GONE)
        place_give(a, block_at(a, i));
    if (p == last && --a->pages[p] != 0)
        return;
    if (p == last)
        page_emptied(a, p);
    else
        pages_freed(a, p, last);
}

/* the arena whose twins hold p, else NULL */
static inline le_arena_t *
twin_arena(void *p)
{
    le_arena_t *a = arena_at(p);
    return a != NULL && (uintptr_t)p - (uintptr_t)a->twins <
                            a->cls->n * a->cls->tsize
               ? a
               : NULL;
}

static inline size_t
twin_index(le_arena_t *a, void *p)
{
    return index_of((char *)p - a->twins, a->cls->tsize_recip);
}

/* the object at p, a twin of arena a, freed */
static inline void
twin_free(le_arena_t *a, void *p)
{
    size_t offset = (char *)p - a->twins;
    twin_freed(a, offset, index_of(offset, a->cls->tsize_recip));
}

DEFINEFN le_compact_t *
le_twin_block(void *twin, size_t bsize, size_t tsize)
{
    le_arena_t *a = twin_arena(twin);
    size_t i;
    if (a == NULL || a->cls->stride < bsize || a->cls->tsize < tsize)
        return NULL;
    i = twin_index(a, twin);
    if ((char *)twin != a->twins + i * a->cls->tsize || !bit_get(a, i, LIVE) ||
        !bit_get(a, i, GONE))
        return NULL;
    bits_off(a, i, GONE);
    return block_at(a, i);
}

/* memory for a small allocation of 'size' bytes, in the twin of a free
   place of its class, as place_take takes it; NULL where there is none */
static inline void *
small_malloc(size_t size)
{
    le_block_class_t *k = small_classes[(size + 15) / 16];
    le_arena_t *a = k->cur;
    size_t i;
    if (k->free != k->free_base)
        i = block_index(a, *--k->free);
    else if (a != NULL && a->cut < k->n)
        i = a->cut++;
    else {
        le_compact_t *c = place_take_more(k);
        if (c == NULL)
            return NULL;
        a = k->cur;
        i = block_index(a, c);
    }
    twin_held(a, i, LIVE | GONE);
    return a->twins + i * k->tsize;
}

/* The main interpreter. Another may have an allocator and a GIL of its
   own, so its allocations, which may come at the same time as the main
   one's, go to the allocator under the hook. */
static PyInterpreterState *main_interp;
#if LE_HAS_THREAD_LOCAL_TSTATE
/* the running thread's state's offset from the thread pointer, below it
   (static TLS), where tstate_found */
static bool tstate_found = false;
static long tstate_offset;
#endif

static inline bool
in_main_interp(void)
{
    PyThreadState *ts;
#if LE_HAS_THREAD_LOCAL_TSTATE
    if (tstate_found) {
        char *tp;
        __asm__("mov %%fs:0, %0" : "=r"(tp));
        ts = *(PyThreadState **)(tp + tstate_offset);
    }
    else
        ts = PyThreadState_GET();
#else
    ts = *(PyThreadState **)le_tstate_current_address();
#endif
    return ts != NULL && ts->interp == main_interp;
}

DEFINEFN le_compact_t *
le_place_block(uintptr_t p)
{
    le_arena_t *a = twin_arena((void *)p);
    size_t i;
    if (a == NULL)
        return NULL;
    i = twin_index(a, (void *)p);
    return i < a->cut ? block_at(a, i) : NULL;
}

/* The twin's size is what tp_alloc or _PyObject_GC_New asks for the
   object (compact.c:layout_class); no Python runs between the arming and
   that allocation, the first of the size in the main interpreter (a
   collection comes after it). Another interpreter, with a GIL of its own,
   may ask for that size meanwhile: it never takes the twin. */
static void *
arenas_malloc(void *ctx, size_t size)
{
    void *p;
    bool main = in_main_interp();
    if (__builtin_expect(size == handover.size, 0) && main) {
        le_arena_t *a = handover.arena;
        handover.taken = true;
        handover.size = SIZE_MAX;
        twin_held(a, handover.index, LIVE);
        return a->twins + handover.index * a->cls->tsize;
    }
    if (size <= SMALL_MAX && main && (p = small_malloc(size)) != NULL)
        return p;
    return under.malloc(under.ctx, size);
}

static void *
arenas_calloc(void *ctx, size_t nelem, size_t elsize)
{
    void *p;
    if (elsize != 0 && nelem <= SMALL_MAX / elsize && in_main_interp() &&
        (p = small_malloc(nelem * elsize)) != NULL) {
        memset(p, 0, nelem * elsize);
        return p;
    }
    return under.calloc(under.ctx, nelem, elsize);
}

static void *
arenas_realloc(void *ctx, void *ptr, size_t size)
{
    le_arena_t *a = arena_at(ptr);
    if (a != NULL) {
        size_t had = a->cls->tsize;
        void *moved;
        if (size != 0 && ((size + 15) & ~(size_t)15) == had)
            return ptr;
        moved = arenas_malloc(ctx, size);
        if (moved == NULL)
            return NULL;
        memcpy(moved, ptr, had < size ? had : size);
        twin_free(a, ptr);
        return moved;
    }
    return under.realloc(under.ctx, ptr, size);
}

/* An address in an arena is always a twin's: blocks never reach the
   object allocator, and the rest of a twins' CHUNK is never given out. */
static void
arenas_free(void *ctx, void *ptr)
{
    le_arena_t *a = arena_at(ptr);
    if (a != NULL) {
        extra_assert(twin_arena(ptr) == a);
        twin_free(a, ptr);
        return;
    }
    under.free(under.ctx, ptr);
}

DEFINEFN void
le_arenas_init(void)
{
    PyMemAllocatorEx hook = {NULL, arenas_malloc, arenas_calloc,
                             arenas_realloc, arenas_free};
    long offset;
    size_t i;
    if (le_tracemalloc_tracing() != 0)
        return;
    main_interp = PyInterpreterState_Main();
#if LE_HAS_THREAD_LOCAL_TSTATE
    if (le_tstate_thread_offset(&offset)) {
        tstate_offset = offset;
        tstate_found = true;
    }
#else
    (void)offset;
#endif
    for (i = 1; i < SMALL_MAX / 16 + 1; i++)
        if ((small_classes[i] = class_find(stride_for(0, i * 16), i * 16)) ==
            NULL)
            return;
    small_classes[0] = small_classes[1];
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &under);
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hook);
    le_untraced_object_allocator_changed();
    le_twins_on = true;
}
