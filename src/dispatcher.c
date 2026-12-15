/*
 * "Have we compiled this state before?" and the run-time switches.
 *  - Snapshots: each code buffer at a merge point keeps a frozen copy of
 *    po->vlocals, compressed into a pseudo-code (fz_compress) and compared
 *    without being decompressed (compatible_array).
 *  - psyco_compatible: a linear scan of the snapshots. Fixed constants
 *    (SkFlagFixed) must match exactly; other differing constants are returned
 *    in 'diff' to be un-promoted, and so is a virtual int's known value where
 *    the snapshot's is run-time. Before comparing, normal_form writes
 *    a constant int, bool, float or tuple in a local in the form a
 *    run-time value of its kind takes, so the two forms compare. A
 * return-address test (compare_return_address) rejects otherwise good matches
 * whose return-address slot differs: a callee returns with a plain 'ret'. A
 * run-time value's known field that the snapshot lacks is dropped if nothing
 * since the last merge point relied on it (rule 1, compatible_unused_fact),
 * except in the compare a promotion's continuation makes at its own
 * instruction, where it would loop.
 *  - psyco_forget_values: the cap per merge point's generalisation
 *    (vcompiler.c:mp_capped). A constant it makes run-time is a
 *    forgotten value: flagged RunTime_Megamorphic, as a megamorphic site's
 *    value is, so its promotions take the generic path.
 *  - Respawn: the rare branch of a run-time condition keeps no snapshot. When
 *    it is first taken, compilation is replayed from the previous snapshot
 * into a throw-away buffer until the same point is reached (do_respawn).
 *  - Promotion: a run-time value is switched on at run time. Each new value
 *    compiles a specialised continuation, kept in a move-to-front list and
 *    in the site's polymorphic inline cache (idispatcher.h), with a
 *    megamorphic cut-off after MEGAMORPHIC_MAX values. A promoted value is
 *    held until the code's piece is freed; a static-type site only
 *    specialises on static types and sends anything else to the
 *    megamorphic version.
 *  - Parked states: the state a coding pause or a promotion site compiles
 *    from stays live until it is first used or PARK_LIVE_MAX newer ones
 *    are, and is frozen then, with what a snapshot leaves out kept beside
 *    it (psyco_park). The first block compiled from it takes the frozen
 *    form as its snapshot (psyco_park_offer).
 * psyco_forget_dead_vars puts the dead locals that mergepoints.c lists
 * at each merge point (mp_dead) in one form, keeping their values;
 * psyco_make_dead_virtuals_real makes their virtual values real once a
 * merge point has reached its cap. State
 * is global and non-re-entrant (cmpinternal,
 * the static result in psyco_compatible).
 */
#include "dispatcher.h"
#include "returns.h"
#include "Python/frames.h"
#include "Python/threadstate.h"
#include "generators.h"
#include "Objects/pobject.h"
#include "Objects/pboolobject.h"
#include "Objects/pfloatobject.h"
#include "Objects/plistobject.h"
#include "Objects/plongobject.h"
#include "Objects/pfuncobject.h"
#include "Objects/ptupleobject.h"
#include "Python/pycompiler.h" /* for pyc_data_xxx() */
#include "blockalloc.h"
#include "codegen.h"
#include "codemanager.h"
#include "compact.h"
#include "mergepoints.h"
#include "psyco.h"
#include "psyfunc.h"
#include "pycodegen.h" /* psyco_decref_c */
#include <idispatcher.h>

/***************************************************************/
/***                       Snapshots                           ***/
/***************************************************************/

struct vcilink_s {
    int time;
    union {
        vinfo_t *preva;
        vinfo_t **fix;
        void *data;
    } v;
    struct vcilink_s *next;
};

BLOCKALLOC_STATIC(vci, struct vcilink_s, 128)

typedef struct {
    /* pointers to an internal buffer for the creation of the pseudo-code
       copies, as well as for lookups */
    signed char *buf_begin;
    signed char *buf_end;
    signed char *buf_opc;      /* current opcode position */
    Source *buf_args;          /* current opargs position */
    long tmp_counter;          /* for links */
    struct vcilink_s *vcilink; /* pending links during decompression */
    struct vcilink_s sentinel;
    Source hint; /* the type hint read with the last opcode, or 0 */
} vcompat_internal_t;

/* XXX Argh, a global variable -- this is (just) tolerable because the
   algorithms depending on it are not re-entrent anyway. This lets us
   share a global all-purpose buffer between the pseudo-code creation
   and the lookups. */
static vcompat_internal_t cmpinternal = {NULL, NULL};

static signed char *
fz_internal_copy(vcompat_internal_t *current, int nsize)
{
    int opc_size = current->buf_end - current->buf_opc;
    signed char *buf = (signed char *)PyMem_MALLOC(nsize);
    if (buf == NULL)
        OUT_OF_MEMORY();
    /* the first buffer is NULL, and memcpy from NULL is undefined even for
       0 bytes */
    if (current->buf_begin != NULL) {
        memcpy(buf, current->buf_begin,
               ((signed char *)current->buf_args) - current->buf_begin);
        memcpy(buf + nsize - opc_size, current->buf_opc, opc_size);
    }
    return buf;
}

static void
fz_internal_expand(void)
{
    signed char *nbuf;
    int opc_size = cmpinternal.buf_end - cmpinternal.buf_opc;
    int arg_size =
        ((signed char *)cmpinternal.buf_args) - cmpinternal.buf_begin;
    int nsize = (cmpinternal.buf_end - cmpinternal.buf_begin) * 3 / 2;
    if (nsize < 64)
        nsize = 64;
    nbuf = fz_internal_copy(&cmpinternal, nsize);
    if (cmpinternal.buf_begin != cmpinternal.buf_end)
        PyMem_FREE(cmpinternal.buf_begin);
    cmpinternal.buf_begin = nbuf;
    cmpinternal.buf_end = nbuf + nsize;
    cmpinternal.buf_opc = cmpinternal.buf_end - opc_size;
    cmpinternal.buf_args = (Source *)(nbuf + arg_size);
}

#define FZ_OPC_EXT (-1)
#define FZ_OPC_NULL (-2)
/* an item's type_hint, read before the item's own opcode by
   fz_getopc, which leaves it in cmpinternal.hint: only fz_uncompress and
   fz_parse look at it, so states are compared without it */
#define FZ_OPC_HINT (-3)
/* a snapshot's facts, read before its top count (fz_top_count) */
#define FZ_OPC_FACTS (-4)
#define FZ_OPC_LINK (-5) /* and the following negative numbers */

/* Note: the pseudo-code is built in left-to-right array order,
   but it is intended to be read backwards, thus uncompression creates
   the arrays right-to-left. */
PSY_INLINE void
fz_putarg(Source arg)
{
    if (cmpinternal.buf_opc < (signed char *)(cmpinternal.buf_args + 1))
        fz_internal_expand();
    *cmpinternal.buf_args++ = arg;
}

PSY_INLINE void
fz_putopc(int opc)
{
    if (!(-128 <= opc && opc < 128)) {
        fz_putarg((Source)opc);
        opc = FZ_OPC_EXT;
    }
    if (cmpinternal.buf_opc == (signed char *)cmpinternal.buf_args)
        fz_internal_expand();
    *--cmpinternal.buf_opc = opc;
}

/* An item already stored is marked in its 'tmp' with its number, odd,
   from a count that goes on across snapshots and never wraps: a mark left
   by an earlier snapshot is at most fz_mark_base, a pointer or KEEP_MARK
   left by another pass is even or 1, and vinfo_new starts with NULL, so
   the marks are not cleared first. 'forget' is the state whose constants'
   checked types fpo_build drops (Psyco_ForgetConstantClasses): each
   constant is met here, and what is under it, which the snapshot leaves
   out, is walked apart. */
static unsigned long fz_mark_base = 0;
#define FZ_MARK(n) ((vinfo_t *)((((unsigned long)(n)) << 1) | 1))
#define FZ_MARKED(t) \
    ((((unsigned long)(t)) & 1) && (((unsigned long)(t)) >> 1) > fz_mark_base)

/* Facts (PsycoObject.facts) in a snapshot. They follow the top count, so
   are read before it (fz_top_count): FZ_OPC_FACTS, a word with the number
   of items the snapshot holds (<< 8) and the number of facts, then each
   fact, oldest first: a word with its kind and its values' positions, and
   LE_FACT_BELOW's bound. A value's position is its number in the order
   items are read (fz_uncompress, compatible_array), which is the reverse
   of the order fz_compress stores them in. A snapshot keeps the facts
   whose values it holds, and the state it is taken of keeps only those
   (psyco_facts_settle), so a replay from it decides as the first compile
   did. A fact that a value is non-negative becomes its sign, in the
   state too, as fz_compress stores it. A snapshot with no facts has none
   of this. */
#define FZ_FACT_POS_BITS 28
#define FZ_FACT_POS_MAX ((1L << FZ_FACT_POS_BITS) - 1)
typedef struct {
    int n;
    long items;
    struct {
        char kind;
        long lo, hi, bound;
    } f[LE_FACTS];
} fz_facts_t;
/* the facts fz_top_count read last */
static fz_facts_t fz_facts;
/* while fz_compress stores a snapshot of fz_facts_po: the mark each
   fact's values were given, or 0 */
static PsycoObject *fz_facts_po = NULL;
static bool fz_facts_signs;
static unsigned long fz_facts_mark[LE_FACTS][2];

static void
fz_fact_seen(vinfo_t *a, unsigned long mark)
{
    int j;
    for (j = 0; j < LE_FACTS; j++) {
        struct le_fact_s *f = &fz_facts_po->facts[j];
        if (f->kind == 0)
            continue;
        if (f->lo == a && f->lo_serial == a->serial) {
            fz_facts_mark[j][0] = mark;
            if (f->kind == LE_FACT_NONNEG && fz_facts_signs &&
                is_runtime(a->source))
                a->source = set_rtnonneg(a->source);
        }
        if (f->kind == LE_FACT_LT && f->hi == a && f->hi_serial == a->serial)
            fz_facts_mark[j][1] = mark;
    }
}

static void
fz_compress(vinfo_array_t *aa, PsycoObject *forget)
{
    int i;
    int length = aa->count;
    /*while (length > 0 && aa->items[length-1] == NULL)
      length--;  ---- invalid optimization ---- */
    for (i = 0; i < length; i++) {
        vinfo_t *a = aa->items[i];
        if (a == NULL) {
            fz_putopc(FZ_OPC_NULL); /* emit FZ_OPC_NULL */
        }
        else if (FZ_MARKED(a->tmp)) {
            /* already seen, emit a link */
            long prevcounter = (long)(((unsigned long)a->tmp) >> 1);
            fz_putopc(FZ_OPC_LINK - (cmpinternal.tmp_counter - prevcounter));
        }
        else {
            int length;
            Source arg;
            a->tmp = FZ_MARK(++cmpinternal.tmp_counter);
            if (fz_facts_po != NULL)
                fz_fact_seen(a, cmpinternal.tmp_counter);
            arg = a->source;
            if (is_compiletime(arg)) {
                sk_incref(CompileTime_Get(arg));
                length = 0;
                if (forget != NULL && a->array != NullArray)
                    Psyco_ForgetConstantClass(forget, a);
            }
            else {
                length = a->array->count;
                if (length) /* avoid recursive call if unneeded */
                    fz_compress(a->array, forget); /* store the subarray */
            }
            fz_putarg(a->source); /* store the 'source' field */
            fz_putopc(length);    /* store the length of the subarray */
            if (a->type_hint != NULL) {
                sk_incref(a->type_hint);
                fz_putarg(CompileTime_NewSk(a->type_hint));
                fz_putopc(FZ_OPC_HINT);
            }
        }
    }
}
/* Compression note: if we implement sharing of common initial segments
   (which could save another 50% memory) we get better results by storing
   the 'source' field *before* its sub-array. This will complicate
   compatible_array() a bit. */

PSY_INLINE Source
fz_getarg(void)
{
    return *--cmpinternal.buf_args;
}

PSY_INLINE int
fz_getopc(void)
{
    int result = *cmpinternal.buf_opc++;
    cmpinternal.hint = 0;
    if (result == FZ_OPC_HINT) {
        cmpinternal.hint = fz_getarg();
        result = *cmpinternal.buf_opc++;
    }
    if (result == FZ_OPC_EXT)
        result = (int)fz_getarg();
    return result;
}

/* the top count of the snapshot being read, its facts read into
   fz_facts */
static int
fz_top_count(void)
{
    int opc = fz_getopc();
    fz_facts.n = 0;
    if (opc == FZ_OPC_FACTS) {
        long head = (long)fz_getarg();
        int j;
        fz_facts.n = (int)(head & 0xff);
        fz_facts.items = head >> 8;
        for (j = 0; j < fz_facts.n; j++) {
            long w = (long)fz_getarg();
            fz_facts.f[j].kind = (char)(w & 0xff);
            fz_facts.f[j].lo = (w >> 8) & FZ_FACT_POS_MAX;
            fz_facts.f[j].hi = (w >> (8 + FZ_FACT_POS_BITS)) & FZ_FACT_POS_MAX;
            fz_facts.f[j].bound =
                fz_facts.f[j].kind == LE_FACT_BELOW ? (long)fz_getarg() : 0;
        }
        opc = fz_getopc();
    }
    return opc;
}

/* after fz_compress stored a snapshot of fz_facts_po, its first item
   marked 'base' + 1: the facts whose values it holds, stored */
static void
fz_put_facts(unsigned long base)
{
    PsycoObject *po = fz_facts_po;
    long items = cmpinternal.tmp_counter - base;
    long word[LE_FACTS], bound[LE_FACTS];
    char kind[LE_FACTS];
    int k, n = 0;
    for (k = 0; k < LE_FACTS; k++) {
        int j = (po->facts_next + k) % LE_FACTS;
        struct le_fact_s *f = &po->facts[j];
        long lo, hi = 0;
        if (f->kind == 0 || f->kind == LE_FACT_NONNEG ||
            fz_facts_mark[j][0] == 0 ||
            (f->kind == LE_FACT_LT && fz_facts_mark[j][1] == 0))
            continue;
        lo = items - (long)(fz_facts_mark[j][0] - base);
        if (f->kind == LE_FACT_LT)
            hi = items - (long)(fz_facts_mark[j][1] - base);
        if (items > FZ_FACT_POS_MAX)
            continue;
        kind[n] = f->kind;
        word[n] = f->kind | (lo << 8) | (hi << (8 + FZ_FACT_POS_BITS));
        bound[n] = f->bound;
        n++;
    }
    if (n == 0)
        return;
    for (k = n; k--;) {
        if (kind[k] == LE_FACT_BELOW)
            fz_putarg((Source)bound[k]);
        fz_putarg((Source)word[k]);
    }
    fz_putarg((Source)((items << 8) | n));
    fz_putopc(FZ_OPC_FACTS);
}

/* the items of 'aa' numbered as fz_compress numbers them, the values at
   fz_facts' positions put in 'found' */
static unsigned long fz_bind_counter;
static void
fz_bind_walk(vinfo_array_t *aa, vinfo_t *(*found)[2])
{
    int i, j;
    for (i = 0; i < aa->count; i++) {
        vinfo_t *a = aa->items[i];
        long pos;
        if (a == NULL || FZ_MARKED(a->tmp))
            continue;
        a->tmp = FZ_MARK(++fz_bind_counter);
        pos = fz_facts.items - (long)(fz_bind_counter - fz_mark_base);
        for (j = 0; j < fz_facts.n; j++) {
            if (fz_facts.f[j].lo == pos)
                found[j][0] = a;
            if (fz_facts.f[j].kind == LE_FACT_LT && fz_facts.f[j].hi == pos)
                found[j][1] = a;
        }
        if (!is_compiletime(a->source) && a->array->count > 0)
            fz_bind_walk(a->array, found);
    }
}

/* the facts of 'po' made those in fz_facts, about its values at their
   positions: 'po' is the state of the snapshot read last */
static void
fz_facts_settle(PsycoObject *po)
{
    vinfo_t *found[LE_FACTS][2];
    int j;
    psyco_facts_forget(po);
    if (fz_facts.n == 0)
        return;
    memset(found, 0, sizeof(found));
    fz_bind_counter = fz_mark_base;
    fz_bind_walk(&po->vlocals, found);
    fz_mark_base = fz_bind_counter;
    for (j = 0; j < fz_facts.n; j++) {
        struct le_fact_s *f = &po->facts[j];
        psyco_assert(
            found[j][0] != NULL &&
            (fz_facts.f[j].kind != LE_FACT_LT || found[j][1] != NULL));
        f->kind = fz_facts.f[j].kind;
        f->lo = found[j][0];
        f->lo_serial = f->lo->serial;
        f->hi = found[j][1];
        f->hi_serial = f->hi != NULL ? f->hi->serial : 0;
        f->bound = fz_facts.f[j].bound;
    }
    po->facts_next = fz_facts.n % LE_FACTS;
}

static void
fz_pushstack(int opc, void *ndata)
{
    int ntime = cmpinternal.tmp_counter + (FZ_OPC_LINK - opc);
    struct vcilink_s **q;
    struct vcilink_s *p = psyco_llalloc_vci();
    p->time = ntime;
    p->v.data = ndata;

    /* Record the pending link by inserting it inon the vcilink linked list.
       'ntime' is the value that tmp_counter will have when the pending
       item is found, so currently 'ntime >= tmp_counter'.
       This linked list is sorted against the time, smallest time first. */
    q = &cmpinternal.vcilink;
    while ((*q)->time < ntime) q = &(*q)->next;
    p->next = *q; /* insert new item at the correct position */
    *q = p;
}

static void
fz_uncompress(vinfo_array_t *result)
{
    int i = result->count;
    while (i--) {
        vinfo_t *a;
        int opc = fz_getopc();
        if (opc >= 0) { /* new item, potentially with its sub-array */
            Source hint = cmpinternal.hint;
            a = vinfo_new_skref(fz_getarg());
            if (hint != 0) {
                a->type_hint = CompileTime_Get(hint);
                sk_incref(a->type_hint);
            }
            if (opc != 0) { /* test to make the common path (opc==0) faster */
                a->array = array_new(opc);
                fz_uncompress(a->array);
            }
        }
        else if (opc == FZ_OPC_NULL) { /* NULL */
            continue; /* there is already NULL in result->items[i] */
        }
        else { /* link to an item not built yet */
            fz_pushstack(opc, &result->items[i]);
            continue;
        }

        /* At this point we have a real item to store into the array */
        while (cmpinternal.tmp_counter == cmpinternal.vcilink->time) {
            struct vcilink_s *p = cmpinternal.vcilink;
            cmpinternal.vcilink = p->next;
            /* resolve link */
            vinfo_incref(a);
            *p->v.fix = a;
            psyco_llfree_vci(p);
        }
        cmpinternal.tmp_counter++;
        result->items[i] = a;
    }
}

static void
fz_parse(int length, bool clear)
{ /* highly simplified version of
     fz_uncompress() that does nothing */
    extra_assert(length >= 0);
    while (length--) {
        int opc = fz_getopc();
        if (opc >= 0) {
            Source hint = cmpinternal.hint;
            Source arg = fz_getarg();
            fz_parse(opc, clear);
            if (clear && is_compiletime(arg))
                sk_decref(CompileTime_Get(arg));
            if (clear && hint != 0)
                sk_decref(CompileTime_Get(hint));
        }
    }
}

/* the slot of the source of the item at 'path' (ended by -1 if shorter
   than FIXPATH_MAX) in an array of 'count' items, from depth 'depth': NULL
   if the item is a link to one stored earlier or has items under it */
static Source *
fz_slot_at(int count, const short *path, int depth)
{
    while (count--) {
        int opc = fz_getopc();
        Source *slot;
        if (opc < 0) { /* NULL, or a link */
            if (count == path[depth])
                return NULL;
            continue;
        }
        slot = --cmpinternal.buf_args;
        if (count == path[depth]) {
            if (depth + 1 < FIXPATH_MAX && path[depth + 1] >= 0)
                return fz_slot_at(opc, path, depth + 1);
            return opc == 0 ? slot : NULL;
        }
        fz_parse(opc, false);
    }
    return NULL;
}

static void
fz_find_rt1(vinfo_array_t *aa, int length, fz_find_fn callback, void *extra)
{ /* simplified version of fz_uncompress()
     that does not build anything */
    extra_assert(length >= 0);
    while (length--) {
        int opc = fz_getopc();
        if (opc >= 0) {
            vinfo_t *a;
            Source source = fz_getarg();
            if (is_compiletime(source)) {
                /* no run-time value should exist under a compile-time one */
                extra_assert(aa == NULL || length < aa->count);
                if (opc > 0)
                    fz_find_rt1(NULL, opc, NULL, NULL);
            }
            else {
                extra_assert(aa != NULL && length < aa->count);
                a = aa->items[length];
                if (is_runtime(source))
                    (*callback)(a, source, extra);
                if (opc > 0)
                    fz_find_rt1(a->array, opc, callback, extra);
            }
        }
    }
}

PSY_INLINE void
fz_load_fpo(FrozenPsycoObject *fpo)
{
    cmpinternal.buf_opc = (signed char *)fpo->fz_vlocals_opc;
    cmpinternal.buf_args = fpo->fz_vlocals_opc;
}

DEFINEFN void
fz_find_runtimes(vinfo_array_t *aa, FrozenPsycoObject *fpo,
                 fz_find_fn callback, void *extra, bool clear)
{
    fz_load_fpo(fpo);
    fz_find_rt1(aa, fz_top_count(), callback, extra);
}

/* the snapshot of 'aa', with the facts of 'facts' about its values if not
   NULL ('signs': those that a value is non-negative made its sign) */
static void
fz_build_forget(FrozenPsycoObject *fpo, vinfo_array_t *aa, PsycoObject *forget,
                PsycoObject *facts, bool signs)
{
    int opc_size, arg_size;
    signed char *nbuf;
    unsigned long base = fz_mark_base;
    cmpinternal.buf_opc = cmpinternal.buf_end;
    cmpinternal.buf_args = (Source *)cmpinternal.buf_begin;
    cmpinternal.tmp_counter = fz_mark_base;
    if (facts != NULL && psyco_facts_any(facts)) {
        fz_facts_po = facts;
        fz_facts_signs = signs;
        memset(fz_facts_mark, 0, sizeof(fz_facts_mark));
    }
    fz_compress(aa, forget);
    fz_mark_base = cmpinternal.tmp_counter;
    fz_putopc(aa->count);
    if (fz_facts_po != NULL) {
        fz_put_facts(base);
        fz_facts_po = NULL;
    }
    opc_size = cmpinternal.buf_end - cmpinternal.buf_opc;
    arg_size = ((signed char *)cmpinternal.buf_args) - cmpinternal.buf_begin;
    nbuf = fz_internal_copy(&cmpinternal, arg_size + opc_size);
    fpo->fz_vlocals_opc = (Source *)(nbuf + arg_size);
}

PSY_INLINE void
fz_load_fpo_stack(FrozenPsycoObject *fpo)
{
    fz_load_fpo(fpo);
    cmpinternal.tmp_counter = 0;
    cmpinternal.vcilink = &cmpinternal.sentinel;
    cmpinternal.sentinel.time = INT_MAX; /* sentinel */
}

PSY_INLINE int
fz_top_array_count(FrozenPsycoObject *fpo)
{
    int result;
    if (fpo->fz_vlocals_opc == NULL)
        return 0;
    fz_load_fpo(fpo);
    result = fz_top_count();
    extra_assert(result >= 0);
    return result;
}

PSY_INLINE void
fz_unfreeze(vinfo_array_t *aa, FrozenPsycoObject *fpo)
{
    fz_load_fpo_stack(fpo);
    aa->count = fz_top_count();
    fz_uncompress(aa);
    /* no more pending link should be left */
    extra_assert(cmpinternal.vcilink == &cmpinternal.sentinel);
}

PSY_INLINE void
fz_release(FrozenPsycoObject *fpo)
{
    if (fpo->fz_vlocals_opc != NULL) {
        fz_load_fpo(fpo);
        fz_parse(fz_top_count(),
                 true); /* find the beginning of the pseudo-code */
        PyMem_FREE(cmpinternal.buf_args);
    }
}

/* The frozen form of a call's values (Python/frames.h:le_record_t): as a
   snapshot's, in the current piece's memory, its constants held until
   the piece is freed */
/* Records are frozen and read while the dispatcher may be part way
   through its own use of cmpinternal (a free emitted while it unifies):
   each runs on a cmpinternal of its own, and puts the dispatcher's back. */
static vcompat_internal_t record_internal = {NULL, NULL};
/* the dispatcher's, while a record's runs: put back too if the compile
   is abandoned meanwhile (out of memory) */
static vcompat_internal_t dispatcher_internal;
static bool record_internal_in = false;

static void
record_internal_enter(void)
{
    dispatcher_internal = cmpinternal;
    cmpinternal = record_internal;
    record_internal_in = true;
}

static void
record_internal_leave(void)
{
    record_internal = cmpinternal;
    cmpinternal = dispatcher_internal;
    record_internal_in = false;
}

static int frozen_arg_size, frozen_opc_size;

DEFINEFN void
psyco_freeze_begin(vinfo_array_t *aa)
{
    record_internal_enter();
    cmpinternal.buf_opc = cmpinternal.buf_end;
    cmpinternal.buf_args = (Source *)cmpinternal.buf_begin;
    cmpinternal.tmp_counter = fz_mark_base;
    fz_compress(aa, NULL);
    fz_mark_base = cmpinternal.tmp_counter;
    fz_putopc(aa->count);
    frozen_opc_size = cmpinternal.buf_end - cmpinternal.buf_opc;
    frozen_arg_size =
        ((signed char *)cmpinternal.buf_args) - cmpinternal.buf_begin;
    record_internal_leave();
}

/* the constant at 'slot', a frozen record's, replaced by a copy of its
   own in 'piece': read only, with a count that never falls to zero, so
   that the record holds no reference the compiler counts (a respawn's
   replay sees the same counts: set_ct_value) */
/* where record_constant_own takes its copies from: the piece's arena, or
   (piece NULL) the next of a block counted for them */
static source_known_t *constants_next;

/* A record's copies, one per distinct constant: the open table of those
   made so far for the record now frozen, by value, flags and use */
static source_known_t **constants_seen;
static size_t constants_mask;

static void
constants_seen_begin(long n)
{
    size_t size = 16;
    while (size < 2 * (size_t)n) size *= 2;
    if (size > constants_mask + 1 || constants_seen == NULL) {
        PyMem_Free(constants_seen);
        constants_seen = PyMem_Malloc(size * sizeof(*constants_seen));
        if (constants_seen == NULL)
            OUT_OF_MEMORY();
        constants_mask = size - 1;
    }
    memset(constants_seen, 0, (constants_mask + 1) * sizeof(*constants_seen));
}

static void
record_constant_own(Source *slot, le_piece_t *piece)
{
    source_known_t *sk = CompileTime_Get(*slot);
    long flags = sk->refcount1_flags & SkFlagMask;
    size_t k =
        ((size_t)sk->value * 0x9E3779B97F4A7C15UL >> 7) & constants_mask;
    source_known_t *own;
    while ((own = constants_seen[k]) != NULL &&
           (own->value != sk->value ||
            (own->refcount1_flags & SkFlagMask) != flags ||
            own->used != sk->used))
        k = (k + 1) & constants_mask;
    if (own == NULL) {
        own = piece != NULL ? le_piece_arena_alloc(piece, sizeof(*own))
                            : constants_next++;
        own->refcount1_flags = flags + (1L << 40) * SkFlagEnd;
        own->value = sk->value;
        own->used = sk->used;
        constants_seen[k] = own;
    }
    *slot = CompileTime_NewSk(own);
    sk_decref(sk); /* fz_compress's */
}

/* how many constants record_constants_own copies */
static long
record_constants_count(int length)
{
    long n = 0;
    while (length--) {
        int opc = *cmpinternal.buf_opc++;
        if (opc == FZ_OPC_HINT) {
            --cmpinternal.buf_args;
            n++;
            opc = *cmpinternal.buf_opc++;
        }
        if (opc == FZ_OPC_EXT)
            opc = (int)*--cmpinternal.buf_args;
        if (opc >= 0) {
            Source *slot = --cmpinternal.buf_args;
            n += record_constants_count(opc);
            n += is_compiletime(*slot);
        }
    }
    return n;
}

static void
record_constants_own(int length, le_piece_t *piece)
{
    while (length--) {
        int opc = *cmpinternal.buf_opc++;
        if (opc == FZ_OPC_HINT) {
            record_constant_own(--cmpinternal.buf_args, piece);
            opc = *cmpinternal.buf_opc++;
        }
        if (opc == FZ_OPC_EXT)
            opc = (int)*--cmpinternal.buf_args;
        if (opc >= 0) {
            Source *slot = --cmpinternal.buf_args;
            record_constants_own(opc, piece);
            if (is_compiletime(*slot))
                record_constant_own(slot, piece);
        }
    }
}

DEFINEFN Source *
psyco_freeze_end_heap(void **block)
{
    char *dest;
    long n;
    int count;
    signed char *opc = record_internal.buf_opc;
    Source *args = record_internal.buf_args;
    record_internal_enter();
    cmpinternal.buf_opc = opc;
    cmpinternal.buf_args =
        (Source *)(record_internal.buf_begin + frozen_arg_size);
    count = *cmpinternal.buf_opc++;
    if (count == FZ_OPC_EXT)
        count = (int)*--cmpinternal.buf_args;
    n = record_constants_count(count);
    /* the buffer as it was */
    cmpinternal.buf_opc = opc;
    cmpinternal.buf_args = args;
    record_internal_leave();
    dest = PyMem_Malloc(n * sizeof(source_known_t) + frozen_arg_size +
                        frozen_opc_size);
    if (dest == NULL)
        OUT_OF_MEMORY();
    *block = dest;
    constants_next = (source_known_t *)dest;
    constants_seen_begin(n);
    dest += n * sizeof(source_known_t);
    memcpy(dest, record_internal.buf_begin, frozen_arg_size);
    memcpy(dest + frozen_arg_size, record_internal.buf_opc, frozen_opc_size);
    record_internal_enter();
    cmpinternal.buf_opc = (signed char *)(dest + frozen_arg_size);
    cmpinternal.buf_args = (Source *)(dest + frozen_arg_size);
    count = *cmpinternal.buf_opc++;
    if (count == FZ_OPC_EXT)
        count = (int)*--cmpinternal.buf_args;
    record_constants_own(count, NULL);
    record_internal_leave();
    return (Source *)(dest + frozen_arg_size);
}

DEFINEFN Source *
psyco_freeze_end(code_t *code)
{
    le_piece_t *piece = psyco_code_piece(code);
    char *dest =
        le_piece_arena_alloc(piece, frozen_arg_size + frozen_opc_size);
    memcpy(dest, record_internal.buf_begin, frozen_arg_size);
    memcpy(dest + frozen_arg_size, record_internal.buf_opc, frozen_opc_size);
    record_internal_enter();
    {
        int count;
        cmpinternal.buf_opc = (signed char *)(dest + frozen_arg_size);
        cmpinternal.buf_args = (Source *)(dest + frozen_arg_size);
        count = *cmpinternal.buf_opc++;
        if (count == FZ_OPC_EXT)
            count = (int)*--cmpinternal.buf_args;
        constants_seen_begin(record_constants_count(count));
        cmpinternal.buf_opc = (signed char *)(dest + frozen_arg_size);
        cmpinternal.buf_args = (Source *)(dest + frozen_arg_size);
        count = *cmpinternal.buf_opc++;
        if (count == FZ_OPC_EXT)
            count = (int)*--cmpinternal.buf_args;
        record_constants_own(count, piece);
    }
    record_internal_leave();
    return (Source *)(dest + frozen_arg_size);
}

DEFINEFN vinfo_array_t *
psyco_thaw(Source *frozen)
{
    vinfo_array_t *aa;
    record_internal_enter();
    cmpinternal.buf_opc = (signed char *)frozen;
    cmpinternal.buf_args = frozen;
    cmpinternal.tmp_counter = 0;
    cmpinternal.vcilink = &cmpinternal.sentinel;
    cmpinternal.sentinel.time = INT_MAX;
    aa = array_new(fz_getopc());
    fz_uncompress(aa);
    extra_assert(cmpinternal.vcilink == &cmpinternal.sentinel);
    record_internal_leave();
    return aa;
}

PSY_INLINE void
fz_check_invariant(FrozenPsycoObject *fpo)
{
}

PSY_INLINE void
fz_restore_invariant(FrozenPsycoObject *fpo)
{
}

/***************************************************************/

/* A snapshot's pyc_data is shared by every snapshot whose frozen pyc_data
   is the same byte for byte once next_instr, which the snapshot keeps
   itself, is left out: most of one code object's snapshots differ only
   there. Equal bytes make an equal copy for fpo_unfreeze, so sharing
   changes nothing a snapshot says; the shared copy holds its own
   references to changing_globals and stored_globals, so an equal pointer
   is the same object.
   A hash set by contents, chained, each item counted by the snapshots
   holding it. */
typedef struct pyc_shared_s {
    struct pyc_shared_s *next;
    unsigned int hash, refcnt;
    pyc_data_t pyc; /* partially allocated (frozen_size), next_instr 0 */
} pyc_shared_t;
static pyc_shared_t **pyc_set = NULL;
static size_t pyc_set_mask = 0, pyc_set_count = 0;

static void
pyc_set_grow(void)
{
    size_t i, size = pyc_set == NULL ? 256 : 2 * (pyc_set_mask + 1);
    pyc_shared_t **n = PyMem_Calloc(size, sizeof(pyc_shared_t *));
    if (n == NULL) {
        if (pyc_set == NULL)
            OUT_OF_MEMORY();
        return; /* longer chains */
    }
    for (i = 0; pyc_set != NULL && i <= pyc_set_mask; i++)
        while (pyc_set[i] != NULL) {
            pyc_shared_t *e = pyc_set[i];
            pyc_set[i] = e->next;
            e->next = n[e->hash & (size - 1)];
            n[e->hash & (size - 1)] = e;
        }
    PyMem_Free(pyc_set);
    pyc_set = n;
    pyc_set_mask = size - 1;
}

_Static_assert(offsetof(pyc_data_t, blockstack) % 4 == 0 &&
                   sizeof(le_block_t) % 4 == 0,
               "pyc_share hashes 32-bit words");

static pyc_data_t *
pyc_share(pyc_data_t *pr)
{
    pyc_data_t key;
    size_t i, n = frozen_size(pr);
    uint64_t h64 = 14695981039346656037ULL;
    unsigned int h;
    pyc_shared_t *e;
    memcpy(&key, pr, n);
    key.next_instr = 0;
    for (i = 0; i < n / 4; i++)
        h64 = (h64 ^ ((uint32_t *)&key)[i]) * 1099511628211ULL;
    h = (unsigned int)(h64 ^ (h64 >> 32));
    if (pyc_set_count >= pyc_set_mask)
        pyc_set_grow();
    for (e = pyc_set[h & pyc_set_mask]; e != NULL; e = e->next)
        if (e->hash == h && frozen_size(&e->pyc) == n &&
            !memcmp(&e->pyc, &key, n)) {
            e->refcnt++;
            return &e->pyc;
        }
    e = PyMem_Malloc(offsetof(pyc_shared_t, pyc) + n);
    if (e == NULL)
        OUT_OF_MEMORY();
    e->hash = h;
    e->refcnt = 1;
    frozen_copy(&e->pyc, &key);
    e->next = pyc_set[h & pyc_set_mask];
    pyc_set[h & pyc_set_mask] = e;
    pyc_set_count++;
    return &e->pyc;
}

static void
pyc_unshare(pyc_data_t *p)
{
    pyc_shared_t *e =
        (pyc_shared_t *)((char *)p - offsetof(pyc_shared_t, pyc));
    pyc_shared_t **pe;
    if (--e->refcnt > 0)
        return;
    for (pe = &pyc_set[e->hash & pyc_set_mask]; *pe != e; pe = &(*pe)->next);
    *pe = e->next;
    pyc_set_count--;
    Py_XDECREF(e->pyc.changing_globals);
    Py_XDECREF(e->pyc.stored_globals);
    PyMem_Free(e);
}

/* fpo_build, keeping the facts of 'facts' (po or NULL); without 'signs',
   facts that values are non-negative are not made their signs, so the
   state's values are left as they are */
static void
fpo_build_facts(FrozenPsycoObject *fpo, PsycoObject *po, PsycoObject *facts,
                bool signs)
{
    /* drops the constants' checked types, which are not in the snapshot */
    fz_build_forget(fpo, &po->vlocals, po, facts, signs);
#if ALL_CHECKS
    {
        long forgotten = psyco_stat_forgotten_types;
        Psyco_ForgetConstantClasses(po); /* fz_compress left none */
        extra_assert(psyco_stat_forgotten_types == forgotten);
    }
#endif
    psyco_assert_coherent1(po, false);
    fpo->fz_stuff.fz_stack_depth = po->stack_depth;
    SAVE_PROCESSOR_FROZENOBJECT(fpo, po);
    fpo->fz_next_instr = po->pr.next_instr;
    fpo->fz_pyc_data = pyc_share(&po->pr);
}

DEFINEFN
void
fpo_build(FrozenPsycoObject *fpo, PsycoObject *po)
{
    fpo_build_facts(fpo, po, po, true);
}

DEFINEFN void
psyco_facts_settle(PsycoObject *po, FrozenPsycoObject *fpo)
{
    if (fpo->fz_vlocals_opc == NULL) {
        psyco_facts_forget(po);
        return;
    }
    fz_load_fpo(fpo);
    fz_top_count();
    fz_facts_settle(po);
}

DEFINEFN
void
fpo_release(FrozenPsycoObject *fpo)
{
    if (fpo->fz_pyc_data != NULL)
        pyc_unshare(fpo->fz_pyc_data);
    fz_release(fpo);
}

static void
fpo_find_reg(vinfo_t *a, PsycoObject *po)
{
    condition_code_t cc;
    Source src = a->source;
#if REG_TOTAL > 0
    if (is_runtime(src) && !is_reg_none(src))
        REG_NUMBER(po, getreg(src)) = a;
    else
#endif
        if ((cc = psyco_vsource_cc(src)) != CC_ALWAYS_FALSE)
        po->ccregs[INDEX_CC(cc)] = a;
}

static void
fpo_find_regs_array(vinfo_array_t *source, PsycoObject *po)
{
    int i = source->count;
    while (i--) {
        vinfo_t *a = source->items[i];
        if (a != NULL) {
            fpo_find_reg(a, po);
            if (a->array != NullArray)
                fpo_find_regs_array(a->array, po);
        }
    }
}

DEFINEFN
PsycoObject *
fpo_unfreeze(FrozenPsycoObject *fpo)
{
    /* rebuild a PsycoObject from 'this' */
    PsycoObject *po = PsycoObject_New(fz_top_array_count(fpo));
    po->stack_depth = get_stack_depth(fpo);
    RESTORE_PROCESSOR_FROZENOBJECT(fpo, po);
    fz_unfreeze(&po->vlocals, fpo);
    fz_facts_settle(po);
    fpo_find_regs_array(&po->vlocals, po);
    frozen_copy(&po->pr, fpo->fz_pyc_data);
    po->pr.next_instr = fpo->fz_next_instr;
    pyc_data_build(po, psyco_get_merge_points(po->pr.co));
    po->pr.pieces = 1;
    po->pr.handled = 1;
    po->pr.instances = 1;
    psyco_assert_coherent(po);
    return po;
}

DEFINEVAR long le_parked_live = 0;
#if ALL_CHECKS
DEFINEVAR long psyco_stat_parked_frozen = 0;
#endif
static parked_state_t *live_oldest = NULL, *live_newest = NULL;

static void
live_unlink(parked_state_t *ps)
{
    if (ps->older != NULL)
        ps->older->newer = ps->newer;
    else if (live_oldest == ps)
        live_oldest = ps->newer;
    else
        return; /* not listed */
    if (ps->newer != NULL)
        ps->newer->older = ps->older;
    else
        live_newest = ps->older;
    ps->older = ps->newer = NULL;
    le_parked_live--;
}

static void
live_append(parked_state_t *ps)
{
    ps->older = live_newest;
    ps->newer = NULL;
    if (live_newest != NULL)
        live_newest->newer = ps;
    else
        live_oldest = ps;
    live_newest = ps;
    le_parked_live++;
}

/* the indices from 'a' to 'v' at exactly 'depth' more levels, not under
   a constant (fz_compress drops what is known under one) */
static bool
fixpath_at(vinfo_array_t *a, vinfo_t *v, short *path, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *x = a->items[i];
        if (x == NULL)
            continue;
        *path = i;
        if (depth == 0 ? x == v
                       : x->array != NullArray && !is_compiletime(x->source) &&
                             fixpath_at(x->array, v, path + 1, depth - 1))
            return true;
    }
    return false;
}

/* the shortest such path, ended by -1 if shorter than FIXPATH_MAX: the
   variable is nearly always a local or on the stack */
static bool
fixpath_find(vinfo_array_t *a, vinfo_t *v, short *path)
{
    int depth;
    for (depth = 0; depth < FIXPATH_MAX; depth++)
        if (fixpath_at(a, v, path, depth)) {
            if (depth + 1 < FIXPATH_MAX)
                path[depth + 1] = -1;
            return true;
        }
    return false;
}

/* a live state frozen in place: the live one, now the caller's, or NULL
   if it is left live for good */
static PsycoObject *
park_freeze(parked_state_t *ps)
{
    PsycoObject *po = ps->live;
    FrozenPsycoObject fz;
    short fixpath[FIXPATH_MAX];
    live_unlink(ps);
    if (po->pr.exc != NULL || po->pr.val != NULL || po->pr.tb != NULL)
        return NULL;
    fixpath[0] = -1;
    if (ps->fix != NULL && !fixpath_find(&po->vlocals, ps->fix, fixpath))
        return NULL;
    psyco_assert_coherent(po);
    fpo_mark_new(&fz);
    fz.fz_next_instr = po->pr.next_instr;
    fz.fz_pyc_data = pyc_share(&po->pr);
    fz_build_forget(&fz, &po->vlocals, NULL, po, true);
    fz.fz_stuff.fz_stack_depth = po->stack_depth;
    SAVE_PROCESSOR_FROZENOBJECT((&fz), po);
    /* the live part is overwritten from here */
    memcpy(ps->fixpath, fixpath, sizeof(fixpath));
    ps->fz = fz;
    ps->respawn_proxy = po->respawn_proxy;
    ps->merge_points = po->pr.merge_points;
    ps->block_mp = po->block_mp;
    ps->mp_serial = po->mp_serial;
    ps->respawn_cnt = po->respawn_cnt;
    ps->stack_base = po->pr.stack_base;
    ps->stack_level = po->pr.stack_level;
    ps->live = NULL;
    LE_STAT(psyco_stat_parked_frozen++);
    return po;
}

DEFINEFN void
psyco_park(parked_state_t *ps, PsycoObject *po, vinfo_t *fix)
{
    /* where it resumes, code is written elsewhere */
    psyco_block_code_count(po);
    ps->live = po;
    ps->fix = fix;
    ps->older = ps->newer = NULL;
    if (po->pr.exc != NULL || po->pr.val != NULL || po->pr.tb != NULL)
        return;
    live_append(ps);
    if (le_parked_live > PARK_LIVE_MAX) {
        PsycoObject *oldest = park_freeze(live_oldest);
        if (oldest != NULL)
            PsycoObject_Delete(oldest);
    }
}

DEFINEFN PsycoObject *
psyco_unpark(parked_state_t *ps, vinfo_t **fix)
{
    PsycoObject *po = ps->live;
    if (po != NULL) {
        /* freezing it costs less than copying it, and a state used once,
           as most are, is never unfrozen */
        vinfo_t *live_fix = ps->fix; /* park_freeze writes over it */
        PsycoObject *copy;
        if (park_freeze(ps) != NULL) {
            *fix = live_fix;
            return po;
        }
        /* left live: the copy has the 'tmp' marks of 'po' pointing into it */
        copy = PsycoObject_Duplicate(po);
        *fix = ps->fix;
        ps->live = copy;
        if (ps->fix != NULL)
            ps->fix = ps->fix->tmp;
        return po;
    }
    else {
        vinfo_t *v = NULL;
        vinfo_array_t *a;
        int i;
        po = fpo_unfreeze(&ps->fz);
        po->respawn_proxy = ps->respawn_proxy;
        po->pr.merge_points = ps->merge_points;
        po->block_mp = ps->block_mp;
        po->mp_serial = ps->mp_serial;
        po->respawn_cnt = ps->respawn_cnt;
        po->pr.stack_base = ps->stack_base;
        po->pr.stack_level = ps->stack_level;
        psyco_assert_coherent(po);
        a = &po->vlocals;
        for (i = 0; i < FIXPATH_MAX && ps->fixpath[i] >= 0; i++) {
            v = a->items[ps->fixpath[i]];
            a = v->array;
        }
        if (ps->fz.fz_respawned_from != NULL && v != NULL &&
            v->source != ps->fix_was) {
            /* the block's snapshot has it constant */
            sk_decref(CompileTime_Get(v->source));
            v->source = ps->fix_was;
            fpo_find_reg(v, po);
            psyco_assert_coherent(po);
        }
        *fix = v;
        return po;
    }
}

DEFINEFN void
psyco_park_offer(parked_state_t *ps, PsycoObject *po)
{
    if (ps != NULL && (ps->live != NULL || ps->fz.fz_vlocals_opc == NULL ||
                       ps->fz.fz_respawned_from != NULL))
        ps = NULL; /* live, released, or a block's already */
    le_compiler()->offered_ps = ps;
    le_compiler()->offered_po = ps != NULL ? po : NULL;
}

DEFINEFN bool
psyco_park_take(FrozenPsycoObject *fpo, PsycoObject *po, CodeBufferObject *b)
{
    parked_state_t *ps = le_compiler()->offered_ps;
    Source *slot = NULL;
    Source now = 0;
    if (ps == NULL || le_compiler()->offered_po != po)
        return false;
    psyco_park_offer(NULL, NULL);
    if (ps->fixpath[0] >= 0) {
        /* the fix, in the frozen form and in 'po' */
        vinfo_array_t *a = &po->vlocals;
        int i;
        for (i = 0; i < FIXPATH_MAX && ps->fixpath[i] >= 0; i++) {
            now = a->items[ps->fixpath[i]]->source;
            a = a->items[ps->fixpath[i]]->array;
        }
        fz_load_fpo(&ps->fz);
        slot = fz_slot_at(fz_top_count(), ps->fixpath, 0);
        if (slot == NULL || !is_runtime(*slot) || !is_compiletime(now))
            return false;
    }
    /* what fpo_build does to the state, but freezing it */
    Psyco_ForgetConstantClasses(po);
    psyco_assert_coherent1(po, false);
    if (slot != NULL) {
        ps->fix_was = *slot;
        sk_incref(CompileTime_Get(now)); /* the snapshot's reference */
        *slot = now;
    }
    *fpo = ps->fz;
    fpo_mark_new(fpo);
    Py_INCREF(b);
    ps->fz.fz_respawned_from = b;
#if ALL_CHECKS
    {
        /* the snapshot fpo_build would make */
        FrozenPsycoObject built;
        signed char *s1, *s2;
        Source *a1, *a2;
        fpo_mark_new(&built);
        fpo_build_facts(&built, po, po, false);
        psyco_assert(built.fz_stuff.fz_stack_depth ==
                         fpo->fz_stuff.fz_stack_depth &&
                     built.fz_next_instr == fpo->fz_next_instr &&
                     built.fz_pyc_data == fpo->fz_pyc_data &&
                     built.fz_last_used_reg == fpo->fz_last_used_reg);
        fz_load_fpo(&built);
        fz_parse(fz_top_count(), false);
        a1 = cmpinternal.buf_args;
        s1 = cmpinternal.buf_opc;
        fz_load_fpo(fpo);
        fz_parse(fz_top_count(), false);
        a2 = cmpinternal.buf_args;
        s2 = cmpinternal.buf_opc;
        psyco_assert(
            built.fz_vlocals_opc - a1 == fpo->fz_vlocals_opc - a2 &&
            s1 - (signed char *)built.fz_vlocals_opc ==
                s2 - (signed char *)fpo->fz_vlocals_opc &&
            memcmp(a1, a2, (char *)built.fz_vlocals_opc - (char *)a1) == 0 &&
            memcmp(built.fz_vlocals_opc, fpo->fz_vlocals_opc,
                   s1 - (signed char *)built.fz_vlocals_opc) == 0);
        fpo_release(&built);
    }
#endif
    return true;
}

DEFINEFN void
psyco_park_release(parked_state_t *ps)
{
    if (ps->live != NULL) {
        live_unlink(ps);
        PsycoObject_Delete(ps->live);
        ps->live = NULL;
    }
    else if (ps->fz.fz_respawned_from != NULL) {
        CodeBufferObject *b = ps->fz.fz_respawned_from;
        LE_STAT(psyco_stat_parked_frozen--);
        ps->fz.fz_respawned_from = NULL;
        Py_DECREF(b);
    }
    else if (ps->fz.fz_vlocals_opc != NULL || ps->fz.fz_pyc_data != NULL) {
        LE_STAT(psyco_stat_parked_frozen--);
        fpo_release(&ps->fz);
    }
    fpo_mark_unused(&ps->fz);
}

/*****************************************************************
 * Respawning is restoring a frozen compiler state into a live
 * PsycoObject and restarting the compilation. It will produce
 * exactly the same code up to a given point. This point was
 * a jump in the run-time code, pointing to code that we did
 * not compile yet. The purpose of 'replaying' the compilation
 * is to rebuild exactly the same state as the compiler had when
 * it emitted the jump instruction in the first place. At this
 * point we can go on with the real compilation of the missing
 * code.
 *
 * This is all based on the idea that we want to avoid tons
 * of copies of PsycoObjects all around for all pending
 * compilation branches, and there are a lot of them -- e.g. all
 * instructions that could trigger an exception have such a
 * (generally uncompiled) branch.
 *****/

#if ALL_CHECKS
typedef struct {
    unsigned long x;  /* what is compared (replay check, below) */
    long value;       /* a constant's value, else 0 */
    PyTypeObject *tp; /* a constant object's type, for the report */
    short index;      /* in its array, */
    short depth;      /* and that array's nesting depth */
} respawn_item_t;
#endif

typedef struct respawn_s {
    void *write_jmp;
    int respawn_cnt;
    CodeBufferObject *respawn_from;
#if ALL_CHECKS
    struct respawn_check_s {
        const char
            *file; /* where the point was made (LE_RESPAWN_SITE), or NULL */
        int line;
        int next_instr;
        int stack_depth;
        int count;
        respawn_item_t *items; /* po->vlocals, flattened */
    } check;
#endif
} respawn_t;

#if ALL_CHECKS
/* Replay check. A replay must reach its respawn point in exactly the state
   the first compile was in there (see the warning in dispatcher.h). Each
   respawn point records where it was made and a flattened copy of the
   state; the replay compares them when it detects the point, and stops at
   the first difference instead of compiling a branch for the wrong state.
   Fields known about run-time values are left out (see below).
   Only the final point of a chain of respawned buffers is checked. */
DEFINEVAR _Thread_local const char *psyco_respawn_file = NULL;
DEFINEVAR _Thread_local int psyco_respawn_line = 0;

static int
respawn_flatten(vinfo_array_t *a, int depth, respawn_item_t *out, int n)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        respawn_item_t it = {1, 0, NULL, (short)i, (short)depth};
        if (v == NULL)
            ;
        else if (is_compiletime(v->source)) {
            /* folding can build an immutable value afresh on each compile (a
               constant tuple, or a slice of constants forced): compare those
               by type. Any other object, such as a class or a function, by
               identity, but see respawn_same_constant */
            source_known_t *sk = CompileTime_Get(v->source);
            PyObject *o = (PyObject *)sk->value;
            it.value = sk->value;
            if (sk->refcount1_flags & SkFlagPyObj)
                it.tp = Py_TYPE(o);
            if (it.tp != NULL &&
                (PyTuple_CheckExact(o) || PyUnicode_CheckExact(o) ||
                 PyBytes_CheckExact(o) || PyLong_CheckExact(o) ||
                 PyFloat_CheckExact(o) || PyFrozenSet_CheckExact(o) ||
                 PySlice_Check(o)))
                it.x = (unsigned long)it.tp * 4 + 3;
            else if (it.tp == &PyCFunction_Type)
                /* a built-in bound method, made by folding an attribute lookup
                   on a constant: compare which C function it wraps */
                it.x = (unsigned long)((PyCFunctionObject *)o)->m_ml * 4 + 3;
            else
                it.x = (unsigned long)sk->value * 4 + 2;
        }
        else
            it.x =
                (unsigned long)v->source; /* a location, or a virtual type */
        if (out != NULL)
            out[n] = it;
        n++;
        /* a type hint decides whether a guard is emitted */
        if (v != NULL && v->type_hint != NULL) {
            respawn_item_t h = {(unsigned long)v->type_hint->value * 4 + 2,
                                v->type_hint->value, NULL, -1,
                                (short)(depth + 1)};
            if (out != NULL)
                out[n] = h;
            n++;
        }
        /* a virtual object's fields are part of the state; under a run-time or
           compile-time value they are only known fields, which a snapshot may
           drop, so a replay can legitimately know less */
        if (v != NULL && is_virtualtime(v->source) && v->array != NullArray)
            n = respawn_flatten(v->array, depth + 1, out, n);
    }
    return n;
}

/* a point's own copy lives as long as its piece; the replay's is freed */
static void
respawn_check_fill(struct respawn_check_s *c, PsycoObject *po, bool owned)
{
    c->file = psyco_respawn_file;
    c->line = psyco_respawn_line;
    c->next_instr = po->pr.next_instr;
    c->stack_depth = po->stack_depth;
    c->count = respawn_flatten(&po->vlocals, 0, NULL, 0);
    if (owned)
        c->items = le_piece_alloc(c->count * sizeof(respawn_item_t) + 1);
    else
        c->items = PyMem_Malloc(c->count * sizeof(respawn_item_t) + 1);
    if (c->items == NULL)
        OUT_OF_MEMORY();
    respawn_flatten(&po->vlocals, 0, c->items, 0);
}

static const char *
respawn_item_kind(respawn_item_t *it)
{
    switch (it->x & 3) {
        case 1:
            return "null";
        case 2:
            return it->tp ? "constant object" : "constant";
        case 3:
            return "constant immutable value";
        default:
            return "run-time or virtual source";
    }
}

/* the same constant, whatever its flags (a constant object made without
   SkFlagPyObj, such as LOAD_CONST's, and the same object with it) */
static bool
respawn_same_constant(respawn_item_t *a, respawn_item_t *b)
{
    return (a->x & 2) && (b->x & 2) && a->value == b->value;
}

static void
respawn_check(respawn_t *rs, PsycoObject *po)
{
    struct respawn_check_s now;
    int i, diff = -1;
    respawn_check_fill(&now, po, false);
    for (i = 0; i < now.count && i < rs->check.count; i++)
        if ((now.items[i].x != rs->check.items[i].x &&
             !respawn_same_constant(&now.items[i], &rs->check.items[i])) ||
            now.items[i].depth != rs->check.items[i].depth) {
            diff = i;
            break;
        }
    if (diff < 0 && now.count != rs->check.count)
        diff = i;
    if (now.file != rs->check.file || now.line != rs->check.line ||
        now.next_instr != rs->check.next_instr ||
        now.stack_depth != rs->check.stack_depth || diff >= 0) {
        fprintf(stderr,
                "psyco: replay reached respawn point %d in a different state\n"
                "  code %s, first compile / replay:\n"
                "  made at: %s:%d / %s:%d\n"
                "  next_instr: %d / %d\n"
                "  stack_depth: %d / %d\n"
                "  state items: %d / %d\n",
                rs->respawn_cnt, PyUnicode_AsUTF8(po->pr.co->co_name),
                rs->check.file ? rs->check.file : "?", rs->check.line,
                now.file ? now.file : "?", now.line, rs->check.next_instr,
                now.next_instr, rs->check.stack_depth, now.stack_depth,
                rs->check.count, now.count);
        if (diff >= 0) {
            respawn_item_t *a =
                diff < rs->check.count ? &rs->check.items[diff] : NULL;
            respawn_item_t *b = diff < now.count ? &now.items[diff] : NULL;
            fprintf(stderr, "  first difference at flattened item %d:\n",
                    diff);
            if (a)
                fprintf(stderr,
                        "    first compile: [%d] at depth %d, %s %#lx%s%s\n",
                        a->index, a->depth, respawn_item_kind(a), a->x,
                        a->tp ? ", type " : "", a->tp ? a->tp->tp_name : "");
            if (b)
                fprintf(stderr,
                        "    replay:        [%d] at depth %d, %s %#lx%s%s\n",
                        b->index, b->depth, respawn_item_kind(b), b->x,
                        b->tp ? ", type " : "", b->tp ? b->tp->tp_name : "");
        }
        Py_FatalError("psyco: respawn replay diverged");
    }
    PyMem_Free(now.items);
}
#endif

/* The inline context's code being compiled into its site's room
   (returns.h): the respawn that compiles it goes on, once its replay
   reaches the call, at 'at', in the room (psyco_respawn_detected), unless
   it was used already by a try abandoned for memory */
struct le_in_place_s {
    respawn_t *rs;
    code_t *at, *room, *room_end;
    le_piece_t *room_piece;
    bool used;
};

static code_t *
respawn_compile(respawn_t *rs, long respawn_value);
/* Compiles the branch the respawn 'rs' stands for, starting at its point
   with 'respawn_value' there (a return context at a call, returns.h; -1
   elsewhere), and returns it, moved */
static code_t *
respawn_guarded(respawn_t *rs, long respawn_value)
{
    code_t *r;
    /* where the jump went as the compile began */
    code_t *stub =
        rs->write_jmp != NULL ? le_jump_target((code_t *)rs->write_jmp) : NULL;
    le_compile_guard_t g;
#if LE_CODESTATS
    long t0 = le_now_ns();
    psyco_cs_load_respawn = false;
#endif
    LE_COMPILE_BEGIN(LE_ENTER_RESPAWN);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) != 0)
        psyco_guard_retry(&g); /* the replay starts from the snapshot again */
    r = respawn_compile(rs, respawn_value);
    if (rs->write_jmp == NULL || le_compiler()->handoff_compile)
        ; /* the code is the frame's alone */
    else if (le_jump_target((code_t *)rs->write_jmp) != stub) {
        /* another compile of the respawn, begun while this one ran,
           repointed the jump first: that code stays, and this one's goes */
        psyco_guard_undo();
        r = le_jump_target((code_t *)rs->write_jmp);
    }
    else {
        /* fix the jump to point to the new code */
        le_touch_add((code_t *)rs->write_jmp, r);
        change_cond_jump_target(rs->write_jmp, r);
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_RESPAWN);
    r = psyco_code_moved(r);
#if LE_CODESTATS
    if (psyco_cs_load_respawn) { /* a load guard's failure branch */
        psyco_cs_load[4] += le_now_ns() - t0;
        psyco_cs_load_respawn = false;
    }
#endif
    return r;
}

/* a stub function: 'value' (RSI) is used only by promotions */
static code_t *
do_respawn(respawn_t *rs, long value)
{
    return respawn_guarded(rs, -1);
}

static code_t *
respawn_compile(respawn_t *rs, long respawn_value)
{
    /* called when entering a not-compiled branch requiring a respawn */
    code_t *code;
    CodeBufferObject *firstcodebuf;
    CodeBufferObject *codebuf;
    PsycoObject *po;

    /* we might have a chain of code buffers, each containing a conditional
       jump to the next one. It ends with a proxy (not-yet-compiled) calling
       the function do_respawn().

       +----------+
       |  ...     |
       |  Jcond ----------->  +----------+
       |  ...     |           |  ...     |
       +----------+           |  Jcond ----------->   +-----------------+
                              |  ...     |            | CALL do_respawn |
                              +----------+            +-----------------+

       The structure 'rs' is stored in the last block (the proxy).
       'rs->respawn_from' is the previous code buffer.
       'rs->respawn_from->snapshot.fz_respawned_from' is the previous one.
       etc.
    */
    int respawn_cnt = rs->respawn_cnt;
    /* find the first code buffer in the chain */
    for (firstcodebuf = rs->respawn_from;
         firstcodebuf->snapshot.fz_respawned_from != NULL;
         firstcodebuf = firstcodebuf->snapshot.fz_respawned_from)
        respawn_cnt = firstcodebuf->snapshot.fz_respawned_cnt;
    /* respawn there */
    po = fpo_unfreeze(&firstcodebuf->snapshot);

    codebuf = psyco_new_code_buffer(NULL, NULL, &po->codelimit);
    codebuf->snapshot.fz_stuff.respawning = rs;
    codebuf->snapshot.fz_respawned_cnt = rs->respawn_cnt;
    codebuf->snapshot.fz_respawned_from = firstcodebuf;
    codebuf->snapshot.fz_respawn_value = (short)respawn_value;
    /* a respawn in the code compiled now replays the chain of blocks from
       'firstcodebuf' again: their snapshots, and the constants these name,
       are held by the piece holding 'rs->respawn_from', which holds the
       next block back the same way */
    le_edge_add(le_compiler()->piece, le_piece_of(rs->respawn_from), 0);
    po->code = insn_code_label(codebuf->codestart);
    /* respawn by restarting the Python compiler at the beginning of the
       instruction where it left. It will probably re-emit a few machine
       instructions -- not needed, they will be trashed, but this has
       rebuilt the correct PsycoObject state. This occurs when eventually
       a positive detect_respawn() is issued. */
    po->respawn_cnt = -respawn_cnt;
    po->respawn_proxy = codebuf;

    code = GLOBAL_ENTRY_POINT(po);

    CLOSE_CODE("respawned", codebuf->codestart, code);
#if LE_CODESTATS
    if (psyco_cs_load_respawn)
        psyco_cs_load[5] += code - (code_t *)codebuf->codestart;
#endif
    /* make sure detect_respawn() succeeded */
    psyco_assert(codebuf->snapshot.fz_respawned_from == rs->respawn_from);

    /* the stub and its record stay until its piece is freed: the stub is
       entered again as the jump's touch stub, and compiles again once
       this code is freed */
    return codebuf->codestart;
}

/* as psyco_respawn_detected; with 'kept', a replay that ends here goes on
   where the code written so far has got to, which stays: the point is
   inside the code of one operation, whose jumps from before it are still
   to be landed (psyco_handoff_point) */
static void
respawn_detected(PsycoObject *po, bool kept);

DEFINEFN
void
psyco_respawn_detected(PsycoObject *po)
{
    respawn_detected(po, false);
}

static void
respawn_detected(PsycoObject *po, bool kept)
{
    /* this is called when detect_respawn() succeeds. We can now proceed
       to the next code block in the picture above. When we reach the
       last one, it means we are about to compile the 'special' branch of
       a conditional jump -- the one that is not compiled yet.
    */
    CodeBufferObject *codebuf = po->respawn_proxy;
    CodeBufferObject *current = codebuf->snapshot.fz_respawned_from;
    respawn_t *rs = codebuf->snapshot.fz_stuff.respawning;
    struct le_in_place_s *in_place = le_compiler()->in_place;
    bool finished = false;

    /* 'codebuf' is the new block we are writing.
       'current' is the block we are currently respawning.
       'rs->respawn_from' is the last block before the proxy calling
          do_respawn(). */
    if (current == rs->respawn_from) {
        /* respawn finished */
        po->respawn_value = codebuf->snapshot.fz_respawn_value;
#if ALL_CHECKS
        respawn_check(rs, po);
#endif
        extra_assert(fz_top_array_count(&codebuf->snapshot) == 0);
        /* no facts: a later replay passes here without building it, and
           must find the state as this one leaves it */
        fpo_build_facts(&codebuf->snapshot, po, NULL, false);
        le_stub_frame_made(po);
        finished = true;
    }
    else {
        /* proceed to the next block */
        CodeBufferObject *nextblock;
        int respawn_cnt = rs->respawn_cnt;
        for (nextblock = rs->respawn_from;
             nextblock->snapshot.fz_respawned_from != current;
             nextblock = nextblock->snapshot.fz_respawned_from)
            respawn_cnt = nextblock->snapshot.fz_respawned_cnt;
        codebuf->snapshot.fz_respawned_from = nextblock;
        po->respawn_value = nextblock->snapshot.fz_respawn_value;
        po->respawn_cnt = -respawn_cnt;
        /* where that block's compile built its snapshot */
        Psyco_ForgetConstantClasses(po);
    }
    if (finished && kept) {
        /* the code written so far stays, entered only by the jumps back
           of the operation the point is in, whose jumps from before it
           land in it; the replay's code starts here */
        codebuf->codestart = po->code;
        return;
    }
    /* restart at the beginning of the buffer, overriding the code written
       so far. What the overwritten code made (constants, frame records) is
       held by the piece like the rest: a replay only wastes it. */
    le_reloc_forget(0, (code_t *)codebuf->codestart, po->code);
    if (finished && in_place != NULL && in_place->rs == rs &&
        !in_place->used) {
        /* the inline context's code goes on in its site's room, and the
           extent the replay wrote in goes back unused */
        in_place->used = true;
        psyco_code_close((code_t *)codebuf->codestart);
        psyco_code_open_room(in_place->room_piece, in_place->room,
                             in_place->room_end, &po->codelimit);
        codebuf->codestart = in_place->at;
    }
    po->code = (code_t *)codebuf->codestart;
    INIT_CODE_EMISSION(po->code);
}

struct le_log_entry_s {
    struct le_log_entry_s *next;
#if ALL_CHECKS
    size_t size;
    unsigned long witness;
#endif
    long value[]; /* 'size' bytes */
};

DEFINEFN void
#if ALL_CHECKS
psyco_log_read(PsycoObject *po, void *var, size_t size, unsigned long witness)
#else
psyco_log_read(PsycoObject *po, void *var, size_t size)
#endif
{
    CodeBufferObject *b = po->respawn_proxy;
    struct le_log_entry_s *e;
    if (b == NULL)
        return;
    if (is_respawning(po)) {
        b = b->snapshot.fz_respawned_from; /* the block being replayed */
        if (po->log_next == NULL || po->log_serial != b->serial) {
            po->log_serial = b->serial;
            po->log_next = &b->log;
        }
        e = *po->log_next;
        if (e == NULL) {
            extra_assert(!"a replay reads more than its block logged");
            return;
        }
#if ALL_CHECKS
        psyco_assert(e->size == size);
        if (e->witness != 0 && e->witness == witness &&
            memcmp(e->value, var, size) != 0)
            Py_FatalError(
                "psyco: a replay read differs from its log, with "
                "what it reads unchanged");
#endif
        memcpy(var, e->value, size);
        po->log_next = &e->next;
        return;
    }
    if (po->log_next == NULL || po->log_serial != b->serial) {
        po->log_serial = b->serial;
        po->log_next = &b->log;
        while (*po->log_next != NULL) po->log_next = &(*po->log_next)->next;
    }
    /* in the block's piece: the log lives as long as the block, which may
       outlive the code compiled now */
    e = b->piece != NULL ? le_piece_alloc_in(b->piece, sizeof(*e) + size)
                         : le_piece_alloc(sizeof(*e) + size);
    e->next = NULL;
#if ALL_CHECKS
    e->size = size;
    e->witness = witness;
#endif
    memcpy(e->value, var, size);
    *po->log_next = e;
    po->log_next = &e->next;
}

/* Stubs (idispatcher.h): records on the heap (le_piece_alloc), code at
   the end of the extent the code jumping to it is written in
   (codemanager.c:psyco_code_stub), or, with no room there or no extent
   open (a replay), in memory taken for it alone. Both belong to the
   piece whose code was being compiled and are freed with it. The stub
   compiles a new piece of the same code object, from that piece
   (le_piece_begin), whose code its jump is then patched to; a
   promotion's stub makes its own (do_promotion). A respawn's record is
   after its stub instead (pooled_respawn_t, below). */

typedef struct rt_promotion_s rt_promotion_t;
static code_t *
do_promotion(rt_promotion_t *fs, long key);
typedef struct {
    /* the frame base offset where po jumps to the stub, first, where the
       stub trampoline reads it */
    long base_at;
    le_piece_t *piece;
    code_t *(*fn)(void *closure, long value);
    /* the closure follows, 8-aligned */
} stub_record_t;

/* The record word of the stub trampoline's call to the compiler now
   running (x64/iprocessor.c:write_stub_trampoline), above its frame base
   in the thread's current_frame (le_compiler_t.stub_frame_word): the
   compile puts its frame's record there once it has the frame's state
   (le_stub_frame_made), and it is freed when the compile ends. A respawn
   replays its frame's compile up to the stub first, with no record: a
   walk meanwhile (Python run by a collection or a free inside the
   replay) passes over the frame (frames.c:walk_compiled_at). */

static le_call_record_t **
stub_frame_begin(void)
{
    le_compiler_t *c = le_compiler();
    le_call_record_t **was = c->stub_frame_word;
    c->stub_frame_word =
        (le_call_record_t **)(le_thread_state_get()->current_frame +
                              sizeof(long));
    return was;
}

static void
stub_frame_end(le_call_record_t **was)
{
    le_compiler_t *c = le_compiler();
    le_call_record_t *r = *c->stub_frame_word;
    if (r != NULL) {
        *c->stub_frame_word = NULL;
        le_record_thaws_forget();
        psyco_stub_record_free(r);
    }
    c->stub_frame_word = was;
}

static void
handing_off(PsycoObject *po);

DEFINEFN void
le_stub_frame_made(PsycoObject *po)
{
    le_call_record_t **word = le_compiler()->stub_frame_word;
    if (word != NULL && *word == NULL)
        *word = psyco_stub_record(po);
    if (le_compiler()->handoff_compile)
        handing_off(po);
}

/* 'value' is RSI as the stub left it: a promotion's run-time value (the
   stub copies it there). Respawn and pause functions take only the closure;
   under SysV the extra argument is harmless. A stub standing in for its
   jump as a touch stub (codemanager.h) only patches it back. */
/* a compile from a body's code may need its stack bigger: the
   trampoline's words on the thread's stack are, from current_frame, the
   frame base, the record, a padding word and the stack pointer to go
   back to (iprocessor.c:write_stub_trampoline) */
static code_t *
stub_fit(code_t *result)
{
    char **cf = (char **)le_thread_state_get()->current_frame;
    le_gen_stack_fit(&cf[0], &cf[3], NULL);
    return result;
}

static code_t *
stub_enter(void *record, long value);

DEFINEFN code_t *
psyco_stub_enter(void *record, long value)
{
    return stub_fit(stub_enter(record, value));
}

/* the stub's compile, 'fn' called on 'closure'; compiled again, unlisted,
   while a hand-off reached the frame meanwhile (handoff_compile) */
static code_t *
stub_compile(code_t *(*fn)(void *, long), void *closure, long value)
{
    le_compiler_t *cm = le_compiler();
    le_compiling_t c;
    code_t *result;
    PyObject *et = NULL, *ev = NULL, *etb = NULL;
    le_compile_begin(&c, *(char **)le_thread_state_get()->current_frame);
    result = fn(closure, value);
    while (c.handed_off) {
        if (!cm->handoff_compile)
            PyErr_Fetch(&et, &ev, &etb);
        c.handed_off = false;
        cm->handoff_compile = true;
        result = fn(closure, value);
    }
    if (cm->handoff_compile)
        PyErr_Restore(et, ev, etb);
    le_compile_end(&c);
    return result;
}

static code_t *
stub_enter(void *record, long value)
{
    stub_record_t *r = (stub_record_t *)record;
    code_t *result;
    if (r->fn != (void *)do_promotion &&
        (result = le_touch_enter(r->piece, r)) != NULL)
        return result;
    {
        le_call_record_t **was = stub_frame_begin();
        LE_STUB_ENTER(r->piece, r);
        LE_PIECE_ENTER(r->piece == NULL || r->fn == (void *)do_promotion
                           ? r->piece
                           : le_piece_begin(r->piece->x, r->piece));
        result =
            stub_compile((code_t * (*)(void *, long)) r->fn, r + 1, value);
        LE_PIECE_LEAVE();
        LE_STUB_LEAVE();
        stub_frame_end(was);
    }
    return result;
}

DEFINEFN void
psyco_stub_set_release(void *closure, void (*fn)(void *))
{
    le_piece_t *o = (((stub_record_t *)closure) - 1)->piece;
    if (o == NULL)
        return; /* kept for good */
    if (le_grow(&o->releases, &o->releasescap, o->nreleases + 1, 4,
                sizeof *o->releases) < 0)
        OUT_OF_MEMORY();
    o->releases[o->nreleases].fn = fn;
    o->releases[o->nreleases].closure = closure;
    o->nreleases++;
}

DEFINEFN void
psyco_piece_release_records(le_piece_t *o)
{
    int i;
    for (i = 0; i < o->nreleases; i++)
        o->releases[i].fn(o->releases[i].closure);
    PyMem_Free(o->releases);
    o->releases = NULL;
    o->nreleases = o->releasescap = 0;
}

static void *
write_stub(PsycoObject *po, void *fn, size_t size, code_t **at)
{
    stub_record_t *r = le_piece_alloc(sizeof(stub_record_t) + size);
    r->base_at = LE_STUB_BASE_AT(po);
    r->piece = le_compiler()->piece;
    r->fn = (code_t * (*)(void *, long)) fn;
    *at = psyco_write_stub(*at, r);
    return r + 1;
}

DEFINEFN void *
psyco_new_stub_at(PsycoObject *po, void *fn, size_t size, code_t **at)
{
    return write_stub(po, fn, size, at);
}

/* room for a stub of 'n' bytes jumped to from po's code */
#if ALL_CHECKS
DEFINEVAR long le_stat_stubs_apart = 0;
#endif
static code_t *
stub_room(PsycoObject *po, size_t n)
{
    code_t *at = psyco_code_stub(po->code, &po->codelimit, n);
    if (at == NULL) {
        LE_STAT(le_stat_stubs_apart++);
        at = psyco_code_take(n);
    }
    return at;
}

/* the piece whose constants are made while none is current */
static le_piece_t consts_for_good;
#define CONSTS_OWNER \
    (le_compiler()->piece != NULL ? le_compiler()->piece : &consts_for_good)

/* Constants that compiled code reads RIP-relative (x64/iencoding.h:MOV_R_I)
   are 8-byte slots packed together in chunks of executable memory of their
   own, so that the data cache lines code reads them from hold only
   constants, not stubs. Chunks grow from CONST_CHUNK_MIN to
   CONST_CHUNK_MAX, belong to the piece whose code was being compiled and
   are freed with it. A shared slot is never changed, so code emitted
   later reuses one that still holds its value: the cache remembers the
   last slot per value, valid while it is in its piece's current chunk. A
   promotion's slot is its own, and the dispatcher rewrites it
   (idispatcher.h:ipromotion_update_entry). */
#define CONST_CHUNK_MIN 64
#define CONST_CHUNK_MAX 512
#define CONST_CACHE_SIZE 256
static struct {
    le_piece_t *piece;
    code_t *slot;
} const_cache[CONST_CACHE_SIZE];

static code_t *
const_slot_new(long value)
{
    le_piece_t *o = CONSTS_OWNER;
    code_t *slot;
    if (o->consts == o->consts_end) {
        size_t size = o->const_chunk == 0                ? CONST_CHUNK_MIN
                      : o->const_chunk < CONST_CHUNK_MAX ? 2 * o->const_chunk
                                                         : CONST_CHUNK_MAX;
        code_t *chunk = psyco_code_take(size);
        o->const_chunk = size;
        /* 8-aligned, so that no slot crosses a cache line */
        o->consts = (code_t *)(((uintptr_t)chunk + 7) & ~(uintptr_t)7);
        o->consts_end = (code_t *)((uintptr_t)(chunk + size) & ~(uintptr_t)7);
        LE_RELOC_SLOT_END(&o->consts);
        LE_RELOC_SLOT_END(&o->consts_end);
    }
    slot = o->consts;
    o->consts = slot + sizeof(long);
    *(long *)slot = value;
    return slot;
}

/* whether a slot for code at 'at' can be taken */
static bool
const_slot_allowed(code_t *at)
{
    return psyco_in_code_regions(at); /* else written aside */
}

DEFINEFN code_t *
psyco_const_slot(code_t *at, long value)
{
    le_piece_t *o = CONSTS_OWNER;
    unsigned long h = (unsigned long)value * 0x9E3779B97F4A7C15UL;
    int i = (int)(h >> 56) & (CONST_CACHE_SIZE - 1);
    code_t *slot = const_cache[i].slot;
    if (!const_slot_allowed(at))
        return NULL;
    if (const_cache[i].piece != o || slot < o->consts_end - o->const_chunk ||
        slot >= o->consts || *(long *)slot != value) {
        slot = const_slot_new(value);
        LE_RELOC_SLOT(slot); /* it may be the address of code */
        const_cache[i].piece = o;
        const_cache[i].slot = slot;
    }
    return LE_RIP_NEAR(at, slot) ? slot : NULL;
}

DEFINEFN void
psyco_const_forget(le_piece_t *o)
{
    int i;
    for (i = 0; i < CONST_CACHE_SIZE; i++)
        if (const_cache[i].piece == o)
            const_cache[i].piece = NULL;
}

DEFINEFN code_t *
psyco_promotion_slot(code_t *at)
{
    code_t *slot;
    if (!const_slot_allowed(at))
        return NULL;
    slot = const_slot_new(0);
    return LE_RIP_NEAR(at, slot) ? slot : NULL;
}

DEFINEFN void *
psyco_new_stub(PsycoObject *po, void *fn, size_t size, code_t **stub)
{
    code_t *end;
    *stub = end = stub_room(po, STUB_SIZE_MAX);
    return write_stub(po, fn, size, &end);
}

/* A respawn's record, unaligned, after its stub. Of a respawn_t it keeps
   what can't be found again: the jump to repoint, as an offset from the
   record, the count, the piece, and the base as its index in the piece's
   blocks; the function is do_respawn. A respawn whose fields don't fit,
   or made while no piece is current, has a heap record
   (psyco_new_stub). */
typedef struct {
    int32_t base_at; /* as a stub_record_t's */
    int32_t jmp;     /* write_jmp - record */
    uint32_t from;   /* respawn_from == piece->bufs[from] */
    uint16_t cnt;    /* respawn_cnt */
    le_piece_t *piece;
#if ALL_CHECKS
    struct respawn_check_s *check;
#endif
} __attribute__((packed)) pooled_respawn_t;

/* the index of 'b' in the piece's blocks, or -1. A respawn's base is
   nearly always the block made last, or the one the last search found. */
static long
piece_buf_index(le_piece_t *o, CodeBufferObject *b)
{
    static le_piece_t *last_o = NULL;
    static int last_i = 0;
    int i;
    if (last_o == o && last_i < o->nbufs && o->bufs[last_i] == b)
        return last_i;
    for (i = o->nbufs; i--;)
        if (o->bufs[i] == b) {
            last_o = o;
            last_i = i;
            return i;
        }
    return -1;
}

static code_t *
respawn_enter(code_t *record);

DEFINEFN code_t *
psyco_respawn_enter(code_t *record)
{
    return stub_fit(respawn_enter(record));
}

static code_t *
respawn_enter(code_t *record)
{
    pooled_respawn_t r;
    le_piece_t *o;
    respawn_t rs;
    code_t *result;
    memcpy(&r, record, sizeof(r));
    o = r.piece;
    if ((result = le_touch_enter(o, record)) != NULL)
        return result;
    rs.write_jmp = record + r.jmp;
    rs.respawn_cnt = r.cnt;
    rs.respawn_from = o->bufs[r.from];
#if ALL_CHECKS
    rs.check = *r.check;
#endif
    {
        le_call_record_t **was = stub_frame_begin();
        LE_STUB_ENTER(o, record);
        LE_PIECE_ENTER(le_piece_begin(o->x, o));
        result = stub_compile((code_t * (*)(void *, long)) do_respawn, &rs, 0);
        LE_PIECE_LEAVE();
        LE_STUB_LEAVE();
        stub_frame_end(was);
    }
    return result;
}

/* a respawn's stub and record, if its fields fit: the
   record, and the stub in '*stub' */
static code_t *
new_pooled_respawn(PsycoObject *po, code_t **stub)
{
    le_piece_t *o = le_compiler()->piece;
    pooled_respawn_t r;
    code_t *record;
    long from;
    if (o == NULL || po->respawn_cnt < 0 || po->respawn_cnt > 0xFFFF)
        return NULL;
    from = piece_buf_index(o, po->respawn_proxy);
    if (from < 0)
        return NULL;
    *stub = stub_room(po, RESPAWN_STUB_SIZE + sizeof(pooled_respawn_t));
    record = psyco_write_respawn_stub(*stub);
    memset(&r, 0, sizeof(r));
    r.base_at = (int32_t)LE_STUB_BASE_AT(po);
    r.from = (uint32_t)from;
    r.cnt = (uint16_t)po->respawn_cnt;
    r.piece = o;
    memcpy(record, &r, sizeof(r));
    return record;
}

DEFINEFN
void *
psyco_prepare_respawn_ex(PsycoObject *po, condition_code_t jmpcondition,
                         void *fn, size_t extrasize)
{
    /* ignore calls to psyco_prepare_respawn() while currently respawning */
    if (!is_respawning(po)) {
        char *closure;
        respawn_t *rs;
        code_t *stub, *record = NULL;
        void *write_jmp;

        extra_assert((int)jmpcondition < CC_TOTAL ||
                     jmpcondition == CC_ALWAYS_TRUE);
        extra_assert(po->respawn_proxy != NULL);

        if (fn == &do_respawn && extrasize == 0)
            record = new_pooled_respawn(po, &stub);
        /* the record keeps the jump's place as an offset from itself, so a
           record too far away stays unused */
        if (record != NULL && (!FITS_IN_32BITS(po->code - record) ||
                               !FITS_IN_32BITS(po->code + 64 - record)))
            record = NULL;
        if (record != NULL) {
            int32_t jmp;
#if ALL_CHECKS
            struct respawn_check_s *c = le_piece_alloc(sizeof(*c));
            respawn_check_fill(c, po, true);
            memcpy(record + offsetof(pooled_respawn_t, check), &c, sizeof(c));
#endif
            psyco_resolved_cc(po, INVERT_CC(jmpcondition));
            write_jmp = conditional_jump_to(po, stub, jmpcondition);
            psyco_assert(FITS_IN_32BITS((code_t *)write_jmp - record));
            jmp = (int32_t)((code_t *)write_jmp - record);
            memcpy(record + offsetof(pooled_respawn_t, jmp), &jmp,
                   sizeof(jmp));
            le_reloc_note(record + offsetof(pooled_respawn_t, jmp),
                          LE_RELOC_DATA,
                          -(int)offsetof(pooled_respawn_t, jmp));
            return record;
        }

        /* the stub calls 'fn' with the closure, followed by a respawn_t */
        closure = (char *)psyco_new_stub(po, fn, extrasize + sizeof(respawn_t),
                                         &stub);
        rs = (respawn_t *)(closure + extrasize);
        /* fill in the respawn_t structure */
        rs->respawn_cnt = po->respawn_cnt;
        rs->respawn_from = po->respawn_proxy;
#if ALL_CHECKS
        respawn_check_fill(&rs->check, po, true);
#endif

        /* write the jump to the stub */
        psyco_resolved_cc(po,
                          INVERT_CC(jmpcondition)); /* no jump => cond false */
        rs->write_jmp = conditional_jump_to(po, stub, jmpcondition);
        LE_RELOC_SLOT_END(&rs->write_jmp);
        return closure;
    }
    else {
        /* respawning: come back at the
           beginning of the trash memory for
           the next instructions. The replay takes the no-jump path, as the
           first compile did, so a condition held in the flags is resolved the
           same way */
        psyco_resolved_cc(po, INVERT_CC(jmpcondition));
        le_reloc_forget(0, (code_t *)po->respawn_proxy->codestart, po->code);
        po->code = (code_t *)po->respawn_proxy->codestart;
        INIT_CODE_EMISSION(po->code);
        return NULL;
    }
}

DEFINEFN
bool
psyco_prepare_respawn(PsycoObject *po, condition_code_t jmpcondition)
{
    if (detect_respawn(po)) {
        /* the branch taken: the condition held. A value still held in the
           flags can't be read from them, since the stub's call clobbered them
           on the first run */
        psyco_resolved_cc(po, jmpcondition);
        return true;
    }
    psyco_prepare_respawn_ex(po, jmpcondition, &do_respawn, 0);
    return false;
}

DEFINEFN void
psyco_respawn_jump(PsycoObject *po)
{
    psyco_prepare_respawn_ex(po, CC_ALWAYS_TRUE, &do_respawn, 0);
    /* a byte after the jump keeps its end inside the block, where moving
       the block finds it */
    BEGIN_CODE
    *code++ = 0xCC; /* INT 3 */
    END_CODE
}

/* the code compiled from here hands the frame to ceval at the next
   instruction of this level or one out from it */
static void
handing_off(PsycoObject *po)
{
    po->pr.handing_off = po->pr.inline_depth + 1;
    /* the event may have been a __class__ assignment: what is left of
       the instruction reads the classes again (Psyco_TypesStale), and
       its end forgets them */
    po->pr.class_unchecked = 1;
}

/* the flags of a replay to a call (LE_RESPAWN_*) taken up: the respawn
   value without them */
static long
replay_flags_take(PsycoObject *po, long k)
{
    if (k < 0)
        return k;
    if (k & LE_RESPAWN_HANDOFF)
        handing_off(po);
    return k & ~LE_RESPAWN_HANDOFF;
}

DEFINEFN int
psyco_respawn_context(PsycoObject *po)
{
    return (int)replay_flags_take(po, po->respawn_value);
}

DEFINEFN void
psyco_handoff_point(PsycoObject *po, le_call_record_t *r)
{
    /* the replay reached the call: a hand-off's, a switch's or both */
    if (detect_respawn_ex(po)) {
        respawn_detected(po, true);
        replay_flags_take(po, po->respawn_value);
        return;
    }
    if (r == NULL || is_respawning(po) || r->count == 0)
        return;
    r->cont_from = po->respawn_proxy;
    r->cont_cnt = po->respawn_cnt;
#if ALL_CHECKS
    {
        struct respawn_check_s *c = le_piece_alloc(sizeof(*c));
        respawn_check_fill(c, po, true);
        r->cont_check = c;
    }
#endif
}

static code_t *
site_version_compile(le_return_site_t *site, long value, le_piece_t **piece,
                     struct le_in_place_s *in_place);

DEFINEFN code_t *
psyco_replay_compile(le_call_record_t *r, long k, long flags)
{
    struct le_replay_s *v;
    le_piece_t *piece;
    code_t *code;
    for (v = r->cont_code; v != NULL; v = v->next)
        if (v->k == (k | flags))
            return v->code;
    if (r->site) {
        /* a version of the code after a call to compiled code */
        le_piece_t *made;
        piece = LE_RETURN_SITE_OF(r)->piece;
        code =
            site_version_compile(LE_RETURN_SITE_OF(r), k | flags, &made, NULL);
    }
    else {
        respawn_t rs;
        piece = le_piece_of((CodeBufferObject *)r->cont_from);
        rs.write_jmp = NULL;
        rs.respawn_cnt = r->cont_cnt;
        rs.respawn_from = (CodeBufferObject *)r->cont_from;
#if ALL_CHECKS
        rs.check = *(struct respawn_check_s *)r->cont_check;
#endif
        LE_PIECE_ENTER(le_piece_begin(piece->x, piece));
        code = respawn_guarded(&rs, flags);
        LE_PIECE_LEAVE();
    }
    v = le_piece_alloc_in(piece, sizeof *v);
    v->k = k | flags;
    v->code = code;
    v->next = r->cont_code;
    r->cont_code = v;
    return code;
}

/*****************************************************************/
/***   Return sites (returns.h)                                ***/

DEFINEFN void
psyco_return_site_init(PsycoObject *po, le_return_site_t *site,
                       le_returns_t *returns, code_t *ret, code_t *zero,
                       int inline_context)
{
    site->callee = returns;
    site->piece = le_compiler()->piece;
    site->respawn_from = po->respawn_proxy;
    site->respawn_cnt = po->respawn_cnt;
    /* a hand-off can go on after the call by a replay to it, as after a C
       call (psyco_handoff_point) */
    {
        le_call_record_t *r = (le_call_record_t *)(site + 1);
        r->cont_from = site->respawn_from;
        r->cont_cnt = site->respawn_cnt;
    }
    site->versions = inline_context >= 0 ? 1 : 0;
    site->tier = po->pr.tier;
    site->entries = 0;
    site->inline_context = inline_context;
    site->room = site->room_end = NULL;
    site->room_piece = NULL;
    site->ret = ret;
    LE_RELOC_SLOT(&site->ret);
    site->zero = zero;
    LE_RELOC_SLOT(&site->zero);
    site->merged = NULL;
    site->merged_piece = NULL;
#if ALL_CHECKS
    site->check = le_piece_alloc(sizeof(struct respawn_check_s));
    respawn_check_fill(site->check, po, true);
#endif
    le_return_site_write(site);
}

/* the callee's object context, or -1 if it has none */
static int
returns_object_at(le_returns_t *t)
{
    int k;
    for (k = 0; k < t->count; k++)
        if (t->shapes[k] == NULL)
            return k;
    return -1;
}

#define SITE_PIECE_ENTER(site)           \
    LE_PIECE_ENTER((site)->piece == NULL \
                       ? NULL            \
                       : le_piece_begin((site)->piece->x, (site)->piece))

/* the version for 'value' at 'site', compiled in a piece of its own,
   which goes in '*piece'; into the site's room if 'in_place' */
static code_t *
site_version_compile(le_return_site_t *site, long value, le_piece_t **piece,
                     struct le_in_place_s *in_place)
{
    respawn_t rs;
    code_t *r;
    struct le_in_place_s *was = le_compiler()->in_place;
    rs.write_jmp = NULL;
    rs.respawn_cnt = site->respawn_cnt;
    rs.respawn_from = site->respawn_from;
#if ALL_CHECKS
    rs.check = *site->check;
#endif
    if (in_place != NULL) {
        /* the code goes in the room's piece, which holds its bytes */
        bool open = le_piece_reopen(in_place->room_piece);
        in_place->rs = &rs;
        le_compiler()->in_place = in_place;
        {
            LE_PIECE_ENTER(in_place->room_piece);
            *piece = in_place->room_piece;
            r = respawn_guarded(&rs, value);
            LE_PIECE_LEAVE();
        }
        le_piece_reclose(in_place->room_piece, open);
    }
    else {
        SITE_PIECE_ENTER(site);
        *piece = le_compiler()->piece;
        r = respawn_guarded(&rs, value);
        LE_PIECE_LEAVE();
    }
    le_compiler()->in_place = was;
    return r;
}

/* the entry of the chain for context 'k', or -1 */
static int
site_entry(le_return_site_t *site, long k)
{
    int i;
    for (i = 0; i < site->entries; i++)
        if (site->context[i] == k)
            return i;
    return -1;
}

/* a new entry for context 'k' going to 'target' */
static int
site_append(le_return_site_t *site, long k, code_t *target)
{
    int i = site->entries++;
    psyco_assert(i < LE_SITE_ENTRIES);
    site->context[i] = (int)k;
    le_return_site_entry(site, i, k, target);
    return i;
}

/* the version for context 'k' at its entry 'i' (-1 for a new one), which a
   touch stub stands in for (codemanager.h) as the stub's jump; a
   version compiled again after it was freed unused counts once */
static code_t *
site_version(le_return_site_t *site, int i, long k)
{
    le_piece_t *piece = NULL;
    bool again;
    code_t *r;
    if (i < 0)
        i = site_append(site, k, le_return_site_stub(site));
    again = le_touch_known(site->piece, &site->context[i]);
    r = site_version_compile(site, k, &piece, NULL);
    le_touch_add_jump(site->piece, &site->context[i],
                      le_return_site_jump(site, i), le_return_site_stub(site),
                      piece);
    le_return_site_point(site, i, r);
    if (!again && k != LE_RETURN_ERROR && k != LE_GEN_THROW_IN &&
        k != LE_GEN_AWAIT_PAUSE)
        site->versions++;
    return r;
}

/* the code for context 'k', the first returned to 'site' but an
   error, compiled into the site's room, after the call; or, if a try
   abandoned for memory used the room, out of line */
static code_t *
site_inline(le_return_site_t *site, long k)
{
    struct le_in_place_s ip;
    le_piece_t *piece = NULL;
    code_t *r;
    ip.at = site->zero + LE_SITE_ENTRY;
    ip.room = site->room;
    ip.room_end = site->room_end;
    ip.room_piece = site->room_piece;
    ip.used = false;
    psyco_assert(site->room <= ip.at);
    /* a return meanwhile, while the compile lets the GIL go, compiles its
       code out of line */
    site->room = site->room_end = NULL;
    r = site_version_compile(site, k, &piece, &ip);
    if (!ip.used)
        psyco_code_room_give_back(ip.room_piece, ip.room, ip.room_end);
    site->versions++;
    if (r != ip.at) {
        site_append(site, k, r);
        return r;
    }
    le_return_site_inline(site, k);
    site->inline_context = (int)k;
    site->zero = r;
    return r;
}

static code_t *
site_enter(le_return_site_t *site, long k, long *saved);

/* as stub_fit, the return-site glue's words from current_frame being the
   frame base, the return address, the saved XMM registers, the C stack
   word and the stack pointer to go back to; the caller's copy of the
   frame base is above the saved parts (iprocessor.c:
   write_return_site_glue) */
DEFINEFN code_t *
le_return_site_enter(le_return_site_t *site, long k, long *saved)
{
    char **cf = (char **)le_thread_state_get()->current_frame;
    long value = saved[LE_RETURN_PARTS];
    le_compiling_t c;
    code_t *r;
    le_compile_begin(&c, cf[0]);
    /* a paused body handed off where ceval can't go on from its yield
       (Python/frames.c:gen_hand_off), resumed: the code after it as a
       replay compiles it, for nothing else */
    if (k & LE_RESPAWN_HANDOFF) {
        PyObject *et, *ev, *etb;
        PyErr_Fetch(&et, &ev, &etb);
        r = psyco_replay_compile((le_call_record_t *)(site + 1),
                                 k & ~LE_RESPAWN_HANDOFF, LE_RESPAWN_HANDOFF);
        PyErr_Restore(et, ev, etb);
        c.handed_off = false;
    }
    else
        r = site_enter(site, k, saved);
    /* a hand-off reached the frame while its code compiled: the code
       compiled for it instead, for the value as site_enter left it, an
       object where it made one */
    if (c.handed_off) {
        PyObject *et, *ev, *etb;
        PyErr_Fetch(&et, &ev, &etb);
        do {
            c.handed_off = false;
            r = psyco_replay_compile(
                (le_call_record_t *)(site + 1),
                saved[LE_RETURN_PARTS] != value ? LE_RETURN_MERGED : k,
                LE_RESPAWN_HANDOFF);
        } while (c.handed_off);
        PyErr_Restore(et, ev, etb);
    }
    le_compile_end(&c);
    cf = (char **)le_thread_state_get()->current_frame;
    le_gen_stack_fit(&cf[0], &cf[2 + LE_XMM_SAVE_WORDS + 1],
                     (char **)&saved[2 + LE_RETURN_PARTS]);
    return r;
}

static code_t *
site_enter(le_return_site_t *site, long k, long *saved)
{
    le_returns_t *t = site->callee;
    int i = site_entry(site, k);
    code_t *r;
    PyObject *o;
    long slots[LE_RETURN_SLOTS];
    psyco_assert(k >= 0 && k != site->inline_context &&
                 (k == LE_RETURN_ERROR || k == LE_GEN_THROW_IN ||
                  k == LE_GEN_AWAIT_PAUSE || k < t->count));
    if (i >= 0 && (r = le_touch_enter(site->piece, &site->context[i])) != NULL)
        return r;
    if (k != LE_RETURN_ERROR && k != LE_GEN_THROW_IN &&
        k != LE_GEN_AWAIT_PAUSE && i < 0 && site->room != NULL)
        return site_inline(site, k);
    /* the exception paths and an await's pause, never merged: a resume's
       throw-in is only ever a yield's (generators.h) */
    if (k == LE_RETURN_ERROR || k == LE_GEN_THROW_IN ||
        k == LE_GEN_AWAIT_PAUSE || i >= 0 ||
        site->versions < le_tiers[site->tier].return_versions ||
        le_return_shape_shares(t->shapes[k]))
        return site_version(site, i, k);
    /* the general context: the version compiled for an object, which is
       the inline context's if that is the object, but for a generator's,
       whose end and yields each have their own (returns.h) */
    if (site->merged == NULL) {
        if (site->inline_context >= 0 && t->ends == 0 &&
            returns_object_at(t) == site->inline_context) {
            site->merged = site->zero;
            site->merged_piece = site->piece;
        }
        else
            site->merged = site_version_compile(site, LE_RETURN_MERGED,
                                                &site->merged_piece, NULL);
        LE_RELOC_SLOT(&site->merged);
    }
    if (t->shapes[k] == NULL) {
        site_append(site, k, site->merged);
        return site->merged;
    }
    /* a shape's value made an object each time */
    le_return_slots_kept(saved, slots);
    o = le_return_box(t->shapes[k], slots);
    if (o == NULL)
        return site_enter(site, LE_RETURN_ERROR, saved);
    saved[LE_RETURN_PARTS] = (long)o;
    return site->merged;
}

DEFINEFN
code_t *
psyco_do_respawn(void *arg, int extrasize)
{
    respawn_t *rs = (respawn_t *)(((char *)arg) + extrasize);
    return do_respawn(rs, 0);
}

DEFINEFN
code_t *
psyco_dont_respawn(void *arg, int extrasize)
{
    respawn_t *rs = (respawn_t *)(((char *)arg) + extrasize);
    return resume_after_cond_jump(rs->write_jmp);
}

DEFINEFN
code_t *
psyco_respawn_jump_end(void *arg, int extrasize)
{
    respawn_t *rs = (respawn_t *)(((char *)arg) + extrasize);
    return (code_t *)rs->write_jmp;
}

DEFINEFN
int(runtime_NON_NULL_f)(PsycoObject *po, vinfo_t *vi)
{
    condition_code_t cc = integer_NON_NULL(po, vi);
    return cc == CC_ERROR ? -1 : runtime_condition_f(po, cc);
}

DEFINEFN
int(runtime_NON_NULL_t)(PsycoObject *po, vinfo_t *vi)
{
    condition_code_t cc = integer_NON_NULL(po, vi);
    return cc == CC_ERROR ? -1 : runtime_condition_t(po, cc);
}

DEFINEFN
void
PsycoObject_EmergencyCodeRoom(PsycoObject *po)
{
    if (!is_respawning(po)) {
        /* non-respawning case: start a new buffer, and code a JMP at
           the end of the current buffer. Note that it is exceptional
           to reach this point. Normally, pycompiler.c regularly checks
           that we are not reaching the end of the buffer, and if so,
           pauses compilation. */
        psyco_block_code_count(po);
        psyco_code_continue(&po->code, &po->codelimit);
        po->block_mark = po->code;
    }
    else {
        /* respawning case: trash everything written so far */
        le_reloc_forget(0, (code_t *)po->respawn_proxy->codestart, po->code);
        po->code = (code_t *)po->respawn_proxy->codestart;
        INIT_CODE_EMISSION(po->code);
    }
}

/*****************************************************************/

/* forward */
/* passes "aa belongs to a run-time value" into the next
   compatible_array() call */
static bool compatible_rt_parent = false;

/* At a merge point, a known field of
   a run-time value (its type, mostly) that the snapshot lacks is dropped if
   nothing since the last merge point relied on it (sk->used, stamped by
   sk_mark_used, against po->mp_serial), instead of starting a new block:
   the block was compiled without the fact and loads or promotes it itself
   if it needs it. A match that drops is taken only if no block matches
   without dropping. Not a virtual value's fields, which are its contents.
   Never in the compare that a promotion's continuation makes at its own
   instruction (le_compiler()->keep_facts, cleared in vcompiler.c once
   that compare is over): the state there is the state before the
   promotion plus the promoted fact, and dropping it would jump back into
   the block that promoted, which promotes again, hits its own cache and
   jumps back, forever, without running an instruction. The same holds for a
   value a megamorphic site has just flagged (RunTime_Megamorphic), even
   deep inside a virtual value, where a field 'b' lacks is otherwise
   dropped (compatible_array). Every other compare
   comes after an instruction was compiled, so a chain of jumps between
   blocks without progress can only enter blocks that know more and
   more. */

#if ALL_CHECKS
DEFINEVAR long psyco_stat_fact_drops = 0;
DEFINEVAR long psyco_stat_layout_promotions = 0;
#endif
static bool compatible_drop_unused = false;
/* the state and merge point psyco_compatible compares */
static PsycoObject *compatible_po;
static mergepoint_t *compatible_mp;
static unsigned long compatible_serial;
static int compatible_drops;

/* a compile was abandoned (codemanager.h, compile guards) */
DEFINEFN void
psyco_compile_abandoned(void)
{
    if (record_internal_in)
        record_internal_leave();
    compatible_rt_parent = false;
    compatible_drop_unused = le_compiler()->keep_facts = false;
}

/* Facts at a merge point (vcompiler.h, PsycoObject.facts): a block
   compiled with facts is entered only by a state that has them all about
   the values paired with the block's as the compare walks them; one
   compiled with fewer accepts more states. The block's facts, read from
   its snapshot, and the live values paired with theirs */
static fz_facts_t compatible_facts;
static vinfo_t *compatible_facts_found[LE_FACTS][2];

PSY_INLINE void
compatible_fact_pair(long pos, vinfo_t *a)
{
    int j;
    for (j = 0; j < compatible_facts.n; j++) {
        if (compatible_facts.f[j].lo == pos)
            compatible_facts_found[j][0] = a;
        if (compatible_facts.f[j].kind == LE_FACT_LT &&
            compatible_facts.f[j].hi == pos)
            compatible_facts_found[j][1] = a;
    }
}

static bool
compatible_facts_hold(void)
{
    int j;
    for (j = 0; j < compatible_facts.n; j++) {
        vinfo_t *lo = compatible_facts_found[j][0];
        vinfo_t *hi = compatible_facts_found[j][1];
        int kind = compatible_facts.f[j].kind;
        if (lo == NULL || (kind == LE_FACT_LT && hi == NULL) ||
            compatible_po == NULL ||
            !psyco_fact_known(compatible_po, kind, lo, hi,
                              compatible_facts.f[j].bound))
            return false;
    }
    return true;
}

/* a live run-time value the state knows is non-negative, by its sign or
   a fact */
static bool
compatible_nonneg(vinfo_t *a)
{
    return (a->source & RunTime_NonNeg) != 0 ||
           (compatible_po != NULL &&
            psyco_fact_known(compatible_po, LE_FACT_NONNEG, a, NULL, 0));
}

static bool
compatible_unused_fact(vinfo_t *a, bool rt_parent)
{
    source_known_t *sk;
    if (!compatible_drop_unused || !rt_parent || !is_compiletime(a->source))
        return false;
    sk = CompileTime_Get(a->source);
    return (sk->refcount1_flags & SkFlagFixed) == 0 ||
           sk->used < compatible_serial;
}

static bool
compatible_array(vinfo_array_t *aa, int count, vinfo_array_t **result,
                 vinfo_array_t *reference, int recdepth, bool vint);

/* approximative match: 'a' may be un-promoted from compile-time to run-time */
static void
compatible_diff(vinfo_array_t **result, vinfo_t *a)
{
    int i, ocount = (*result)->count;
    /* do not add several time the same value to the array */
    for (i = 0; i < ocount; i++)
        if ((*result)->items[i] == a)
            return;
    *result = array_grow1(*result, ocount + 1);
    (*result)->items[ocount] = a;
}

/* Once the merge point has reached its cap, a compact block in 'a' where
   'b' has a real object joins it, made real by psyco_unfix
   (Objects/pobject.c:compact_real): only a change of form, its id the
   same, so a local that is a block on one path and a real object on
   another shares one version, and the compact path pays one allocation
   where the forms meet. 'b's parts are compared with the
   parts the real object will have: its class, where the block's is
   known. Those are made here and kept until the compare ends, as a link
   in 'b' may still be resolved against them (fz_compatible_array). */
static vinfo_array_t *compatible_real_forms = NullArray;

/* whether a block compiled at the merge point has a local that holds 'a'
   as a compact block, or held a compact block anywhere but in a local (a
   generator compiled into the loop keeps one in its frame, which may be
   a local's too): that path has its own version there, which a state
   that differs from it elsewhere doesn't join a real version to replace,
   as a real object reached only now and then (the None ending a list)
   would make the block real on every pass */
static bool
compatible_has_compact_form(vinfo_t *a)
{
    PsycoObject *po = compatible_po;
    int i;
    if (po == NULL || compatible_mp == NULL)
        return false;
    if (compatible_mp->compact_inner)
        return true;
    for (i = 0; i < le_code_nlocals(po->pr.co) && i < 64; i++)
        if (LOC_LOCALS_PLUS[i] == a &&
            (compatible_mp->compact_locals & ((uint64_t)1 << i)))
            return true;
    return false;
}

static bool
compact_joins_real(vinfo_t *a, Source bsource, int bcount,
                   vinfo_array_t **result, int recdepth)
{
    vinfo_t *real, *tp = a->array->items[iOB_TYPE];
    int n;
    /* compact_real gives a new reference, to an object; not where 'b'
       may be NULL, a local that may be unbound, as a dead one is at a
       loop head (mergepoints.c:_bound_pass). Below the merge point's cap
       the block gets its own version, and past it not where the block
       has a compact version here: either way it would be made real on
       every pass to join this one */
    if ((bsource & (RunTime_NoRef | RunTime_NonNeg | RunTime_MaybeNull)) !=
            0 ||
        !mp_capped(LE_TIER(compatible_po), compatible_mp) ||
        compatible_has_compact_form(a))
        return false;
    compatible_diff(result, a);
    if (bcount == 0)
        return true;
    real = vinfo_new(bsource);
    if (tp != NULL && is_compiletime(tp->source)) {
        sk_incref(CompileTime_Get(tp->source));
        real->array = array_new(iOB_TYPE + 1);
        real->array->items[iOB_TYPE] = vinfo_new(tp->source);
    }
    n = compatible_real_forms->count;
    compatible_real_forms = array_grow1(compatible_real_forms, n + 1);
    compatible_real_forms->items[n] = real;
    compatible_rt_parent = true;
    return compatible_array(real->array, bcount, result, real->array,
                            recdepth + 1, false);
}

/* the parts compact_joins_real made let go; false if the compare put one
   of them in its differences, which psyco_unfix can't make run-time */
static bool
real_forms_release(vinfo_array_t *diff)
{
    bool ok = true;
    int i, j;
    for (i = compatible_real_forms->count; i--;) {
        vinfo_t *real = compatible_real_forms->items[i];
        for (j = 0; j < diff->count; j++)
            if (real->array != NullArray &&
                diff->items[j] == real->array->items[iOB_TYPE])
                ok = false;
        vinfo_decref(real, NULL);
    }
    array_release(compatible_real_forms);
    compatible_real_forms = NullArray;
    return ok;
}

/* 'vint_value': 'a' is the value word of a virtual int or bool */
static bool
compatible_vinfo(vinfo_t *a, Source bsource, int bcount,
                 vinfo_array_t **result, vinfo_t *aref, int recdepth,
                 bool vint_value)
{
    /* Check if 'a' matches 'bsource'. */
    long diff;
    /*bool skip_subarray = false;*/

    /* If 'aref!=a' then 'aref' is a vinfo_t* that already passed the test
       against the same 'bsource'. In this case there is an extra test:
       as the two nodes 'a' and 'aref' are not shared in 'aa', but shared
       in 'bb', then they must not be run-time sources, because the
       compiler could have used this fact when compiling from 'bb'
       (typically, this single value was in a single register).  Nor can
       they be mutable virtual-time values, for identity reasons. */
    if (a != aref)
        switch (gettime(bsource)) {
            case RunTime:
                return false;

            case VirtualTime:
                if (SVIRTUAL_MUTABLE(VirtualTime_Get(bsource)))
                    return false;
                break;

            default:;
        }

    /* invariant */
    extra_assert(cmpinternal.tmp_counter <= cmpinternal.vcilink->time);

    if (a == NULL)
        return false; /* NULL not compatible with non-NULL */
    diff = ((long)a->source) ^ ((long)bsource);
    if (diff != 0) {
        if ((diff & TimeMask) != 0) {
            if (PsycoInstance_IsCompact(a) && is_runtime(bsource))
                return compact_joins_real(a, bsource, bcount, result,
                                          recdepth);
            /* a virtual int's value, known here and run-time in 'b': the same
               family, so a partial match like two different constants;
               otherwise counters that are still 0 on some paths start
               a block per combination. Not a fixed value: code after it relies
               on it, and promotion would loop. */
            source_known_t *sk;
            if (is_compiletime(a->source) && is_maybe_null(bsource)) {
                /* an unbound local joins one that may be unbound */
                sk = CompileTime_Get(a->source);
                if (sk->value != 0 ||
                    (sk->refcount1_flags & SkFlagFixed) == 0 ||
                    (bsource & RunTime_NoRef) != 0)
                    return false;
                compatible_diff(result, a);
                return bcount == 0 && a->array == NullArray;
            }
            if (is_compiletime(a->source) && is_megamorphic(bsource)) {
                /* forgotten (psyco_forget_values) or megamorphic in 'b': a
                   constant joins it, un-promoted, as two constants do;
                   otherwise the cap's forgotten form and the constant one
                   would each start a block at the merge points after it. Not a
                   fixed value, nor when 'b' knows more (a promoted type). */
                sk = CompileTime_Get(a->source);
                if ((sk->refcount1_flags & SkFlagFixed) != 0 ||
                    sk->value == 0 || bcount != 0)
                    return false;
                compatible_diff(result, a);
                return true;
            }
            if (!vint_value || !is_compiletime(a->source) ||
                !is_runtime(bsource))
                return false; /* not the same TIME_MASK */
            sk = CompileTime_Get(a->source);
            if ((sk->refcount1_flags & SkFlagFixed) != 0 ||
                (bsource & RunTime_NoRef) == 0 ||
                (sk->value < 0 && (bsource & RunTime_NonNeg) != 0))
                return false;
            compatible_diff(result, a);
            return bcount == 0 && a->array == NullArray;
        }

        switch (gettime(a->source)) {
            case RunTime:
                if ((diff & (RunTime_NoRef | RunTime_NonNeg |
                             RunTime_Megamorphic | RunTime_MaybeNull)) != 0) {
                    /* from 'with ref' to 'without ref' or vice-versa:
                       a source in 'a' with reference cannot pass for
                       a source in 'b' without reference */
                    if ((a->source & RunTime_NoRef) == 0 &&
                        (bsource & RunTime_NoRef) != 0)
                        return false;
                    /* from 'non-negative' to 'possibly negative' or
                       vice-versa: a source in 'a' which may be negative cannot
                       pass for a source in 'b' which cannot */
                    if ((bsource & RunTime_NonNeg) != 0 &&
                        !compatible_nonneg(a))
                        return false;
                    /* one that is joins a block where it may not be
                       only where no block keeps its sign */
                    if ((a->source & RunTime_NonNeg) != 0 &&
                        (bsource & RunTime_NonNeg) == 0)
                        compatible_drops++;
                    /* a source in 'a' which is flagged as megamorphic (or
                       forgotten) should not fall back to a source in 'b' which
                       is not: that code may promote it again */
                    if ((a->source & RunTime_Megamorphic) != 0 &&
                        (bsource & RunTime_Megamorphic) == 0)
                        return false;
                    /* nor one that may be NULL for one that cannot */
                    if ((a->source & RunTime_MaybeNull) != 0 &&
                        (bsource & RunTime_MaybeNull) == 0)
                        return false;
                }
                break;

            case CompileTime:
                if (CompileTime_Get(a->source)->value !=
                    CompileTime_Get(bsource)->value) {
                    if ((CompileTime_Get(bsource)->refcount1_flags &
                         SkFlagFixed) != 0)
                        return false; /* b's value is fixed */
                    if ((CompileTime_Get(a->source)->refcount1_flags &
                         SkFlagFixed) != 0 &&
                        CompileTime_Get(a->source)->value == 0)
                        return false; /* hack: */
                    /* fixed known-to-be-zero values have a special
                       role to play with local variables: undefined
                       variables. These must *never* be un-promoted
                       to run-time, because we will get a NULL
                       pointer and a segfault. Argh. */
                    else
                        compatible_diff(result, a);
                }
                /*else
                  skip_subarray = true;*/
                break;

            default:          /* case VirtualTime */
                return false; /* different virtual sources */
        }
    }
    /*else
      skip_subarray = is_compiletime(bsource);*/

    if (bcount == 0 && a->array == NullArray)
        return true; /* shortcut */

    if (is_compiletime(bsource)) {
        extra_assert(bcount == 0);
        return true;
    }

    compatible_rt_parent = is_runtime(a->source);
    return compatible_array(a->array, bcount, result, aref->array,
                            recdepth + 1, PsycoLong_IsVirtual(a));
}

/* The following function is the composition of fz_uncompress() and
   the above compatible_array(), optimized so that we need not build
   a whole uncompressed copy of the pseudo-code. */

static bool
compatible_array(vinfo_array_t *aa, int count, vinfo_array_t **result,
                 vinfo_array_t *reference, int recdepth, bool vint)
{
    /* In the following comments, 'bb' refers to the implicit intermediate
       array that would be created by fz_uncompress(). */
    /* 'reference' is a either 'aa', or another array of items that already
       passed the test against the same pseudo-code. This lets us check
       shared structures. */

    /* special-case test. See comments below. */
#define CHECK_FOR_NULL(a)                                            \
    if (a != NULL) {                                                 \
        if (le_compiler()->keep_facts && is_megamorphic(a->source))  \
            return false;                                            \
        if (compatible_unused_fact(a, rt_parent))                    \
            compatible_drops++;                                      \
        else {                                                       \
            /* if there is no proved progress, and 'a'               \
               might just have been promoted,                        \
               then we have to let compilation go on */              \
            if (*result == NullArray && is_compiletime(a->source) && \
                ((CompileTime_Get(a->source)->refcount1_flags &      \
                  SkFlagFixed) != 0))                                \
                return false;                                        \
            /* if we are not too deep in the array, then we might as \
               well try compiling with this extra information */     \
            if (recdepth <= 2)                                       \
                return false;                                        \
        }                                                            \
    }

    bool rt_parent = compatible_rt_parent;
    int i;
    /* count = bb->count; */
    extra_assert(count >= 0);
    if (aa->count != count) {
        if (aa->count <
            count) /* array too short; ok only if the extra items */
        {          /*   in 'bb' are all NULL.                     */
            do {
                if (fz_getopc() != FZ_OPC_NULL)
                    return false; /* differs */
            } while (aa->count < --count);
        }
        else /* array too long */
        {
            /* the extra items in 'aa' must all be NULL. This is not strictly
               necessary for a compatibility (the above condition is more
               precise) but I guess that you get better results this way,
               because you have more information for a recompilation.
               XXX This assumption should be tested. */

            /* This potentially allows for unbounded array depth,
               so we disable it after a given depth: all extra items
               are then matched against b == NULL, as below. */
            for (i = aa->count; i > count;) {
                vinfo_t *a = aa->items[--i];
                CHECK_FOR_NULL(a)
            }
        }
    }
    for (i = count; i--;) {
        int opc = fz_getopc();
        vinfo_t *a = aa->items[i];

        /* invariant */
        extra_assert(cmpinternal.tmp_counter <= cmpinternal.vcilink->time);

        if (opc == FZ_OPC_NULL) /* 'b' is NULL */
        {
            /* if b == NULL, any value in 'a' is ok --
               with the exception of a fixed compile-time value, as
               created by a promotion. Without the following test,
               Psyco sometimes emits an infinite loop because the
               PsycoObject after promotion is found to be compatible
               with itself just before promotion. */
            CHECK_FOR_NULL(a)
        }
        else if (opc < 0) /* 'b' is a link to another 'b'. */
        {
            /* We cannot compare right now the 'a' with the corresponding 'b'
               because we do not know it yet. We record the comparison as
               "to be done later" in the linked list. */
            if (a == NULL)
                return false; /* shortcut: cannot match later */
            fz_pushstack(opc, a);
        }
        else /* 'b' is a vinfo_t */
        {
            Source bsource = fz_getarg();

            /* Save the current position (resolving links require backtracking)
             */
            signed char *saved_buf_opc = cmpinternal.buf_opc;
            Source *saved_buf_args = cmpinternal.buf_args;
            int saved_tmp_counter = cmpinternal.tmp_counter;

            /* Compare 'a' and 'bsource'. */
            extra_assert(i < reference->count);
            if (!compatible_vinfo(a, bsource, opc, result, reference->items[i],
                                  recdepth, vint && i == iLONG_VALUE))
                return false;

            /* Only after the above call we know if any link previously pending
               link just resolved into the current 'b'. */
            if (cmpinternal.tmp_counter == cmpinternal.vcilink->time) {
                bool ok = true;
                struct vcilink_s *pending =
                    NULL; /* links that resolve to 'b' */
                struct vcilink_s *p;
                vinfo_t *preva;

                while (1) {
                    /* Move all links with the current time to 'pending' */
                    while (cmpinternal.tmp_counter ==
                           cmpinternal.vcilink->time) {
                        p = cmpinternal.vcilink;
                        cmpinternal.vcilink = p->next;
                        p->next = pending;
                        pending = p;
                    }
                    extra_assert(cmpinternal.tmp_counter <
                                 cmpinternal.vcilink->time);
                    if (!pending)
                        break; /* done */

                    /* Resolve the next link */
                shortcut1:
                    p = pending;
                    pending = p->next;
                    preva = p->v.preva;
                    psyco_llfree_vci(p);

                    /* First check if the same link is found later in the
                       linked list, and ignore it if so (optimization). */
                    for (p = pending; p; p = p->next)
                        if (p->v.preva == preva)
                            goto shortcut1;

                    if (ok && preva != a) {
                        /* the two vinfo_ts shared in 'bb' are not shared in
                           'aa', i.e. two nodes are shared in 'bb' but not in
                           'aa'. We must compare the second node in 'aa' again
                           with the same single node of 'bb'. */
                        /* Backtracking */
#if ALL_CHECKS
                        signed char *buf_opc1 = cmpinternal.buf_opc;
                        Source *buf_args1 = cmpinternal.buf_args;
                        int tmp_counter1 = cmpinternal.tmp_counter;
#endif
                        cmpinternal.tmp_counter = saved_tmp_counter;
                        cmpinternal.buf_args = saved_buf_args;
                        cmpinternal.buf_opc = saved_buf_opc;
                        ok = compatible_vinfo(preva, bsource, opc, result, a,
                                              recdepth,
                                              vint && i == iLONG_VALUE);
#if ALL_CHECKS
                        if (ok) {
                            extra_assert(buf_opc1 == cmpinternal.buf_opc);
                            extra_assert(buf_args1 == cmpinternal.buf_args);
                            extra_assert(tmp_counter1 ==
                                         cmpinternal.tmp_counter);
                        }
#endif
                    }

                    /* go on with the loop even if !ok, to free all items left
                       in [pbegin, pend[. They must be freed now because they
                       are no longer members of the main linked list -- the
                       members of the linked list are freed automatically by
                       fz_compatible_array() */
                }

                if (!ok)
                    return false;
            }

            if (compatible_facts.n > 0)
                compatible_fact_pair(cmpinternal.tmp_counter, a);
            cmpinternal.tmp_counter++;
            extra_assert(cmpinternal.tmp_counter <= cmpinternal.vcilink->time);
        }
    }
    return true;
#undef CHECK_FOR_NULL
}

PSY_INLINE bool
fz_compatible_array(vinfo_array_t *aa, FrozenPsycoObject *fpo,
                    vcompatible_t *result)
{
    bool ok;
    int count;
    fz_load_fpo_stack(fpo);
    compatible_rt_parent = false;
    count = fz_top_count();
    compatible_facts = fz_facts;
    memset(compatible_facts_found, 0, sizeof(compatible_facts_found));
    ok = compatible_array(aa, count, &result->diff, aa, 0, false);
    if (ok && compatible_facts.n > 0 && !compatible_facts_hold())
        ok = false;
    compatible_facts.n = 0;
    if (compatible_real_forms != NullArray &&
        !real_forms_release(result->diff) && ok) {
        fz_restore_invariant(fpo);
        ok = false;
    }

    /* free the linked list (it should already be free if 'ok') */
    while (cmpinternal.vcilink != &cmpinternal.sentinel) {
        struct vcilink_s *p = cmpinternal.vcilink;
        cmpinternal.vcilink = p->next;
        psyco_llfree_vci(p);
    }

    return ok;
}

/* whether releasing 'a' would release a run-time reference, which needs
   code emitted */
static bool
holds_reference(vinfo_array_t *a)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        if (vi == NULL)
            continue;
        if (is_runtime(vi->source) && (vi->source & RunTime_NoRef) == 0)
            return true;
        if (holds_reference(vi->array))
            return true;
    }
    return false;
}

/* Dead locals keep their values, which a frame's f_locals, its traceback
   frame or a tracer can ask for after any call or raise, and which
   CPython keeps until they are rebound or deleted. Only what is known
   about a run-time one is dropped, its loaded fields (its type, mostly),
   since nothing reads it again: so states differing in those share code.
   Not a value something else holds too, nor a virtual one, whose fields
   are its contents, nor fields holding a reference, whose release would
   emit code (this runs before a function's first buffer, too).
   With 'unfix', at a merge point in the main loop, where code can be
   emitted, every dead local that isn't virtual takes one form, so that
   states differ from a block there in their dead locals as little as
   they can: a run-time value, neither non-negative nor megamorphic,
   which may be NULL where the local may be unbound on one path here and
   bound on another (psyco_dead_local), as an unbound one becomes too.
   One that owns no reference keeps owning none: owning it would cost an
   incref on every pass (richards +1.4% warm). A constant object becomes
   run-time, promoted or not, as a copy of its own if something else holds
   it: otherwise a loop that binds a different constant to it on each
   pass, such as a function promoted at a call, starts one block per
   constant at its head, and the cap can't merge them, as it keeps
   promoted values (psyco_forget_values). Nothing reads one of them before
   it is rebound, so no fact or flag is relied on; a deletion reads it,
   so it isn't dead. Only loads of constants are emitted. */
/* the facts about a dead local 'vi', held by it alone, or about the value
   of a virtual int or bool it holds alone, dropped: they would only split
   the merge point's blocks, as one held at the store that kills it (the
   old value of 'x' in 'x = a if x < k else b'). Not about what other
   values hold: measured, that loses more than it saves. */
static void
forget_dead_facts(PsycoObject *po, vinfo_t *vi)
{
    vinfo_t *value = NULL;
    int j;
    if (is_virtualtime(vi->source) &&
        (VirtualTime_Get(vi->source) == &psyco_computed_long ||
         VirtualTime_Get(vi->source) == &psyco_computed_bool)) {
        value = vinfo_getitem(vi, iLONG_VALUE);
        if (value != NULL && value->refcount != 1)
            value = NULL;
    }
    for (j = 0; j < LE_FACTS; j++) {
        struct le_fact_s *f = &po->facts[j];
        if (f->kind != 0 &&
            (f->lo == vi || f->hi == vi ||
             (value != NULL && (f->lo == value || f->hi == value))))
            f->kind = 0;
    }
}

DEFINEFN
void
psyco_forget_dead_vars(PsycoObject *po, mergepoint_t *mp, bool unfix)
{
    int i, limit;
    const int *dead = mp_dead(mp, &limit);
    for (i = 0; i < limit; i++) {
        vinfo_t *vi, **slot;
        vinfo_array_t *a;
        bool either;
        slot = &LOC_LOCALS_PLUS[psyco_dead_local(dead[i], &either)];
        vi = *slot;
        if (vi == NULL)
            continue;
        if (unfix && vi->refcount == 1)
            forget_dead_facts(po, vi);
        if (unfix && is_compiletime(vi->source)) {
            source_known_t *sk = CompileTime_Get(vi->source);
            bool unbound =
                sk->value == 0 && (sk->refcount1_flags & SkFlagFixed);
            if (unbound ? !either : !(sk->refcount1_flags & SkFlagPyObj))
                continue;
            if (vi->refcount > 1) {
                if (unbound)
                    *slot = psyco_vi_Zero();
                else {
                    Py_INCREF((PyObject *)sk->value);
                    *slot = vinfo_new(
                        CompileTime_NewSk(sk_new(sk->value, SkFlagPyObj)));
                }
                vinfo_decref(vi, po);
                vi = *slot;
            }
            psyco_unfix(po, vi);
        }
        if (!is_runtime(vi->source) || vi->refcount != 1)
            continue;
        if (unfix) {
            vi->source &= ~(RunTime_NonNeg | RunTime_Megamorphic);
            if (either && (vi->source & RunTime_NoRef) == 0)
                vi->source |= RunTime_MaybeNull;
        }
        if (vi->array == NullArray || holds_reference(vi->array))
            continue;
        a = vi->array;
        vi->array = NullArray;
        array_delete(a, po);
    }
}

/* whether a dead local's virtual value is made real at a merge point past
   its cap. Not a float, nor an int or a bool with a run-time value: each
   is one word, which a frame read (f_locals, a traceback:
   frames.c:record_locals) builds the object from through the call's record,
   as CPython shows it, and nothing can see when CPython frees one, while
   boxing it would cost an allocation on every pass. Where some states
   hold such a local as a virtual number and others as an object, the two
   forms take a block each. An int or bool with a known value is a
   constant once real, which costs nothing. Nor a resumed generator's
   frame word, which is no object to make but one its frame still holds;
   nor an id int, which would make its object real; nor a compact
   instance, or a link or None, which is no virtual object: it is one
   block, the same in every state, made real only where C code reaches
   it. Nor a value that is or holds a generator pending or
   compiled into a loop, which a loop may still step there
   (psyfunc.c:gen_loop_holds). */
static bool
holds_loop_gen(vinfo_t *vi, int depth)
{
    int i;
    if (vi == NULL || !is_virtualtime(vi->source))
        return false;
    if (PsycoInlineGen_Check(vi) || PsycoGenexpr_Check(vi))
        return true;
    if (depth >= 3)
        return false;
    for (i = 0; i < vi->array->count; i++)
        if (holds_loop_gen(vi->array->items[i], depth + 1))
            return true;
    return false;
}

static bool
made_real_when_dead(vinfo_t *vi)
{
    source_virtual_t *sv;
    if (vi == NULL || !is_virtualtime(vi->source) ||
        psyco_block_word(vi) != NULL || holds_loop_gen(vi, 0))
        return false;
    if (psyco_frame_word_index(vi) >= 0)
        return false;
    sv = VirtualTime_Get(vi->source);
    if (sv == &psyco_computed_long || sv == &psyco_computed_bool) {
        vinfo_t *value = vinfo_getitem(vi, iLONG_VALUE);
        return value != NULL && is_compiletime(value->source);
    }
    return sv != &psyco_computed_float && sv != &psyco_computed_id;
}

/* marks (tmp set to itself) every value 'a' reaches */
static void
mark_reached(vinfo_array_t *a)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        if (vi == NULL || vi->tmp != NULL)
            continue;
        vi->tmp = vi;
        mark_reached(vi->array);
    }
}

/* marks every value live state reaches: all of po->vlocals but the dead
   locals' own slots (the value stack, live locals, the frame's words and
   inlined callers' levels), and what those values hold */
static void
mark_live(PsycoObject *po, const int *dead, int limit)
{
    int i, j;
    clear_tmp_marks(&po->vlocals);
    for (i = 0; i < po->vlocals.count; i++) {
        vinfo_t *vi = po->vlocals.items[i];
        bool either;
        if (vi == NULL || vi->tmp != NULL)
            continue;
        for (j = 0; j < limit; j++)
            if (i ==
                INDEX_LOC_LOCALS_PLUS + psyco_dead_local(dead[j], &either))
                break;
        if (j < limit)
            continue;
        vi->tmp = vi;
        mark_reached(vi->array);
    }
}

/* Past a merge point's cap, a dead local holding a virtual object is made
   real there: it is the object CPython holds in that local anyway, and
   then psyco_forget_dead_vars drops what is known about it, so states
   that differ only in it share a block. A virtual instance or list is
   made compact instead, with what it reaches: a list made real would
   make the instances it holds real too. Otherwise a big function's loop
   heads keep one block per combination of what its dead locals held
   (re's parser: a character set's list and its bound append method,
   kept after use). Not before the cap: making real costs an allocation
   on every pass, which a small hot loop would pay. Nor a value live
   state still holds (the value stack, from the load to the store of
   's += x', a live local, or something a live value holds): it stays in
   every state through that holder, so making it real joins nothing, and
   it would change the live value too (made real, a grown str's next
   append copies the whole string). The dead local keeps it as it is,
   and a frame reader builds it from the call's record, as it does for
   every virtual a dead local keeps before the cap.
   Making real can emit a call with an error check, a respawn point, so a
   replay must decide the same: only blocks made after the merge point
   reached its cap do it (mp->real_from, read by the block's serial,
   codemanager.h:psyco_block_serial), and pycompiler.c's main loop calls
   this before it asserts that no replay goes on past a merge point. */
DEFINEFN
bool
psyco_make_dead_virtuals_real(PsycoObject *po, mergepoint_t *mp)
{
    int i, n = 0, limit;
    bool ok = true;
    vinfo_array_t *made;
    const int *dead = mp_dead(mp, &limit);
    if (mp->real_from == 0 || psyco_block_serial(po) + 1 < mp->real_from)
        return true;
    for (i = 0; i < limit; i++) {
        bool either;
        if (made_real_when_dead(
                LOC_LOCALS_PLUS[psyco_dead_local(dead[i], &either)]))
            break;
    }
    if (i == limit)
        return true;
    /* chosen from the marks before anything is made real, which may
       walk with marks of its own */
    mark_live(po, dead, limit);
    made = array_new(limit);
    for (i = 0; i < limit; i++) {
        bool either;
        vinfo_t *vi = LOC_LOCALS_PLUS[psyco_dead_local(dead[i], &either)];
        if (made_real_when_dead(vi) && vi->tmp == NULL) {
            vinfo_incref(vi);
            made->items[n++] = vi;
        }
    }
    clear_tmp_marks(&po->vlocals);
    for (i = 0; i < n && ok; i++) {
        vinfo_t *vi = made->items[i];
        /* two dead locals may hold one value */
        if (!made_real_when_dead(vi))
            continue;
        if (PsycoInstance_IsVirtual(vi)) {
            vinfo_array_t *a = array_new(1);
            vinfo_incref(vi);
            a->items[0] = vi;
            ok = PsycoInstance_MakeCompact(po, a) >= 0;
            array_delete(a, po);
        }
        else if (PsycoList_IsVirtual(vi))
            ok = PsycoList_Compact(po, vi);
        else
            ok = compute_vinfo(vi, po);
    }
    array_delete(made, po);
    return ok;
}

/* The return address stays where the call pushed it: a state may only
   jump into a block whose return-address slot is at the same position.
   The callee's plain 'ret' then leaves the stack pointer where its
   caller removes the arguments from, and the frame base above the
   return address stays its caller's (frames.h). Only that slot is
   compared: the frame locals stored under it (codegen.c) are visited
   after it and must not decide the test, or a call with more run-time
   arguments would take a block compiled for one with fewer. */
typedef struct {
    vinfo_t *ret; /* the live state's return-address slot */
    int match;    /* -1 until it is visited */
} alignment_test_t;

static vinfo_t *
return_address_slot(PsycoObject *po)
{
    if (po->pr.inline_depth && LOC_INLINING != NULL)
        return psyco_level_vlocals(po, 0)[INDEX_LOC_CONTINUATION];
    return LOC_CONTINUATION;
}

static void
compare_return_address(vinfo_t *a, RunTimeSource bsource, alignment_test_t *t)
{
    if (a == t->ret)
        t->match = getstack(a->source) == getstack(bsource);
}

/* One form for constants at merge points: a local holding a constant
   whose kind has a run-time form other than its pointer (an int that fits
   a word, a bool, a float, a tuple: ptupleobject.h:psyco_constant_form)
   holds that form instead. Otherwise "still the constant" and "a value
   built at run time" never match, and every combination of them starts a
   new block. The object made real from it is a new one where CPython
   doesn't cache it, so `is` against the constant may be False (accepted,
   as for numbers in containers). Never a fixed (promoted) constant. Only
   locals: they always hold an object (LOAD_CONST's constants have no
   SkFlagPyObj to tell). Done from the state alone, before both the
   comparison and the snapshot: a respawn replay starts from the rewritten
   snapshot. The locals holding the constant get the new value; the
   constant itself may also be a known field of something, often of a
   constant ('a, b = t' with a constant tuple t, an inlined call's
   constant argument), which must stay constant there
   (vcompiler.c:coherent_array). */
static void
normal_form(PsycoObject *po, int index)
{
    vinfo_t *a = LOC_LOCALS_PLUS[index];
    vinfo_t *v;
    source_known_t *sk;
    int i, in_locals, nlocals = le_code_nlocals(po->pr.co);
    if (a == NULL || !is_compiletime(a->source))
        return;
    sk = CompileTime_Get(a->source);
    /* fixed: promoted, or 0 for an unbound local */
    if ((sk->refcount1_flags & SkFlagFixed) || sk->value == 0)
        return;
    v = psyco_constant_form((PyObject *)sk->value, NESTED_WEIGHT_END);
    if (v == NULL)
        return;
    /* the locals before 'index' hold no such constant any more */
    in_locals = 0;
    for (i = index; i < nlocals; i++) in_locals += LOC_LOCALS_PLUS[i] == a;
    for (i = index; i < nlocals; i++)
        if (LOC_LOCALS_PLUS[i] == a) {
            if (--in_locals > 0)
                vinfo_incref(v);
            LOC_LOCALS_PLUS[i] = v;
            vinfo_decref(a, po);
        }
}

/* What the blocks at one merge point hold in each top-level item, built
   up as blocks are added: the cap's generalisation asks at every new
   state that matches none of them, and there may be hundreds. Per item:
   VARIES_NONE if no block reaches it, VARIES_ONE if every block that
   does holds the constant value[i], VARIES_MANY if two differ or one holds
   anything else (a link to a shared item counts); and VARIES_ZERO added
   if some block holds the constant 0 (an unbound local). Dropped when a
   block leaves the list (psyco_ge_changed). */
#define VARIES_NONE 0
#define VARIES_ONE 1
#define VARIES_MANY 2
#define VARIES_KIND 3
#define VARIES_ZERO 4
struct varies_s {
    int seen; /* blocks read */
    int cap;
    long *value;
    char *state;
};

DEFINEFN void
psyco_ge_changed(global_entries_t *ge)
{
    struct varies_s *v = ge->varies;
    if (v != NULL) {
        ge->varies = NULL;
        PyMem_Free(v->value);
        PyMem_Free(v);
    }
}

static void
varies_read_block(struct varies_s *vc, CodeBufferObject *b)
{
    int n;
    fz_load_fpo(&b->snapshot);
    n = fz_top_count();
    if (n > vc->cap) {
        int cap = n + 8;
        long *v = PyMem_Realloc(vc->value, cap * (sizeof(long) + 1));
        if (v == NULL)
            OUT_OF_MEMORY();
        /* the states follow the values */
        memmove(v + cap, v + vc->cap, vc->cap);
        memset((char *)(v + cap) + vc->cap, VARIES_NONE, cap - vc->cap);
        vc->value = v;
        vc->state = (char *)(v + cap);
        vc->cap = cap;
    }
    while (n-- > INDEX_LOC_LOCALS_PLUS) {
        int opc = fz_getopc();
        Source s = 0;
        char *st = &vc->state[n];
        if (opc >= 0) {
            s = fz_getarg();
            fz_parse(opc, false);
        }
        if (is_compiletime(s) && CompileTime_Get(s)->value == 0)
            *st |= VARIES_ZERO;
        if ((*st & VARIES_KIND) == VARIES_MANY)
            continue;
        if (!is_compiletime(s))
            *st = (*st & VARIES_ZERO) | VARIES_MANY;
        else if ((*st & VARIES_KIND) == VARIES_NONE) {
            *st = (*st & VARIES_ZERO) | VARIES_ONE;
            vc->value[n] = CompileTime_Get(s)->value;
        }
        else if (vc->value[n] != CompileTime_Get(s)->value)
            *st = (*st & VARIES_ZERO) | VARIES_MANY;
    }
}

/* for each local i with want[i] != 0, whether a block at this merge point
   holds anything but the constant want[i] there: varies[i] */
static void
varies_at(global_entries_t *ge, int nlocals, const long *want, char *varies)
{
    int j, len = ge_count(ge);
    struct varies_s *vc = ge->varies;
    int k;
    if (vc == NULL) {
        vc = PyMem_Malloc(sizeof(struct varies_s));
        if (vc == NULL)
            OUT_OF_MEMORY();
        vc->seen = 0;
        vc->cap = 0;
        vc->value = NULL;
        vc->state = NULL;
        ge->varies = vc;
    }
    /* blocks are appended; a block read again, after running out of
       memory, changes nothing */
    for (j = vc->seen; j < len; j++) varies_read_block(vc, ge_blocks(ge)[j]);
    vc->seen = len;
    for (k = 0; k < nlocals; k++) {
        int index = INDEX_LOC_LOCALS_PLUS + k;
        int st =
            index < vc->cap ? vc->state[index] & VARIES_KIND : VARIES_NONE;
        varies[k] = want[k] != 0 &&
                    (st == VARIES_MANY ||
                     (st == VARIES_ONE && vc->value[index] != want[k]));
    }
}

/* Past the cap, once no value is left to forget: a local unbound here
   and bound in some block, or bound here and unbound in some block,
   becomes a run-time value that may be NULL (RunTime_MaybeNull), which
   either joins (compatible_vinfo); forgotten (RunTime_Megamorphic), which
   a forgotten value joins too; and owning its reference, which a borrowed
   one joins too (with an incref). A bound one keeps no known fields,
   since NULL has none, and changes only if nothing else holds it: a
   shared run-time value never matches two separate ones. Only loads of
   the constant 0 and increfs are emitted. */
static bool
widen_unbound(PsycoObject *po, global_entries_t *ge, int nlocals)
{
    struct varies_s *vc = ge->varies;
    bool changed = false;
    int i;
    for (i = 0; i < nlocals; i++) {
        vinfo_t *a = LOC_LOCALS_PLUS[i];
        int index = INDEX_LOC_LOCALS_PLUS + i;
        int st = index < vc->cap ? vc->state[index] : VARIES_NONE;
        if (a == NULL)
            continue;
        if (is_compiletime(a->source)) {
            source_known_t *sk = CompileTime_Get(a->source);
            if (sk->value != 0 || (sk->refcount1_flags & SkFlagFixed) == 0 ||
                (st & VARIES_KIND) == VARIES_NONE ||
                ((st & VARIES_KIND) == VARIES_ONE && vc->value[index] == 0))
                continue;
            if (a->refcount > 1) {
                LOC_LOCALS_PLUS[i] = psyco_vi_Zero();
                vinfo_decref(a, po);
                a = LOC_LOCALS_PLUS[i];
            }
            psyco_unfix(po, a);
        }
        else if (is_runtime(a->source) && !is_maybe_null(a->source) &&
                 (st & VARIES_ZERO) && a->refcount == 1) {
            if (a->array != NullArray) {
                array_delete(a->array, po);
                a->array = NullArray;
            }
            need_reference(po, a);
            a->source |= RunTime_MaybeNull;
        }
        else
            continue;
        a->source = (a->source | RunTime_Megamorphic) & ~RunTime_NonNeg;
        changed = true;
    }
    return changed;
}

/* The value of each virtual int or bool in the locals that isn't fixed
   becomes run-time, so the counters' many combinations of known values
   collapse into one block (at a loop head's later blocks,
   vcompiler.c:psyco_compile, and at the cap): non-negative where it is
   and 'keep_signs', else not. A value something
   else holds too gets its own, for small ints only, which computing gives back
   as the same object. Only loads of constants are emitted. Returns whether
   anything changed. */
/* psyco_forget_counters' work on one local, '*slot' */
static bool
forget_counter(PsycoObject *po, vinfo_t **slot, bool keep_signs)
{
    vinfo_t *a = *slot;
    vinfo_t *w;
    long value;
    if (a == NULL || !PsycoLong_IsVirtual(a) || a->array->count <= iLONG_VALUE)
        return false;
    w = a->array->items[iLONG_VALUE];
    if (w == NULL || !is_compiletime(w->source) ||
        (CompileTime_Get(w->source)->refcount1_flags & SkFlagFixed))
        return false;
    value = CompileTime_Get(w->source)->value;
    if ((a->refcount > 1 || w->refcount > 1) && -5 <= value && value <= 256) {
        vinfo_t *b = vinfo_new(a->source);
        b->array = array_new(LONG_TOTAL);
        if ((b->array->items[iOB_TYPE] = a->array->items[iOB_TYPE]) != NULL)
            vinfo_incref(b->array->items[iOB_TYPE]);
        b->array->items[iLONG_VALUE] = w = vinfo_new(CompileTime_New(value));
        *slot = b;
        vinfo_decref(a, po);
    }
    psyco_unfix(po, w);
    if (!keep_signs)
        w->source &= ~RunTime_NonNeg;
    return true;
}

/* psyco_forget_counters' work on 'g', if it is a generator compiled into
   a loop, paused */
static bool
forget_inlgen_counters(PsycoObject *po, vinfo_t *g, bool keep_signs)
{
    bool changed = false;
    int j, n;
    if (g == NULL || !PsycoInlineGen_Check(g) || PsycoInlineGen_Place(g) < 0)
        return false;
    /* and those of the generators its yield from steps */
    for (; g != NULL && PsycoInlineGen_Check(g);
         g = psyco_gen_inline_delegate(g)) {
        n = psyco_gen_inline_nlocals(g);
        for (j = 0; j < n; j++)
            changed |=
                forget_counter(po, psyco_gen_inline_local(g, j), keep_signs);
    }
    return changed;
}

DEFINEFN
bool
psyco_forget_counters(PsycoObject *po, bool keep_signs)
{
    bool changed = false;
    int i;
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    for (i = 0; i < le_code_nlocals(po->pr.co); i++)
        changed |= forget_counter(po, &LOC_LOCALS_PLUS[i], keep_signs);
    /* and those of a generator compiled into a loop of this frame, paused:
       its loops go round through this one's (psyfunc.c:
       psyco_gen_inline_yield) */
    for (i = 0; i < po->pr.stack_level; i++)
        changed |= forget_inlgen_counters(po, stack_a[i], keep_signs);
    return changed;
}

/* whether local i of block snapshot 'b' is a compact block whose part
   'part' (its layout or class) isn't the constant 'value' */
static bool
snapshot_differs(vinfo_array_t *b, int i, int part, long value)
{
    vinfo_t *v = INDEX_LOC_LOCALS_PLUS + i < b->count
                     ? b->items[INDEX_LOC_LOCALS_PLUS + i]
                     : NULL;
    vinfo_t *w;
    if (v == NULL || !PsycoInstance_IsCompact(v))
        return false;
    w = v->array->count > part ? v->array->items[part] : NULL;
    return w == NULL || !is_compiletime(w->source) ||
           CompileTime_Get(w->source)->value != value;
}

/* the state of block k of ge, from 'snapshots', unfrozen into it first
   where it isn't yet */
static vinfo_array_t *
snapshot_of(global_entries_t *ge, vinfo_array_t **snapshots, int k)
{
    if (snapshots[k] == NULL) {
        FrozenPsycoObject *fpo = &ge_blocks(ge)[k]->snapshot;
        snapshots[k] = array_new(fz_top_array_count(fpo));
        fz_unfreeze(snapshots[k], fpo);
    }
    return snapshots[k];
}

static void
snapshots_free(vinfo_array_t **snapshots, int n)
{
    int k;
    if (snapshots == NULL)
        return;
    for (k = 0; k < n; k++)
        if (snapshots[k] != NULL)
            array_delete(snapshots[k], NULL);
    PyMem_Free(snapshots);
}

/* part 'part' of compact local i, a constant, made run-time where a block
   in 'snapshots' (unfrozen as needed) has the local as a compact block
   without it */
static bool
forget_unshared(PsycoObject *po, global_entries_t *ge,
                vinfo_array_t **snapshots, int i, int part)
{
    vinfo_t *w = LOC_LOCALS_PLUS[i]->array->items[part];
    long value;
    int k;
    if (w == NULL || !is_compiletime(w->source))
        return false;
    value = CompileTime_Get(w->source)->value;
    for (k = 0; k < ge_count(ge); k++) {
        if (snapshot_differs(snapshot_of(ge, snapshots, k), i, part, value)) {
            psyco_unfix(po, w);
            return true;
        }
    }
    return false;
}

/* At a loop head's later block (vcompiler.c:psyco_compile): a local that
   is a compact block of a constant layout makes it run-time where a block
   compiled there has the local as a compact block of another or a
   run-time layout, as a block read from a slot has, and its class too,
   by the same rule: so that the blocks later
   passes read match that block instead of starting one of their own (or
   joining a real object, made real each pass, compact_joins_real). A
   local the loop doesn't change keeps them. Its next slot access checks
   it again. Not a block laid out by its own code, which reads it through
   what it was made. Returns whether anything changed. */
DEFINEFN
bool
psyco_forget_layouts(PsycoObject *po, global_entries_t *ge)
{
    int n = le_code_nlocals(po->pr.co), nblocks = ge_count(ge);
    vinfo_array_t **snapshots = NULL;
    bool changed = false;
    int i;
    /* not in a promotion's compare at its own instruction: the layout
       promoted there would be forgotten again, and the state would jump
       back into the block that promoted it, forever */
    if (le_compiler()->keep_facts)
        return false;
    for (i = 0; i < n; i++) {
        vinfo_t *v = LOC_LOCALS_PLUS[i], *tp;
        if (v == NULL || !PsycoInstance_IsCompact(v) ||
            v->array->count <= iCOMPACT_LAYOUT)
            continue;
        tp = v->array->items[iOB_TYPE];
        if (tp != NULL && is_compiletime(tp->source) &&
            le_compact_type_own(
                (PyTypeObject *)CompileTime_Get(tp->source)->value))
            continue;
        if (snapshots == NULL) {
            snapshots = PyMem_Calloc(nblocks + 1, sizeof(*snapshots));
            if (snapshots == NULL)
                OUT_OF_MEMORY();
        }
        changed |= forget_unshared(po, ge, snapshots, i, iCOMPACT_LAYOUT);
        changed |= forget_unshared(po, ge, snapshots, i, iOB_TYPE);
    }
    snapshots_free(snapshots, nblocks);
    return changed;
}

/* Where a compact local's layout differs from a block's at this merge
   point only in which slots are set, those slots become maybe unset in
   its class (compact.h:le_layouts_join). Each compact local of a
   deprecated layout then moves to its class's current one, so that it
   joins the block compiled for that. Not in a promotion's compare at its
   own instruction, as psyco_forget_layouts. */
DEFINEFN void
psyco_join_layouts(PsycoObject *po, mergepoint_t *mp)
{
    global_entries_t *ge = &mp->entries;
    int n = le_code_nlocals(po->pr.co), nblocks = ge_count(ge);
    vinfo_array_t **snapshots = NULL;
    int i, k;
    /* a replay finds more blocks here: it reads whether the compile
       found any */
    bool later = mp->blocks > 0 && !le_compiler()->keep_facts;
    LE_LOG_READ(po, later, 0);
    if (!later)
        return;
    for (i = 0; i < n; i++) {
        vinfo_t *v = LOC_LOCALS_PLUS[i];
        le_layout_t *l = PsycoCompact_KnownLayout(v);
        if (l == NULL)
            continue;
        if (snapshots == NULL) {
            snapshots = PyMem_Calloc(nblocks + 1, sizeof(*snapshots));
            if (snapshots == NULL)
                OUT_OF_MEMORY();
        }
        for (k = 0; k < nblocks; k++) {
            vinfo_array_t *b = snapshot_of(ge, snapshots, k);
            if (INDEX_LOC_LOCALS_PLUS + i < b->count &&
                le_layouts_join(l, PsycoCompact_KnownLayout(
                                       b->items[INDEX_LOC_LOCALS_PLUS + i])))
                break;
        }
        PsycoCompact_Current(po, v);
    }
    snapshots_free(snapshots, nblocks);
}

/* The cap's generalisation (vcompiler.c:mp_capped), in the
   locals only.
   - The value of each virtual int or bool becomes run-time
     (psyco_forget_counters).
   - Each other constant that some block at this merge point doesn't share
     becomes run-time and forgotten (RunTime_Megamorphic): its promotions
     take the generic path (psyco_pyobj_atcompiletime_mega, the static-type
     one, and the calls in pfunction_call and PsycoCFunction_Call), so a
     constant function or class is not promoted again by the next call,
     which would be one more fixed form here (meteor_contest +5% compiled
     without the mark). A constant arriving later joins a forgotten value
     (compatible_vinfo). One that every block shares stays: forgetting it
     only spreads a second form to the merge points after this one
     (meteor_contest's bisect=bisect, +5% again). Its type is not kept:
     Psyco_NeedType promotes it once, the same type for any function.
   - Fixed values stay: something relies on them, and a promotion compiled
     from this merge point would match the state it was promoted from and
     loop.
   - Virtual values stay virtual: computing one emits a call with an error
     check, a respawn point that a replay from this block's snapshot could
     never reach. Only loads of constants are emitted.
   - The result must be as general as the states that will arrive, which
     have no sharing and no sign known: a run-time value shared in a
     snapshot never matches two separate ones (compatible_vinfo). So a
     local whose value is shared (a = b = 0) gets its own; for ints only
     small ints and bools, which computing gives back as the same object,
     so identity is kept (normal_form); a constant object is loaded as
     the same object either way.
   - If none of that changes anything, locals are widened by whether they
     are bound (widen_unbound), and the attributes of virtual instances in
     them by whether they are set (pobject.c:PsycoInstance_Widen).
   Returns whether anything changed. */
DEFINEFN
bool
psyco_forget_values(PsycoObject *po, global_entries_t *ge)
{
    bool changed = psyco_forget_counters(po, false);
    int i, nlocals;
    long *want;
    char *varies;
    /* kept between calls, so that a compile abandoned on the way leaks
       nothing */
    static long *table = NULL;
    static int tablecap = 0;
    nlocals = le_code_nlocals(po->pr.co);
    if (le_grow(&table, &tablecap, nlocals, nlocals, sizeof(long) + 1) < 0)
        OUT_OF_MEMORY();
    want = table;
    varies = (char *)(want + tablecap);
    for (i = 0; i < nlocals; i++) {
        vinfo_t *a = LOC_LOCALS_PLUS[i];
        source_known_t *sk;
        want[i] = 0;
        varies[i] = 0;
        if (a == NULL || !is_compiletime(a->source))
            continue;
        sk = CompileTime_Get(a->source);
        if ((sk->refcount1_flags & SkFlagFixed) == 0)
            want[i] = sk->value;
    }
    varies_at(ge, nlocals, want, varies);

    for (i = 0; i < nlocals; i++) {
        vinfo_t *a = LOC_LOCALS_PLUS[i];
        source_known_t *sk;
        if (!varies[i] || a == NULL || !is_compiletime(a->source))
            continue;
        sk = CompileTime_Get(a->source);
        if ((sk->refcount1_flags & SkFlagFixed) || sk->value != want[i])
            continue;
        if (a->refcount > 1) {
            vinfo_t *b;
            if (sk->refcount1_flags & SkFlagPyObj)
                Py_INCREF((PyObject *)sk->value);
            b = vinfo_new(CompileTime_NewSk(
                sk_new(sk->value, sk->refcount1_flags & SkFlagPyObj)));
            LOC_LOCALS_PLUS[i] = b;
            vinfo_decref(a, po);
            a = b;
        }
        psyco_unfix(po, a);
        a->source = (a->source | RunTime_Megamorphic) & ~RunTime_NonNeg;
        changed = true;
    }
    if (changed)
        return true;
    changed = widen_unbound(po, ge, nlocals);
    for (i = 0; i < nlocals; i++)
        if (LOC_LOCALS_PLUS[i] != NULL &&
            PsycoInstance_Widen(po, LOC_LOCALS_PLUS[i]))
            changed = true;
    return changed;
}

#if LE_CODESTATS
/* candidates the last psyco_compatible() rejected only for the alignment
   test */
DEFINEVAR int psyco_cs_align_rejects = 0;
#endif

/* The summary (dispatcher.h) holds only what compatible_array rejects on
   at the top level whatever else it finds: against a snapshot's run-time
   item that is neither megamorphic nor maybe-NULL, only a run-time one
   passes (a constant joins only those), or a compact block, which is
   summarised as one, since it joins a real object made real
   (compact_joins_real); against a constant only a constant, and against
   a virtual only a virtual; NULL, a megamorphic or
   maybe-NULL item and anything past the first 64 accept anything. A
   shared item is compared as the item it is shared with, so the same
   holds for links. In the live state
   00 is NULL. Inside an inlined frame's LOC_INLINING, compared with the
   same rules, the fixed constants it starts with must be equal, and
   compatible_array reads them last, after the whole parent frame, whose
   items' first 64 are summarised as the top level's are. */
static unsigned long
summary_inline_key(vinfo_t *v, bool snapshot)
{
    unsigned long h = 0;
    vinfo_t *cont;
    int k;
    if (v == NULL || !is_virtualtime(v->source) ||
        v->array->count < TOTAL_LOC_INLINE)
        return 0;
    cont = v->array->items[LOC_INLINE_CONT];
    if (cont == NULL || cont->array->count < LE_CONT_SAVED)
        return 0;
    /* the items before the continuation, then its tail, step and step
       number */
    for (k = 0; k < LOC_INLINE_CONT + LE_CONT_SAVED; k++) {
        vinfo_t *w = k < LOC_INLINE_CONT
                         ? v->array->items[k]
                         : cont->array->items[k - LOC_INLINE_CONT];
        source_known_t *sk;
        if (w == NULL || !is_compiletime(w->source))
            return 0;
        sk = CompileTime_Get(w->source);
        if (snapshot && (sk->refcount1_flags & SkFlagFixed) == 0)
            return 0;
        h = (h ^ (unsigned long)sk->value) * 0x9E3779B97F4A7C15UL;
    }
    return h | 1;
}

static void
summary_classes(vinfo_array_t *aa, int first, bool snapshot, unsigned long *c1,
                unsigned long *c0)
{
    int i, n = aa->count - first;
    unsigned long b1 = 0, b0 = 0;
    if (n > 64)
        n = 64;
    for (i = 0; i < n; i++) {
        vinfo_t *a = aa->items[first + i];
        if (a == NULL)
            continue;
        if (is_compiletime(a->source))
            b1 |= 1UL << i;
        else if (is_virtualtime(a->source) && !PsycoInstance_IsCompact(a)) {
            b1 |= 1UL << i;
            b0 |= 1UL << i;
        }
        else if (!snapshot ||
                 !(is_megamorphic(a->source) || is_maybe_null(a->source)))
            b0 |= 1UL << i;
    }
    *c1 = b1;
    *c0 = b0;
}

static void
summary_of(fz_summary_t *s, vinfo_array_t *aa, bool snapshot)
{
    vinfo_t *inl =
        aa->count > INDEX_LOC_INLINING ? aa->items[INDEX_LOC_INLINING] : NULL;
    summary_classes(aa, 0, snapshot, &s->head.b1, &s->head.b0);
    s->head.b1 &= ~SUMMARY_REST;
    s->head.b0 |= SUMMARY_REST;
    s->inline_key = summary_inline_key(inl, snapshot);
    if (inl != NULL && is_virtualtime(inl->source) &&
        inl->array->count > TOTAL_LOC_INLINE)
        summary_classes(inl->array, TOTAL_LOC_INLINE, snapshot, &s->p1,
                        &s->p0);
    else
        s->p1 = s->p0 = 0;
}

DEFINEFN bool
psyco_summary_short(vinfo_array_t *aa)
{
    vinfo_t *inl =
        aa->count > INDEX_LOC_INLINING ? aa->items[INDEX_LOC_INLINING] : NULL;
    return inl == NULL || !is_virtualtime(inl->source);
}

DEFINEFN void
psyco_summary_build(fz_summary_t *s, vinfo_array_t *aa)
{
    summary_of(s, aa, true);
}

DEFINEFN void
psyco_summary_build_short(fz_summary_head_t *s, vinfo_array_t *aa)
{
    fz_summary_t full;
    summary_of(&full, aa, true);
    extra_assert(psyco_summary_short(aa) && full.inline_key == 0 &&
                 full.p1 == 0 && full.p0 == 0);
    *s = full.head;
    s->b0 &= ~SUMMARY_REST;
}

/* whether the summaries say that 'a' matches no state the snapshot of 'b'
   matches: by the top-level items, then, if 'b' has SUMMARY_REST (which
   'a' has too, so that bit never rejects), by the inlined frame */
PSY_INLINE bool
summary_rejects(fz_summary_t *a, CodeBufferObject *codebuf)
{
    fz_summary_head_t *b = &codebuf->summary.head;
    fz_summary_t *f;
    if (((b->b1 | b->b0) & ((a->head.b1 ^ b->b1) | (a->head.b0 ^ b->b0))) != 0)
        return true;
    if (!(b->b0 & SUMMARY_REST))
        return false;
    f = &codebuf->summary.full;
    return (f->inline_key != 0 && a->inline_key != f->inline_key) ||
           ((f->p1 | f->p0) & ((a->p1 ^ f->p1) | (a->p0 ^ f->p0))) != 0;
}

/* the items met so far, in pairs */
typedef struct {
    vinfo_t *(*pairs)[2];
    int n, cap;
} same_seen_t;

static bool
same_items(vinfo_array_t *x, vinfo_array_t *y, same_seen_t *seen)
{
    int i, k;
    if (x->count != y->count)
        return false;
    for (i = 0; i < x->count; i++) {
        vinfo_t *a = x->items[i], *b = y->items[i];
        if (a == NULL || b == NULL) {
            if (a != b)
                return false;
            continue;
        }
        for (k = 0; k < seen->n; k++)
            if (seen->pairs[k][0] == a || seen->pairs[k][1] == b)
                break;
        if (k < seen->n) {
            /* shared alike: compared already */
            if (seen->pairs[k][0] != a || seen->pairs[k][1] != b)
                return false;
            continue;
        }
        if (le_grow(&seen->pairs, &seen->cap, seen->n + 1, 32,
                    sizeof *seen->pairs) < 0)
            return false;
        seen->pairs[seen->n][0] = a;
        seen->pairs[seen->n++][1] = b;
        if (is_compiletime(a->source)) {
            source_known_t *p = CompileTime_Get(a->source), *q;
            if (!is_compiletime(b->source))
                return false;
            q = CompileTime_Get(b->source);
            if (p->value != q->value || (p->refcount1_flags & SkFlagMask) !=
                                            (q->refcount1_flags & SkFlagMask))
                return false;
        }
        else if (a->source != b->source)
            return false;
        if (!same_items(a->array, b->array, seen))
            return false;
    }
    return true;
}

DEFINEFN bool
psyco_same_snapshot(FrozenPsycoObject *a, FrozenPsycoObject *b)
{
    vinfo_array_t *x, *y;
    same_seen_t seen = {NULL, 0, 0};
    bool same;
    if (a->fz_vlocals_opc == NULL || b->fz_vlocals_opc == NULL ||
        a->fz_pyc_data != b->fz_pyc_data ||
        a->fz_next_instr != b->fz_next_instr ||
        get_stack_depth(a) != get_stack_depth(b) ||
        a->fz_last_used_reg != b->fz_last_used_reg ||
        fz_top_array_count(a) != fz_top_array_count(b))
        return false;
    {
        fz_facts_t fa;
        int j;
        fz_top_array_count(a);
        fa = fz_facts;
        fz_top_array_count(b);
        if (fa.n != fz_facts.n || (fa.n > 0 && fa.items != fz_facts.items))
            return false;
        for (j = 0; j < fa.n; j++)
            if (fa.f[j].kind != fz_facts.f[j].kind ||
                fa.f[j].lo != fz_facts.f[j].lo ||
                fa.f[j].hi != fz_facts.f[j].hi ||
                fa.f[j].bound != fz_facts.f[j].bound)
                return false;
    }
    x = array_new(fz_top_array_count(a));
    fz_unfreeze(x, a);
    y = array_new(fz_top_array_count(b));
    fz_unfreeze(y, b);
    same = same_items(x, y, &seen);
    PyMem_Free(seen.pairs);
    array_delete(x, NULL);
    array_delete(y, NULL);
    return same;
}

DEFINEFN
vcompatible_t *
psyco_compatible(PsycoObject *po, mergepoint_t *mp)
{
    global_entries_t *patterns = &mp->entries;
    static vcompatible_t
        result; /* argh, a global variable -- well, the rest of
                   the implementation is not re-entrant anyway */
    vinfo_array_t *bestresult = NULL; /* best result so far */
    CodeBufferObject *bestbuf = NULL;
    CodeBufferObject *dropbuf = NULL; /* first match that drops facts */
    fz_summary_t summary;
    bool summarised = false;
    int i;
    psyco_park_offer(NULL, NULL); /* the state may change from here */
    for (i = 0; i < le_code_nlocals(po->pr.co); i++) normal_form(po, i);
    compatible_drop_unused = !le_compiler()->keep_facts;
    compatible_po = po;
    compatible_mp = mp;
    /* facts stamped since the last merge point are in use. 0 (all kept)
       at a call's entry, where the caller's facts about the arguments are
       what the callee specialises on, and in a respawned branch, which
       starts from a snapshot that doesn't keep the serial */
    compatible_serial = po->mp_serial;
#if LE_CODESTATS
    psyco_cs_align_rejects = 0;
#endif
    i = ge_count(patterns);
    while (i--) /* the most dummy algorithm: step by step in the list, */
    {           /* newest first, checking for a match at each step.    */
        CodeBufferObject *codebuf = ge_blocks(patterns)[i];
        /* another compile's, not published yet: its code may not be
           written */
        if (codebuf->pending != NULL &&
            codebuf->pending != le_compiler()->guard)
            continue;
        /* code that hands the frame to ceval at its first instruction
           where it can (pycompiler.c) is never joined by code that
           doesn't, nor joins it */
        if (codebuf->snapshot.fz_pyc_data != NULL &&
            codebuf->snapshot.fz_pyc_data->handing_off != po->pr.handing_off)
            continue;
        if (!summarised) {
            summary_of(&summary, &po->vlocals, false);
            summarised = true;
        }
        if (summary_rejects(&summary, codebuf)) {
#if ALL_CHECKS
            /* the full compare must reject it too */
            vcompatible_t check = {codebuf, NullArray};
            int drops = compatible_drops;
            extra_assert(!fz_compatible_array(&po->vlocals, &codebuf->snapshot,
                                              &check));
            fz_check_invariant(&codebuf->snapshot);
            array_release(check.diff);
            compatible_drops = drops;
#endif
            continue;
        }
        result.matching = codebuf;
        result.diff = NullArray;
        compatible_drops = 0;
        fz_check_invariant(&codebuf->snapshot);
        if (fz_compatible_array(&po->vlocals, &codebuf->snapshot, &result)) {
            alignment_test_t alignment = {return_address_slot(po), -1};
            fz_find_runtimes(&po->vlocals, &codebuf->snapshot,
                             (fz_find_fn)&compare_return_address, &alignment,
                             false);
            /*
             * compatible_array() leaves data in the 'tmp' fields. It must be
             * cleared unless it is the final result of psyco_compatible()
             * itself.
             */
            if (alignment.match != 1) {
#if LE_CODESTATS
                psyco_cs_align_rejects++;
#endif
                fz_restore_invariant(&codebuf->snapshot);
                array_release(result.diff);
                continue;
            }
            if (result.diff == NullArray && compatible_drops > 0) {
                /* a match that drops unused facts or a sign: taken only if
                   no block matches without dropping */
                fz_restore_invariant(&codebuf->snapshot);
                if (dropbuf == NULL)
                    dropbuf = codebuf;
            }
            else if (result.diff == NullArray) {
                /* Total match */
                if (bestresult != NULL)
                    array_release(bestresult);
                compatible_drop_unused = false;
                return &result;
            }
            else {
                /* Partial match, clear 'tmp' fields */
                fz_restore_invariant(&codebuf->snapshot);
                if (bestresult != NULL) {
                    if (bestresult->count <= result.diff->count) {
                        array_release(result.diff);
                        continue; /* not better than the previous partial match
                                   */
                    }
                    array_release(bestresult);
                }
                /* Record the best partial match we found so far */
                bestresult = result.diff;
                bestbuf = codebuf;
            }
        }
        else {
            /* compatible_array() should have reset all 'tmp' fields; the
               differences it found before failing are dropped */
            fz_check_invariant(&codebuf->snapshot);
            array_release(result.diff);
        }
    }
    if (dropbuf != NULL) {
        /* compare again, to leave the 'tmp' fields that psyco_unify reads */
        bool ok;
        if (bestresult != NULL)
            array_release(bestresult);
        result.matching = dropbuf;
        result.diff = NullArray;
        ok = fz_compatible_array(&po->vlocals, &dropbuf->snapshot, &result);
        psyco_assert(ok && result.diff == NullArray);
        compatible_drop_unused = false;
        LE_STAT(psyco_stat_fact_drops++);
        return &result;
    }
    compatible_drop_unused = false;
    if (bestresult == NULL)
        return NULL;
    else {
        result.matching = bestbuf;
        result.diff = bestresult;
        return &result;
    }
}

DEFINEFN
void
psyco_stabilize(vcompatible_t *lastmatch)
{
    if (lastmatch->diff == NullArray)
        fz_restore_invariant(&lastmatch->matching->snapshot);
    else
        fz_check_invariant(&lastmatch->matching->snapshot);
    array_release(lastmatch->diff);
}

/***************************************************************/
/***                         Unification                       ***/
/***************************************************************/

/* psyco_unify() is implemented in idispatcher.c */

DEFINEFN
CodeBufferObject *
psyco_unify_code(PsycoObject *po, vcompatible_t *lastmatch)
{
    /* simplified interface to psyco_unify() without using a previously
       existing code buffer. */

    CodeBufferObject *target;
    code_t localbuf[GUARANTEED_MINIMUM];
    /* relies on the fact that psyco_unify() has no room at all in localbuf.
       Anything but the final JMP will trigger the creation of a new code
       buffer. */
    po->code = localbuf;
    INIT_CODE_EMISSION(po->code);
    po->codelimit = NULL;
    psyco_unify(po, lastmatch, &target);
    return target;
}

#define KEEP_MARK ((vinfo_t *)1)

static int
mark_to_keep(vinfo_array_t *array, bool virtual_parent)
{
    int i, total = 0;
    for (i = array->count; i--;) {
        vinfo_t *vi = array->items[i];
        if (vi != NULL) {
            if (is_runtime(vi->source) && vi->tmp == NULL) {
                if (!virtual_parent)
                    continue;
                /* mark this item to be kept */
                vi->tmp = KEEP_MARK;
                total++;
            }
            if (vi->array != NullArray)
                total += mark_to_keep(vi->array, is_virtualtime(vi->source));
        }
    }
    return total;
}

static void
remove_non_marked(vinfo_array_t *array, PsycoObject *po)
{
    int i;
    for (i = array->count; i--;) {
        vinfo_t *vi = array->items[i];
        if (vi != NULL) {
            if (is_runtime(vi->source) && vi->tmp == NULL) {
                /* remove this item */
                array->items[i] = NULL;
                vinfo_decref(vi, po);
            }
            else if (vi->array != NullArray) {
                if (is_compiletime(vi->source)) {
                    /* remove all sub-items */
                    vinfo_array_t *array = vi->array;
#if ALL_CHECKS
                    /* we just verify that there are only compile-time
                       subitems. */
                    int j;
                    for (j = 0; j < array->count; j++)
                        extra_assert(array->items[j] == NULL ||
                                     is_compiletime(array->items[j]->source));
#endif
                    vi->array = NullArray;
                    array_delete(array, po);
                }
                else
                    remove_non_marked(vi->array, po);
            }
        }
    }
}

DEFINEFN
int
psyco_simplify_array(vinfo_array_t *array, PsycoObject *po)
{
    /* We remove a run-time vinfo_t if it is not directly in 'array' and
       if it is not in the sub-vinfo_array_t of any virtual-time source. */

    /* First mark with a non-NULL value all run-time sources that must
       be kept. */
    int total;
    assert_cleared_tmp_marks(array);
    total = mark_to_keep(array, true);

    /* Remove all non-marked run-time sources */
    remove_non_marked(array, po);

    /* Done */
    return total;
}

static void
remove_non_compiletime(vinfo_t *v, PsycoObject *po)
{
    vinfo_array_t *array = v->array;
    int j, length = array->count, newlength = 0;
    for (j = 0; j < length; j++) {
        vinfo_t *vi = array->items[j];
        if (vi != NULL) {
            if (!is_compiletime(vi->source)) {
                array->items[j] = NULL;
                vinfo_decref(vi, po);
            }
            else
                newlength = j + 1;
        }
    }
    vinfo_array_shrink(po, v, newlength);
}

/*****************************************************************/
/***                Promotion and un-promotion                 ***/
/*****************************************************************/

/*****************************************************************/
/***   Promotion of a run-time variable into a fixed           ***/
/***   compile-time one                                        ***/
/*****************************************************************/

/* Implementation tactics */

/*
 A promotion's code buffers are in a chained list, with the most used
 items moving forward in the list. Ordering them as a binary search tree,
 the most used nodes moving up, is not implemented.
*/

/* Each value's code starts with this, just before its entry (idispatcher.h:
   PROMOTION_CASE_ENTRY) and then the code compiled for it. The
   megamorphic version (key -1) has no entry; a value sent there without
   code of its own (an alias, never listed) has an entry and a jump there. */
typedef struct rt_local_buf_s {
    struct rt_local_buf_s *next;
    long key;
    le_piece_t *piece;   /* the case's */
    le_piece_t *link_to; /* the piece its entry's jne goes to */
    unsigned char entry; /* the entry's size */
    char alias;
} rt_local_buf_t;
#define CASE_ENTRY(buf) ((code_t *)((buf) + 1))
/* the value's code, and the end of its entry's jne */
#define CASE_CODE(buf) (CASE_ENTRY(buf) + (buf)->entry)

struct rt_promotion_s { /* produced at compile time, read by the dispatcher */
    INTERNAL_PROMOTION_FIELDS

    parked_state_t state; /* before promotion, and the variable to promote */

    rt_local_buf_t *local_chained_list;
    /* the values in the chain, in order (idispatcher.h), and the piece
       the site's link goes to */
    rt_local_buf_t *chain[PROMOTION_CHAIN_MAX];
    le_piece_t *link_to;
    int forgotten; /* values whose code was freed (codemanager.c) */
    /* the times one of its cases was freed unused, and the last mark that
       counted one (codemanager.h, "Touch stubs") */
    unsigned char touch_frees;
    /* values compiled at the site now, by compiles not yet listed: a
       compile can lose the GIL to another thread's at the same site */
    unsigned char compiling;
    unsigned long touch_freed_at;
    unsigned char pflags; /* PFlag..., which do_promotion switches on */
    unsigned char tier;   /* compiled under (vcompiler.h:le_tier_t) */
#if LE_CODESTATS
    int cs_site; /* pycompiler.c, psyco_cs_promo_site */
#endif
};

/* this macro might be redefined below */
#define QUICK_LOOKUP_PROMOTION_VALUE(fs, value, result) \
    result = lookup_old_promotion_values(fs, value)

static code_t *
lookup_old_promotion_values(rt_promotion_t *fs, long value)
{
    rt_local_buf_t *prevbuf;
    if (fs->local_chained_list == NULL)
        return NULL; /* not found (list is empty) */

    /* 'fs->local_chained_list' points to the current head
       of the list, which we know is not what we are looking
       for because otherwise the CMP/JE instructions
       would have found it and we would not be here */
    /* XXX However, I've actually seen this failing once.  I couldn't make
       sense of the failure except by assuming that the CPU instruction
       cache was somehow out of date.  To cope for that case, see
       the XXX below... */
    /*extra_assert(fs->local_chained_list->key != value);*/

    prevbuf = fs->local_chained_list;
    while (1) {
        rt_local_buf_t *buf = prevbuf->next;
        if (buf == NULL)
            break; /* not found (list exhausted) */
        if (buf->key == value) {
            /* found inside the list, put it at the head */
            prevbuf->next = buf->next;
            buf->next = fs->local_chained_list;
            fs->local_chained_list = buf;
            LE_RELOC_SLOT(&prevbuf->next);
            LE_RELOC_SLOT(&buf->next);
            LE_RELOC_SLOT(&fs->local_chained_list);
            return CASE_CODE(buf);
        }
        prevbuf = buf;
    }
    /* XXX the following condition is normally impossible,
       but see the XXX above. */
    if (fs->local_chained_list->key == value)
        return CASE_CODE(fs->local_chained_list);
    return NULL;
}

static int quick_lookup_counter = 0;
#undef QUICK_LOOKUP_PROMOTION_VALUE
#define QUICK_LOOKUP_PROMOTION_VALUE(fs, value, res)              \
    do {                                                          \
        rt_local_buf_t *buf = (fs)->local_chained_list;           \
        if (buf == NULL) {                                        \
            res = NULL; /* not found (list is empty) */           \
        }                                                         \
        else if ((quick_lookup_counter -= 13) >= 0) {             \
            for (buf = buf->next; buf != NULL; buf = buf->next) { \
                if (buf->key == (value))                          \
                    return CASE_CODE(buf);                        \
            }                                                     \
            /* XXX workaround, see notes above about CPU cache */ \
            if ((fs)->local_chained_list->key == (value))         \
                return CASE_CODE((fs)->local_chained_list);       \
            res = NULL; /* not found */                           \
        }                                                         \
        else {                                                    \
            /* approximately once every 23 times, go through */   \
            /* the slower path that will move the item to    */   \
            /* the head of the search list if it is found.   */   \
            quick_lookup_counter += 307;                          \
            res = lookup_old_promotion_values(fs, value);         \
        }                                                         \
    } while (0)

/* whether 'key', a value of site fs, is a deprecated layout's */
#define DEPRECATED_LAYOUT(fs, key)                  \
    (((fs)->pflags & PFlagLayout) && (key) != -1 && \
     ((le_layout_t *)(key))->deprecated)

/* the values compiled at the site, freed or not; the megamorphic version
   (marker -1) is not one: at a static-type site it is made for the first
   heap type, and counting it would leave room for one static type fewer.
   Nor is a deprecated layout's. */
PSY_INLINE int
lookup_count_previous_values(rt_promotion_t *fs, rt_local_buf_t **megabuf)
{
    int result = fs->forgotten;
    rt_local_buf_t *buf = fs->local_chained_list;
    while (buf) {
        if (buf->key == -1) /* use (PyObject*)(-1) as a marker */
            *megabuf = buf;
        else if (!DEPRECATED_LAYOUT(fs, buf->key))
            result++;
        buf = buf->next;
    }
    return result;
}

static code_t *
promotion_case_code(rt_promotion_t *fs, long key);
static code_t *
do_promotion_internal_body(rt_promotion_t *fs, long key, source_known_t *sk);
/* 'flags' are the constant's: with SkFlagPyObj, 'key' is an object. Out
   of line, as sigsetjmp would slow its callers (eval_hook.c) */
static __attribute__((noinline)) code_t *
do_promotion_internal(rt_promotion_t *fs, long key, long flags)
{
    code_t *r;
    le_compile_guard_t g;
    le_piece_t *site_piece = le_compiler()->piece;
#if LE_CODESTATS
    psyco_cs_promo_begin(fs->cs_site, key, (flags & SkFlagPyObj) != 0);
#endif
    LE_COMPILE_BEGIN(LE_ENTER_PROMOTION);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) != 0) {
        rt_local_buf_t *megabuf = NULL;
        /* the last try would take the emergency reserve: the site's
           megamorphic version, if it has one, runs any object instead (at
           a site of longs, -1 is a value, not that version's mark) */
        fs->compiling--;
        if (g.tries == LE_GUARD_RETRIES && (flags & SkFlagPyObj))
            lookup_count_previous_values(fs, &megabuf);
        if (megabuf != NULL) {
            psyco_guard_pop(&g);
            r = CASE_CODE(megabuf);
            goto done;
        }
        psyco_guard_retry(&g); /* the parked state is still whole */
    }
    /* the value's code is a piece of its own, a case of the site */
    {
        LE_PIECE_ENTER(site_piece == NULL
                           ? NULL
                           : le_piece_begin(site_piece->x, site_piece));
        le_piece_set_case(key, (flags & SkFlagPyObj) != 0, fs, site_piece);
        if (flags & SkFlagPyObj)
            Py_INCREF((PyObject *)key);
        fs->compiling++;
        r = do_promotion_internal_body(fs, key, sk_new(key, flags));
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    fs->compiling--;
done:
    LE_COMPILE_END(LE_ENTER_PROMOTION);
    r = psyco_code_moved(r);
#if LE_CODESTATS
    psyco_cs_promo_end();
#endif
    return r;
}

static void
promotion_case_begin(rt_promotion_t *fs, rt_local_buf_t *buf, long key);
static code_t *
do_promotion_internal_body(rt_promotion_t *fs, long key, source_known_t *sk)
{
    code_t *start, *result;
    vinfo_t *v;
    PsycoObject *po = psyco_unpark(&fs->state, &v);
    mergepoint_t *mp;
    bool owned;
    le_stub_frame_made(po);

    /* fix the value of 'v' */
    CHKTIME(v->source, RunTime); /* from run-time to compile-time */
    owned = has_rtref(v->source);
#if REG_TOTAL > 0
    if (!RSOURCE_REG_IS_NONE(v->source)) {
        /* remove this value from 'po->regarray' */
        REG_NUMBER(po, RSOURCE_REG(v->source)) = NULL;
        SET_RUNTIME_REG_TO_NONE(v);
    }
#endif
    v->source = CompileTime_NewSk(sk);
    sk_mark_used(po, sk);
    /* compile from this new state, in which 'v' has been promoted to
       compile-time. */
    mp = psyco_exact_merge_point(po->pr.merge_points, po->pr.next_instr);

    start = psyco_code_open(&po->codelimit);
    {
        code_t *codeend;
        rt_local_buf_t *buf = (rt_local_buf_t *)start;
        code_t *code = (code_t *)(buf + 1);
        ALIGN_NO_FILL();
        buf = ((rt_local_buf_t *)code) - 1;
        promotion_case_begin(fs, buf, key);
        result = CASE_CODE(buf);

        po->code = insn_code_label(LE_CS_PROMO_COUNTER(result));
        /* a constant holds no run-time reference, so the one the value held
           is dropped on entry; the piece holds the object (sk_new) */
        if (owned)
            psyco_decref_c(po, (PyObject *)key);
        le_compiler()->keep_facts = true;
        psyco_park_offer(&fs->state, po);
        codeend = psyco_compile(po, mp, false);
        psyco_park_offer(NULL, NULL);
        le_compiler()->keep_facts = false;
        CLOSE_CODE("promotion", start, codeend);

        /* listed only once compiled; another compile may have listed the
           value meanwhile, and this one's code goes */
        if (le_compiler()->handoff_compile)
            return result;
        {
            code_t *listed = promotion_case_code(fs, key);
            if (listed != NULL) {
                psyco_guard_undo();
                return listed;
            }
        }
        buf->next = fs->local_chained_list;
        buf->key = key;
        fs->local_chained_list = buf;
        LE_RELOC_SLOT(&buf->next);
        LE_RELOC_SLOT(&fs->local_chained_list);
    }

    return result;
}

static code_t *
detected_megamorphic_body(rt_promotion_t *fs, bool interpret);
static __attribute__((noinline)) code_t *
detected_megamorphic_pyobj_site(rt_promotion_t *fs, bool interpret)
{
    code_t *r;
    le_compile_guard_t g;
#if LE_CODESTATS
    psyco_cs_promo_begin(fs->cs_site, -1, -1);
#endif
    LE_COMPILE_BEGIN(LE_ENTER_PROMOTION);
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) != 0)
        psyco_guard_retry(&g);
    {
        le_piece_t *site_piece = le_compiler()->piece;
        LE_PIECE_ENTER(site_piece == NULL
                           ? NULL
                           : le_piece_begin(site_piece->x, site_piece));
        r = detected_megamorphic_body(fs, interpret);
        LE_PIECE_LEAVE();
    }
    psyco_guard_pop(&g);
    LE_COMPILE_END(LE_ENTER_PROMOTION);
    r = psyco_code_moved(r);
#if LE_CODESTATS
    psyco_cs_promo_end();
#endif
    return r;
}

/* 'interpret': the site has no generic path, so the version goes on in
   ceval from the promoting instruction (psyco_interp_pyobj_promotion) */
static code_t *
detected_megamorphic_body(rt_promotion_t *fs, bool interpret)
{
    code_t *start, *result;
    vinfo_t *v;
    PsycoObject *po = psyco_unpark(&fs->state, &v);
    mergepoint_t *mp;
    le_stub_frame_made(po);

    /* mark 'v' as megamorphic */
    CHKTIME(v->source, RunTime);
    v->source |= RunTime_Megamorphic;
    po->pr.go_interpreted = interpret;
    /* compile from this new state, in which 'v' has been flagged */
    mp = psyco_exact_merge_point(po->pr.merge_points, po->pr.next_instr);

    start = psyco_code_open(&po->codelimit);
    {
        code_t *codeend;
        rt_local_buf_t *buf = (rt_local_buf_t *)start;
        code_t *code = (code_t *)(buf + 1);
        ALIGN_NO_FILL();
        result = code;
        buf = ((rt_local_buf_t *)code) - 1;
        memset(buf, 0, sizeof(*buf));
        buf->piece = le_compiler()->piece;

        po->code = insn_code_label(LE_CS_PROMO_COUNTER(result));
        le_compiler()->keep_facts = true;
        codeend = psyco_compile(po, mp, false);
        le_compiler()->keep_facts = false;
        CLOSE_CODE("megamorphic", start, codeend);

        if (le_compiler()->handoff_compile)
            return result;
        {
            code_t *listed = promotion_case_code(fs, -1);
            if (listed != NULL) {
                psyco_guard_undo();
                return listed;
            }
        }
        buf->next = fs->local_chained_list;
        buf->key = -1; /* use (PyObject*)(-1) as a marker */
        fs->local_chained_list = buf;
        LE_RELOC_SLOT(&buf->next);
        LE_RELOC_SLOT(&fs->local_chained_list);
    }

    return result;
}

/* the code compiled at the site for 'key', or NULL */
static code_t *
promotion_case_code(rt_promotion_t *fs, long key)
{
    rt_local_buf_t *buf;
    for (buf = fs->local_chained_list; buf != NULL; buf = buf->next)
        if (buf->key == key)
            return CASE_CODE(buf);
    return NULL;
}

/* The polymorphic inline cache (idispatcher.h). */
#define CHAIN_COUNT(fs) ((fs)->ncached > 0 ? (fs)->ncached - 1 : 0)

/* the piece the site is in */
static le_piece_t *
promotion_site_piece(rt_promotion_t *fs)
{
    return (((stub_record_t *)fs) - 1)->piece;
}

/* the site's megamorphic version, or NULL */
static rt_local_buf_t *
promotion_mega_buf(rt_promotion_t *fs)
{
    rt_local_buf_t *buf;
    for (buf = fs->local_chained_list; buf != NULL; buf = buf->next)
        if (buf->key == -1 && buf->entry == 0)
            return buf;
    return NULL;
}

static code_t *
promotion_mega_target(rt_promotion_t *fs)
{
    rt_local_buf_t *buf = promotion_mega_buf(fs);
    return buf != NULL ? CASE_CODE(buf) : NULL;
}

/* The case's entry, written by its compile at 'buf + 1', the start of its
   code, going on to the site's miss path until it is in the chain */
static void
promotion_case_begin(rt_promotion_t *fs, rt_local_buf_t *buf, long key)
{
    code_t *code = CASE_ENTRY(buf);
    le_piece_t *site = promotion_site_piece(fs);
    memset(buf, 0, sizeof(*buf));
    buf->key = key;
    buf->piece = le_compiler()->piece;
    le_trace_begin_simple_code(code);
    PROMOTION_CASE_ENTRY(fs->reg, key, fs->miss);
    le_trace_end_simple_code(code);
    buf->entry = (unsigned char)(code - CASE_ENTRY(buf));
    buf->link_to = site;
    le_edge_add(buf->piece, site, 1);
}

/* a value sent to the megamorphic version 'mega' without code of its own
   gets a piece holding its entry and a jump there; NULL with no memory */
static rt_local_buf_t *
promotion_alias_body(rt_promotion_t *fs, long value, rt_local_buf_t *mega)
{
    le_piece_t *site = promotion_site_piece(fs);
    code_t *limit, *start = psyco_code_open(&limit);
    code_t *code = start + sizeof(rt_local_buf_t);
    rt_local_buf_t *buf;
    ALIGN_NO_FILL();
    buf = ((rt_local_buf_t *)code) - 1;
    promotion_case_begin(fs, buf, value);
    buf->alias = 1;
    code = CASE_CODE(buf);
    le_trace_begin_simple_code(code);
    JUMP_TO(CASE_CODE(mega));
    le_trace_end_simple_code(code);
    le_edge_add(buf->piece, mega->piece, 0);
    /* only the chain's links hold it */
    le_edge_drop(site, buf->piece, 0);
    CLOSE_CODE("promotion", start, code);
    return buf;
}

static __attribute__((noinline)) rt_local_buf_t *
promotion_alias(rt_promotion_t *fs, long value, rt_local_buf_t *mega)
{
    le_compile_guard_t g;
    le_piece_t *site = promotion_site_piece(fs);
    rt_local_buf_t *volatile buf = NULL;
    if (site == NULL)
        return NULL; /* nothing to link it from would hold it */
    {
        LE_COMPILE_BEGIN(LE_ENTER_PROMOTION);
        psyco_guard_push(&g);
        if (sigsetjmp(g.env, 0) == 0) {
            LE_PIECE_ENTER(le_piece_begin(site->x, site));
            if (le_compiler()->piece != site)
                buf = promotion_alias_body(fs, value, mega);
            LE_PIECE_LEAVE();
        }
        psyco_guard_pop(&g);
        LE_COMPILE_END(LE_ENTER_PROMOTION);
    }
    if (buf == NULL)
        return NULL;
    return ((rt_local_buf_t *)psyco_code_moved(CASE_ENTRY(buf))) - 1;
}

/* the chain's node for 'value', whose code is 'target', or NULL */
static rt_local_buf_t *
promotion_node(rt_promotion_t *fs, long value, code_t *target)
{
    rt_local_buf_t *buf, *mega;
    int i;
    for (buf = fs->local_chained_list; buf != NULL; buf = buf->next)
        if (buf->key == value && buf->entry != 0 && CASE_CODE(buf) == target)
            return buf;
    for (i = 0; i < CHAIN_COUNT(fs); i++)
        if (fs->chain[i]->alias && fs->chain[i]->key == value)
            return fs->chain[i];
    mega = promotion_mega_buf(fs);
    if (mega != NULL && target == CASE_CODE(mega))
        return promotion_alias(fs, value, mega);
    return NULL;
}

/* where a node's code goes on for its value */
static code_t *
node_target(rt_promotion_t *fs, rt_local_buf_t *buf)
{
    return buf->alias ? promotion_mega_target(fs) : CASE_CODE(buf);
}

/* the jump whose rel32 ends at 'end', in the piece 'from', whose edge goes
   to '*to', goes to 'target' in the piece 'piece' */
static void
link_point(code_t *end, le_piece_t *from, le_piece_t **to, code_t *target,
           le_piece_t *piece)
{
    if (le_jump_target(end) != target)
        le_patch_rel32(end, target);
    if (*to != piece) {
        le_edge_add(from, piece, 1);
        le_edge_drop(from, *to, 1);
        *to = piece;
    }
}

/* the values the cache holds, the inline one first */
typedef struct {
    long value;
    code_t *target;
    rt_local_buf_t *node; /* in the chain, or NULL */
} cache_item_t;

static int
promotion_cache_get(rt_promotion_t *fs, cache_item_t *items)
{
    int i, n = 0;
    if (fs->ncached > 0) {
        ipromotion_read_entry(fs->jump_if_equal_code, &items[0].value,
                              &items[0].target);
        items[0].node = NULL;
        n = 1;
    }
    for (i = 0; i < CHAIN_COUNT(fs); i++, n++) {
        items[n].node = fs->chain[i];
        items[n].value = fs->chain[i]->key;
        items[n].target = node_target(fs, fs->chain[i]);
    }
    return n;
}

/* the cache holds 'items': the first inline, the others' nodes linked in
   order, and those that left the chain go to the miss path */
static void
promotion_cache_set(rt_promotion_t *fs, cache_item_t *items, int n)
{
    le_piece_t *site = promotion_site_piece(fs);
    rt_local_buf_t *chain[PROMOTION_CHAIN_MAX];
    rt_local_buf_t *mega;
    code_t *end, *link = fs->miss;
    le_piece_t *from = site, **to = &fs->link_to;
    int i, j, m = 0;
    for (i = 1; i < n; i++)
        if (items[i].node != NULL && m < PROMOTION_CHAIN_MAX)
            chain[m++] = items[i].node;
    for (i = 0; i < CHAIN_COUNT(fs); i++) {
        rt_local_buf_t *b = fs->chain[i];
        for (j = 0; j < m && chain[j] != b; j++);
        if (j == m)
            link_point(CASE_CODE(b), b->piece, &b->link_to, fs->miss, site);
    }
    if (n == 0)
        ipromotion_update_entry(
            fs->jump_if_equal_code, 0,
            fs->jump_if_equal_code + ENTRY_SIZE(fs->jump_if_equal_code));
    else
        ipromotion_update_entry(fs->jump_if_equal_code, items[0].value,
                                items[0].target);
    for (i = 0; i < m; i++) {
        link_point(link, from, to, CASE_ENTRY(chain[i]), chain[i]->piece);
        fs->chain[i] = chain[i];
        LE_RELOC_SLOT(&fs->chain[i]);
        link = CASE_CODE(chain[i]);
        from = chain[i]->piece;
        to = &chain[i]->link_to;
    }
    for (; i < PROMOTION_CHAIN_MAX; i++) fs->chain[i] = NULL;
    end = fs->miss;
    mega = promotion_mega_buf(fs);
    if (fs->fallback != NULL)
        end = fs->fallback;
    link_point(link, from, to, end,
               end == fs->miss ? site
               : mega != NULL  ? mega->piece
                               : NULL);
    fs->ncached = (unsigned char)(n > 0 ? 1 + m : 0);
}

/* the site jumps to 'target' when it sees 'value'. A full cache gives the
   slot of a value sent to the megamorphic version (a heap type at a
   static-type site) to a value with code of its own, and never the
   reverse: the evicted value would otherwise enter C at each run, or, once
   the chain ends in the megamorphic version, run that instead of its code
   (seen in a shapes benchmark). */
static void
promotion_cache_add(rt_promotion_t *fs, long value, code_t *target)
{
    cache_item_t items[1 + PROMOTION_CHAIN_MAX];
    int i, n;
    /* back in the cache: no longer armed */
    if (le_compiler()->piece != NULL && le_compiler()->piece->narmed > 0)
        le_case_touch(fs, value);
    n = promotion_cache_get(fs, items);
    if (n < 1 + PROMOTION_CHAIN_MAX)
        i = n++;
    else {
        /* full */
        code_t *mega = promotion_mega_target(fs);
        for (i = 0; mega != NULL && i < n && items[i].target != mega; i++);
        if (mega == NULL || i == n) {
            if (target == mega)
                return; /* every slot holds a value with code of its own */
            i = n - 1;
        }
    }
    items[i].value = value;
    items[i].target = target;
    items[i].node = NULL;
    if (i > 0 && (items[i].node = promotion_node(fs, value, target)) == NULL)
        return;
    promotion_cache_set(fs, items, n);
}

/* the site will compile no more values: every value the cache doesn't hold
   goes to 'mega' without entering C. The cache is first refilled with the
   values compiled here (at most MEGAMORPHIC_MAX, which it has room for),
   the most recently used inline, so that none of them runs the megamorphic
   version because a full cache had evicted it. */
static void
promotion_cache_fallback(rt_promotion_t *fs, code_t *mega)
{
    if (fs->fallback == NULL) {
        cache_item_t items[1 + PROMOTION_CHAIN_MAX];
        rt_local_buf_t *buf;
        int n = 0;
        fs->fallback = mega;
        LE_RELOC_SLOT(&fs->fallback);
        for (buf = fs->local_chained_list; buf != NULL; buf = buf->next)
            if (buf->key != -1) {
                extra_assert(n < 1 + PROMOTION_CHAIN_MAX);
                if (n < 1 + PROMOTION_CHAIN_MAX) {
                    if (le_compiler()->piece != NULL &&
                        le_compiler()->piece->narmed > 0)
                        le_case_touch(fs, buf->key);
                    items[n].value = buf->key;
                    items[n].target = CASE_CODE(buf);
                    items[n].node = buf;
                    n++;
                }
            }
        promotion_cache_set(fs, items, n);
    }
}

/* the cache no longer holds 'key': the values after it move up */
static void
promotion_cache_forget(rt_promotion_t *fs, long key)
{
    cache_item_t items[1 + PROMOTION_CHAIN_MAX];
    int i, m = 0, n = promotion_cache_get(fs, items);
    for (i = 0; i < n; i++)
        if (items[i].value != key)
            items[m++] = items[i];
    if (m < n)
        promotion_cache_set(fs, items, m);
}

/* the versions of deprecated layouts at layout site fs dropped, as a
   current layout's is added in their place: nothing enters them again (a
   block of one moves first, compact.h:le_block_move) */
static void
promotion_drop_deprecated(rt_promotion_t *fs)
{
    rt_local_buf_t **p = &fs->local_chained_list;
    while (*p != NULL) {
        long key = (*p)->key;
        if (DEPRECATED_LAYOUT(fs, key)) {
            *p = (*p)->next;
            LE_RELOC_SLOT(p);
            promotion_cache_forget(fs, key);
            le_case_drop(fs, key);
        }
        else
            p = &(*p)->next;
    }
}

/* a value the site's inline cache doesn't hold: its code, compiled now if
   the list has none, unless the site's flags (PFlag...) send it to the
   megamorphic version. At a static-type site a value that is not a static
   type goes there without being made a constant; that version is valid for
   any value, so the cache may point to it even if the object dies and its
   address is reused, and one that finds the cache full ends the site's
   values as one past MEGAMORPHIC_MAX does, rather than making a piece for
   each value it evicts. At a fused site a value past MEGAMORPHIC_MAX stops the
   generator expression's fusing. */
static code_t *
do_promotion(rt_promotion_t *fs, long key)
{
    int pflags = fs->pflags;
    code_t *result;
#if LE_CODESTATS
    psyco_cs_promo_miss(fs->cs_site);
#endif
    /* compiled again for a hand-off: as the value's own case, or as the
       site's megamorphic version where the value has none */
    if (le_compiler()->handoff_compile)
        return promotion_case_code(fs, key) == NULL &&
                       (pflags & PFlagMegamorphic)
                   ? detected_megamorphic_pyobj_site(
                         fs, (pflags & PFlagInterpret) != 0)
                   : do_promotion_internal(fs, key,
                                           (pflags & PFlagPyObj)
                                               ? SkFlagFixed | SkFlagPyObj
                                               : SkFlagFixed);
    if (le_compiler()->piece != NULL && le_compiler()->piece->narmed > 0 &&
        le_case_touch(fs, key) &&
        (result = promotion_case_code(fs, key)) != NULL) {
        promotion_cache_add(fs, key, result);
        return result;
    }
    QUICK_LOOKUP_PROMOTION_VALUE(fs, key, result);
    if (result == NULL && (pflags & PFlagLayout) &&
        !DEPRECATED_LAYOUT(fs, key))
        promotion_drop_deprecated(fs);
    if (result == NULL) {
        rt_local_buf_t *megabuf = NULL;
        bool past_max =
            (pflags & (PFlagMegamorphic | PFlagFused)) &&
            lookup_count_previous_values(fs, &megabuf) + fs->compiling >=
                le_tiers[fs->tier].megamorphic;
        bool not_static_type =
            (pflags & PFlagStaticType) &&
            (!LE_TYPE_CHECK((PyObject *)key) ||
             (((PyTypeObject *)key)->tp_flags & Py_TPFLAGS_HEAPTYPE));
        if (past_max && (pflags & PFlagFused)) {
            parked_state_t *ps = &fs->state;
            co_report_t *mps = ps->live != NULL ? ps->live->pr.merge_points
                                                : ps->merge_points;
            *psyco_fuse_stopped(mps) = 1;
        }
        if ((pflags & PFlagMegamorphic) && (past_max || not_static_type)) {
            if (megabuf != NULL)
                result = CASE_CODE(megabuf);
            else
                result = detected_megamorphic_pyobj_site(
                    fs, (pflags & PFlagInterpret) != 0);
            /* a value sent there that finds the cache full would evict
               another: the site has seen more values than it holds */
            if (past_max || fs->ncached == 1 + PROMOTION_CHAIN_MAX) {
                /* from now on every new value goes there */
                promotion_cache_fallback(fs, result);
                return result;
            }
        }
        else
            result = do_promotion_internal(fs, key,
                                           (pflags & PFlagPyObj)
                                               ? SkFlagFixed | SkFlagPyObj
                                               : SkFlagFixed);
    }
    promotion_cache_add(fs, key, result);
    return result;
}

DEFINEFN void
psyco_promotion_forget(void *site, long key)
{
    rt_promotion_t *fs = (rt_promotion_t *)site;
    rt_local_buf_t **p;
    for (p = &fs->local_chained_list; *p != NULL; p = &(*p)->next)
        if ((*p)->key == key) {
            *p = (*p)->next;
            LE_RELOC_SLOT(p);
            fs->forgotten++;
            promotion_cache_forget(fs, key);
            return;
        }
}

DEFINEFN bool
psyco_promotion_arm(void *site, long key)
{
    rt_promotion_t *fs = (rt_promotion_t *)site;
    /* past a fallback, a value the cache misses never asks do_promotion */
    if (fs->fallback != NULL || promotion_case_code(fs, key) == NULL)
        return false;
    promotion_cache_forget(fs, key);
    return true;
}

DEFINEFN void
psyco_promotion_touch_free(void *site, long key)
{
    rt_promotion_t *fs = (rt_promotion_t *)site;
    rt_local_buf_t **p;
    for (p = &fs->local_chained_list; *p != NULL; p = &(*p)->next)
        if ((*p)->key == key) {
            /* counted as a dead value's is, so that a site whose values
               keep changing still goes megamorphic */
            *p = (*p)->next;
            LE_RELOC_SLOT(p);
            fs->forgotten++;
            promotion_cache_forget(fs, key);
            break;
        }
    /* once for the cases one mark frees */
    if (fs->touch_freed_at != le_marks) {
        if (fs->touch_frees < UCHAR_MAX)
            fs->touch_frees++;
        fs->touch_freed_at = le_marks;
    }
}

DEFINEFN int
psyco_promotion_touch_frees(void *site)
{
    return ((rt_promotion_t *)site)->touch_frees;
}

/* the site's state, when its piece is freed */
static void
promotion_release(void *closure)
{
    psyco_park_release(&((rt_promotion_t *)closure)->state);
}

DEFINEFN
code_t *
psyco_finish_promotion(PsycoObject *po, vinfo_t *fix, int pflags)
{
    rt_promotion_t *fs;
    code_t *code;

    /* a promotion ends the block, so a replay stops before one; were it not
       so, its record would outlive the replay */
    extra_assert(!is_respawning(po));
    /* we remove the non-compile-time array values from 'fix' */
    if (fix->array != NullArray)
        remove_non_compiletime(fix, po);
    switch (pflags) {
        case 0:
        case PFlagMegamorphic:
        case PFlagPyObj:
        case PFlagPyObj | PFlagMegamorphic:
        case PFlagPyObj | PFlagMegamorphic | PFlagStaticType:
        case PFlagPyObj | PFlagMegamorphic | PFlagInterpret:
        case PFlagPyObj | PFlagFused:
        case PFlagMegamorphic | PFlagLayout:
            break;
        default:
            psyco_fatal_msg("bad pflags");
            return NULL;
    }
#if LE_CODESTATS
    code_t *cs_start = po->code;
#endif
    fs = (rt_promotion_t *)ipromotion_finish(po, fix, &do_promotion,
                                             sizeof(rt_promotion_t));
#if LE_CODESTATS
    fs->cs_site = psyco_cs_promo_site(po, pflags, po->code - cs_start);
#endif

    /* fill in the constant structure that 'do_promotion' will get as parameter
     */
    clear_tmp_marks(&po->vlocals);
    psyco_assert_coherent(po);
    fs->local_chained_list = NULL;
    fs->forgotten = 0;
    fs->pflags = pflags;
    fs->tier = po->pr.tier;
    psyco_stub_set_release(fs, &promotion_release);
    code = po->code;
    psyco_park(&fs->state, po, fix);
    return code;
}

/*****************************************************************/
/***   Un-Promotion from non-fixed compile-time into run-time  ***/

static void
array_remove_vinfo(vinfo_array_t *array, vinfo_t *vi)
{
    int i = array->count;
    while (i--) {
        vinfo_t *a = array->items[i];
        if (a != NULL) {
            if (a == vi) {
                extra_assert(a->refcount > 1);
                vinfo_decref(a, NULL); /* other references expected */
                array->items[i] = NULL;
            }
            else if (a->array != NullArray)
                array_remove_vinfo(a->array, vi);
        }
    }
}

static void
array_remove_inside_ct(vinfo_array_t *array, vinfo_t *vi)
{
    int i = array->count;
    while (i--) {
        vinfo_t *a = array->items[i];
        if (a != NULL && a->array != NullArray) {
            if (is_compiletime(a->source))
                array_remove_vinfo(a->array, vi);
            else
                array_remove_inside_ct(a->array, vi);
        }
    }
}

DEFINEFN
void
psyco_unfix(PsycoObject *po, vinfo_t *vi)
{
    /* Convert 'vi' from compile-time to run-time variable. */
    vinfo_t *newvi;
    source_known_t *sk;
    if (PsycoInstance_IsCompact(vi)) {
        /* a block joining a real object (compact_joins_real); what the
           merge point keeps borrows nothing (vcompiler.c:psyco_compile),
           so making it real can't fail */
        bool ok = compute_vinfo(vi, po);
        psyco_assert(ok);
        return;
    }
    CHKTIME(vi->source, CompileTime);

    /* forget all sub-items of the compile-time 'vi',
       which should all be compile-time */
    if (vi->array != NullArray) {
        array_delete(vi->array, po);
        vi->array = NullArray;
    }

    /* A particular case that *does* occur:
       'vi' was always selected as a compile-time vinfo_t not within
       another compile-time vinfo_t's subarray; but it could
       actually appear more than once in po->vlocals, and another
       occurrence could be inside another compile-time vinfo_t.
       As compile-time vinfo_ts are not allowed to contain anything
       but compile-time vinfo_ts, unfixing 'vi' would break it.
       In this situation we remove the faulty occurrences. */
    if (vi->refcount > 1)
        array_remove_inside_ct(&po->vlocals, vi);
    assert_array_contains_nonct(&po->vlocals, vi);

    newvi = make_runtime_copy(po, vi);
    /* make_runtime_copy() never fails for compile-time sources */
    extra_assert(newvi != NULL);

    /* release 'vi->source' and move 'newvi->source' into it. SkFlagPyObj
       stays: the object is never released (code holds its address and
       the piece holds the object while the code lives), and the
       source_known_t may be shared with a snapshot or a callee's frame,
       whose constant it still is */
    sk = CompileTime_Get(vi->source);
    {
        /* the fixed 0 is an unbound local: it becomes one that may be
           unbound, owning its reference, as a bound one would (NULL owns
           nothing) */
        bool unbound = sk->value == 0 && (sk->refcount1_flags & SkFlagFixed);
        sk_decref(sk);
        vinfo_move(po, vi, newvi);
        if (unbound)
            vi->source = add_rtref(vi->source) | RunTime_MaybeNull;
    }
}
