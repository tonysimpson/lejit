/*
 * Slots for the address id() gives a virtual instance
 * (Objects/pobject.c:PsycoInstance_Address): the one it will have once
 * real, so id(), the default repr and the default hash agree with
 * CPython's. A slot is memory in a range reserved with MAP_NORESERVE,
 * sized as tp_alloc would ask PyObject_Malloc for the instance
 * (Python/pyruntime.c:le_instance_alloc_size), from a page of slots of one
 * size class. While the instance is virtual, the slot holds a placeholder
 * object at the instance's address, whose reference the instance's vinfo_t
 * holds: if the instance dies virtual, the placeholder's dealloc frees the
 * slot. Making the instance real (le_slot_made_at) gives the slot to the
 * object allocation tp_alloc makes, so CPython builds the object there as
 * it would anywhere.
 *
 * CPython frees the object with PyObject_Free, so the object allocator is
 * hooked from the first compile that takes a slot: one range compare on
 * each free and realloc, and one compare on each malloc for the slot being
 * given. It is never taken out, as objects in slots may outlive anything.
 * It isn't put in while tracemalloc traces (le_tracemalloc_tracing): a
 * tracemalloc.stop() would then put back the allocator it found, without
 * this hook, and a slot's object would be freed by pymalloc. Started
 * after it, tracemalloc is above it and sees an object's allocation in its
 * slot and its free as any other.
 *
 * sys.getallocatedblocks counts pymalloc's blocks, and an object in a slot
 * isn't one: each holds a one-byte block from the allocator under the hook
 * instead, taken when the object is made in the slot and freed when it is
 * freed, so the count is CPython's.
 *
 * A page with no slot in use is given back with MADV_DONTNEED, unless it
 * is the only page of its size class with room, kept so that a loop taking
 * one id at a time doesn't give it back and fault it in again each round.
 */
#include "idslots.h"
#include "Python/pyruntime.h"
#include "codemanager.h"
#include "Objects/ptypeobject.h"
#include <sys/mman.h>

#define SLOTS_REGION (256UL << 20)
#define SLOTS_PAGE 4096
#define SLOTS_PAGES ((int)(SLOTS_REGION / SLOTS_PAGE))
#define SLOT_ALIGN 16
#define SLOT_CLASSES (SLOTS_PAGE / SLOT_ALIGN + 1)

/* the range, empty (no address in it) until the hook is in place */
static char *slots_base = NULL;
static size_t slots_size = 0;

typedef struct {
    uint16_t cls;       /* slot size / SLOT_ALIGN, 0 for a free page */
    uint16_t in_use;    /* slots taken */
    uint16_t bumped;    /* slots taken at least once since the page began */
    uint16_t free_slot; /* a freed slot's index + 1, which holds the next's,
                           or 0 */
    int32_t prev, next; /* in its class's list of pages with room, or the
                           free pages' list; -1 ends it */
    bool listed;        /* in its class's list */
} slot_page_t;

static slot_page_t *pages;
/* each class's first page with room, -1 for none */
static int32_t room[SLOT_CLASSES];
/* given-back pages, and the first page never used */
static int32_t free_pages = -1, next_new_page = 0;

static char *
page_at(int32_t pg)
{
    return slots_base + (size_t)pg * SLOTS_PAGE;
}

static int
slots_in_page(int cls)
{
    return SLOTS_PAGE / (cls * SLOT_ALIGN);
}

static void
room_push(int cls, int32_t pg)
{
    slot_page_t *p = &pages[pg];
    p->prev = -1;
    p->next = room[cls];
    if (room[cls] >= 0)
        pages[room[cls]].prev = pg;
    room[cls] = pg;
    p->listed = true;
}

static void
room_unlink(int cls, int32_t pg)
{
    slot_page_t *p = &pages[pg];
    if (p->prev >= 0)
        pages[p->prev].next = p->next;
    else
        room[cls] = p->next;
    if (p->next >= 0)
        pages[p->next].prev = p->prev;
    p->listed = false;
}

/* a slot of 'size' bytes, or NULL */
static char *
slot_take(size_t size)
{
    int cls = (int)((size + SLOT_ALIGN - 1) / SLOT_ALIGN);
    int32_t pg;
    slot_page_t *p;
    char *slot;
    if (cls >= SLOT_CLASSES)
        return NULL;
    pg = room[cls];
    if (pg < 0) {
        if (free_pages >= 0) {
            pg = free_pages;
            free_pages = pages[pg].next;
        }
        else if (next_new_page < SLOTS_PAGES)
            pg = next_new_page++;
        else
            return NULL;
        pages[pg] = (slot_page_t){.cls = (uint16_t)cls};
        room_push(cls, pg);
    }
    p = &pages[pg];
    if (p->free_slot) {
        slot = page_at(pg) + (size_t)(p->free_slot - 1) * cls * SLOT_ALIGN;
        p->free_slot = *(uint16_t *)slot;
    }
    else
        slot = page_at(pg) + (size_t)p->bumped++ * cls * SLOT_ALIGN;
    p->in_use++;
    if (!p->free_slot && p->bumped == slots_in_page(cls))
        room_unlink(cls, pg);
    return slot;
}

static void
slot_release(char *slot)
{
    int32_t pg = (int32_t)((size_t)(slot - slots_base) / SLOTS_PAGE);
    slot_page_t *p = &pages[pg];
    int cls = p->cls;
    if (!p->listed)
        room_push(cls, pg);
    if (--p->in_use > 0) {
        *(uint16_t *)slot = p->free_slot;
        p->free_slot =
            (uint16_t)((size_t)(slot - page_at(pg)) / (cls * SLOT_ALIGN) + 1);
        return;
    }
    if (room[cls] == pg && p->next < 0) {
        /* kept, to begin again */
        p->bumped = 0;
        p->free_slot = 0;
        return;
    }
    room_unlink(cls, pg);
    madvise(page_at(pg), SLOTS_PAGE, MADV_DONTNEED);
    p->cls = 0;
    p->next = free_pages;
    free_pages = pg;
}

static bool
in_slots(void *ptr)
{
    return (size_t)((char *)ptr - slots_base) < slots_size;
}

/*** The object allocator's hook ***/

static PyMemAllocatorEx slots_under;
/* the slot the next allocation of 'size' bytes is given, while an instance
   is made in it (SIZE_MAX, which PyObject_Malloc never asks the allocator
   for, otherwise) */
static struct {
    char *slot;
    size_t size;
} handover = {NULL, SIZE_MAX};
/* the one-byte blocks objects in slots hold for sys.getallocatedblocks */
static void **counted;
static size_t ncounted, counted_room;

static void
count_push(void)
{
    void *b = slots_under.malloc(slots_under.ctx, 1);
    if (b == NULL)
        return;
    if (ncounted == counted_room) {
        size_t n = counted_room ? 2 * counted_room : 64;
        void **c = PyMem_RawRealloc(counted, n * sizeof(void *));
        if (c == NULL) {
            slots_under.free(slots_under.ctx, b);
            return;
        }
        counted = c;
        counted_room = n;
    }
    counted[ncounted++] = b;
}

/* a slot's object freed */
static void
slot_object_freed(void *ptr)
{
    if (ncounted > 0)
        slots_under.free(slots_under.ctx, counted[--ncounted]);
    slot_release(ptr);
}

static void *
slots_malloc(void *ctx, size_t size)
{
    if (size == handover.size) {
        char *slot = handover.slot;
        handover.slot = NULL;
        handover.size = SIZE_MAX;
        count_push();
        return slot;
    }
    return slots_under.malloc(slots_under.ctx, size);
}

static void *
slots_calloc(void *ctx, size_t nelem, size_t elsize)
{
    return slots_under.calloc(slots_under.ctx, nelem, elsize);
}

static void *
slots_realloc(void *ctx, void *ptr, size_t size)
{
    if (in_slots(ptr)) {
        int32_t pg =
            (int32_t)((size_t)((char *)ptr - slots_base) / SLOTS_PAGE);
        size_t had = (size_t)pages[pg].cls * SLOT_ALIGN;
        void *moved = slots_under.malloc(slots_under.ctx, size);
        if (moved == NULL)
            return NULL;
        memcpy(moved, ptr, had < size ? had : size);
        slot_object_freed(ptr);
        return moved;
    }
    return slots_under.realloc(slots_under.ctx, ptr, size);
}

static void
slots_free(void *ctx, void *ptr)
{
    if (in_slots(ptr)) {
        slot_object_freed(ptr);
        return;
    }
    slots_under.free(slots_under.ctx, ptr);
}

static PyTypeObject Reserved_Type;

/* 1 ready, -1 never (the range couldn't be reserved), 0 not yet */
static int slots_state = 0;

DEFINEFN bool
le_slots_ready(void)
{
    PyMemAllocatorEx hook = {NULL, slots_malloc, slots_calloc, slots_realloc,
                             slots_free};
    void *base;
    int i;
    if (slots_state != 0)
        return slots_state > 0;
    if (le_tracemalloc_tracing() != 0)
        return false;
    if (PyType_Ready(&Reserved_Type) < 0) {
        PyErr_Clear();
        return false;
    }
    pages = PyMem_RawCalloc(SLOTS_PAGES, sizeof(slot_page_t));
    base = mmap(NULL, SLOTS_REGION, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (pages == NULL || base == MAP_FAILED) {
        PyMem_RawFree(pages);
        pages = NULL;
        if (base != MAP_FAILED)
            munmap(base, SLOTS_REGION);
        slots_state = -1;
        return false;
    }
    for (i = 0; i < SLOT_CLASSES; i++) room[i] = -1;
    slots_base = base;
    slots_size = SLOTS_REGION;
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &slots_under);
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hook);
    le_untraced_object_allocator_changed();
    slots_state = 1;
    return true;
}

/*** Placeholders ***/

/* The placeholder keeps the slot's offset to it in the word before it,
   inside what will be the object's GC header. */
static void
reserved_dealloc(PyObject *self);

static PyTypeObject Reserved_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit.reserved_address",
    .tp_basicsize = sizeof(PyObject),
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_dealloc = reserved_dealloc,
};

static char *
reserved_slot(PyObject *reserved)
{
    return (char *)reserved - ((size_t *)reserved)[-1];
}

static void
reserved_dealloc(PyObject *self)
{
    char *slot = reserved_slot(self);
    if (slot != handover.slot)
        slot_release(slot);
}

DEFINEFN PyObject *
le_slot_reserve(PyTypeObject *tp)
{
    size_t presize, size = le_instance_alloc_size(tp, &presize);
    char *slot;
    PyObject *reserved;
    slot = slot_take(size);
    if (slot == NULL)
        return NULL;
    reserved = (PyObject *)(slot + presize);
    ((size_t *)reserved)[-1] = presize;
    return PyObject_Init(reserved, &Reserved_Type);
}

/* No Python runs between the handover's start and the allocation (a
   collection comes after it), so the allocation of the slot's size is the
   instance's. */
DEFINEFN PyObject *
le_slot_made_at(PyTypeObject *tp, PyObject *reserved)
{
    size_t presize;
    PyObject *obj;
    extra_assert(handover.slot == NULL && Py_REFCNT(reserved) == 1);
    handover.slot = reserved_slot(reserved);
    Py_DECREF(reserved); /* reserved_dealloc leaves handover.slot */
    handover.size = le_instance_alloc_size(tp, &presize);
    obj = psyco_object_new_checked(tp);
    if (handover.slot != NULL) {
        /* not taken: the object wasn't made */
        slot_release(handover.slot);
        handover.slot = NULL;
        handover.size = SIZE_MAX;
    }
    extra_assert(obj == NULL || obj == reserved);
    return obj;
}
