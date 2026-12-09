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

#if LE_HAS_AUDIT_HOOKS
/* 1 where PySys_Audit would call a hook for 'event', else 0, without
   calling it */
EXTERNFN int
le_audit_hooked(const char *event);
#endif

#endif /* _PSY_BLTINMODULE_H */
