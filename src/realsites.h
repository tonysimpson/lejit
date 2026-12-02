/* Where values become real (LEJIT_DEV_REALSITES=1 builds): each place a
   virtual or compact value is made a real object, counted each time it
   runs, for lejit._core._realsites(). A site in compiled code counts each
   run of the code it emits there, which for a compact value includes runs
   that find the block already made real by C code; C code counts only the
   blocks it makes real itself. */
#ifndef _REALSITES_H
#define _REALSITES_H

#include "psyco.h"

#if LE_REALSITES
/* the C function compiled code is about to call, while its arguments are
   made real (codegen.c:generic_call), else NULL */
EXTERNVAR void *psyco_realsite_c_function;

/* vcompiler.c:psyco_compute_virtual: makes virtual 'vi' real, counting
   the site in the code it emits */
EXTERNFN bool
psyco_realsite_compute(PsycoObject *po, vinfo_t *vi);

/* made real at run time by C code (compact.c:le_compact_real, a frame's
   map, vcompiler.c:direct_xobj_vinfo): 'form' is "compact" or "virtual",
   'linked' set where it was reached from another block being made real */
EXTERNFN void
le_realsite_runtime(PyObject *made, const char *form, int linked);

/* compact.c:le_compact_real called by compiled code, whose site counted
   it: set for one call */
EXTERNVAR int le_realsite_quiet;
EXTERNFN PyObject *
le_compact_real_compiled(void *c);

/* lejit._core._realsites() */
EXTERNFN PyObject *
le_realsites(PyObject *self, PyObject *unused);
#endif

#endif /* _REALSITES_H */
