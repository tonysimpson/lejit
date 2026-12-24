/***************************************************************/
/***     Processor- and language-dependent code producers      ***/
/***************************************************************/

#ifndef _IPYENCODING_H
#define _IPYENCODING_H

#include "../Objects/pobject.h"
#include "../dispatcher.h"
#include "../entrypoint.h"
#include "../processor.h"
#include "iencoding.h"

/* Reference counts work as in CPython's refcount.h: the count is 32 bits, and
   an immortal object's count never changes */

/* emit the equivalent of Py_INCREF() */
/* the PyObject* is stored in the register 'reg' */
#define INC_OB_REFCNT(reg)                                                    \
    do {                                                                      \
        NEED_CC_REG(reg);                                                     \
        INC_OB_REFCNT_internal(reg);                                          \
    } while (0)
/* same as above, preserving the condition */
#define INC_OB_REFCNT_CC(reg)                                                 \
    do {                                                                      \
        bool _save_ccreg = HAS_CCREG(state);                                  \
        if (_save_ccreg)                                                      \
            PUSH_CC();                                                        \
        INC_OB_REFCNT_internal(reg);                                          \
        if (_save_ccreg)                                                      \
            POP_CC();                                                         \
    } while (0)
#define INC_OB_REFCNT_internal(reg)                                           \
    do {                                                                      \
        CMP_I32_DA((int)_Py_IMMORTAL_INITIAL_REFCNT, reg);                    \
        BEGIN_SHORT_COND_JUMP(immortal, CC_uGE);                              \
        ADD_DA_I8(reg, 1);                                                    \
        END_SHORT_JUMP(immortal);                                             \
    } while (0)

/* Py_INCREF() for a compile-time-known 'pyobj' */
#define INC_KNOWN_OB_REFCNT(pyobj)                                            \
    do {                                                                      \
        if (!_Py_IsImmortal(pyobj)) {                                         \
            NEED_CC();                                                        \
            MOV_R_I(REG_TRANSIENT_1, pyobj);                                  \
            INC_OB_REFCNT_internal(REG_TRANSIENT_1);                          \
        }                                                                     \
    } while (0)

/* Py_DECREF() for a compile-time 'pyobj' assuming counter cannot reach zero */
#define DEC_KNOWN_OB_REFCNT_NZ(pyobj)                                         \
    do {                                                                      \
        if (!_Py_IsImmortal(pyobj)) {                                         \
            NEED_CC();                                                        \
            MOV_R_I(REG_TRANSIENT_1, pyobj);                                  \
            CMP_I8_DA(0, REG_TRANSIENT_1);                                    \
            BEGIN_SHORT_COND_JUMP(immortal, CC_S);                            \
            SUB_DA_I8(REG_TRANSIENT_1, 1);                                    \
            END_SHORT_JUMP(immortal);                                         \
        }                                                                     \
    } while (0)

/* emit the equivalent of Py_DECREF() */
#define DEC_OB_REFCNT(reg) (code = decref_dealloc_calling(code, state, reg))
MachineCode *decref_dealloc_calling(MachineCode *code, CompilerState *state,
                                    Register reg);

/***************************************************************/
/***   generic reference counting functions                  ***/

/* emit Py_INCREF(v) for run-time v */
static inline void
psyco_incref_rt(CompilerState *state, Value *v)
{
    Register reg;
    BEGIN_CODE
    RUNTIME_VALUE_IN_REG(v);
    reg = RUNTIME_REG(v);
    INC_OB_REFCNT(reg);
    END_CODE
}

/* emit Py_INCREF(v) for non-virtual v */
static inline void
psyco_incref_nv(CompilerState *state, Value *v)
{
    if (!is_compiletime(v->source)) {
        psyco_incref_rt(state, v);
    }
    else {
        BEGIN_CODE
        INC_KNOWN_OB_REFCNT((PyObject *)CompileTime_Get(v->source)->value);
        END_CODE
    }
}

/* emit Py_DECREF(v) for run-time v. Used by vcompiler.c when releasing a
   run-time Value holding a reference to a Python object. */
static inline void
psyco_decref_rt(CompilerState *state, Value *v)
{
    Register reg;
    BEGIN_CODE
    RUNTIME_VALUE_IN_REG(v);
    reg = RUNTIME_REG(v);
    DEC_OB_REFCNT(reg);
    END_CODE
}

/* emit Py_XDECREF(v) for run-time v */
static inline void
psyco_xdecref_rt(CompilerState *state, Value *v)
{
    Register reg;
    BEGIN_CODE
    RUNTIME_VALUE_IN_REG(v);
    reg = RUNTIME_REG(v);
    NEED_CC_REG(reg);
    TEST_R_R(reg, reg);
    BEGIN_SHORT_COND_JUMP(null, CC_E);
    DEC_OB_REFCNT(reg);
    END_SHORT_JUMP(null);
    END_CODE
}

/* emit Py_DECREF(o) for a compile-time o */
static inline void
psyco_decref_c(CompilerState *state, PyObject *o)
{
    BEGIN_CODE
    DEC_KNOWN_OB_REFCNT_NZ(o);
    END_CODE
}

/* to store a new reference to a Python object into a memory structure,
   use psyco_put_field() or psyco_put_field_array() to store the value
   proper and then one of the following two functions to adjust the
   reference counter: */

/* normal case */
void decref_create_new_ref(CompilerState *state, Value *w);

/* if 'w' is supposed to be freed soon, this function tries (if possible)
   to move an eventual Python reference owned by 'w' to the memory
   structure.  This avoids a Py_INCREF()/Py_DECREF() pair.
   Returns 'true' if the reference was successfully transfered;
   'false' does not mean failure. */
bool decref_create_new_lastref(CompilerState *state, Value *w);

/* psyco_processor_run() leaves the thread state here, relative to RBP */
#define TSTATE_OFFSET (-8)

/* Is something waiting for this thread, such as a signal handler? */
Condition eval_breaker_is_set(CompilerState *state);
/* whether the frame this code runs in has a frame object, which outlives
   it */
Condition frame_object_exists(CompilerState *state);
/* whether the thread's current frame is the frame at 'frame_position' in
   the stack */
Condition frame_is_current(CompilerState *state, int frame_position);
/* a call of compiled code that has returned no longer counts towards the
   recursion limit, as in eval_hook.c:leave_compiled_call */
void count_call_returned(CompilerState *state);
/* The first half of a direct call of 'function', whose code was 'co', done
   inline as cimpl_enter_direct would do it for a function with no free
   variables. Gives the compiled code to call, and the call counts. Gives
   0 if anything stops that, and then nothing is done. */
Value *enter_compiled_inline(CompilerState *state, PyFunctionObject *function,
                             PyCodeObject *co, EntryPoint *entry_point);
/* the thread's tstate->exc_info, which holds the exception being handled */
Value *thread_exc_info(CompilerState *state);
/* the thread state, which C functions called from compiled code would
   otherwise find through thread-local storage */
Value *thread_state(CompilerState *state);

/* Psyco meta-equivalent of PyErr_Occurred(). Not to be confused with
   Exception_Occurred(), which tells whether a Psyco-level exception
   is currently set. */
Condition PsycoErr_Occurred(CompilerState *state);

void function_return(CompilerState *state, Source retval, long retpos);

#endif /* _IPYENCODING_H */
