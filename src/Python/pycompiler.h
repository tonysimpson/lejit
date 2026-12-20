/***************************************************************/
/***          Language-dependent part of the compiler          ***/
/***************************************************************/

#ifndef _PYCOMPILER_H
#define _PYCOMPILER_H

#include "../dispatcher.h"
#include "../processor.h"
#include "../vcompiler.h"
#include "pycheader.h"

/*#define MAX3(a,b,c)  ((a)>(b)?((a)>(c)?(a):(c)):(b)>(c)?(b):(c))*/

/*****************************************************************/
/***   Common constants                                        ***/

/* the following known values have the SkFlagFixed set */
#define DEF_CONSTANT(name)                                                    \
  EXTERNVAR source_known_t psyco_sk##name;                                     \
  PSY_INLINE Value *Value_##name(void) {                                  \
    sk_incref(&psyco_sk##name);                                                \
    return Value_New(CompileTime_NewSk(&psyco_sk##name));                      \
  }

DEF_CONSTANT(Zero)           /* known value 0 */
DEF_CONSTANT(One)            /* known value 1 */
DEF_CONSTANT(None)           /* known value 'Py_None'  */
DEF_CONSTANT(False)       /* known value 'Py_False' */
DEF_CONSTANT(True)        /* known value 'Py_True'  */
DEF_CONSTANT(NotImplemented) /* 'Py_NotImplemented' */

/* the macro defines Value_None(), Value_Zero(),
   Value_One() and Value_NotImplemented(). */

#undef DEF_CONSTANT

/*****************************************************************/
/***   Compile-time Pseudo exceptions                          ***/

/*****
 * A pseudo-exception is the compile-time equivalent of a Python exception.
 * They are encoded in the fields 'exc' and 'val' of CompilerFrame. For real
 * Python the translation is immediate: 'exc' describes the PyObject*
 * pointing to the Python exception class, and 'val' is the associated value.
 *
 * For the other pseudo-exceptions, like special events breaking the Python
 * main loop (returns, break, continue), 'exc' is a virtual value using
 * one of the following non-computable virtual sources.
 *
 * 'ERtPython' is particular: it is the virtual equivalent of "the exception
 * currently set at run-time". Use PycException_Fetch() to emit the actual
 * call to PyErr_Fetch().
 */
EXTERNVAR source_virtual_t ERtPython; /* Exception raised by Python */
EXTERNVAR source_virtual_t EReturn;   /* 'return' statement */
EXTERNVAR source_virtual_t EInline;   /* inline a frame inside a parent frame */

/* Check whether a pseudo-exception is currently set */
PSY_INLINE bool PycException_Occurred(CompilerState *state) {
  return state->frame.exc != NULL;
}

/* raise an arbitrary pseudo-exception (consumes the references) */
EXTERNFN void PycException_Clear(CompilerState *state);
PSY_INLINE void PycException_Raise(CompilerState *state, Value *exc,
                                   Value *val) {
  if (PycException_Occurred(state))
    PycException_Clear(state);
  state->frame.exc = exc;
  state->frame.val = val;
}

/* for Python exceptions detected at compile-time */
EXTERNFN void PycException_SetString(CompilerState *state, PyObject *e,
                                     const char *text);
EXTERNFN void PycException_SetFormat(CompilerState *state, PyObject *e,
                                     const char *fmt, ...);
/* consumes a reference on 'v': */
EXTERNFN void PycException_SetObject(CompilerState *state, PyObject *e, PyObject *v);
/* consumes a reference on 'v': */
EXTERNFN void PycException_SetValue(CompilerState *state, PyObject *e, Value *v);

/* checking for the Python class of an exception */
EXTERNFN Value *PycException_Matches(CompilerState *state, PyObject *e);

PSY_INLINE bool PycException_Is(CompilerState *state, source_virtual_t *sv) {
  return state->frame.exc->source == VirtualTime_New(sv);
}
PSY_INLINE bool PycException_IsPython(CompilerState *state) {
  Source src = state->frame.exc->source;
  if (is_virtualtime(src)) {
    return !(src == VirtualTime_New(&EReturn) ||
             psyco_vsource_is_promotion(src));
  } else
    return true;
}

/* fetch a Python exception set at compile-time (that is, now) and turn into
   a pseudo-exception (typically to be re-raised at run-time). */
EXTERNFN void psyco_virtualize_exception(CompilerState *state);

/*****************************************************************/
/***   Promotion                                               ***/

/* Raise a pseudo-exception meaning "promote 'value' from run-time to
   compile-time". If 'promotion->fs' is not NULL, only promote if the
   run-time value turns out to be in the given set.
*/
EXTERNFN void PycException_Promote(CompilerState *state, Value *value,
                                   c_promotion_t *promotion);

/* A powerful function: it appears to return the value of the
   variable 'value', even if it is a run-time variable. Implemented
   by raising a EPromotion exception if needed. Returns -1 in
   this case; use PycException_Occurred() to know if it is really
   an exception or a plain normal -1. */
PSY_INLINE long psyco_atcompiletime(CompilerState *state, Value *value) {
  if (!Value_Compute(value, state))
    return -1;
  if (is_runtime(value->source)) {
    PycException_Promote(state, value, &psyco_nonfixed_promotion);
    return -1;
  } else {
    source_known_t *sk = CompileTime_Get(value->source);
    sk->refcount1_flags |= SkFlagFixed;
    return sk->value;
  }
}
/* the same if the value to promote is itself a PyObject* which can be
   used as key in the look-up dictionary */
PSY_INLINE PyObject *psyco_pyobj_atcompiletime(CompilerState *state, Value *value) {
  if (!Value_Compute(value, state))
    return NULL;
  if (is_runtime(value->source)) {
    PycException_Promote(state, value, &psyco_nonfixed_pyobj_promotion);
    return NULL;
  } else {
    source_known_t *sk = CompileTime_Get(value->source);
    sk->refcount1_flags |= SkFlagFixed;
    return (PyObject *)sk->value;
  }
}
/* the same again, detecting megamorphic sites: if many different run-time
   values keep showing up, return 0.  If successfully promoted, return 1.
   In case of exception, return -1. */
/*EXTERNFN int psyco_atcompiletime_mega(CompilerState* state, Value *value,
                                        long *out);*/
EXTERNFN int psyco_pyobj_atcompiletime_mega(CompilerState *state, Value *value,
                                            PyObject **out);


/* lazy comparison. Returns true if 'value' is non-NULL, compile-time, and has the
   'expected' value, and false otherwise. */
PSY_INLINE bool psyco_knowntobe(Value *value, long expected) {
  return value != NULL && is_compiletime(value->source) &&
         CompileTime_Get(value->source)->value == expected;
}

/* like psyco_knowntobe but tests for NULL */
PSY_INLINE bool psyco_known_NULL(Value *value) {
  return value != NULL && is_compiletime(value->source) &&
         CompileTime_Get(value->source)->value == 0;
}

/*****************************************************************/
/***   Meta functions                                          ***/

/* Each C function of the Python interpreter might be associated to a
   "meta" function from Psyco with the same signature but 'Value*' for
   the arguments and return value. The idea is that when such a meta
   function exists, Psyco can invoke it at compile-time to do (a part of)
   what the Python interpreter would do at run-time only. The code of the
   meta function typically ressembles that of the original function enough
   that we might dream about a language in which we never have to write
   the two versions (where Psyco's version could be derived automatically
   from the standard version).
*/

EXTERNVAR PyObject *Psyco_Meta_Dict; /* key is a PyLong holding the
                                        address of the C function, value is
                                        a PyLong holding the address
                                        of the corresponding Psyco function. */
EXTERNFN void Psyco_DefineMeta(void *c_function, void *psyco_function);
PSY_INLINE void *Psyco_Lookup(void *c_function) {
  PyObject *value;
  PyObject *key = PyLong_FromLong((long)c_function);
  if (key == NULL)
    OUT_OF_MEMORY();
  value = PyDict_GetItem(Psyco_Meta_Dict, key);
  Py_DECREF(key);
  if (value != NULL)
    return (void *)PyLong_AS_LONG(value);
  else
    return NULL;
}

/*** To map the content of a Python module to meta-implementations. ***/
/* Returns the module object (refcount *incremented*) or NULL if
   not found. It also prints some infos in verbose mode. */
EXTERNFN PyObject *Psyco_DefineMetaModule(char *modulename);
/* Returns an object from a module (refcount *incremented*) or NULL
   if not found. In verbose mode, 'not found' errors are printed. */
EXTERNFN PyObject *Psyco_GetModuleObject(PyObject *module, char *name,
                                         PyTypeObject *expected_type);
/* Maps a built-in function object from a module to a meta-implementation.
   Returns a pointer to the C function itself. */
EXTERNFN PyCFunction Psyco_DefineModuleFn(PyObject *module, char *meth_name,
                                          int meth_flags, void *meta_fn);
/* Same as above, but also alternatively accepts a callable type object
   and maps it to meta_type_new. Returns NULL in this case. */
EXTERNFN PyCFunction Psyco_DefineModuleC(PyObject *module, char *meth_name,
                                         int meth_flags, void *meta_fn,
                                         void *meta_type_new);

/* the general-purpose calling routine: it looks for a meta implementation of
   'c_function' and call it if found; if not found, it encode a run-time call
   to 'c_function'. The 'flags' and 'arguments' are as in psyco_generic_call().
   The remaining arguments are given to the meta function or encoded in the
   run-time call; they should be compatible with the description given in
   'arguments'.
   This is a bit tricky, with one version of the macro per number of arguments,
   because the C processor is too limited and we want to avoid handling
   functions with '...' arguments all around
*/
#define Psyco_META1(state, c_function, flags, arguments, a1)                      \
  Psyco_Meta1x(state, c_function, flags, arguments, (long)(a1))
#define Psyco_META2(state, c_function, flags, arguments, a1, a2)                  \
  Psyco_Meta2x(state, c_function, flags, arguments, (long)(a1), (long)(a2))
#define Psyco_META3(state, c_function, flags, arguments, a1, a2, a3)              \
  Psyco_Meta3x(state, c_function, flags, arguments, (long)(a1), (long)(a2),       \
               (long)(a3))

#define Psyco_flag_META1 (condition_code_t) Psyco_META1
#define Psyco_flag_META2 (condition_code_t) Psyco_META2
#define Psyco_flag_META3 (condition_code_t) Psyco_META3

EXTERNFN Value *Psyco_Meta1x(CompilerState *state, void *c_function, int flags,
                               const char *arguments, long a1);
EXTERNFN Value *Psyco_Meta2x(CompilerState *state, void *c_function, int flags,
                               const char *arguments, long a1, long a2);
EXTERNFN Value *Psyco_Meta3x(CompilerState *state, void *c_function, int flags,
                               const char *arguments, long a1, long a2,
                               long a3);

/*****************************************************************/
/***   CompilerFrame                                           ***/

/* the frame of a CompilerState */
EXTERNFN void CompilerFrame_Build(CompilerState *state, PyObject *merge_points);
PSY_INLINE void CompilerFrame_Release(CompilerFrame *frame) {
  Value_XDecref(frame->val, NULL);
  Value_XDecref(frame->exc, NULL);
  Py_XDECREF(frame->changing_globals);
}
PSY_INLINE void CompilerFrame_Duplicate(CompilerFrame *target, CompilerFrame *source) {
  memcpy(target, source, sizeof(CompilerFrame));
  target->exc = NULL;
  target->val = NULL;
  Py_XINCREF(target->changing_globals);
}

/* the frame of a CompilerSnapshot, which is only partly allocated */
#define SNAPSHOT_SIZE offsetof(CompilerFrame, stack_base)
PSY_INLINE void copy_snapshot_fields(CompilerFrame *target, CompilerFrame *source) {
  memcpy(target, source, SNAPSHOT_SIZE);
}
PSY_INLINE CompilerFrame *CompilerFrame_NewSnapshot(CompilerFrame *original) {
  CompilerFrame *frame = (CompilerFrame *)PyMem_MALLOC(SNAPSHOT_SIZE);
  if (frame == NULL)
    OUT_OF_MEMORY();
  copy_snapshot_fields(frame, original);
  return frame;
}
PSY_INLINE void CompilerFrame_DeleteSnapshot(CompilerFrame *frame) { PyMem_FREE(frame); }

#endif /* _PYCOMPILER_H */
