#ifndef LE_COMPACT_H
#define LE_COMPACT_H
#include "psyco.h"

/* A compact instance (compact.c): an instance of a plain class kept in
   LeJIT's own heap instead of CPython's. 'head' is its layout, or, once
   made real, the real object with the low bit set, which the block holds a
   reference to until it is forgotten (the low bit alone). Each slot is
   NULL (not set), a real object, which the block holds a reference to, or
   another compact instance with the low bit set. A real object never
   refers to a compact one, so the heap is reachable only from compiled
   code's registers and stack and from other compact instances. The head
   also has LE_COMPACT_LINKED set once another block's slot refers to it,
   and LE_COMPACT_HELD while the frame that made it holds it across a
   compiled call (Objects/pobject.c:PsycoInstance_Hold), both kept when
   it is made real:
   either keeps it, once made real, from being forgotten while a frame is
   in such a call (le_compact_forget). */
typedef struct {
    uintptr_t head;
    /* le_compact_seq when it was made, shifted up by LE_COUNT_BITS, plus
       how many slots of other blocks refer to it (sticky at LE_COUNT_MAX).
       Locals are not counted: the compiler knows which hold it. */
    uintptr_t meta;
    uintptr_t slots[];
} le_compact_t;
#define LE_COUNT_BITS 16
#define LE_COUNT_MAX (((uintptr_t)1 << LE_COUNT_BITS) - 1)
#define LE_COMPACT_COUNT(c) ((c)->meta & LE_COUNT_MAX)
#define LE_COMPACT_SEQ(c) ((c)->meta >> LE_COUNT_BITS)

/* A layout, made once for each class, number of slots and order and kept
   for good: the slots are the class's (Objects/pobject.c:layout_slot), and
   'order' the order they were set in, as CPython's instance dict keeps
   it: 0 for slot order, else the slots packed 4 bits each, first set
   first. */
typedef struct {
    PyTypeObject *tp;
    Py_ssize_t nslots;
    uintptr_t order;
} le_layout_t;

#define LE_COMPACT_TAG 1
/* on the zero-count list: no slot refers to it, a local may */
#define LE_COMPACT_ZERO 2
#define LE_COMPACT_HELD 4
#define LE_COMPACT_FLAGS (LE_COMPACT_ZERO | LE_COMPACT_HELD)
/* the layout or real object a head points to: both are aligned to 16
   bytes, leaving its low four bits to tag it */
#define LE_COMPACT_POINTER(head) ((head) & ~(uintptr_t)15)

/* le_layout: the layout of tp with nslots slots set in 'order'; NULL
   with a MemoryError. le_compact_new: a block of that layout, its slots
   unset; NULL with a MemoryError. le_compact_real: the real object of a
   compact instance, made with every compact instance it reaches, a new
   reference; NULL with an exception. le_compact_collect: frees the dead
   compact instances, dropping the references they held (gc.collect() and
   the gc functions that list objects call it first);
   le_compact_collect_dead, those found dead by the last collection only.
   le_compact_forget: the blocks made real drop their real objects, where
   the frame calling it holds no compact instance, but, while a frame is
   in a compiled call holding compact instances, those marked held or
   linked. */
/* How many frames, of every thread, are in a compiled call holding
   compact instances across it, counted by compiled code around the call
   (x64/iencoding.c:psyco_call_psyco). While any are, a collection that
   might not see one of their stacks doesn't happen. */
EXTERNVAR long le_compact_holds;

/* How many blocks were ever made: each block's number is this once it
   is made. A frame given no compact instance owns every block its thread
   makes after its mark, this number read before its first: real objects
   never refer to compact ones, and a frame can link a block only into
   blocks it made or was given. So where it returns anything but a compact
   instance, or leaves by an exception, they are dead, and
   le_compact_region_free(mark) frees them, dropping what they held, as a
   decref of their objects would at that return. A frame returning a
   compact instance gives its mark with it instead
   (pobject.c:PsycoRegion_Adopt). */
EXTERNVAR uintptr_t le_compact_seq;
EXTERNFN void
le_compact_region_free(uintptr_t mark);

EXTERNFN le_layout_t *
le_layout(PyTypeObject *tp, Py_ssize_t nslots, uintptr_t order);
EXTERNFN le_compact_t *
le_compact_new(le_layout_t *layout);
EXTERNFN PyObject *
le_compact_real(le_compact_t *c);
/* le_compact_real for a compact instance compiled code holds and now
   holds as the real object instead: where it is neither held nor linked,
   nothing can read it again, and it is forgotten at once, its reference given
 */
EXTERNFN PyObject *
le_compact_real_own(le_compact_t *c);
EXTERNFN void
le_compact_collect(void);
EXTERNFN void
le_compact_forget(void);
EXTERNFN void
le_compact_collect_dead(void);
/* Deferred counts. le_compact_link: a slot now refers to tagged word w
   (a real object or NULL: nothing). le_compact_unlink: one no longer
   does; at zero the block goes on the zero-count list. le_compact_nzero:
   that list's length. le_compact_dropped: the blocks of compact instances
   this frame made whose last local went since its last map point, their
   number known while compiling. le_compact_map_point: at a map point
   (a call or a loop head), each dropped block and each on the zero list
   that no slot refers to, made after 'mark' (made by this frame or its
   callees: no caller holds it) and not one of the frame's 'live' blocks,
   is freed with what it alone reaches. */
#define LE_DROPPED_MAX 8
EXTERNVAR uintptr_t le_compact_dropped[LE_DROPPED_MAX];
EXTERNVAR long le_compact_nzero;
EXTERNFN void
le_compact_link(uintptr_t w);
EXTERNFN void
le_compact_unlink(uintptr_t w);
EXTERNFN void
le_compact_map_point(uintptr_t mark, long ndropped, long nlive,
                     uintptr_t *live);
EXTERNFN void
le_compact_drop_now(le_compact_t *c, uintptr_t mark, long mine_block,
                    long nlive, uintptr_t *live);
EXTERNFN void
le_compact_relink_now(uintptr_t w, uintptr_t old, uintptr_t mark, long nlive,
                      uintptr_t *live);
EXTERNFN bool
le_compact_pending_is_own(int (*func)(void *));

#endif /* LE_COMPACT_H */
