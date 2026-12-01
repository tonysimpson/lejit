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

/* A compact list: a block of one of le_list_layouts, with its own item
   array, so the block never moves as it grows. Its layout's 'order' is
   what its items are (LE_LIST_KIND): LE_LIST_OBJECT, a real object, which
   the block holds a reference to, or a compact block with the low bit
   set; LE_LIST_INT, a C long; LE_LIST_FLOAT, a double, never a NaN;
   LE_LIST_EMPTY, none yet; or LE_LIST_REPEAT + an LE_SLOT_... kind: every
   item is the one value 'value' holds as a slot of that kind does, with
   no array ([x] * n), its reference held where it has any items. Raw
   items' arrays are not scanned by the collector. A store of another
   kind widens the list's items once (le_list_widen): from empty to the
   stored kind, from a repeat to an array of the value, of its raw kind
   where that is the stored one's, else to objects. 'allocated' grows as
   CPython's list_resize would make it grow; a repeat's is 0. */
typedef struct {
    uintptr_t head;
    Py_ssize_t size;
    Py_ssize_t allocated;
    union {
        uintptr_t *items;
        uintptr_t value;
    };
} le_compact_list_t;

enum {
    LE_LIST_OBJECT = LE_SLOT_OBJECT,
    LE_LIST_INT = LE_SLOT_INT,
    LE_LIST_FLOAT = LE_SLOT_FLOAT,
    LE_LIST_EMPTY,
    LE_LIST_REPEAT,
    LE_LIST_KINDS = LE_LIST_REPEAT + LE_SLOT_FALSE + 1
};
#define LE_LIST_KIND(layout) ((int)(layout)->order)
/* the kind of a repeat list's value, or -1 where the list is no repeat */
#define LE_LIST_REPEATED(kind) \
    ((kind) >= LE_LIST_REPEAT ? (kind) - LE_LIST_REPEAT : -1)

/* the layout of compact lists of each kind, or NULLs where lists are not
   made compact (le_list_resize's rule wasn't recognised) */
EXTERNVAR le_layout_t *le_list_layouts[LE_LIST_KINDS];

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
   the frame calling it holds no compact instance, but those marked held,
   and, while a frame is in a compiled call holding compact instances that
   may refer to others (le_compact_link_holds), those linked. */
/* How many frames, of every thread, are in a compiled call holding
   compact instances across it, counted by compiled code around the call
   (x64/iencoding.c:psyco_call_psyco). While any are, a collection that
   might not see one of their stacks doesn't happen. */
EXTERNVAR long le_compact_holds;
/* Of those, how many may read a block through another's slot after the
   call: all but frames that hold only lists of raw items they made
   (pobject.c:PsycoInstance_HoldsLinks). */
EXTERNVAR long le_compact_link_holds;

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
   Where the frame holds no other compact instance at all ('alone'
   LE_REAL_ALONE) and no frame holds any across a call, neither can any
   block made real with it, and those are forgotten too; where it holds
   only lists of raw items it made (LE_REAL_BUT_RAW_LISTS), which refer to
   no block, those that aren't lists are. */
enum { LE_REAL_ALONE = 1, LE_REAL_BUT_RAW_LISTS = 2 };
EXTERNFN PyObject *
le_compact_real_own(le_compact_t *c, long alone);
EXTERNFN void
le_compact_collect(void);

/* le_list_new: a compact list of 'layout', of 'size' items, room for
   'allocated', its items taken from 'words' (borrowed: real objects get a
   reference, a compact block, tagged, is marked linked; raw words are
   copied); NULL with a MemoryError. le_list_repeat: a repeat list of
   'layout', [value] * n, value borrowed as le_list_new's words are; NULL
   with a MemoryError. le_list_slice: c[start:stop], of c's layout, as
   list_subscript's slice of step 1; NULL with a MemoryError.
   le_list_resize: room for 'newsize'
   items, as CPython's list_resize makes it; 0, or -1 with a MemoryError.
   le_list_grown: the room that rule gives a list of 'size' items in
   'allocated' for 'newsize'. le_list_widen: list c's items made those of
   layout 'to', of a wider kind; 0, or -1 with a MemoryError.
   le_list_item: item i of c, a new reference: a raw item boxed, a compact
   one made real; NULL with an exception. le_compact_list_init sets
   le_list_layouts, at start-up. le_list_sizeof: what sys.getsizeof gives
   for a compact list, the block and its item array. */
EXTERNFN void
le_compact_list_init(void);
EXTERNFN le_compact_list_t *
le_list_new(le_layout_t *layout, Py_ssize_t size, Py_ssize_t allocated,
            uintptr_t *words);
EXTERNFN le_compact_list_t *
le_list_repeat(le_layout_t *layout, Py_ssize_t n, uintptr_t value);
EXTERNFN le_compact_list_t *
le_list_slice(le_compact_list_t *c, Py_ssize_t start, Py_ssize_t stop);
EXTERNFN int
le_list_resize(le_compact_list_t *c, Py_ssize_t newsize);
EXTERNFN Py_ssize_t
le_list_grown(Py_ssize_t size, Py_ssize_t allocated, Py_ssize_t newsize);
EXTERNFN int
le_list_widen(le_compact_list_t *c, le_layout_t *to);
EXTERNFN PyObject *
le_list_item(le_compact_list_t *c, Py_ssize_t i);
EXTERNFN Py_ssize_t
le_list_sizeof(le_compact_list_t *c);
EXTERNFN void
le_compact_forget(void);
EXTERNFN void
le_compact_collect_dead(void);
EXTERNFN bool
le_compact_pending_is_own(int (*func)(void *));

#endif /* LE_COMPACT_H */
