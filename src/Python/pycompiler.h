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
    extern KnownSource psyco_sk##name;                                        \
    static inline Value *Value_##name(void)                                   \
    {                                                                         \
        sk_incref(&psyco_sk##name);                                           \
        return Value_New(CompileTime_NewSk(&psyco_sk##name));                 \
    }

DEF_CONSTANT(Zero)           /* known value 0 */
DEF_CONSTANT(One)            /* known value 1 */
DEF_CONSTANT(None)           /* known value 'Py_None'  */
DEF_CONSTANT(False)          /* known value 'Py_False' */
DEF_CONSTANT(True)           /* known value 'Py_True'  */
DEF_CONSTANT(NotImplemented) /* 'Py_NotImplemented' */

/* the macro defines Value_None(), Value_Zero(),
   Value_One() and Value_NotImplemented(). */

#undef DEF_CONSTANT

/*****************************************************************/
/***   Exceptions of the path being compiled                 ***/

/*****
 * An exception here is how the path being compiled leaves normal flow, held
 * in the fields 'exc' and 'val' of CompilerFrame. For a Python exception the
 * compiler raised, 'exc' is its class, known at compile time, and 'val' the
 * virtual exception object.
 *
 * Otherwise 'exc' is a virtual value of one of the sources below, which are
 * never computed:
 * - ERtPython: an exception set at run time, in the thread;
 * - EReturn: a return, 'val' the value returned;
 * - EInline: a request to inline a function;
 * - a promotion's (Exception_Promote).
 */
extern VirtualSource ERtPython; /* Exception raised by Python */
extern VirtualSource EReturn;   /* 'return' statement */
extern VirtualSource EInline;   /* inline a frame inside a parent frame */

/* whether an exception is set */
static inline bool
Exception_Occurred(CompilerState *state)
{
    return state->frame.exc != NULL;
}

/* Writes the exceptions caught that are waiting to be handled, before a
   call that could see them. Returns false on error. */
bool psyco_write_exc_info(CompilerState *state);

void Exception_Clear(CompilerState *state);
/* raises anything (taking the references) */
static inline void
Exception_Raise(CompilerState *state, Value *exc, Value *val)
{
    if (Exception_Occurred(state)) {
        Exception_Clear(state);
    }
    state->frame.exc = exc;
    state->frame.val = val;
}

/* for Python exceptions detected at compile-time */
void Exception_SetString(CompilerState *state, PyObject *e, const char *text);
void Exception_SetFormat(CompilerState *state, PyObject *e, const char *fmt,
                         ...);
/* consumes a reference on 'v': */
void Exception_SetObject(CompilerState *state, PyObject *e, PyObject *v);
/* raises an exception of class 'e' made with 'args', a tuple (taking the
   reference) */
void Exception_SetArgs(CompilerState *state, PyObject *e, Value *args);
/* raises the AttributeError of 'obj' having no attribute 'name' */
void Exception_SetAttributeError(CompilerState *state, Value *obj,
                                 Value *name);

/* checking for the Python class of an exception */
Value *PsycoErr_ExceptionMatches(CompilerState *state, PyObject *e);

static inline bool
Exception_Is(CompilerState *state, VirtualSource *sv)
{
    return state->frame.exc->source == VirtualTime_New(sv);
}
static inline bool
Exception_IsPython(CompilerState *state)
{
    Source src = state->frame.exc->source;
    if (is_virtualtime(src)) {
        return !(src == VirtualTime_New(&EReturn) ||
                 psyco_vsource_is_promotion(src));
    }
    else {
        return true;
    }
}

/* fetch a Python exception set at compile-time (that is, now) and turn into
   an exception raised in the code being compiled (typically to be raised
   at run-time). */
void psyco_virtualize_exception(CompilerState *state);

/*****************************************************************/
/***   Promotion                                               ***/

/* Raises a request to "promote 'value' from run-time to
   compile-time". If 'promotion->fs' is not NULL, only promote if the
   run-time value turns out to be in the given set.
*/
void Exception_Promote(CompilerState *state, Value *value,
                       Promotion *promotion);

/* A powerful function: it appears to return the value of the
   variable 'value', even if it is a run-time variable. Implemented
   by raising a EPromotion exception if needed. Returns -1 in
   this case; use Exception_Occurred() to know if it is really
   an exception or a plain normal -1. */
static inline long
psyco_atcompiletime(CompilerState *state, Value *value)
{
    if (!Value_Compute(value, state)) {
        return -1;
    }
    if (is_runtime(value->source)) {
        Exception_Promote(state, value, &psyco_nonfixed_promotion);
        return -1;
    }
    else {
        KnownSource *sk = CompileTime_Get(value->source);
        sk->refcount1_flags |= SkFlagFixed;
        return sk->value;
    }
}
/* the same if the value to promote is itself a PyObject* which can be
   used as key in the look-up dictionary */
static inline PyObject *
psyco_pyobj_atcompiletime(CompilerState *state, Value *value)
{
    if (!Value_Compute(value, state)) {
        return NULL;
    }
    if (is_runtime(value->source)) {
        Exception_Promote(state, value, &psyco_nonfixed_pyobj_promotion);
        return NULL;
    }
    else {
        KnownSource *sk = CompileTime_Get(value->source);
        sk->refcount1_flags |= SkFlagFixed;
        return (PyObject *)sk->value;
    }
}
/* the same again, detecting megamorphic sites: if many different run-time
   values keep showing up, return 0.  If successfully promoted, return 1.
   In case of exception, return -1. */
/*int psyco_atcompiletime_mega(CompilerState* state, Value *value,
                                        long *out);*/
int psyco_pyobj_atcompiletime_mega(CompilerState *state, Value *value,
                                   PyObject **out);

/* lazy comparison. Returns true if 'value' is non-NULL, compile-time, and has
   the 'expected' value, and false otherwise. */
static inline bool
psyco_knowntobe(Value *value, long expected)
{
    return value != NULL && is_compiletime(value->source) &&
           CompileTime_Get(value->source)->value == expected;
}

/* like psyco_knowntobe but tests for NULL */
static inline bool
psyco_known_NULL(Value *value)
{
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

extern PyObject *Psyco_Meta_Dict; /* key is a PyLong holding the
                                        address of the C function, value is
                                        a PyLong holding the address
                                        of the corresponding Psyco function. */
void Psyco_DefineMeta(void *c_function, void *psyco_function);
static inline void *
Psyco_Lookup(void *c_function)
{
    PyObject *value;
    PyObject *key = PyLong_FromLong((long)c_function);
    if (key == NULL) {
        OUT_OF_MEMORY();
    }
    value = PyDict_GetItem(Psyco_Meta_Dict, key);
    Py_DECREF(key);
    if (value != NULL) {
        return (void *)PyLong_AS_LONG(value);
    }
    else {
        return NULL;
    }
}

/*** To map the content of a Python module to meta-implementations. ***/
/* Returns the module object (refcount *incremented*) or NULL if
   not found. It also prints some infos in verbose mode. */
PyObject *Psyco_DefineMetaModule(char *modulename);
/* Returns an object from a module (refcount *incremented*) or NULL
   if not found. In verbose mode, 'not found' errors are printed. */
PyObject *Psyco_GetModuleObject(PyObject *module, char *name,
                                PyTypeObject *expected_type);
/* Maps a built-in function object from a module to a meta-implementation.
   Returns a pointer to the C function itself. A call of it known while
   compiling is made by the meta version, which takes the arguments as the
   C function does, after the state: for METH_O
     Value *meta(CompilerState *state, Value *self, Value *argument)
   and for METH_FASTCALL
     Value *meta(CompilerState *state, Value *self, Value **args, int count)
   It gives NULL with no exception set for the call to be made as any other
   (arguments it doesn't take). */
PyCFunction Psyco_DefineModuleFn(PyObject *module, char *meth_name,
                                 int meth_flags, void *meta_fn);
/* Same as above, but also alternatively accepts a callable type object
   and maps it to meta_type_new. Returns NULL in this case. */
PyCFunction Psyco_DefineModuleC(PyObject *module, char *meth_name,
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
#define Psyco_META1(state, c_function, flags, arguments, a1)                  \
    Psyco_Meta1x(state, c_function, flags, arguments, (long)(a1))
#define Psyco_META2(state, c_function, flags, arguments, a1, a2)              \
    Psyco_Meta2x(state, c_function, flags, arguments, (long)(a1), (long)(a2))
#define Psyco_META3(state, c_function, flags, arguments, a1, a2, a3)          \
    Psyco_Meta3x(state, c_function, flags, arguments, (long)(a1), (long)(a2), \
                 (long)(a3))

#define Psyco_flag_META1 (Condition) Psyco_META1
#define Psyco_flag_META2 (Condition) Psyco_META2
#define Psyco_flag_META3 (Condition) Psyco_META3

Value *Psyco_Meta1x(CompilerState *state, void *c_function, int flags,
                    const char *arguments, long a1);
Value *Psyco_Meta2x(CompilerState *state, void *c_function, int flags,
                    const char *arguments, long a1, long a2);
Value *Psyco_Meta3x(CompilerState *state, void *c_function, int flags,
                    const char *arguments, long a1, long a2, long a3);

/*****************************************************************/
/***   CompilerFrame                                           ***/

/* the frame of a CompilerState */
void CompilerFrame_Build(CompilerState *state, PyObject *merge_points);
static inline void
CompilerFrame_Release(CompilerFrame *frame)
{
    Value_XDecref(frame->val, NULL);
    Value_XDecref(frame->exc, NULL);
    Py_XDECREF(frame->changing_globals);
}
static inline void
CompilerFrame_Duplicate(CompilerFrame *target, CompilerFrame *source)
{
    memcpy(target, source, sizeof(CompilerFrame));
    target->exc = NULL;
    target->val = NULL;
    Py_XINCREF(target->changing_globals);
}

/* the frame of a CompilerSnapshot, which is only partly allocated */
#define SNAPSHOT_SIZE offsetof(CompilerFrame, stack_base)
static inline void
copy_snapshot_fields(CompilerFrame *target, CompilerFrame *source)
{
    memcpy(target, source, SNAPSHOT_SIZE);
}
static inline CompilerFrame *
CompilerFrame_NewSnapshot(CompilerFrame *original)
{
    CompilerFrame *frame = (CompilerFrame *)PyMem_MALLOC(SNAPSHOT_SIZE);
    if (frame == NULL) {
        OUT_OF_MEMORY();
    }
    copy_snapshot_fields(frame, original);
    return frame;
}
static inline void
CompilerFrame_DeleteSnapshot(CompilerFrame *frame)
{
    PyMem_FREE(frame);
}

/* How many direct call sites are made (pycompiler.c:direct_call_site),
   for the tests */
Py_ssize_t direct_call_site_count(void);

#endif /* _PYCOMPILER_H */
