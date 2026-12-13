#ifndef LE_BLOCKMEM_H
#define LE_BLOCKMEM_H
#include "psyco.h"
#include "compact.h"

/* Memory for blocks (compact.h) and for the real objects their ids name
   (blockmem.c). A class is blocks of one size, 'size' bytes, a multiple
   of 16. 'free' is its blocks freed, kept for reuse, each chained to the
   next through its head, 'count' of them, at most LE_BLOCKS_KEPT_MOST:
   past it a freed block is given back to the allocator, which can then
   give whole arenas back, as for CPython's objects. Compiled code pops and
   pushes them (x64/ipyencoding.c:psyco_compact_new, gen_block_free), so
   'free' is the first field and 'count' the second. */
struct le_block_class_s {
    le_compact_t *free;
    size_t count;
    size_t size;
    le_block_class_t *next;
};
/* lower, a program that drops and makes tens of thousands of instances of
   a class at a time pays the allocator for each of them */
#define LE_BLOCKS_KEPT_MOST 65536

/* le_block_class: the class of blocks of 'size' bytes, rounded up to 16;
   NULL with a MemoryError. le_block_alloc: a block of class k, its words
   anything; NULL with a MemoryError. le_block_free: block c, of class k,
   freed: kept on k's list, or given back where it is full.
   le_blocks_release: every block kept given back
   to the allocator, as CPython empties its own free lists at a full
   collection (compact.c:le_compact_collect, cycles_pending). Nothing reads a
   freed block: an id names its block through a weak cell
   (compact.h:LE_CELL_TARGET). */
EXTERNFN le_block_class_t *
le_block_class(size_t size);
EXTERNFN le_compact_t *
le_block_alloc(le_block_class_t *k);
EXTERNFN void
le_blocks_release(void);
EXTERNFN void
le_block_give_back(le_compact_t *c);
/* the blocks freed and kept, which sys.getallocatedblocks counts, for
   tests/jit's leak check; le_blocks_quarantined those of them checked
   builds keep from reuse (compact.c:quarantine) */
LE_EXPORTED long
le_blocks_kept_count(void);
#if ALL_CHECKS
EXTERNFN long
le_blocks_quarantined(void);
#endif
static inline void
le_block_free(le_block_class_t *k, le_compact_t *c)
{
    if (k->count >= LE_BLOCKS_KEPT_MOST) {
        le_block_give_back(c);
        return;
    }
    c->head = (uintptr_t)k->free;
    k->free = c;
    k->count++;
}

/* A reservation: memory for a real object, from the object allocator
   found at start-up, not initialised but for its first word, which says
   where it goes back to: the class it came from, or NULL for an object's
   own memory (taken back to a block), which goes back to the allocator.
   le_reserve: one of class k, popped from its list where it has one
   (compiled code pops inline: x64/ipyencoding.c:psyco_reserve_take);
   NULL with no exception set. le_reserve_free: such memory given back. */
EXTERNFN void *
le_reserve(le_block_class_t *k);
EXTERNFN void
le_reserve_free(void *p);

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
