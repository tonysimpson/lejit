/***************************************************************/
/*** Generic support code for Python-specific code generation  ***/
/***************************************************************/

#ifndef _PYCODEGEN_H
#define _PYCODEGEN_H

#include "vcompiler.h"
#include <ipyencoding.h>

/* emit Py_INCREF(v) */
static inline bool
psyco_incref_v(CompilerState *state, Value *v)
{
    if (!Value_Compute(v, state)) {
        return false;
    }
    psyco_incref_nv(state, v);
    return true;
}

/* emit Py_DECREF(v) */
static inline void
psyco_decref_v(CompilerState *state, Value *v)
{
    switch (gettime(v->source)) {
    case RunTime:
        psyco_decref_rt(state, v);
        break;

    case CompileTime:
        psyco_decref_c(state, (PyObject *)CompileTime_Get(v->source)->value);
        break;
    }
}

/* can eat a reference if we had one in the first place, and
   if no one else will require it (i.e. there is only one reference
   left to 'value') */
static inline bool
eat_reference(Value *value)
{
    if (has_rtref(value->source) && value->refcount == 1) {
        value->source = remove_rtref(value->source);
        return true;
    }
    else {
        return false;
    }
}

/* force a reference to be consumed */
static inline void
consume_reference(CompilerState *state, Value *value)
{
    if (!eat_reference(value)) {
        psyco_incref_v(state, value);
    }
}

/* make sure we have a reference on 'value' */
static inline void
need_reference(CompilerState *state, Value *value)
{
    if ((value->source & (TimeMask | RunTime_NoRef)) ==
        (RunTime | RunTime_NoRef)) {
        value->source = add_rtref(value->source);
        psyco_incref_rt(state, value);
    }
}

#endif /* _PYCODEGEN_H */
