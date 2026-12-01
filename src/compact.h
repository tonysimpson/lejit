#ifndef LE_COMPACT_H
#define LE_COMPACT_H
#include "psyco.h"

/* A compact instance (compact.c): an instance of a plain class kept in
   LeJIT's own heap instead of CPython's, laid out by its class's layout
   (Objects/pobject.c:layout_slot). 'head' is the class, or, once made real,
   the real object with the low bit set, which the block holds a reference
   to. Each slot is NULL (not set), a real object, which the block holds a
   reference to, or another compact instance with the low bit set. A real
   object never refers to a compact one, so the heap is reachable only from
   compiled code's registers and stack and from other compact instances.
   'order' is the order the slots were set in, as CPython's instance dict
   keeps it: 0 for slot order, else the slots packed 4 bits each, first
   set first. */
typedef struct {
    uintptr_t head;
    Py_ssize_t nslots;
    uintptr_t order;
    uintptr_t slots[];
} le_compact_t;

#define LE_COMPACT_TAG 1

/* le_compact_new: a block for an instance of tp with nslots slots, all
   unset; NULL with a MemoryError. le_compact_real: the real object of a
   compact instance, made with every compact instance it reaches, a new
   reference; NULL with an exception. le_compact_collect: frees the dead
   compact instances, dropping the references they held (gc.collect() and
   the gc functions that list objects call it first);
   le_compact_collect_dead, those found dead by the last collection only.
   le_compact_forget: the blocks made real drop their real objects, where
   compiled code holds no compact instance. */
EXTERNFN le_compact_t *
le_compact_new(PyTypeObject *tp, Py_ssize_t nslots);
EXTERNFN PyObject *
le_compact_real(le_compact_t *c);
EXTERNFN void
le_compact_collect(void);
EXTERNFN void
le_compact_forget(void);
EXTERNFN void
le_compact_collect_dead(void);
EXTERNFN bool
le_compact_pending_is_own(int (*func)(void *));

#endif /* LE_COMPACT_H */
