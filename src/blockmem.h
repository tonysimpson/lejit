#ifndef LE_BLOCKMEM_H
#define LE_BLOCKMEM_H
#include "psyco.h"
#include "compact.h"

/* Memory for blocks (compact.h) and for the real objects their ids name
   (blockmem.c). A class is blocks of one size, 'size' bytes, a multiple
   of 16, carved from pages of LeJIT's own that hold only its blocks.
   'free' is its blocks freed, kept for reuse, each chained to the next
   through its head. Compiled code pops and pushes them
   (x64/ipyencoding.c:psyco_compact_new, gen_block_free), so 'free' is the
   first field. A block's count word ('meta') is 0 while it is free, and a
   page's slots not yet carved are 0: so a walk of the pages finds every
   block, a slot with a count being a block (le_blocks_visit). The rest is
   blockmem.c's. */
struct le_block_class_s {
    le_compact_t *free;
    size_t size;
    /* the rest of its newest page, carved as blocks are first taken, and
       that page's place in the table of pages */
    char *carve, *carve_end;
    size_t page;
    /* its free list as it was when the finder last looked, last to first
       (blockmem.c:looked_update) */
    le_compact_t **looked;
    size_t nlooked, looked_room;
    le_block_class_t *next;
};

/* le_block_class: the class of blocks of 'size' bytes, rounded up to 16;
   NULL with a MemoryError. le_block_alloc: a block of class k, its words
   anything but its count, which is 0; NULL with a MemoryError.
   le_block_free: block c, of class k, its count 0, freed: kept on k's
   list. Nothing reads a freed block: an id names its block through a
   weak cell (compact.h:LE_CELL_TARGET). */
EXTERNFN le_block_class_t *
le_block_class(size_t size);
EXTERNFN le_compact_t *
le_block_alloc(le_block_class_t *k);
static inline void
le_block_free(le_block_class_t *k, le_compact_t *c)
{
    extra_assert(c->meta == 0);
    c->head = (uintptr_t)k->free;
    k->free = c;
}

/* le_blocks_visit: fn called on each block whose count isn't 0 (made
   real or not), in every page; or, 'young', on those made since the
   finder last looked, as far as le_blocks_looked can tell: those in
   slots free then, and in slots carved since. fn frees nothing.
   le_blocks_looked: the finder has looked, and the blocks free now are
   remembered for the next young visit; 'whole', the free lists are first
   made again in page order and the pages with no block given back.
   le_block_bytes: the bytes in pages. */
EXTERNFN void
le_blocks_visit(bool young, void (*fn)(le_compact_t *c, void *arg), void *arg);
EXTERNFN void
le_blocks_looked(bool whole);
EXTERNVAR size_t le_block_bytes;

/* What tests/jit's leak check adds to sys.getallocatedblocks(), which
   counts neither blocks nor what pymalloc doesn't hold: the blocks alive,
   less the reservations kept freed for reuse, which it counts */
LE_EXPORTED long
le_blocks_counted(void);

/* A reservation: memory for a real object, from the object allocator
   found at start-up (CPython frees the object made in it), not
   initialised but for its first word, which says where it goes back to:
   the class it came from, or NULL for an object's own memory (taken back
   to a block), which goes back to the allocator. A class is reservations
   of one size, 'size' bytes, a multiple of 16; 'free' those freed, kept
   for reuse, chained through their first word, 'count' of them, at most
   LE_RESERVES_KEPT_MOST: past it one freed is given back to the
   allocator, which can then give whole arenas back. Compiled code pops
   them (x64/ipyencoding.c:psyco_reserve_take), so 'free' is the first
   field and 'count' the second.
   le_reserve_class: the class of reservations of 'size' bytes; NULL with
   a MemoryError. le_reserve: one of class k, popped from its list where
   it has one; NULL with no exception set. le_reserve_free: such memory
   given back. le_reserves_release: every one kept given back to the
   allocator, as CPython empties its own free lists at a full collection
   (compact.c:free_lists_release). */
struct le_reserve_class_s {
    void *free;
    size_t count;
    size_t size;
    le_reserve_class_t *next;
};
/* lower, a program that drops and makes tens of thousands of instances of
   a class at a time pays the allocator for each of them */
#define LE_RESERVES_KEPT_MOST 65536
EXTERNFN le_reserve_class_t *
le_reserve_class(size_t size);
EXTERNFN void *
le_reserve(le_reserve_class_t *k);
EXTERNFN void
le_reserve_free(void *p);
EXTERNFN void
le_reserves_release(void);

/* The object allocator's hook. le_build_arm: on this thread, the next
   object allocation of 'size' bytes is given p, memory from le_reserve;
   what was armed before is returned for le_build_disarm, which puts it
   back and says whether p was given. le_keep_arm: on this thread, the next
   free of p leaves its memory as it is; le_keep_disarm: whether one did. */
typedef struct {
    void *at;
    size_t size;
    bool given;
} le_armed_t;
EXTERNFN le_armed_t
le_build_arm(void *p, size_t size);
EXTERNFN bool
le_build_disarm(le_armed_t was);
EXTERNFN void
le_keep_arm(void *p);
EXTERNFN bool
le_keep_disarm(void);
EXTERNFN void
le_blockmem_init(void);

#endif /* LE_BLOCKMEM_H */
