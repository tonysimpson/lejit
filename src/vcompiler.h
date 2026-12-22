/***************************************************************/
/***           Structures used by the compiler part            ***/
/***************************************************************/

#ifndef _VCOMPILER_H
#define _VCOMPILER_H

#include "Python/pycheader.h"
#include "blockalloc.h"
#include "psyco.h"
#include <iencoding.h>

/*****************************************************************/
/***   Definition of the "sources" of Value structures       ***/

/* A "source" defines the stage of the variable (run-time,
   compile-time or virtual-time), and gives information about
   the value of the variable */
typedef long Source; /* Implemented as a bitfield 32-bit integer. */

/* the next typedefs are for documentation purposes only, as the C compiler
   will not make any difference between them all */
typedef long RunTimeSource;
typedef long CompileTimeSource;
typedef long VirtualTimeSource;

#define RunTime 0
#define CompileTime 1 /* a.k.a. "Known value" */
#define VirtualTime 2
#define TimeMask (CompileTime | VirtualTime)

static inline bool
is_runtime(Source s)
{
    return (s & TimeMask) == RunTime;
}
static inline bool
is_compiletime(Source s)
{
    return (s & CompileTime) != 0;
}
static inline bool
is_virtualtime(Source s)
{
    return (s & VirtualTime) != 0;
}
static inline long
gettime(Source s)
{
    return s & TimeMask;
}
#define CHKTIME(src, time) extra_assert(gettime(src) == (time))

/************************ Run-time sources *******************************
 *
 * If the last two bits of 'source' are 'RunTime', we have a run-time value.
 * The rest of 'source' encodes both the position of the value in the stack
 * (or StackNone) and the register holding this value (or REG_NONE).
 *
 **/

#if REG_TOTAL > 255
#error "fix the masks below"
#endif

/* flags */
#define RunTime_StackMask 0x0000000001FFFFFC
#define RunTime_StackMax RunTime_StackMask
#define RunTime_StackNone 0x0000000000000000
#define RunTime_RegMask 0xFFFFFFFFF0000000
#define RunTime_NoRef 0x0000000008000000
#define RunTime_NonNeg 0x0000000004000000
#define RunTime_Megamorphic 0x0000000002000000
#define RunTime_FlagsMask RunTime_NoRef

/* construction */
static inline RunTimeSource
RunTime_New1(int stack_position,
#if REG_TOTAL > 0
             Register reg,
#endif
             bool ref, bool nonneg)
{
    long result = RunTime + stack_position;
#if REG_TOTAL > 0
    result += (long)reg << 28;
#endif
    if (!ref) {
        result += RunTime_NoRef;
    }
    if (nonneg) {
        result += RunTime_NonNeg;
    }
    return (RunTimeSource)result;
}
#if REG_TOTAL > 0
#define RunTime_NewStack(stackpos, ref, nonneg)                               \
    RunTime_New1(stackpos, REG_NONE, ref, nonneg)
#define RunTime_New(reg, ref, nonneg)                                         \
    RunTime_New1(RunTime_StackNone, reg, ref, nonneg)
#else
#define RunTime_NewStack RunTime_New1
#endif

/* field inspection */
static inline bool
has_rtref(Source s)
{
    return (s & (TimeMask | RunTime_NoRef)) == RunTime;
}
#if REG_TOTAL > 0
static inline Register
getreg(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return (Register)(s >> 28);
}
#endif
static inline bool
is_reg_none(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s < 0;
}
static inline long
getstack(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s & RunTime_StackMask;
}
static inline bool
is_runtime_with_reg(Source s)
{
    return (s & (TimeMask | (1 << 31))) == 0;
}
static inline bool
is_rtnonneg(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s & RunTime_NonNeg;
}

/* mutation */
static inline RunTimeSource
remove_rtref(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s | RunTime_NoRef;
}
static inline RunTimeSource
add_rtref(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s & ~RunTime_NoRef;
}
#if REG_TOTAL > 0
static inline RunTimeSource
set_rtreg_to(RunTimeSource s, Register newreg)
{
    CHKTIME(s, RunTime);
    return (s & ~RunTime_RegMask) | ((long)newreg << 28);
}
static inline RunTimeSource
set_rtreg_to_none(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s | ((long)REG_NONE << 28);
}
#endif
static inline RunTimeSource
set_rtstack_to(RunTimeSource s, int stack)
{
    CHKTIME(s, RunTime);
    extra_assert(getstack(s) == RunTime_StackNone);
    return s | stack;
}
static inline RunTimeSource
set_rtstack_to_none(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s & ~RunTime_StackMask;
}
static inline RunTimeSource
set_rtnonneg(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s | RunTime_NonNeg;
}

/************************ Compile-time sources *******************************
 *
 * if the last two bits of 'source' are 'CompileTime',
 * the rest of 'source' points to a 'KnownSource' structure:
 *
 **/
typedef struct {
    long refcount1_flags; /* flags and reference counter */
    long value;           /* compile-time known value */
} KnownSource;

/* flags for KnownSource::refcount1_flags: */

/* flag added when producing code that relies
   essentially on this value to be constant */
#define SkFlagFixed 0x01

/* value is a PyObject* and holds a reference */
#define SkFlagPyObj 0x02

/* value is a class that was freed (dispatcher.c:class_freed): another
   object may now have its address */
#define SkFlagFreed 0x04

/* first unused flag */
#define SkFlagEnd 0x08
#define SkFlagMask (SkFlagEnd - 1)

/* refcounting */
void sk_release(KnownSource *sk);
static inline void
sk_incref(KnownSource *sk)
{
    sk->refcount1_flags += SkFlagEnd;
}
static inline void
sk_decref(KnownSource *sk)
{
    if ((sk->refcount1_flags -= SkFlagEnd) < 0) {
        sk_release(sk);
    }
}

/* construction */
BLOCKALLOC_INTERFACE(sk, KnownSource)

static inline KnownSource *
sk_new(long v, long flags)
{
    KnownSource *sk = psyco_llalloc_sk();
    sk->refcount1_flags = flags;
    sk->value = v;
    return sk;
}
static inline void
sk_delete(KnownSource *sk)
{
    psyco_llfree_sk(sk);
}

/* Compile-time sources */
/* construction */
static inline CompileTimeSource
CompileTime_NewSk(KnownSource *newsource)
{
    extra_assert((((long)newsource) & TimeMask) == 0);
    return (CompileTimeSource)(((char *)newsource) + CompileTime);
}
static inline CompileTimeSource
CompileTime_New(long value)
{
    return CompileTime_NewSk(sk_new(value, 0));
}

/* inspection */
static inline KnownSource *
CompileTime_Get(CompileTimeSource s)
{
    CHKTIME(s, CompileTime);
    return (KnownSource *)(((char *)s) - CompileTime);
}
static inline CompileTimeSource
set_ct_value(CompileTimeSource s, long v)
{
    KnownSource *sk = CompileTime_Get(s);
    extra_assert((sk->refcount1_flags & SkFlagPyObj) == 0);
    if (sk->refcount1_flags < SkFlagEnd) {
        sk->value = v; /* reuse object when only one reference */
        return s;
    }
    else {
        sk_decref(sk);
        return CompileTime_NewSk(sk_new(v, sk->refcount1_flags & SkFlagMask));
    }
}

/************************ Virtual-time sources *******************************
 *
 * if the last two bits of 'source' are VIRTUAL_TIME,
 * the rest of 'source' points to a 'VirtualSource' structure (in psyco.h).
 * Description of the fields of VirtualSource:
 *
 *  compute_func compute_fn;
 *     the function to be called to move the Value out of virtual-time.
 *
 *  direct_compute_func direct_compute_fn
 *     a non-meta function that computes the PyObject* out of raw data.
 *     'compute_fn' is the meta version of 'direct_compute_fn'.
 *
 *  long pyobject_mask
 *     a bitfield, one bit per item in the Value's array: the bit is set
 *     to 1 if the array item represents a PyObject (and hence needs to be
 *     forced to have a reference if the virtual object escapes the current
 *     scope, which so far is only possible through compactobject attrs).
 *
 *  signed char nested_weight[2];
 *     a value > 0 prevents infinite nesting of virtual 'Value's inside
 *     of other virtual 'Value's: the sum of all 'nested_weight' fields
 *     of a chain of nested 'Value's should always be less than
 *     NESTED_WEIGHT_END. There are two values because limiting some kind
 *     of virtual 'Value's is more important across function calls than
 *     inside the same function.
 **/
#define NESTED_WEIGHT_END 15
#define NWI_NORMAL 0  /* use nested_weight[0] */
#define NWI_FUNCALL 1 /* use nested_weight[1] */
#define INIT_SVIRTUAL(sv, fn, directfn, objmask, w_normal, w_funcall)         \
    do {                                                                      \
        (sv).compute_fn = fn;                                                 \
        (sv).direct_compute_fn = directfn;                                    \
        (sv).pyobject_mask = objmask;                                         \
        (sv).nested_weight[NWI_NORMAL] = w_normal;                            \
        (sv).nested_weight[NWI_FUNCALL] = w_funcall;                          \
    } while (0)
#define INIT_SVIRTUAL_NOCALL(sv, fn, w_normal)                                \
    INIT_SVIRTUAL(sv, fn, NULL, 0, w_normal, NW_FORCE)
#define SVIRTUAL_MUTABLE(sv) ((sv)->nested_weight[NWI_FUNCALL] == NW_FORCE)

/* some weights for common virtual-time objects, grouped here to better
   show their relative importance. A careful tuning is required to avoid
   code size explosion. (The following figures are only a guess; some
   real-code testing would be welcome.) */
#define NW_VLISTS 5
#define NW_TUPLES_NORMAL 4
#define NW_TUPLES_FUNCALL 4
#define NW_STRSLICES_NORMAL 5
#define NW_STRSLICES_FUNCALL 9
#define NW_CATSTRS_NORMAL 4 /* catstrs also have a vlist internally */
#define NW_CATSTRS_FUNCALL 7
#define NW_BUFSTRS_NORMAL 5
#define NW_FORCE NESTED_WEIGHT_END /* always force */

/* construction */
static inline VirtualTimeSource
VirtualTime_New(VirtualSource *sv)
{
    extra_assert((((long)sv) & TimeMask) == 0);
    return (VirtualTimeSource)(((char *)sv) + VirtualTime);
}

/* inspection */
static inline VirtualSource *
VirtualTime_Get(VirtualTimeSource s)
{
    CHKTIME(s, VirtualTime);
    return (VirtualSource *)(((char *)s) - VirtualTime);
}

extern VirtualSource psyco_vsource_not_important;

#define SOURCE_NOT_IMPORTANT VirtualTime_New(&psyco_vsource_not_important)
#define SOURCE_DUMMY RunTime_NewStack(RunTime_StackNone, false, false)
#define SOURCE_DUMMY_WITH_REF RunTime_NewStack(RunTime_StackNone, true, false)
#define SOURCE_ERROR ((Source) - 1)

/***************************************************************/
/***      Definition of the fundamental Value structure      ***/
/***************************************************************/

/* 'array' fields are never NULL, but point to a fraction of ValueArray
 * in which 'count' is 0, like 'NullArray'.
 * This allows 'array->count' to always return a sensible value.
 * Invariant: the array is dynamically allocated if and only if 'array->count'
 * is greater than 0.
 */
extern const long psyco_zero;
#define NullArrayAt(zero_variable) ((ValueArray *)(&(zero_variable)))
#define NullArray NullArrayAt(psyco_zero)

struct ValueArray_s {
    int count;
    Value *items[];
};

/* construction */
ValueArray *ValueArray_Grow(ValueArray *array, int ncount);
static inline void
ValueArray_Release(ValueArray *array)
{
    if (array->count > 0) {
        PyMem_FREE(array);
    }
}
static inline ValueArray *
ValueArray_New(int ncount)
{
    if (ncount > 0) {
        return ValueArray_Grow(NullArray, ncount);
    }
    else {
        return NullArray;
    }
}

/* 'Value' defines for the compiler the stage of a
   variable and where it is found. It is a wrapper around a 'Source'.
   For pointers to structures, 'array' is used to decompose the structure
   fields into 'Value'-described variables which can in turn
   be at various stages. */
struct Value_s {
    int refcount; /* reference counter */
    Source source;
    ValueArray *array; /* substructure variables or a NullArray */
    Value *tmp;        /* internal use of the dispatcher */
};

/* construction */
BLOCKALLOC_INTERFACE(value, Value)

static inline Value *
Value_New(Source src)
{
    Value *value = psyco_llalloc_value();
    value->refcount = 1;
    value->source = src;
    value->array = NullArray;
    return value;
}
static inline Value *
Value_NewSkRef(Source src)
{
    if (is_compiletime(src)) {
        sk_incref(CompileTime_Get(src));
    }
    return Value_New(src);
}

/* copy constructor */
Value *Value_Copy(Value *value);

/* refcounting */
#define VALUE_CHECKREF                                                        \
    extra_assert(value->refcount >= 1);                                       \
    extra_assert(value->refcount < 0x1000000 /* arbitrary */);
void Value_Release(Value *value, CompilerState *state);
static inline void
Value_Incref(Value *value)
{
    VALUE_CHECKREF++ value->refcount;
}
static inline void
Value_Decref(Value *value, CompilerState *state)
{
    VALUE_CHECKREF
    if (!--value->refcount) {
        Value_Release(value, state);
    }
}
static inline void
Value_XDecref(Value *value, CompilerState *state)
{
    if (value != NULL) {
        Value_Decref(value, state);
    }
}

/* promoting out of virtual-time */
static inline bool
Value_Compute(Value *value, CompilerState *state)
{
    if (is_virtualtime(value->source)) {
        if (!VirtualTime_Get(value->source)->compute_fn(state, value)) {
            return false;
        }
        extra_assert(!is_virtualtime(value->source));
    }
    return true;
}
bool psyco_limit_nested_weight(CompilerState *state, ValueArray *array,
                               int nw_index, signed char nw_end);
long direct_read_value(Value *value, char *data);
PyObject *direct_xobj_value(Value *value, char *data);

static inline bool
Value_KnownEqual(Value *v, Value *w)
{
    return (v->source == w->source && (v == w || !is_virtualtime(v->source)));
}

/* misc */
static inline bool
is_nonneg(Source s)
{
    switch (gettime(s)) {
    case RunTime:
        return is_rtnonneg(s);
    case CompileTime:
        return CompileTime_Get(s)->value >= 0;
    default:
        return false;
    }
}
static inline void
assert_nonneg(Value *v)
{
    if (is_runtime(v->source)) {
        v->source = set_rtnonneg(v->source);
    }
    else {
        extra_assert(is_virtualtime(v->source) || is_nonneg(v->source));
    }
}

/* sub-array (see also psyco_get_field()&co.) */
static inline void
Value_GrowArray(Value *value, int ncount)
{
    if (ncount > value->array->count) {
        value->array = ValueArray_Grow(value->array, ncount);
    }
}
void Value_ShrinkArray(CompilerState *state, Value *value, int ncount);
static inline Value *
Value_GetItem(Value *value, int index)
{
    if (((unsigned int)index) < ((unsigned int)value->array->count)) {
        return value->array->items[index];
    }
    else {
        return NULL;
    }
}
static inline Value *
Value_NeedItem(Value *value, int index)
{
    Value_GrowArray(value, index + 1);
    return value->array->items[index];
}
static inline void
Value_SetItem(CompilerState *state, Value *value, int index, Value *newitem)
{
    /* consumes a reference to 'newitem' */
    if (newitem != NULL) {
        extra_assert(!(is_compiletime(value->source) &&
                       !is_compiletime(newitem->source)));
    }
    Value_GrowArray(value, index + 1);
    Value_XDecref(value->array->items[index], state);
    value->array->items[index] = newitem;
}
bool Value_WouldBeRecursive(Value *value, Value *newitem);

/* array management */
void clear_tmp_marks(ValueArray *array);
#if ALL_CHECKS
void assert_cleared_tmp_marks(ValueArray *array);
void assert_array_contains_nonct(ValueArray *array, Value *value);
#else
static inline void
assert_cleared_tmp_marks(ValueArray *array)
{
} /* nothing */
static inline void
assert_array_contains_nonct(ValueArray *a, Value *v)
{
}
#endif
void ValueArray_Duplicate(ValueArray *target, ValueArray *source);
static inline void
ValueArray_Deallocate(ValueArray *array, CompilerState *state)
{
    int i = array->count;
    while (i--) {
        Value_XDecref(array->items[i], state);
    }
}
static inline void
ValueArray_Delete(ValueArray *array, CompilerState *state)
{
    ValueArray_Deallocate(array, state);
    ValueArray_Release(array);
}

/*****************************************************************/
/***   read and write fields of structures in memory           ***/

/* Implementation of Field as a single packed bitfield,
   stored as a pointer to enable type checks in the C compiler */
/* [This is internal stuff: see comments below for an introduction.] */
/* type is defined by its size (given as the nth power of two)
   and a handful of flags */
typedef long Field;
Value *psyco_internal_getfld(CompilerState *state, int findex, Field field,
                             Value *object, long offset);
bool psyco_internal_putfld(CompilerState *state, int findex, Field field,
                           Value *object, long offset, Value *value);
#define FIELD_INDEX_MASK 0x00FF
#define FIELD_MUTABLE 0x0100
#define FIELD_ARRAY 0x0200
#define FIELD_UNSIGNED 0x0400
#define FIELD_NONNEG 0x0800
#define FIELD_PYOBJ_REF 0x1000
#define FIELD_SIZE2_SHIFT 28
#define FIELD_SIZE2_MASK 0x7
#define FIELD_INTL_NOREF 0x8000
#define FIELD_OFS_SHIFT 32
#define NO_PREV_FIELD ((Field) - 1)
#define FIELD_RESERVED_INDEX 0xCC
#define SIZE2_FROM_CTYPE(ctype)                                               \
    (sizeof(ctype) == 1    ? 0                                                \
     : sizeof(ctype) == 2  ? 1                                                \
     : sizeof(ctype) == 4  ? 2                                                \
     : sizeof(ctype) == 8  ? 3                                                \
     : sizeof(ctype) == 16 ? 4                                                \
                           : (extra_assert(!"field size is not a small "      \
                                            "power of two"),                  \
                              0))
/*#define FIELD_NTH(field, n)
        (extra_assert(FIELD_INDEX(field)+(n) == FIELD_INDEX((field)+(n))),
        ((field) + (n) + (((n) << FIELD_SIZE2(field)) << FIELD_OFS_SHIFT))*/
#define STRUCT_FIELD_BUILD(cstruct, ctype, cfield, previous, flags)           \
    ((Field)((offsetof(cstruct, cfield) << FIELD_OFS_SHIFT) |                 \
             (SIZE2_FROM_CTYPE(ctype) << FIELD_SIZE2_SHIFT) |                 \
             field_next_index(previous, true) | flags))
#define ARRAY_FIELD_BUILD(ctype, baseofs, flags)                              \
    ((Field)(((long)(baseofs) << FIELD_OFS_SHIFT) |                           \
             (SIZE2_FROM_CTYPE(ctype) << FIELD_SIZE2_SHIFT) |                 \
             FIELD_RESERVED_INDEX | FIELD_ARRAY | flags))

/*****************************************************************
 * You must describe the fields of each C structure of the interpreter
 * that you want Psyco to work with.  Use the following macros field
 * by field.  Each macro returns a Field which contains the
 * definition of the field. */

/* build the field definition corresponding to:
    - the C structure whose name is in 'cstruct';
    - the C type given by 'ctype';
    - the field name given by 'cfield'.
   For the field order you must give in 'previous' the Field
   corresponding to the previous field of the C structure,
   or NO_PREV_FIELD if you are defining the first field. */
#define DEF_FIELD(cstruct, ctype, cfield, previous)                           \
    STRUCT_FIELD_BUILD(cstruct, ctype, cfield, previous, 0)

/* special case: use the following macro instead of DEF_FIELD
   if 'ctype' is an unsigned numeric type. */
#define UNSIGNED_FIELD(cstruct, ctype, cfield, previous)                      \
    STRUCT_FIELD_BUILD(cstruct, ctype, cfield, previous, FIELD_UNSIGNED)

/* signed fields that are known to be non-negative */
#define NONNEG_FIELD(cstruct, ctype, cfield, previous)                        \
    STRUCT_FIELD_BUILD(cstruct, ctype, cfield, previous, FIELD_NONNEG)

/* the same, for pure arrays instead of structures */
#define DEF_ARRAY(ctype, baseofs) ARRAY_FIELD_BUILD(ctype, baseofs, 0)
#define UNSIGNED_ARRAY(ctype, baseofs)                                        \
    ARRAY_FIELD_BUILD(ctype, baseofs, FIELD_UNSIGNED)

/* you can surround DEF_FIELD() by FARRAY(), FMUT(), FPYREF():
    - FARRAY() means that the field is actually an array in the
      structure, as for example 'ob_items' in PyTupleObject;
    - FMUT() means that the field is mutable;
    - FPYREF() means that we want to read or store a PyObject* reference */
#define FARRAY(field) ((Field)((long)(field) | FIELD_ARRAY))
#define FMUT(field) ((Field)((long)(field) | FIELD_MUTABLE))
#define FPYREF(field)                                                         \
    (extra_assert(1 << FIELD_SIZE2(field) == sizeof(PyObject *)),             \
     (Field)((long)(field) | FIELD_PYOBJ_REF))

/* inspection of a Field:
    - FIELDS_TOTAL(field) returns the number of fields of the structure
      defined so far, if 'field' is the Field of the last field;
    - FIELD_INDEX(field) returns the 0-based index of 'field' in value->array;
    - 1<<FIELD_SIZE2(field) computes the size of the field 'field';
    - FIELD_C_OFFSET(field) is the offset of 'field' in the C structure. */
#define FIELDS_TOTAL(last_field) (field_next_index(last_field, false))
#define FIELD_INDEX(field) ((long)(field) & FIELD_INDEX_MASK)
#define FIELD_SIZE2(field)                                                    \
    (((long)(field) >> FIELD_SIZE2_SHIFT) & FIELD_SIZE2_MASK)
#define FIELD_C_OFFSET(field) ((long)(field) >> FIELD_OFS_SHIFT)
#define FIELD_HAS_REF(field) ((long)(field) & FIELD_PYOBJ_REF)
#define CHECK_FIELD_INDEX(n)                                                  \
    extra_assert((unsigned)FIELD_INDEX(n) < FIELD_RESERVED_INDEX)

/* functions to read or write a field from or to the structure
   pointed to by 'object': */
static inline Value *
psyco_get_field(CompilerState *state, Value *object, Field field)
{
    return psyco_internal_getfld(state, FIELD_INDEX(field), field, object,
                                 FIELD_C_OFFSET(field));
}
static inline Value *
psyco_get_nth_field(CompilerState *state, Value *object, Field field,
                    int index)
{
    long ofs = index << FIELD_SIZE2(field);
    return psyco_internal_getfld(state, FIELD_INDEX(field) + index, field,
                                 object, FIELD_C_OFFSET(field) + ofs);
}
static inline Value *
psyco_get_field_offset(CompilerState *state, Value *object, Field field,
                       long offset)
{
    extra_assert((long)field & FIELD_MUTABLE);
    return psyco_internal_getfld(state, FIELD_RESERVED_INDEX, field, object,
                                 FIELD_C_OFFSET(field) + offset);
}
Value *psyco_get_field_array(CompilerState *state, Value *object, Field field,
                             Value *vindex);
static inline bool
psyco_put_field(CompilerState *state, Value *object, Field field, Value *value)
{
    return psyco_internal_putfld(state, FIELD_INDEX(field), field, object,
                                 FIELD_C_OFFSET(field), value);
}
static inline bool
psyco_put_nth_field(CompilerState *state, Value *object, Field field,
                    int index, Value *value)
{
    long ofs = index << FIELD_SIZE2(field);
    return psyco_internal_putfld(state, FIELD_INDEX(field) + index, field,
                                 object, FIELD_C_OFFSET(field) + ofs, value);
}
bool psyco_put_field_array(CompilerState *state, Value *object, Field field,
                           Value *vindex, Value *value);

/* fields of size 8 (like those of type 'double') are accessed as two
   Value's, for the second of which we use the following macro */
#define FIELD_PART2(field)                                                    \
    ((Field)((long)(field) + 1 +                 /* next index */             \
             (sizeof(long) << FIELD_OFS_SHIFT))) /* next ofs */

/* these special-case convenient functions do not return a new
   Value* reference that you have to worry about and eventually release;
   but they only work for immutable fields. */
static inline Value *
psyco_get_const(CompilerState *state, Value *object, Field field)
{
    return psyco_internal_getfld(state, FIELD_INDEX(field),
                                 (Field)((long)field | FIELD_INTL_NOREF),
                                 object, FIELD_C_OFFSET(field));
}
static inline Value *
psyco_get_nth_const(CompilerState *state, Value *object, Field field,
                    int index)
{
    long ofs = index << FIELD_SIZE2(field);
    return psyco_internal_getfld(state, FIELD_INDEX(field) + index,
                                 (Field)((long)field | FIELD_INTL_NOREF),
                                 object, FIELD_C_OFFSET(field) + ofs);
}

/* "forgets" the saved value for the field 'field' in 'object'.  Used when an
   immutable field changes after all, or when a virtual-time structure that
   stores mutable fields is computed (because the mutable fields can actually
   be mutated by anyone after the structure is computed). */
static inline void
psyco_forget_field(CompilerState *state, Value *object, Field field)
{
    CHECK_FIELD_INDEX(field);
    Value_SetItem(state, object, FIELD_INDEX(field), NULL);
}
static inline void
psyco_forget_nth_field(CompilerState *state, Value *object, Field field,
                       int index)
{
    CHECK_FIELD_INDEX(field);
    Value_SetItem(state, object, FIELD_INDEX(field) + index, NULL);
}

/* to tell Psyco you are sure you know the value of a given field */
void psyco_assert_field(CompilerState *state, Value *object, Field field,
                        long value);

static inline int
field_next_index(Field field, bool ovf)
{
    if (field == NO_PREV_FIELD) {
        return 0;
    }
    else {
        int n = FIELD_INDEX(field);
        int field_size = 1 << FIELD_SIZE2(field);
        CHECK_FIELD_INDEX(field);
        /* arrays are variable-sized */
        extra_assert(!((long)field & FIELD_ARRAY));
        /* round up */
        n += (field_size + sizeof(long) - 1) / sizeof(long);
        if (ovf) { /* check for index overflow */
            extra_assert(n == FIELD_INDEX(n));
        }
        return n;
    }
}

/*****************************************************************/
/***   CompilerState: state of the compiler                    ***/

struct CompilerState_s {
    /* assembly code */
    MachineCode *code;      /* where the emitted code goes                */
    MachineCode *codelimit; /* do not write code past this limit          */

    /* compiler private variables for producing and optimizing code */
    PROCESSOR_STATE_FIELDS /* processor state                       */
        int respawn_cnt;   /* see psyco_prepare_respawn()           */
    CodeBufferObject *respawn_proxy; /* see psyco_prepare_respawn() */
    CompilerFrame frame; /* private language-dependent data       */

    /* finally, the description of variable stages. This is the data against
       which state matches and synchronizations are performed. */
    ValueArray values; /* all the 'Value' variables             */
                       /* variable-sized array! */
};

/* whether 'state' is compiling a call inlined in its caller */
static inline bool
is_inlining(CompilerState *state)
{
    return state->frame.is_inlining;
}

#define COMPILER_STATE_SIZE(arraycnt)                                         \
    offsetof(CompilerState, values) + offsetof(ValueArray, items) +           \
        (arraycnt) * sizeof(Value *)

/* move 'vsource->source' into 'vtarget->source'. Must be the last reference
   to 'vsource', which is freed. 'vsource' must have no array, and
   'vtarget->source' must hold no reference to anything. In short, this
   function must not be used except by virtual-time computers. */
void Value_Move(CompilerState *state, Value *vtarget, Value *vsource);

/*****************************************************************/
/***   Compiler language-independent functions                 ***/

/* compilation */

/* Main compiling function. Emit machine code corresponding to the state
   'state'. The compiler produces its code into 'code' and the return value is
   the end of the written code. 'state' is freed. 'mp' is the current
   mergepoint position or NULL if there is no mergepoint here.

   Be sure to call clear_tmp_marks(&state->values) before this function.

   'continue_compilation' is normally false. When compile() is called
   during the compilation of 'state', 'continue_compilation' is true and
   psyco_compile() may return NULL to tell the caller to continue the
   compilation of 'state' itself. The sole purpose of this is to reduce the
   depth of recursion of the C stack.
*/
MachineCode *psyco_compile(CompilerState *state, MergePoint *mp,
                           bool continue_compilation);

/* Conditional compilation: 'state' is compiled to be executed only if
   'condition' holds. In general this creates a coding pause for it to be
   compiled later. It always makes a copy of 'state' so that the original can
   be used to compile the other case ('not condition'). 'condition' must not be
   CC_ALWAYS_xxx here. 'mp' is the current mergepoint position or NULL if there
   is no mergepoint here.
*/
void psyco_compile_cond(CompilerState *state, MergePoint *mp,
                        Condition condition);

/* Simplified interface to compile() without using a previously
   existing code buffer. Return a new code buffer. */
CodeBufferObject *psyco_compile_code(CompilerState *state, MergePoint *mp);

/* Prepare a 'coding pause', i.e. a short amount of code (proxy) that will be
   called only if the execution actually reaches it to go on with compilation.
   'state' is the CompilerState corresponding to the proxy.
   'condition' may not be CC_ALWAYS_FALSE.
   The (possibly conditional) jump to the proxy is encoded in 'calling_code'.
   When the execution reaches the proxy, 'resume_fn' is called and the proxy
   destroys itself and replaces the original jump to it by a jump to the newly
   compiled code. */
typedef MachineCode *(*resume_func)(CompilerState *state, void *extra);
void psyco_coding_pause(CompilerState *state, Condition jmpcondition,
                        resume_func resume_fn, void *extra, size_t extrasize);

/* management functions; see comments in compiler.c */
#if ALL_CHECKS
void psyco_assert_coherent1(CompilerState *state, bool full);
#else
#define psyco_assert_coherent1(state, full)                                   \
    do {                                                                      \
    } while (0) /* nothing */
#endif
#define psyco_assert_coherent(state) psyco_assert_coherent1(state, true)

/* construction */
static inline CompilerState *
CompilerState_New(int value_count)
{
    int psize = COMPILER_STATE_SIZE(value_count);
    CompilerState *state = (CompilerState *)PyMem_MALLOC(psize);
    if (state == NULL) {
        OUT_OF_MEMORY();
    }
    memset(state, 0, psize);
    return state;
}
CompilerState *psyco_duplicate(CompilerState *state); /* internal */
static inline CompilerState *
CompilerState_Duplicate(CompilerState *state)
{
    clear_tmp_marks(&state->values);
    return psyco_duplicate(state);
}
void CompilerState_Delete(CompilerState *state);
static inline CompilerState *
CompilerState_Resize(CompilerState *state, int value_count)
{
    int psize = COMPILER_STATE_SIZE(value_count);
    return (CompilerState *)PyMem_REALLOC(state, psize);
}
/* end of CompilerState construction */

MergePoint *CompilerState_Ready(CompilerState *state);
CompilerState *CompilerState_FromCode(PyCodeObject *co, PyObject *globals,
                                      PyObject *builtins,
                                      PyObject *mergepoints, int recursion);
#endif /* _VCOMPILER_H */
