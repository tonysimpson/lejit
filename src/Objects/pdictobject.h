/***************************************************************/
/***            Psyco equivalent of dictobject.h               ***/
/***************************************************************/

#ifndef _PSY_DICTOBJECT_H
#define _PSY_DICTOBJECT_H

#include "pobject.h"
#include "pabstract.h"

EXTERNFN vinfo_t *
PsycoDict_New(PsycoObject *po);
EXTERNFN bool
PsycoDict_SetItemC(PsycoObject *po, vinfo_t *vdict, PyObject *key,
                   vinfo_t *vvalue);

/* Pending keywords (pdictobject.c): a virtual dict of 'names' (a tuple
   constant) to values, for a keyword call to bind; PendingNames gives the
   names and sets *values, or gives NULL for anything else. */
EXTERNFN vinfo_t *
PsycoDict_PendingKeywords(PyObject *names, vinfo_t **values);
/* d[key] = value of exact dict d, as PyDict_SetItem: a shaped or compact
   d kept so, where it can be; false on an error */
EXTERNFN bool
PsycoDict_SetItem(PsycoObject *po, vinfo_t *d, vinfo_t *key, vinfo_t *value);
/* dict(...) of a call's positional tuple and keywords: a shaped dict for
   keywords known while compiling; for dict(d) or dict(**d) of an exact
   dict, one in the shared-keys form built in C (compact.h:le_dict_build);
   VINFO_OK for CPython's call, NULL on an error */
EXTERNFN vinfo_t *
PsycoDict_Call(PsycoObject *po, vinfo_t *varg, vinfo_t *vkw);
EXTERNFN PyObject *
PsycoDict_PendingNames(vinfo_t *v, vinfo_t ***values);
/* Shaped dicts (pdictobject.c): virtual dicts of exact str or int keys
   known while compiling. ShapedDisplay: the dict of a display of n pairs,
   or NULL where a key isn't an exact str or int constant.
   Released: called as a virtual value goes, so a shaped dict's values are
   dropped in entry order. */
#define PsycoDict_SHAPED_MAX 16 /* keys, as an instance layout's slots */
EXTERNFN vinfo_t *
PsycoDict_ShapedDisplay(PsycoObject *po, vinfo_t **keys, vinfo_t **values,
                        int n);
EXTERNFN void
PsycoDict_Released(vinfo_t *v);
/* A dict in the table form (pdictobject.c, compact.h:le_dict_table_t).
   PsycoDict_TableNew: virtual v, an empty dict, made an empty compact table
   dict; false on an error. PsycoDict_NewTable: a new empty one, presized
   for 'presize' keys as CPython's display of them; NULL where the table
   form is off, or on an error. PsycoDict_TableStore: d[key] = value into
   such a dict, as a display stores its items: false on an error. */
EXTERNFN bool
PsycoDict_TableNew(PsycoObject *po, vinfo_t *v);
EXTERNFN vinfo_t *
PsycoDict_NewTable(PsycoObject *po, long presize);
EXTERNFN bool
PsycoDict_TableStore(PsycoObject *po, vinfo_t *d, vinfo_t *key,
                     vinfo_t *value);
/* the types a table dict's hash of 'key' needs, promoted (none where the
   table form is off): as a promotion restarts the instruction, called
   before anything that can't be done twice, as a display does for every
   key before making its dict; false to stop (the promotion, or an
   error) */
EXTERNFN bool
PsycoDict_KeyTypesKnown(PsycoObject *po, vinfo_t *key);
/* whether v is a shaped dict: made real, as a virtual instance is made
   compact or real, before anything that may run Python (pobject.c) */
EXTERNFN bool
PsycoDict_IsShaped(vinfo_t *v);
/* shaped dict v's keys, its shape (borrowed, kept for good), and how
   many of them CPython made it with at once (*made); its values are
   v->array->items from the index returned, one for each key */
EXTERNFN int
PsycoDict_ShapedParts(vinfo_t *v, PyObject **keys, long *made);
/* PsycoDict_IsShared: whether shaped dict v is passed into a compiled
   call that isn't inlined, as a virtual instance is (pobject.h:
   PsycoInstance_Share). PsycoDict_SharedParts: the index of a shaped
   dict's identity word, its written mask the next. */
EXTERNFN bool
PsycoDict_IsShared(vinfo_t *v);
EXTERNFN int
PsycoDict_SharedParts(void);

/* PendingEmpty: pending keywords with no names, an empty dict not made
   yet. MergeEmpty: DICT_MERGE of 'update' into 'd' (a dict, or such
   pending keywords) at compile time, 1 when 'update' is an empty exact
   dict (tested at run time), so 'd' stays as it is; 0 for the real merge;
   -1 on an error. */
EXTERNFN vinfo_t *
PsycoDict_PendingEmpty(void);
EXTERNFN int
PsycoDict_MergeEmpty(PsycoObject *po, vinfo_t *d, vinfo_t *update);

/* The exact-str key probe (pdictobject.c), for pycompiler.c's fused get
   then store: StrKey says whether the probe serves d[k] at compile time;
   'record' makes a get record the slot it finds, 'fused' makes a store
   reuse it; StrForget clears it. */
EXTERNFN bool
PsycoDict_StrKey(vinfo_t *mp, vinfo_t *key);
/* For dict_str_fusion, before the get (which 1) or the store (2) of a
   fused pair, or with d NULL before any other instruction it sees: a get
   from a table dict records the entry it finds, which the store reuses
   while the table is unchanged; false on an error */
EXTERNFN bool
PsycoDict_TableFusing(PsycoObject *po, vinfo_t *d, int which);
EXTERNFN vinfo_t *
PsycoDict_StrGetItem(PsycoObject *po, vinfo_t *mp, vinfo_t *key, bool record);
EXTERNFN vinfo_t *
PsycoDict_StrGet(PsycoObject *po, vinfo_t *mp, vinfo_t *key, vinfo_t *dflt,
                 bool record);
EXTERNFN bool
PsycoDict_StrSetItem(PsycoObject *po, vinfo_t *mp, vinfo_t *key,
                     vinfo_t *value, bool fused);
EXTERNFN bool
PsycoDict_StrForget(PsycoObject *po);

#if LE_HAS_PYDICT_NEWPRESIZED
EXTERNFN vinfo_t *
_PsycoDict_NewPresized(PsycoObject *po, long minused);
#else
#define _PsycoDict_NewPresized(po, minused) PsycoDict_New(po)
#endif

#endif /* _PSY_LISTOBJECT_H */
