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

/* do not load a constant tuple into a vinfo_array_t if longer than: */
#define CT_TUPLE_LOAD_SIZE_LIMIT 15

/* The form a run-time value of constant o's kind takes, a new reference,
   or NULL where that is the constant itself. An int that fits a word, a
   bool or a float (not a NaN, which is found by identity) is a virtual
   number of its value. A tuple of 1 to CT_TUPLE_LOAD_SIZE_LIMIT items is
   a virtual tuple of its items' forms, as far as the nested weight 'nw'
   left allows (vcompiler.h): a tuple nested deeper stays a constant
   item. The empty tuple, a tuple subclass and every other kind keep the
   constant, whose pointer is their form. An object made real from the
   form is a new one, so `is` against the constant is False.
   PsycoTuple_StoredForm: v as a compact container or slot stores it, a
   new reference: a constant tuple its form, so it goes compact as a
   tuple built at run time does; anything else v itself. */
EXTERNFN vinfo_t *
psyco_constant_form(PyObject *o, int nw);
EXTERNFN vinfo_t *
PsycoTuple_StoredForm(vinfo_t *v);
/* virtual tuples as psyco_computed_tuple's, made as such only to tell
   them apart: the items an unpack has taken so far, on the stack under
   its iterator, before and after the iterator ended
   (pycompiler.c:unpack_iterated) */
EXTERNVAR source_virtual_t psyco_unpacked_so_far;
EXTERNVAR source_virtual_t psyco_unpacked_all;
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
/* The items of compact tuple v, in a new virtual tuple *view: 1; 0 where
   v isn't compact, or C code made it real, which v then is; -1 on an
   error. The view is for reading the items, never an object of its own:
   v is the tuple. v keeps it, read again from there, until the operation
   reading it calls PsycoTuple_CompactDone (before it drops v). */
EXTERNFN int
PsycoTuple_CompactItems(PsycoObject *po, vinfo_t *v, vinfo_t **view);
EXTERNFN void
PsycoTuple_CompactDone(PsycoObject *po, vinfo_t *v);
/* the types hashing tuple t needs promoted, its items' and those of tuples
   among them: false to stop (the promotion, or an error). A compact t keeps
   its items read, as the promotion needs, until PsycoTuple_CompactDone */
EXTERNFN bool
PsycoTuple_HashTypesKnown(PsycoObject *po, vinfo_t *t);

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
