/***************************************************************/
/***            Psyco equivalent of tupleobject.h              ***/
/***************************************************************/

#ifndef _PSY_TUPLEOBJECT_H
#define _PSY_TUPLEOBJECT_H

#include "pobject.h"
#include "pabstract.h"

/* TUPLE_ob_item and iTUPLE_OB_ITEM: pobject.h */

/* The following macro reads an item from a Psyco tuple without any
   checks. Be sure the item has already been loaded in the array of
   the vinfo_t. This should only be used after a successful call to
   PsycoTuple_Load(). */
#define PsycoTuple_GET_ITEM(vtuple, index) \
    ((vtuple)->array->items[iTUPLE_OB_ITEM + (index)])
#define PsycoTuple_SET_ITEM(vtuple, index, value)                     \
    do {                                                              \
        ((vtuple)->array->items[iTUPLE_OB_ITEM + (index)]) = (value); \
    } while (0)

/***************************************************************/
/* virtual tuples (ptupleobject.c).
   If 'source' is not NULL it gives the content of the tuple.
   If 'source' is NULL you have to initialize it yourself. */
EXTERNFN vinfo_t *
PsycoTuple_New(int count, vinfo_t **source);

EXTERNVAR source_virtual_t psyco_computed_tuple;
/* PyTuple_New(n) with the n references given, untracked as CPython builds
   it; NULL with each released on an error */
EXTERNFN PyObject *
PsycoTuple_FromArraySteal(PyObject **items, int n);

/* get the (possibly virtual) array of items in the tuple,
   returning the length of the tuple or -1 if it fails (items not known).
   The items are then found in PsycoTuple_GET_ITEM(tuple, i).
   Never sets a PycException. */
EXTERNFN int
PsycoTuple_Load(vinfo_t *tuple);
/* the same for a function's defaults, of any length: a call binds them
   all, and the function's parameters bound how many there are */
EXTERNFN int
PsycoTuple_LoadDefaults(vinfo_t *tuple);
/* A run-time tuple as a virtual tuple of its items, its length promoted:
   a new reference, the tuple itself where it is longer than
   PsycoTuple_Load loads, or NULL to stop (the promotion or an exception
   in 'po') */
EXTERNFN vinfo_t *
PsycoTuple_LengthPromoted(PsycoObject *po, vinfo_t *tuple);
/* Run-time tuple t, of n items loaded in its array, about to be dropped
   by an instruction that keeps its items (unpacking), taken apart where
   nothing else holds it (PsycoObject_OnlyHolder): each item's reference
   is taken from it, its slot emptied, so that dropping it frees only the
   tuple. 1 where taken apart, 0 where not, -1 on an error. */
EXTERNFN int
PsycoTuple_TakeApart(PsycoObject *po, vinfo_t *t, int n);

/* The items of compact tuple v, in a new virtual tuple *view: 1; 0 where
   v isn't compact, or C code made it real, which v then is; -1 on an
   error. The view is for reading the items, never an object of its own:
   v is the tuple. v keeps it, read again from there, until the operation
   reading it calls PsycoTuple_CompactDone (before it drops v). */
EXTERNFN int
PsycoTuple_CompactItems(PsycoObject *po, vinfo_t *v, vinfo_t **view);
EXTERNFN void
PsycoTuple_CompactDone(PsycoObject *po, vinfo_t *v);

/* A virtual tuple passed to a separately compiled callee shares one
   identity word, a machine-stack word of the frame that made it, whose
   address 'vaddr' (run-time) becomes its last item: any frame that forces
   it uses the word's object, building it there first if the word is still
   NULL. The making frame tests the word after the call and either makes it
   plain again (PsycoTuple_Unshare with NULL) or takes the word's object and
   its reference ('vword'). */
EXTERNFN void
PsycoTuple_Share(vinfo_t *v, vinfo_t *vaddr);
EXTERNFN bool
PsycoTuple_IsShared(vinfo_t *v);
EXTERNFN bool
PsycoTuple_IsPlain(vinfo_t *v);
EXTERNFN void
PsycoTuple_Unshare(PsycoObject *po, vinfo_t *v, vinfo_t *vword);

#endif /* _PSY_TUPLEOBJECT_H */
