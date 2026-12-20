/***************************************************************/
/***             Compiling calls to Python functions           ***/
/***************************************************************/

#ifndef _PSYFUNC_H
#define _PSYFUNC_H

#include "psyco.h"
#include <compile.h> /* for PyCodeObject */

/* Encode a call to the given Python function, compiling it as needed. */
EXTERNFN Value *psyco_call_pyfunc(CompilerState *state, PyCodeObject *co,
                                    Value *vglobals, Value *vdefaults,
                                    Value *arg_tuple, int recursion);

/* for pycompiler.c */
EXTERNFN Value *psyco_save_inline_state(CompilerState *state);
EXTERNFN CompilerState *psyco_restore_inline_state(CompilerState *state,
                                              ValueArray **a);

#endif /* _PSYFUNC_H */
