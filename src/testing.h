/***************************************************************/
/***          lejit._core's private functions for tests        ***/
/***************************************************************/

#ifndef _TESTING_H
#define _TESTING_H

#include "psyco.h"

/* the module's methods for tests and measurements (lejit.c) */
EXTERNVAR PyMethodDef le_testing_methods[];

/* tests/jit's count of the object allocator's allocations, called through
   ctypes */
LE_EXPORTED void
le_allocs_begin(void);
LE_EXPORTED long
le_allocs_end(void);
LE_EXPORTED long
le_allocs_asked(void);
LE_EXPORTED long
le_blocks_kept_count(void);
/* an iterator whose type never went through PyType_Ready */
LE_EXPORTED PyObject *
le_unreadied_iter(long n, int typed);

#endif /* _TESTING_H */
