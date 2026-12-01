#ifndef LE_IDSLOTS_H
#define LE_IDSLOTS_H
#include "psyco.h"

/* Slots for the address id() gives a virtual instance, the one it will
   have once real (idslots.c). le_slots_ready, while compiling: whether
   slots can be taken, the object allocator that frees what is made in
   them put in place the first time. le_slot_reserve: a placeholder at the
   address an instance of tp will have, a new reference, or NULL (no
   exception) where no slot is free. le_slot_made_at: the new instance of
   tp at that address, the placeholder's reference taken; NULL with an
   exception. */
EXTERNFN bool
le_slots_ready(void);
EXTERNFN PyObject *
le_slot_reserve(PyTypeObject *tp);
EXTERNFN PyObject *
le_slot_made_at(PyTypeObject *tp, PyObject *reserved);

#endif /* LE_IDSLOTS_H */
