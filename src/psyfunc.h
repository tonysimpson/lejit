/***************************************************************/
/***             Compiling calls to Python functions           ***/
/***************************************************************/

#ifndef _PSYFUNC_H
#define _PSYFUNC_H

#include "psyco.h"
#include <compile.h> /* for PyCodeObject */

/* Encode a call to the given Python function, compiling it as needed. */
EXTERNFN vinfo_t *psyco_call_pyfunc(CompilerState *state, PyCodeObject *co,
                                    vinfo_t *vglobals, vinfo_t *vdefaults,
                                    vinfo_t *arg_tuple, int recursion);

/* for pycompiler.c */
EXTERNFN vinfo_t *psyco_save_inline_state(CompilerState *state);
EXTERNFN CompilerState *psyco_restore_inline_state(CompilerState *state,
                                              vinfo_array_t **a);

#endif /* _PSYFUNC_H */
