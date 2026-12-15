/*
 * psyco_compile() makes the merge-point decision. It compares the current
 * state with the snapshots stored at this merge point
 * (dispatcher.c:psyco_compatible):
 *   - exact match:   emit unification moves and jump to the existing code;
 *   - partial match: un-promote the differing constants to run-time and retry;
 *   - no match:      start new code (or a coding pause if the buffer is full),
 *                    unless the merge point is capped (mp_capped):
 *                    then forget the ints' known values and the constants
 *                    that differ between its blocks, and retry.
 * A coding pause is a stub that compiles the continuation only when execution
 * first reaches it.
 *
 * Field access (psyco_internal_getfld/putfld) folds loads from compile-time
 * objects in C and caches results in vinfo->array, except the type of a
 * constant whose class can be assigned, which is checked.
 *
 * Code buffers, machine code, stub records and the references constants
 * held belong to the piece whose code is compiled (codemanager.h), and are
 * released when the mark frees it; a buffer is returned borrowed.
 */
#include "vcompiler.h"
#include "generators.h"
#include "Python/pycompiler.h"
#include "Python/frames.h"
#include "Objects/pobject.h"
#include "Objects/pboolobject.h"
#include "Objects/pfloatobject.h"
#include "Objects/plongobject.h"
#include "Objects/pdictobject.h"
#include "codemanager.h"
#include "dispatcher.h"
#include "mergepoints.h"
#include "psyfunc.h"
#include "pycodegen.h"
#include "v_mem_mov.h"
#include <idispatcher.h>
#include "initialize.h"

DEFINEVAR const long psyco_zero = 0;
DEFINEVAR source_virtual_t psyco_vsource_not_important;

/* the allowances (vcompiler.h:le_tier_t); a build can set tier 0's */
#ifndef TIER0_INLINE_DEPTH
#define TIER0_INLINE_DEPTH 5
#endif
#ifndef TIER0_INLINE_WEIGHT
#define TIER0_INLINE_WEIGHT 16
#endif
#ifndef TIER0_INLINE_CHAIN_WEIGHT
#define TIER0_INLINE_CHAIN_WEIGHT 32
#endif
#ifndef TIER0_INLINE_COPIES
#define TIER0_INLINE_COPIES 4
#endif
#ifndef TIER0_INLINE_PLACES
#define TIER0_INLINE_PLACES 4
#endif
#ifndef TIER0_MP_BLOCK_CAP
#define TIER0_MP_BLOCK_CAP 32
#endif
#ifndef TIER0_MP_BLOCKS_KEPT
#define TIER0_MP_BLOCKS_KEPT 6
#endif
#ifndef TIER0_MP_CODE_PER_INSTR
#define TIER0_MP_CODE_PER_INSTR 64
#endif
#ifndef TIER0_LOOP_UNROLL_PASSES
#define TIER0_LOOP_UNROLL_PASSES 4
#endif
#ifndef TIER0_MEGAMORPHIC
#define TIER0_MEGAMORPHIC MEGAMORPHIC_MAX
#endif
#ifndef TIER0_RETURN_VERSIONS
#define TIER0_RETURN_VERSIONS LE_RETURN_VERSIONS
#endif
#ifndef TIER0_NESTED_WEIGHT
#define TIER0_NESTED_WEIGHT NESTED_WEIGHT_END
#endif
DEFINEVAR const le_tier_t le_tiers[LE_TIERS] = {
    {
        .inline_depth = TIER0_INLINE_DEPTH,
        .inline_weight = TIER0_INLINE_WEIGHT,
        .inline_chain_weight = TIER0_INLINE_CHAIN_WEIGHT,
        .inline_copies = TIER0_INLINE_COPIES,
        .inline_places = TIER0_INLINE_PLACES,
        .mp_block_cap = TIER0_MP_BLOCK_CAP,
        .mp_blocks_kept = TIER0_MP_BLOCKS_KEPT,
        .mp_code_per_instr = TIER0_MP_CODE_PER_INSTR,
        .loop_unroll_passes = TIER0_LOOP_UNROLL_PASSES,
        .megamorphic = TIER0_MEGAMORPHIC,
        .return_versions = TIER0_RETURN_VERSIONS,
        .nested_weight = TIER0_NESTED_WEIGHT,
    },
};
/* the maxima size arrays, and a kind weighing NW_FORCE must always be
   forced */
_Static_assert(TIER0_INLINE_DEPTH <= LE_INLINE_DEPTH &&
                   TIER0_MEGAMORPHIC <= MEGAMORPHIC_MAX &&
                   TIER0_RETURN_VERSIONS <= LE_RETURN_VERSIONS &&
                   TIER0_NESTED_WEIGHT <= NESTED_WEIGHT_END,
               "a tier's allowance is past its maximum");

/*****************************************************************/

BLOCKALLOC_IMPLEMENTATION(vinfo, vinfo_t, 8192)
DEFINEVAR unsigned int psyco_vinfo_serial = 0;
BLOCKALLOC_IMPLEMENTATION(sk, source_known_t, 4096)

/*****************************************************************/

DEFINEFN
vinfo_array_t *
array_grow1(vinfo_array_t *array, int ncount)
{
    int i = array->count;
    extra_assert(ncount > i);
    if (i == 0)
        array = PyMem_MALLOC(offsetof(vinfo_array_t, items) +
                             ncount * sizeof(vinfo_t *));
    else
        array = PyMem_REALLOC(array, offsetof(vinfo_array_t, items) +
                                         ncount * sizeof(vinfo_t *));
    if (array == NULL || LE_FAIL(LE_FAIL_ARRAY))
        OUT_OF_MEMORY();
    array->count = ncount;
    while (i < ncount) array->items[i++] = NULL;
    return array;
}

DEFINEFN
void
vinfo_array_shrink(PsycoObject *po, vinfo_t *vi, int ncount)
{
    vinfo_array_t *array = vi->array;
    int i = array->count;
    if (i <= ncount)
        return;
    /* a borrowed item keeps its list until it is owned */
    if (ncount <= iBORROWED_FROM && PsycoItem_Borrowed(vi)) {
        PsycoItem_Own(po, vi);
        array = vi->array;
        if ((i = array->count) <= ncount)
            return;
    }

    while (i > ncount) {
        vinfo_t *v1 = array->items[--i];
        if (v1 != NULL) {
            array->items[i] = NULL;
            vinfo_decref(v1, po);
        }
    }
    if (ncount == 0) {
        PyMem_FREE(array);
        array = NullArray;
    }
    else {
        array = PyMem_REALLOC(array, offsetof(vinfo_array_t, items) +
                                         ncount * sizeof(vinfo_t *));
        if (array == NULL)
            OUT_OF_MEMORY();
        array->count = ncount;
    }
    vi->array = array;
}

/*****************************************************************/

DEFINEFN
void
sk_release(source_known_t *sk)
{
    /* Code may hold the object's address, or that of anything reached from
       it, so the piece the constant was made under holds it until its code
       dies (sk_new). Another piece's code can have used it only if the
       constant came to it as a callee's argument, and a callee holds every
       constant it was given (psyfunc.c:compile_callee). The piece, not the
       source_known_t, holds it so that every reference a piece has is in
       its set, where the scan sees it (codemanager.c). */
    sk_delete(sk);
}

static vinfo_t *
vinfo_copy(vinfo_t *vi)
{
    vinfo_t *result = vinfo_new_skref(vi->source);
    if ((result->type_hint = vi->type_hint) != NULL)
        sk_incref(result->type_hint);
    result->array = vi->array;
    if (result->array->count > 0) {
        result->array = array_new(result->array->count);
        duplicate_array(result->array, vi->array);
    }
    return result;
}

DEFINEFN
void
vinfo_release(vinfo_t *vi, PsycoObject *po)
{
    /* a virtual instance whose class has a finaliser is made compact as
       it dies, and let go of as a block, whose free runs it */
    if (po != NULL && is_virtualtime(vi->source))
        PsycoInstance_Dying(po, vi);
    switch (gettime(vi->source)) {
        case RunTime:
            if (po != NULL) {
                if (has_rtref(vi->source)) {
                    /* write Py_DECREF() when releasing the last reference to
                       a run-time vinfo_t holding a reference to a Python
                       object */
                    if (is_maybe_null(vi->source))
                        psyco_xdecref_rt(po, vi);
                    else
                        psyco_decref_rt(po, vi);
                }
                RTVINFO_RELEASE(vi->source);
            }
            break;

        case CompileTime:
            sk_decref(CompileTime_Get(vi->source));
            break;

        case VirtualTime:
            PsycoDict_Released(vi);
            PsycoInstance_Released(vi);
            if (po != NULL) {
                int i;
                for (i = 0; i < HAVE_CCREG; i++)
                    if (vi == po->ccregs[i])
                        po->ccregs[i] = NULL;
            }
            break;
    }

    /* must be after the switch because psyco_decref_rt() did use the
       array to extract any available type information to speed up Py_DECREF().
     */
    if (vi->array != NullArray) {
        /* a compact value's block freed with it, where its layout holds
           no reference, is freed with a plain call (psyco_decref_rt) */
        vinfo_t *raw = po != NULL ? PsycoCompact_RawBlock(vi) : NULL;
        le_layout_t *gen_layout = NULL;
        vinfo_t *gen = po != NULL && raw == NULL
                           ? PsycoCompact_GenBlock(vi, &gen_layout)
                           : NULL;
        if (raw != NULL) {
            vinfo_t *outer = psyco_raw_block_word;
            psyco_raw_block_word = raw;
            array_delete(vi->array, po);
            psyco_raw_block_word = outer;
        }
        else if (gen != NULL) {
            /* a generator's block, freed inline where it has ended
               (psyco_decref_rt) */
            vinfo_t *outer = psyco_gen_block_word;
            le_layout_t *outer_layout = psyco_gen_block_layout;
            psyco_gen_block_word = gen;
            psyco_gen_block_layout = gen_layout;
            array_delete(vi->array, po);
            psyco_gen_block_word = outer;
            psyco_gen_block_layout = outer_layout;
        }
        else
            array_delete(vi->array, po);
    }
    if (vi->type_hint != NULL)
        sk_decref(vi->type_hint);

#if ALL_CHECKS
    /* only virtual-time vinfos are allowed in po->ccreg */
    if (po != NULL) {
        int i;
        for (i = 0; i < HAVE_CCREG; i++) extra_assert(vi != po->ccregs[i]);
    }
#endif
    psyco_llfree_vinfo(vi);
}

DEFINEFN
void
vinfo_move(PsycoObject *po, vinfo_t *vtarget, vinfo_t *vsource)
{
    Source src = vsource->source;

#if ALL_CHECKS
    extra_assert(!is_virtualtime(src));
    if (is_compiletime(src)) {
        /* a compile-time vinfo may only hold compile-time subitems */
        int j;
        for (j = 0; j < vtarget->array->count; j++)
            extra_assert(vtarget->array->items[j] == NULL ||
                         is_compiletime(vtarget->array->items[j]->source));
    }
#endif

    extra_assert(vsource->array == NullArray);
    /* a value of its own now: what was known about the old one is not */
    vtarget->serial = ++psyco_vinfo_serial;
    vtarget->source = src;
    if (is_runtime(src))
        RTVINFO_MOVE(src, vtarget);
    extra_assert(vsource->refcount == 1);
    if (vsource->type_hint != NULL)
        sk_decref(vsource->type_hint);
    psyco_llfree_vinfo(vsource);
    clear_tmp_marks(vtarget->array);
    psyco_simplify_array(vtarget->array, po);
}

DEFINEFN
bool
vinfo_would_be_recursive(vinfo_t *vi, vinfo_t *newitem)
{
    vinfo_array_t *array;
    int i;
    if (newitem == vi)
        return true;
    array = newitem->array;
    i = array->count;
    while (i--)
        if (array->items[i] != NULL)
            if (vinfo_would_be_recursive(vi, array->items[i]))
                return true;
    return false;
}

DEFINEFN
void
clear_tmp_marks(vinfo_array_t *array)
{
    /* clear all 'tmp' fields in the array, recursively */
    int i = array->count;
    while (i--)
        if (array->items[i] != NULL) {
            array->items[i]->tmp = NULL;
            if (array->items[i]->array != NullArray)
                clear_tmp_marks(array->items[i]->array);
        }
}

DEFINEFN bool
psyco_held_in(vinfo_array_t *a, vinfo_t *v)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *w = a->items[i];
        if (w == v)
            return true;
        if (w != NULL && w->array != NullArray && !is_compiletime(w->source) &&
            psyco_held_in(w->array, v))
            return true;
    }
    return false;
}

#if ALL_CHECKS
DEFINEFN
void
assert_cleared_tmp_marks(vinfo_array_t *array)
{
    /* assert that all 'tmp' fields are NULL */
    int i = array->count;
    while (i--)
        if (array->items[i] != NULL) {
            extra_assert(array->items[i]->tmp == NULL);
            if (array->items[i]->array != NullArray)
                assert_cleared_tmp_marks(array->items[i]->array);
        }
}

static bool
array_contains(vinfo_array_t *array, vinfo_t *vi)
{
    bool result = false;
    int i = array->count;
    while (i--)
        if (array->items[i] != NULL) {
            if (array->items[i] == vi)
                result = true;
            if (array->items[i]->array != NullArray) {
                if (is_compiletime(array->items[i]->source))
                    extra_assert(!array_contains(array->items[i]->array, vi));
                else if (array_contains(array->items[i]->array, vi))
                    result = true;
            }
        }
    return result;
}

DEFINEFN
void
assert_array_contains_nonct(vinfo_array_t *array, vinfo_t *vi)
{
    /* check that 'vi' appears at least once in 'array', and
       never appears as subitem of a compile-time vinfo_t */
    extra_assert(array_contains(array, vi));
}

static void
coherent_array(vinfo_array_t *source, PsycoObject *po, int found[],
               bool allow_any)
{
    int i = source->count;
    while (i--)
        if (source->items[i] != NULL) {
            Source src = source->items[i]->source;
            extra_assert(allow_any || is_compiletime(src));
            switch (gettime(src)) {
                case RunTime:
                    /* test that we don't have an unreasonably high value
                       although it might still be correct in limit cases */
                    extra_assert(getstack(src) < RunTime_StackMax / 2);
                    RTVINFO_CHECK(po, source->items[i], found);
                    break;
                case CompileTime:
                case VirtualTime:
                    break;
                default:
                    psyco_fatal_msg("gettime() corrupted");
            }
            if (psyco_vsource_cc(src) != CC_ALWAYS_FALSE) {
                int index = INDEX_CC(psyco_vsource_cc(src));
                extra_assert(po->ccregs[index] == source->items[i]);
                found[REG_TOTAL + index] = 1;
            }
            if (source->items[i]->array != NullArray)
                coherent_array(source->items[i]->array, po, found,
                               !is_compiletime(src));
        }
}

static void
hack_refcounts(vinfo_array_t *source, int delta, int mvalue)
{
    int i = source->count;
    while (i--)
        if (source->items[i] != NULL) {
            long rc = source->items[i]->refcount;
            rc = ((rc + delta) & 0xFFFF) + (rc & 0x10000);
            source->items[i]->refcount = rc;
            if ((rc & 0x10000) == mvalue) {
                source->items[i]->refcount ^= 0x10000;
                if (source->items[i]->array != NullArray)
                    hack_refcounts(source->items[i]->array, delta, mvalue);
            }
        }
}

static vinfo_t *
nonnull_refcount(vinfo_array_t *source)
{
    int i = source->count;
    while (i--)
        if (source->items[i] != NULL) {
            if (source->items[i]->refcount != 0x10000) {
                fprintf(stderr, "nonnull_refcount: item %d\n", i);
                return source->items[i];
            }
            if (source->items[i]->array != NullArray) {
                vinfo_t *result = nonnull_refcount(source->items[i]->array);
                if (result != NULL) {
                    fprintf(stderr, "nonnull_refcount: in array item %d\n", i);
                    return result;
                }
            }
        }
    return NULL;
}

DEFINEFN
void
psyco_assert_coherent1(PsycoObject *po, bool full)
{
    union {
        vinfo_array_t a;
        char room[offsetof(vinfo_array_t, items) + 3 * sizeof(vinfo_t *)];
    } extra_refs;
    vinfo_array_t *debug_extra_refs = &extra_refs.a;
    int found[REG_TOTAL + HAVE_CCREG];
    int i;
    vinfo_t *err;
    for (i = 0; i < REG_TOTAL + HAVE_CCREG; i++) found[i] = 0;
    debug_extra_refs->count = 3;
    debug_extra_refs->items[0] =
        po->pr.exc; /* normally private to pycompiler.c,*/
    debug_extra_refs->items[1] =
        po->pr.val; /* but this is for debugging only */
    debug_extra_refs->items[2] = po->pr.tb; /* run-time after END_FINALLY */
    coherent_array(&po->vlocals, po, found, true);
    coherent_array(debug_extra_refs, po, found, true);
    if (full) {
        RTVINFO_CHECKED(po, found);
        for (i = 0; i < HAVE_CCREG; i++)
            if (!found[REG_TOTAL + i])
                extra_assert(po->ccregs[i] == NULL);
        hack_refcounts(&po->vlocals, -1, 0);
        hack_refcounts(debug_extra_refs, -1, 0);
        err = nonnull_refcount(&po->vlocals);
        hack_refcounts(debug_extra_refs, +1, 0x10000);
        hack_refcounts(&po->vlocals, +1, 0x10000);
        extra_assert(!err); /* see nonnull_refcounts() */
    }
}
#endif /* ALL_CHECKS */

/* while psyco_duplicate copies dup_from into dup_to: the facts and the
   last comparison of dup_to name the copies of the values they name */
static PsycoObject *dup_from = NULL, *dup_to;

static void
dup_fact_seen(vinfo_t *sourcevi, vinfo_t *targetvi)
{
    int j;
    for (j = 0; j < LE_FACTS; j++) {
        struct le_fact_s *f = &dup_from->facts[j];
        if (f->kind == 0)
            continue;
        if (f->lo == sourcevi && f->lo_serial == sourcevi->serial) {
            dup_to->facts[j].lo = targetvi;
            dup_to->facts[j].lo_serial = targetvi->serial;
        }
        if (f->hi == sourcevi && f->hi_serial == sourcevi->serial) {
            dup_to->facts[j].hi = targetvi;
            dup_to->facts[j].hi_serial = targetvi->serial;
        }
    }
    if (dup_from->compared.at != NULL) {
        struct le_compared_s *c = &dup_from->compared;
        if (c->a == sourcevi && c->a_serial == sourcevi->serial) {
            dup_to->compared.a = targetvi;
            dup_to->compared.a_serial = targetvi->serial;
        }
        if (c->b == sourcevi && c->b_serial == sourcevi->serial) {
            dup_to->compared.b = targetvi;
            dup_to->compared.b_serial = targetvi->serial;
        }
    }
}

/* the facts dup_to has about values it doesn't hold dropped */
static void
dup_facts_end(void)
{
    int j;
    for (j = 0; j < LE_FACTS; j++) {
        struct le_fact_s *f = &dup_to->facts[j], *g = &dup_from->facts[j];
        if (f->kind != 0 &&
            (f->lo == g->lo || (f->kind == LE_FACT_LT && f->hi == g->hi)))
            memset(f, 0, sizeof(*f));
    }
    if (dup_to->compared.at != NULL &&
        (dup_to->compared.a == dup_from->compared.a ||
         (dup_from->compared.b != NULL &&
          dup_to->compared.b == dup_from->compared.b)))
        dup_to->compared.at = NULL;
    dup_from = NULL;
}

DEFINEFN
void
duplicate_array(vinfo_array_t *target, vinfo_array_t *source)
{
    /* make a depth copy of an array.
       Same requirements as psyco_duplicate().
       Do not use for arrays of length 0. */
    int i;
    for (i = 0; i < source->count; i++) {
        vinfo_t *sourcevi = source->items[i];
        if (sourcevi == NULL)
            target->items[i] = NULL;
        else if (sourcevi->tmp != NULL) {
            target->items[i] = sourcevi->tmp;
            target->items[i]->refcount++;
        }
        else {
            vinfo_t *targetvi = vinfo_copy(sourcevi);
            targetvi->tmp = NULL;
            target->items[i] = sourcevi->tmp = targetvi;
            if (dup_from != NULL)
                dup_fact_seen(sourcevi, targetvi);
        }
    }
    target->count = source->count;
}

DEFINEFN
PsycoObject *
psyco_duplicate(PsycoObject *po)
{
    /* Requires that all 'tmp' marks in 'po' are cleared.
       In the new copy all 'tmp' marks will be cleared. */

    PsycoObject *result = PsycoObject_New(po->vlocals.count);
    psyco_assert_coherent(po);
    assert_cleared_tmp_marks(&po->vlocals);
    if (psyco_facts_any(po) || po->compared.at != NULL) {
        memcpy(result->facts, po->facts, sizeof(po->facts));
        result->facts_next = po->facts_next;
        result->compared = po->compared;
        dup_from = po;
        dup_to = result;
    }
    duplicate_array(&result->vlocals, &po->vlocals);
    if (dup_from != NULL)
        dup_facts_end();

    /* set the register pointers of 'result' to the new vinfo_t's */
    DUPLICATE_PROCESSOR(result, po);

    /* the rest of the data is copied with no change */
    result->respawn_cnt = po->respawn_cnt;
    result->respawn_value = po->respawn_value;
    result->respawn_proxy = po->respawn_proxy;
    result->mp_serial = po->mp_serial;
    result->loop_from = po->loop_from;
    result->loop_passes = po->loop_passes;
    result->block_mp = po->block_mp;
    result->code = po->code;
    result->codelimit = po->codelimit;
    pyc_data_duplicate(&result->pr, &po->pr);

    assert_cleared_tmp_marks(&result->vlocals);
    psyco_assert_coherent(result);
    return result;
}

DEFINEFN void
PsycoObject_Delete(PsycoObject *po)
{
#if LE_CODESTATS
    psyco_codestats_delete(po);
#endif
    psyco_block_code_count(po);
    pyc_data_release(&po->pr);
    deallocate_array(&po->vlocals, NULL);
    PyMem_FREE(po);
}

/* The calls that make a virtual value real (an allocation) count as
   making it, as if no Python may run, so they don't make virtual instances
   real (pobject.c:PsycoInstance_MakeReal): one may hold the value being
   made, and would make it again. */
DEFINEFN
bool
psyco_compute_virtual(PsycoObject *po, vinfo_t *vi)
{
    char instances = po->pr.instances;
    bool made;
    po->pr.instances = 0;
    made = VirtualTime_Get(vi->source)->compute_fn(po, vi);
    po->pr.instances = instances;
    extra_assert(!made || !is_virtualtime(vi->source));
    return made;
}

static bool
limit_nested_weight(PsycoObject *po, vinfo_array_t *array, int nw_index,
                    signed char nw_end, bool (*spared)(vinfo_t *),
                    bool (*settle)(PsycoObject *, vinfo_t *))
{
    signed char nw;
    int i;
    for (i = array->count; i--;) {
        vinfo_t *vi = array->items[i];
        if (vi != NULL) {
            nw = nw_end;
            if (is_virtualtime(vi->source)) {
                source_virtual_t *sv = VirtualTime_Get(vi->source);
                nw -= spared != NULL && spared(vi)
                          ? sv->nested_weight[NWI_NORMAL]
                          : sv->nested_weight[nw_index];
                if (nw <= 0) {
                    /* maximum reached, force out of virtual-time */
                    if (!(settle != NULL ? settle(po, vi)
                                         : compute_vinfo(vi, po)))
                        return false;
                    /* vi->array may be modified by compute_fn() */
                    continue;
                }
            }
            if (vi->array != NullArray)
                if (!limit_nested_weight(po, vi->array, nw_index, nw, spared,
                                         settle))
                    return false;
        }
    }
    return true;
}

DEFINEFN
bool
psyco_limit_nested_weight_ex(PsycoObject *po, vinfo_array_t *array,
                             int nw_index, signed char nw_end,
                             bool (*spared)(vinfo_t *))
{
    return limit_nested_weight(po, array, nw_index, nw_end, spared, NULL);
}

DEFINEFN
bool
psyco_limit_nested_weight_settle(PsycoObject *po, vinfo_array_t *array,
                                 int nw_index, signed char nw_end,
                                 bool (*settle)(PsycoObject *, vinfo_t *))
{
    return limit_nested_weight(po, array, nw_index, nw_end, NULL, settle);
}

DEFINEFN
bool
psyco_limit_nested_weight(PsycoObject *po, vinfo_array_t *array, int nw_index,
                          signed char nw_end)
{
    return psyco_limit_nested_weight_ex(po, array, nw_index, nw_end, NULL);
}

DEFINEFN
long
direct_read_vinfo(vinfo_t *vi, char *data)
{
    int sindex;
    if (vi == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "undefined value");
        return -1;
    }
    switch (gettime(vi->source)) {
        case RunTime:
            sindex = getstack(vi->source);
            return *(long *)(data + sindex);

        case CompileTime:
            return CompileTime_Get(vi->source)->value;

        default:
            Py_FatalError("Psyco: virtual-time direct_read_vinfo");
            return 0;
    }
}

/* the objects built while psyco_direct_once_begin is on, each held */
static struct {
    vinfo_t *vi;
    PyObject *o;
} *once;
static int nonce = -1, once_size;

DEFINEFN int
psyco_direct_once_begin(void)
{
    /* nested in another: what it builds is kept until the outer one ends */
    if (nonce >= 0)
        return -2;
    nonce = 0;
    return -1;
}

DEFINEFN void
psyco_direct_once_put(vinfo_t *vi, PyObject *o)
{
    if (nonce < 0 ||
        le_grow(&once, &once_size, nonce + 1, 16, sizeof *once) < 0)
        return; /* out of memory: built again where held again */
    Py_INCREF(o);
    once[nonce].vi = vi;
    once[nonce++].o = o;
}

DEFINEFN void
psyco_direct_once_end(int was)
{
    if (was == -2)
        return;
    while (nonce > 0) Py_DECREF(once[--nonce].o);
    nonce = -1;
}

DEFINEVAR PyObject *(*le_direct_reader)(vinfo_t *vi, char *data) = NULL;

DEFINEFN PyObject *
psyco_direct_once_get(vinfo_t *vi)
{
    int i;
    for (i = 0; i < nonce; i++)
        if (once[i].vi == vi) {
            Py_INCREF(once[i].o);
            return once[i].o;
        }
    return NULL;
}

DEFINEFN
PyObject *
direct_xobj_vinfo(vinfo_t *vi, char *data)
{
    int sindex;
    PyObject *o = NULL;
    if (vi != NULL) {
        switch (gettime(vi->source)) {
            case RunTime:
                sindex = getstack(vi->source);
                o = *(PyObject **)(data + sindex);
                break;

            case CompileTime:
                o = (PyObject *)CompileTime_Get(vi->source)->value;
                break;

            case VirtualTime: {
                source_virtual_t *sv = VirtualTime_Get(vi->source);
                int i;
                if (le_direct_reader != NULL)
                    return le_direct_reader(vi, data);
                if (sv->direct_compute_fn == NULL)
                    Py_FatalError("Psyco: value not directly computable");
                if (nonce < 0)
                    return sv->direct_compute_fn(vi, data);
                for (i = 0; i < nonce; i++)
                    if (once[i].vi == vi) {
                        Py_INCREF(once[i].o);
                        return once[i].o;
                    }
                o = sv->direct_compute_fn(vi, data);
                if (o != NULL)
                    psyco_direct_once_put(vi, o);
                return o;
            }
        }
        Py_XINCREF(o);
    }
    return o;
}

/*****************************************************************/

PSY_INLINE vinfo_t *
field_read(PsycoObject *po, vinfo_t *vi, long offset, vinfo_t *vindex,
           defield_t df, bool newref)
{
    vinfo_t *result = v_mem_mov(po, NULL, vi, vindex, offset, FIELD_SIZE2(df),
                                ((long)df & FIELD_UNSIGNED) == 0);
    if ((long)df & FIELD_NONNEG) {
        assert_nonneg(result);
    }
    if (newref && FIELD_HAS_REF(df)) {
        /* the container 'vi' could be freed while the
           field 'result' is still in use */
        need_reference(po, result);
    }
    return result;
}

DEFINEFN
vinfo_t *
psyco_internal_getfld(PsycoObject *po, int findex, defield_t df, vinfo_t *vi,
                      long offset)
{
    bool newref = !((long)df & FIELD_INTL_NOREF);
    vinfo_t *vf;
    /* a borrowed item's list is there: it is owned, and the place a
       field's again */
    if (findex == iBORROWED_FROM && PsycoItem_Borrowed(vi))
        PsycoItem_Own(po, vi);
    if (is_virtualtime(vi->source)) {
        vf = vinfo_getitem(vi, findex);
        if (vf != NULL)
            goto done;
        if (!compute_vinfo(vi, po))
            return NULL;
    }
    if ((long)df & FIELD_MUTABLE) {
        extra_assert(newref);
        return field_read(po, vi, offset, NULL, df, newref);
    }
    vf = vinfo_getitem(vi, findex);
    if (vf != NULL)
        goto done;

    if (is_runtime(vi->source)) {
        vf = field_read(po, vi, offset, NULL, df, newref);
    }
    else if (findex == iOB_TYPE && offset == FIELD_C_OFFSET(OB_type) &&
             !((long)df & FIELD_ARRAY) && Psyco_ConstantClassMutable(vi)) {
        /* the type of a constant whose class can be assigned: checked at run
           time, not read */
        PyTypeObject *tp;
        if (Psyco_ConstantType(po, vi, &tp) < 0)
            return NULL;
        Py_INCREF(tp);
        vf = vinfo_new(CompileTime_NewSk(sk_new((long)tp, SkFlagPyObj)));
    }
    else {
        long result;
        long sk_flag = 0;
        char *ptr = (char *)(CompileTime_Get(vi->source)->value);
        ptr += offset;
        switch (FIELD_SIZE2(df)) {
            case 0:
                if ((long)df & FIELD_UNSIGNED)
                    result = *((unsigned char *)ptr);
                else
                    result = *((signed char *)ptr);
                break;
            case 1:
                if ((long)df & FIELD_UNSIGNED)
                    result = *((unsigned short *)ptr);
                else
                    result = *((signed short *)ptr);
                break;
            case 2:
                if ((long)df & FIELD_UNSIGNED)
                    result = *((unsigned int *)ptr);
                else
                    result = *((int *)ptr);
                break;
            default:
                result = *((long *)ptr);
                if ((long)df & FIELD_PYOBJ_REF) {
                    extra_assert(result);
                    extra_assert(newref);
                    Py_INCREF((PyObject *)result);
                    sk_flag = SkFlagPyObj;
                }
                break;
        }
        vf = vinfo_new(CompileTime_NewSk(sk_new(result, sk_flag)));
    }

    if (((long)df & FIELD_ARRAY) && newref)
        return vf;
    CHECK_FIELD_INDEX(findex);
    vinfo_setitem(po, vi, findex, vf);

done:
    if (newref)
        vinfo_incref(vf);
    return vf;
}

/* a constant index small enough to be a field of its own: an int whose
   item's offset is a 32-bit displacement (psyco_get_nth_field). A larger
   one, only in bounds for an array of over 128 MB, goes to v_mem_mov as an
   index, which puts it in a register. */
#define NTH_FIELD_INDEX(i) ((i) >= -(1L << 24) && (i) < (1L << 24))

DEFINEFN
vinfo_t *
psyco_get_field_array(PsycoObject *po, vinfo_t *vi, defield_t df,
                      vinfo_t *vindex)
{
    long offset = FIELD_C_OFFSET(df);
    if (!compute_vinfo(vindex, po))
        return NULL;

    extra_assert((long)df & FIELD_ARRAY);
    if (is_compiletime(vindex->source) &&
        NTH_FIELD_INDEX(CompileTime_Get(vindex->source)->value)) {
        return psyco_get_nth_field(po, vi, df,
                                   CompileTime_Get(vindex->source)->value);
    }
    else {
        if (!compute_vinfo(vi, po))
            return NULL;
        return field_read(po, vi, offset, vindex, df, true);
    }
}

DEFINEFN
bool
psyco_internal_putfld(PsycoObject *po, int findex, defield_t df, vinfo_t *vi,
                      long offset, vinfo_t *value)
{
    if (findex == iBORROWED_FROM && PsycoItem_Borrowed(vi))
        PsycoItem_Own(po, vi);
    if (is_virtualtime(vi->source)) {
        vinfo_t *vf = vinfo_getitem(vi, findex);
        if (vf != NULL) {
            /* can only set field virtually if a value was
               previously found */
            vinfo_incref(value);
            vinfo_setitem(po, vi, findex, value);
            return true;
        }
        if (!compute_vinfo(vi, po))
            return false;
    }
    extra_assert((long)df & FIELD_MUTABLE);
    if (v_mem_mov(po, value, vi, NULL, offset, FIELD_SIZE2(df),
                  ((long)df & FIELD_UNSIGNED) == 0) == NULL) {
        return false;
    }
    if (FIELD_HAS_REF(df)) {
        /* 'value' is a PyObject* that wants to hold a reference */
        if (vinfo_getitem(vi, findex) == value) {
            /* special case: writing a value that is already
               virtually there.  This is common when promoting
               objects out of virtual-time.  In this case, we try
               to transfer the reference to the new memory
               location.  If this succeeds, the original 'value'
               must be removed from 'vi', because it no longer
               holds the reference and might become invalid if
               its new no-longer-virtual container object is
               deleted too early.

               This causes the 'value' to be reloaded from the
               memory location the next time it is used, but in a
               lot of cases it avoids a Py_INCREF()/Py_DECREF()
               pair, which costs more. */
            if (decref_create_new_lastref(po, value)) {
                vinfo_setitem(po, vi, findex, NULL);
            }
        }
        else {
            /* common case */
            decref_create_new_ref(po, value);
        }
    }
    return true;
}

DEFINEFN
bool
psyco_put_field_array(PsycoObject *po, vinfo_t *vi, defield_t df,
                      vinfo_t *vindex, vinfo_t *value)
{
    long offset = FIELD_C_OFFSET(df);
    if (!compute_vinfo(vindex, po))
        return false;

    extra_assert((long)df & FIELD_ARRAY);
    if (is_compiletime(vindex->source) &&
        NTH_FIELD_INDEX(CompileTime_Get(vindex->source)->value)) {
        return psyco_put_nth_field(
            po, vi, df, CompileTime_Get(vindex->source)->value, value);
    }
    else {
        if (!compute_vinfo(vi, po))
            return false;
        if (v_mem_mov(po, value, vi, vindex, offset, FIELD_SIZE2(df),
                      ((long)df & FIELD_UNSIGNED) == 0) == NULL) {
            return false;
        }
        if (FIELD_HAS_REF(df)) {
            /* 'value' is a PyObject* that wants to
               hold a reference */
            decref_create_new_ref(po, value);
        }
        return true;
    }
}

DEFINEFN
void
psyco_assert_field(PsycoObject *po, vinfo_t *vi, defield_t df, long value)
{
    long sk_flag = 0;
    extra_assert(!((long)df & FIELD_MUTABLE));

    if (is_compiletime(vi->source)) {
#if ALL_CHECKS
        /* check assertion at compile-time */
        vinfo_t *vf = psyco_get_field(po, vi, df);
        extra_assert(CompileTime_Get(vf->source)->value == value);
        vinfo_decref(vf, po);
#endif
    }
    else {
        if (FIELD_HAS_REF(df)) {
            Py_INCREF((PyObject *)value);
            sk_flag = SkFlagPyObj;
        }
        CHECK_FIELD_INDEX(df);
        vinfo_setitem(po, vi, FIELD_INDEX(df),
                      vinfo_new(CompileTime_NewSk(sk_new(value, sk_flag))));
    }
}

/*****************************************************************/

typedef code_t *(*resume_fn_t)(PsycoObject *po, void *extra);
/* 'users': the compiles of it open, on every thread, any of which may
   run out of memory and start again from the parked state */
typedef struct {
    parked_state_t state;
    resume_fn_t resume_fn;
    void *jump_to_fix;
    int users;
} coding_pause_t;

static code_t *
do_resume_coding_body(coding_pause_t *cp, code_t *stub);
/* a stub function: 'value' (RSI) is used only by promotions */
static code_t *
do_resume_coding(coding_pause_t *cp, long value)
{
    code_t *r;
    code_t *stub = le_jump_target((code_t *)cp->jump_to_fix);
    le_compile_guard_t g;
    cp->users++;
    LE_COMPILE_BEGIN(LE_ENTER_PAUSE);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) != 0)
        psyco_guard_retry(&g);
    r = do_resume_coding_body(cp, stub);
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_PAUSE);
    /* kept for the compile again a hand-off asks for */
    if (--cp->users == 0 && le_compiler()->stub_piece == NULL &&
        !(le_compiler()->compiling != NULL &&
          le_compiler()->compiling->handed_off))
        psyco_park_release(&cp->state);
    return psyco_code_moved(r);
}

/* 'stub': where the pause's jump went when its compile began */
static code_t *
do_resume_coding_body(coding_pause_t *cp, code_t *stub)
{
    /* called when entering a coding_pause (described by 'cp'). The compile
       consumes the state, so it starts from a copy, and the parked one is
       kept until it is done, for a compile that runs out of memory to start
       again from. */
    vinfo_t *unused;
    PsycoObject *po = psyco_unpark(&cp->state, &unused);
    code_t *target;
    le_stub_frame_made(po);
    /* compiling goes on from the pause's own place */
    po->pr.no_replay = 0;
    psyco_park_offer(&cp->state, po);
    target = (cp->resume_fn)(po, cp + 1);
    psyco_park_offer(NULL, NULL);

    /* another compile of the pause, begun while this one ran, repointed
       its jump first: that code stays, and this one's goes */
    if (!le_compiler()->handoff_compile &&
        le_jump_target((code_t *)cp->jump_to_fix) != stub) {
        psyco_guard_undo();
        return le_jump_target((code_t *)cp->jump_to_fix);
    }

    /* then fix the jump to point to 'target'. The state stays parked
       with the stub's piece: the stub is the jump's touch stub, and
       compiles again once the code is freed unused. A stub kept for good
       is never entered again. */
    if (!le_compiler()->handoff_compile) {
        le_touch_add((code_t *)cp->jump_to_fix, target);
        change_cond_jump_target(cp->jump_to_fix, target);
    }
    return target;
}

/* the pause's piece is freed */
static void
coding_pause_release(void *closure)
{
    psyco_park_release(&((coding_pause_t *)closure)->state);
}

/* Prepare a 'coding pause', i.e. a stub (idispatcher.h) that will be entered
   only if the execution actually reaches it to go on with compilation.
   'po' is the PsycoObject corresponding to the stub, which it takes
   (parked, dispatcher.h). 'jmpcondition' may not be CC_ALWAYS_FALSE.
   The (possibly conditional) jump to the stub is written at 'po->code';
   the end of the jump is returned.
   When the execution reaches the stub, 'resume_fn' is called and the
   original jump is repointed to the newly compiled code; the record stays
   with the stub's piece. */
static code_t *
psyco_coding_pause(PsycoObject *po, condition_code_t jmpcondition,
                   resume_fn_t resume_fn, void *extra, size_t extrasize)
{
    coding_pause_t *cp;
    code_t *stub, *end;

    /* the trampoline's call clobbers the flags: a condition
       still live in them, such as a virtual bool just compared, is saved in a
       register first, in the calling code. A conditional pause jumps on the
       flags, so there the only live condition must be the one it jumps on. */
    if (jmpcondition == CC_ALWAYS_TRUE) {
        code_t *code = po->code;
        NEED_CC();
        po->code = code;
    }

    /* the stub's record holds a coding_pause_t, then the 'extra' data */
    cp = (coding_pause_t *)psyco_new_stub(
        po, &do_resume_coding, sizeof(coding_pause_t) + extrasize, &stub);
    psyco_resolved_cc(po, jmpcondition); /* jmpcondition is true if we follow
                                            the branch */
    extra_assert(!HAS_CCREG(po));
    cp->resume_fn = resume_fn;
    cp->users = 0;
    if (extrasize > 0) /* 'extra' may be NULL */
        memcpy(cp + 1, extra, extrasize);
    psyco_stub_set_release(cp, &coding_pause_release);

    /* write the jump to the stub */
    cp->jump_to_fix = conditional_jump_to(po, stub, jmpcondition);
    LE_RELOC_SLOT_END(&cp->jump_to_fix);
    end = po->code;
    psyco_park(&cp->state, po, NULL);
    return end;
}

/* for psyco_coding_pause(): a resume function that simply resumes
   compilation. The pause's jump, in the stub's piece, is patched to the
   code: where that is code compiled before, of another piece (an exact
   match), the stub's piece has an edge to it as any jump into it has.
   Code this compile began, in a piece opened from the stub's, has its
   edge already, though the compile may have gone on in a shared piece. */
static code_t *
psyco_resume_compile(PsycoObject *po, void *extra)
{
    mergepoint_t *mp =
        psyco_exact_merge_point(po->pr.merge_points, po->pr.next_instr);
    CodeBufferObject *b;
    /* check that we are not compiling recursively, or at least not too deeply
     */
    extra_assert(psyco_code_open_count() < OPEN_EXTENTS_MAX);
    b = psyco_published_same(psyco_compile_code(po, mp));
    if (le_compiler()->stub_piece != NULL && b->piece != NULL &&
        b->piece != le_compiler()->piece &&
        b->piece != le_compiler()->stub_piece &&
        !(b->piece->open && b->piece->from == le_compiler()->stub_piece))
        le_edge_add(le_compiler()->stub_piece, b->piece, 0);
    return (code_t *)b->codestart;
}

#if LE_CODESTATS
/* The state each new block at a merge point starts from:
   (code object, instruction, one string per vlocals slot). R is a
   run-time value, C/F a constant (F: fixed, i.e. promoted), V a virtual
   one by its computer, with the known fields in brackets. */
DEFINEVAR PyObject *psyco_codestats_states = NULL;

static void
cs_sig(char **p, char *end, vinfo_t *vi, int depth)
{
    int i;
    if (*p >= end - 64)
        return;
    if (vi == NULL) {
        *p += sprintf(*p, "-");
        return;
    }
    if (is_runtime(vi->source))
        *p += sprintf(*p, "R");
    else if (is_compiletime(vi->source)) {
        source_known_t *sk = CompileTime_Get(vi->source);
        *p += sprintf(*p, "%c%lx",
                      (sk->refcount1_flags & SkFlagFixed) ? 'F' : 'C',
                      (unsigned long)sk->value);
    }
    else
        *p += sprintf(*p, "V%lx",
                      (unsigned long)VirtualTime_Get(vi->source)->compute_fn);
    if (vi->array != NullArray && depth < 4) {
        *p += sprintf(*p, "[");
        for (i = 0; i < vi->array->count; i++) {
            if (i)
                *p += sprintf(*p, ",");
            cs_sig(p, end, vi->array->items[i], depth + 1);
        }
        *p += sprintf(*p, "]");
    }
}

/* leaves the thread's error indicator as it found it, as pycompiler.c's
   counters do */
static void
cs_state(PsycoObject *po)
{
    PyObject *slots, *t, *et, *ev, *etb;
    int i;
    char buf[4096];
    PyErr_Fetch(&et, &ev, &etb);
    if (psyco_codestats_states == NULL &&
        (psyco_codestats_states = PyList_New(0)) == NULL)
        OUT_OF_MEMORY();
    slots = PyList_New(po->vlocals.count);
    if (slots == NULL)
        OUT_OF_MEMORY();
    for (i = 0; i < po->vlocals.count; i++) {
        char *p = buf;
        cs_sig(&p, buf + sizeof(buf), po->vlocals.items[i], 0);
        PyList_SET_ITEM(slots, i, PyUnicode_FromStringAndSize(buf, p - buf));
    }
    t = Py_BuildValue("(OiNi)", po->pr.co, po->pr.next_instr, slots,
                      psyco_cs_align_rejects);
    if (t == NULL || PyList_Append(psyco_codestats_states, t) < 0)
        OUT_OF_MEMORY();
    Py_DECREF(t);
    PyErr_Restore(et, ev, etb);
}
#endif

/* The cap per merge point: once a tier's mp_blocks_kept blocks have been
   compiled there and they have written mp_code_per_instr bytes of machine
   code for each instruction of the code it is in, or once mp_block_cap
   blocks have, a state that matches none
   of them is generalised (dispatcher.c:psyco_forget_values) and compared
   again, so it joins a general block instead of starting one more. So a
   loop whose versions are small keeps more of them than one whose versions
   are big, but never fewer than mp_blocks_kept. The code counted is what the
   main loop writes from the block's start until the next merge point, the code
   compiled later from its pauses and promotions included
   (psyco_block_code_count). Both change over time, but a respawn replay never
   passes a merge point: it starts from the snapshot of the block, taken after
   this decision, and the generalisation emits no respawn point. A replay's
   code is not counted. mp_block_cap 0 disables the cap, mp_code_per_instr 0
   the budget. A loop that steps a generator compiled into it has a copy for
   each place the generator can pause at (psyfunc.c:psyco_gen_inline_yield), so
   its cap and budget are this many per place. Inlined bodies count in the
   bytes but not in the instructions. */
static bool
mp_full(const le_tier_t *t, mergepoint_t *mp)
{
    long places = mp->places > 1 ? mp->places : 1;
    return mp->blocks >= t->mp_block_cap * places ||
           (t->mp_code_per_instr > 0 &&
            mp->blocks >= t->mp_blocks_kept * places &&
            mp->code_bytes >= t->mp_code_per_instr * places * mp->code_instrs);
}

DEFINEFN bool
mp_capped(const le_tier_t *t, mergepoint_t *mp)
{
    return t->mp_block_cap > 0 && mp != NULL && !mp->uncapped &&
           mp_full(t, mp);
}

/* blocks made from now on make dead virtual locals real at 'mp'
   (dispatcher.c:psyco_make_dead_virtuals_real), once it is full */
static void
mp_note_full(const le_tier_t *t, mergepoint_t *mp)
{
    if (mp->real_from == 0 && mp_full(t, mp))
        mp->real_from = psyco_next_serial + 1;
}

/* At the cap, a state that matches no block there is made more general
   before a block is compiled for it: its facts are dropped, then its
   values are widened (dispatcher.c:psyco_forget_values). Dropping facts
   never makes a state match a block it didn't; it makes the block compiled
   for it accept the states that differ from it only in them. Signs are
   left to the widening, which drops counters' signs: dropping every
   value's sign here too keeps a loop head compiling blocks past its cap,
   as values the loop makes non-negative take their signs back on each
   pass. Replay-safe for the same reasons as the cap. Returns whether
   anything changed. */
static bool
mp_generalise(PsycoObject *po, mergepoint_t *mp)
{
    bool changed = false;
    if (psyco_facts_any(po)) {
        psyco_facts_forget(po);
        changed = true;
    }
    if (psyco_forget_values(po, &mp->entries))
        changed = true;
    return changed;
}

DEFINEFN void
psyco_block_code_count(PsycoObject *po)
{
    mergepoint_t *mp = po->block_mp;
    if (po->block_mark != NULL && mp != NULL && !is_respawning(po)) {
        long n = (char *)po->code - (char *)po->block_mark;
        /* nothing, where the code went on elsewhere uncounted */
        if (n > 0 && n < BLOCK_CODE_STEP_MAX) {
            mp->code_bytes += n;
            mp_note_full(LE_TIER(po), mp);
        }
    }
    po->block_mark = NULL;
}

/* whether 'a', at nesting 'depth', holds a compact block, other than
   as one of the locals at depth 0 */
static bool
holds_inner_compact(PsycoObject *po, vinfo_array_t *a, int depth)
{
    int i, nlocals = le_code_nlocals(po->pr.co);
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        bool local = depth == 0 && i >= INDEX_LOC_LOCALS_PLUS &&
                     i < INDEX_LOC_LOCALS_PLUS + nlocals;
        if (v == NULL)
            continue;
        if (PsycoInstance_IsCompact(v)) {
            if (!local)
                return true;
        }
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END &&
                 holds_inner_compact(po, v->array, depth + 1))
            return true;
    }
    return false;
}

/* Passes of a loop compiled straight. A loop head reached by its back edge
   from a block begun there, with no other merge point and no run-time
   branch of the bytecode since, whose state differs from a block there
   only in what is known at compile time (a partial match), gets a block of
   its own with what is known kept, up to the tier's loop_unroll_passes times
   in a row. So an innermost loop whose counter is known and that ends within
   them runs with no loop left. A back edge that doesn't unroll marks the loop
   long: from then on counters are forgotten wherever the loop is reached from,
   so a longer loop costs these passes' copies once. Unrolled blocks don't
   count to the cap. 0 disables. */
static bool
loop_unrolls(PsycoObject *po, mergepoint_t *mp, vcompatible_t *cmp)
{
    bool unroll;
    if (mp == NULL || !mp->loop_head || po->loop_entry)
        return false;
    unroll = cmp != NULL && po->loop_from == mp &&
             po->loop_passes < LE_TIER(po)->loop_unroll_passes &&
             !mp_capped(LE_TIER(po), mp);
    if (!unroll)
        mp->loop_long = true;
    return unroll;
}

static void
mp_new_block(PsycoObject *po, mergepoint_t *mp, bool unrolled)
{
    int places, i;
    if (mp == NULL)
        return;
    places = psyco_gen_inline_places_here(po);
    if (places > mp->places && !mp_full(LE_TIER(po), mp))
        mp->places = places;
    if (!unrolled)
        mp->blocks++;
    /* the code from here is this block's; an unrolled pass's counts to
       no merge point, as its block doesn't */
    po->block_mp = unrolled ? NULL : mp;
    po->loop_passes = unrolled ? po->loop_passes + 1 : 0;
    po->loop_from = mp->loop_head ? mp : NULL;
    for (i = 0; i < le_code_nlocals(po->pr.co) && i < 64; i++)
        if (LOC_LOCALS_PLUS[i] != NULL &&
            PsycoInstance_IsCompact(LOC_LOCALS_PLUS[i]))
            mp->compact_locals |= (uint64_t)1 << i;
    if (!mp->compact_inner && holds_inner_compact(po, &po->vlocals, 0))
        mp->compact_inner = true;
    mp_note_full(LE_TIER(po), mp);
    po->mp_serial = po->respawn_proxy->serial;
#if LE_CODESTATS
    cs_state(po);
#endif
}

/* Main compiling function. Emit machine code corresponding to the state
   'po'. The compiler produces its code into 'code' and the return value is
   the end of the written code. 'po' is freed. */
DEFINEFN
code_t *
psyco_compile(PsycoObject *po, mergepoint_t *mp, bool continue_compilation)
{
    vcompatible_t *cmp;
    bool unroll;
    /* the code before the merge point is counted to the block it is in */
    psyco_block_code_count(po);
    XMM_FVAL_FORGET(po);
    if (mp != NULL)
        pyc_merge_state(po);
    /* no state a merge point keeps borrows a block */
    if (mp != NULL && po->pr.instances)
        PsycoCompact_OwnBorrowed(po, NULL);
    /* at a loop head's later block, compact locals' layouts that a block
       there doesn't share are forgotten before the compare: forgotten
       after it, the state would leave a block of its own that only
       forgets them, which a promotion of one of them here would match,
       jumping back to the promotion forever */
    /* at any merge point's later block, compact locals whose layouts
       differ from a block's there only in which slots are set join it */
    if (mp != NULL)
        psyco_join_layouts(po, mp);
    if (mp != NULL && mp->loop_head && mp->blocks > 0)
        psyco_forget_layouts(po, &mp->entries);
    cmp = mp == NULL ? NULL : psyco_compatible(po, mp);

    if (cmp != NULL && cmp->diff == NullArray) /* exact match, jump there */
    {
        CodeBufferObject *oldcodebuf;
        return psyco_unify(po, cmp, &oldcodebuf);
    }
    else {
        if (po->codelimit - po->code <= BUFFER_MARGIN && cmp == NULL) {
            /* Running out of space in this buffer. */

            /* Instead of going on we stop now and make ready to
               start the new buffer later, when the execution actually
               reaches this point. This forces the emission of code to
               pause at predicible intervals. Among other advantages it
               prevents long or infinite loops from exploding the memory
               while the user sees no progression in the execution of
               her program.
             */
            le_compiler()->keep_facts = false;
            return psyco_coding_pause(po, CC_ALWAYS_TRUE,
                                      &psyco_resume_compile, NULL, 0);
        }

        /* Code compiled for promoted values goes on in a piece of its
           own from a merge point whose state holds none of them, so that
           it doesn't keep the values' code alive: other values' code jumps
           in here too. That piece stays current until the compile that
           began the first ends. Also where the main loop asks to go on
           with no merge point (pycompiler.c, an inlined level left). */
        if ((mp != NULL || continue_compilation) &&
            le_piece_continue_shared(&po->vlocals))
            psyco_code_continue(&po->code, &po->codelimit);

        /* Enough space left, continue in the same buffer. */
        {
            CodeBufferObject *codebuf;
            codebuf =
                psyco_proxy_code_buffer(po, mp != NULL ? &mp->entries : NULL);
            po->code = insn_code_label(codebuf->codestart);
        }

        unroll = loop_unrolls(po, mp, cmp);
        if (unroll) {
            /* a pass of the loop compiled straight, constants kept */
            if (cmp != NULL)
                psyco_stabilize(cmp);
        }
        else if (cmp != NULL) /* partial match */
        {
            /* cmp->diff points to an array of vinfo_ts: make them run-time */
            int i;
            for (i = cmp->diff->count; i--;)
                psyco_unfix(po, cmp->diff->items[i]);
            psyco_stabilize(cmp);
            /* start over (maybe we have already seen this new state) */
            return psyco_compile(po, mp, continue_compilation);
        }

        /* a later block at this merge point: at a loop head counters'
           values are forgotten, as a pass changes them, unless the loop is
           reached from before it and isn't long, for its passes compiled
           straight (loop_unrolls). Their signs are kept, as every value's
           are: a counter that only grows stays non-negative and the code
           indexing with it needs no test for a negative index. Replay-safe
           for the same reasons as the cap. */
        else if (mp != NULL && mp->blocks > 0 && mp->loop_head &&
                 (!po->loop_entry || mp->loop_long) &&
                 psyco_forget_counters(po, true))
            return psyco_compile(po, mp, continue_compilation);

        else if (mp_capped(LE_TIER(po), mp) && mp_generalise(po, mp))
            return psyco_compile(po, mp, continue_compilation);

        /* a promotion's compare at its own instruction ends here: what is
           compiled next runs instructions (dispatcher.c) */
        le_compiler()->keep_facts = false;
        mp_new_block(po, mp, unroll);
        if (continue_compilation)
            return NULL; /* I won't actually compile myself, let the caller
                            know */

        /* call the entry point function which performs the actual compilation
         */
        return GLOBAL_ENTRY_POINT(po);
    }
}

DEFINEFN
void
psyco_compile_cond(PsycoObject *po, mergepoint_t *mp,
                   condition_code_t condition)
{
    PsycoObject *po2 = PsycoObject_Duplicate(po);
    vcompatible_t *cmp;
    /* a pass that branches at run time is not compiled straight
       (loop_unrolls) */
    po->loop_from = NULL;
    psyco_resolved_cc(po2, condition);
    psyco_resolved_cc(po, INVERT_CC(condition));
    if (mp != NULL)
        pyc_merge_state(po2);
    cmp = mp == NULL ? NULL : psyco_compatible(po2, mp);

    extra_assert((int)condition < CC_TOTAL);

    if (cmp != NULL && cmp->diff == NullArray) /* exact match */
    {
        /* try to emit:
                             JNcond Label
                             <unification-and-jump>
                            Label:

           if <unification-and-jump> is only a JMP, recode the whole as a
           single Jcond <unification-jump-target>
        */
        CodeBufferObject *oldcodebuf;
        code_t *codeend;
        void *extra = setup_conditional_code_bounds(po, po2, condition);
        codeend = psyco_unify(po2, cmp, &oldcodebuf);
        make_code_conditional(po, codeend, condition, extra);
    }
    else {
        /* Use the conditional-compiling abilities of
           coding_pause(); it will write a Jcond to a proxy
           which will perform the actual compilation later.
        */
        if (cmp != NULL)
            psyco_stabilize(cmp);
        po->code =
            psyco_coding_pause(po2, condition, &psyco_resume_compile, NULL, 0);
    }
}

/* Simplified interface to compile() without using a previously
   existing code buffer. Return a new code buffer. */
DEFINEFN
CodeBufferObject *
psyco_compile_code(PsycoObject *po, mergepoint_t *mp)
{
    code_t *code1;
    CodeBufferObject *codebuf;
    bool compile_now;
    vcompatible_t *cmp;

    /* What the frame borrows is owned first, as psyco_compile does, by code
       in the new buffer, the only code of this block that runs */
    if (mp != NULL)
        pyc_merge_state(po);
    if (mp != NULL && PsycoCompact_Borrows(po)) {
        compile_now = psyco_code_open_count() < OPEN_EXTENTS_MAX;
        codebuf = psyco_new_code_buffer(po, NULL, &po->codelimit);
        po->code = insn_code_label(codebuf->codestart);
        if (!compile_now)
            code1 = psyco_coding_pause(po, CC_ALWAYS_TRUE,
                                       &psyco_resume_compile, NULL, 0);
        else
            code1 = psyco_compile(po, mp, false);
        CLOSE_CODE("block", codebuf->codestart, code1);
        return codebuf;
    }
    cmp = mp == NULL ? NULL : psyco_compatible(po, mp);

    if (cmp != NULL && cmp->diff == NullArray) /* exact match */
        return psyco_unify_code(po, cmp);

    /* We compile the new code right now if we have a full mismatch and if
       there are not too many extents being written (codemanager.h) */
    compile_now = cmp == NULL && psyco_code_open_count() < OPEN_EXTENTS_MAX;
    if (cmp == NULL && !compile_now)
        mp = NULL; /* we are about to write a coding pause,
                      don't register it in mp->entries */

    /* Normal case. Start a new buffer */
    codebuf = psyco_new_code_buffer(po, mp == NULL ? NULL : &mp->entries,
                                    &po->codelimit);
    po->code = insn_code_label(codebuf->codestart);

    if (compile_now && mp != NULL && mp->blocks > 0 && mp->loop_head &&
        psyco_forget_counters(po, true))
        code1 = psyco_compile(po, mp, false);
    else if (compile_now && mp_capped(LE_TIER(po), mp) &&
             mp_generalise(po, mp))
        code1 = psyco_compile(po, mp, false);
    else if (compile_now) {
        /* call the entry point function which performs the actual compilation
           (this is the usual case) */
        mp_new_block(po, mp, false);
        code1 = GLOBAL_ENTRY_POINT(po);
    }
    else if (cmp != NULL) /* partial match */
    {
        int i;
        for (i = cmp->diff->count; i--;) psyco_unfix(po, cmp->diff->items[i]);
        psyco_stabilize(cmp);
        /* start over (maybe we have already seen this new state) */
        code1 = psyco_compile(po, mp, false);
    }
    else {
        /* too many extents being written. This occurs when compiling a
           function that calls a function that needs compiling, recursively.
           Delay compilation until run-time, when psyco_code_open_count() will
           be much smaller. */
        code1 = psyco_coding_pause(po, CC_ALWAYS_TRUE, &psyco_resume_compile,
                                   NULL, 0);
    }

    CLOSE_CODE("block", codebuf->codestart, code1);
    return codebuf;
}

/*****************************************************************/

static bool
computed_do_not_use(PsycoObject *po, vinfo_t *vi)
{
    fprintf(stderr, "psyco: internal error (computed_do_not_use)\n");
    extra_assert(0); /* stop if debugging */
    vi->source = SOURCE_DUMMY;
    return true;
}

static PyObject *
direct_computed_do_not_use(vinfo_t *vi, char *data)
{
    PyErr_SetString(PyExc_RuntimeError,
                    "internal error (direct_computed_do_not_use)");
    extra_assert(0); /* stop if debugging */
    return NULL;
}

INITIALIZATIONFN
void
psyco_compiler_init(void)
{
    INIT_SVIRTUAL(psyco_vsource_not_important, computed_do_not_use,
                  direct_computed_do_not_use, 0, 0, 0);
}

DEFINEFN
mergepoint_t *
PsycoObject_Ready(PsycoObject *po)
{
    mergepoint_t *mp;
    psyco_assert_coherent(po);
    mp = psyco_first_merge_point(po->pr.merge_points);
    psyco_forget_dead_vars(po, mp, false);
    return mp;
}

static bool
is_cell_arg(PyCodeObject *co, int arg)
{
    int i;
    for (i = 0; i < le_code_ncells(co); i++)
        if (le_code_cell_arg(co, i) == arg)
            return true;
    return false;
}

/* an argument CPython moved into its cell, leaving its own slot NULL
   (ceval.c:_PyEval_EvalCodeWithName); only LOAD_DEREF reads it then */
static bool
unbound_cell_arg(PyCodeObject *co, int arg)
{
    return is_cell_arg(co, arg) && !le_code_local_is_cell(co, arg);
}

/* the *args or **kwargs argument in the frame slot at the stack depth,
   of type 'tp', or the unbound constant if CPython moved it into its
   cell */
static vinfo_t *
star_argument(PsycoObject *po, PyCodeObject *co, int arg, PyTypeObject *tp)
{
    vinfo_t *v;
    if (unbound_cell_arg(co, arg))
        return psyco_vi_Zero();
    v = vinfo_new(RunTime_NewStack(po->stack_depth, false, false));
    v->array = array_new(iOB_TYPE + 1);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)tp));
    return v;
}

/* a local after the arguments is also a cell (an inlined comprehension's
   variable that a closure in it reads) */
static bool
has_cell_local(PyCodeObject *co, int argc)
{
    int i;
    for (i = argc; i < le_code_nlocals(co); i++)
        if (le_code_local_is_cell(co, i))
            return true;
    return false;
}

/* The frame's globals and builtins, as constants. The globals are
   borrowed: compiled code holds its constants until its code object dies
   (sk_new), and here that would close a cycle the GC can't see, globals
   -> function -> code -> record -> owner -> globals, in all code with
   globals of its own (exec, namedtuple), which only the owner scan
   (codemanager.c) would find. Borrowing is safe because compiled code
   uses the dict only as an argument to run-time calls, never its contents
   at compile time: it runs only in a frame that holds the dict, and if a
   new dict later gets a dead one's address, the old code does for it what
   new code would. Code that reads globals at compile time (say a cached
   LOAD_GLOBAL) must take its own reference. */
static void
frame_globals(PsycoObject *po, PyObject *globals, PyObject *builtins)
{
    source_known_t *sk;
    sk = sk_new((long)globals, SkFlagPyObj | SkFlagBorrowed);
    LOC_GLOBALS = vinfo_new(CompileTime_NewSk(sk));
    /* the frame's f_builtins, owned: lookups read it at compile time, and a
       dict swapped in for a while may not outlive the code */
    Py_INCREF(builtins);
    LOC_BUILTINS =
        vinfo_new(CompileTime_NewSk(sk_new((long)builtins, SkFlagPyObj)));
}

/* The globals and builtins of an entry's frame (eval_hook.c:compile_entry)
   are fixed: code for another globals dict compiles anew, where a merge
   point that made them run-time values would load every global at run
   time. The globals' constant is held for the entry: as the dict is freed
   (lejit.c:le_code_globals_freed) it takes a value no dict has, so that
   the code compiled for it matches none given its address later. */
DEFINEFN void *
psyco_entry_globals_fix(PsycoObject *po)
{
    source_known_t *sk = CompileTime_Get(LOC_BUILTINS->source);
    sk->refcount1_flags |= SkFlagFixed;
    sk = CompileTime_Get(LOC_GLOBALS->source);
    sk->refcount1_flags |= SkFlagFixed;
    sk_incref(sk);
    return sk;
}

static char dead_globals; /* its address is the value a dead dict takes */

DEFINEFN void
psyco_entry_globals_release(void *held, bool dead)
{
    source_known_t *sk = held;
    if (sk == NULL)
        return;
    if (dead)
        sk->value = (long)&dead_globals;
    sk_decref(sk);
}

DEFINEFN
PsycoObject *
PsycoObject_FromCode(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                     co_report_t *merge_points, int recursion)
{
    int i, argc, extras;
    PsycoObject *po;
    Source rsrc;
    vinfo_t *v;

    extras = co->co_stacksize + le_code_nlocalsplus(co);

    po = PsycoObject_New(INDEX_LOC_LOCALS_PLUS + extras);
    po->stack_depth = INITIAL_STACK_DEPTH;
    po->vlocals.count = INDEX_LOC_LOCALS_PLUS + extras;
    INIT_PROCESSOR_PSYCOOBJECT(po);
    po->pr.auto_recursion = AUTO_RECURSION(recursion);

    frame_globals(po, globals, builtins);

    /* keyword-only arguments follow the positional ones in the frame, filled
       in by CPython (only frame entries get here with any: psyfunc.c) */
    argc = co->co_argcount + co->co_kwonlyargcount;
    if (co->co_flags & CO_VARARGS)
        argc++;
    if (co->co_flags & CO_VARKEYWORDS)
        argc++;

    /* initialize the free and cell vars */
    i = le_code_nlocalsplus(co);
    if (i > le_code_nlocals(co) || has_cell_local(co, argc)) {
        while (i > le_code_nlocals(co)) {
            po->stack_depth += sizeof(long);
            /* borrowed references from the frame object */
            rsrc = RunTime_NewStack(po->stack_depth, false, false);
            v = vinfo_new(rsrc);
            LOC_LOCALS_PLUS[--i] = v;
        }
        /* skip the unbound local variables */
        po->stack_depth += sizeof(long) * (i - argc);
    }
    /* initialize the local variables to zero (unbound), but for one that
       is also a cell, which the frame holds from the start
       (frames.h:le_frame_start) */
    while (i > argc) {
        i--;
        if (le_code_local_is_cell(co, i))
            v = vinfo_new(RunTime_NewStack(
                po->stack_depth - (int)sizeof(long) * (i - argc), false,
                false));
        else
            v = psyco_vi_Zero();
        LOC_LOCALS_PLUS[i] = v;
    }
    /* initialize the keyword arguments dict, known to be a dict */
    if (co->co_flags & CO_VARKEYWORDS) {
        po->stack_depth += sizeof(long);
        i--;
        LOC_LOCALS_PLUS[i] = star_argument(po, co, i, &PyDict_Type);
    }
    /* initialize the extra arguments tuple, known to be a tuple */
    if (co->co_flags & CO_VARARGS) {
        po->stack_depth += sizeof(long);
        i--;
        LOC_LOCALS_PLUS[i] = star_argument(po, co, i, &PyTuple_Type);
    }
    /* initialize the regular arguments */
    while (i > 0) {
        po->stack_depth += sizeof(long);
        if (unbound_cell_arg(co, i - 1)) {
            LOC_LOCALS_PLUS[--i] = psyco_vi_Zero();
            continue;
        }
        /* arguments get borrowed references */
        rsrc = RunTime_NewStack(po->stack_depth, false, false);
        v = vinfo_new(rsrc);
        LOC_LOCALS_PLUS[--i] = v;
    }
    /* the rest of the stack in LOC_LOCALS_PLUS is
       initialized to NULL by PsycoObject_New() */

    /* store the code object */
    po->pr.co = co; /* borrowed: see psyfunc.c:fncall_finish_store */
    pyc_data_build(po, merge_points);

    /* set up the CALL return address */
    /* the caller's frame base, then the return address */
    po->stack_depth += 2 * sizeof(long);
    rsrc = RunTime_NewStack(po->stack_depth, false, false);
    LOC_CONTINUATION = vinfo_new(rsrc);
    return po;
}

DEFINEFN
PsycoObject *
PsycoObject_FromDel(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                    co_report_t *merge_points, int recursion, void *layout)
{
    PsycoObject *po =
        PsycoObject_FromCode(co, globals, builtins, merge_points, recursion);
    vinfo_t *block = LOC_LOCALS_PLUS[0];
    vinfo_t *self = PsycoCompact_New(po, block, (le_layout_t *)layout);
    PsycoCompact_Lend(self, NULL);
    LOC_LOCALS_PLUS[0] = self;
    return po;
}

/* A generator's body entered at its start on its tiny stack
   (generators.h): its frame base at the top's marker, and each slot's
   word below it, owned where the body starts with a value in it
   (le_gen_body_slot); a generator expression that took its iterator at
   the call starts after its GET_ITER, the iterator owned in the word
   below (LE_GEN_START_DEPTH). 'need' is the code's record of how much
   stack its body uses (LOC_SEGMENT's value). */
DEFINEFN
PsycoObject *
PsycoObject_FromBody(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                     co_report_t *merge_points, int recursion, long *need)
{
    int nplus = le_code_nlocalsplus(co);
    int count =
        INDEX_LOC_LOCALS_PLUS + nplus + GENEXPR_SLOTS + co->co_stacksize;
    int i, start;
    PsycoObject *po = PsycoObject_New(count);
    po->stack_depth = INITIAL_STACK_DEPTH + (int)sizeof(le_gen_top_t);
    po->vlocals.count = count;
    INIT_PROCESSOR_PSYCOOBJECT(po);
    po->pr.auto_recursion = AUTO_RECURSION(recursion);
    frame_globals(po, globals, builtins);
    po->vlocals.items[GENEXPR_SLOT_MODE(co)] =
        vinfo_new(CompileTime_NewSk(sk_new(GENEXPR_BODY, SkFlagFixed)));
    po->vlocals.items[GENEXPR_SLOT_ACC(co)] = psyco_vi_Zero();
    LOC_SEGMENT =
        vinfo_new(CompileTime_NewSk(sk_new((long)need, SkFlagFixed)));
    /* the marker, where a return address would be */
    LOC_CONTINUATION =
        vinfo_new(RunTime_NewStack(po->stack_depth, false, false));
    for (i = 0; i < nplus; i++) {
        po->stack_depth += sizeof(long);
        LOC_LOCALS_PLUS[i] =
            le_gen_body_slot(co, i) == LE_GEN_SLOT_NONE
                ? psyco_vi_Zero()
                : vinfo_new(RunTime_NewStack(po->stack_depth, true, false));
    }
    start = le_gen_iter_start(co);
    if (start) {
        /* the stack: the iterator, and the NULL where GET_ITER leaves an
           index (pycompiler.c, GET_ITER) */
        vinfo_t **stack_a = po->vlocals.items + count - co->co_stacksize;
        po->stack_depth += sizeof(long);
        stack_a[0] = vinfo_new(RunTime_NewStack(po->stack_depth, true, false));
        if (LE_HAS_GET_ITER_INDEX)
            stack_a[1] = psyco_vi_Zero();
    }
    extra_assert(po->stack_depth == LE_GEN_START_DEPTH(co, start));
    po->pr.co = co; /* borrowed, as in PsycoObject_FromCode */
    pyc_data_build(po, merge_points);
    po->pr.next_instr = start;
#if !LE_HAS_EXCEPTION_TABLE
    po->pr.iblock = 0;
#endif
    psyco_stack_seen(po);
    return po;
}

/* A body's entry where a virtual coroutine paused (generators.h:
   le_gen_pause_t), at the yield 'p->place' with the value yielded on top
   (None here: the yield is compiled resume_only), each local and stack
   item under it in its word below the frame base, as le_gen_pause_new
   lays them out, owned where it holds something. */
DEFINEFN
PsycoObject *
PsycoObject_FromBodyPause(PyCodeObject *co, PyObject *globals,
                          PyObject *builtins, co_report_t *merge_points,
                          int recursion, long *need, le_gen_pause_t *p)
{
    int nplus = le_code_nlocalsplus(co);
    int count =
        INDEX_LOC_LOCALS_PLUS + nplus + GENEXPR_SLOTS + co->co_stacksize;
    int i;
    PsycoObject *po = PsycoObject_New(count);
    vinfo_t **stack_a = po->vlocals.items + count - co->co_stacksize;
    po->stack_depth = INITIAL_STACK_DEPTH + (int)sizeof(le_gen_top_t);
    po->vlocals.count = count;
    INIT_PROCESSOR_PSYCOOBJECT(po);
    po->pr.auto_recursion = AUTO_RECURSION(recursion);
    frame_globals(po, globals, builtins);
    po->vlocals.items[GENEXPR_SLOT_MODE(co)] =
        vinfo_new(CompileTime_NewSk(sk_new(GENEXPR_BODY, SkFlagFixed)));
    po->vlocals.items[GENEXPR_SLOT_ACC(co)] = psyco_vi_Zero();
    LOC_SEGMENT =
        vinfo_new(CompileTime_NewSk(sk_new((long)need, SkFlagFixed)));
    LOC_CONTINUATION =
        vinfo_new(RunTime_NewStack(po->stack_depth, false, false));
    po->pr.co = co; /* borrowed, as in PsycoObject_FromCode */
    for (i = 0; i < p->nwords; i++) {
        vinfo_t *v;
        po->stack_depth += sizeof(long);
        switch (p->kinds[i]) {
            case LE_GEN_PAUSE_NULL:
                v = psyco_vi_Zero();
                break;
            case LE_GEN_PAUSE_GEN:
                v = psyco_gen_compact_of_block(
                    po,
                    vinfo_new(RunTime_NewStack(po->stack_depth, false, false)),
                    p->codes[i]);
                break;
            case LE_GEN_PAUSE_MAYBE_NULL:
                v = vinfo_new(RunTime_NewStack(po->stack_depth, true, false) |
                              RunTime_MaybeNull);
                break;
            default:
                v = vinfo_new(RunTime_NewStack(po->stack_depth, true, false));
                break;
        }
        if (i < nplus)
            LOC_LOCALS_PLUS[i] = v;
        else
            stack_a[i - nplus] = v;
    }
    stack_a[p->nstack] = psyco_vi_None();
    pyc_data_build(po, merge_points);
    po->pr.next_instr = p->place;
    po->pr.resume_only = 1;
#if LE_HAS_EXCEPTION_TABLE
    po->pr.iblock = 0;
#else
    for (i = 0; i < p->nblocks; i++) {
        po->pr.blockstack[i].b_type = p->blocks[3 * i];
        po->pr.blockstack[i].b_handler = p->blocks[3 * i + 1];
        po->pr.blockstack[i].b_level = p->blocks[3 * i + 2];
    }
    po->pr.iblock = p->nblocks;
#endif
    psyco_stack_seen(po);
    return po;
}
