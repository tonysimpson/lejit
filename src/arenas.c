/*
 * LeJIT's own allocator for blocks (compact.h), not CPython's: arenas,
 * each holding the blocks of one class (arenas.h), blocks of one size with
 * twins of one size. An arena is ARENA_SIZE bytes, aligned to its size, so
 * masking a block's address finds its header; its blocks come after the
 * header, and after them its twins, one per block, in memory mapped with
 * MAP_NORESERVE, which uses no memory until a page is written. Block i's
 * id is its twin's address plus the class's presize, worked out, not
 * stored: id() gives it from the block's birth, and making the block real
 * builds its real object there (compact.c:face_at_twin), so the id is
 * the object's address before and after. Blocks never move.
 *
 * CPython frees the real object with PyObject_Free, so the object
 * allocator is hooked: an address in a twin comes back to its arena. A
 * block's place is taken again only when both the block and its real
 * object are dead: 'live' has a bit for each twin holding an object,
 * 'gone' for each block freed while its twin still held one. The hook is
 * put in at start-up, unless tracemalloc traces then (a tracemalloc.stop()
 * would put back the allocator it found, without this hook, and a twin's
 * object would be freed by pymalloc); objects are then made where CPython
 * makes them and id() of a block makes it real. Started after it,
 * tracemalloc is above it and sees an object's allocation in its twin and
 * its free as any other. It is never taken out, as objects in twins may
 * outlive anything.
 *
 * sys.getallocatedblocks counts pymalloc's blocks, and an object in a twin
 * isn't one: each holds a one-byte block from the allocator under the hook
 * instead, taken when the object is made in the twin and freed when it is
 * freed, so the count is CPython's.
 *
 * The hook finds an arena from any address in it through a two-level
 * table by ARENA_SIZE (an arena bigger than one, for a block that doesn't
 * fit, has an entry for each part). Arenas are kept for good, and their
 * free blocks reused.
 */
#include "arenas.h"
#include "codemanager.h"
#include <sys/mman.h>

#define ARENA_SHIFT 18
#define ARENA_SIZE ((size_t)1 << ARENA_SHIFT)
#define ADDRESS_BITS 47
#define TOP_SHIFT 33
#define LEAF_COUNT ((size_t)1 << (TOP_SHIFT - ARENA_SHIFT))

typedef struct le_arena_s {
    le_block_class_t *cls;
    char *blocks;
    char *twins; /* NULL where the class has none */
    size_t n;    /* blocks it has room for */
    size_t cut;  /* blocks cut from it so far */
    uint64_t *live, *gone;
} le_arena_t;

#define ARENA_OF(p) ((le_arena_t *)((uintptr_t)(p) & ~(ARENA_SIZE - 1)))

DEFINEVAR bool le_twins_on = false;

static le_block_class_t *classes = NULL;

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

/* the header's bytes for n blocks, a multiple of 16 */
static size_t
header_size(size_t n)
{
    return (sizeof(le_arena_t) + 2 * ((n + 63) / 64) * sizeof(uint64_t) + 15) &
           ~(size_t)15;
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

/* a new arena of class k, which new blocks are cut from; NULL with a
   MemoryError */
static le_arena_t *
arena_new(le_block_class_t *k)
{
    size_t per = k->bsize + k->tsize, n, size = ARENA_SIZE;
    char *m;
    le_arena_t *a;
    n = (ARENA_SIZE - sizeof(le_arena_t)) / per;
    while (n > 0 && header_size(n) + n * per > ARENA_SIZE) n--;
    if (n == 0) {
        /* one block, in an arena of its own as big as it needs */
        n = 1;
        while (size < header_size(1) + per) size *= 2;
    }
    m = aligned_map(size);
    if (m == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    a = (le_arena_t *)m;
    a->cls = k;
    a->n = n;
    a->cut = 0;
    a->live = (uint64_t *)(a + 1);
    a->gone = a->live + (n + 63) / 64;
    a->blocks = m + header_size(n);
    a->twins = k->tsize ? a->blocks + n * k->bsize : NULL;
    if (k->tsize && !table_set(m, size, a)) {
        munmap(m, size);
        PyErr_NoMemory();
        return NULL;
    }
    k->cut = a;
    return a;
}

DEFINEFN le_block_class_t *
le_block_class(size_t bsize, size_t tsize, size_t presize)
{
    le_block_class_t *k;
    bsize = (bsize + 15) & ~(size_t)15;
    tsize = (tsize + 15) & ~(size_t)15;
    if (tsize == 0)
        presize = 0;
    for (k = classes; k != NULL; k = k->next)
        if (k->bsize == bsize && k->tsize == tsize && k->presize == presize)
            return k;
    k = PyMem_RawCalloc(1, sizeof(*k));
    if (k == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    k->bsize = bsize;
    k->tsize = tsize;
    k->presize = presize;
    k->next = classes;
    classes = k;
    return k;
}

DEFINEFN le_compact_t *
le_arena_block(le_block_class_t *k)
{
    le_compact_t *c = k->free;
    le_arena_t *a;
    if (c != NULL) {
        k->free = (le_compact_t *)c->meta;
        return c;
    }
    a = k->cut;
    if ((a == NULL || a->cut == a->n) && (a = arena_new(k)) == NULL)
        return NULL;
    return (le_compact_t *)(a->blocks + a->cut++ * k->bsize);
}

static inline size_t
block_index(le_arena_t *a, le_compact_t *c)
{
    return (size_t)((char *)c - a->blocks) / a->cls->bsize;
}

static inline void
block_push(le_block_class_t *k, le_compact_t *c)
{
    c->meta = (uintptr_t)k->free;
    k->free = c;
}

DEFINEFN void
le_arena_release(le_compact_t *c)
{
    le_arena_t *a = ARENA_OF(c);
    size_t i;
    if (a->twins != NULL) {
        i = block_index(a, c);
        if (bit_get(a->live, i)) {
            /* its place waits for its real object */
            bit_put(a->gone, i, true);
            return;
        }
    }
    block_push(a->cls, c);
}

DEFINEFN uintptr_t
le_twin_of(le_compact_t *c)
{
    le_arena_t *a = ARENA_OF(c);
    if (a->twins == NULL)
        return 0;
    return (uintptr_t)(a->twins + block_index(a, c) * a->cls->tsize +
                       a->cls->presize);
}

/*** The object allocator's hook ***/

static PyMemAllocatorEx under;
/* the twin the next allocation of 'size' bytes is given, while a real
   object is made in it (SIZE_MAX, which PyObject_Malloc never asks the
   allocator for, otherwise) */
static struct {
    le_arena_t *arena;
    size_t index;
    size_t size;
    bool taken;
} handover = {NULL, 0, SIZE_MAX, false};
/* the one-byte blocks objects in twins hold for sys.getallocatedblocks */
static void **counted;
static size_t ncounted, counted_room;

static void
count_push(void)
{
    void *b = under.malloc(under.ctx, 1);
    if (b == NULL)
        return;
    if (ncounted == counted_room) {
        size_t n = counted_room ? 2 * counted_room : 64;
        void **c = PyMem_RawRealloc(counted, n * sizeof(void *));
        if (c == NULL) {
            under.free(under.ctx, b);
            return;
        }
        counted = c;
        counted_room = n;
    }
    counted[ncounted++] = b;
}

DEFINEFN bool
le_twin_arm(le_compact_t *c, size_t size)
{
    le_arena_t *a = ARENA_OF(c);
    if (!le_twins_on || a->twins == NULL || size == 0)
        return false;
    extra_assert(handover.size == SIZE_MAX && size <= a->cls->tsize);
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
    handover.arena = NULL;
    handover.size = SIZE_MAX;
    handover.taken = false;
    return taken;
}

/* the twin of arena a at p, whose object is freed: the block's place
   free again where the block is gone */
static void
twin_freed(le_arena_t *a, char *p)
{
    size_t i = (size_t)(p - a->twins) / a->cls->tsize;
    if (ncounted > 0)
        under.free(under.ctx, counted[--ncounted]);
    bit_put(a->live, i, false);
    if (bit_get(a->gone, i)) {
        bit_put(a->gone, i, false);
        block_push(a->cls, (le_compact_t *)(a->blocks + i * a->cls->bsize));
    }
}

/* the arena whose twins hold p, else NULL */
static inline le_arena_t *
twin_arena(void *p)
{
    le_arena_t *a = arena_at(p);
    return a != NULL && (char *)p >= a->twins ? a : NULL;
}

DEFINEFN bool
le_is_twin(void *p)
{
    return twin_arena(p) != NULL;
}

DEFINEFN le_compact_t *
le_twin_block(uintptr_t id)
{
    le_arena_t *a = twin_arena((void *)id);
    size_t at, i;
    if (a == NULL || id < (uintptr_t)a->twins + a->cls->presize)
        return NULL;
    at = id - (uintptr_t)a->twins - a->cls->presize;
    i = at / a->cls->tsize;
    if (at % a->cls->tsize != 0 || i >= a->cut)
        return NULL;
    return (le_compact_t *)(a->blocks + i * a->cls->bsize);
}

/* The twin's size is what tp_alloc or _PyObject_GC_New asks for the
   object (compact.c:layout_class); no Python runs between the arming and
   that allocation, the first of the size (a collection comes after it). */
static void *
arenas_malloc(void *ctx, size_t size)
{
    if (size == handover.size && !handover.taken) {
        le_arena_t *a = handover.arena;
        handover.taken = true;
        bit_put(a->live, handover.index, true);
        count_push();
        return a->twins + handover.index * a->cls->tsize;
    }
    return under.malloc(under.ctx, size);
}

static void *
arenas_calloc(void *ctx, size_t nelem, size_t elsize)
{
    return under.calloc(under.ctx, nelem, elsize);
}

static void *
arenas_realloc(void *ctx, void *ptr, size_t size)
{
    le_arena_t *a = ptr != NULL ? twin_arena(ptr) : NULL;
    if (a != NULL) {
        size_t had = a->cls->tsize;
        void *moved = under.malloc(under.ctx, size);
        if (moved == NULL)
            return NULL;
        memcpy(moved, ptr, had < size ? had : size);
        twin_freed(a, ptr);
        return moved;
    }
    return under.realloc(under.ctx, ptr, size);
}

static void
arenas_free(void *ctx, void *ptr)
{
    le_arena_t *a = twin_arena(ptr);
    if (a != NULL) {
        twin_freed(a, ptr);
        return;
    }
    under.free(under.ctx, ptr);
}

DEFINEFN void
le_arenas_init(void)
{
    PyMemAllocatorEx hook = {NULL, arenas_malloc, arenas_calloc,
                             arenas_realloc, arenas_free};
    if (le_tracemalloc_tracing() != 0)
        return;
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &under);
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hook);
    le_untraced_object_allocator_changed();
    le_twins_on = true;
}
