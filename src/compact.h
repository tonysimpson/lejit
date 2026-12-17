#ifndef LE_COMPACT_H
#define LE_COMPACT_H
#include "psyco.h"

/* A compact instance (compact.c): an instance of a plain class kept in
   LeJIT's own heap instead of CPython's. 'head' is its layout, or, once
   made real, the real object with the low bit set, which the block holds a
   reference to until it is freed. Each slot holds its value in the form
   its layout gives it (LE_SLOT_...). A real object never refers to a
   compact one, so the heap is reachable only from compiled code's
   registers and stack, from LeJIT's own C, and from other compact
   instances. 'meta' is the block's count: every reference to it, from a
   slot or item of another block, a compiled frame that owns one
   (Objects/pobject.c, the block's word as a run-time value of
   le_block_type) or C code holding it, as an object's reference count is.
   At zero it is freed (le_block_dealloc), in the order CPython's deallocs
   would take it apart. 'id' is 0 until the block's first id() reserves its
   real object's memory, then its weak cell (LE_CELL_TARGET), which holds
   the address the object has there; once made real, its class
   (blockmem.h), which the freed block goes back to. */
typedef struct {
    uintptr_t head;
    uintptr_t meta;
    uintptr_t id;
    uintptr_t slots[];
} le_compact_t;
#if ALL_CHECKS
/* checked builds: 'meta' of block c, aborting where c was freed */
EXTERNFN uintptr_t
le_verify_meta(le_compact_t *c);
#define LE_COMPACT_META(c) le_verify_meta(c)
#else
#define LE_COMPACT_META(c) ((c)->meta)
#endif
#define LE_COMPACT_COUNT(c) LE_COMPACT_META(c)

/* Checked builds (ALL_CHECKS) check a block at each place C code and
   compiled code touch it, and abort, naming the block, its layout and the
   operation, where it breaks a rule: it is live (neither freed nor on a
   free list, whose words are poisoned); its head is a layout or a real
   object, and forgotten only where nothing reads it; each slot's word is
   of its kind (an object slot a real object or a live block); a count
   never goes below zero, and a block is freed only at zero.
   le_verify_block: block c, whole. le_verify_word: w, a word of an object
   slot or item, set. le_verify_slot: slot s of block c, which compiled
   code reads or has stored; le_verify_item, item i of list block c, the
   same. le_verify_unlink: the block of tagged word w
   loses a count. le_verify_free: block c, freed where its count is zero.
   le_verify_heap: every block in the pages, and each count at least the slots
   that refer to its block. 'op' names the operation. Nothing in a release
   build. */
#if ALL_CHECKS
EXTERNFN void
le_verify_block(le_compact_t *c, const char *op);
EXTERNFN void
le_verify_word(uintptr_t w, const char *op);
EXTERNFN void
le_verify_slot(le_compact_t *c, long s, const char *op);
EXTERNFN void
le_verify_item(le_compact_t *c, long i, const char *op);
EXTERNFN void
le_verify_unlink(uintptr_t w, const char *op);
EXTERNFN void
le_verify_free(le_compact_t *c, const char *op);
EXTERNFN void
le_verify_heap(const char *op);
#define LE_VERIFY(call) (call)
#else
#define LE_VERIFY(call) ((void)0)
#endif

/* A slot's format: what its word holds. Every slot has a word, whatever
   its format, so that a block widened to another format (le_block_move)
   keeps its size and place. LE_SLOT_UNSET: nothing, its word 0.
   LE_SLOT_OBJECT: a real object, which the block holds a reference to, or
   a block with the low bit set. LE_SLOT_LINK: always a block with the low
   bit set, counted, so that a read needs no test. LE_SLOT_LINK_OR_NONE: a
   link's word, or 0 for None, so that a linked structure's None doesn't
   widen its slot to any object. LE_SLOT_INT: a C long,
   the int's value. LE_SLOT_FLOAT: a double; an instance's or a dict's slot
   may hold a NaN, a list's items never. LE_SLOT_BOOL: 0 or 1.
   LE_SLOT_NONE, _TRUE and _FALSE: that object, the word unused.
   LE_SLOT_MAYBE_UNSET: any object, as LE_SLOT_OBJECT, or 0 where unset, as
   CPython's shared-key values are NULL. Only LE_SLOT_OBJECT, _LINK,
   _LINK_OR_NONE and _MAYBE_UNSET hold a reference (LE_SLOT_HOLDS), the
   last two none where their word is 0. A virtual value of another kind is
   boxed, LE_SLOT_OBJECT. Formats only widen (le_format_join): unset, then
   one raw format, then a link, then a link or None, then any object, then
   maybe unset.
 */
enum {
    LE_SLOT_OBJECT,
    LE_SLOT_INT,
    LE_SLOT_FLOAT,
    LE_SLOT_NONE,
    LE_SLOT_TRUE,
    LE_SLOT_FALSE,
    LE_SLOT_BOOL,
    LE_SLOT_LINK,
    LE_SLOT_LINK_OR_NONE,
    LE_SLOT_UNSET,
    LE_SLOT_MAYBE_UNSET,
    LE_SLOT_KINDS
};
#define LE_SLOT_HOLDS(kind)                                \
    ((kind) == LE_SLOT_OBJECT || (kind) == LE_SLOT_LINK || \
     (kind) == LE_SLOT_LINK_OR_NONE || (kind) == LE_SLOT_MAYBE_UNSET)
/* whether a word of format 'kind' is a real object or a tagged block,
   where it isn't 0 */
#define LE_SLOT_ANY_OBJECT(kind) \
    ((kind) == LE_SLOT_OBJECT || (kind) == LE_SLOT_MAYBE_UNSET)
#define LE_SLOT_LINKS(kind)                              \
    ((kind) == LE_SLOT_LINK || (kind) == LE_SLOT_NONE || \
     (kind) == LE_SLOT_LINK_OR_NONE)
/* the narrowest format that holds what formats a and b hold: True and
   False widen to a raw bool, a link and None to a link or None, any other
   two different formats to any object */
static inline int
le_format_join(int a, int b)
{
    if (a == b || b == LE_SLOT_UNSET)
        return a;
    if (a == LE_SLOT_UNSET)
        return b;
    if (a == LE_SLOT_MAYBE_UNSET || b == LE_SLOT_MAYBE_UNSET)
        return LE_SLOT_MAYBE_UNSET;
    if ((a == LE_SLOT_TRUE || a == LE_SLOT_FALSE || a == LE_SLOT_BOOL) &&
        (b == LE_SLOT_TRUE || b == LE_SLOT_FALSE || b == LE_SLOT_BOOL))
        return LE_SLOT_BOOL;
    if (LE_SLOT_LINKS(a) && LE_SLOT_LINKS(b))
        return LE_SLOT_LINK_OR_NONE;
    return LE_SLOT_OBJECT;
}
#define LE_LAYOUT_SLOTS_MAX 16 /* the order packs a slot in 4 bits */

/* A layout, made once for each class, number of slots, order and slot
   formats, and kept until its class dies, below 2 GB, so that its address
   fits in the head's low half and in an instruction's 32 bits. No later
   layout has its address (compact.c:layout_dead). It is the one
   description of its blocks (le_storage_t): a fixed part of 'nslots'
   words, each of the format 'kinds' gives it (LE_SLOT_...), and, for some
   types, a variable part of items in an array of its own. An instance's
   slots are its class's (Objects/pobject.c:layout_slot), 'order' the
   order they were set in, as CPython's instance dict keeps it: 0 for slot
   order, else the slots packed 4 bits each, first set first.

   The formats are the class's (one per class, or per keys for a compact
   dict; tuples, lists and sets have none): each slot's is the widest any
   block of the class has stored, so a class's blocks share one layout
   for each set of slots set. A store of a value its slot's format can't
   hold widens the class's format (le_layout_store), and every layout of
   the class with a narrower format set is then 'deprecated': its blocks
   stay as they are until compiled code that checks one moves it to the
   class's current layout (le_layout_current, le_block_move), in place, as
   every format has a word. A class whose formats widened more than
   LE_WIDENINGS_MAX times takes any object in every slot from then on.
   A store into an unset slot gives the block another layout (found again
   from 'next', by slot and format stored; 0 until first asked for); other
   blocks keep theirs.

   Set and unset widen too: where a merge point sees blocks of two layouts
   of a class that differ only in which slots are set (le_layouts_join),
   those slots become maybe unset in the class's formats. A layout with one
   of them unset is then behind, and its current layout has it maybe unset,
   its blocks' words 0: their move is only a new head. The order lists
   maybe-unset slots as set ones (a slot that is unset at run time is
   skipped), one made maybe unset that way last.

   'cls' is the class its blocks come from (blockmem.h). 'rsize' is what the
   allocation of its real object asks for, which an id reserves, from class
   'rcls' (blockmem.h:le_reserve), and 'presize' how far into that the
   object starts; 'rsize' is 0 where an id makes the
   block real first. A compact tuple's layout has 'tp' &PyTuple_Type and a slot
   for each item, in order (Objects/pobject.c:tuple_compact). 'raw' is a
   block's size in words where it holds no reference (no object slot, no
   variable part), else 0: compiled code frees such a block
   with nothing to walk. A block of a layout with 'ops' (le_layout_words)
   is laid out by its own code, not in slots: its formats are unset and
   its slots only words, and 'ops' says what it holds, what its last
   reference going does, and how it is made real. A compact dict's layout
   (le_layout_dict) has 'tp' &PyDict_Type, 'keys' its keys in entry
   order, a tuple of exact str and int kept for good, slot i entry i's value,
   all set, the slots past them unset: room for keys added while compact.
   'order' is how many of its keys CPython made the dict with at once (a
   display's), which sizes its face's table. A compact function's layout
   (le_layout_function) has 'tp' &PyFunction_Type and 'keys' its code
   object, kept for good; its slots are LE_FUNC_...: the globals and the
   qualified name (real objects), then the defaults, keyword defaults and
   annotations (unset where it has none), then a slot for each cell of its
   closure. 'keys' is NULL in every other layout. */
#define LE_WIDENINGS_MAX 8
typedef struct le_block_ops_s le_block_ops_t;
typedef struct le_storage_s le_storage_t;
typedef struct le_block_class_s le_block_class_t;
typedef struct le_reserve_class_s le_reserve_class_t;
typedef struct {
    PyTypeObject *tp;
    Py_ssize_t nslots;
    uintptr_t order;
    uintptr_t raw;
    le_block_class_t *cls;
    size_t rsize, presize;
    le_reserve_class_t *rcls;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    bool deprecated; /* its class's formats are wider now */
    bool objects;    /* whether a slot of the fixed part holds a reference */
    uint32_t refs;   /* the fixed part's object slots, bit s for slot s */
    bool var_refs;   /* whether its variable part's words are objects' */
    /* whether a block's death may do more than let go of what it holds:
       'ops', or a class that has or may gain a finaliser (a heap type) */
    bool closes;
    int32_t nset; /* how many of the fixed part's slots are set */
    uint32_t next[LE_LAYOUT_SLOTS_MAX][LE_SLOT_KINDS];
    const le_storage_t *storage;
    const le_block_ops_t *ops;
    PyObject *keys;
    struct le_formats_s *formats; /* its class's formats, or NULL */
    /* a shared-keys dict's (le_dict_keys_t): its keys, and the format of
       each word of its entries, two an entry (le_dict_shared_t) */
    struct le_dict_keys_s *shared;
    unsigned char *rkinds;
} le_layout_t;

/* A run of a block's words: n from 'words', 'stride' words apart (a
   set's keys are every other word of its table), word i of kind kinds[i],
   or every one of kind 'kind' where 'kinds' is NULL. 'times' is how many
   items the one word of a repeat stands for, else 0. */
typedef struct {
    uintptr_t *words;
    Py_ssize_t stride;
    const unsigned char *kinds;
    Py_ssize_t n;
    Py_ssize_t times;
    int kind;
} le_run_t;

/* The storage engine (compact.c): what a type's blocks are, beyond what
   their layout says, for the walks shared by every layout: links for the
   cycle finder, freeing in CPython's order, checks, and the real object
   (the face). 'slots': the fixed part's slots are the object's parts
   (instances, tuples), not the engine's own words (a list's size, a
   set's table). 'backwards': CPython's dealloc lets go of the parts last
   to first. 'movable': a face that isn't in its block's reservation, as
   CPython took it from a free list, may be moved there as it is made (no
   part of it points into it). 'var': what its variable part is (LE_VAR_...).
   face: the real object of block c, empty, with room for its parts; NULL with
   an exception. put: 'value', a reference, taken, given to the face as part i
   (a slot, or an item); 0, or -1 with an exception. done: after every part is
   put. fill: where the type fills its face its own way (a set: its table), in
   place of put. check: what checked builds check beyond the words. */
/* A variable part: none; a list's items (le_compact_list_t), in an
   array or a repeat's one value; a set's table (le_compact_set_t), which
   holds no reference. */
enum { LE_VAR_NONE, LE_VAR_ITEMS, LE_VAR_TABLE, LE_VAR_DICT, LE_VAR_SHARED };
typedef struct le_fill_s le_fill_t;
struct le_storage_s {
    bool slots;
    bool backwards;
    bool movable;
    unsigned char var;
    PyObject *(*face)(le_compact_t *c, le_layout_t *l);
    int (*put)(PyObject *face, Py_ssize_t i, PyObject *value);
    void (*done)(PyObject *face);
    int (*fill)(le_compact_t *c, le_layout_t *l, PyObject *face, le_fill_t *f);
    void (*check)(le_compact_t *c, le_layout_t *l, const char *op);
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
    uintptr_t id;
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
   (setobject.c: the same probes, the same growth, deleted entries kept
   as CPython's dummies are), so its order is the one the real set has:
   'mask' + 1 entries, 'used' of them live, 'fill' live or deleted. An
   empty entry's hash is -1. Its layout's 'order' says what its keys are
   (LE_SET_OBJECTS). Ints: each key an int kept as its C long, with its
   hash; a deleted entry is hash 0, key 1, which no int has. Where a key
   is the id() of a compact instance, 'ids' (NULL until one is) holds
   its block's weak cell, counted, at the key's index, so that reading it
   gives an id int, and making the set real makes that block real first,
   where it is still alive and compact (le_compact_id_real); the
   collector scans none of them. Objects: each key a real object,
   which the block holds a reference to, or a compact block with the low bit
   set, counted; a deleted entry is hash 0, key 0. */
typedef struct {
    Py_hash_t hash;
    uintptr_t key;
} le_set_entry_t;
typedef struct {
    uintptr_t head;
    uintptr_t meta;
    uintptr_t id;
    Py_ssize_t used;
    Py_ssize_t fill;
    size_t mask;
    le_set_entry_t *table;
    uintptr_t *ids;
} le_compact_set_t;
#define LE_SET_OBJECTS(layout) ((layout)->order != 0)
#define LE_SET_MINSIZE 8

#define LE_LIST_KIND(layout) ((int)(layout)->order)
/* the kind of a repeat list's value, or -1 where the list is no repeat */
#define LE_LIST_REPEATED(kind) \
    ((kind) >= LE_LIST_REPEAT ? (kind) - LE_LIST_REPEAT : -1)

/* the layout of compact lists of each kind, or NULLs where lists are not
   made compact (le_list_resize's rule wasn't recognised) */
EXTERNVAR le_layout_t *le_list_layouts[LE_LIST_KINDS];

#define LE_COMPACT_TAG 1
/* Bits 61 and 62 of a head that is a layout are the cycle finder's while
   it looks, when no other code runs (compact.c:cycles_find). */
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
/* whether slot s of a block with layout l is set, or maybe unset */
#define LE_SLOT_SET(l, s) ((l)->kinds[s] != LE_SLOT_UNSET)

/* le_layout: the layout of tp with nslots slots set in 'order', of
   formats 'kinds' (nslots of them); NULL with a MemoryError. Making one
   widens its class's formats to hold it. le_class_format: the format
   tp's class (with 'keys' for a compact dict) has for slot s, which a
   block made now stores in: unset where none of its blocks set it, any
   object where it widened too often. le_layout_store: the layout a block
   of layout l has once slot s is of format 'kind' (wider than its own,
   or the first where it was unset, set last in the order), the class's
   formats widened to it; NULL with a MemoryError. le_layout_current: the
   layout a block of deprecated layout l moves to, of the class's formats
   now; NULL with a MemoryError. le_block_move: block c, of a layout
   'to' widens, moved to 'to' in place, its words widened (raw values
   boxed); 0, or -1 with a MemoryError, c unchanged. LeBlock_New: a block
   of that layout, its slot words 0; NULL with a MemoryError.
   le_compact_real: the real object of a
   compact instance, made with every compact instance it reaches, a new
   reference; NULL with an exception. le_compact_collect: the cycles of
   blocks nothing else holds made real, for CPython's collector to free
   (gc.collect() and the gc functions that list objects call it first).
   le_block_dealloc: block c, its count zero, freed, with each block only
   it held, as CPython's deallocs would take them apart: a made-real one's
   real object let go. It may run Python, as a decref may. */
EXTERNFN void
le_block_dealloc(le_compact_t *c);

/* A block keeps no reference to its class. The code that makes blocks of a
   class holds the class; as that code is freed, or where C code makes a
   block, the class is held here instead (le_class_hold: class tp, if it
   has layouts), until no block is of it (le_classes_let_go: looks at every
   block, where any class is held; may run Python, as a decref may).
   le_class_dies: class tp is being freed: its layouts and formats are
   forgotten, so that a class made later at its address has its own. */
EXTERNFN void
le_class_hold(PyTypeObject *tp);
EXTERNFN void
le_classes_let_go(void);
EXTERNFN void
le_class_dies(PyTypeObject *tp);

EXTERNFN le_layout_t *
le_layout(PyTypeObject *tp, Py_ssize_t nslots, uintptr_t order,
          const unsigned char *kinds);
EXTERNFN int
le_class_format(PyTypeObject *tp, PyObject *keys, Py_ssize_t s);
EXTERNFN le_layout_t *
le_layout_store(le_layout_t *l, Py_ssize_t s, int kind);
/* le_layout_unset: the layout a block of layout l has once its set slot
   s, an instance's attribute, is deleted: unset, and out of the order */
EXTERNFN le_layout_t *
le_layout_unset(le_layout_t *l, Py_ssize_t s);
/* le_layout_last: the layout a block of layout l has once its maybe-unset
   slot s, unset at run time, is set: last in the order, as a dict adds a
   new key */
EXTERNFN le_layout_t *
le_layout_last(le_layout_t *l, Py_ssize_t s);
EXTERNFN le_layout_t *
le_layout_current(le_layout_t *l);
/* le_layouts_join: where instance layouts a and b, current in one class's
   formats and both in slot order, differ only in which slots are set,
   those slots made maybe unset in the class's formats; whether they
   were */
EXTERNFN bool
le_layouts_join(le_layout_t *a, le_layout_t *b);
EXTERNFN int
le_block_move(le_compact_t *c, le_layout_t *to);
/* le_block_current: block c, unless made real, moved to the current
   layout of the one its head has; 0, or -1 with a MemoryError */
EXTERNFN int
le_block_current(le_compact_t *c);
#if ALL_CHECKS
/* blocks moved to a wider layout (le_block_move), blocks made real
   (le_compact_real), and blocks C code made (LeBlock_New), for tests */
EXTERNVAR long le_stat_block_moves, le_stat_blocks_real, le_stat_blocks_made;
/* str blocks made, and strs kept found in the str table instead */
EXTERNVAR long le_stat_str_blocks[2];
/* finalisers run on a dying block, and on the real object made of one
   (compact.c:final_free) */
EXTERNVAR long le_stat_dels_on_block, le_stat_dels_made_real;
/* shared-keys dicts made, moved to the table form, and branches made */
EXTERNVAR long le_stat_shared_dicts[3];
#endif
/* le_layout_dict: the layout of compact dicts of 'keys' (borrowed, kept
   for good by the caller), 'made' of them made at once, in blocks of
   'room' slots of 'kinds' (unset past the keys); NULL with a
   MemoryError. le_dict_presized (Objects/
   pdictobject.c): an empty dict with the table CPython gives one made at
   once with the first 'made' of 'keys', a new reference; where only
   _PyDict_FromItems gives it, those keys are in it already, mapped to
   None. */
EXTERNFN le_layout_t *
le_layout_dict(PyObject *keys, uintptr_t made, const unsigned char *kinds,
               Py_ssize_t room);
EXTERNFN PyObject *
le_dict_presized(PyObject *keys, long made);
/* le_layout_function: the layout of compact functions of code 'co'
   (taken for good where the layout is new), of 'nslots' slots of 'kinds'
   (compact.h:le_layout_t); NULL with a MemoryError */
enum {
    LE_FUNC_GLOBALS,
    LE_FUNC_QUALNAME,
    LE_FUNC_DEFAULTS,
    LE_FUNC_KWDEFAULTS,
    LE_FUNC_ANNOTATIONS,
    LE_FUNC_CELLS
};
EXTERNFN le_layout_t *
le_layout_function(PyObject *co, Py_ssize_t nslots,
                   const unsigned char *kinds);
/* le_compact_address: block c's id, the address its object has, or will
   have once real: its reservation, made with its cell at the first call
   (blockmem.h, le_compact_cell); 0 where its layout has none ('rsize' 0)
   or there is no memory, with no exception set: the caller makes it real
   instead. */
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
/* le_compact_drop: a reference C code held to block c let go: where
   that was its last, it is freed now (le_block_dealloc) */
EXTERNFN void
le_compact_drop(le_compact_t *c);
/* le_compact_release: block c, of a count of one, its words taken by
   compiled code, freed without letting go of them */
EXTERNFN void
le_compact_release(le_compact_t *c);
EXTERNFN uintptr_t
le_compact_address(le_compact_t *c);
/* A weak cell: a block of a layout of its own, holding nothing, made at a
   block's first id() (le_compact_cell), which reserves its real object's
   memory. Slot LE_CELL_TARGET is the block, uncounted, until the block
   dies or is made real, then 0; slot LE_CELL_ADDRESS is the id, the
   address its real object has, or will have. The block's 'id' word holds
   the cell, counted; each holder of the id (an id int, a compact set's
   id marks) counts it too, so an id outlives its block without anything
   reading a freed block. Counted, kept and let go of as any block is;
   never made real. le_compact_cell: block c's cell, made, with its
   reservation, where it has none; NULL, with no exception set, where c is
   real, its layout reserves nothing or there is no memory.
   le_compact_id_set: block c, with no id, given 'address', memory reserved
   for its real object, as its id, with a cell; -1 with no exception set
   where there is no memory. le_block_is_cell: whether block c is a cell.
   le_cell_layout: the cells' layout; NULL with a MemoryError.
   le_compact_id_real: cell's block, where it is still alive and compact,
   made real, so that C code reading the address finds its object; 0, or
   -1 with an exception. Slot LE_CELL_REFS is the block's weak list: the
   first of the compact weakrefs to it, each linking to the next, as
   CPython's weak list does (le_weakref_new), uncounted; 0 where it has
   none. */
#define LE_CELL_TARGET 0
#define LE_CELL_ADDRESS 1
#define LE_CELL_REFS 2
EXTERNFN le_compact_t *
le_compact_cell(le_compact_t *c);
EXTERNFN int
le_compact_id_set(le_compact_t *c, uintptr_t address);
EXTERNFN bool
le_block_is_cell(le_compact_t *c);
EXTERNFN le_layout_t *
le_cell_layout(void);
EXTERNFN int
le_compact_id_real(le_compact_t *cell);
/* A compact weakref: weakref.ref(x) of a compact x, a block of
   le_weakref_layout(), of type weakref.ref. Slot LE_WEAKREF_CELL is x's
   weak cell, a link; LE_WEAKREF_CALLBACK its callback, a real object, or
   0 for none; LE_WEAKREF_NEXT the next weakref on the cell's list,
   uncounted, or 0; LE_WEAKREF_HASH its hash once taken, else -1, as
   CPython's weakref keeps it. The cell's target is what calling it gives:
   x, or nothing once x died. As x dies, the cell is emptied and the
   callbacks run, newest first, as CPython's weakrefs to a real object made
   just then (compact.c:weak_close); as x is made real, each of its
   weakrefs is made real on the real object's list, in the order CPython
   would have it (weak_made_real). A weakref made real while x is alive
   makes x real (weakref_face). It never has an id of its own: id() makes
   it real first. le_weakref_layout: the layout, NULL with a MemoryError.
   le_weakref_target_ok: whether blocks of layout l can be the target of a
   compact weakref: their type takes weak references, and they have an id
   (rsize), as the cell is made with it. le_weakref_new: a weakref to
   block 'target', not made real, of a layout le_weakref_target_ok says
   yes to, with 'callback' (a real object, or NULL or None for none): its
   basic weakref (the first on its list, with no callback) where it has
   one and there is no callback, as CPython gives the same; a new
   reference; NULL with a MemoryError. le_weakref_hash: hash() of weakref
   block w; -1 with an exception. le_weakref_richcompare: weakref blocks a
   and b compared by 'op', == or !=; NULL with an exception. */
enum {
    LE_WEAKREF_CELL,
    LE_WEAKREF_CALLBACK,
    LE_WEAKREF_NEXT,
    LE_WEAKREF_HASH,
    LE_WEAKREF_SLOTS
};
EXTERNFN le_layout_t *
le_weakref_layout(void);
EXTERNFN bool
le_weakref_target_ok(le_layout_t *l);
EXTERNFN le_compact_t *
le_weakref_new(le_compact_t *target, PyObject *callback);
EXTERNFN Py_hash_t
le_weakref_hash(le_compact_t *w);
EXTERNFN PyObject *
le_weakref_richcompare(le_compact_t *a, le_compact_t *b, int op);
EXTERNFN le_compact_t *
LeBlock_New(le_layout_t *layout);
/* a block of that layout made real as 'r' already, which it holds a
   reference to; NULL with a MemoryError */
EXTERNFN le_compact_t *
LeBlock_NewReal(le_layout_t *layout, PyObject *r);
EXTERNFN PyObject *
le_compact_real(le_compact_t *c);
/* le_compact_view: an object made now as block c's real object would be,
   with its parts as they are, the block left as it is: each part that is
   a block not made real is given as 'wrap' gives it (a new reference, or
   NULL with an exception). A new reference; the real object where C code
   made c real; NULL with an exception, or with none where c's kind has no
   view (a block laid out by its own code, a standin's). */
EXTERNFN PyObject *
le_compact_view(le_compact_t *c, PyObject *(*wrap)(le_compact_t *c));
EXTERNFN void
le_compact_collect(void);
/* le_gc_hooks_ask: gc's collect and listers wrapped soon, if the program
   has imported gc and they aren't yet */
EXTERNFN void
le_gc_hooks_ask(void);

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
   le_compact_list_init sets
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
/* le_list_slice_step: c[start:stop:step], as list_subscript makes it,
   of c's layout; le_list_range: list(range(start, stop, step)) of
   'layout', raw ints; NULL with a MemoryError. le_list_ass_slice:
   c[lo:hi] = v's items (v NULL: deleted), as list_ass_slice does, v's
   kind c's, empty, or raw where c's are objects (boxed); 0, or -1 with
   an exception. */
EXTERNFN le_compact_list_t *
le_list_slice_step(le_compact_list_t *c, Py_ssize_t start, Py_ssize_t stop,
                   Py_ssize_t step);
EXTERNFN le_compact_list_t *
le_list_range(le_layout_t *layout, long start, long stop, long step);
EXTERNFN int
le_list_ass_slice(le_compact_list_t *c, Py_ssize_t lo, Py_ssize_t hi,
                  le_compact_list_t *v);
/* le_list_ass_words: c[lo:hi] = the n words 'in', of c's kind, counted
   where they are objects', whose counts c takes (let go of on an error);
   as le_list_ass_slice. le_list_words: n items of c from 'start' by
   'step' into 'out', as words of list kind 'to', c's own or objects
   (raw ones boxed), counted where they are objects'; 0, or -1 with a
   MemoryError, none left in 'out'. */
EXTERNFN int
le_list_ass_words(le_compact_list_t *c, Py_ssize_t lo, Py_ssize_t hi,
                  const uintptr_t *in, Py_ssize_t n);
EXTERNFN int
le_list_words(le_compact_list_t *c, Py_ssize_t start, Py_ssize_t n,
              Py_ssize_t step, int to, uintptr_t *out);
EXTERNFN int
le_list_resize(le_compact_list_t *c, Py_ssize_t newsize);
EXTERNFN Py_ssize_t
le_list_grown(Py_ssize_t size, Py_ssize_t allocated, Py_ssize_t newsize);
EXTERNFN int
le_list_widen(le_compact_list_t *c, le_layout_t *to);
EXTERNFN Py_ssize_t
le_list_sizeof(le_compact_list_t *c);
/* Builtins on compact lists, which run no Python but where they call
   'fn' or sort objects. le_list_sort: list.sort() of
   any items, in place: in the block where no comparison can run Python
   (raw items; exact strs; tuples of ints, floats, strs or None, alike at
   each index), else in the real list it makes; 0, or -1 with an
   exception. le_list_sorted: sorted(c), a new list of c's layout, sorted
   as le_list_sort sorts; NULL with an exception. le_list_concat: a + b,
   both of layout 'to' or empty, of layout 'to'; le_list_mul: c * n,
   of c's layout; NULL with a MemoryError. le_list_iter: a new
   iterator over c's items, as iter() of its real list would give them;
   le_list_call_with: fn(that iterator) or, where 'arg' isn't NULL,
   fn(that iterator, arg). */
EXTERNFN int
le_list_sort(le_compact_list_t *c);
EXTERNFN le_compact_list_t *
le_list_sorted(le_compact_list_t *c);
/* le_list_remove_int: list.remove(v) of c, v an exact int or a bool,
   where c holds raw ints: the first item equal to v deleted, as
   list_ass_slice deletes it; else CPython's remove of the real list it
   makes, which raises its ValueError; 0, or -1 with an exception */
EXTERNFN int
le_list_remove_int(le_compact_list_t *c, PyObject *v);
EXTERNFN le_compact_list_t *
le_list_concat(le_compact_list_t *a, le_compact_list_t *b, le_layout_t *to);
EXTERNFN le_compact_list_t *
le_list_mul(le_compact_list_t *c, Py_ssize_t n);
EXTERNFN PyObject *
le_list_iter(le_compact_list_t *c);
EXTERNFN PyObject *
le_list_call_with(PyObject *fn, le_compact_list_t *c, PyObject *arg);
/* The layouts of compact sets ([0]) and frozensets ([1]) of ints, and
   of objects ([2], [3]), NULL where sets are not made compact (CPython's
   table wasn't recognised at start-up). le_set_new: an empty one of
   'layout'; NULL with a MemoryError. Of a set of ints: le_set_add: key
   (its hash 'hash') added, marked an id of block 'id' where that isn't 0;
   0, or -1 with a
   MemoryError. le_set_lookup: whether c holds key. le_set_discard_int:
   key taken out; whether it was there. le_long_hash: hash() of the int of
   value v. le_set_next: the index of c's first live entry from i, or -1.
   le_set_copy: a new set of 'layout' with c's keys, in its order (as
   CPython's set_merge copies a set into an empty one); NULL with a
   MemoryError. le_set_sizeof: what sys.getsizeof gives for one. */
EXTERNVAR le_layout_t *le_set_layouts[4];
EXTERNFN void
le_compact_set_init(void);
EXTERNFN le_compact_set_t *
le_set_new(le_layout_t *layout);
EXTERNFN int
le_set_add(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, uintptr_t id);
EXTERNFN int
le_set_grow(le_compact_set_t *c);
EXTERNFN int
le_set_lookup(le_compact_set_t *c, uintptr_t key, Py_hash_t hash);
EXTERNFN int
le_set_discard_int(le_compact_set_t *c, uintptr_t key, Py_hash_t hash);
/* le_set_clear: set.clear() of c, its table the empty one a new set has,
   as set_clear_internal leaves CPython's; 0, or -1 with an exception (a
   key let go of may run code) */
EXTERNFN int
le_set_clear(le_compact_set_t *c);
EXTERNFN Py_hash_t
le_long_hash(long v);
EXTERNFN Py_ssize_t
le_set_next(le_compact_set_t *c, Py_ssize_t i);
EXTERNFN le_compact_set_t *
le_set_copy(le_compact_set_t *c, le_layout_t *layout);
/* Keys that are objects (a real object's word, or a compact block's,
   tagged), in a set of either kind, by CPython's own probe, whose
   comparisons that run no Python are made here. le_set_find: op
   (LE_SET_FIND, LE_SET_ADD, LE_SET_DISCARD) of key 'key', hash 'hash',
   on c: a set of ints is made one of objects first for an add; a set C
   code made real has the op done on its real object. Its result: the
   index of the entry found or put, times 4, plus LE_SET_FOUND or
   LE_SET_ABSENT; or LE_SET_COMPARE plus 4 times the index of an entry
   whose comparison with key may run Python, the probe paused there, its
   place in le_set_paused; -1 with an exception. Nothing is changed when
   it pauses. le_set_after_compare: the op's probe, paused at 'table''s
   entry whose key was 'start', gone on with, given the result of start ==
   key compiled code found (0 or 1), or -1 where it compared nothing:
   compared here then; 'at' is le_set_paused with again * 16 + op * 4 +
   that result + 1 added at bit LE_SET_PAUSE_OP. Its result as
   le_set_find's, pausing again only where 'again': else comparisons from
   then on are made here.
   le_set_word_type: the type of key word w. le_set_word_shape: for a
   block's word its head's low half (its layout), else its object's type,
   the real object's where C code made the block real. le_set_word_ref: w,
   a new reference taken, or the real object C code made its block, a new
   reference to that. le_pointer_hash:
   object.__hash__ of the object at address a, where le_pointer_hash_matches
   (found at start-up). */
enum { LE_SET_FIND, LE_SET_ADD, LE_SET_DISCARD };
enum { LE_SET_FOUND, LE_SET_ABSENT, LE_SET_COMPARE };
#define LE_SET_PAUSE_OP 32
#define LE_SET_PAUSE_K 37
EXTERNVAR long le_set_paused;
EXTERNVAR bool le_pointer_hash_matches;
EXTERNFN long
le_set_find(le_compact_set_t *c, uintptr_t key, Py_hash_t hash, long op);
EXTERNFN long
le_set_after_compare(le_compact_set_t *c, uintptr_t key, Py_hash_t hash,
                     le_set_entry_t *table, uintptr_t start, long at);
EXTERNFN PyTypeObject *
le_set_word_type(uintptr_t w);
EXTERNFN uintptr_t
le_set_word_shape(uintptr_t w);
EXTERNFN uintptr_t
le_set_word_ref(uintptr_t w);
EXTERNFN Py_hash_t
le_pointer_hash(uintptr_t a);
EXTERNFN Py_ssize_t
le_set_sizeof(le_compact_set_t *c);
/* A compact dict in the table form: a block of one of le_dict_table_layouts,
   of any room, its first slot the table, so that a shaped compact dict
   moves to it in place (le_dict_to_table), keeping its id. The table is
   one allocation laid out by CPython's rules (dictobject.c), so its
   entries' order and places, and so iteration while it changes, are the
   real dict's: 'mask' + 1 index slots (each an entry's number, or
   LE_DKIX_EMPTY, or LE_DKIX_DUMMY where one was deleted), then the hashes
   and entries in insertion order. Entry ix's key and value are the words
   entries[2 * ix] and entries[2 * ix + 1], each a real object the block
   holds a reference to or a block tagged, counted; both 0 where it was
   deleted. 'nentries' entries are used, 'used' of them live, 'usable' more
   fit before CPython would grow it. 'unicode': every key is an exact str,
   CPython's keys kind, which some versions change by growing
   (le_dict_insert). A dict with no entries yet holds le_dict_empty,
   CPython's empty keys, never freed. */
typedef struct {
    Py_ssize_t used;
    Py_ssize_t nentries;
    Py_ssize_t usable;
    size_t mask;
    uintptr_t *entries;
    Py_hash_t *hashes;
    size_t words; /* of the allocation; 0 for le_dict_empty */
    uintptr_t unicode;
    /* new at each change to its keys: no two tables' states share one */
    uint64_t version;
    int32_t indices[];
} le_dict_table_t;
#define LE_DKIX_EMPTY (-1)
#define LE_DKIX_DUMMY (-2)
#define LE_DICT_TABLE(c) ((le_dict_table_t *)(c)->slots[0])
EXTERNVAR le_dict_table_t *le_dict_empty;
/* the table layout of each room (1 to LE_LAYOUT_SLOTS_MAX), or NULLs where
   CPython's table rules weren't recognised at start-up, and dicts with
   keys known only at run time stay real */
EXTERNVAR le_layout_t *le_dict_table_layouts[LE_LAYOUT_SLOTS_MAX + 1];
/* le_dict_new: an empty table dict of 'layout', its table the one CPython
   presizes for 'presize' keys (0: none yet); NULL with a MemoryError.
   le_dict_to_table: shaped compact dict c moved in place to the table
   form of its room, its keys and values as CPython would have them; 0, or
   -1 with a MemoryError, c unchanged.
   le_dict_lookup: the entry of key (a word; its hash 'hash') in c's table
   as CPython's probe finds it: its index; -1 where there is none; or, where
   it would compare a stored key of equal hash whose __eq__ (or the key's)
   may run Python, a word with the top bit set, the probe's step in bits 32
   to 62 and the entry's index in the low 32, which compiled code compares
   and gives back as 'from' to go on with the probe after that entry (0 to
   start). Keys compared without Python are compared here.
   le_dict_lookup_store: the same before a store, which some versions
   start by growing a table of str keys for another key.
   le_dict_insert: key and value (words, borrowed) put in a new entry,
   the table first grown by CPython's rule where full; 0, or -1 with a
   MemoryError. le_dict_replace: entry ix's value replaced, the old one let
   go (which may run Python). le_dict_pop: entry ix deleted, its key let go,
   its value's word returned with its reference. le_dict_delete: the same,
   the value let go after the key. le_dict_next: the first live entry from
   i on, or -1. le_dict_sizeof: what sys.getsizeof gives. le_dict_resolve:
   the object a word stands for, the real one where its block was made
   real. le_dict_word_drop: a block word's reference let go (which may
   run Python). le_dict_store_grows: whether le_dict_lookup_store may grow
   the table before it probes, for a key not an exact str. */
EXTERNFN le_compact_t *
le_dict_new(le_layout_t *layout, long presize);
EXTERNFN int
le_dict_to_table(le_compact_t *c, le_layout_t *to);
EXTERNFN long
le_dict_lookup(le_compact_t *c, uintptr_t key, Py_hash_t hash, long from);
EXTERNFN long
le_dict_lookup_store(le_compact_t *c, uintptr_t key, Py_hash_t hash,
                     long from);
EXTERNFN int
le_dict_insert(le_compact_t *c, uintptr_t key, Py_hash_t hash,
               uintptr_t value);
EXTERNFN void
le_dict_replace(le_compact_t *c, long ix, uintptr_t value);
EXTERNFN void
le_dict_word_drop(uintptr_t w);
EXTERNFN bool
le_dict_store_grows(void);
EXTERNFN uintptr_t
le_dict_pop(le_compact_t *c, long ix);
EXTERNFN void
le_dict_delete(le_compact_t *c, long ix);
EXTERNFN long
le_dict_next(le_compact_t *c, long i);
EXTERNFN uintptr_t
le_dict_resolve(uintptr_t w);
EXTERNFN void
le_compact_dict_init(void);

/* A compact dict in the shared-keys form, between the shaped form and the
   table form: a dict given exact str keys at run time. Its block's layout
   is one of its keys object's (le_layout_t.shared); slot 0 its entries
   (le_dict_shared_t), its own key and value words in insertion order,
   laid out as a table's first fields and entries are, so that reads by
   entry, iteration and freeing are the table's. 'used' and 'nentries' are
   both its length (it has no holes), 'room' how many entries fit.

   The keys object (le_dict_keys_t) is shared by every dict built along
   one chain of keys, and only grows: a dict on it holds its first 'used'
   keys, so what compiled code learns of an entry stays true. It holds an
   equal str of its own for each key (an interned key itself), never the
   dict's own key, with its hash, and an index of them by hash. A key
   added to a dict at its length 'used' is, where it is the keys object's
   entry 'used', put in with no hash and no probe; else, at the keys
   object's end, it is added to it; else the dict moves to a branch, a
   keys object of its first 'used' keys and then the new one, found again
   for the next dict that parts there. Each branch's root is its making
   site's (le_dict_root); a root's chains may hold SHARED_ROOT_BUDGET keys
   between them, and a place SHARED_BRANCHES_MAX branches: past either a
   dict moves to the table form, and once a root's budget is spent its
   site makes table dicts ('spent'). Kept for good, as layouts are.

   Each entry's value word is of the format its layout's 'rkinds' gives
   it (rkinds[2 * e + 1]; rkinds[2 * e] is its key's, an object), as an
   instance's slots are: a format only widens, which gives the keys
   object a new layout and deprecates the old one, whose dicts are moved
   when checked (le_block_move). */
typedef struct le_dict_keys_s le_dict_keys_t;
struct le_dict_branch_s {
    Py_ssize_t at;
    le_dict_keys_t *to;
};
struct le_dict_keys_s {
    le_dict_keys_t *root;
    Py_ssize_t nentries, room;
    PyObject **keys;
    Py_hash_t *hashes;
    int32_t *index; /* mask + 1 slots: an entry, or -1 */
    size_t mask;
    le_layout_t *layout; /* its current layout */
    /* its branches, open-addressed by entry and key hash: bmask + 1
       slots, an empty one's 'to' NULL */
    struct le_dict_branch_s *branches;
    size_t bmask;
    int nbranches, widened;
    bool bailed; /* past LE_WIDENINGS_MAX: values are objects */
    /* a root's: keys its chains may still take, and whether its site
       makes table dicts now */
    Py_ssize_t budget;
    bool spent;
    /* a root's: its dicts made, those of them made real (for C), and
       whether its site makes real dicts now, as most of them were made
       real (SHARED_REAL_AFTER) */
    Py_ssize_t made, reals;
    long real_site;
};
typedef struct {
    Py_ssize_t used;
    Py_ssize_t nentries;
    Py_ssize_t room;
    size_t mask; /* 0 */
    uintptr_t *entries;
    uintptr_t words[];
} le_dict_shared_t;
#define LE_DICT_SHARED(c) ((le_dict_shared_t *)(c)->slots[0])
#define SHARED_ROOT_BUDGET 1024
#define SHARED_BRANCHES_MAX 64
/* dicts a root makes before what became of them decides whether its site
   makes real dicts instead */
#define SHARED_REAL_AFTER 32
/* le_dict_root: the root keys object of the site at byte 'at' of code
   'code' (compared by address only), made where new; NULL with a
   MemoryError. le_shared_new: an empty dict of shared layout 'layout';
   NULL with a MemoryError. le_shared_store: d[key] = value word w of
   format 'kind' (borrowed) in shared dict c, key an exact str: as the
   description above, moved to the table form where a cap is reached; the
   word of the value it replaced, with its reference, for the caller to
   let go of, or 0; -1 with a MemoryError. le_shared_find: the entry of
   key (an exact str, of hash 'hash') in shared dict c, or -1.
   le_shared_value: entry e's value, a new reference: a raw one boxed, a
   block's word counted; 0 with a MemoryError. le_shared_keys_find: the
   entry of 'key' (a str) in keys object k, or -1. le_shared_to_table:
   shared dict c moved to the table form in place, as CPython's table of
   its keys inserted in order; 0, or -1 with a MemoryError, c unchanged. */
EXTERNFN le_dict_keys_t *
le_dict_root(PyObject *code, long at);
EXTERNFN le_compact_t *
le_shared_new(le_layout_t *layout);
EXTERNFN long
le_shared_store(le_compact_t *c, PyObject *key, uintptr_t w, long kind);
EXTERNFN long
le_shared_find(le_compact_t *c, PyObject *key, Py_hash_t hash);
EXTERNFN uintptr_t
le_shared_value(le_compact_t *c, long e);
EXTERNFN long
le_shared_keys_find(le_dict_keys_t *k, PyObject *key);
EXTERNFN int
le_shared_to_table(le_compact_t *c);
/* For C code (Modules/pcapi.c). le_dict_store_bytes: d[key] = value word w
   of format 'kind' (borrowed) in compact dict c, not made real, key the
   'len' bytes of UTF-8 at 'key': where c is a shared dict whose keys
   expect that key next, compared as bytes, with no str made; else as
   le_dict_any_store; 0, or -1 with an exception. le_list_append_word:
   value word w of format LE_SLOT_INT, _FLOAT or _OBJECT (borrowed)
   appended to compact list c, not made real, its items widened where
   they are of another kind (a NaN boxed); 0, or -1 with a MemoryError. */
EXTERNFN int
le_dict_store_bytes(le_compact_t *c, const char *key, Py_ssize_t len,
                    uintptr_t w, long kind);
EXTERNFN int
le_list_append_word(le_compact_list_t *c, uintptr_t w, long kind);
/* the str of the n bytes of UTF-8 at s, a new reference: for a short
   ASCII key the str table's, made real and hashed, the same object each
   time while the table keeps it (as the keys objects' keys are); else a
   new str. NULL with an exception. For C code giving keys as bytes. */
EXTERNFN PyObject *
le_key_utf8(const char *s, Py_ssize_t n);

/* A str block: a str laid out as CPython lays out a compact str (its
   header, then its characters and their NUL) in a block's words after
   its head, count and id, so that C code that keeps nothing (LeJIT's own
   helpers) reads it in place as a str: its borrowed face, LE_STR_FACE.
   The face's count is pinned (an immortal's, or a large one where objects
   aren't immortal), and only the block's free frees it. Its hash is
   CPython's, cached in the face as CPython caches it. Made real (other C,
   id()), it is copied once into a real str, which the block then forwards
   to for good, keeping its characters, so the face stays readable for the
   block's life. A face is given only to C that keeps nothing and writes
   nothing into it but its hash (no UTF-8 form). It holds no reference;
   blocks of each size have a layout of their own (le_layout_words).
   le_str_block_fits: whether a str of 'len' characters, the widest
   'maxchar', is made a block (at most LE_STR_BLOCK_BYTES_MAX bytes).
   le_str_block_new: a block for such a str, its header written but not
   its characters; NULL with a MemoryError. le_str_kept: block b (taken),
   its characters written, as the word a holder keeps, a new reference: the
   str table's equal str where it has one (b freed), else b, entered in the
   table where its kind and length are the table's.
   The str table (compact.c) holds one str of each short Latin-1 value seen
   recently (LE_STR_TABLE_LEN_MIN to LE_STR_TABLE_LEN_MAX characters), a
   real str or a str block, holding a reference to it; an entry taking a
   slot lets go of the one there. le_str_table_seed: str constant s
   entered, so that equal strs compiled code makes are s. */
#define LE_STR_FACE(c) ((PyObject *)(c)->slots)
#define LE_STR_BLOCK(face) \
    ((le_compact_t *)((char *)(face) - offsetof(le_compact_t, slots)))
#define LE_STR_BLOCK_BYTES_MAX 512
#define LE_STR_TABLE_LEN_MIN 2
#define LE_STR_TABLE_LEN_MAX 40
EXTERNFN bool
le_str_block_fits(Py_ssize_t len, Py_UCS4 maxchar);
EXTERNFN le_compact_t *
le_str_block_new(Py_ssize_t len, Py_UCS4 maxchar);
EXTERNFN uintptr_t
le_str_kept(le_compact_t *b);
EXTERNFN void
le_str_table_seed(PyObject *s);
/* A dict compiled code holds as compact, at a site that sees too many
   layouts to promote them, in any form, or made real by C code.
   le_dict_any_store: d[key] = value word w of format 'kind' (borrowed),
   key an exact str; 0, or -1 with an exception. le_dict_any_find: key
   (of hash 'hash') looked up: where 'take', its value, a new reference
   (a raw one boxed, a block's word counted), else 1; 0 where it is
   missing; -1 with an exception. le_dict_any_len: its length. Each may
   run Python. */
EXTERNFN long
le_dict_any_store(le_compact_t *c, PyObject *key, uintptr_t w, long kind);
EXTERNFN long
le_dict_any_find(le_compact_t *c, PyObject *key, Py_hash_t hash, long take);
/* Where a site that sees too many dicts' layouts reads a key known when
   compiling, the entry a keys object holds it at, as V8's stub cache
   holds a map and name's handler: one table for every site, LE_MEGA_KEYS
   entries of four words, (keys object, key, entry, unused), at
   le_mega_index of the pair. An entry is put there only where that keys
   object's own key is that object, and keys objects only grow and live
   for good, so an entry that matches stays true; another pair's replaces
   it. le_dict_any_find fills it; compiled code reads it, with the
   index's salt for its key worked out when compiling (le_mega_salt). */
#define LE_MEGA_KEYS 4096
EXTERNVAR uintptr_t le_mega_keys[4 * LE_MEGA_KEYS];
static inline uintptr_t
le_mega_salt(PyObject *key)
{
    return ((uintptr_t)key * (uintptr_t)0x9E3779B97F4A7C15ULL) &
           ((uintptr_t)(LE_MEGA_KEYS - 1) << 4);
}
/* the word index of a pair's entry */
static inline size_t
le_mega_index(le_dict_keys_t *k, PyObject *key)
{
    return (((uintptr_t)k ^ le_mega_salt(key)) >> 2) &
           ((uintptr_t)(LE_MEGA_KEYS - 1) << 2);
}
EXTERNFN long
le_dict_any_len(le_compact_t *c);
/* dict(src) of an exact dict src, made at a site whose keys are 'root':
   in the shared-keys form where src's keys are all exact str, as
   dict_merge puts them; else, or where the site makes table dicts,
   CPython's. The word, a new reference (a tagged block or a real dict),
   or 0 with an exception. */
EXTERNFN uintptr_t
le_dict_build(le_dict_keys_t *root, PyObject *src);

/* Items of a compact tuple or list c, read through its real object where
   C code made it real. le_compact_length: how many it has.
   le_compact_item: item i of them, a new reference: a raw item boxed, a
   compact one made real; NULL with an exception. le_compact_as_tuple: a
   new tuple of them, as PyList_AsTuple gives; NULL with an exception. */
EXTERNFN Py_ssize_t
le_compact_length(le_compact_t *c);
EXTERNFN PyObject *
le_compact_item(le_compact_t *c, Py_ssize_t i);
EXTERNFN PyObject *
le_compact_as_tuple(le_compact_t *c);
/* whether func is one of the compact heap's pending calls */
EXTERNFN bool
le_compact_pending_is_own(int (*func)(void *));

/* Counts. Anything that stores a word into a block's slot calls
   Le_INCREF(new) and Le_DECREF(old): each is a slot word, a
   block tagged (counted) or anything else (ignored). A block whose count
   unlink takes to zero is freed then (le_block_dealloc). */
EXTERNFN void
Le_INCREF(uintptr_t w);
/* Le_INCREF of a block's word w, tagged */
static inline void
le_compact_count(uintptr_t w)
{
    le_compact_t *c = (le_compact_t *)(w - LE_COMPACT_TAG);
    LE_VERIFY(le_verify_word(w, "link"));
    c->meta++;
}
EXTERNFN void
Le_DECREF(uintptr_t w);
/* the block of tagged word w, whose count compiled code took to zero,
   freed (le_block_dealloc) */
EXTERNFN void
le_compact_word_freed(uintptr_t w);
/* real object o, of a class with a finaliser, marked as CPython marks one
   whose finaliser has run (PEP 442), so that its death doesn't run it */
EXTERNFN void
le_compact_finalised(PyObject *o);

#endif /* LE_COMPACT_H */
