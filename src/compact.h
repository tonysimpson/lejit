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
   The head also has LE_COMPACT_HELD while the frame that made it holds it
   across a compiled call (Objects/pobject.c:PsycoInstance_Hold), kept
   when it is made real: that, or a slot referring to it, keeps it, once
   made real, from being forgotten while a frame is in such a call
   (le_compact_forget). The flag is in the head's high half, so its low
   half is the layout itself: compiled code compares it with the layout it
   expects. 'meta' is le_compact_seq as it was made, shifted up
   LE_COUNT_BITS, and how many slots of blocks refer to it, sticky at
   LE_COUNT_MAX. Locals aren't counted: the compiler knows which hold it. */
typedef struct {
    uintptr_t head;
    uintptr_t meta;
    uintptr_t slots[];
} le_compact_t;
#define LE_COUNT_BITS 16
#define LE_COUNT_MAX (((uintptr_t)1 << LE_COUNT_BITS) - 1)
#define LE_COMPACT_COUNT(c) ((c)->meta & LE_COUNT_MAX)
#define LE_COMPACT_SEQ(c) ((c)->meta >> LE_COUNT_BITS)

/* What a slot holds. LE_SLOT_OBJECT: NULL (not set), a real object, which
   the block holds a reference to, or another compact instance with the low
   bit set. LE_SLOT_INT: a C long, the int's value. LE_SLOT_FLOAT: a
   double. LE_SLOT_NONE, _TRUE and _FALSE: that object, its word unused.
   Every kind but LE_SLOT_OBJECT is set and holds no reference. A virtual
   value of any other kind is boxed, LE_SLOT_OBJECT. */
enum {
    LE_SLOT_OBJECT,
    LE_SLOT_INT,
    LE_SLOT_FLOAT,
    LE_SLOT_NONE,
    LE_SLOT_TRUE,
    LE_SLOT_FALSE
};
#define LE_LAYOUT_SLOTS_MAX 16 /* the order packs a slot in 4 bits */

/* A layout, made once for each class, number of slots, order and slot
   kinds, and kept for good, below 2 GB, so that its address fits in the
   head's low half and in an instruction's 32 bits: the slots are the
   class's (Objects/pobject.c:layout_slot), 'order' the order they were set
   in, as CPython's instance dict keeps it: 0 for slot order, else the
   slots packed 4 bits each, first set first; 'kinds' each slot's
   LE_SLOT_... A store of another kind into a slot gives the block another
   layout (le_layout_widen); other blocks keep theirs. 'reserved' is 1
   where id() took the instance's address while it was virtual: the word
   after its slots then holds the placeholder at that address
   (idslots.c), with its reference, until it is made real there. */
typedef struct {
    PyTypeObject *tp;
    Py_ssize_t nslots;
    uintptr_t order;
    uintptr_t reserved;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
} le_layout_t;

/* A compact list: a block of le_list_layout, with its own item array, so
   the block never moves as it grows. Each item is a real object, which
   the block holds a reference to, or a compact block with the low bit
   set, each counted as a slot is; 'allocated' grows as CPython's list_resize
   would make it grow. Its item arrays are reused as its blocks are. */
typedef struct {
    uintptr_t head;
    uintptr_t meta;
    Py_ssize_t size;
    Py_ssize_t allocated;
    uintptr_t *items;
} le_compact_list_t;

/* the layout of every compact list, or NULL where lists are not made
   compact (le_list_resize's rule wasn't recognised) */
EXTERNVAR le_layout_t *le_list_layout;

#define LE_COMPACT_TAG 1
#define LE_COMPACT_HELD ((uintptr_t)1 << 61)
#define LE_COMPACT_FLAGS LE_COMPACT_HELD
/* A head that is a layout keeps the block's place in its thread's list in
   bits 32 to 60 (compact.c:unlist), so a freed block leaves it at once. */
#define LE_INDEX_SHIFT 32
#define LE_INDEX_MASK ((((uintptr_t)1 << 29) - 1) << LE_INDEX_SHIFT)
#define LE_COMPACT_INDEX(head) (((head) & LE_INDEX_MASK) >> LE_INDEX_SHIFT)
/* the head's low half of a freed block, whose count bits hold its size
   in words. Compiled code frees a block of raw slots by writing it there,
   keeping the place above it, and putting the block on le_compact_pending
   through its first slot; the next call into the heap takes it off the
   list for reuse. */
#define LE_COMPACT_TOMB ((uintptr_t)9)
#define LE_IS_TOMB(head) ((uint32_t)(head) == LE_COMPACT_TOMB)
EXTERNVAR void *le_compact_pending;
/* the layout or real object a head points to: both are aligned to 16
   bytes, leaving its low four bits to tag it; a layout is below 2 GB, a
   real object below 2**48 */
#define LE_COMPACT_POINTER(head)                                  \
    ((head) & LE_COMPACT_TAG                                      \
         ? (head) & ((((uintptr_t)1 << 48) - 1) & ~(uintptr_t)15) \
         : (head) & (uintptr_t)0xFFFFFFF0)
/* whether slot s of block c with layout l is set */
#define LE_SLOT_SET(l, c, s) \
    ((l)->kinds[s] != LE_SLOT_OBJECT || (c)->slots[s] != 0)

/* le_layout: the layout of tp with nslots slots set in 'order', of
   'kinds' (nslots of them); NULL with a MemoryError. le_layout_widen: l
   with slot s of kind 'kind'. le_compact_new: a block of that layout, its
   slots unset; NULL with a MemoryError. le_compact_real: the real object of a
   compact instance, made with every compact instance it reaches, a new
   reference; NULL with an exception. le_compact_collect: frees the dead
   compact instances, dropping the references they held (gc.collect() and
   the gc functions that list objects call it first);
   le_compact_collect_dead, those found dead by the last collection only.
   le_compact_forget: the blocks made real drop their real objects, where
   the frame calling it holds no compact instance, but, while a frame is
   in a compiled call holding compact instances, those marked held or
   that a slot refers to. */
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
le_layout_widen(le_layout_t *l, Py_ssize_t s, int kind);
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
   holds as the real object instead: where it is neither held nor linked,
   nothing can read it again, and it is forgotten at once, its reference given
 */
EXTERNFN PyObject *
le_compact_real_own(le_compact_t *c);
EXTERNFN void
le_compact_collect(void);

/* le_list_new: a compact list of 'size' items, room for 'allocated', its
   items taken from 'words' (borrowed: real objects get a reference, a
   compact block, tagged, is counted); NULL with a MemoryError.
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

/* Counts. Anything that stores a word into a block's slot calls
   le_compact_link(new) and le_compact_unlink(old): each is a slot word, a
   block tagged (counted) or anything else (ignored). A block whose count
   unlink takes to zero is listed, le_compact_nzero counting the list; the
   next le_compact_free_dropped frees it where no local holds it.

   le_compact_free_dropped is called by compiled code after an instruction
   where locals holding blocks went (Objects/pobject.c:PsycoInstance_Flush),
   or the list may have grown. 'words' holds 'ndropped' blocks whose last
   local went, tagged where the frame didn't make them, then 'nlive', the
   blocks its locals still hold. Each block dropped or listed that no slot
   and no live local refers to, and that the frame made or that was made
   after 'mark' (no caller holds it), is freed, with each block it alone
   reached, and the references they held dropped, as CPython's decrefs
   would at that instruction. */
EXTERNVAR long le_compact_nzero;
EXTERNVAR uintptr_t le_compact_zero_max;
EXTERNFN void
le_compact_link(uintptr_t w);
EXTERNFN void
le_compact_unlink(uintptr_t w);
EXTERNFN void
le_compact_free_dropped(uintptr_t mark, long ndropped, long nlive,
                        uintptr_t *words);

#endif /* LE_COMPACT_H */
