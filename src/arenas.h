#ifndef LE_ARENAS_H
#define LE_ARENAS_H
#include "psyco.h"
#include "compact.h"

/* Where blocks live (arenas.c): arenas of blocks of one class, each
   block with a twin, the slot its real object is made in. A class is
   blocks of one size with twins of one size, the object at 'presize'
   into its twin (its GC header before it); 'tsize' is 0 for blocks
   with no twin. 'free': the blocks free for reuse, chained through
   'meta', which compiled code pops (x64/ipyencoding.c:psyco_compact_new);
   it is the first field. */
struct le_block_class_s {
    le_compact_t *free;
    size_t bsize, tsize, presize;
    struct le_arena_s *cut; /* the arena new blocks are cut from */
    le_block_class_t *next;
};

/* le_block_class: the class of blocks of 'bsize' bytes and twins of
   'tsize' (0: none), objects 'presize' into them, both sizes rounded up
   to 16; NULL with a MemoryError. le_arena_block: a block of class k,
   its words anything; NULL with a MemoryError. le_arena_release: block
   c freed: its place is taken again once its twin is dead too. */
EXTERNFN le_block_class_t *
le_block_class(size_t bsize, size_t tsize, size_t presize);
EXTERNFN le_compact_t *
le_arena_block(le_block_class_t *k);
EXTERNFN void
le_arena_release(le_compact_t *c);

/* Twins. le_twins_on: whether real objects are made in twins, decided
   once, at start-up (le_arenas_init): not where tracemalloc traced then.
   le_twin_of: block c's id, the address its real object has in its twin
   (just past its GC header), or 0 where it has no twin. le_twin_arm: the
   next object allocation of 'size' bytes (what its real object's
   allocation asks for, at most its twin's size) is given c's twin; false
   (nothing armed) where c has none. le_twin_disarm: no allocation is
   given it any more; whether one was. */
EXTERNVAR bool le_twins_on;
EXTERNFN void
le_arenas_init(void);
EXTERNFN uintptr_t
le_twin_of(le_compact_t *c);
EXTERNFN bool
le_twin_arm(le_compact_t *c, size_t size);
EXTERNFN bool
le_twin_disarm(void);
/* le_twin_block: the block, live or not, whose id is 'id', or NULL where
   no block's is */
EXTERNFN le_compact_t *
le_twin_block(uintptr_t id);
/* whether p is the memory of a twin */
EXTERNFN bool
le_is_twin(void *p);

#endif /* LE_ARENAS_H */
