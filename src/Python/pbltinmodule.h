/***************************************************************/
/***               interface to bltinmodule.c                  ***/
/***************************************************************/

#ifndef _PSY_BLTINMODULE_H
#define _PSY_BLTINMODULE_H

#include "../Objects/pobject.h"

/* Objects/abstract.c:PyObject_IsInstance's meta (by hand, in
   pbltinmodule.c): 0 or 1, the answer at compile time where it is known,
   else the real call's; NULL on error */
EXTERNFN vinfo_t *
PsycoObject_IsInstance(PsycoObject *po, vinfo_t *inst, vinfo_t *cls);

/* dir(obj) of a virtual or compact instance, compiled so that it stays a
   block (its class's __dir__, or object.__dir__ from its attribute names);
   NULL with no exception where it isn't one, or dir's is to do it */
EXTERNFN vinfo_t *
PsycoBuiltin_DirOf(PsycoObject *po, vinfo_t *obj);
#if LE_HAS_SUM_COMPENSATED
/* sum() where it compensates float sums, as builtin_sum_impl's phases
   (GENEXPR_SUM...): its start (pbltinmodule.c), one item's step (*phase,
   *acc and *comp replaced; false on error, leaving them) and its result (a
   new reference) */
EXTERNFN bool
psyco_sum_step(PsycoObject *po, int *phase, vinfo_t **acc, vinfo_t **comp,
               vinfo_t *item);
EXTERNFN vinfo_t *
psyco_sum_result(PsycoObject *po, int phase, vinfo_t *acc, vinfo_t *comp);
#else
/* one item of a sum() where float sums aren't compensated: acc + item as
   builtin_sum_impl gives it, a new reference */
EXTERNFN vinfo_t *
psyco_sum_add(PsycoObject *po, vinfo_t *acc, vinfo_t *item);
#endif

/* min() and max() fused with a generator (GENEXPR_MIN...): the step of
   'item', as min_max's loop takes it: its key called with it ('key', or
   NULL for none), then the first item kept ('seen' false), or the key
   compared with the best's (*bestkey, or *best without a key) and the
   best and its key replaced where it is better, '*drop' what isn't kept,
   for the caller to drop after the item. false on error. */
EXTERNFN bool
psyco_minmax_step(PsycoObject *po, int op, vinfo_t *key, bool seen,
                  vinfo_t **best, vinfo_t **bestkey, vinfo_t *item,
                  vinfo_t **drop);

/* the pending generator 'vgen', only the call holding it, run fused into
   the container 'acc' it adds to, as list.extend, set.update and
   dict.update add what they iterate (GENEXPR_LIST, GENEXPR_SET or
   GENEXPR_DICT): None, or NULL on error */
EXTERNFN vinfo_t *
psyco_genexpr_into(PsycoObject *po, vinfo_t *vgen, int mode, vinfo_t *acc);

#if LE_HAS_AUDIT_HOOKS
/* 1 where PySys_Audit would call a hook for 'event', else 0, without
   calling it */
EXTERNFN int
le_audit_hooked(const char *event);
#endif

#endif /* _PSY_BLTINMODULE_H */
