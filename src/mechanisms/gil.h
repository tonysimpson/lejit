#ifndef LE_MECHANISMS_GIL_H
#define LE_MECHANISMS_GIL_H
#include "../Python/pyruntime.h"
#include "../Objects/plistobject.h"
#include "../Objects/pobject.h"
/* The GIL released around a call of C code from compiled code and taken
   back after it, as Py_BEGIN_ALLOW_THREADS and Py_END_ALLOW_THREADS do,
   with the running thread's state compiled code loads itself
   (Python/pyruntime.c:le_gil_release, le_gil_take). Included after
   mechanisms/tstate.h.

   A callback of the C function may run Python, so the frame's pieces
   lists and virtual instances are made real and compact before the GIL
   is released, as codegen.c:generic_call does before a call that may run
   Python, since that allocates; po->pr.instances is cleared until
   le_gil_take_call, which checks them after the GIL is back. *held says
   whether any are compact. */

/* the GIL released: the thread state to take it back with, a new
   reference, or NULL */
static inline vinfo_t *
le_gil_release_call(PsycoObject *po, bool *held)
{
    void *release, *take;
    vinfo_t *vts;
    *held = false;
    if (po->pr.pieces && !PsycoList_ForcePieces(po, NULL))
        return NULL;
    if (po->pr.instances) {
        int r = PsycoInstance_MakeCompact(po, &po->vlocals);
        if (r < 0 || !PsycoCompact_OwnBorrowed(po, NULL))
            return NULL;
        *held = r > 0;
        po->pr.instances = 0;
    }
    vts = le_tstate_load(po);
    if (vts == NULL)
        return NULL;
    le_gil_calls(&release, &take);
    /* current_frame is set for it, which it copies for walks from
       other threads while the GIL is released */
    if (psyco_generic_call(po, release,
                           CfNoReturnValue | CfNoPython | CfNoBlock | CfWalks,
                           "v", vts) == NULL) {
        vinfo_decref(vts, po);
        return NULL;
    }
    return vts;
}

/* the GIL taken back by the thread state 'vts' (NULL on an error path,
   where only po->pr.instances is set back), and the instances checked */
static inline bool
le_gil_take_call(PsycoObject *po, vinfo_t *vts, bool held)
{
    void *release, *take;
    if (held)
        po->pr.instances = 1;
    if (vts == NULL)
        return true;
    le_gil_calls(&release, &take);
    return psyco_generic_call(po, take, CfNoReturnValue | CfNoPython, "v",
                              vts) != NULL &&
           (!held || PsycoInstance_AfterCall(po, NULL));
}
#endif /* LE_MECHANISMS_GIL_H */
