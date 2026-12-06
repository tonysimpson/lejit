/* What generators.h declares and no area has built yet: each aborts.
   An area deletes the ones it builds; this file goes with the last. */
#include "generators.h"

#define UNBUILT(name) \
    Py_FatalError("LeJIT: generators-rebuild: " name " not built yet")

/* compact form, stubs, the switch, the stack pool */

DEFINEFN vinfo_t *
psyco_gen_resume(PsycoObject *po, vinfo_t *vgen, vinfo_t *vsent, int how,
                 int *context)
{
    UNBUILT("psyco_gen_resume");
}
