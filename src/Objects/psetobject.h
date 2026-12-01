/***************************************************************/
/***            Psyco equivalent of setobject.h                ***/
/***************************************************************/

#ifndef _PSY_SETOBJECT_H
#define _PSY_SETOBJECT_H

#include "pobject.h"
#include "pabstract.h"

/* Compact sets (psetobject.c). PsycoSet_New: set(), compact where sets
   can be. PsycoSet_Add: set.add(v); false on an error. PsycoSet_Frozen:
   frozenset(v) of a compact set v, a compact frozenset, or NULL with no
   exception where v isn't one, or is empty, or (with one) on an error. */
EXTERNFN vinfo_t *
PsycoSet_New(PsycoObject *po);
EXTERNFN bool
PsycoSet_Add(PsycoObject *po, vinfo_t *set, vinfo_t *v);
EXTERNFN vinfo_t *
PsycoSet_Frozen(PsycoObject *po, vinfo_t *v);

#endif /* _PSY_SETOBJECT_H */
