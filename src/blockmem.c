/*
 * Memory for blocks and for the real objects their ids name.
 *
 * Blocks come from the object allocator found when LeJIT starts
 * (pymalloc, or the debug hooks), called directly, so that a tracemalloc
 * started later doesn't see them; where tracemalloc traced then, from
 * whatever object allocator is in at the time, as tracemalloc's hook fails
 * once it is stopped. Each size's freed blocks are kept on a list, up to
 * a cap, which compiled code pops and pushes inline, and given back at a
 * full collection.
 *
 * A block has no address of its own that Python sees. Its first id()
 * reserves memory for its real object from the same allocator, not
 * initialised and unknown to the collector, and the address its object
 * will have there is its id (compact.c:le_compact_address). Making it
 * real has CPython build the object in that memory, through a hook on the
 * object allocator put in at start-up: armed with the reservation, its
 * next allocation of the object's size on this thread is given it; every
 * other allocation and free passes to the allocator under it. Taking a
 * real object back to a block keeps its memory as the block's reservation
 * the same way: armed with it, the hook leaves its next free undone.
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

static le_block_class_t *classes = NULL;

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

LE_EXPORTED long
le_blocks_kept_count(void)
{
    le_block_class_t *k;
    long n = 0;
#if ALL_CHECKS
    n = le_blocks_quarantined();
#endif
    for (k = classes; k != NULL; k = k->next) n += (long)k->count;
    return n;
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
        k->count--;
        return c;
    }
    c = found.malloc(found.ctx, k->size);
    if (c == NULL)
        PyErr_NoMemory();
    return c;
}

DEFINEFN void
le_blocks_release(void)
{
    le_block_class_t *k;
    for (k = classes; k != NULL; k = k->next) {
        while (k->free != NULL) {
            le_compact_t *c = k->free;
            k->free = (le_compact_t *)c->head;
            found.free(found.ctx, c);
        }
        k->count = 0;
    }
}

DEFINEFN void
le_block_give_back(le_compact_t *c)
{
    found.free(found.ctx, c);
}

DEFINEFN void *
le_reserve(le_block_class_t *k)
{
    void *p = k->free;
    if (p != NULL) {
        k->free = (le_compact_t *)*(void **)p;
        k->count--;
    }
    else if ((p = found.malloc(found.ctx, k->size)) == NULL)
        return NULL;
    *(le_block_class_t **)p = k;
    return p;
}

DEFINEFN void
le_reserve_free(void *p)
{
    le_block_class_t *k = *(le_block_class_t **)p;
    if (k != NULL)
        le_block_free(k, p);
    else
        found.free(found.ctx, p);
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
