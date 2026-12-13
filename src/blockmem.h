#ifndef LE_BLOCKMEM_H
#define LE_BLOCKMEM_H
#include "psyco.h"
#include "compact.h"

/* Memory for blocks (compact.h) and for the real objects their ids name
   (blockmem.c). A class is blocks of one size, 'size' bytes, a multiple
   of 16. 'free' is its blocks freed, kept for reuse, each chained to the
   next through its head; compiled code pops and pushes them
   (x64/ipyencoding.c:psyco_compact_new, gen_block_free), so it is the
   first field. */
struct le_block_class_s {
    le_compact_t *free;
    size_t size;
    le_block_class_t *next;
};

/* le_block_class: the class of blocks of 'size' bytes, rounded up to 16;
   NULL with a MemoryError. le_block_alloc: a block of class k, its words
   anything; NULL with a MemoryError. le_block_free: block c, of class k,
   freed: kept on k's list. le_blocks_release: every block kept given back
   to the allocator, as CPython empties its own free lists at a full
   collection (compact.c:le_compact_collect). Nothing reads a freed block:
   an id names its block through a weak cell (compact.h:LE_CELL_TARGET). */
EXTERNFN le_block_class_t *
le_block_class(size_t size);
EXTERNFN le_compact_t *
le_block_alloc(le_block_class_t *k);
EXTERNFN void
le_blocks_release(void);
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
    c->head = (uintptr_t)k->free;
    k->free = c;
}

/* le_reserve: memory for a real object whose allocation asks for 'size'
   bytes, from the object allocator found at start-up, not initialised;
   NULL with no exception set. le_reserve_free: such memory given back. */
EXTERNFN void *
le_reserve(size_t size);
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
