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
   across a compiled call, and for good once a frame that didn't make it
   has (Objects/pobject.c:PsycoInstance_Hold), kept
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
   theirs. 'container' says whether they are lists, sets (or frozensets)
   or neither. 'reserved' is 1 where id() took the instance's address while it
   was virtual, or its class's 'id_taken' was set as it was made: the word
   after its slots then holds the placeholder at that address (idslots.c),
   with its reference, until it is made real there, or 0 until id() takes
   one (le_compact_address). 'id_taken' is 1 in every layout of a class
   once id() was taken of one of its blocks made with none: compiled code
   tests it as it makes a block. A
   compact tuple's layout has 'tp' &PyTuple_Type and a slot for each item,
   in order (Objects/pobject.c:tuple_compact); made real, it is a tuple of
   those items. 'raw' is a block's size in words where no slot holds an
   object and it is neither a list nor reserved, else 0: compiled code
   frees such a block with nothing to walk. A block of a layout with 'ops'
   (le_layout_words) is laid out by its own code, not in slots: its kinds
   are unset and its slots only words, and 'ops' says what it holds, what
   its last reference going does, and how it is made real. */
typedef struct le_block_ops_s le_block_ops_t;
typedef struct {
    PyTypeObject *tp;
    Py_ssize_t nslots;
    uintptr_t order;
    uintptr_t reserved;
    uintptr_t raw;
    int32_t id_taken;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    unsigned char container; /* LE_CONTAINER_... */
    uint32_t next[LE_LAYOUT_SLOTS_MAX][LE_SLOT_KINDS];
    const le_block_ops_t *ops;
} le_layout_t;

/* what a layout's blocks are, as the walks that free them need to know
   at once */
enum {
    LE_CONTAINER_NONE,
    LE_CONTAINER_LIST,
    LE_CONTAINER_SET,
    LE_CONTAINER_DICT
};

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
   CPython's list_resize would make it grow; a repeat's is 0. A compact
   item, or a repeat's compact value, is counted as a slot is; item arrays
   are reused as blocks are. */
typedef struct {
    uintptr_t head;
    uintptr_t meta;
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
/* A compact set or frozenset: a block of le_set_layouts, its table apart
   so that the block never moves as it grows. The table is CPython's own
   (setobject.c: the same probes, the same growth), so its order is the
   one the real set has: 'mask' + 1 entries, 'used' of them set. Its keys
   are ints, each kept as its C long, with its hash; an empty entry's
   hash is -1, which no int has. Where a key is the id() of a compact
   instance, 'owners' (NULL until one is) holds that block, tagged and
   counted, at the key's index, so that the instance stays compact while
   the set holds its id, and is made real at that address first where the
   set is. The table isn't scanned by the collector; 'owners' is. */
typedef struct {
    Py_hash_t hash;
    uintptr_t key;
} le_set_entry_t;
typedef struct {
    uintptr_t head;
    uintptr_t meta;
    Py_ssize_t used;
    size_t mask;
    le_set_entry_t *table;
    uintptr_t *owners;
} le_compact_set_t;
#define LE_SET_MINSIZE 8

/* A compact dict: a block of le_dict_layouts, its arrays apart so that
   the block never moves as it grows. 'entries' are in insertion order, as
   CPython's dicts keep them (Raymond Hettinger's design): 'nentries' of
   them written, 'used' of them live; a deleted one's hash is -1, which no
   key has, and its words are 0. 'indices' (mask + 1 of them) is LeJIT's
   own hash index into them: -1 for none, -2 for a deleted one; nothing
   can see it, so it is not CPython's. The layout's 'order' is the key
   kind (LE_DICT_KEY: none yet, a C long, or an exact str, whose reference
   the block holds) and the value kind (LE_DICT_VALUE: a list item's
   kind, LE_LIST_OBJECT, _INT, _FLOAT or _EMPTY). Storing a value of
   another kind widens the values once (le_dict_widen); a key of another
   kind makes the dict real. A compact value is counted as a list item
   is. */
typedef struct {
    Py_hash_t hash;
    uintptr_t key;
    uintptr_t value;
} le_dict_entry_t;
typedef struct {
    uintptr_t head;
    uintptr_t meta;
    Py_ssize_t used;
    Py_ssize_t nentries;
    Py_ssize_t allocated;
    size_t mask;
    int32_t *indices;
    le_dict_entry_t *entries;
} le_compact_dict_t;
enum { LE_DKEY_EMPTY, LE_DKEY_INT, LE_DKEY_STR, LE_DKEY_KINDS };
#define LE_DICT_VALUES 4 /* LE_LIST_OBJECT to LE_LIST_EMPTY */
#define LE_DICT_KEY(layout) ((int)((layout)->order >> 2))
#define LE_DICT_VALUE(layout) ((int)((layout)->order & 3))
#define LE_DICT_ORDER(key, value) ((uintptr_t)(key) << 2 | (uintptr_t)(value))

#define LE_LIST_KIND(layout) ((int)(layout)->order)
/* the kind of a repeat list's value, or -1 where the list is no repeat */
#define LE_LIST_REPEATED(kind) \
    ((kind) >= LE_LIST_REPEAT ? (kind) - LE_LIST_REPEAT : -1)

/* the layout of compact lists of each kind, or NULLs where lists are not
   made compact (le_list_resize's rule wasn't recognised) */
EXTERNVAR le_layout_t *le_list_layouts[LE_LIST_KINDS];

#define LE_COMPACT_TAG 1
#define LE_COMPACT_HELD ((uintptr_t)1 << 61)
/* a block of a layout with ops (le_layout_words), made real or not: its
   own code reads it after it is made real, so it keeps its real object's
   reference until its count is zero and no local holds it */
#define LE_COMPACT_OWN ((uintptr_t)1 << 62)
#define LE_COMPACT_FLAGS (LE_COMPACT_HELD | LE_COMPACT_OWN)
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
/* What a block laid out by its own code does. refs: gives each reference
   the block holds to 'give', changing nothing, as the collector frees it
   (no Python may run). close: what CPython does as the object's last
   reference goes, which may run Python, the block left holding nothing;
   it is freed after. real: its real object, a new reference, the block
   left holding nothing; NULL with an exception, where it can't be made. */
struct le_block_ops_s {
    void (*refs)(le_compact_t *c, void (*give)(PyObject *));
    void (*close)(le_compact_t *c);
    PyObject *(*real)(le_compact_t *c);
};

/* the layout or real object a head points to: both are aligned to 16
   bytes, leaving its low four bits to tag it; a layout is below 2 GB, a
   real object below 2**48 */
#define LE_COMPACT_POINTER(head)                                  \
    ((head) & LE_COMPACT_TAG                                      \
         ? (head) & ((((uintptr_t)1 << 48) - 1) & ~(uintptr_t)15) \
         : (head) & (uintptr_t)0xFFFFFFF0)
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
   may refer to others (le_compact_link_holds), those that a slot refers
   to. */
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
   has, or will have once real, taken now where its layout keeps one and
   none was taken yet; or 0 where it keeps none (its class's blocks made
   from now on do) or no slot is free. */
EXTERNFN le_layout_t *
le_layout_reserved(le_layout_t *l);
/* le_layout_words: the layout of tp's blocks of 'nwords' words after the
   head and meta, laid out as 'ops' says; NULL with a MemoryError.
   le_compact_made_real: block c, of such a layout, now forwards to its
   real object r, whose reference it takes, as le_compact_real leaves a
   block. */
EXTERNFN le_layout_t *
le_layout_words(PyTypeObject *tp, Py_ssize_t nwords,
                const le_block_ops_t *ops);
EXTERNFN int
le_compact_made_real(le_compact_t *c, PyObject *r);
/* whether the blocks of type tp are of such layouts */
EXTERNFN bool
le_compact_type_own(PyTypeObject *tp);
/* le_compact_drop: a word that held block c of such a layout, counted,
   let go of it by C code where no compiled local can hold it: where that
   was its last, it is closed and freed now, or its real object let go */
EXTERNFN void
le_compact_drop(le_compact_t *c);
/* le_compact_close_dropped: block c of such a layout, which compiled code
   made, at count zero, that no local of the frame holds any more: closed
   and freed now, or its real object let go, as le_compact_free_dropped
   would */
EXTERNFN void
le_compact_close_dropped(le_compact_t *c);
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
   reference, a compact block, tagged, is counted; raw words are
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
   one made real; NULL with an exception. le_list_as_tuple: PyList_AsTuple
   of c, its items as le_list_item gives them, or of its real list where
   C code made it real. le_compact_list_init sets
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
EXTERNFN PyObject *
le_list_as_tuple(le_compact_list_t *c);
EXTERNFN Py_ssize_t
le_list_sizeof(le_compact_list_t *c);
/* Builtins on compact lists, which run no Python but where they call
   'fn'. Of raw items or a repeat of a raw value (LE_LIST_REPEATED):
   le_list_sum_ints: sum() of ints, True and False, or LONG_MIN where it
   doesn't fit a long less LONG_MIN; le_list_minmax_ints and _floats:
   min() ('is_min') or max() of at least one int or float;
   le_list_truth: all() ('all') or any(). le_list_sort: list.sort() of
   ints or floats, in place (any other kind is left); 0, or -1 with a
   MemoryError. le_list_sorted: sorted(c) of those or a repeat, a new
   list of c's layout; NULL with a MemoryError. le_list_concat: a + b,
   both of layout 'to' or empty, of layout 'to'; le_list_mul: c * n,
   of c's layout; NULL with a MemoryError. le_list_iter: a new
   iterator over c's items, as iter() of its real list would give them;
   le_list_call_with: fn(that iterator) or, where 'arg' isn't NULL,
   fn(that iterator, arg). */
EXTERNFN long
le_list_sum_ints(le_compact_list_t *c);
/* le_list_sum_ints' sum where it didn't fit: a new int; NULL with a
   MemoryError */
EXTERNFN PyObject *
le_list_sum_wide(le_compact_list_t *c);
EXTERNFN long
le_list_minmax_ints(le_compact_list_t *c, long is_min);
EXTERNFN double
le_list_minmax_floats(le_compact_list_t *c, long is_min);
EXTERNFN long
le_list_truth(le_compact_list_t *c, long all);
EXTERNFN int
le_list_sort(le_compact_list_t *c);
EXTERNFN le_compact_list_t *
le_list_sorted(le_compact_list_t *c);
EXTERNFN le_compact_list_t *
le_list_concat(le_compact_list_t *a, le_compact_list_t *b, le_layout_t *to);
EXTERNFN le_compact_list_t *
le_list_mul(le_compact_list_t *c, Py_ssize_t n);
EXTERNFN PyObject *
le_list_iter(le_compact_list_t *c);
EXTERNFN PyObject *
le_list_call_with(PyObject *fn, le_compact_list_t *c, PyObject *arg);
/* The layouts of compact sets ([0]) and frozensets ([1]), NULL where sets
   are not made compact (CPython's table order wasn't recognised at
   start-up). le_set_new: an empty one of 'layout'; NULL with a
   MemoryError. le_set_add: key (its hash 'hash') added, with 'owner' (a
   block tagged, counted here, or 0); 0, or -1 with a MemoryError.
   le_set_lookup: whether c holds key. le_long_hash: hash() of the int
   of value v. le_set_next: the index of c's first set entry from i, or
   -1. le_set_copy: a new set of 'layout' with c's keys, in its order (as
   CPython's set_merge copies a set into an empty one); NULL with a
   MemoryError. le_set_sizeof: what sys.getsizeof gives for one. */
EXTERNVAR le_layout_t *le_set_layouts[2];
EXTERNFN void
le_compact_set_init(void);
EXTERNFN le_compact_set_t *
le_set_new(le_layout_t *layout);
EXTERNFN int
le_set_add(le_compact_set_t *c, uintptr_t key, Py_hash_t hash,
           uintptr_t owner);
EXTERNFN int
le_set_lookup(le_compact_set_t *c, uintptr_t key, Py_hash_t hash);
EXTERNFN Py_hash_t
le_long_hash(long v);
EXTERNFN Py_ssize_t
le_set_next(le_compact_set_t *c, Py_ssize_t i);
EXTERNFN le_compact_set_t *
le_set_copy(le_compact_set_t *c, le_layout_t *layout);
EXTERNFN Py_ssize_t
le_set_sizeof(le_compact_set_t *c);
/* The layouts of compact dicts by LE_DICT_ORDER, NULLs where dicts are
   not made compact. le_dict_new: an empty one of 'layout'; NULL with a
   MemoryError. le_dict_find: the word of key's value in c (its key kind
   tells what key is), or NULL where c doesn't hold it. le_dict_store:
   d[key] = value, value's word given to the block (a real object's
   reference, or a block tagged, counted here), of c's value kind, as is
   key; a str key gets a reference where it is new; 0, or -1 with a
   MemoryError. le_dict_delete: key deleted, its references dropped; 1,
   or 0 where c doesn't hold it. le_dict_widen: c's layout made 'to', its
   values boxed where 'to' keeps objects; 0, or -1 with a MemoryError.
   le_dict_next: the index of c's first live entry from i, or -1.
   le_dict_sizeof: what sys.getsizeof gives for one. */
EXTERNVAR le_layout_t *le_dict_layouts[LE_DKEY_KINDS * LE_DICT_VALUES];
EXTERNFN void
le_compact_dict_init(void);
EXTERNFN le_compact_dict_t *
le_dict_new(le_layout_t *layout);
EXTERNFN uintptr_t *
le_dict_find(le_compact_dict_t *c, uintptr_t key);
EXTERNFN int
le_dict_store(le_compact_dict_t *c, uintptr_t key, uintptr_t value);
EXTERNFN int
le_dict_delete(le_compact_dict_t *c, uintptr_t key);
EXTERNFN int
le_dict_widen(le_compact_dict_t *c, le_layout_t *to);
EXTERNFN Py_ssize_t
le_dict_next(le_compact_dict_t *c, Py_ssize_t i);
EXTERNFN Py_ssize_t
le_dict_sizeof(le_compact_dict_t *c);
/* le_tuple_item: item i of compact tuple c, a new reference: a raw value
   boxed, a compact item made real; NULL with an exception */
EXTERNFN PyObject *
le_tuple_item(le_compact_t *c, Py_ssize_t i);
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
/* le_compact_link of a block's word w, tagged */
static inline void
le_compact_count(uintptr_t w)
{
    le_compact_t *c = (le_compact_t *)(w - LE_COMPACT_TAG);
    if (LE_COMPACT_COUNT(c) != LE_COUNT_MAX)
        c->meta++;
}
EXTERNFN void
le_compact_unlink(uintptr_t w);
EXTERNFN void
le_compact_free_dropped(uintptr_t mark, long ndropped, long nlive,
                        uintptr_t *words);

#endif /* LE_COMPACT_H */
