/***************************************************************/
/***             Psyco equivalent of object.h                  ***/
/***************************************************************/

#ifndef _PSY_OBJECT_H
#define _PSY_OBJECT_H

#include "../Python/pycompiler.h"

/*#define OB_REFCOUNT         never directly manipulated*/
#define OB_type DEF_FIELD(PyObject, PyTypeObject *, ob_type, NO_PREV_FIELD)
#define FIX_size NONNEG_FIELD(PyVarObject, Py_ssize_t, ob_size, OB_type)
#define VAR_size FMUT(FIX_size)
#define FIX_signed_size DEF_FIELD(PyVarObject, Py_ssize_t, ob_size, OB_type)
#define VAR_signed_size FMUT(FIX_signed_size)

#define iOB_TYPE FIELD_INDEX(OB_type)
#define iFIX_SIZE FIELD_INDEX(FIX_size)
#define iVAR_SIZE FIELD_INDEX(VAR_size)

/* common type checkers, rewritten because in Psyco we manipulate type
   objects directly and Python's usual macros insist on taking a regular
   PyObject* whose type is checked. */
#define PyType_TypeCheck(tp1, tp)                                             \
    ((tp1) == (tp) || PyType_IsSubtype((tp1), (tp)))

#define PsycoSequence_Check(tp)                                               \
    ((tp)->tp_as_sequence && (tp)->tp_as_sequence->sq_item != NULL)

/* Return the type of an object, or NULL in case of exception (typically
   a promotion exception). */
PyTypeObject *Psyco_NeedType(CompilerState *state, Value *value);

static inline PyTypeObject *
Psyco_FastType(Value *value)
{
    /* fast version.  Only call this when you know the type has
       already been loaded by a previous Psyco_NeedType() */
    Value *vtp = Value_GetItem(value, iOB_TYPE);
    if (vtp == NULL) {
        PyObject *o = (PyObject *)CompileTime_Get(value->source)->value;
        return o->ob_type;
    }
    else {
        return (PyTypeObject *)CompileTime_Get(vtp->source)->value;
    }
}

/* Is the given object is of the given type (or a subtype of it) ?
   Returns -1 in case of error or if promotion is requested. */
static inline int
Psyco_VerifyType(CompilerState *state, Value *value, PyTypeObject *tp)
{
    PyTypeObject *vtp = Psyco_NeedType(state, value);
    if (vtp == NULL) {
        return -1;
    }
    return PyType_TypeCheck(vtp, tp);
}
/* Return the type that the object is known to be of, or NULL if unknown.
   Never fails. */
PyTypeObject *Psyco_KnownType(Value *value);

/* A class written in Python can be given new methods after we have compiled
   code that uses it, so compiled code can't rely on the ones it has now */
static inline bool
Psyco_TypeCanChange(PyTypeObject *tp)
{
    return !PyType_HasFeature(tp, Py_TPFLAGS_IMMUTABLETYPE);
}

/* Use this to assert the type of an object. Do not use unless you are
   sure about it! (e.g. don't use this for integer-computing functions
   if they might return a long in case of overflow) */
static inline void
Psyco_AssertType(CompilerState *state, Value *value, PyTypeObject *tp)
{
    psyco_assert_field(state, value, OB_type, (long)tp);
}

/* Same as integer_non_null() but assumes we are testing a PyObject* pointer,
   so that only compile-time NULLs or run-time pointers from which we have
   not read anything yet can be NULL. Virtual-time pointers are assumed never
   to be NULL. */
static inline Condition
object_non_null(CompilerState *state, Value *v)
{
    if (is_virtualtime(v->source) || v->array != NullArray) {
        return CC_ALWAYS_TRUE;
    }
    else {
        return integer_non_null(state, v);
    }
}

/* 'result' is a C call's that gives an object, or NULL for a miss, with an
   error set or none. Gives the object on the path where it is one. On the
   others, each compiled when first taken, gives NULL: where an error is set
   with the pseudo-exception raised, where it missed with none, for the
   caller to raise its own. */
Value *Psyco_Found(CompilerState *state, Value *result);

/* The following functions are Psyco implementations of common functions
   of the standard interpreter. */
Value *PsycoObject_IsTrue(CompilerState *state, Value *v);
Value *PsycoObject_Repr(CompilerState *state, Value *v);

/* Note: DelAttr() is SetAttr() with 'v' set to NULL (and not some Value
   that would happend to contain zero). */
Value *PsycoObject_GetAttr(CompilerState *state, Value *o, Value *attr_name);
bool PsycoObject_SetAttr(CompilerState *state, Value *o, Value *attr_name,
                         Value *v);
Value *PsycoObject_GenericGetAttr(CompilerState *state, Value *obj,
                                  Value *vname);

Value *PsycoObject_RichCompare(CompilerState *state, Value *v, Value *w,
                               int op);
Value *PsycoObject_RichCompareBool(CompilerState *state, Value *v, Value *w,
                                   int op);

/* a quick way to specify the type of the object returned by an operation
   when it is known, without having to go into all the details of the
   operation itself (be careful, you must be *sure* of the return type): */

#define DEF_KNOWN_RET_TYPE_1(cname, op, flags, knowntype)                     \
    DEF_KNOWN_RET_TYPE_internal(cname, knowntype,                             \
                                (CompilerState *state, Value *v1),            \
                                (state, op, flags, "v", v1))
#define DEF_KNOWN_RET_TYPE_2(cname, op, flags, knowntype)                     \
    DEF_KNOWN_RET_TYPE_internal(cname, knowntype,                             \
                                (CompilerState *state, Value *v1, Value *v2), \
                                (state, op, flags, "vv", v1, v2))
#define DEF_KNOWN_RET_TYPE_3(cname, op, flags, knowntype)                     \
    DEF_KNOWN_RET_TYPE_internal(                                              \
        cname, knowntype,                                                     \
        (CompilerState *state, Value *v1, Value *v2, Value *v3),              \
        (state, op, flags, "vvv", v1, v2, v3))
#define DEF_KNOWN_RET_TYPE_4(cname, op, flags, knowntype)                     \
    DEF_KNOWN_RET_TYPE_internal(                                              \
        cname, knowntype,                                                     \
        (CompilerState *state, Value *v1, Value *v2, Value *v3, Value *v4),   \
        (state, op, flags, "vvvv", v1, v2, v3, v4))

#define DEF_KNOWN_RET_TYPE_internal(cname, knowntype, fargs, gargs)           \
    static Value *cname fargs                                                 \
    {                                                                         \
        Value *result = psyco_generic_call gargs;                             \
        if (result != NULL && !IS_NOTIMPLEMENTED(result)) {                   \
            Psyco_AssertType(state, result, knowntype);                       \
        }                                                                     \
        return result;                                                        \
    }

/* 'true' unless 'x' is exactly the special 'not implemented' value
   built by psyco_generic_call with CfPyErrNotImplemented */
#define IS_IMPLEMENTED(x) ((x) == NULL || !IS_NOTIMPLEMENTED(x))

/* is 'x' the special 'not implemented' value? */
#define IS_NOTIMPLEMENTED(x)                                                  \
    ((x)->source == CompileTime_NewSk(&psyco_skNotImplemented))

/* for dispatcher.c */
Value *Psyco_SafelyDeleteVar(CompilerState *state, Value *value);

#endif /* _PSY_OBJECT_H */
