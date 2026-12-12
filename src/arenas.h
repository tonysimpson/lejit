#ifndef LE_ARENAS_H
#define LE_ARENAS_H
#include "psyco.h"
#include "compact.h"

/* Where blocks and, once LeJIT is imported, CPython's small objects live
   (arenas.c): arenas of one class, each place in them a block and a twin,
   the slot a real object is made in. A class is twins of one size,
   'tsize', with blocks 'stride' bytes apart, room for the largest block
   whose real object is of that size; 'tsize' is 0 for blocks with no twin.
   'free' and 'free_base': the stack of free places of the arena 'cur',
   which places are taken from, block addresses, which compiled code pops
   (x64/ipyencoding.c:psyco_compact_new); 'free' is the first field, its
   top. 'cur_blocks': where the blocks of 'cur' start, its 'n' places
   'stride' apart, NULL with no 'cur': compiled code pushes a block of
   'cur' freed (x64/ipyencoding.c:gen_block_free). 'partial': the class's other
   arenas with a free place, the one given one last first. 'n' places an arena;
   an index is an offset times its reciprocal (0 where n is 1), shifted down
   by 32. */
struct le_block_class_s {
    le_compact_t **free;
    le_compact_t **free_base;
    size_t stride, tsize;
    size_t n;
    uint64_t stride_recip, tsize_recip;
    struct le_arena_s *cur;
    char *cur_blocks;
    struct le_arena_s *partial;
    le_block_class_t *next;
};

/* le_block_class: the class of blocks of 'bsize' bytes and twins of
   'tsize' (0: none), both rounded up to 16; NULL with a MemoryError.
   le_arena_block: a block of class k, its words anything; NULL with a
   MemoryError. le_arena_release: block c freed: its place is taken again
   once its twin is dead too. */
EXTERNFN le_block_class_t *
le_block_class(size_t bsize, size_t tsize);
EXTERNFN le_compact_t *
le_arena_block(le_block_class_t *k);
EXTERNFN void
le_arena_release(le_compact_t *c);

/* Twins. le_twins_on: whether LeJIT's arenas hold real objects, decided
   once, at start-up (le_arenas_init): not where tracemalloc traced then.
   le_twin_of: block c's id, the address its real object has in its twin,
   'presize' bytes in (its GC header and what is before it), or 0 where it
   has no twin. le_twin_arm: the
   next object allocation of 'size' bytes (what its real object's
   allocation asks for, at most its twin's size) is given c's twin; false
   (nothing armed) only where c has none. le_twin_disarm: no allocation
   is given it any more; whether one was. */
EXTERNVAR bool le_twins_on;
#if ALL_CHECKS
/* objects in twins now: sys.getallocatedblocks doesn't count them */
EXTERNVAR long le_twins_live;
#endif
EXTERNFN void
le_arenas_init(void);
EXTERNFN uintptr_t
le_twin_of(le_compact_t *c, size_t presize);
EXTERNFN bool
le_twin_arm(le_compact_t *c, size_t size);
EXTERNFN bool
le_twin_disarm(void);
/* le_twin_block: the block of the place whose twin is 'twin', where its
   twin holds a real object while its block side is unused, and the place
   has room for a block of bsize bytes whose real object takes tsize, the
   block side then in use; else NULL. The caller frees the twin's object
   at once (PyObject_Free), which leaves the place to the block. Its class
   may be another than the block's layout's: a class's real objects can
   grow or shrink (CPython's class keys), and a block is freed to the
   class of its place. */
EXTERNFN le_compact_t *
le_twin_block(void *twin, size_t bsize, size_t tsize);
/* le_place_block: the block of the place whose twin p is in, live or
   not, or NULL where p is in none */
EXTERNFN le_compact_t *
le_place_block(uintptr_t p);
/* whether p is the twin an armed le_twin_arm gave */
EXTERNFN bool
le_twin_handed(void *p);

#endif /* LE_ARENAS_H */
