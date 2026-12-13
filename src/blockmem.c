/*
 * Memory for blocks and for the real objects their ids name.
 *
 * Blocks live in pages of LeJIT's own, from mmap, each holding blocks of
 * one size, carved in turn as blocks are first taken; each size's freed
 * blocks are kept on a list, which compiled code pops and pushes inline.
 * A free block's count word is 0, and so is a slot not yet carved: the
 * cycle finder (compact.c:cycles_find) finds blocks by walking the
 * pages, as CPython's free-threaded collector finds its objects in
 * mimalloc's pages, with nothing done to list a block as it is made or
 * freed. Each look (le_blocks_looked) remembers the free list as it is;
 * a young look examines the blocks since taken from it, and those carved
 * since. It misses a block made in a slot that was alive at the last look
 * and freed since: the next whole look finds it. A whole look makes the
 * free lists again in page order, so that pages empty out, and gives
 * back the pages with no block. Python sees none of this memory: neither
 * tracemalloc nor sys.getallocatedblocks counts blocks.
 *
 * A block has no address of its own that Python sees. Its first id()
 * reserves memory for its real object from the object allocator found at
 * start-up, not initialised and unknown to the collector, and the address
 * its object will have there is its id (compact.c:le_compact_address).
 * Making it real has CPython build the object in that memory, through a
 * hook on the object allocator put in at start-up: armed with the
 * reservation, its next allocation of the object's size on this thread is
 * given it; every other allocation and free passes to the allocator under
 * it. Taking a real object back to a block keeps its memory as the
 * block's reservation the same way: armed with it, the hook leaves its
 * next free undone.
 *
 * tracemalloc.stop() puts back the allocator tracemalloc found when it
 * started. Where it traced when LeJIT started, that is the one under the
 * hook, which would take the hook out for good; so the hook is then put
 * in only while armed, over whatever allocator is in then, tracemalloc's
 * included: it tells tracemalloc of the memory it gives and of the free it
 * leaves undone, as the allocator under it would have. (Put in and taken
 * out at each arming, it would cost every arming 30 ns on 3.15, where
 * setting the allocator takes a lock; in for good, it costs CPython's
 * allocations nothing measurable.)
 */
#include "blockmem.h"
#include "codemanager.h"
#include <sys/mman.h>

/*** Pages of blocks ***/

/* a page's bytes, but for a block larger than that, which gets a page of
   its own */
#define PAGE_BYTES ((size_t)65536)
#define OS_PAGE ((size_t)4096)

/* a page: its blocks' class, where it starts and ends, how far it is
   carved ('top'), and how far it was when the finder last looked */
typedef struct {
    char *base, *end, *top, *young;
    le_block_class_t *k;
} page_t;

static page_t *pages = NULL;
static size_t npages = 0, pages_room = 0;
static le_block_class_t *classes = NULL;
DEFINEVAR size_t le_block_bytes = 0;

DEFINEFN le_block_class_t *
le_block_class(size_t size)
{
    le_block_class_t *k;
    size = (size + 15) & ~(size_t)15;
    for (k = classes; k != NULL; k = k->next)
        if (k->size == size)
            return k;
    k = PyMem_RawCalloc(1, sizeof(*k));
    if (k == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    k->size = size;
    k->next = classes;
    classes = k;
    return k;
}

/* a new page for class k to carve; false where there is no memory */
static bool
page_take(le_block_class_t *k)
{
    size_t bytes = k->size <= PAGE_BYTES
                       ? PAGE_BYTES
                       : (k->size + OS_PAGE - 1) & ~(OS_PAGE - 1);
    char *base;
    if (npages == pages_room) {
        size_t more = pages_room * 2 + 64;
        page_t *p = realloc(pages, more * sizeof(*p));
        if (p == NULL)
            return false;
        pages = p;
        pages_room = more;
    }
    /* zeroed */
    base = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED)
        return false;
    pages[npages].base = pages[npages].top = pages[npages].young = base;
    pages[npages].end = base + bytes;
    pages[npages].k = k;
    k->page = npages++;
    k->carve = base;
    k->carve_end = base + bytes / k->size * k->size;
    le_block_bytes += bytes;
    return true;
}

DEFINEFN le_compact_t *
le_block_alloc(le_block_class_t *k)
{
    le_compact_t *c = k->free;
    /* compiled code releasing the GIL makes its blocks first
       (mechanisms/gil.h) */
    extra_assert(PyGILState_Check());
    if (c != NULL) {
        k->free = (le_compact_t *)c->head;
        return c;
    }
    if (k->carve == k->carve_end && !page_take(k)) {
        PyErr_NoMemory();
        return NULL;
    }
    c = (le_compact_t *)k->carve;
    k->carve += k->size;
    pages[k->page].top = k->carve;
    return c;
}

/* fn on each block from 'from' to 'to', of 'size' bytes each */
static inline void
slots_visit(char *from, char *to, size_t size,
            void (*fn)(le_compact_t *c, void *arg), void *arg)
{
    for (; from < to; from += size)
        if (((le_compact_t *)from)->meta != 0)
            fn((le_compact_t *)from, arg);
}

/* How many of k's blocks free at the last look are still on its list, as
   they were. Its list is a stack: one still there keeps every one below
   it there. Each was given its place in 'looked', counted from the bottom,
   plus 1, in its id word, which is 0 in every block freed since, as taking
   a block writes it. */
static size_t
looked_kept(le_block_class_t *k)
{
    le_compact_t *c;
    for (c = k->free; c != NULL; c = (le_compact_t *)c->head)
        if (c->id != 0)
            return (size_t)c->id;
    return 0;
}

DEFINEFN void
le_blocks_visit(bool young, void (*fn)(le_compact_t *c, void *arg), void *arg)
{
    le_block_class_t *k;
    size_t i;
    if (young)
        for (k = classes; k != NULL; k = k->next)
            for (i = looked_kept(k); i < k->nlooked; i++)
                if (k->looked[i]->meta != 0)
                    fn(k->looked[i], arg);
    for (i = 0; i < npages; i++)
        slots_visit(young ? pages[i].young : pages[i].base, pages[i].top,
                    pages[i].k->size, fn, arg);
}

/* k's 'looked' made room for n; false where there is no memory */
static bool
looked_room(le_block_class_t *k, size_t n)
{
    le_compact_t **more;
    if (n <= k->looked_room)
        return true;
    n += n / 2 + 64;
    more = realloc(k->looked, n * sizeof(*more));
    if (more == NULL)
        return false;
    k->looked = more;
    k->looked_room = n;
    return true;
}

/* k's free list remembered: those still on it as they were kept, the
   rest given their places above them. Where there is no memory those
   freed since are left out: taken later, they are seen at the next whole
   look. */
static void
looked_update(le_block_class_t *k)
{
    le_compact_t *c;
    size_t kept = 0, pushed = 0, i;
    for (c = k->free; c != NULL && c->id == 0; c = (le_compact_t *)c->head)
        pushed++;
    if (c != NULL)
        kept = (size_t)c->id;
    k->nlooked = kept;
    if (!looked_room(k, kept + pushed))
        return;
    k->nlooked = i = kept + pushed;
    for (c = k->free; pushed-- > 0; c = (le_compact_t *)c->head) {
        k->looked[--i] = c;
        c->id = i + 1;
    }
}

/* every class's free list made again from its pages' free slots, in page
   order, and the pages with no block given back, but for each class's
   newest, which it carves; each list remembered for the young visits */
static void
pages_settle(void)
{
    le_block_class_t *k;
    size_t i, kept = 0;
#if ALL_CHECKS
    size_t was_free = 0, now_free = 0;
    for (k = classes; k != NULL; k = k->next)
        for (le_compact_t *c = k->free; c != NULL; c = (le_compact_t *)c->head)
            was_free++;
#endif
    for (k = classes; k != NULL; k = k->next) {
        k->free = NULL;
        k->nlooked = 0;
    }
    /* each list in page order, the lowest taken first: built from the
       last page's last slot down; a page with no block, but for the one
       its class carves, is taken off its list again and given back */
    for (i = npages; i-- > 0;) {
        page_t *p = &pages[i];
        le_block_class_t *pk = p->k;
        le_compact_t *was = pk->free;
        size_t was_looked = pk->nlooked;
        /* where there is no memory, none of its free blocks remembered,
           as ones freed since */
        bool room = looked_room(
            pk, pk->nlooked + (size_t)(p->top - p->base) / pk->size);
        bool any = false;
        char *at;
        p->young = p->top;
        for (at = p->top; at > p->base;) {
            le_compact_t *c = (le_compact_t *)(at -= pk->size);
            if (c->meta != 0) {
                any = true;
                continue;
            }
            c->head = (uintptr_t)pk->free;
            pk->free = c;
            c->id = 0;
#if ALL_CHECKS
            now_free++;
#endif
            if (room) {
                pk->looked[pk->nlooked] = c;
                c->id = ++pk->nlooked;
            }
        }
        if (!any && pk->page != i) {
            pk->free = was;
            pk->nlooked = was_looked;
            le_block_bytes -= (size_t)(p->end - p->base);
            munmap(p->base, (size_t)(p->end - p->base));
            p->base = NULL;
        }
    }
    for (i = 0; i < npages; i++) {
        if (pages[i].base == NULL)
            continue;
        if (pages[i].k->page == i)
            pages[i].k->page = kept;
        pages[kept++] = pages[i];
    }
    npages = kept;
#if ALL_CHECKS
    /* a slot at count 0 not on a free list would be a live block given
       out again */
    if (now_free != was_free)
        Py_FatalError("lejit: a block at count 0 not freed");
#endif
}

DEFINEFN void
le_blocks_looked(bool whole)
{
    le_block_class_t *k;
    size_t i;
    if (whole) {
        pages_settle();
        return;
    }
    for (k = classes; k != NULL; k = k->next) looked_update(k);
    for (i = 0; i < npages; i++) pages[i].young = pages[i].top;
}

/*** Reservations ***/

static le_reserve_class_t *reserve_classes = NULL;

DEFINEFN le_reserve_class_t *
le_reserve_class(size_t size)
{
    le_reserve_class_t *k;
    size = (size + 15) & ~(size_t)15;
    for (k = reserve_classes; k != NULL; k = k->next)
        if (k->size == size)
            return k;
    k = PyMem_RawCalloc(1, sizeof(*k));
    if (k == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    k->size = size;
    k->next = reserve_classes;
    reserve_classes = k;
    return k;
}

/* the object allocator found at start-up */
static PyMemAllocatorEx found;

static void *
obj_malloc(void *ctx, size_t size)
{
    return PyObject_Malloc(size);
}

static void
obj_free(void *ctx, void *p)
{
    PyObject_Free(p);
}

static void
count_live(le_compact_t *c, void *n)
{
    (void)c;
    ++*(long *)n;
}

LE_EXPORTED long
le_blocks_counted(void)
{
    le_reserve_class_t *k;
    long n = 0;
    le_blocks_visit(false, count_live, &n);
    for (k = reserve_classes; k != NULL; k = k->next) n -= (long)k->count;
    return n;
}

DEFINEFN void
le_reserves_release(void)
{
    le_reserve_class_t *k;
    for (k = reserve_classes; k != NULL; k = k->next) {
        while (k->free != NULL) {
            void *p = k->free;
            k->free = *(void **)p;
            found.free(found.ctx, p);
        }
        k->count = 0;
    }
}

DEFINEFN void *
le_reserve(le_reserve_class_t *k)
{
    void *p = k->free;
    if (p != NULL) {
        k->free = *(void **)p;
        k->count--;
    }
    else if ((p = found.malloc(found.ctx, k->size)) == NULL)
        return NULL;
    *(le_reserve_class_t **)p = k;
    return p;
}

DEFINEFN void
le_reserve_free(void *p)
{
    le_reserve_class_t *k = *(le_reserve_class_t **)p;
    if (k == NULL || k->count >= LE_RESERVES_KEPT_MOST) {
        found.free(found.ctx, p);
        return;
    }
    *(void **)p = k->free;
    k->free = p;
    k->count++;
}

/*** The hook ***/

/* what the hook passes allocations to */
static PyMemAllocatorEx under;
/* tracemalloc's domain for CPython's own memory */
#define TRACEMALLOC_DOMAIN 0
/* tracemalloc traced at start-up: the hook is in only while armed, by
   'arms' armings */
static bool traced_at_start = false;
static int arms = 0;

/* what is armed on this thread: 'size' SIZE_MAX, which the allocator is
   never asked for, where nothing is; 'given' whether it was */
static _Thread_local le_armed_t armed
    __attribute__((tls_model("initial-exec"))) = {NULL, SIZE_MAX, false};
static _Thread_local void *keep __attribute__((tls_model("initial-exec")));
static _Thread_local bool kept __attribute__((tls_model("initial-exec")));

static void *
hook_malloc(void *ctx, size_t size)
{
    if (__builtin_expect(size == armed.size, 0)) {
        armed.size = SIZE_MAX;
        armed.given = true;
        PyTraceMalloc_Track(TRACEMALLOC_DOMAIN, (uintptr_t)armed.at, size);
        return armed.at;
    }
    return under.malloc(under.ctx, size);
}

static void *
hook_calloc(void *ctx, size_t nelem, size_t elsize)
{
    if (__builtin_expect(elsize != 0 && nelem <= SIZE_MAX / elsize &&
                             nelem * elsize == armed.size,
                         0))
        return memset(hook_malloc(ctx, armed.size), 0, nelem * elsize);
    return under.calloc(under.ctx, nelem, elsize);
}

static void *
hook_realloc(void *ctx, void *ptr, size_t size)
{
    return under.realloc(under.ctx, ptr, size);
}

static void
hook_free(void *ctx, void *ptr)
{
    if (__builtin_expect(ptr == keep && ptr != NULL, 0)) {
        keep = NULL;
        kept = true;
        PyTraceMalloc_Untrack(TRACEMALLOC_DOMAIN, (uintptr_t)ptr);
        return;
    }
    under.free(under.ctx, ptr);
}

static void
hook_in(void)
{
    PyMemAllocatorEx hook = {NULL, hook_malloc, hook_calloc, hook_realloc,
                             hook_free};
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &under);
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hook);
}

/* an arming begins: the hook in, where it is in only while armed */
static inline void
arm_begin(void)
{
    if (traced_at_start && arms++ == 0)
        hook_in();
}

/* an arming ends: the hook out, where it is in only while armed; where
   something was put over it meanwhile, it stays in for good, as where
   tracemalloc didn't trace at start-up */
static inline void
arm_end(void)
{
    PyMemAllocatorEx now;
    if (!traced_at_start || --arms > 0)
        return;
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &now);
    if (now.malloc == hook_malloc)
        PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &under);
    else
        traced_at_start = false;
}

DEFINEFN le_armed_t
le_build_arm(void *p, size_t size)
{
    le_armed_t was = armed;
    arm_begin();
    armed.at = p;
    armed.size = size;
    armed.given = false;
    return was;
}

DEFINEFN bool
le_build_disarm(le_armed_t was)
{
    bool given = armed.given;
    armed = was;
    arm_end();
    return given;
}

DEFINEFN void
le_keep_arm(void *p)
{
    arm_begin();
    keep = p;
    kept = false;
}

DEFINEFN bool
le_keep_disarm(void)
{
    keep = NULL;
    arm_end();
    return kept;
}

DEFINEFN void
le_blockmem_init(void)
{
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &found);
    traced_at_start = le_tracemalloc_tracing() != 0;
    if (traced_at_start) {
        found.malloc = obj_malloc;
        found.free = obj_free;
        return;
    }
    hook_in();
    le_untraced_object_allocator_changed();
}
