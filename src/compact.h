#ifndef LE_COMPACT_H
#define LE_COMPACT_H
#include "psyco.h"

/* A compact instance (compact.c): an instance of a plain class kept in
   LeJIT's own heap instead of CPython's. 'head' is its layout, or, once
   made real, the real object with the low bit set, which the block holds a
   reference to until it is forgotten (the low bit alone). Each slot holds
   its value in the form its layout gives it (LE_SLOT_...). A real object
   never refers to a compact one, so the heap is reachable only from
   compiled code's registers and stack and from other compact instances.
   The head also has LE_COMPACT_LINKED set once another block's slot
   refers to it, and LE_COMPACT_HELD while the frame that made it holds it
   across a compiled call (Objects/pobject.c:PsycoInstance_Hold), both kept
   when it is made real: either keeps it, once made real, from being
   forgotten while a frame is in such a call (le_compact_forget). The flags
   are in the head's high half, so its low half is the layout itself:
   compiled code compares it with the layout it expects. */
typedef struct {
    uintptr_t head;
    uintptr_t slots[];
} le_compact_t;

/* What a slot holds. LE_SLOT_UNSET: nothing, its word 0. LE_SLOT_OBJECT:
   a real object, which the block holds a reference to, or another compact
   instance with the low bit set. LE_SLOT_INT: a C long, the int's value.
   LE_SLOT_FLOAT: a double. LE_SLOT_NONE, _TRUE and _FALSE: that object,
   its word unused. Only LE_SLOT_OBJECT holds a reference. A virtual value
   of any other kind is boxed, LE_SLOT_OBJECT. */
enum {
    LE_SLOT_OBJECT,
    LE_SLOT_INT,
    LE_SLOT_FLOAT,
    LE_SLOT_NONE,
    LE_SLOT_TRUE,
    LE_SLOT_FALSE,
    LE_SLOT_UNSET,
    LE_SLOT_KINDS
};
#define LE_LAYOUT_SLOTS_MAX 16 /* the order packs a slot in 4 bits */

/* A layout, made once for each class, number of slots, order and slot
   kinds, and kept for good, below 2 GB, so that its address fits in the
   head's low half and in an instruction's 32 bits: the slots are the
   class's (Objects/pobject.c:layout_slot), 'order' the order they were set
   in, as CPython's instance dict keeps it: 0 for slot order, else the
   slots packed 4 bits each, first set first; 'kinds' each slot's
   LE_SLOT_... A store into an unset slot, or of another kind, gives the
   block another layout (le_layout_store), found again from 'next', by
   slot and kind stored (0 until first asked for); other blocks keep
   theirs. 'reserved' is 1 where id() took the instance's address while it
   was virtual: the word after its slots then holds the placeholder at that
   address (idslots.c), with its reference, until it is made real there. */
typedef struct {
    PyTypeObject *tp;
    Py_ssize_t nslots;
    uintptr_t order;
    uintptr_t reserved;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    uint32_t next[LE_LAYOUT_SLOTS_MAX][LE_SLOT_KINDS];
} le_layout_t;

/* A compact list: a block of le_list_layout, with its own item array, so
   the block never moves as it grows. Each item is a real object, which
   the block holds a reference to, or a compact block with the low bit
   set; 'allocated' grows as CPython's list_resize would make it grow. */
typedef struct {
    uintptr_t head;
    Py_ssize_t size;
    Py_ssize_t allocated;
    uintptr_t *items;
} le_compact_list_t;

/* the layout of every compact list, or NULL where lists are not made
   compact (le_list_resize's rule wasn't recognised) */
EXTERNVAR le_layout_t *le_list_layout;

#define LE_COMPACT_TAG 1
#define LE_COMPACT_LINKED ((uintptr_t)1 << 62)
#define LE_COMPACT_HELD ((uintptr_t)1 << 61)
#define LE_COMPACT_FLAGS (LE_COMPACT_LINKED | LE_COMPACT_HELD)
/* the layout or real object a head points to: both are aligned to 16
   bytes, leaving its low four bits to tag it, and below 2**48 */
#define LE_COMPACT_POINTER(head) \
    ((head) & ((((uintptr_t)1 << 48) - 1) & ~(uintptr_t)15))
/* whether slot s of a block with layout l is set */
#define LE_SLOT_SET(l, s) ((l)->kinds[s] != LE_SLOT_UNSET)

/* le_layout: the layout of tp with nslots slots set in 'order', of
   'kinds' (nslots of them); NULL with a MemoryError. le_layout_store: the
   layout a block of layout l has once a value of kind 'kind' is stored in
   its slot s, set last in the order where it was unset; NULL with a
   MemoryError. le_compact_new: a block of that layout, its slot words 0;
   NULL with a MemoryError. le_compact_real: the real object of a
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
le_layout(PyTypeObject *tp, Py_ssize_t nslots, uintptr_t order,
          const unsigned char *kinds);
EXTERNFN le_layout_t *
le_layout_store(le_layout_t *l, Py_ssize_t s, int kind);
/* le_layout_reserved: the layout like 'l' with a reserved address; NULL
   with a MemoryError. le_compact_address: the address block c's object
   has, or will have once real, or 0 where none is reserved. */
EXTERNFN le_layout_t *
le_layout_reserved(le_layout_t *l);
EXTERNFN uintptr_t
le_compact_address(le_compact_t *c);
EXTERNFN le_compact_t *
le_compact_new(le_layout_t *layout);
EXTERNFN PyObject *
le_compact_real(le_compact_t *c);
/* le_compact_real for a compact instance compiled code holds and now
   holds as the real object instead, where the frame holds no other value
   that may be the same block: where it is neither held nor linked, nothing
   can read it again, and it is forgotten at once, its reference given.
   Where the frame holds no other compact instance at all ('alone') and no
   frame holds any across a call, neither can any block made real with
   it, and those are forgotten too. */
EXTERNFN PyObject *
le_compact_real_own(le_compact_t *c, long alone);
EXTERNFN void
le_compact_collect(void);

/* le_list_new: a compact list of 'size' items, room for 'allocated', its
   items taken from 'words' (borrowed: real objects get a reference, a
   compact block, tagged, is marked linked); NULL with a MemoryError.
   le_list_resize: room for 'newsize' items, as CPython's list_resize
   makes it; 0, or -1 with a MemoryError. le_list_grown: the room that
   rule gives a list of 'size' items in 'allocated' for 'newsize'.
   le_compact_list_init sets le_list_layout, at start-up. le_list_sizeof: what
   sys.getsizeof gives for a compact list, the block and its item array. */
EXTERNFN void
le_compact_list_init(void);
EXTERNFN le_compact_list_t *
le_list_new(Py_ssize_t size, Py_ssize_t allocated, uintptr_t *words);
EXTERNFN int
le_list_resize(le_compact_list_t *c, Py_ssize_t newsize);
EXTERNFN Py_ssize_t
le_list_grown(Py_ssize_t size, Py_ssize_t allocated, Py_ssize_t newsize);
EXTERNFN Py_ssize_t
le_list_sizeof(le_compact_list_t *c);
EXTERNFN void
le_compact_forget(void);
EXTERNFN void
le_compact_collect_dead(void);
EXTERNFN bool
le_compact_pending_is_own(int (*func)(void *));

#endif /* LE_COMPACT_H */
