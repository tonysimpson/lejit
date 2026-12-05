/*
 * LeJIT's own allocator, for blocks (compact.h) and, once LeJIT is
 * imported, for CPython's small objects too: arenas, each holding the
 * places of one class (arenas.h), a place being a block and its twin, the
 * slot its real object is made in. An arena is ARENA_SIZE bytes, aligned
 * to its size, so masking a block's address finds its header; its blocks
 * come after the header, 'stride' bytes apart, and after them, from a page
 * boundary, its twins, one per block, in memory mapped with MAP_NORESERVE,
 * which uses no memory until a page is written. Block i's id is its twin's
 * address plus its layout's presize, worked out, not stored: id() gives it
 * from the block's birth, and making the block real builds its real object
 * there (compact.c:face_at_twin), so the id is the object's address before
 * and after. Blocks never move.
 *
 * The object allocator is hooked, at start-up: an allocation of up to
 * SMALL_MAX bytes (pymalloc's limit) is given the twin of a free place of
 * the class of its size, rounded up to 16, whose stride is room for the
 * largest block a real object of that size can have, so that the object
 * can later become a block at the same place, with the same id. Bigger
 * ones go to the allocator the hook found ('under'), as does a free of an
 * address not in a twin (objects made before the hook went in). A place is
 * free only when both its block and its twin are dead: 'live' has a bit for
 * each twin holding an object, 'gone' for each place whose block side is
 * not in use while its twin is live. Free places are a stack of their
 * blocks' addresses, outside the arenas, so that nothing in an arena is
 * written for a place that isn't in use, and each arena counts the live
 * twins on each of its twin pages. A page that comes to hold none is
 * queued, and once GIVE_BACK_BATCH pages are, those that still hold none
 * are given back to the kernel (madvise) together: a page emptied is often
 * filled again soon, and giving it back each time costs a system call and
 * a page fault. Block pages are kept.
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
 * The hook finds an arena from any address in it through a two-level
 * table by ARENA_SIZE (an arena bigger than one, for a block that doesn't
 * fit, has an entry for each part). Arenas are kept for good, and their
 * free places reused.
 */
#include "arenas.h"
#include "codemanager.h"
#include "Python/pyruntime.h"
#include <sys/mman.h>

#define ARENA_SHIFT 18
#define ARENA_SIZE ((size_t)1 << ARENA_SHIFT)
#define ADDRESS_BITS 47
#define TOP_SHIFT 33
#define LEAF_COUNT ((size_t)1 << (TOP_SHIFT - ARENA_SHIFT))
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
    size_t n;    /* places it has room for */
    size_t cut;  /* places cut from it so far */
    uint64_t *live, *gone;
    uint16_t *pages; /* live twins on each twin page, and PAGE_QUEUED */
} le_arena_t;

#define ARENA_OF(p) ((le_arena_t *)((uintptr_t)(p) & ~(ARENA_SIZE - 1)))

DEFINEVAR bool le_twins_on = false;

static le_block_class_t *classes = NULL;
/* the class of each small allocation size, by its size / 16 */
static le_block_class_t *small_classes[SMALL_MAX / 16 + 1];

static le_arena_t **table[(size_t)1 << (ADDRESS_BITS - TOP_SHIFT)];

/* the arena an address of one of its twins is in, else NULL */
static inline le_arena_t *
arena_at(void *p)
{
    uintptr_t a = (uintptr_t)p;
    le_arena_t **leaf;
    if (a >> ADDRESS_BITS)
        return NULL;
    leaf = table[a >> TOP_SHIFT];
    if (leaf == NULL)
        return NULL;
    return leaf[(a >> ARENA_SHIFT) & (LEAF_COUNT - 1)];
}

static bool
table_set(char *start, size_t size, le_arena_t *a)
{
    uintptr_t p;
    for (p = (uintptr_t)start; p < (uintptr_t)start + size; p += ARENA_SIZE) {
        le_arena_t ***leaf;
        if (p >> ADDRESS_BITS)
            return false;
        leaf = &table[p >> TOP_SHIFT];
        if (*leaf == NULL && (*leaf = PyMem_RawCalloc(
                                  LEAF_COUNT, sizeof(le_arena_t *))) == NULL)
            return false;
        (*leaf)[(p >> ARENA_SHIFT) & (LEAF_COUNT - 1)] = a;
    }
    return true;
}

static inline bool
bit_get(const uint64_t *bits, size_t i)
{
    return (bits[i / 64] >> (i % 64)) & 1;
}

static inline void
bit_put(uint64_t *bits, size_t i, bool on)
{
    if (on)
        bits[i / 64] |= (uint64_t)1 << (i % 64);
    else
        bits[i / 64] &= ~((uint64_t)1 << (i % 64));
}

/* the twin pages of n twins of tsize bytes */
static inline size_t
twin_pages(size_t n, size_t tsize)
{
    return (n * tsize + PAGE - 1) / PAGE;
}

/* the header's bytes for n places of class k, a multiple of 16 */
static size_t
header_size(le_block_class_t *k, size_t n)
{
    return (sizeof(le_arena_t) + 2 * ((n + 63) / 64) * sizeof(uint64_t) +
            twin_pages(n, k->tsize) * sizeof(uint16_t) + 15) &
           ~(size_t)15;
}

/* where the twins of an arena of n places of class k start, from its
   start; its size from its start is that plus n * tsize */
static size_t
twins_at(le_block_class_t *k, size_t n)
{
    size_t end = header_size(k, n) + n * k->stride;
    return k->tsize ? (end + PAGE - 1) & ~(PAGE - 1) : end;
}

/* 'size' bytes of memory aligned to 'size', a power of two at least
   ARENA_SIZE; NULL where there is none */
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

/* a new arena of class k, which new places are cut from, with room on
   the class's free stack for all its places; NULL where there is no
   memory, with no exception set */
static le_arena_t *
arena_new(le_block_class_t *k)
{
    size_t per = k->stride + k->tsize, n, size = ARENA_SIZE;
    size_t had = k->free - k->free_base;
    le_compact_t **stack;
    char *m;
    le_arena_t *a;
    n = (ARENA_SIZE - sizeof(le_arena_t)) / per;
    while (n > 0 && twins_at(k, n) + n * k->tsize > ARENA_SIZE) n--;
    if (n == 0) {
        /* one place, in an arena of its own as big as it needs */
        n = 1;
        while (size < twins_at(k, 1) + k->tsize) size *= 2;
    }
    m = aligned_map(size);
    if (m == NULL)
        return NULL;
    a = (le_arena_t *)m;
    a->cls = k;
    a->n = n;
    a->cut = 0;
    a->live = (uint64_t *)(a + 1);
    a->gone = a->live + (n + 63) / 64;
    a->pages = (uint16_t *)(a->gone + (n + 63) / 64);
    a->blocks = m + header_size(k, n);
    a->twins = k->tsize ? m + twins_at(k, n) : NULL;
    if (k->tsize && !table_set(m, size, a)) {
        munmap(m, size);
        return NULL;
    }
    /* every place can be on the stack at once */
    stack = PyMem_RawRealloc(k->free_base,
                             (k->places + n) * sizeof(le_compact_t *));
    if (stack == NULL) {
        if (k->tsize)
            table_set(m, size, NULL);
        munmap(m, size);
        return NULL;
    }
    k->free_base = stack;
    k->free = stack + had;
    k->places += n;
    k->cut = a;
    return a;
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
block_index(le_arena_t *a, le_compact_t *c)
{
    return (uint32_t)((char *)c - a->blocks) / (uint32_t)a->cls->stride;
}

/* a free place of class k, its block's address; NULL where there is no
   memory, with no exception set */
static inline le_compact_t *
place_take(le_block_class_t *k)
{
    le_arena_t *a;
    if (k->free != k->free_base)
        return *--k->free;
    a = k->cut;
    if ((a == NULL || a->cut == a->n) && (a = arena_new(k)) == NULL)
        return NULL;
    return (le_compact_t *)(a->blocks + a->cut++ * k->stride);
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
    le_arena_t *a = ARENA_OF(c);
    if (a->twins != NULL && bit_get(a->live, block_index(a, c))) {
        /* its place waits for its real object */
        bit_put(a->gone, block_index(a, c), true);
        return;
    }
    *a->cls->free++ = c;
}

DEFINEFN uintptr_t
le_twin_of(le_compact_t *c, size_t presize)
{
    le_arena_t *a = ARENA_OF(c);
    if (a->twins == NULL)
        return 0;
    return (uintptr_t)(a->twins + block_index(a, c) * a->cls->tsize + presize);
}

/*** The object allocator's hook ***/

static PyMemAllocatorEx under;
/* the twin the next allocation of 'size' bytes is given, while a real
   object is made in it (SIZE_MAX, which PyObject_Malloc never asks the
   allocator for, otherwise) */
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
    le_arena_t *a = ARENA_OF(c);
    if (!le_twins_on || a->twins == NULL || size == 0)
        return false;
    extra_assert(size <= a->cls->tsize);
    if (handover.size != SIZE_MAX) {
        if (handover_nouter == HANDOVER_OUTER_MAX)
            return false;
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

/* twin i of arena a holds an object now: its pages hold one more */
static void
twin_held(le_arena_t *a, size_t i)
{
    size_t t = a->cls->tsize, p;
    bit_put(a->live, i, true);
    for (p = i * t / PAGE; p <= (i * t + t - 1) / PAGE; p++) a->pages[p]++;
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

/* twin i of arena a, whose object is freed: its pages hold one fewer,
   queued where they hold none, and the place free again where its block
   side is unused */
static void
twin_freed(le_arena_t *a, size_t i)
{
    size_t t = a->cls->tsize, p;
#if ALL_CHECKS
    le_twins_live--;
#endif
    bit_put(a->live, i, false);
    for (p = i * t / PAGE; p <= (i * t + t - 1) / PAGE; p++)
        if (--a->pages[p] == 0) {
            a->pages[p] = PAGE_QUEUED;
            queued[nqueued++] = a->twins + p * PAGE;
            if (nqueued == GIVE_BACK_BATCH)
                queued_give_back();
        }
    if (bit_get(a->gone, i)) {
        bit_put(a->gone, i, false);
        *a->cls->free++ = (le_compact_t *)(a->blocks + i * a->cls->stride);
    }
}

/* the arena whose twins hold p, else NULL */
static inline le_arena_t *
twin_arena(void *p)
{
    le_arena_t *a = arena_at(p);
    return a != NULL && (char *)p >= a->twins ? a : NULL;
}

static inline size_t
twin_index(le_arena_t *a, void *p)
{
    return (uint32_t)((char *)p - a->twins) / (uint32_t)a->cls->tsize;
}

DEFINEFN le_compact_t *
le_twin_block(void *twin, size_t bsize, size_t tsize)
{
    le_arena_t *a = twin_arena(twin);
    size_t i;
    if (a == NULL || a->cls->stride < bsize || a->cls->tsize < tsize ||
        (size_t)((char *)twin - a->twins) % a->cls->tsize != 0)
        return NULL;
    i = twin_index(a, twin);
    if (!bit_get(a->live, i) || !bit_get(a->gone, i))
        return NULL;
    bit_put(a->gone, i, false);
    return (le_compact_t *)(a->blocks + i * a->cls->stride);
}

/* memory for a small allocation of 'size' bytes, in the twin of a free
   place of its class; NULL where there is none */
static void *
small_malloc(size_t size)
{
    size_t tsize = size ? (size + 15) & ~(size_t)15 : 16;
    le_block_class_t *k = small_classes[tsize / 16];
    le_compact_t *c;
    le_arena_t *a;
    size_t i;
    if (k == NULL && (k = small_classes[tsize / 16] =
                          class_find(stride_for(0, tsize), tsize)) == NULL)
        return NULL;
    if ((c = place_take(k)) == NULL)
        return NULL;
    a = ARENA_OF(c);
    i = block_index(a, c);
    bit_put(a->gone, i, true);
    twin_held(a, i);
    return a->twins + i * tsize;
}

/* The main interpreter. Another may have an allocator and a GIL of its
   own, so its allocations, which may come at the same time as the main
   one's, go to the allocator under the hook. */
static PyInterpreterState *main_interp;
#if LE_HAS_THREAD_LOCAL_TSTATE
static long tstate_offset = -1;
#endif

static inline bool
in_main_interp(void)
{
    PyThreadState *ts;
#if LE_HAS_THREAD_LOCAL_TSTATE
    if (tstate_offset >= 0) {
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
    return i < a->cut ? (le_compact_t *)(a->blocks + i * a->cls->stride)
                      : NULL;
}

/* The twin's size is what tp_alloc or _PyObject_GC_New asks for the
   object (compact.c:layout_class); no Python runs between the arming and
   that allocation, the first of the size (a collection comes after it). */
static void *
arenas_malloc(void *ctx, size_t size)
{
    void *p;
    if (size == handover.size && !handover.taken) {
        le_arena_t *a = handover.arena;
        handover.taken = true;
        twin_held(a, handover.index);
        return a->twins + handover.index * a->cls->tsize;
    }
    if (size <= SMALL_MAX && in_main_interp() &&
        (p = small_malloc(size)) != NULL)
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
    le_arena_t *a = ptr != NULL ? twin_arena(ptr) : NULL;
    if (a != NULL) {
        size_t had = a->cls->tsize;
        void *moved;
        if (size != 0 && ((size + 15) & ~(size_t)15) == had)
            return ptr;
        moved = arenas_malloc(ctx, size);
        if (moved == NULL)
            return NULL;
        memcpy(moved, ptr, had < size ? had : size);
        twin_freed(a, twin_index(a, ptr));
        return moved;
    }
    return under.realloc(under.ctx, ptr, size);
}

static void
arenas_free(void *ctx, void *ptr)
{
    le_arena_t *a = twin_arena(ptr);
    if (a != NULL) {
        twin_freed(a, twin_index(a, ptr));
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
    if (le_tracemalloc_tracing() != 0)
        return;
    main_interp = PyInterpreterState_Main();
#if LE_HAS_THREAD_LOCAL_TSTATE
    if (le_tstate_thread_offset(&offset))
        tstate_offset = offset;
#else
    (void)offset;
#endif
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &under);
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hook);
    le_untraced_object_allocator_changed();
    le_twins_on = true;
}
