/***************************************************************/
/***            Psyco equivalent of listobject.h               ***/
/***************************************************************/

#ifndef _PSY_LISTOBJECT_H
#define _PSY_LISTOBJECT_H

#include "pobject.h"
#include "pabstract.h"

#define LIST_ob_item FMUT(DEF_FIELD(PyListObject, ob_item, VAR_size))
#define LIST_TOTAL FIELDS_TOTAL(LIST_ob_item)
#define VLIST_ITEMS LIST_TOTAL
#define LIST_itemsarray FMUT(DEF_ARRAY(PyObject *, 0))

/* Warning: only for very short lists! Each new length could
   force a new copy of the whole code to be emitted... */
#define VLIST_LENGTH_MAX 3

EXTERNFN vinfo_t *
PsycoList_New(PsycoObject *po, int size, vinfo_t **source);
EXTERNFN bool
PsycoList_Append(PsycoObject *po, vinfo_t *v, vinfo_t *vitem);
/*EXTERNVAR vinfo_t* psyco_empty_list;*/

/* get the virtual array of items in the list,
   returning the length of the list or -1 if it fails (items not known).
   The items are then found in list->array->items[VLIST+i].
   Never sets a PycException. */
EXTERNFN int
PsycoList_Load(vinfo_t *list);

/* for piterobject.c */
EXTERNFN vinfo_t *
plist_item(PsycoObject *po, vinfo_t *a, vinfo_t *i);

/* Compact lists (plistobject.c). PsycoList_IsVirtual: whether v is a short
   virtual list. PsycoList_Compact: virtual list v made compact where its
   items allow (plistobject.c:vlist_settle), else real; false on an
   error.
   PsycoList_Unpack: the n items of a virtual or compact list into 'out',
   new references: 1; 0 where it can't (other lengths, other lists), -1 on
   an error. */
EXTERNFN bool
PsycoList_IsVirtual(vinfo_t *v);
EXTERNFN bool
PsycoList_Compact(PsycoObject *po, vinfo_t *v);
/* PyList_AsTuple of exact list v, a new reference: a compact list's made
   from its block, without a real list */
EXTERNFN vinfo_t *
PsycoList_AsTuple(PsycoObject *po, vinfo_t *v);
/* list(range(start, stop, step)) of a virtual range's three words (as
   PsycoRange_Words gives them): a new compact list of raw ints; VINFO_OK
   where lists aren't made compact, NULL on an error */
EXTERNFN vinfo_t *
PsycoList_FromRange(PsycoObject *po, vinfo_t **words);
EXTERNFN int
PsycoList_Unpack(PsycoObject *po, vinfo_t *list, int n, vinfo_array_t *out);
/* Builtins on compact lists. PsycoList_Block: whether v, a virtual list
   made compact first, is a compact list C code hasn't made real: 1, *pl
   its layout; 0 where it isn't, or is now real; -1 on an error.
   For such a v of layout l: PsycoList_Copy, list(v), a new compact list;
   PsycoList_Sorted, sorted(v), a new compact list, where its items sort by
   their raw words, else VINFO_OK; PsycoList_SortedReal, sorted(v) of any
   items, a new real list, v left compact. NULL on an error. */
EXTERNFN int
PsycoList_Block(PsycoObject *po, vinfo_t *v, le_layout_t **pl);
EXTERNFN vinfo_t *
PsycoList_Copy(PsycoObject *po, vinfo_t *v, le_layout_t *l);
EXTERNFN vinfo_t *
PsycoList_Sorted(PsycoObject *po, vinfo_t *v, le_layout_t *l);
EXTERNFN vinfo_t *
PsycoList_SortedReal(PsycoObject *po, vinfo_t *v);

/* make every pieces list (plistobject.c) but 'keep' into a real list,
   before code that can run Python or change a list */
EXTERNFN bool
PsycoList_ForcePieces(PsycoObject *po, vinfo_t *keep);

#endif /* _PSY_LISTOBJECT_H */
