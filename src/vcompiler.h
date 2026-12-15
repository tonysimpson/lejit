/*
 * The core data model of the specialiser. Every value the compiler handles is
 * a vinfo_t whose 'source' says *when* the value is known:
 *   RunTime     - only when the emitted code runs; it lives in a register
 *                 and/or a stack slot;
 *   CompileTime - a constant known now (a refcounted source_known_t);
 *   VirtualTime - not built yet: described by sub-values in vinfo->array and
 *                 materialised by source_virtual_t.compute_fn only if it
 *                 escapes.
 * Source is a tagged long (low 2 bits = time). The RunTime encoding packs the
 * x86-64 register number into the top bits, so this header is not really
 * backend-neutral. PsycoObject is the whole compiler state at one bytecode
 * position; only po->vlocals is compared when looking for code that has
 * already been compiled.
 *
 * A function that returns NULL (or -1, or false) while compiling means:
 * stop compiling here. po then holds a pending pseudo-exception, in
 * po->pr.exc: either a Python error, or a request to promote a run-time
 * value to compile time (PycException_Promote). Callers pass the NULL up
 * unchanged, and the dispatcher handles a promotion by emitting the code
 * that fetches the value and compiling again with it known.
 * PycException_Occurred(po) says whether something is pending.
 */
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
/***   Definition of the "sources" of vinfo_t structures       ***/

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

PSY_INLINE bool
is_runtime(Source s)
{
    return (s & TimeMask) == RunTime;
}
PSY_INLINE bool
is_compiletime(Source s)
{
    return (s & CompileTime) != 0;
}
PSY_INLINE bool
is_virtualtime(Source s)
{
    return (s & VirtualTime) != 0;
}
PSY_INLINE long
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
#define RunTime_StackMask 0x0000000000FFFFFC
#define RunTime_StackMax RunTime_StackMask
#define RunTime_StackNone 0x0000000000000000
#define RunTime_RegMask 0xFFFFFFFFF0000000
#define RunTime_NoRef 0x0000000008000000
#define RunTime_NonNeg 0x0000000004000000
#define RunTime_Megamorphic 0x0000000002000000
#define RunTime_MaybeNull 0x0000000001000000

/* construction */
PSY_INLINE RunTimeSource
RunTime_New1(int stack_position,
#if REG_TOTAL > 0
             reg_t reg,
#endif
             bool ref, bool nonneg)
{
    long result = RunTime + stack_position;
#if REG_TOTAL > 0
    result += (long)reg << 28;
#endif
    if (!ref)
        result += RunTime_NoRef;
    if (nonneg)
        result += RunTime_NonNeg;
    return (RunTimeSource)result;
}
#if REG_TOTAL > 0
#define RunTime_NewStack(stackpos, ref, nonneg) \
    RunTime_New1(stackpos, REG_NONE, ref, nonneg)
#define RunTime_New(reg, ref, nonneg) \
    RunTime_New1(RunTime_StackNone, reg, ref, nonneg)
#else
#define RunTime_NewStack RunTime_New1
#endif

/* field inspection */
PSY_INLINE bool
has_rtref(Source s)
{
    return (s & (TimeMask | RunTime_NoRef)) == RunTime;
}
#if REG_TOTAL > 0
PSY_INLINE reg_t
getreg(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return (reg_t)(s >> 28);
}
#endif
PSY_INLINE bool
is_reg_none(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s < 0;
}
PSY_INLINE long
getstack(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s & RunTime_StackMask;
}
PSY_INLINE bool
is_rtnonneg(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s & RunTime_NonNeg;
}

/* a run-time value whose promotions take the generic path: a megamorphic
   site's, or a forgotten value (dispatcher.c:psyco_forget_values) */
PSY_INLINE bool
is_megamorphic(Source s)
{
    return is_runtime(s) && (s & RunTime_Megamorphic) != 0;
}

/* a local that may be unbound: the word is NULL then, and owns nothing,
   though the value is always one that owns its reference, so that nothing
   increfs it. Reads test it (pycompiler.c:local_bound) and its release is
   an XDECREF (vcompiler.c:vinfo_release). Widening past a merge point's
   cap makes one (dispatcher.c:psyco_forget_values), so does a dead local
   at a merge point that may be bound or not (psyco_forget_dead_vars) */
PSY_INLINE bool
is_maybe_null(Source s)
{
    return is_runtime(s) && (s & RunTime_MaybeNull) != 0;
}

/* mutation */
PSY_INLINE RunTimeSource
remove_rtref(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s | RunTime_NoRef;
}
PSY_INLINE RunTimeSource
add_rtref(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s & ~RunTime_NoRef;
}
#if REG_TOTAL > 0
PSY_INLINE RunTimeSource
set_rtreg_to(RunTimeSource s, reg_t newreg)
{
    CHKTIME(s, RunTime);
    return (s & ~RunTime_RegMask) | ((long)newreg << 28);
}
PSY_INLINE RunTimeSource
set_rtreg_to_none(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s | ((long)REG_NONE << 28);
}
#endif
PSY_INLINE RunTimeSource
set_rtstack_to(RunTimeSource s, int stack)
{
    CHKTIME(s, RunTime);
    extra_assert(getstack(s) == RunTime_StackNone);
    return s | stack;
}
PSY_INLINE RunTimeSource
set_rtstack_to_none(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s & ~RunTime_StackMask;
}
PSY_INLINE RunTimeSource
set_rtnonneg(RunTimeSource s)
{
    CHKTIME(s, RunTime);
    return s | RunTime_NonNeg;
}

/************************ Compile-time sources *******************************
 *
 * if the last two bits of 'source' are 'CompileTime',
 * the rest of 'source' points to a 'source_known_t' structure:
 *
 **/
typedef struct {
    long refcount1_flags; /* flags and reference counter */
    long value;           /* compile-time known value */
    unsigned long used;   /* serial of the last block that relied on it
                             (codemanager.h:sk_mark_used) */
} source_known_t;

/* flags for source_known_t::refcount1_flags: */

/* flag added when producing code that relies
   essentially on this value to be constant */
#define SkFlagFixed 0x01

/* value is a PyObject*, and the reference given with it goes to the
   piece current when the source_known_t is made (codemanager.h), which
   holds it while its code lives: the source_known_t borrows it */
#define SkFlagPyObj 0x02

/* with SkFlagPyObj: the reference is borrowed (the frame's globals) */
#define SkFlagBorrowed 0x04

/* first unused flag */
#define SkFlagEnd 0x08
#define SkFlagMask (SkFlagEnd - 1)

/* refcounting */
EXTERNFN void
sk_release(source_known_t *sk);
PSY_INLINE void
sk_incref(source_known_t *sk)
{
    sk->refcount1_flags += SkFlagEnd;
}
PSY_INLINE void
sk_decref(source_known_t *sk)
{
    if ((sk->refcount1_flags -= SkFlagEnd) < 0)
        sk_release(sk);
}

/* construction */
BLOCKALLOC_INTERFACE(sk, source_known_t)

EXTERNFN void
le_piece_keep(PyObject *o); /* codemanager.h */
PSY_INLINE source_known_t *
sk_new(long v, long flags)
{
    source_known_t *sk = psyco_llalloc_sk();
    if ((flags & (SkFlagPyObj | SkFlagBorrowed)) == SkFlagPyObj)
        le_piece_keep((PyObject *)v);
    sk->refcount1_flags = flags;
    sk->value = v;
    sk->used = 0;
    return sk;
}
PSY_INLINE void
sk_delete(source_known_t *sk)
{
    psyco_llfree_sk(sk);
}

/* Compile-time sources */
/* construction */
PSY_INLINE CompileTimeSource
CompileTime_NewSk(source_known_t *newsource)
{
    extra_assert((((long)newsource) & TimeMask) == 0);
    return (CompileTimeSource)(((char *)newsource) + CompileTime);
}
PSY_INLINE CompileTimeSource
CompileTime_New(long value)
{
    return CompileTime_NewSk(sk_new(value, 0));
}

/* inspection */
PSY_INLINE source_known_t *
CompileTime_Get(CompileTimeSource s)
{
    CHKTIME(s, CompileTime);
    return (source_known_t *)(((char *)s) - CompileTime);
}
PSY_INLINE CompileTimeSource
set_ct_value(CompileTimeSource s, long v)
{
    source_known_t *sk = CompileTime_Get(s);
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
 * the rest of 'source' points to a 'source_virtual_t' structure (in psyco.h).
 * Description of the fields of source_virtual_t:
 *
 *  compute_fn_t compute_fn;
 *     the function to be called to move the vinfo_t out of virtual-time.
 *
 *  direct_compute_fn_t direct_compute_fn
 *     a non-meta function that computes the PyObject* out of raw data.
 *     'compute_fn' is the meta version of 'direct_compute_fn'.
 *
 *  bool direct_hands_off
 *     the object direct_compute_fn builds can change (an instance, a
 *     list, an iterator), so a frame read gives it as a proxy, and it is
 *     built for good only as the frame is handed to ceval, which goes on
 *     with it (Python/frames.c:le_proxy_place_value); a return or a frame
 *     that goes on compiled can't use it.
 *
 *  long pyobject_mask
 *     a bitfield, one bit per item in the vinfo_t's array: the bit is set
 *     to 1 if the array item represents a PyObject (and hence needs to be
 *     forced to have a reference if the virtual object escapes the current
 *     scope, which so far is only possible through compactobject attrs).
 *
 *  source_virtual_t *shared, *plain
 *     a kind whose values have an identity but can't change (a tuple, a
 *     str view) has a 'shared' form, which it takes while a separately
 *     compiled callee holds it too, an identity word's address its last
 *     item; the shared form's 'plain' is the kind it goes back to
 *     (pobject.h:psyco_vshare).
 *
 *  signed char nested_weight[2];
 *     a value > 0 prevents infinite nesting of virtual 'vinfo_t's inside
 *     of other virtual 'vinfo_t's: the sum of all 'nested_weight' fields
 *     of a chain of nested 'vinfo_t's should always be less than the
 *     tier's nested_weight, at most NESTED_WEIGHT_END. There are two
 *     values because limiting some kind of virtual 'vinfo_t's is more
 *     important across function calls than inside the same function.
 **/
#define NESTED_WEIGHT_END 15
#define NWI_NORMAL 0  /* use nested_weight[0] */
#define NWI_FUNCALL 1 /* use nested_weight[1] */
#define INIT_SVIRTUAL(sv, fn, directfn, objmask, w_normal, w_funcall) \
    do {                                                              \
        (sv).compute_fn = fn;                                         \
        (sv).direct_compute_fn = directfn;                            \
        (sv).pyobject_mask = objmask;                                 \
        (sv).nested_weight[NWI_NORMAL] = w_normal;                    \
        (sv).nested_weight[NWI_FUNCALL] = w_funcall;                  \
        (sv).direct_hands_off = false;                                \
        (sv).shared = NULL;                                           \
        (sv).plain = NULL;                                            \
    } while (0)
#define INIT_SVIRTUAL_NOCALL(sv, fn, w_normal) \
    INIT_SVIRTUAL(sv, fn, NULL, 0, w_normal, NW_FORCE)
#define SVIRTUAL_MUTABLE(sv) ((sv)->nested_weight[NWI_FUNCALL] == NW_FORCE)

/* some weights for common virtual-time objects, grouped here to better
   show their relative importance. A careful tuning is required to avoid
   code size explosion. (The following figures are only a guess; some
   real-code testing would be welcome.) */
#define NW_VLISTS 5
#define NW_TUPLES_NORMAL 4
/* forced: a tuple passed to a compiled callee and given back must be the
   same object */
#define NW_TUPLES_FUNCALL NW_FORCE
#define NW_FORCE NESTED_WEIGHT_END /* always force */

/* The compiler's allowances: how much it inlines, how many versions it
   keeps and how deep virtual values nest. A compile reads them through
   its state's tier (pr.tier, kept in snapshots, so a replay reads the
   same); a site that compiles at run time reads the tier it was compiled
   in. There is one tier, tier 0 (vcompiler.c:le_tiers). */
typedef struct {
    /* inlining (psyfunc.c:inline_room, mergepoints.c:psyco_inlinable):
       frames inlined each in the one before, at most LE_INLINE_DEPTH; the
       weight of one body (its instructions that make code) and of the
       bodies inlined in one machine frame together; the copies a body
       with joins but no loop makes; the places a generator compiled into
       its consumer's loop pauses at */
    int inline_depth, inline_weight, inline_chain_weight, inline_copies,
        inline_places;
    /* a merge point's blocks (vcompiler.c:mp_full): at most mp_block_cap,
       and past mp_blocks_kept only while they have written under
       mp_code_per_instr bytes for each instruction of their code; a
       loop's passes compiled straight (vcompiler.c:loop_unrolls) */
    int mp_block_cap, mp_blocks_kept, mp_code_per_instr, loop_unroll_passes;
    /* the values a promotion site compiles before it goes megamorphic, at
       most MEGAMORPHIC_MAX; the versions a call's return site compiles
       before it merges, at most LE_RETURN_VERSIONS */
    int megamorphic, return_versions;
    /* the weight virtual values nested in each other may add up to, at
       most NESTED_WEIGHT_END (psyco_limit_nested_weight) */
    signed char nested_weight;
} le_tier_t;
#define LE_TIERS 1
EXTERNVAR const le_tier_t le_tiers[LE_TIERS];
#define LE_TIER(po) (&le_tiers[(po)->pr.tier])

/* construction */
PSY_INLINE VirtualTimeSource
VirtualTime_New(source_virtual_t *sv)
{
    extra_assert((((long)sv) & TimeMask) == 0);
    return (VirtualTimeSource)(((char *)sv) + VirtualTime);
}

/* inspection */
PSY_INLINE source_virtual_t *
VirtualTime_Get(VirtualTimeSource s)
{
    CHKTIME(s, VirtualTime);
    return (source_virtual_t *)(((char *)s) - VirtualTime);
}

EXTERNVAR source_virtual_t psyco_vsource_not_important;

#define SOURCE_NOT_IMPORTANT VirtualTime_New(&psyco_vsource_not_important)
#define SOURCE_DUMMY RunTime_NewStack(RunTime_StackNone, false, false)

/***************************************************************/
/***      Definition of the fundamental vinfo_t structure      ***/
/***************************************************************/

/* 'array' fields are never NULL, but point to a fraction of vinfo_array_t
 * in which 'count' is 0, like 'NullArray'.
 * This allows 'array->count' to always return a sensible value.
 * Invariant: the array is dynamically allocated if and only if 'array->count'
 * is greater than 0.
 */
EXTERNVAR const long psyco_zero;
#define NullArrayAt(zero_variable) ((vinfo_array_t *)(&(zero_variable)))
#define NullArray NullArrayAt(psyco_zero)

struct vinfo_array_s {
    int count;
    vinfo_t *items[]; /* always variable-sized */
};

/* construction */
EXTERNFN vinfo_array_t *
array_grow1(vinfo_array_t *array, int ncount);
PSY_INLINE void
array_release(vinfo_array_t *array)
{
    if (array->count > 0)
        PyMem_FREE(array);
}
PSY_INLINE vinfo_array_t *
array_new(int ncount)
{
    if (ncount > 0)
        return array_grow1(NullArray, ncount);
    else
        return NullArray;
}

/* 'vinfo_t' defines for the compiler the stage of a
   variable and where it is found. It is a wrapper around a 'Source'.
   For pointers to structures, 'array' is used to decompose the structure
   fields into 'vinfo_t'-described variables which can in turn
   be at various stages. */
/* the facts comparisons showed (PsycoObject.facts) */
#define LE_FACTS 4
#define LE_FACT_LT 1    /* lo < hi, signed */
#define LE_FACT_BELOW 2 /* lo < bound, a constant */
#define LE_FACT_NONNEG                               \
    3 /* lo >= 0: the sign, put in lo's source where \
         a state is compared or kept */

struct vinfo_s {
    int refcount; /* reference counter */
    /* tells this value from a later one given the same memory, for the
       facts a block's comparisons showed (codegen.c) */
    unsigned int serial;
    Source source;
    vinfo_array_t *array; /* substructure variables or a NullArray */
    vinfo_t *tmp;         /* internal use of the dispatcher */
    /* a run-time object's type as it was when last known, held, or NULL: a
       hint, not a fact (pobject.c:Psyco_TypeHintGuard). Kept in
       snapshots, ignored when states are compared */
    source_known_t *type_hint;
};

/* construction */
BLOCKALLOC_INTERFACE(vinfo, vinfo_t)
EXTERNVAR unsigned int psyco_vinfo_serial;

PSY_INLINE vinfo_t *
vinfo_new(Source src)
{
    vinfo_t *vi = psyco_llalloc_vinfo();
    vi->refcount = 1;
    vi->serial = ++psyco_vinfo_serial;
    vi->source = src;
    vi->array = NullArray;
    vi->tmp = NULL; /* fz_compress reads stale marks (dispatcher.c) */
    vi->type_hint = NULL;
    return vi;
}
PSY_INLINE vinfo_t *
vinfo_new_skref(Source src)
{
    if (is_compiletime(src))
        sk_incref(CompileTime_Get(src));
    return vinfo_new(src);
}

/* An object built at compile time from constants, as a constant. Every run
   of the code then sees this one object, which is right only where CPython
   shares it too: a result its constructor took from a cache (a small int, a
   one-character str, the empty tuple, the operand itself) has other
   references. A fresh object, which CPython makes anew on every run, is
   released and the result is NULL: the caller builds it at run time, so
   identity (is, id(), NaN in a set) stays as CPython has it. */
PSY_INLINE vinfo_t *
psyco_shared_constant(PyObject *o)
{
    if (Py_REFCNT(o) == 1) {
        Py_DECREF(o);
        return NULL;
    }
    return vinfo_new(CompileTime_NewSk(sk_new((long)o, SkFlagPyObj)));
}

/* refcounting */
#define VINFO_CHECKREF               \
    extra_assert(vi->refcount >= 1); \
    extra_assert(vi->refcount < 0x1000000 /* arbitrary */);
EXTERNFN void
vinfo_release(vinfo_t *vi, PsycoObject *po);
PSY_INLINE void
vinfo_incref(vinfo_t *vi)
{
    VINFO_CHECKREF++ vi->refcount;
}
PSY_INLINE void
vinfo_decref(vinfo_t *vi, PsycoObject *po)
{
    VINFO_CHECKREF
    if (!--vi->refcount)
        vinfo_release(vi, po);
}
PSY_INLINE void
vinfo_xdecref(vinfo_t *vi, PsycoObject *po)
{
    if (vi != NULL)
        vinfo_decref(vi, po);
}

/* promoting out of virtual-time (psyco_compute_virtual) */
EXTERNFN bool
psyco_compute_virtual(PsycoObject *po, vinfo_t *vi);
PSY_INLINE bool
compute_vinfo(vinfo_t *vi, PsycoObject *po)
{
    return !is_virtualtime(vi->source) || psyco_compute_virtual(po, vi);
}
EXTERNFN bool
psyco_limit_nested_weight(PsycoObject *po, vinfo_array_t *array, int nw_index,
                          signed char nw_end);
/* the same, with the virtuals 'spared' says weighed as within a function */
EXTERNFN bool
psyco_limit_nested_weight_ex(PsycoObject *po, vinfo_array_t *array,
                             int nw_index, signed char nw_end,
                             bool (*spared)(vinfo_t *));
/* the same, each virtual past the limit made real or compact by
   'settle' */
EXTERNFN bool
psyco_limit_nested_weight_settle(PsycoObject *po, vinfo_array_t *array,
                                 int nw_index, signed char nw_end,
                                 bool (*settle)(PsycoObject *, vinfo_t *));
EXTERNFN long
direct_read_vinfo(vinfo_t *vi, char *data);
EXTERNFN PyObject *
direct_xobj_vinfo(vinfo_t *vi, char *data);
/* Between psyco_direct_once_begin and _end, a virtual value is built
   once by direct_xobj_vinfo, however many places, nested ones too, hold
   its vinfo_t: a frame handed to ceval holds one object there, as an
   inlined frame and its caller hold one tuple. A begin
   inside another's scope does nothing: what is built is kept until the
   outer one ends. psyco_direct_once_put gives 'vi' the object 'o' (borrowed),
   one a read built before. */
EXTERNFN int
psyco_direct_once_begin(void);
EXTERNFN void
psyco_direct_once_put(vinfo_t *vi, PyObject *o);
EXTERNFN void
psyco_direct_once_end(int was);
/* psyco_direct_once_get: the object built once for 'vi' in the scope
   open now, a new reference, or NULL */
EXTERNFN PyObject *
psyco_direct_once_get(vinfo_t *vi);
/* While set, direct_xobj_vinfo gives each virtual value (a compact
   block's included) as this says instead of building it: a frame read
   that shows values through proxies (Python/frames.c:proxy_read). */
EXTERNVAR PyObject *(*le_direct_reader)(vinfo_t *vi, char *data);

PSY_INLINE bool
vinfo_known_equal(vinfo_t *v, vinfo_t *w)
{
    return (v->source == w->source && (v == w || !is_virtualtime(v->source)));
}

/* misc */
PSY_INLINE bool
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
PSY_INLINE void
assert_nonneg(vinfo_t *v)
{
    if (is_runtime(v->source))
        v->source = set_rtnonneg(v->source);
    else
        extra_assert(is_virtualtime(v->source) || is_nonneg(v->source));
}

/* sub-array (see also psyco_get_field()&co.) */
PSY_INLINE void
vinfo_array_grow(vinfo_t *vi, int ncount)
{
    if (ncount > vi->array->count)
        vi->array = array_grow1(vi->array, ncount);
}
EXTERNFN void
vinfo_array_shrink(PsycoObject *po, vinfo_t *vi, int ncount);
PSY_INLINE vinfo_t *
vinfo_getitem(vinfo_t *vi, int index)
{
    if (((unsigned int)index) < ((unsigned int)vi->array->count))
        return vi->array->items[index];
    else
        return NULL;
}
PSY_INLINE vinfo_t *
vinfo_needitem(vinfo_t *vi, int index)
{
    vinfo_array_grow(vi, index + 1);
    return vi->array->items[index];
}
PSY_INLINE void
vinfo_setitem(PsycoObject *po, vinfo_t *vi, int index, vinfo_t *newitem)
{
    /* consumes a reference to 'newitem' */
    vinfo_t *old;
    if (newitem != NULL) {
        extra_assert(
            !(is_compiletime(vi->source) && !is_compiletime(newitem->source)));
    }
    vinfo_array_grow(vi, index + 1);
    /* replaced before it is dropped: what the drop emits (a free that
       may run Python, with its map) reads the array as it is now */
    old = vi->array->items[index];
    vi->array->items[index] = newitem;
    vinfo_xdecref(old, po);
}
EXTERNFN bool
vinfo_would_be_recursive(vinfo_t *vi, vinfo_t *newitem);

/* array management */
EXTERNFN void
clear_tmp_marks(vinfo_array_t *array);
/* whether v is among the vinfos of 'a' (not under a constant): for
   &po->vlocals, whether the frame holds v, so that v's or its items' types
   may be promoted, the instruction starting again */
EXTERNFN bool
psyco_held_in(vinfo_array_t *a, vinfo_t *v);
#if ALL_CHECKS
EXTERNFN void
assert_cleared_tmp_marks(vinfo_array_t *array);
EXTERNFN void
assert_array_contains_nonct(vinfo_array_t *array, vinfo_t *vi);
#else
PSY_INLINE void
assert_cleared_tmp_marks(vinfo_array_t *array)
{
} /* nothing */
PSY_INLINE void
assert_array_contains_nonct(vinfo_array_t *a, vinfo_t *v)
{
}
#endif
EXTERNFN void
duplicate_array(vinfo_array_t *target, vinfo_array_t *source);
PSY_INLINE void
deallocate_array(vinfo_array_t *array, PsycoObject *po)
{
    int i = array->count;
    /* a release can emit code that walks the frame's values
       (pobject.c:PsycoCompact_AnyBorrowed), through this array while it
       is still reached: it sees no item freed already */
    while (i--) {
        vinfo_t *v = array->items[i];
        array->items[i] = NULL;
        vinfo_xdecref(v, po);
    }
}
PSY_INLINE void
array_delete(vinfo_array_t *array, PsycoObject *po)
{
    deallocate_array(array, po);
    array_release(array);
}

/*****************************************************************/
/***   read and write fields of structures in memory           ***/

/* Implementation of defield_t as a single packed bitfield,
   stored as a pointer to enable type checks in the C compiler */
/* [This is internal stuff: see comments below for an introduction.] */
/* type is defined by its size (given as the nth power of two)
   and a handful of flags */
typedef long defield_t;
EXTERNFN vinfo_t *
psyco_internal_getfld(PsycoObject *po, int findex, defield_t df, vinfo_t *vi,
                      long offset);
EXTERNFN bool
psyco_internal_putfld(PsycoObject *po, int findex, defield_t df, vinfo_t *vi,
                      long offset, vinfo_t *value);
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
#define NO_PREV_FIELD ((defield_t) - 1)
#define FIELD_RESERVED_INDEX 0xCC
/* log2 of a width of 1 to 16 bytes, which must be a power of two */
#define SIZE2_FROM_SIZE(n)                                            \
    (0 * sizeof(char[((n) & ((n) - 1)) == 0 && (n) <= 16 ? 1 : -1]) + \
     ((n) == 1   ? 0                                                  \
      : (n) == 2 ? 1                                                  \
      : (n) == 4 ? 2                                                  \
      : (n) == 8 ? 3                                                  \
                 : 4))
/* whether the value 'x' is of an unsigned integer type (a pointer, a
   struct or a floating value is not) */
#define IS_UNSIGNED(x)         \
    _Generic((x),              \
        _Bool: 1,              \
        unsigned char: 1,      \
        unsigned short: 1,     \
        unsigned int: 1,       \
        unsigned long: 1,      \
        unsigned long long: 1, \
        default: 0)
/* a field at offset 'ofs' read with the width and sign of the value 'x' */
#define FIELD_BUILD(ofs, x, index, flags)                                  \
    ((defield_t)(((long)(ofs) << FIELD_OFS_SHIFT) |                        \
                 ((long)SIZE2_FROM_SIZE(sizeof(x)) << FIELD_SIZE2_SHIFT) | \
                 (IS_UNSIGNED(x) ? FIELD_UNSIGNED : 0) | (index) | (flags)))
#define FIELD_OF(cstruct, cfield) (((cstruct *)0)->cfield)

/*****************************************************************
 * You must describe the fields of each C structure of the interpreter
 * that you want Psyco to work with.  Use the following macros field
 * by field.  Each macro returns a defield_t which contains the
 * definition of the field, read with the field's own width and sign. */

/* the field 'cfield' of the C structure 'cstruct'. For the field order
   you must give in 'prevf' the defield_t of the previous field of the
   structure, or NO_PREV_FIELD if you are defining the first field. */
#define DEF_FIELD(cstruct, cfield, prevf)                             \
    FIELD_BUILD(offsetof(cstruct, cfield), FIELD_OF(cstruct, cfield), \
                field_next_index(prevf, true), 0)

/* signed fields that are known to be non-negative */
#define NONNEG_FIELD(cstruct, cfield, prevf)                          \
    FIELD_BUILD(offsetof(cstruct, cfield), FIELD_OF(cstruct, cfield), \
                field_next_index(prevf, true), FIELD_NONNEG)

/* the field 'cfield' of a 'cstruct' found at offset 'base' of the
   object */
#define DEF_FIELD_IN(base, cstruct, cfield, prevf)  \
    FIELD_BUILD((base) + offsetof(cstruct, cfield), \
                FIELD_OF(cstruct, cfield), field_next_index(prevf, true), 0)

/* an array field, read as its first item */
#define DEF_ARRAY_FIELD(cstruct, cfield, prevf)                          \
    FIELD_BUILD(offsetof(cstruct, cfield), FIELD_OF(cstruct, cfield)[0], \
                field_next_index(prevf, true), 0)

/* the items of the array field 'cfield', as DEF_ARRAY at its offset */
#define DEF_ITEMS(cstruct, cfield)                                       \
    FIELD_BUILD(offsetof(cstruct, cfield), FIELD_OF(cstruct, cfield)[0], \
                FIELD_RESERVED_INDEX, FIELD_ARRAY)

/* items of the C type 'ctype' in memory at offset 'baseofs', for memory
   that is not a field */
#define DEF_ARRAY(ctype, baseofs) \
    FIELD_BUILD(baseofs, *(ctype *)0, FIELD_RESERVED_INDEX, FIELD_ARRAY)

/* you can surround DEF_FIELD() by FARRAY(), FMUT(), FPYREF(), FREAD_AS():
    - FARRAY() means that the field is actually an array in the
      structure, as for example 'ob_items' in PyTupleObject;
    - FMUT() means that the field is mutable;
    - FPYREF() means that we want to read or store a PyObject* reference;
    - FREAD_AS() reads the field with the width and sign of 'ctype'
      instead of its own: each use says why */
#define FARRAY(df) ((defield_t)((long)(df) | FIELD_ARRAY))
#define FMUT(df) ((defield_t)((long)(df) | FIELD_MUTABLE))
#define FPYREF(df)                                             \
    (extra_assert(1 << FIELD_SIZE2(df) == sizeof(PyObject *)), \
     (defield_t)((long)(df) | FIELD_PYOBJ_REF))
#define FREAD_AS(ctype, df)                                         \
    ((defield_t)(((long)(df) &                                      \
                  ~(((long)FIELD_SIZE2_MASK << FIELD_SIZE2_SHIFT) | \
                    FIELD_UNSIGNED)) |                              \
                 ((long)SIZE2_FROM_SIZE(sizeof(ctype))              \
                  << FIELD_SIZE2_SHIFT) |                           \
                 (IS_UNSIGNED(*(ctype *)0) ? FIELD_UNSIGNED : 0)))

/* inspection of a defield_t:
    - FIELDS_TOTAL(df) returns the number of fields of the structure
      defined so far, if 'df' is the defield_t of the last field;
    - FIELD_INDEX(df) returns the 0-based index of 'df' in vinfo->array;
    - 1<<FIELD_SIZE2(df) computes the size of the field 'df';
    - FIELD_C_OFFSET(df) is the offset of 'df' in the C structure. */
#define FIELDS_TOTAL(lastdf) (field_next_index(lastdf, false))
#define FIELD_INDEX(df) ((long)(df) & FIELD_INDEX_MASK)
#define FIELD_SIZE2(df) (((long)(df) >> FIELD_SIZE2_SHIFT) & FIELD_SIZE2_MASK)
#define FIELD_C_OFFSET(df) ((long)(df) >> FIELD_OFS_SHIFT)
#define FIELD_HAS_REF(df) ((long)(df) & FIELD_PYOBJ_REF)
#define CHECK_FIELD_INDEX(n) \
    extra_assert((unsigned)FIELD_INDEX(n) < FIELD_RESERVED_INDEX)

/* functions to read or write a field from or to the structure
   pointed to by 'vi': */
PSY_INLINE vinfo_t *
psyco_get_field(PsycoObject *po, vinfo_t *vi, defield_t df)
{
    return psyco_internal_getfld(po, FIELD_INDEX(df), df, vi,
                                 FIELD_C_OFFSET(df));
}
PSY_INLINE vinfo_t *
psyco_get_nth_field(PsycoObject *po, vinfo_t *vi, defield_t df, int index)
{
    long ofs = index << FIELD_SIZE2(df);
    return psyco_internal_getfld(po, FIELD_INDEX(df) + index, df, vi,
                                 FIELD_C_OFFSET(df) + ofs);
}
PSY_INLINE vinfo_t *
psyco_get_field_offset(PsycoObject *po, vinfo_t *vi, defield_t df, long offset)
{
    extra_assert((long)df & FIELD_MUTABLE);
    return psyco_internal_getfld(po, FIELD_RESERVED_INDEX, df, vi,
                                 FIELD_C_OFFSET(df) + offset);
}
EXTERNFN vinfo_t *
psyco_get_field_array(PsycoObject *po, vinfo_t *vi, defield_t df,
                      vinfo_t *vindex);
PSY_INLINE bool
psyco_put_field(PsycoObject *po, vinfo_t *vi, defield_t df, vinfo_t *value)
{
    return psyco_internal_putfld(po, FIELD_INDEX(df), df, vi,
                                 FIELD_C_OFFSET(df), value);
}
PSY_INLINE bool
psyco_put_nth_field(PsycoObject *po, vinfo_t *vi, defield_t df, int index,
                    vinfo_t *value)
{
    long ofs = index << FIELD_SIZE2(df);
    return psyco_internal_putfld(po, FIELD_INDEX(df) + index, df, vi,
                                 FIELD_C_OFFSET(df) + ofs, value);
}
PSY_INLINE bool
psyco_put_field_offset(PsycoObject *po, vinfo_t *vi, defield_t df, long offset,
                       vinfo_t *value)
{
    extra_assert((long)df & FIELD_MUTABLE);
    return psyco_internal_putfld(po, FIELD_RESERVED_INDEX, df, vi,
                                 FIELD_C_OFFSET(df) + offset, value);
}
EXTERNFN bool
psyco_put_field_array(PsycoObject *po, vinfo_t *vi, defield_t df,
                      vinfo_t *vindex, vinfo_t *value);

/* these special-case convenient functions do not return a new
   vinfo_t* reference that you have to worry about and eventually release;
   but they only work for immutable fields. */
PSY_INLINE vinfo_t *
psyco_get_const(PsycoObject *po, vinfo_t *vi, defield_t df)
{
    return psyco_internal_getfld(po, FIELD_INDEX(df),
                                 (defield_t)((long)df | FIELD_INTL_NOREF), vi,
                                 FIELD_C_OFFSET(df));
}
PSY_INLINE vinfo_t *
psyco_get_nth_const(PsycoObject *po, vinfo_t *vi, defield_t df, int index)
{
    long ofs = index << FIELD_SIZE2(df);
    return psyco_internal_getfld(po, FIELD_INDEX(df) + index,
                                 (defield_t)((long)df | FIELD_INTL_NOREF), vi,
                                 FIELD_C_OFFSET(df) + ofs);
}

/* "forgets" the saved value for the field 'df' in 'vi'.  Used when an
   immutable field changes after all, or when a virtual-time structure that
   stores mutable fields is computed (because the mutable fields can actually
   be mutated by anyone after the structure is computed). */
PSY_INLINE void
psyco_forget_field(PsycoObject *po, vinfo_t *vi, defield_t df)
{
    CHECK_FIELD_INDEX(df);
    vinfo_setitem(po, vi, FIELD_INDEX(df), NULL);
}
PSY_INLINE void
psyco_forget_nth_field(PsycoObject *po, vinfo_t *vi, defield_t df, int index)
{
    CHECK_FIELD_INDEX(df);
    vinfo_setitem(po, vi, FIELD_INDEX(df) + index, NULL);
}

/* to tell Psyco you are sure you know the value of a given field */
EXTERNFN void
psyco_assert_field(PsycoObject *po, vinfo_t *vi, defield_t df, long value);

PSY_INLINE int
field_next_index(defield_t df, bool ovf)
{
    if (df == NO_PREV_FIELD)
        return 0;
    else {
        int n = FIELD_INDEX(df);
        int field_size = 1 << FIELD_SIZE2(df);
        CHECK_FIELD_INDEX(df);
        /* arrays are variable-sized */
        extra_assert(!((long)df & FIELD_ARRAY));
        /* round up */
        n += (field_size + sizeof(long) - 1) / sizeof(long);
        if (ovf) /* check for index overflow */
            extra_assert(n == FIELD_INDEX(n));
        return n;
    }
}

/*****************************************************************/
/***   PsycoObject: state of the compiler                      ***/

struct PsycoObject_s {
    /* assembly code */
    code_t *code;      /* where the emitted code goes                */
    code_t *codelimit; /* do not write code past this limit          */
    /* the record of the next call written, which its no-op after it
       names (x64/iencoding.h:CALL_RECORD_HERE), or NULL for none */
    le_call_record_t *call_record;
    /* the next call written is a free's or a glue's, written inside the
       code of an operation: the point a replay to it reaches is right
       after it (dispatcher.c:psyco_handoff_point) */
    char call_replay;
    /* the function the next compiled call calls, borrowed, for its record
       (Python/frames.h:le_record_callee) */
    vinfo_t *call_callee;
    /* the next C call's arguments the frame owns, as a tuple of arguments
       made for it, for its record: a hand-off at the call frees them, as
       the code after it would (Python/frames.h:le_call_record_s) */
    vinfo_t *call_owned[8];
    char call_nowned;
    /* the next compiled call's callee is a coroutine's body started by its
       await (Python/frames.h:le_call_record_s) */
    char call_coro;
    /* the second word of a C call's CfReturnPair result, which the
       caller takes */
    vinfo_t *call_second;

    /* compiler private variables for producing and optimizing code */
    PROCESSOR_PSYCOOBJECT_FIELDS /* processor state                       */
        int respawn_cnt;         /* see psyco_prepare_respawn()           */
    CodeBufferObject *respawn_proxy; /* see psyco_prepare_respawn() */
    /* where LE_LOG_READ reads, in a replay, or appends: a link in the log
       of the block whose serial is log_serial; NULL before the first */
    struct le_log_entry_s **log_next;
    unsigned long log_serial;
    /* fz_respawn_value of the block a respawn just reached */
    long respawn_value;
    /* counts the bytecode instructions compiled: a value a meta holds
       without a reference was got in the current one */
    unsigned long insn_serial;
    unsigned long mp_serial; /* serial of the block started at the last merge
                                point: the facts stamped since then are in use
                                (dispatcher.c:compatible_unused_fact) */
    /* the loop head whose merge point began the block being compiled, or
       NULL, and how many passes of its loop were compiled straight before
       that block (vcompiler.c:loop_unrolls) */
    mergepoint_t *loop_from;
    int loop_passes;
    /* what run-time comparisons have shown on this path (codegen.c,
       "facts"), oldest first from facts_next, which is overwritten next.
       Part of the state: a snapshot keeps those about the values it holds
       and a merge point compares them (dispatcher.c, "facts"). A value is
       named by its address and serial, never read through them: it may
       have died since */
    struct le_fact_s {
        vinfo_t *lo, *hi;
        unsigned int lo_serial, hi_serial;
        char kind;  /* LE_FACT_*, 0 if the slot is empty */
        long bound; /* LE_FACT_BELOW's */
    } facts[LE_FACTS];
    int facts_next;
    /* the last comparison emitted, a op b or a op immed (b NULL), until the
       branch on its flags, at 'at', makes a fact of it */
    struct le_compared_s {
        code_t *at;
        vinfo_t *a, *b;
        unsigned int a_serial, b_serial;
        long immed;
        int op;
        condition_code_t cc;
    } compared;
    /* the merge point whose block the code being written belongs to, or
       NULL, and where that code's bytes not yet counted to it begin, or
       NULL (vcompiler.c:psyco_block_code_count) */
    mergepoint_t *block_mp;
    code_t *block_mark;
    /* the merge point being reached is reached from before it, not by a
       backward jump (pycompiler.c); 0 where not known */
    char loop_entry;
    pyc_data_t pr; /* private language-dependent data       */
    /* set when a C call that may block is emitted (psyco_generic_call);
       pycompiler.c clears it before each instruction and tests eval_breaker
       after a CALL_* that set it (breaker_after_call) */
    char blocking_call;
#if LE_CODESTATS
    code_t *cs_mark;     /* where the current instruction's code began */
    PyCodeObject *cs_co; /* ... and the instruction (pycompiler.c) */
    int cs_instr;
#endif

    /* finally, the description of variable stages. This is the data against
       which state matches and synchronizations are performed. */
    vinfo_array_t vlocals; /* all the 'vinfo_t' variables             */
                           /* variable-sized array! */
};

#define PSYCOOBJECT_SIZE(arraycnt)                                    \
    offsetof(PsycoObject, vlocals) + offsetof(vinfo_array_t, items) + \
        (arraycnt) * sizeof(vinfo_t *)

/* The locals of inlined level 'level' of 'po': 0 is the machine frame's,
   pr.inline_depth po's own. Each level's LOC_INLINING record holds its
   parent's after its first TOTAL_LOC_INLINE items (Python/pycheader.h). */
PSY_INLINE vinfo_t **
psyco_level_vlocals(PsycoObject *po, int level)
{
    vinfo_t **items = po->vlocals.items;
    int d;
    for (d = po->pr.inline_depth; d > level; d--)
        items = items[INDEX_LOC_INLINING]->array->items + TOTAL_LOC_INLINE;
    return items;
}

/* how many locals psyco_level_vlocals gives */
PSY_INLINE int
psyco_level_vlocals_count(PsycoObject *po, int level)
{
    vinfo_t **items = po->vlocals.items;
    int d, n = po->vlocals.count;
    for (d = po->pr.inline_depth; d > level; d--) {
        vinfo_array_t *a = items[INDEX_LOC_INLINING]->array;
        items = a->items + TOTAL_LOC_INLINE;
        n = a->count - TOTAL_LOC_INLINE;
    }
    return n;
}

/* the record level 'level' (1 to pr.inline_depth) was inlined with: its
   LOC_INLINING's items */
PSY_INLINE vinfo_t **
psyco_level_record(PsycoObject *po, int level)
{
    return psyco_level_vlocals(po, level)[INDEX_LOC_INLINING]->array->items;
}

/* the code of level 'level' */
PSY_INLINE PyCodeObject *
psyco_level_code(PsycoObject *po, int level)
{
    if (level == po->pr.inline_depth)
        return po->pr.co;
    return (PyCodeObject *)CompileTime_Get(
               psyco_level_record(po, level + 1)[LOC_INLINE_CO]->source)
        ->value;
}

/* move 'vsource->source' into 'vtarget->source'. Must be the last reference
   to 'vsource', which is freed. 'vsource' must have no array, and
   'vtarget->source' must hold no reference to anything. In short, this
   function must not be used except by virtual-time computers. */
EXTERNFN void
vinfo_move(PsycoObject *po, vinfo_t *vtarget, vinfo_t *vsource);

/*****************************************************************/
/***   Compiler language-independent functions                 ***/

/* compilation */

/* Main compiling function. Emit machine code corresponding to the state
   'po'. The compiler produces its code into 'code' and the return value is
   the end of the written code. 'po' is freed. 'mp' is the current mergepoint
   position or NULL if there is no mergepoint here.

   Be sure to call clear_tmp_marks(&po->vlocals) before this function.

   'continue_compilation' is normally false. When compile() is called
   during the compilation of 'po', 'continue_compilation' is true and
   psyco_compile() may return NULL to tell the caller to continue the
   compilation of 'po' itself. The sole purpose of this is to reduce the
   depth of recursion of the C stack.
*/
EXTERNFN code_t *
psyco_compile(PsycoObject *po, mergepoint_t *mp, bool continue_compilation);

/* whether 'mp' has compiled as many blocks as tier 't' allows, or as much
   code (vcompiler.c) */
EXTERNFN bool
mp_capped(const le_tier_t *t, mergepoint_t *mp);
/* counts the code written since 'po->block_mark' to the merge point of the
   block it belongs to, and clears the mark: the main loop marks each
   instruction's start, and the code goes on elsewhere at a merge point,
   a pause and a jump to a new extent */
#define BLOCK_CODE_STEP_MAX 65536
EXTERNFN void
psyco_block_code_count(PsycoObject *po);

/* Conditional compilation: the state 'po' is compiled to be executed only if
   'condition' holds. In general this creates a coding pause for it to be
   compiled later. It always makes a copy of 'po' so that the original can be
   used to compile the other case ('not condition'). 'condition' must not be
   CC_ALWAYS_xxx here. 'mp' is the current mergepoint position or NULL if there
   is no mergepoint here.
*/
EXTERNFN void
psyco_compile_cond(PsycoObject *po, mergepoint_t *mp,
                   condition_code_t condition);

/* Simplified interface to compile() without using a previously
   existing code buffer. Return a new code buffer. */
EXTERNFN CodeBufferObject *
psyco_compile_code(PsycoObject *po, mergepoint_t *mp);

/* management functions; see comments in compiler.c */
#if ALL_CHECKS
EXTERNFN void
psyco_assert_coherent1(PsycoObject *po, bool full);
#else
#define psyco_assert_coherent1(po, full) \
    do {                                 \
    } while (0) /* nothing */
#endif
#define psyco_assert_coherent(po) psyco_assert_coherent1(po, true)

/* construction */
PSY_INLINE PsycoObject *
PsycoObject_New(int vlocalscnt)
{
    int psize = PSYCOOBJECT_SIZE(vlocalscnt);
    PsycoObject *po = (PsycoObject *)PyMem_MALLOC(psize);
    if (po == NULL || LE_FAIL(LE_FAIL_PSYCOOBJECT))
        OUT_OF_MEMORY();
    memset(po, 0, psize);
    return po;
}
EXTERNFN PsycoObject *
psyco_duplicate(PsycoObject *po); /* internal */
PSY_INLINE PsycoObject *
PsycoObject_Duplicate(PsycoObject *po)
{
    clear_tmp_marks(&po->vlocals);
    return psyco_duplicate(po);
}
EXTERNFN void
PsycoObject_Delete(PsycoObject *po);
PSY_INLINE PsycoObject *
PsycoObject_Resize(PsycoObject *po, int nvlocalscnt)
{
    int psize = PSYCOOBJECT_SIZE(nvlocalscnt);
    po = (PsycoObject *)PyMem_REALLOC(po, psize);
    if (po == NULL)
        OUT_OF_MEMORY();
    return po;
}
/* all facts dropped */
PSY_INLINE void
psyco_facts_forget(PsycoObject *po)
{
    memset(po->facts, 0, sizeof(po->facts));
    po->facts_next = 0;
    po->compared.at = NULL;
}
PSY_INLINE bool
psyco_facts_any(PsycoObject *po)
{
    int i;
    for (i = 0; i < LE_FACTS; i++)
        if (po->facts[i].kind != 0)
            return true;
    return false;
}
/* whether a fact of 'kind' about the live 'lo' (and 'hi', or 'bound')
   holds in 'po' (codegen.c) */
EXTERNFN bool
psyco_fact_known(PsycoObject *po, int kind, vinfo_t *lo, vinfo_t *hi,
                 long bound);
/* end of PsycoObject construction */

EXTERNFN mergepoint_t *
PsycoObject_Ready(PsycoObject *po);
EXTERNFN PsycoObject *
PsycoObject_FromCode(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                     co_report_t *mergepoints, int recursion);
EXTERNFN PsycoObject *
PsycoObject_FromBody(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                     co_report_t *merge_points, int recursion, long *need);
/* fixes the globals and builtins of an entry's frame, and holds the
   globals' constant for the entry (vcompiler.c) */
EXTERNFN void *
psyco_entry_globals_fix(PsycoObject *po);
/* lets go of what psyco_entry_globals_fix held; 'dead': the dict is being
   freed */
EXTERNFN void
psyco_entry_globals_release(void *held, bool dead);
/* A frame of 'co', whose one parameter is 'self', entered with a dying
   compact block of 'layout' as self (eval_hook.c:le_del_call): its word
   is the block's address, given by the caller, which holds the block
   while the code runs */
EXTERNFN PsycoObject *
PsycoObject_FromDel(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                    co_report_t *merge_points, int recursion, void *layout);
#if LE_CODESTATS
/* the state each new block at a merge point starts from, for
   lejit._core._codestats() */
EXTERNVAR PyObject *psyco_codestats_states;
#endif
#endif /* _VCOMPILER_H */
