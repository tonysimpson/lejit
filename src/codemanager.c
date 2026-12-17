#include "codemanager.h"
#include "returns.h"
#include "segments.h"
#include "compact.h"
#include "generators.h"
#include "Python/pyruntime.h"
#include "mergepoints.h"
#include <time.h>
#include <pthread.h>
#include "platform.h"
#include "mechanisms/exc.h"
#include <ipyencoding.h>

/* a record is counted once a piece of its holds a reference
   (le_piece_keep), for the scan (codemanager.c, "Finding what code is
   garbage") */
static void
le_records_track(le_code_extra_t *x);
static void
code_written_add(long n);
typedef struct open_extent_s open_extent_t;
static void
room_close(open_extent_t *x, code_t *code, le_return_site_t *site);
static void
room_keep(le_return_site_t *site, le_piece_t *owner, code_t *code,
          code_t *end);
static void
piece_give_back(le_piece_t *p, code_t *start, code_t *end);
/* less than this left unused at the end of a chunk stays with its piece,
   so that the free list doesn't fill with holes too small to use */
#define GIVE_BACK_MIN 64

/*** Executable memory ***/

/* Machine code is written into extents of executable memory, mapped
   REGION_SIZE at a time (platform.c). An extent is
   - free: in free_ext, sorted by address and coalesced; unaddressable
     under AddressSanitizer (LE_POISON), since only LeJIT's C code is checked,
     not the code it emits;
   - open: being written (psyco_code_open), in its thread's open extents
   (le_compiler_t) with the piece that was current when it was opened. Its
   writer has a limit GUARANTEED_MINIMUM before its end (psyco.h);
   - held: closed, the part written held by that piece (p->extents), and
     free again when the piece is freed, the pages wholly free then given
     back to the system; with no piece current, kept for good.
   An open extent is the whole free extent it was taken from, up to
   EXTENT_MAX, and closing it (psyco_code_close) frees what wasn't written,
   so while nothing is freed code is laid out one block after another, as
   by a bump allocator. psyco_code_continue closes one with a jump to a new
   one; psyco_code_take hands out an owned piece at once.
   An abandoned compile's open extents go to their pieces whole, unused
   (psyco_guard_abandon). */
typedef struct {
    code_t *start, *end;
} extent_t;

static extent_t *free_ext = NULL;
static int nfree = 0, freecap = 0;

/* each thread's open extents are its le_compiler_t's */
struct open_extent_s {
    code_t *start, *end;
    le_piece_t *piece;
    /* the call records written down from 'end' (psyco_code_record): the
       lowest, or 'end' while there are none */
    code_t *records;
    /* the jump psyco_code_continue wrote into it, from 'jump' to
       'jump_end', or NULL */
    code_t *jump, *jump_end;
    /* a room kept for a call's inline code (psyco_code_open_room), and
       the piece that holds it already */
    bool room;
    le_piece_t *room_piece;
};

/* less than this left unused at the end of a chunk stays with its piece,
   so that the free list doesn't fill with holes too small to use */
#define GIVE_BACK_MIN 64

/* executable memory is mapped this much at a time */
#define REGION_SIZE (32 * 1024 * 1024)
/* an open extent with less room than this is full: what is left of it
   stays with the code before it. Its limit leaves RECORDS_ROOM too. */
#define EXTENT_MIN (BUFFER_MARGIN + 2 * GUARANTEED_MINIMUM + RECORDS_ROOM)
#if ALL_CHECKS && defined(LE_SMALL_EXTENTS)
/* a checked build with CPPFLAGS=-DLE_SMALL_EXTENTS opens small extents, so
   that compiled code crosses an extent's limit often: twice the smallest,
   so that what a short compile leaves is still freed */
#define EXTENT_PREFERRED (2 * EXTENT_MIN)
#define EXTENT_MAX (2 * EXTENT_MIN)
#else
/* a compile prefers an extent this large, so that it doesn't pause soon */
#define EXTENT_PREFERRED 16384
/* and takes no more than this, so that the few extents written at once
   (codemanager.h:OPEN_EXTENTS_MAX) share the first pages of one free
   extent instead of each taking the whole free tail and making the next
   one map a new region: under transparent huge pages every region touched
   costs at least 2 MB of RSS */
#define EXTENT_MAX (256 * 1024)
#endif

/* false if there was no room to list it: it is then never used again, so
   that freeing never fails */
static bool
free_insert(code_t *start, code_t *end)
{
    int lo = 0, hi = nfree;
    LE_POISON(start, end - start);
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (free_ext[mid].start < start)
            lo = mid + 1;
        else
            hi = mid;
    }
    extra_assert(lo == nfree || end <= free_ext[lo].start);
    extra_assert(lo == 0 || free_ext[lo - 1].end <= start);
    if (lo > 0 && free_ext[lo - 1].end == start) {
        free_ext[lo - 1].end = end;
        if (lo < nfree && free_ext[lo].start == end) {
            free_ext[lo - 1].end = free_ext[lo].end;
            memmove(free_ext + lo, free_ext + lo + 1,
                    (nfree - lo - 1) * sizeof(extent_t));
            nfree--;
        }
        return true;
    }
    if (lo < nfree && free_ext[lo].start == end) {
        free_ext[lo].start = start;
        return true;
    }
    if (LE_FAIL(LE_FAIL_FREELIST))
        return false;
    if (le_grow(&free_ext, &freecap, nfree + 1, 64, sizeof *free_ext) < 0)
        return false;
    memmove(free_ext + lo + 1, free_ext + lo, (nfree - lo) * sizeof(extent_t));
    free_ext[lo].start = start;
    free_ext[lo].end = end;
    nfree++;
    return true;
}

/* gives back the pages of the free extent holding [start, end), freed just
   now, that lie wholly in it and touch [start, end): those of its other
   pages were given back when they were freed, or never touched */
static void
free_release_pages(code_t *start, code_t *end)
{
    uintptr_t page = (uintptr_t)psyco_page_size();
    int lo = 0, hi = nfree;
    uintptr_t from, to;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (free_ext[mid].end <= start)
            lo = mid + 1;
        else
            hi = mid;
    }
    extra_assert(lo < nfree && free_ext[lo].start <= start &&
                 end <= free_ext[lo].end);
    from = ((uintptr_t)free_ext[lo].start + page - 1) & ~(page - 1);
    to = (uintptr_t)free_ext[lo].end & ~(page - 1);
    if (from < ((uintptr_t)start & ~(page - 1)))
        from = (uintptr_t)start & ~(page - 1);
    if (to > (((uintptr_t)end + page - 1) & ~(page - 1)))
        to = ((uintptr_t)end + page - 1) & ~(page - 1);
    if (from >= to)
        return;
    psyco_release_pages((void *)from, (long)(to - from));
#if ALL_CHECKS
    /* zeroed pages again, so that a stale jump still traps */
    LE_UNPOISON((void *)from, to - from);
    memset((void *)from, 0xCC, to - from);
    LE_POISON((void *)from, to - from);
#endif
}

/* Regions lie wherever the kernel puts them, so a rel32 jump may not reach
   its target. Such a jump goes to a far jump to it (x64/iprocessor.c:
   psyco_write_far_jump) in an island within its reach: ISLAND_SIZE bytes
   at the end of each region, and more taken from the end of a free extent
   when those are full, all kept for good, since a far jump is never
   changed or freed. One far jump serves every jump to its target in reach
   of it. */
#define ISLAND_SIZE (64 * 1024)
static extent_t *regions = NULL, *islands = NULL; /* island: start is free */
static int nregions = 0, nislands = 0;
static le_addrmap_t far_jumps; /* target -> its latest far jump */

/* the region mapped at 'p' is LeJIT's */
static void
region_add(char *p)
{
    extent_t *r;
    r = PyMem_Realloc(regions, (nregions + 1) * sizeof(extent_t));
    if (r == NULL)
        OUT_OF_MEMORY();
    regions = r;
    r = PyMem_Realloc(islands, (nislands + 1) * sizeof(extent_t));
    if (r == NULL)
        OUT_OF_MEMORY();
    islands = r;
    regions[nregions].start = (code_t *)p;
    regions[nregions++].end = (code_t *)p + REGION_SIZE;
    islands[nislands].start = (code_t *)p + REGION_SIZE - ISLAND_SIZE;
    islands[nislands++].end = (code_t *)p + REGION_SIZE;
    LE_LSAN_ROOT(p, REGION_SIZE);
    if (!free_insert((code_t *)p, (code_t *)p + REGION_SIZE - ISLAND_SIZE))
        OUT_OF_MEMORY();
}

/* a new region, anywhere */
static void
map_region(void)
{
    char *p = NULL;
    if (psyco_allocate_executable_buffer(REGION_SIZE, &p) < REGION_SIZE)
        OUT_OF_MEMORY();
    region_add(p);
}

DEFINEFN bool
psyco_in_code_regions(const void *p)
{
    int r;
    for (r = 0; r < nregions; r++)
        if ((const void *)regions[r].start <= p &&
            p < (const void *)regions[r].end)
            return true;
    return false;
}

static int
amap_reserve(le_addrmap_t *m);
static void *
amap_get(le_addrmap_t *m, void *key);
static void
amap_put(le_addrmap_t *m, void *key, void *val);
static void
amap_remove(le_addrmap_t *m, void *key);

/* both ends of [start, end) are in reach of a jump ending at 'from' */
#define REACHES(from, start, end) \
    (FITS_IN_32BITS((start) - (from)) && FITS_IN_32BITS((end) - (from)))

/* an island with room for a far jump in reach of 'from', or -1 */
static int
island_find(code_t *from)
{
    int i, k;
    for (k = 0; k < nislands; k++)
        if (islands[k].end - islands[k].start >= SIZE_OF_FAR_JUMP_ANYWHERE &&
            REACHES(from, islands[k].start, islands[k].end))
            return k;
    for (i = nfree; i--;)
        if (free_ext[i].end - free_ext[i].start >= ISLAND_SIZE &&
            REACHES(from, free_ext[i].end - ISLAND_SIZE, free_ext[i].end)) {
            extent_t *n =
                PyMem_Realloc(islands, (nislands + 1) * sizeof(extent_t));
            if (n == NULL)
                return -1;
            islands = n;
            free_ext[i].end -= ISLAND_SIZE;
            islands[nislands].start = free_ext[i].end;
            islands[nislands].end = free_ext[i].end + ISLAND_SIZE;
            LE_UNPOISON(islands[nislands].start, ISLAND_SIZE);
            return nislands++;
        }
    return -1;
}

/* how far, in regions, a new region's place is looked for either side
   of a jump: its island stays in the jump's reach */
#define REACH_REGIONS 48

/* a new region whose island is in reach of a jump ending at 'from': the
   address asked for is only a hint, taken if nothing is mapped there, so
   places either side of 'from' are tried in turn. Nothing if none is
   free. */
static void
map_region_in_reach(code_t *from)
{
    uintptr_t base = (uintptr_t)from & ~(uintptr_t)(REGION_SIZE - 1);
    int k;
    for (k = 0; k < 2 * REACH_REGIONS; k++) {
        long step = k % 2 == 0 ? k / 2 + 1 : -(k / 2 + 1);
        char *p = (char *)(base + step * (intptr_t)REGION_SIZE);
        if (psyco_allocate_executable_buffer(REGION_SIZE, &p) < REGION_SIZE)
            return;
        if (REACHES(from, (code_t *)p + REGION_SIZE - ISLAND_SIZE,
                    (code_t *)p + REGION_SIZE)) {
            region_add(p);
            return;
        }
        psyco_unmap_reserve(p, REGION_SIZE);
    }
}

DEFINEFN code_t *
psyco_code_far_jump(code_t *end, code_t *target)
{
    code_t *j;
    int i, r;
    for (r = 0; r < nregions; r++)
        if (regions[r].start <= end && end <= regions[r].end)
            break;
    if (r == nregions)
        /* not in executable memory (a throwaway buffer): never run */
        return target;
    j = amap_get(&far_jumps, target);
    if (j != NULL && FITS_IN_32BITS(j - end))
        return j;
    if ((i = island_find(end)) < 0) {
        /* none in reach has room: a new region in reach */
        map_region_in_reach(end);
        if ((i = island_find(end)) < 0)
            OUT_OF_MEMORY();
    }
    if (amap_reserve(&far_jumps) < 0)
        OUT_OF_MEMORY();
    j = islands[i].start;
    islands[i].start = psyco_write_far_jump(j, target);
    amap_remove(&far_jumps, target);
    amap_put(&far_jumps, target, j);
    return j;
}

/* the first free extent of at least 'n' bytes, or -1 */
static int
free_find(size_t n)
{
    int i;
    for (i = 0; i < nfree; i++)
        if ((size_t)(free_ext[i].end - free_ext[i].start) >= n)
            return i;
    return -1;
}

/*** The emergency reserve ***/

/* A compile entered from compiled code (a pause, respawn or promotion) must
   finish, as the code can't go back to the interpreter or raise without
   it. Memory is held back for it: released just before such a compile's
   last try (psyco_guard_retry), so that the try can allocate when memory
   has run out for good, and taken again by a later compile once memory
   allows. RESERVE_SIZE covers a new pymalloc arena (1 MB), a new piece of
   malloc's heap (1 MB) and what one compile allocates (under 0.5 MB in
   all but one of the pyperformance benchmarks on 3.10; unpack_sequence's
   largest needed 2.5 MB). Its code needed at most 170 kB there: the
   reserve holds SPARE_CODE_SIZE at the end of a free extent too, for when
   no new region can be mapped. */
#define RESERVE_SIZE (4 * 1024 * 1024)
#define SPARE_CODE_SIZE (1024 * 1024)
static void *reserve = NULL;
static code_t *spare_code = NULL;

static void
reserve_refill(void)
{
    int i;
    if (reserve == NULL)
        reserve = psyco_map_reserve(RESERVE_SIZE);
    if (spare_code == NULL && (i = free_find(SPARE_CODE_SIZE + 1)) >= 0) {
        free_ext[i].end -= SPARE_CODE_SIZE;
        spare_code = free_ext[i].end;
    }
}

static void
reserve_release(void)
{
    if (reserve != NULL) {
        psyco_unmap_reserve(reserve, RESERVE_SIZE);
        reserve = NULL;
    }
    if (spare_code != NULL) {
        free_insert(spare_code, spare_code + SPARE_CODE_SIZE);
        spare_code = NULL;
    }
}

static code_t *
take_extent(size_t want, size_t need, code_t **end)
{
    int i = free_find(want);
    code_t *start;
    if (i < 0 && need < want)
        i = free_find(need);
    if (i < 0) {
        map_region();
        i = free_find(need);
        psyco_assert(i >= 0);
    }
    start = free_ext[i].start;
    *end = free_ext[i].end;
    memmove(free_ext + i, free_ext + i + 1,
            (nfree - i - 1) * sizeof(extent_t));
    nfree--;
    LE_UNPOISON(start, *end - start);
    return start;
}

#if ALL_CHECKS
/* code was written, patched or freed since edges_check last ran: a
   program calling gc.collect() often marks far more often than that */
static bool edges_changed = true;
static void
made_add(le_piece_t *o, code_t *start, code_t *end);
static void
made_cut(le_piece_t *o, code_t *start, code_t *end);
#else
#define made_add(o, start, end) ((void)0)
#define made_cut(o, start, end) ((void)0)
#endif

static void
piece_add_extent(le_piece_t *o, code_t *start, code_t *end)
{
    le_code_bytes_live += end - start;
    code_written_add(end - start);
#if ALL_CHECKS
    edges_changed = true;
#endif
    if (o == NULL)
        return; /* kept for good */
    if (o->nextents > 0 && o->extents[o->nextents - 1].end == start) {
        o->extents[o->nextents - 1].end = end;
        made_add(o, start, end);
        return;
    }
    if (le_grow(&o->extents, &o->extentscap, o->nextents + 1, 2,
                sizeof *o->extents) < 0)
        return; /* out of memory: kept for good, as an abandoned
                   compile must not run out again */
    o->extents[o->nextents].start = start;
    o->extents[o->nextents].end = end;
    o->nextents++;
    made_add(o, start, end);
}

#if ALL_CHECKS
DEFINEVAR long psyco_stat_code_buffers = 0;
#endif
#if ALL_CHECKS || LE_CODESTATS
DEFINEVAR long psyco_stat_code_bytes = 0;
#endif

static code_t *
open_extent(code_t **limit)
{
    le_compiler_t *c = le_compiler();
    code_t *start, *end;
    start = take_extent(EXTENT_PREFERRED, EXTENT_MIN, &end);
    if (end - start > EXTENT_MAX) {
        free_insert(start + EXTENT_MAX, end);
        end = start + EXTENT_MAX;
    }
    if (le_grow_raw(&c->open_ext, &c->opencap, c->nopen + 1, 16,
                    sizeof *c->open_ext) < 0)
        OUT_OF_MEMORY();
    c->open_ext[c->nopen].start = start;
    c->open_ext[c->nopen].end = end;
    c->open_ext[c->nopen].piece = c->piece;
    c->open_ext[c->nopen].jump = c->open_ext[c->nopen].jump_end = NULL;
    c->open_ext[c->nopen].records = end;
    c->open_ext[c->nopen].room = false;
    c->open_ext[c->nopen].room_piece = NULL;
    c->nopen++;
    *limit = end - GUARANTEED_MINIMUM - RECORDS_ROOM;
    return start;
}

DEFINEFN code_t *
psyco_code_open(code_t **limit)
{
    LE_STAT(psyco_stat_code_buffers++);
    return open_extent(limit);
}

DEFINEFN int
psyco_code_open_count(void)
{
    le_compiler_t *c = le_compiler();
    return c->nopen;
}

DEFINEFN void
psyco_code_close(code_t *code)
{
    le_compiler_t *c = le_compiler();
    le_return_site_t *site = NULL;
    int i;
    for (i = c->nopen; i--;) {
        open_extent_t x = c->open_ext[i];
        if (x.start <= code && code <= x.end) {
            memmove(c->open_ext + i, c->open_ext + i + 1,
                    (c->nopen - i - 1) * sizeof(open_extent_t));
            c->nopen--;
            /* a call's block that went on past it (an EStop's decrefs)
               gets no room; either way the wish ends with this extent,
               whose records hold the site, freed or moved after */
            if (c->room_site != NULL && x.start <= c->room_at &&
                c->room_at <= x.end) {
                if (code == c->room_at)
                    site = c->room_site;
                c->room_site = NULL;
            }
            if (x.room) {
                room_close(&x, code, site);
                return;
            }
            /* nothing written: a jump to a new extent at the last END_CODE
               left this one empty, and an empty extent kept by its piece
               would be freed again inside free memory. The jump in follows
               code that ends in a jump or return, so it never runs: it goes,
               lest it lead into the next code to take this memory. */
            if (code == x.start) {
                if (x.jump != NULL) {
                    le_reloc_forget(0, x.jump, x.jump_end);
                    memset(x.jump, 0xCC, x.jump_end - x.jump); /* INT 3 */
                }
                /* the stubs and records below its end stay the piece's: a
                   replay that went on in a room wrote some here first */
                free_insert(x.start, x.records);
                if (x.records < x.end)
                    piece_add_extent(x.piece, x.records, x.end);
                return;
            }
            if (code > x.records)
                Py_FatalError("psyco: code written over its call records");
            if (site != NULL && x.records - code >= EXTENT_MIN) {
                /* the room stays the piece's, as part of the code before
                   it, which moves with it, but isn't counted as written
                   until it is; big enough to leave a room for a call in
                   the code compiled there */
                code_t *keep = x.records - code > EXTENT_PREFERRED
                                   ? code + EXTENT_PREFERRED
                                   : x.records;
#if ALL_CHECKS || LE_CODESTATS
                psyco_stat_code_bytes += code - x.start;
#endif
                if (keep < x.records)
                    free_insert(keep, x.records);
                piece_add_extent(x.piece, x.start, keep);
                code_written_add(-(keep - code));
                if (x.records < x.end)
                    piece_add_extent(x.piece, x.records, x.end);
                room_keep(site, x.piece, code, keep);
                return;
            }
            /* checked builds fill the padding, which must stay in the extent
             */
            if (x.records - code >= 16)
                ALIGN_NO_FILL();
#if ALL_CHECKS || LE_CODESTATS
            psyco_stat_code_bytes += code - x.start;
#endif
            if (x.records - code < EXTENT_MIN) {
                piece_add_extent(x.piece, x.start, x.end); /* full */
                return;
            }
            free_insert(code, x.records);
            piece_add_extent(x.piece, x.start, code);
            if (x.records < x.end)
                piece_add_extent(x.piece, x.records, x.end);
            return;
        }
    }
    Py_FatalError("psyco: code buffer allocator corruption");
}

DEFINEFN void
le_return_site_wants_room(le_return_site_t *site, code_t *at)
{
    le_compiler_t *c = le_compiler();
    c->room_site = site;
    c->room_at = at;
}

DEFINEFN void
psyco_code_open_room(le_piece_t *owner, code_t *start, code_t *end,
                     code_t **limit)
{
    le_compiler_t *c = le_compiler();
    if (le_grow_raw(&c->open_ext, &c->opencap, c->nopen + 1, 16,
                    sizeof *c->open_ext) < 0)
        OUT_OF_MEMORY();
    c->open_ext[c->nopen].start = start;
    c->open_ext[c->nopen].end = end;
    c->open_ext[c->nopen].piece = c->piece;
    c->open_ext[c->nopen].room = true;
    c->open_ext[c->nopen].room_piece = owner;
    c->open_ext[c->nopen].jump = c->open_ext[c->nopen].jump_end = NULL;
    c->open_ext[c->nopen].records = end;
    c->nopen++;
    *limit = end - GUARANTEED_MINIMUM - RECORDS_ROOM;
}

/* 'site''s room: [code, end), held by 'owner' */
static void
room_keep(le_return_site_t *site, le_piece_t *owner, code_t *code, code_t *end)
{
    site->room = code;
    LE_RELOC_SLOT(&site->room);
    site->room_end = end;
    LE_RELOC_SLOT_END(&site->room_end);
    site->room_piece = owner;
}

/* a room written up to 'code' and its records: counted as written now, and
   the rest given back, or kept as the room of 'site', whose call ends the
   code written */
static void
room_close(open_extent_t *x, code_t *code, le_return_site_t *site)
{
    le_piece_t *o = x->room_piece;
    if (code > x->records)
        Py_FatalError("psyco: code written over its call records");
#if ALL_CHECKS || LE_CODESTATS
    psyco_stat_code_bytes += code - x->start;
#endif
    code_written_add((code - x->start) + (x->end - x->records));
    if (site != NULL && x->records - code >= EXTENT_MIN)
        room_keep(site, o, code, x->records);
    else if (x->records - code >= GIVE_BACK_MIN)
        piece_give_back(o, code, x->records);
}

DEFINEFN void
psyco_code_room_give_back(le_piece_t *owner, code_t *start, code_t *end)
{
    if (owner != NULL)
        piece_give_back(owner, start, end);
}

DEFINEFN void
psyco_code_continue(code_t **pcode, code_t **plimit)
{
    le_compiler_t *c = le_compiler();
    code_t *code = *pcode;
    code_t *next, *jump = code;
    open_extent_t *x;
    int i;
    /* the jump fits below the extent's records: a record taken lowers the
       limit, which may leave the code further past it than a block
       writes, but never closer to the records than GUARANTEED_MINIMUM
       from where it was taken */
    for (i = c->nopen; i--;)
        if (c->open_ext[i].start <= code && code <= c->open_ext[i].end)
            break;
    if (i < 0 ? code - *plimit > GUARANTEED_MINIMUM - MAXIMUM_SIZE_OF_FAR_JUMP
              : code + MAXIMUM_SIZE_OF_FAR_JUMP > c->open_ext[i].records)
        Py_FatalError("psyco: code buffer overflowing");
    next = open_extent(plimit);
    x = &c->open_ext[c->nopen - 1];
    le_trace_begin_simple_code(code);
    JUMP_TO(next);
    le_trace_end_simple_code(code);
    x->jump = jump;
    x->jump_end = code;
    psyco_code_close(code);
    *pcode = insn_code_label(next);
}

/* 'size' bytes below the records of the open extent 'code' is in, at a
   multiple of 'align'; none in a room unless 'in_room' */
static void *
code_below(code_t *code, code_t **limit, size_t size, uintptr_t align,
           bool in_room)
{
    le_compiler_t *c = le_compiler();
    int i;
    for (i = c->nopen; i--;) {
        open_extent_t *x = &c->open_ext[i];
        if (x->start <= code && code <= x->end) {
            code_t *at =
                (code_t *)((uintptr_t)(x->records - size) & ~(align - 1));
            if (x->room && !in_room)
                return NULL;
            /* the next block, starting at 'code', may write
               GUARANTEED_MINIMUM bytes; with 'code' under the limit,
               RECORDS_ROOM is left for this record */
            if (at < code + GUARANTEED_MINIMUM)
                return NULL;
            x->records = at;
            if (*limit > x->records - RECORDS_ROOM - GUARANTEED_MINIMUM)
                *limit = x->records - RECORDS_ROOM - GUARANTEED_MINIMUM;
            return x->records;
        }
    }
    return NULL;
}

DEFINEFN void *
psyco_code_record(code_t *code, code_t **limit, size_t size)
{
    void *at;
    size = (size + 15) & ~(size_t)15; /* pieces move by 16 bytes */
    at = code_below(code, limit, size, 16, true);
    if (at != NULL)
        memset(at, 0, size);
    return at;
}

/* not in a room: code compiled there is replayed outside it, where a
   limit that stubs had not lowered could compile it otherwise */
DEFINEFN code_t *
psyco_code_stub(code_t *code, code_t **limit, size_t size)
{
    return code_below(code, limit, size, 1, false);
}

DEFINEFN code_t *
psyco_code_take(size_t n)
{
    code_t *end, *start = take_extent(n, n, &end);
    if ((size_t)(end - start) - n < GIVE_BACK_MIN)
        n = end - start;
    else
        free_insert(start + n, end);
    piece_add_extent(le_compiler()->piece, start, start + n);
    return start;
}

#if ALL_CHECKS
/*** Moving the code a compile made ***/

/* The runs of code a thread's compiles made, each in a piece, with where
   each went ('to', the same if it stayed), and the relocations noted
   meanwhile (psyco.h), in its le_compiler_t. Each compile entered from run
   time moves its own when it ends (its guard's pop), before anything
   else can run its code: those made and noted since its guard was
   pushed. A run moves by a multiple of 16 bytes, so that its alignment
   stays, within its region, so that what it reached stays in reach
   (moved_room). One with no room there, or whose RIP-relative data would
   be out of reach, stays. The old copy is filled with INT 3, so that a
   jump or call to it traps, and freed when the next compile ends. */
/* bytes moved, bytes that stayed, relocations the pieces keep */
DEFINEVAR long psyco_stat_code_moved[3] = {0, 0, 0};
typedef struct made_s {
    le_piece_t *piece; /* NULL: given back unused */
    code_t *start, *end, *to;
    int gap; /* bytes before 'to' that go with it */
} made_t;
/* the runs being moved, sorted: those of the compile ending; after it,
   where the last compile to end on any thread put its runs, for
   psyco_code_moved */
static made_t *made = NULL;
static int nmade = 0;
static made_t *last_moved = NULL;
static int nlast_moved = 0, last_movedcap = 0;

typedef struct note_s {
    code_t *at;
    int kind, end;
    long value; /* what was written, for JUMP and DATA */
    long seq;
} note_t;
/* the notes of the compile ending */
static note_t *notes = NULL;
static long nnotes = 0;

struct le_reloc_s {
    code_t *at;
    signed char kind, end;
};

static void
made_add(le_piece_t *o, code_t *start, code_t *end)
{
    le_compiler_t *c = le_compiler();
    made_t *m;
    if (c->depth == 0 || start == end)
        return;
    if (le_grow_raw(&c->made, &c->madecap, c->nmade + 1, 16, sizeof *c->made) <
        0)
        return; /* stays where it is */
    m = &c->made[c->nmade++];
    m->piece = o;
    m->start = start;
    m->end = end;
    m->to = start;
    m->gap = 0;
}

/* [start, end), at the end of a run 'o' made, was given back unused */
static void
made_cut(le_piece_t *o, code_t *start, code_t *end)
{
    le_compiler_t *c = le_compiler();
    int i;
    for (i = 0; i < c->nmade; i++) {
        made_t *m = &c->made[i];
        if (m->piece == o && m->start <= start && start < m->end) {
            m->end = start;
            if (m->end == m->start)
                m->piece = NULL;
            return;
        }
    }
}

DEFINEFN void
le_reloc_note(void *at, int kind, int end)
{
    le_compiler_t *c = le_compiler();
    note_t *n;
    if (c->depth == 0)
        return;
    if (le_grow_raw(&c->notes, &c->notescap, c->nnotes + 1, 1024,
                    sizeof *c->notes) < 0)
        OUT_OF_MEMORY();
    n = &c->notes[c->nnotes];
    n->at = (code_t *)at;
    n->kind = kind;
    n->end = end;
    n->seq = c->nnotes++;
    if (kind == LE_RELOC_WORD)
        n->value = 0;
    else {
        dword_t v;
        memcpy(&v, at, sizeof(v));
        n->value = v;
    }
}

DEFINEFN long
le_reloc_mark(void)
{
    return le_compiler()->nnotes;
}

DEFINEFN void
le_reloc_forget(long mark, code_t *start, code_t *end)
{
    le_compiler_t *c = le_compiler();
    long i;
    for (i = mark; i < c->nnotes; i++)
        if (start <= c->notes[i].at && c->notes[i].at < end)
            c->notes[i].at = NULL;
}

DEFINEFN long
le_reloc_jump(code_t *end, long value)
{
    le_compiler_t *c = le_compiler();
    if (c->depth != 0) {
        le_reloc_note(end - 4, LE_RELOC_JUMP, 4);
        c->notes[c->nnotes - 1].value = (dword_t)value;
    }
    return value;
}

/* the run of the sorted 'runs' holding 'p', or NULL */
static made_t *
made_find_in(made_t *runs, int n, code_t *p)
{
    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (runs[mid].end <= p)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < n && runs[lo].start <= p && runs[lo].piece != NULL)
        return &runs[lo];
    return NULL;
}

/* the run being moved that holds 'p', once they are sorted, or NULL */
static made_t *
made_find(code_t *p)
{
    return made_find_in(made, nmade, p);
}

static int
made_cmp(const void *a, const void *b)
{
    const made_t *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

static code_t *
moved(code_t *p)
{
    made_t *m = made_find(p);
    return m == NULL ? p : m->to + (p - m->start);
}

DEFINEFN code_t *
psyco_code_moved(code_t *p)
{
    made_t *m = made_find_in(last_moved, nlast_moved, p);
    return m == NULL ? p : m->to + (p - m->start);
}

/* Where moved code goes: the end of the last free extent of its region
   with room, taken MOVED_ROOM at a time, away from where code is written
   (take_extent takes the first). */
#define MOVED_ROOM (1024 * 1024)
static code_t *moved_next = NULL, *moved_end = NULL;

static int
region_of(code_t *p)
{
    int r;
    for (r = 0; r < nregions; r++)
        if (regions[r].start <= p && p < regions[r].end)
            return r;
    return -1;
}

/* the last free extent of region 'r' of at least 'n' bytes, or -1 */
static int
free_last(int r, size_t n)
{
    int f;
    for (f = nfree; f--;)
        if (free_ext[f].start >= regions[r].start &&
            free_ext[f].end <= regions[r].end &&
            (size_t)(free_ext[f].end - free_ext[f].start) >= n)
            break;
    return f;
}

/* room for 'size' bytes at the same offset from 16 as 'from', or 'from';
   the bytes skipped to keep that offset go in '*gap' */
static code_t *
moved_room(code_t *from, size_t size, int *gap)
{
    int r = region_of(from), f;
    code_t *d, *old_next = NULL, *old_end = NULL;
    if (r < 0)
        return from;
    if (moved_next == NULL || region_of(moved_next) != r ||
        (size_t)(moved_end - moved_next) < size + 16) {
        size_t want = size + 16 > MOVED_ROOM ? size + 16 : MOVED_ROOM;
        f = free_last(r, want);
        if (f < 0)
            f = free_last(r, size + 16);
        if (f < 0)
            return from;
        old_next = moved_next;
        old_end = moved_end;
        moved_end = free_ext[f].end;
        if ((size_t)(free_ext[f].end - free_ext[f].start) > want) {
            free_ext[f].end -= want;
            moved_next = free_ext[f].end;
        }
        else {
            moved_next = free_ext[f].start;
            memmove(free_ext + f, free_ext + f + 1,
                    (nfree - f - 1) * sizeof(extent_t));
            nfree--;
        }
        LE_UNPOISON(moved_next, moved_end - moved_next);
        if (old_next != NULL && old_end > old_next)
            free_insert(old_next, old_end);
    }
    /* the bytes skipped go with the piece, so that they are freed with it:
       freed alone, between pieces, they would fill the free list with holes
       too small to use */
    d = moved_next + ((from - moved_next) & 15);
    *gap = (int)(d - moved_next);
    moved_next = d + size;
    return d;
}

/* old copies: those of the compile before are the first nold_freed */
static extent_t *old = NULL;
static int nold = 0, oldcap = 0, nold_freed = 0;

static void
old_add(code_t *start, code_t *end)
{
    if (le_grow(&old, &oldcap, nold + 1, 64, sizeof *old) < 0) {
        free_insert(start, end);
        return;
    }
    old[nold].start = start;
    old[nold].end = end;
    nold++;
}

static bool
in_regions(code_t *p)
{
    int r;
    for (r = 0; r < nregions; r++)
        if (regions[r].start <= p && p < regions[r].end)
            return true;
    return false;
}

DEFINEFN void
le_patch_check(void *at, size_t size)
{
    code_t *p = (code_t *)at;
    int k;
    edges_changed = true;
    if (!in_regions(p) || !in_regions(p + size - 1))
        Py_FatalError("psyco: patching outside code");
    for (k = 0; k < nold; k++)
        if (old[k].start < p + size && p < old[k].end)
            Py_FatalError("psyco: patching an old copy of moved code");
}

#define NOTE_SIZE(x) ((x)->kind == LE_RELOC_WORD ? 8 : 4)

/* the new copies, sorted */
static extent_t *copies = NULL;
static int ncopies = 0, copiescap = 0;

static int
extent_cmp(const void *a, const void *b)
{
    const extent_t *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

/* whether [p, p + size) meets a new copy */
static bool
in_copies(code_t *p, int size)
{
    int lo = 0, hi = ncopies;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (copies[mid].end <= p)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < ncopies && copies[lo].start < p + size;
}

static int
note_cmp(const void *a, const void *b)
{
    const note_t *x = a, *y = b;
    if (x->at != y->at)
        return x->at < y->at ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/* where the rel32 of note 'n' goes, the old place in 'at', and the far
   jumps it goes through followed */
static code_t *
note_target(note_t *n)
{
    dword_t v;
    code_t *t;
    memcpy(&v, n->at, sizeof(v));
    t = n->at + n->end + v;
    if (n->kind == LE_RELOC_JUMP)
        while (made_find(t) == NULL && in_regions(t) && t[0] == 0xFF &&
               t[1] == 0x25 && *(dword_t *)(t + 2) == 0)
            t = *(code_t **)(t + 6);
    return t;
}

/* stops unless the rel32 of note 'x' is what it was noted as: a jump's or
   call's (E8, E9, 0F 8x), the displacement of an operand addressing
   memory relative to RIP (ModRM mod 0, r/m 5), or a record's distance
   back to the end of such a jump (an 'end' of 0 or less); a note left from
   code written over stops here when the new code holds its bytes */
static void
note_check(const note_t *x)
{
    const code_t *at = x->at, *t = x->at + x->end + (dword_t)x->value, *p;
    bool fits;
    char msg[200];
    /* a one-byte opcode may be the first byte of a region */
    if (x->kind == LE_RELOC_JUMP)
        fits = x->end == 4 && in_regions(x->at - 1) &&
               (at[-1] == 0xE8 || at[-1] == 0xE9 ||
                (in_regions(x->at - 2) && at[-2] == 0x0F &&
                 (at[-1] & 0xF0) == 0x80));
    else if (x->end <= 0)
        fits = in_regions((code_t *)t - 5) &&
               (t[-5] == 0xE9 || (in_regions((code_t *)t - 6) &&
                                  t[-6] == 0x0F && (t[-5] & 0xF0) == 0x80));
    else
        fits = x->end >= 4 && in_regions(x->at - 1) && (at[-1] & 0xC7) == 5;
    if (fits)
        return;
    /* a record's bytes are those of the jump it reaches back to */
    p = x->end <= 0 ? t - 4 : at;
    if (in_regions((code_t *)p - 2) && in_regions((code_t *)p + 3))
        PyOS_snprintf(msg, sizeof msg,
                      "psyco: note %ld (%s, end %d) at %p is not after a "
                      "jump, call or RIP-relative operand: bytes at %p "
                      "%02x %02x [%02x %02x %02x %02x]",
                      x->seq, x->kind == LE_RELOC_JUMP ? "jump" : "data",
                      x->end, (void *)x->at, (void *)p, p[-2], p[-1], p[0],
                      p[1], p[2], p[3]);
    else
        PyOS_snprintf(msg, sizeof msg,
                      "psyco: note %ld (%s, end %d) at %p is not after a "
                      "jump, call or RIP-relative operand: %p is outside "
                      "code",
                      x->seq, x->kind == LE_RELOC_JUMP ? "jump" : "data",
                      x->end, (void *)x->at, (void *)p);
    Py_FatalError(msg);
}

static void
made_stay(made_t *m)
{
    if (m->to != m->start) {
        free_insert(m->to - m->gap, m->to + (m->end - m->start));
        m->to = m->start;
        m->gap = 0;
    }
}

/* the extent of 'o' holding [start, end) is now at 'to', with the 'gap'
   bytes before it */
static void
piece_extent_moved(le_piece_t *o, code_t *start, code_t *end, code_t *to,
                   int gap)
{
    int k;
    for (k = 0; k < o->nextents; k++) {
        code_t *xstart = o->extents[k].start, *xend = o->extents[k].end;
        if (xstart <= start && end <= xend) {
            int i = k;
            if (xstart < start) {
                o->extents[k].end = start;
                i = o->nextents++;
            }
            o->extents[i].start = to - gap;
            o->extents[i].end = to + (end - start);
            if (end < xend) {
                o->extents[o->nextents].start = end;
                o->extents[o->nextents++].end = xend;
            }
            return;
        }
    }
    Py_FatalError("psyco: moved code not in its piece's extents");
}

static void
piece_add_reloc(le_piece_t *o, code_t *at, int kind, int end)
{
    if (le_grow(&o->relocs, &o->relocscap, o->nrelocs + 1, 16,
                sizeof *o->relocs) < 0)
        return;
    o->relocs[o->nrelocs].at = at;
    o->relocs[o->nrelocs].kind = (signed char)kind;
    o->relocs[o->nrelocs].end = (signed char)end;
    o->nrelocs++;
    psyco_stat_code_moved[2]++;
}

static void
psyco_code_move_made(int made_from, long notes_from)
{
    le_compiler_t *c = le_compiler();
    long i, j, n;
    int k;
    bool again;
    if (c->nmade == made_from && c->nnotes == notes_from)
        return; /* nothing made: the old copies wait for a compile that
                   makes code */
    made = c->made + made_from;
    nmade = c->nmade - made_from;
    notes = c->notes + notes_from;
    nnotes = c->nnotes - notes_from;
    /* the last note at each place; a jump or distance no longer as noted
       was overwritten, and a place outside executable memory is a scratch
       copy */
    /* the runs still held, which do not overlap */
    for (k = j = 0; k < nmade; k++)
        if (made[k].piece != NULL)
            made[j++] = made[k];
    nmade = (int)j;
    qsort(made, nmade, sizeof(made_t), made_cmp);
    for (k = 1; k < nmade; k++)
        if (made[k - 1].end > made[k].start)
            Py_FatalError("psyco: runs of code made overlap");
    qsort(notes, nnotes, sizeof(note_t), note_cmp);
    for (i = j = 0; i < nnotes; i++) {
        note_t *x = &notes[i];
        made_t *m;
        if (x->at == NULL)
            continue;
        if (x->kind != LE_RELOC_WORD) {
            dword_t v;
            if (!in_regions(x->at))
                continue;
            memcpy(&v, x->at, sizeof(v));
            if (v != (dword_t)x->value)
                continue;
        }
        m = made_find(x->at);
        if (m != NULL && x->at + NOTE_SIZE(x) > m->end)
            continue;
        /* of notes whose places overlap, the last written */
        if (j > 0 && notes[j - 1].at + NOTE_SIZE(&notes[j - 1]) > x->at) {
            if (notes[j - 1].seq > x->seq)
                continue;
            j--;
        }
        notes[j++] = *x;
    }
    n = j;
    if (copiescap < nmade) {
        extent_t *grown = PyMem_Realloc(copies, nmade * sizeof(extent_t));
        if (grown == NULL)
            nmade = 0; /* all stay */
        else {
            copies = grown;
            copiescap = nmade;
        }
    }
    if (le_grow(&last_moved, &last_movedcap, nmade, 16, sizeof *made) < 0)
        nmade = 0;
    /* destinations */
    for (k = 0; k < nmade; k++) {
        made_t *m = &made[k];
        size_t size = m->end - m->start;
        if (m->piece != NULL)
            m->to = moved_room(m->start, size, &m->gap);
    }
    /* each distance must still reach */
    do {
        again = false;
        for (i = 0; i < n; i++) {
            note_t *x = &notes[i];
            code_t *t, *at;
            if (x->kind != LE_RELOC_DATA)
                continue;
            t = note_target(x);
            at = moved(x->at);
            if (!FITS_IN_32BITS(moved(t) - (at + x->end))) {
                made_t *a = made_find(x->at), *b = made_find(t);
                if (a != NULL && a->to != a->start)
                    made_stay(a), again = true;
                if (b != NULL && b->to != b->start)
                    made_stay(b), again = true;
            }
        }
    } while (again);
    /* room in the pieces' extents: a run may split one in three */
    for (k = 0; k < nmade; k++) {
        made_t *m = &made[k];
        le_piece_t *o = m->piece;
        int need = o == NULL ? 0 : o->nextents, l;
        if (m->to == m->start)
            continue;
        for (l = 0; l < nmade; l++)
            if (made[l].piece == o && made[l].to != made[l].start)
                need += 2;
        if (le_grow(&o->extents, &o->extentscap, need, need,
                    sizeof *o->extents) < 0)
            made_stay(m);
    }
    ncopies = 0;
    for (k = 0; k < nmade; k++)
        if (made[k].to != made[k].start) {
            memcpy(made[k].to, made[k].start, made[k].end - made[k].start);
            copies[ncopies].start = made[k].to;
            copies[ncopies++].end = made[k].to + (made[k].end - made[k].start);
        }
    qsort(copies, ncopies, sizeof(extent_t), extent_cmp);
    /* patched in the new copies, read from the old ones; a note in code
       freed since, where a copy now is, is dropped */
    for (i = 0; i < n; i++) {
        note_t *x = &notes[i];
        code_t *at = moved(x->at);
        made_t *m = made_find(x->at);
        if (m == NULL && in_copies(x->at, NOTE_SIZE(x)))
            continue;
        if (x->kind != LE_RELOC_WORD)
            note_check(x);
        if (x->kind == LE_RELOC_WORD) {
            code_t *v, *w;
            memcpy(&v, x->at, sizeof(v));
            w = x->end ? moved(v - 1) + 1 : moved(v);
            if (at != x->at || w != v)
                memcpy(at, &w, sizeof(w));
        }
        else {
            code_t *t = note_target(x), *to = moved(t), *j;
            long d = to - (at + x->end);
            dword_t v;
            memcpy(&v, x->at, sizeof(v));
            j = x->at + x->end + v;
            if (x->kind == LE_RELOC_JUMP && to != t && j != t &&
                made_find(j) == NULL && *(code_t **)(j + 6) == t &&
                FITS_IN_32BITS(j - (at + x->end))) {
                /* a far jump to code this compile made goes there now; any
                   other jump to it was made by this compile too */
                *(code_t **)(j + 6) = to;
                if (amap_get(&far_jumps, t) == j &&
                    amap_reserve(&far_jumps) >= 0) {
                    amap_remove(&far_jumps, t);
                    amap_put(&far_jumps, to, j);
                }
                t = to;
                to = j;
                d = j - (at + x->end);
            }
            if (!FITS_IN_32BITS(d)) {
                if (x->kind == LE_RELOC_DATA)
                    Py_FatalError("psyco: moved code out of reach");
                d = psyco_code_far_jump(at + x->end, to) - (at + x->end);
            }
            if (at != x->at || to != t) {
                v = (dword_t)d;
                memcpy(at, &v, sizeof(v));
            }
        }
        if (m != NULL)
            piece_add_reloc(m->piece, at, x->kind, x->end);
    }
    for (k = 0; k < nmade; k++) {
        made_t *m = &made[k];
        if (m->to == m->start) {
            if (m->piece != NULL)
                psyco_stat_code_moved[1] += m->end - m->start;
            continue;
        }
        LE_STAT(psyco_stat_code_moved[0] += m->end - m->start);
        piece_extent_moved(m->piece, m->start, m->end, m->to, m->gap);
        le_code_bytes_live += m->gap;
        memset(m->start, 0xCC, m->end - m->start); /* INT 3 */
        old_add(m->start, m->end);
    }
    /* the old copies of the compile before are freed */
    for (k = 0; k < nold_freed; k++) free_insert(old[k].start, old[k].end);
    memmove(old, old + nold_freed, (nold - nold_freed) * sizeof(extent_t));
    nold -= nold_freed;
    nold_freed = nold;
    /* where its runs went, for psyco_code_moved */
    memcpy(last_moved, made, nmade * sizeof *made);
    nlast_moved = nmade;
    c->nmade = made_from;
    c->nnotes = notes_from;
    made = NULL;
    nmade = 0;
    notes = NULL;
    nnotes = 0;
}
#endif

/*** Pieces ***/

#if ALL_CHECKS
DEFINEVAR long psyco_stat_kept_for_good = 0;
DEFINEVAR long le_stat_pieces_made = 0;
#endif
DEFINEVAR long le_code_bytes_live = 0;
DEFINEVAR long le_pieces_live = 0;

/* every piece, newest first */
static le_piece_t *all_pieces = NULL;

static void
x_list_add(le_code_extra_t *x, le_piece_t *p)
{
    p->x = x;
    p->x_prev = NULL;
    p->x_next = x->pieces;
    if (x->pieces != NULL)
        x->pieces->x_prev = p;
    x->pieces = p;
}

static void
x_list_remove(le_piece_t *p)
{
    if (p->x == NULL)
        return;
    if (p->x_prev != NULL)
        p->x_prev->x_next = p->x_next;
    else
        p->x->pieces = p->x_next;
    if (p->x_next != NULL)
        p->x_next->x_prev = p->x_prev;
    p->x = NULL;
    p->x_next = p->x_prev = NULL;
}

/* open addressing on the address; a hole is NULL */
static size_t
pin_slot(le_piece_t *o, PyObject *p)
{
    size_t i = ((size_t)p >> 4) & o->pinmask;
    while (o->pins[i] != NULL && o->pins[i] != p) i = (i + 1) & o->pinmask;
    return i;
}

/* false, with the table unchanged, if there is no memory */
static bool
pins_grow(le_piece_t *o)
{
    size_t i, n = o->pins == NULL ? 0 : o->pinmask + 1;
    PyObject **old = o->pins;
    size_t cap = n == 0 ? 8 : 2 * n;
    PyObject **pins = PyMem_Calloc(cap, sizeof(PyObject *));
    if (pins == NULL)
        return false;
    o->pins = pins;
    o->pinmask = cap - 1;
    for (i = 0; i < n; i++)
        if (old[i] != NULL)
            o->pins[pin_slot(o, old[i])] = old[i];
    PyMem_Free(old);
    return true;
}

static bool
piece_holds(le_piece_t *o, PyObject *p)
{
    return o->pins != NULL && o->pins[pin_slot(o, p)] == p;
}

/* 'o' takes the reference 'p'; false if it holds it already, the
   reference then dropped */
static bool
piece_keep(le_piece_t *o, PyObject *p)
{
    size_t i;
    if ((o->pins == NULL || 2 * (o->npins + 1) > o->pinmask + 1) &&
        !pins_grow(o))
        OUT_OF_MEMORY();
    i = pin_slot(o, p);
    if (o->pins[i] == p) {
        Py_DECREF(p); /* it holds another */
        return false;
    }
    o->pins[i] = p;
    o->npins++;
    if (o->x != NULL)
        le_records_track(o->x);
    return true;
}

DEFINEFN void
le_piece_keep(PyObject *p)
{
    if (p == NULL)
        return;
    if (le_compiler()->piece == NULL) {
        LE_STAT(psyco_stat_kept_for_good++);
        return;
    }
    piece_keep(le_compiler()->piece, p);
}

DEFINEFN void
le_piece_pin(PyObject *p)
{
    Py_XINCREF(p);
    le_piece_keep(p);
}

/* each block is a list link, its size in checked builds, then the record
 */
#define BLOCK_HEAD (ALL_CHECKS ? 2 : 1)
DEFINEFN le_piece_t *
psyco_code_piece(code_t *code)
{
    le_compiler_t *c = le_compiler();
    int i;
    for (i = c->nopen; i--;)
        if (c->open_ext[i].start <= code && code <= c->open_ext[i].end)
            return c->open_ext[i].piece;
    return c->piece;
}

DEFINEFN le_piece_t *
psyco_code_room_owner(code_t *code)
{
    le_compiler_t *c = le_compiler();
    int i;
    for (i = c->nopen; i--;)
        if (c->open_ext[i].start <= code && code <= c->open_ext[i].end)
            return c->open_ext[i].room ? c->open_ext[i].room_piece
                                       : c->open_ext[i].piece;
    return c->piece;
}

DEFINEFN void *
le_piece_alloc(size_t size)
{
    return le_piece_alloc_in(le_compiler()->piece, size);
}

DEFINEFN void *
le_piece_alloc_in(le_piece_t *o, size_t size)
{
    void **p = PyMem_Malloc(BLOCK_HEAD * sizeof(void *) + size);
    if (p == NULL || LE_FAIL(LE_FAIL_PIECE))
        OUT_OF_MEMORY();
    memset(p + BLOCK_HEAD, 0, size);
#if ALL_CHECKS
    p[1] = (void *)size;
#endif
    if (o != NULL) {
        *p = o->blocks;
        o->blocks = p;
    }
    return p + BLOCK_HEAD;
}

/* the blocks small records are carved from, freed with the piece */
#define ARENA_BLOCK 4096

DEFINEFN void *
le_piece_arena_alloc(le_piece_t *o, size_t size)
{
    char *p;
    size = (size + 7) & ~(size_t)7;
    if (o == NULL || size > ARENA_BLOCK / 4)
        return le_piece_alloc_in(o, size);
    if ((size_t)(o->arena_end - o->arena) < size) {
        o->arena = le_piece_alloc_in(o, ARENA_BLOCK);
        o->arena_end = o->arena + ARENA_BLOCK;
    }
    p = o->arena;
    o->arena += size;
    return p;
}

DEFINEFN void
le_piece_on_free(void (*fn)(void *), void *closure)
{
    le_piece_on_free_in(le_compiler()->piece, fn, closure);
}

DEFINEFN void
le_piece_on_free_in(le_piece_t *o, void (*fn)(void *), void *closure)
{
    if (o == NULL)
        return;
    if (le_grow(&o->releases, &o->releasescap, o->nreleases + 1, 8,
                sizeof *o->releases) < 0)
        OUT_OF_MEMORY();
    o->releases[o->nreleases].fn = fn;
    o->releases[o->nreleases].closure = closure;
    o->nreleases++;
}

static le_edge_t *
edge_find(le_piece_t *from, le_piece_t *to, int is_case)
{
    int i;
    for (i = from->nedges; i--;)
        if (from->edges[i].to == to && from->edges[i].is_case == is_case)
            return &from->edges[i];
    return NULL;
}

DEFINEFN void
le_edge_add(le_piece_t *from, le_piece_t *to, int is_case)
{
    le_edge_t *e;
    if (from == NULL || to == NULL || from == to)
        return;
    to->nin++;
    if ((e = edge_find(from, to, is_case)) != NULL) {
        e->n++;
        return;
    }
    if (le_grow(&from->edges, &from->edgescap, from->nedges + 1, 2,
                sizeof *from->edges) < 0)
        OUT_OF_MEMORY();
    e = &from->edges[from->nedges++];
    e->to = to;
    e->n = 1;
    e->is_case = is_case;
    e->unused = 0;
}

DEFINEFN void
le_edge_drop(le_piece_t *from, le_piece_t *to, int is_case)
{
    le_edge_t *e;
    if (from == NULL || to == NULL || from == to ||
        (e = edge_find(from, to, is_case)) == NULL)
        return;
    to->nin--;
    if (--e->n == 0)
        *e = from->edges[--from->nedges];
}

DEFINEFN void
le_piece_depend(CodeBufferObject *b)
{
    le_edge_add(le_compiler()->piece, b->piece, 0);
}

static void
piece_add_key(le_piece_t *p, PyObject *key)
{
    int i;
    for (i = 0; i < p->nkeys; i++)
        if (p->keys[i] == key)
            return;
    if (PyMem_Resize(p->keys, PyObject *, p->nkeys + 1) == NULL)
        OUT_OF_MEMORY();
    Py_INCREF(key);
    piece_keep(p, key);
    p->keys[p->nkeys++] = key;
}

static le_piece_t *
piece_begin(le_code_extra_t *x, le_piece_t *from)
{
    le_compiler_t *c = le_compiler();
    le_piece_t *p = PyMem_Calloc(1, sizeof(le_piece_t));
    int i;
    if (p == NULL ||
        le_grow_raw(&c->open_pieces, &c->open_piecescap, c->nopen_pieces + 1,
                    8, sizeof *c->open_pieces) < 0) {
        PyMem_Free(p);
        OUT_OF_MEMORY();
    }
    p->all_next = all_pieces;
    if (all_pieces != NULL)
        all_pieces->all_prev = p;
    all_pieces = p;
    if (x != NULL)
        x_list_add(x, p);
    p->open = 1;
    c->open_pieces[c->nopen_pieces++] = p;
    le_pieces_live++;
    LE_STAT(le_stat_pieces_made++);
    if (from != NULL) {
        p->from = from;
        le_edge_add(from, p, 0);
        for (i = 0; i < from->nkeys; i++) piece_add_key(p, from->keys[i]);
    }
    return p;
}

DEFINEFN bool
le_piece_reopen(le_piece_t *p)
{
    bool was = p == NULL || p->open;
    if (!was)
        p->open = 1;
    return was;
}

DEFINEFN void
le_piece_reclose(le_piece_t *p, bool was)
{
    if (was)
        return;
    p->open = 0;
    if (p->consts != NULL && p->consts < p->consts_end)
        piece_give_back(p, p->consts, p->consts_end);
    psyco_const_forget(p);
    p->consts = p->consts_end = NULL;
    p->const_chunk = 0;
}

DEFINEFN le_piece_t *
le_piece_begin(le_code_extra_t *x, le_piece_t *from)
{
    le_compile_guard_t g;
    le_piece_t *volatile p = NULL;
    if (le_compiler()->guard != NULL || from == NULL)
        return piece_begin(x, from);
    /* begun before its compile: kept out of tracemalloc as the compile's
       allocations are; with no compile to give up, the code goes in
       'from' */
    le_untraced_begin();
    psyco_guard_push(&g);
    if (sigsetjmp(g.env, 0) == 0)
        p = piece_begin(x, from);
    psyco_guard_pop(&g);
    le_untraced_end();
    return p != NULL ? p : from;
}

DEFINEFN int
le_pieces_open_count(void)
{
    le_compiler_t *c = le_compiler();
    return c->nopen_pieces;
}

static void
piece_free(le_piece_t *p, le_piece_t *pins_to);
static void
piece_drop_edges(le_piece_t *p);
static void
piece_give_back(le_piece_t *p, code_t *start, code_t *end);
static void
touch_calls_forget(le_piece_t *p);

/* 'p''s compile ended: the unused end of its constant chunk goes back,
   and a piece that holds nothing goes */
static void
piece_end(le_piece_t *p)
{
    le_piece_reclose(p, false);
    if (p->nextents == 0 && p->nbufs == 0 && p->blocks == NULL &&
        p->nreleases == 0 && p->npins == (size_t)p->nkeys &&
        p->nin == (p->from != NULL) && p->nedges == 0) {
        if (p->from != NULL)
            le_edge_drop(p->from, p, 0);
        piece_free(p, NULL);
    }
}

DEFINEFN void
le_pieces_end(int count)
{
    le_compiler_t *c = le_compiler();
    bool outside = c->depth == 0 && c->nopen_pieces > count;
    /* ended after their compile: kept out of tracemalloc as it was */
    if (outside)
        le_untraced_begin();
    while (c->nopen_pieces > count)
        piece_end(c->open_pieces[--c->nopen_pieces]);
    if (outside)
        le_untraced_end();
}

/* moves the references 'from' holds into 'to'; those 'to' has no room for
   are kept for good, so that freeing never fails */
static void
pins_take(le_piece_t *to, le_piece_t *from)
{
    size_t j, i;
    for (j = 0; from->pins != NULL && j <= from->pinmask; j++) {
        PyObject *p = from->pins[j];
        if (p == NULL)
            continue;
        if (LE_FAIL(LE_FAIL_PINS) ||
            ((to->pins == NULL || 2 * (to->npins + 1) > to->pinmask + 1) &&
             !pins_grow(to))) {
            LE_STAT(psyco_stat_kept_for_good++);
            continue;
        }
        i = pin_slot(to, p);
        if (to->pins[i] == p) {
            Py_DECREF(p); /* 'to' holds another, so never the last */
        }
        else {
            to->pins[i] = p;
            to->npins++;
        }
    }
    PyMem_Free(from->pins);
    from->pins = NULL;
    from->npins = from->pinmask = 0;
}

static void
pins_drop(le_piece_t *o)
{
    PyObject **pins = o->pins;
    size_t j, mask = o->pinmask;
    o->pins = NULL;
    o->npins = o->pinmask = 0;
    if (pins != NULL) {
        for (j = 0; j <= mask; j++) {
            if (pins[j] != NULL && LE_TYPE_CHECK(pins[j]))
                le_class_hold((PyTypeObject *)pins[j]);
            Py_XDECREF(pins[j]);
        }
        PyMem_Free(pins);
    }
}

static void
codebuf_unlist(CodeBufferObject *b);
static void
free_code(code_t *s, code_t *e);
#if ALL_CHECKS
DEFINEVAR long le_stat_marks[5];
#endif

/* the edges from 'p' go, before it or the pieces they reach are freed */
static void
piece_drop_edges(le_piece_t *p)
{
    int i;
    for (i = 0; i < p->nedges; i++) p->edges[i].to->nin -= p->edges[i].n;
    p->nedges = 0;
}

/* frees 'p' with everything it holds (its edges dropped first); its references
   go into 'pins_to', or are dropped last if that is NULL, as a dealloc may run
   any code. No other piece that lives has an edge to it, and no compile runs.
 */
static void
piece_free(le_piece_t *p, le_piece_t *pins_to)
{
    le_piece_t *was = le_compiler()->piece;
    int i;
#if ALL_CHECKS
    edges_changed = true;
#endif
    le_compiler()->piece = p;
    le_record_thaws_forget(); /* its records go */
    if (p->x != NULL)
        le_code_extra_freed(p->x, p);
    for (i = 0; i < p->nbufs; i++)
        if (p->bufs[i]->ge != NULL)
            codebuf_unlist(p->bufs[i]);
    /* what the records, buffers and snapshots release comes back here */
    psyco_piece_release_records(p);
    psyco_const_forget(p);
    for (i = 0; i < p->nbufs; i++) {
        p->bufs[i]->piece = NULL;
        p->bufs[i]->log = NULL; /* its entries are the piece's */
        Py_DECREF(p->bufs[i]);
    }
    le_compiler()->piece = was;
    touch_calls_forget(p);
    for (i = 0; i < p->nextents; i++) {
        LE_STAT(le_stat_marks[2] += p->extents[i].end - p->extents[i].start);
        free_code(p->extents[i].start, p->extents[i].end);
    }
    LE_STAT(le_stat_marks[1]++);
    if (p->x != NULL && p->x->pieces == p && p->x_next == NULL)
        le_records_untrack(p->x); /* its last piece */
    x_list_remove(p);
    if (p->all_prev != NULL)
        p->all_prev->all_next = p->all_next;
    else
        all_pieces = p->all_next;
    if (p->all_next != NULL)
        p->all_next->all_prev = p->all_prev;
    le_pieces_live--;
#if ALL_CHECKS
    PyMem_Free(p->relocs);
#endif
    PyMem_Free(p->extents);
    PyMem_Free(p->bufs);
    PyMem_Free(p->edges);
    PyMem_Free(p->touches);
    PyMem_Free(p->keys);
    for (i = 0; i < p->nreleases; i++)
        p->releases[i].fn(p->releases[i].closure);
    PyMem_Free(p->releases);
    while (p->blocks != NULL) {
        void *next = *(void **)p->blocks;
        PyMem_Free(p->blocks);
        p->blocks = next;
    }
    if (pins_to != NULL)
        pins_take(pins_to, p);
    else
        pins_drop(p);
    PyMem_Free(p);
}

/* a code object with code died since gc.collect() began */
static bool released_in_gc = false;

DEFINEFN void
le_pieces_release(le_code_extra_t *x)
{
    if (x->pieces != NULL)
        released_in_gc = true;
    while (x->pieces != NULL) {
        x->pieces->entry = 0;
        x_list_remove(x->pieces);
    }
}

/* 'p' is in one of 'o''s extents */
static bool
piece_holds_code(le_piece_t *o, code_t *p)
{
    int k;
    for (k = 0; k < o->nextents; k++)
        if (o->extents[k].start <= p && p < o->extents[k].end)
            return true;
    return false;
}

#if ALL_CHECKS
DEFINEFN void
le_relocs_forget(code_t *start, code_t *end)
{
    le_piece_t *p;
    int r, n;
    for (p = all_pieces; p != NULL; p = p->all_next)
        if (piece_holds_code(p, start)) {
            for (r = n = 0; r < p->nrelocs; r++)
                if (p->relocs[r].at < start || end <= p->relocs[r].at)
                    p->relocs[n++] = p->relocs[r];
            p->nrelocs = n;
            return;
        }
}
#endif

static void
free_code(code_t *s, code_t *e)
{
#if ALL_CHECKS
    memset(s, 0xCC, e - s); /* INT 3: a stale jump traps */
#endif
    le_code_bytes_live -= e - s;
    if (free_insert(s, e))
        free_release_pages(s, e);
}

/* [start, end), in one of 'p''s extents and never written, goes back */
static void
piece_give_back(le_piece_t *p, code_t *start, code_t *end)
{
    int k;
    if (end - start < GIVE_BACK_MIN)
        return;
    for (k = 0; k < p->nextents; k++) {
        code_t *xstart = p->extents[k].start, *xend = p->extents[k].end;
        if (xstart <= start && end <= xend) {
            if (end < xend) {
                if (le_grow(&p->extents, &p->extentscap, p->nextents + 1, 2,
                            sizeof *p->extents) < 0)
                    return;
                p->extents[p->nextents].start = end;
                p->extents[p->nextents++].end = xend;
            }
            if (xstart < start)
                p->extents[k].end = start;
            else
                p->extents[k] = p->extents[--p->nextents];
            made_cut(p, start, end);
            le_code_bytes_live -= end - start;
            free_insert(start, end);
            return;
        }
    }
}

/*** Records per address ***/

struct le_addrmap_item_s {
    void *key, *val;
};

/* linear probing; a removal shifts the rest of the run back, so there are
   no tombstones */
static size_t
amap_home(le_addrmap_t *m, void *key)
{
    return (((size_t)key >> 3) * (size_t)0x9E3779B97F4A7C15ULL >> 20) &
           m->mask;
}

static void *
amap_get(le_addrmap_t *m, void *key)
{
    size_t i;
    if (m->items == NULL)
        return NULL;
    for (i = amap_home(m, key); m->items[i].key != NULL; i = (i + 1) & m->mask)
        if (m->items[i].key == key)
            return m->items[i].val;
    return NULL;
}

/* room for one more; -1 if out of memory */
static int
amap_reserve(le_addrmap_t *m)
{
    struct le_addrmap_item_s *old = m->items;
    size_t i, oldsize = old == NULL ? 0 : m->mask + 1;
    size_t size = oldsize ? 2 * oldsize : 64;
    if (2 * (m->n + 1) <= oldsize)
        return 0;
    m->items = PyMem_Calloc(size, sizeof(*old));
    if (m->items == NULL) {
        m->items = old;
        return -1;
    }
    m->mask = size - 1;
    for (i = 0; i < oldsize; i++)
        if (old[i].key != NULL) {
            size_t j = amap_home(m, old[i].key);
            while (m->items[j].key != NULL) j = (j + 1) & m->mask;
            m->items[j] = old[i];
        }
    PyMem_Free(old);
    return 0;
}

/* after amap_reserve; 'key' must be new */
static void
amap_put(le_addrmap_t *m, void *key, void *val)
{
    size_t i = amap_home(m, key);
    while (m->items[i].key != NULL) i = (i + 1) & m->mask;
    m->items[i].key = key;
    m->items[i].val = val;
    m->n++;
}

static void
amap_remove(le_addrmap_t *m, void *key)
{
    size_t i, j;
    if (m->items == NULL)
        return;
    for (i = amap_home(m, key); m->items[i].key != key; i = (i + 1) & m->mask)
        if (m->items[i].key == NULL)
            return;
    m->items[i].key = NULL;
    m->n--;
    /* move back each later item of the run whose home isn't after the hole */
    for (j = (i + 1) & m->mask; m->items[j].key != NULL;
         j = (j + 1) & m->mask) {
        size_t h = amap_home(m, m->items[j].key);
        if (i < j ? (h <= i || h > j) : (h <= i && h > j)) {
            m->items[i] = m->items[j];
            m->items[j].key = NULL;
            i = j;
        }
    }
}

typedef struct {
    PyObject_HEAD le_addrmap_t *map;
    void *key;
    PyObject *value;
} record_t;

/* a GC type for its tp_traverse, which the scan follows; never tracked,
   since only pieces hold records */
static void
record_dealloc(record_t *r)
{
    amap_remove(r->map, r->key);
    Py_XDECREF(r->value);
    PyObject_GC_Del(r);
}

static int
record_traverse(record_t *r, visitproc visit, void *arg)
{
    Py_VISIT(r->value);
    return 0;
}

static PyTypeObject Record_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit.record",
    .tp_basicsize = sizeof(record_t),
    .tp_dealloc = (destructor)record_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = (traverseproc)record_traverse,
};

/* a new record for 'key', which has none: a reference */
static record_t *
record_new(le_addrmap_t *map, void *key)
{
    record_t *r;
    if (amap_reserve(map) < 0)
        OUT_OF_MEMORY();
    r = PyObject_GC_New(record_t, &Record_Type);
    if (r == NULL)
        OUT_OF_MEMORY();
    r->map = map;
    r->key = key;
    r->value = NULL;
    amap_put(map, key, r);
    return r;
}

DEFINEFN PyObject **
psyco_record(le_addrmap_t *map, void *key)
{
    record_t *r = amap_get(map, key);
    if (r != NULL)
        le_piece_pin((PyObject *)r);
    else {
        r = record_new(map, key);
        le_piece_keep((PyObject *)r);
    }
    return &r->value;
}

DEFINEFN PyObject **
le_class_record(le_addrmap_t *map, PyTypeObject *tp)
{
    record_t *r = amap_get(map, tp);
    return r != NULL ? &r->value : &record_new(map, tp)->value;
}

DEFINEFN void
le_class_record_drop(le_addrmap_t *map, PyTypeObject *tp)
{
    Py_XDECREF((PyObject *)amap_get(map, tp));
}

DEFINEFN PyObject *
psyco_record_find(le_addrmap_t *map, void *key)
{
    record_t *r = amap_get(map, key);
    return r != NULL ? r->value : NULL;
}

/*** Finding what code is garbage, and freeing it ***/

/* One way of freeing code: mark the pieces the roots reach through edges,
   and free the rest. The roots are the entry pieces of every code object
   that is alive and warm, every piece a frame runs in (found_return), found
   by the walk of every thread's stack, and every piece a paused
   generator goes on in (found_paused), found by its call address. So what
   drops a root or an edge is all that differs between the ways code
   becomes garbage:
   - a code object dies: its pieces belong to no code object and are no
     longer roots (le_pieces_release);
   - a code object goes cold: not entered through the hook
     (eval_hook.c:le_code_to_run, face_step) nor found running for its
     limit of ticks, it is compiled afresh at its next call and its entry
     pieces are no longer roots, though warm callers' edges still keep
     what they call. A tick is a full collection, a gc.collect() or a run
     asked for as code grows (below), since some versions' collectors run
     few full collections; minor collections aren't seen. The limit starts
     at COLD_MIN and doubles each time, so code that keeps coming back is
     freed less often;
   - a promoted value dies: its site forgets it, dropping the case's edge.

   Code objects aren't tracked by CPython's GC, so it can't see that the
   references compiled code holds belong to its code object: a cycle
   through one, such as a function whose code holds a cached global that
   leads back to it (an exec'd namespace, a namedtuple class), looks alive
   for good. The scan finds those code objects, and the promoted values
   that died, by trial deletion over what pieces reach. Each object reached
   (one with a tp_traverse, a code object with a record, whose references
   are its pieces that weren't compiled for a promoted value, or a piece,
   whose references are what it holds and its edges other than a case's)
   has the references the others hold subtracted from its count; one with
   a reference left is held from elsewhere, so it and all it reaches are
   alive, as is every piece a frame runs in. A code object not found alive
   that way is garbage: no frame runs it (a frame holds its code), and no
   live caller's code jumps into it (a caller holds what it calls or
   inlines). Its record is taken off it and freed, so that a finaliser
   calling it compiles it again; CPython's GC then frees the rest of the
   cycle. What the scan doesn't follow (module objects and their dicts,
   where it stops to stay small, or a reference held outside a piece) only
   makes more look alive. A piece compiled for promoted values is alive
   then too if its code object is and every one of those values is; those
   that are not alive have their cases forgotten. The scan only decides;
   the mark frees.

   It all runs as a pending call (Py_AddPendingCall), between bytecodes in
   the main interpreter and never during a compile, at each full
   collection, told by an object of LeJIT's own that the collector tracks:
   once it is old, only a full collection traverses it, and its traverse
   asks for the call. Unlike a gc.callbacks entry, it costs nothing at the
   other collections and needs no import of gc. It is asked for too once
   the code written since the last run is at least the larger of the code
   live after it and CODE_WRITTEN_MIN, so that code stays under about twice
   its live size and short programs never run it for memory. And it all
   runs at the start of a full collection by gc.collect(), so that
   'del f; gc.collect()' frees what CPython would: gc.collect() is wrapped
   (compact.c:le_gc_hooks_ask) once a record is counted and the program
   has imported gc, as any program calling gc.collect() has. Importing gc
   for it would run importlib's Python code, which LeJIT compiles, in
   every program. Records are counted when a piece of theirs first holds
   a reference (le_piece_keep): one that holds none can't keep anything
   alive. */
#define COLD_MIN 4
#define COLD_RELEASES_MAX 20
#define CODE_WRITTEN_MIN (8L * 1024 * 1024)

#if ALL_CHECKS
DEFINEVAR long le_stat_scans[2];
#endif
DEFINEVAR long le_records_counted = 0;
static long code_written = 0;    /* bytes, since the last mark */
static long code_live_after = 0; /* bytes, after the last mark */
static bool collect_asked = false, collect_full_asked = false;

/* every piece's extents, sorted, while a mark runs */
typedef struct {
    code_t *start, *end;
    le_piece_t *piece;
} piece_extent_t;
static piece_extent_t *pindex = NULL;
static int npindex = 0, pindexcap = 0;

static int
pindex_cmp(const void *a, const void *b)
{
    const piece_extent_t *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

static int
pindex_build(void)
{
    le_piece_t *p;
    int k;
    npindex = 0;
    for (p = all_pieces; p != NULL; p = p->all_next)
        for (k = 0; k < p->nextents; k++) {
            if (le_grow(&pindex, &pindexcap, npindex + 1, 256,
                        sizeof *pindex) < 0)
                return -1;
            pindex[npindex].start = p->extents[k].start;
            pindex[npindex].end = p->extents[k].end;
            pindex[npindex++].piece = p;
        }
    qsort(pindex, npindex, sizeof *pindex, pindex_cmp);
    return 0;
}

/* the piece whose code is at 'p', or NULL */
static le_piece_t *
pindex_find(code_t *p)
{
    int lo = 0, hi = npindex;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (pindex[mid].end <= p)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < npindex && pindex[lo].start <= p ? pindex[lo].piece : NULL;
}

#define SCAN_MAX_NODES ((size_t)1 << 20)
/* the nodes a scan that doesn't prune module globals may reach */
#define SCAN_UNPRUNED_NODES ((size_t)1 << 14)
enum { NODE_GC, NODE_CODE, NODE_PRUNED, NODE_PIECE };
typedef struct {
    void *o; /* a piece's le_piece_t */
    Py_ssize_t refs;
    char kind, alive;
} node_t;

static struct {
    node_t *nodes;
    size_t n;
    int cap;
    le_addrmap_t index; /* object or piece -> node number + 1 */
    size_t *stack;
    size_t nstack;
    int stackcap;
    size_t max;
    bool failed, capped;
} scan;

/* where frames run is not known */
static bool running_unknown;

/* the pieces that hold 'at' and the byte before it (a call at the end of
   an extent returns to the next one) are running, and their code objects
   not cold; false if neither is a piece */
static bool
running_at(code_t *at)
{
    le_piece_t *p[2];
    bool any = false;
    int k;
    p[0] = pindex_find(at - 1);
    p[1] = pindex_find(at);
    for (k = 0; k < 2; k++)
        if (p[k] != NULL) {
            p[k]->running = 1;
            if (p[k]->x != NULL)
                LE_CODE_ENTERED(p[k]->x);
            any = true;
        }
    return any;
}

/* A compiled frame on a thread's stack goes on at 'at', the return
   address of the call it is in: the piece there is a root. One in no
   piece is in code made with no compile running, which is never freed;
   one in no code at all says the walk went wrong. */
static int
found_return(code_t *at, void *unused)
{
    return running_at(at) || psyco_in_code_regions(at) ? 0 : -1;
}

/* A paused generator goes on at 'at', in a piece, which only then is a
   root for it; where 'at' is not known, or not found, every piece of
   those code objects is. Code found paused is not cold. */
static void
found_paused(code_t *at, void *unused)
{
    (void)unused;
    running_at(at);
}

/* every code object with a record and code is a node, so that one only
   garbage reaches is found to be garbage too */
static bool
has_record(PyObject *o)
{
    return le_code_extra_get((PyCodeObject *)o) != NULL;
}

/* the node of 'o', made if it is one; -1 if it isn't or the scan failed */
static long
scan_node(void *o, char kind)
{
    size_t i = (size_t)amap_get(&scan.index, o);
    if (i != 0)
        return i - 1;
    if (kind == NODE_GC || kind == NODE_CODE) {
        PyObject *ob = o;
        if (PyCode_Check(ob) && has_record(ob))
            kind = NODE_CODE;
        /* a type never readied has no type (LE_TYPE_CHECK) */
        else if (Py_TYPE(ob) != NULL && PyObject_IS_GC(ob) &&
                 Py_TYPE(ob)->tp_traverse != NULL)
            kind = NODE_GC;
        else
            return -1;
    }
    if (scan.n >= scan.max) {
        scan.failed = scan.capped = true;
        return -1;
    }
    if (le_grow(&scan.nodes, &scan.cap, scan.n + 1, 1024, sizeof *scan.nodes) <
        0) {
        scan.failed = true;
        return -1;
    }
    if (amap_reserve(&scan.index) < 0) {
        scan.failed = true;
        return -1;
    }
    amap_put(&scan.index, o, (void *)(scan.n + 1));
    scan.nodes[scan.n].o = o;
    /* nothing but pieces and code objects refers to a piece */
    scan.nodes[scan.n].refs =
        kind == NODE_PIECE ? 0 : Py_REFCNT((PyObject *)o);
    scan.nodes[scan.n].kind = kind;
    scan.nodes[scan.n].alive = false;
    return scan.n++;
}

/* calls 'visit' on every object node 'i' holds that the scan follows, and
   'visit_piece' on every piece */
static void
scan_edges(size_t i, visitproc visit, void (*visit_piece)(le_piece_t *))
{
    node_t *nd = &scan.nodes[i];
    if (nd->kind == NODE_CODE) {
        le_code_extra_t *x = le_code_extra_get((PyCodeObject *)nd->o);
        le_piece_t *p;
        for (p = x->pieces; p != NULL; p = p->x_next)
            if (p->nkeys == 0)
                visit_piece(p);
    }
    else if (nd->kind == NODE_PIECE) {
        le_piece_t *p = nd->o;
        size_t j;
        int k;
        for (j = 0; p->pins != NULL && j <= p->pinmask; j++)
            if (p->pins[j] != NULL)
                visit(p->pins[j], NULL);
        for (k = 0; k < p->nedges; k++)
            if (!p->edges[k].is_case)
                visit_piece(p->edges[k].to);
    }
    else if (nd->kind == NODE_GC)
        Py_TYPE((PyObject *)nd->o)->tp_traverse(nd->o, visit, NULL);
}

static int
visit_count(PyObject *o, void *unused)
{
    long i = scan_node(o, NODE_GC);
    if (i >= 0)
        scan.nodes[i].refs--;
    return 0;
}

static void
visit_piece_none(le_piece_t *p)
{
}

static void
push_alive(size_t i)
{
    if (scan.nodes[i].alive)
        return;
    scan.nodes[i].alive = true;
    if (le_grow(&scan.stack, &scan.stackcap, scan.nstack + 1, 1024,
                sizeof *scan.stack) < 0) {
        scan.failed = true;
        return;
    }
    scan.stack[scan.nstack++] = i;
}

static int
visit_alive(PyObject *o, void *unused)
{
    size_t i = (size_t)amap_get(&scan.index, o);
    if (i != 0)
        push_alive(i - 1);
    return 0;
}

static void
visit_piece_alive(le_piece_t *p)
{
    visit_alive((PyObject *)p, NULL);
}

/* everything alive reaches is alive */
static void
propagate(void)
{
    while (scan.nstack > 0 && !scan.failed)
        scan_edges(scan.stack[--scan.nstack], visit_alive, visit_piece_alive);
}

static bool
node_alive(void *o)
{
    size_t k = (size_t)amap_get(&scan.index, o);
    /* what the scan doesn't follow counts as alive */
    return k == 0 || scan.nodes[k - 1].alive;
}

/* a piece compiled for promoted values, which is alive if its code object
   is and every one of them is */
static bool
keys_alive(le_piece_t *p)
{
    int k;
    if (p->x == NULL || !node_alive(le_code_extra_code(p->x)))
        return false;
    for (k = 0; k < p->nkeys; k++)
        if (!node_alive(p->keys[k]))
            return false;
    return true;
}

/* the garbage code objects, as new references, in *out, and the pieces of
   promotion cases found dead in *cases; their count (and *ncases), or -1
   if the scan didn't finish */
static long
scan_find(PyCodeObject ***out, le_piece_t ***cases, long *ncases, bool prune)
{
    le_code_extra_t *x;
    le_piece_t *p;
    PyObject *modules = le_modules_dict();
    Py_ssize_t pos = 0;
    PyObject *k, *m;
    size_t i;
    long n = 0, nc = 0;
    bool changed;
    while (modules != NULL && PyDict_Check(modules) &&
           PyDict_Next(modules, &pos, &k, &m))
        if (PyModule_Check(m)) {
            PyObject *d = PyModule_GetDict(m), *name, *value;
            Py_ssize_t at = 0;
            scan_node(m, NODE_PRUNED);
            if (d == NULL)
                continue;
            scan_node(d, NODE_PRUNED);
            /* what a module's globals hold is alive too: pruned, its
               graph isn't walked, which finds the same garbage, since
               what it reaches is alive. A code object is left to be
               found as one. */
            while (prune && PyDict_Next(d, &at, &name, &value))
                if (PyObject_IS_GC(value) && !PyCode_Check(value))
                    scan_node(value, NODE_PRUNED);
        }
    for (x = le_code_extras; x != NULL; x = x->next)
        if (x->pieces != NULL)
            scan_node(le_code_extra_code(x), NODE_CODE);
    for (p = all_pieces; p != NULL; p = p->all_next) scan_node(p, NODE_PIECE);
    for (i = 0; i < scan.n && !scan.failed; i++)
        scan_edges(i, visit_count, visit_piece_none);
    for (i = 0; i < scan.n && !scan.failed; i++)
        if (scan.nodes[i].refs > 0 || scan.nodes[i].kind == NODE_PRUNED ||
            (scan.nodes[i].kind == NODE_PIECE &&
             (running_unknown || ((le_piece_t *)scan.nodes[i].o)->running)))
            push_alive(i);
    propagate();
    /* then the pieces whose promoted values are alive, until no more are */
    do {
        changed = false;
        for (i = 0; i < scan.n && !scan.failed; i++)
            if (scan.nodes[i].kind == NODE_PIECE && !scan.nodes[i].alive &&
                ((le_piece_t *)scan.nodes[i].o)->nkeys > 0 &&
                keys_alive(scan.nodes[i].o)) {
                push_alive(i);
                propagate();
                changed = true;
            }
    } while (changed && !scan.failed);
    if (scan.failed)
        return -1;
    for (i = 0; i < scan.n; i++)
        if (!scan.nodes[i].alive) {
            if (scan.nodes[i].kind == NODE_CODE)
                n++;
            else if (scan.nodes[i].kind == NODE_PIECE &&
                     ((le_piece_t *)scan.nodes[i].o)->site != NULL)
                nc++;
        }
    if ((n > 0 && (*out = PyMem_Malloc(n * sizeof(PyCodeObject *))) == NULL) ||
        (nc > 0 && (*cases = PyMem_Malloc(nc * sizeof(le_piece_t *))) == NULL))
        return -1;
    n = nc = 0;
    for (i = 0; i < scan.n; i++)
        if (!scan.nodes[i].alive) {
            if (scan.nodes[i].kind == NODE_CODE) {
                Py_INCREF(scan.nodes[i].o);
                (*out)[n++] = scan.nodes[i].o;
            }
            else if (scan.nodes[i].kind == NODE_PIECE &&
                     ((le_piece_t *)scan.nodes[i].o)->site != NULL)
                (*cases)[nc++] = scan.nodes[i].o;
        }
    *ncases = nc;
    return n;
}

static void
scan_clear(void)
{
    PyMem_Free(scan.nodes);
    PyMem_Free(scan.stack);
    PyMem_Free(scan.index.items);
    memset(&scan, 0, sizeof(scan));
}

#if ALL_CHECKS
/* whether 'p' is in a free extent */
static bool
in_free(code_t *p)
{
    int lo = 0, hi = nfree;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (free_ext[mid].end <= p)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < nfree && free_ext[lo].start <= p;
}

/* every jump a piece's code makes into another piece is one of its edges
   (le_reloc_note's notes, which the piece keeps), and none goes into code
   freed since: its piece had no edge to keep it alive */
static void
edges_check(void)
{
    le_piece_t *p;
    int r;
    if (!edges_changed || pindex_build() < 0)
        return;
    edges_changed = false;
    for (p = all_pieces; p != NULL; p = p->all_next)
        for (r = 0; r < p->nrelocs; r++) {
            struct le_reloc_s *x = &p->relocs[r];
            dword_t v;
            code_t *t;
            le_piece_t *q;
            /* a note in code a patch rewrote since is out of date */
            if (x->kind != LE_RELOC_JUMP || !piece_holds_code(p, x->at) ||
                x->end != 4 ||
                !(x->at[-1] == 0xE8 || x->at[-1] == 0xE9 ||
                  (x->at[-2] == 0x0F && (x->at[-1] & 0xF0) == 0x80)))
                continue;
            memcpy(&v, x->at, sizeof(v));
            t = x->at + x->end + v;
            while (pindex_find(t) == NULL && in_regions(t) && t[0] == 0xFF &&
                   t[1] == 0x25 && *(dword_t *)(t + 2) == 0)
                t = *(code_t **)(t + 6);
            q = pindex_find(t);
            if (q == NULL && in_free(t)) {
                char msg[160];
                PyOS_snprintf(msg, sizeof msg,
                              "psyco: the jump at %p goes into freed code "
                              "at %p",
                              (void *)x->at, (void *)t);
                Py_FatalError(msg);
            }
            if (q != NULL && q != p && edge_find(p, q, 0) == NULL &&
                edge_find(p, q, 1) == NULL) {
                char msg[160];
                PyOS_snprintf(msg, sizeof msg,
                              "psyco: the jump at %p goes into another "
                              "piece's code at %p, with no edge to it",
                              (void *)x->at, (void *)t);
                Py_FatalError(msg);
            }
        }
}
#endif

/*** Touch stubs ***/

/* A jump from a piece's code that its stub patched to the code it
   compiled, in the piece 'to' (codemanager.h, "Touch stubs") */
typedef struct le_touch_s {
    void *record;        /* the stub's, which finds it */
    code_t *jump;        /* the end of the jump's rel32 */
    code_t *stub;        /* where it went before it was patched */
    code_t *target;      /* where it went when armed */
    le_piece_t *to;      /* NULL once freed */
    unsigned int idle;   /* marks in a row it stayed armed while 'to''s
                            code ran */
    unsigned char frees; /* times 'to' was freed unused */
    char armed;          /* it goes to its stub, untouched since */
} le_touch_t;

DEFINEVAR unsigned long le_marks = 0;

static le_touch_t *
touch_find(le_piece_t *p, void *record)
{
    int i;
    for (i = 0; i < p->ntouches; i++)
        if (p->touches[i].record == record)
            return &p->touches[i];
    return NULL;
}

/* the jump from 'p''s code into the piece 'to' a stub compiled, or NULL */
static le_touch_t *
touch_to(le_piece_t *p, le_piece_t *to)
{
    int i;
    for (i = 0; i < p->ntouches; i++)
        if (p->touches[i].to == to)
            return &p->touches[i];
    return NULL;
}

/* where the rel32 ending at 'end' goes */
static code_t *
rel32_target(code_t *end)
{
    dword_t v;
    memcpy(&v, end - 4, sizeof(v));
    return end + v;
}

/* where the touch's jump goes */
static code_t *
touch_target(le_touch_t *t)
{
    return rel32_target(t->jump);
}

/* the touch's jump goes to 'to' */
static void
touch_point(le_touch_t *t, code_t *to)
{
    le_patch_rel32(t->jump, to);
}

DEFINEFN code_t *
le_touch_enter(le_piece_t *p, void *record)
{
    le_touch_t *t;
    if (p == NULL || p->ntouches == 0 || (t = touch_find(p, record)) == NULL ||
        !t->armed)
        return NULL;
    t->armed = 0;
    t->idle = 0;
    if (p->x != NULL)
        LE_CODE_ENTERED(p->x);
    touch_point(t, t->target);
    return t->target;
}

/* the jump at 'jump' of 'from''s code, found by 'record', about
   to go from 'stub' to code of the piece 'to', compiled from 'from'; to
   'target', if given, which must be 'to''s code */
static void
touch_add(le_piece_t *from, le_piece_t *to, void *record, code_t *jump,
          code_t *stub, code_t *target)
{
    le_touch_t *t;
    if (from == NULL || to == NULL || from == to || to->from != from ||
        record == NULL || (target != NULL && !piece_holds_code(to, target)))
        return;
    t = touch_find(from, record);
    if (t == NULL) {
        /* with no memory, the jump just isn't armed */
        if (le_grow(&from->touches, &from->touchescap, from->ntouches + 1, 4,
                    sizeof *from->touches) < 0)
            return;
        t = &from->touches[from->ntouches++];
        memset(t, 0, sizeof(*t));
        t->record = record;
        t->jump = jump;
        t->stub = stub;
        /* code compiled again after its piece was freed unused is armed
           as late as that piece's own jump in was */
        if (from->from != NULL) {
            le_touch_t *in = touch_to(from->from, from);
            if (in != NULL)
                t->frees = in->frees;
        }
    }
    t->to = to;
    t->armed = 0;
}

DEFINEFN code_t *
le_jump_target(code_t *end)
{
    return rel32_target(end);
}

DEFINEFN void
le_touch_add(code_t *jump, code_t *target)
{
    le_compiler_t *c = le_compiler();
    le_piece_t *to = c->piece;
    int i;
    /* the compile may have gone on in a shared piece since (an inlined
       level left, a merge point): the jump goes into the open piece it
       began from the stub's */
    for (i = c->nopen_pieces; i-- > 0;)
        if (c->open_pieces[i]->from == c->stub_piece &&
            c->stub_piece != NULL &&
            piece_holds_code(c->open_pieces[i], target)) {
            to = c->open_pieces[i];
            break;
        }
    touch_add(c->stub_piece, to, c->stub_record, jump, rel32_target(jump),
              target);
}

DEFINEFN void
le_touch_add_jump(le_piece_t *from, void *record, code_t *jump, code_t *stub,
                  le_piece_t *to)
{
    touch_add(from, to, record, jump, stub, NULL);
}

DEFINEFN bool
le_touch_known(le_piece_t *p, void *record)
{
    return p != NULL && p->ntouches > 0 && touch_find(p, record) != NULL;
}

DEFINEFN void
le_touch_forget(le_piece_t *p, void *record)
{
    le_touch_t *t;
    if (p == NULL || p->ntouches == 0 || (t = touch_find(p, record)) == NULL)
        return;
    if (t->armed)
        touch_point(t, t->target);
    t->armed = 0;
    t->to = NULL;
}

/* A direct call from a piece's code (codemanager.h) */
typedef struct le_call_touch_s {
    struct le_call_touch_s *next; /* in its piece's list */
    code_t *ret;                  /* the call's return address */
    le_piece_t *to;               /* the piece of the code it calls */
    code_t *target;               /* where it went when armed */
    char far;                     /* a call of R10, loaded by a mov */
    char armed;                   /* it goes to the glue, unused since */
} le_call_touch_t;

/* the armed calls, by return address */
static le_addrmap_t armed_calls;

/* the mov's 64-bit address, before the 3-byte call of R10 */
#define CALL_FAR_ADDRESS(c) ((code_t **)((c)->ret - 3 - sizeof(code_t *)))

static code_t *
call_target(le_call_touch_t *c)
{
    return c->far ? *CALL_FAR_ADDRESS(c) : rel32_target(c->ret);
}

static void
call_point(le_call_touch_t *c, code_t *to)
{
    if (c->far)
        le_patch_word(CALL_FAR_ADDRESS(c), to);
    else
        le_patch_rel32(c->ret, FITS_IN_32BITS(to - c->ret)
                                   ? to
                                   : psyco_code_far_jump(c->ret, to));
}

DEFINEFN void
le_touch_add_call(code_t *ret, bool far, le_piece_t *to)
{
    le_piece_t *from = le_compiler()->piece;
    le_call_touch_t *c;
    if (from == NULL || to == NULL)
        return;
    c = le_piece_arena_alloc(from, sizeof(*c));
    c->ret = ret;
    LE_RELOC_SLOT(&c->ret);
    c->to = to;
    c->far = far;
    c->next = from->calls;
    from->calls = c;
}

DEFINEFN code_t *
le_touch_call_enter(code_t *ret)
{
    le_call_touch_t *c = amap_get(&armed_calls, ret);
    if (c == NULL || !c->armed)
        psyco_fatal_msg("a direct call's touch stub ran for no armed call");
    amap_remove(&armed_calls, ret);
    c->armed = 0;
    call_point(c, c->target);
    if (c->to->x != NULL)
        LE_CODE_ENTERED(c->to->x);
    return c->target;
}

/* the piece's calls are freed with it */
static void
touch_calls_forget(le_piece_t *p)
{
    le_call_touch_t *c;
    for (c = p->calls; c != NULL; c = c->next)
        if (c->armed)
            amap_remove(&armed_calls, c->ret);
}

/* every direct call of the piece goes to the glue, which finds it by its
   return address; with no memory to find it by, it isn't armed */
static void
touch_arm_calls(le_piece_t *p)
{
    le_call_touch_t *c;
    for (c = p->calls; c != NULL; c = c->next)
        if (!c->armed && amap_reserve(&armed_calls) >= 0) {
            c->target = call_target(c);
            call_point(c, le_touch_call_glue);
            c->armed = 1;
            amap_put(&armed_calls, c->ret, c);
        }
}

DEFINEFN bool
le_case_touch(void *site, long key)
{
    le_piece_t *from = le_compiler()->piece, *p;
    int i;
    for (i = 0; from != NULL && i < from->nedges; i++) {
        p = from->edges[i].to;
        if (from->edges[i].is_case && p->site == site && p->site_key == key) {
            if (!p->armed)
                return false;
            p->armed = 0;
            p->touch_idle = 0;
            from->narmed--;
            if (from->x != NULL)
                LE_CODE_ENTERED(from->x);
            return true;
        }
    }
    return false;
}

/* the piece's code object ran since the last mark, while the touch
   stubs into the piece weren't used: so they stand in for unused code in
   warm code, not for a pause with nothing run */
static bool
touch_ran_around(le_piece_t *p)
{
    return p->x != NULL && p->x->entered;
}

/* the edges' jumps that touch stubs stand in for, untouched since they
   were armed while their code ran */
static void
touch_count_unused(void)
{
    le_piece_t *p;
    le_edge_t *e;
    int i;
    for (p = all_pieces; p != NULL; p = p->all_next)
        for (i = 0; i < p->nedges; i++) p->edges[i].unused = 0;
    for (p = all_pieces; p != NULL; p = p->all_next) {
        for (i = 0; i < p->ntouches; i++) {
            le_touch_t *t = &p->touches[i];
            if (t->armed && touch_ran_around(t->to) &&
                ++t->idle >= LE_TOUCH_MARKS(t->frees) &&
                (e = edge_find(p, t->to, 0)) != NULL)
                e->unused++;
        }
        if (p->armed && p->site != NULL && touch_ran_around(p) &&
            ++p->touch_idle >=
                LE_TOUCH_MARKS(psyco_promotion_touch_frees(p->site)) &&
            (e = edge_find(p->site_from, p, 1)) != NULL)
            e->unused++;
    }
}

/* the mark left unmarked pieces only touch stubs reach from pieces it
   marked: their jumps stay on the stubs, which compile again */
static void
touch_free_unused(void)
{
    le_piece_t *p;
    int i;
    for (p = all_pieces; p != NULL; p = p->all_next) {
        if (p->marked)
            for (i = 0; i < p->ntouches; i++) {
                le_touch_t *t = &p->touches[i];
                if (t->armed && !t->to->marked) {
                    le_edge_drop(p, t->to, 0);
                    LE_STAT(le_stat_marks[4]++);
                    t->to = NULL;
                    t->armed = 0;
                    t->idle = 0;
                    if (t->frees < UCHAR_MAX)
                        t->frees++;
                }
            }
        if (!p->marked && p->armed && p->site != NULL &&
            p->site_from->marked) {
            psyco_promotion_touch_free(p->site, p->site_key);
            le_edge_drop(p->site_from, p, 1);
            LE_STAT(le_stat_marks[4]++);
            p->site = NULL;
        }
    }
    for (p = all_pieces; p != NULL; p = p->all_next)
        for (i = 0; i < p->nedges; i++) p->edges[i].unused = 0;
}

/* every jump into a piece not an entry, from code that stays, goes to its
   touch stub, and every case leaves its site's cache */
static void
touch_arm(void)
{
    le_piece_t *p;
    int i;
    le_code_extra_t *x;
    for (x = le_code_extras; x != NULL; x = x->next) x->entered = 0;
    for (p = all_pieces; p != NULL; p = p->all_next) p->narmed = 0;
    for (p = all_pieces; p != NULL; p = p->all_next) {
        touch_arm_calls(p);
        for (i = 0; i < p->ntouches; i++) {
            le_touch_t *t = &p->touches[i];
            if (t->to == NULL || t->armed || t->to->entry)
                continue;
            t->target = touch_target(t);
            touch_point(t, t->stub);
            t->armed = 1;
        }
        if (p->site != NULL && !p->entry &&
            (p->armed || psyco_promotion_arm(p->site, p->site_key))) {
            p->armed = 1;
            p->site_from->narmed++;
        }
    }
}

static bool
cold_limit_reached(le_code_extra_t *x)
{
    return x->cold >= (unsigned int)COLD_MIN << x->releases &&
           x->pieces != NULL && x->entry_point != Py_None;
}

/* marks what the roots reach: running pieces, and entry pieces but those
   of code gone cold if 'skip_cold'; 'stack' has room for every piece. An
   edge whose every jump a touch stub stands in for isn't followed. */
static void
mark(le_piece_t **stack, bool skip_cold)
{
    le_piece_t *p;
    long n = 0;
    int k;
    for (p = all_pieces; p != NULL; p = p->all_next)
        if (running_unknown || p->running ||
            (p->entry &&
             !(skip_cold && p->x != NULL && cold_limit_reached(p->x)))) {
            p->marked = 1;
            stack[n++] = p;
        }
    while (n > 0) {
        p = stack[--n];
        for (k = 0; k < p->nedges; k++)
            if (p->edges[k].n > p->edges[k].unused &&
                !p->edges[k].to->marked) {
                p->edges[k].to->marked = 1;
                stack[n++] = p->edges[k].to;
            }
    }
}

/* the scan, then the mark; 'tick' ages code. Only marks run as code
   grows ('touch') arm touch stubs and free what they stood in for
   unused: full collections can come close together, in a program calling
   gc.collect() often, and would free warm code over and over. */
static void
code_collect(bool tick, bool touch)
{
    PyCodeObject **dead_co = NULL;
    le_code_extra_t **dead = NULL;
    le_piece_t **cases = NULL, **stack = NULL, *p, *next, dropped;
    co_report_t **reports = NULL;
    le_code_extra_t *x;
    long i, n, nc = 0, nall = 0;
    le_classes_let_go(); /* so that the scan can find them garbage */
    /* its own allocations aren't the program's, as a compile's aren't */
    le_untraced_begin();
    memset(&dropped, 0, sizeof(dropped));
    LE_STAT(le_stat_marks[0]++);
    le_marks++;
    le_record_thaws_forget();
    if (tick)
        for (x = le_code_extras; x != NULL; x = x->next)
            if (x->cold < UINT_MAX)
                x->cold++;
    for (p = all_pieces; p != NULL; p = p->all_next) {
        p->marked = p->running = 0;
        nall++;
    }
    running_unknown = false;
    /* where the walk fails every piece is a root, which is safe but frees
       nothing: a walk bug would show only as memory growth */
    if (pindex_build() < 0)
        running_unknown = true;
    else if (le_frames_running(found_return, NULL) < 0) {
#if ALL_CHECKS
        psyco_fatal_msg("the frame walk failed: which code runs is unknown");
#endif
        running_unknown = true;
    }
    le_gen_paused_each(found_paused, NULL);
    /* the scan */
    /* a scan that reaches far is done again with module globals pruned,
       which costs a node for each of them */
    scan.max = SCAN_UNPRUNED_NODES;
    n = scan_find(&dead_co, &cases, &nc, false);
    if (n < 0 && scan.capped) {
        scan_clear();
        scan.max = SCAN_MAX_NODES;
        n = scan_find(&dead_co, &cases, &nc, true);
    }
    scan_clear();
    LE_STAT(le_stat_scans[0]++);
    if (n < 0) {
        PyMem_Free(dead_co);
        PyMem_Free(cases);
        cases = NULL;
        n = nc = 0;
    }
    /* dead values' cases are forgotten */
    for (i = 0; i < nc; i++) {
        psyco_promotion_forget(cases[i]->site, cases[i]->site_key);
        le_edge_drop(cases[i]->site_from, cases[i], 1);
        cases[i]->site = NULL;
    }
    PyMem_Free(cases);
    /* each dead one's report */
    if (n > 0 && ((reports = PyMem_Malloc(n * sizeof(*reports))) == NULL ||
                  (dead = PyMem_Malloc(n * sizeof(*dead))) == NULL)) {
        for (i = 0; i < n; i++)
            Py_DECREF(dead_co[i]); /* found again by the next scan */
        PyMem_Free(reports);
        reports = NULL;
        n = 0;
    }
    /* all records are taken off their code objects before any is freed */
    for (i = 0; i < n; i++) dead[i] = le_code_extra_detach(dead_co[i]);
    for (i = 0; i < n; i++) reports[i] = le_code_extra_free(dead[i]);
    LE_STAT(le_stat_scans[1] += n);
    /* the pieces left were counted in 'nall' or fewer */
    stack = PyMem_Malloc((nall + 1) * sizeof(*stack));
    if (stack == NULL)
        goto done; /* nothing is freed */
    if (touch)
        touch_count_unused();
    /* the entries of code gone cold are no roots: what warm code reaches
       of it stays, the rest is freed, and each piece freed takes its
       state from its code object's record (lejit.c:le_code_extra_freed) */
    mark(stack, tick);
    PyMem_Free(stack);
    for (x = le_code_extras; tick && x != NULL; x = x->next)
        if (cold_limit_reached(x)) {
            for (p = x->pieces; p != NULL && !(p->entry && !p->marked);
                 p = p->x_next);
            if (p == NULL)
                continue; /* each entry kept: cold, but not freed */
            if (x->releases < COLD_RELEASES_MAX)
                x->releases++;
            x->cold = 0;
            LE_STAT(le_stat_marks[3]++);
        }
    if (touch)
        touch_free_unused();
    for (p = all_pieces; p != NULL; p = p->all_next) {
        if (!p->marked)
            piece_drop_edges(p);
        /* nothing keeps the piece it was compiled from */
        else if (p->from != NULL && !p->from->marked)
            p->from = NULL;
    }
    for (p = all_pieces; p != NULL; p = next) {
        next = p->all_next;
        if (!p->marked)
            piece_free(p, &dropped);
    }
done:
    for (i = 0; i < n; i++) psyco_report_free(reports[i]);
    for (i = 0; i < n; i++) Py_DECREF(dead_co[i]);
    PyMem_Free(reports);
    PyMem_Free(dead);
    PyMem_Free(dead_co);
    for (p = all_pieces; p != NULL; p = p->all_next)
        p->marked = p->running = 0;
    if (touch)
        touch_arm();
#if ALL_CHECKS
    edges_check();
#endif
    code_live_after = le_code_bytes_live;
    code_written = 0;
    le_untraced_end();
    pins_drop(&dropped); /* last, since a dealloc may run any code */
    le_classes_let_go();
}

/* nothing is being compiled, on any thread, in the main interpreter */
static bool
collect_allowed(void)
{
    le_compiler_t *c = le_compiler();
    return PyThreadState_GET()->interp == PyInterpreterState_Main() &&
           le_compiles_open == 0 && c->piece == NULL && c->depth == 0 &&
           c->nopen == 0 && c->guard == NULL && !le_is_finalizing();
}

#if ALL_CHECKS
DEFINEFN bool
le_collect_now(void)
{
    if (!collect_allowed())
        return false;
    code_collect(true, true);
    return true;
}
#endif

static int
collect_pending(void *arg)
{
    PyObject *t, *v, *tb;
    bool full = collect_full_asked;
    collect_asked = collect_full_asked = false;
    if (!collect_allowed())
        return 0;
    PyErr_Fetch(&t, &v, &tb);
    code_collect(true, !full);
    PyErr_Restore(t, v, tb);
    return 0;
}

/* asks for code_collect as a pending call */
static void
collect_ask(bool full)
{
    PyObject *t, *v, *tb;
    if (full)
        collect_full_asked = true;
    if (collect_asked || le_is_finalizing())
        return;
    /* some versions set an error when the call can't be added */
    PyErr_Fetch(&t, &v, &tb);
    if (le_pending_call_add(collect_pending, NULL) == 0)
        collect_asked = true;
    else
        PyErr_Clear(); /* a full queue: asked again later */
    PyErr_Restore(t, v, tb);
}

/* 'n' more bytes of code written */
static void
code_written_add(long n)
{
    code_written += n;
    if (code_written >= code_live_after && code_written >= CODE_WRITTEN_MIN)
        collect_ask(false);
}

/* gc.collect() collected at its start (le_collect_at_gc_collect) */
static bool collected_in_gc = false;

static int
collect_clock_traverse(PyObject *self, visitproc visit, void *arg)
{
    if (!collected_in_gc)
        collect_ask(true);
    return 0;
}

static PyTypeObject CollectClock_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit._core.collect_clock",
    .tp_basicsize = sizeof(PyObject),
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = collect_clock_traverse,
};

/* whether func is one of LeJIT's own pending calls */
DEFINEFN bool
le_pending_is_own(int (*func)(void *))
{
    return func == collect_pending || le_compact_pending_is_own(func) ||
           le_records_pending_is_own(func);
}

/* At the start, the scan and the mark; at the end, the mark again while
   a code object with code died since the last, as one in a cycle that
   compiled code isn't part of does (the scan, before, couldn't find it),
   or one only code the mark freed held. */
DEFINEFN void
le_collect_at_gc_collect(bool starting)
{
    PyObject *t, *v, *tb;
    bool was_in_gc = collected_in_gc;
    collected_in_gc = false;
    if ((!starting && !(was_in_gc && released_in_gc)) || !collect_allowed())
        return;
    PyErr_Fetch(&t, &v, &tb);
    do {
        released_in_gc = false;
        code_collect(starting, false);
    } while (!starting && released_in_gc);
    PyErr_Restore(t, v, tb);
    collected_in_gc = starting;
}

static void
le_records_track(le_code_extra_t *x)
{
    if (x->counted)
        return;
    x->counted = 1;
    le_records_counted++;
    le_gc_hooks_ask();
}

DEFINEFN void
le_records_untrack(le_code_extra_t *x)
{
    if (x->counted)
        le_records_counted--;
    x->counted = 0;
}

/* the dealloc of a class made by Python code (a class statement or
   type()): one a C extension made has its own */
static destructor python_class_dealloc;

static bool
has_locals(PyObject *qualname)
{
    static PyObject *marker;
    if (marker == NULL &&
        (marker = PyUnicode_InternFromString("<locals>")) == NULL) {
        PyErr_Clear();
        return false;
    }
    return PyUnicode_Find(qualname, marker, 0, PyUnicode_GET_LENGTH(qualname),
                          1) >= 0;
}

/* Is 'o' what the module named 'module' names at 'qualname', through its
   dict and classes' dicts? */
static bool
module_names(PyObject *module, PyObject *qualname, PyObject *o)
{
    PyObject *d, *found = NULL;
    Py_ssize_t start = 0, i, n;
    if (module == NULL || !PyUnicode_Check(module) || qualname == NULL ||
        !PyUnicode_Check(qualname) || has_locals(qualname))
        return false;
    d = le_modules_dict();
    if (d != NULL && PyDict_CheckExact(d))
        found = PyDict_GetItem(d, module);
    if (found == NULL || !PyModule_Check(found))
        return false;
    n = PyUnicode_GET_LENGTH(qualname);
    d = PyModule_GetDict(found);
    for (i = 0; i <= n; i++) {
        PyObject *part;
        if (i < n && PyUnicode_READ_CHAR(qualname, i) != '.')
            continue;
        if (d == NULL || !PyDict_CheckExact(d))
            return false;
        part = PyUnicode_Substring(qualname, start, i);
        if (part == NULL) {
            PyErr_Clear();
            return false;
        }
        found = PyDict_GetItem(d, part);
        Py_DECREF(part);
        if (found == NULL)
            return false;
        d = PyType_Check(found) ? le_type_dict((PyTypeObject *)found) : NULL;
        start = i + 1;
    }
    if (found != o && (Py_TYPE(found) == &PyStaticMethod_Type ||
                       Py_TYPE(found) == &PyClassMethod_Type)) {
        /* a member: no Python code runs */
        PyObject *func = PyObject_GetAttrString(found, "__func__");
        if (func == NULL)
            PyErr_Clear();
        Py_XDECREF(func);
        return func == o;
    }
    return found == o;
}

/* Does 'o' look as if it may die while code specialised on it lives? A
   function or a class made by Python code that its module doesn't name:
   one made inside a function ('<locals>' in its qualified name), by
   exec() or type(), or replaced; not one a module names, which lives as
   long as it. And a bound method, which each attribute read makes afresh:
   one a program keeps, in a module's global say, is a hook it may put
   back. Getting it wrong costs memory, never correctness. Only dict
   lookups, so no Python code runs. */
static bool
looks_short_lived(PyObject *o)
{
    PyTypeObject *tp = (PyTypeObject *)o;
    if (PyMethod_Check(o))
        return true;
    if (PyFunction_Check(o)) {
        PyFunctionObject *f = (PyFunctionObject *)o;
        return !module_names(f->func_module, f->func_qualname, o);
    }
    if (!LE_TYPE_CHECK(o) || !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        tp->tp_dealloc != python_class_dealloc)
        return false;
    return !module_names(PyDict_GetItemString(le_type_dict(tp), "__module__"),
                         ((PyHeapTypeObject *)tp)->ht_qualname, o);
}

DEFINEFN bool
le_looks_short_lived(PyObject *o)
{
    return looks_short_lived(o);
}

/* an object constant the piece holds a reference to (sk_new), not a
   static type */
static PyObject *
held_object(source_known_t *sk)
{
    PyObject *p = (PyObject *)sk->value;
    if ((sk->refcount1_flags & (SkFlagPyObj | SkFlagBorrowed)) !=
            SkFlagPyObj ||
        p == NULL ||
        (LE_TYPE_CHECK(p) &&
         !(((PyTypeObject *)p)->tp_flags & Py_TPFLAGS_HEAPTYPE)))
        return NULL;
    return p;
}

static void
add_keys(le_piece_t *piece, source_known_t *sk)
{
    PyObject *p = held_object(sk);
    if (p != NULL && looks_short_lived(p))
        piece_add_key(piece, p);
}

DEFINEFN void
le_piece_add_keys(vinfo_array_t *a)
{
    int i;
    if (le_compiler()->piece == NULL)
        return;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (is_compiletime(v->source))
            add_keys(le_compiler()->piece, CompileTime_Get(v->source));
        if (v->type_hint != NULL)
            add_keys(le_compiler()->piece, v->type_hint);
        if (v->array != NullArray)
            le_piece_add_keys(v->array);
    }
}

DEFINEFN void
le_piece_set_case(long key, bool is_object, void *site, le_piece_t *from)
{
    le_piece_t *p = le_compiler()->piece;
    if (p == NULL || from == NULL)
        return;
    le_edge_drop(from, p, 0);
    le_edge_add(from, p, 1);
    p->site = site;
    p->site_key = key;
    p->site_from = from;
    if (is_object && looks_short_lived((PyObject *)key))
        piece_add_key(p, (PyObject *)key);
}

DEFINEFN void
le_case_drop(void *site, long key)
{
    le_piece_t *from = le_compiler()->piece, *p;
    int i;
    for (i = 0; from != NULL && i < from->nedges; i++) {
        p = from->edges[i].to;
        if (from->edges[i].is_case && p->site == site && p->site_key == key) {
            p->site = NULL;
            le_edge_drop(from, p, 1);
            return;
        }
    }
}

/* whether the piece 'k', compiled for promoted values, may be the only
   one to keep 'p' alive: one of those values, or something it holds that
   looks short-lived */
static bool
held_for_values(le_piece_t *k, PyObject *p)
{
    int i;
    for (i = 0; i < k->nkeys; i++)
        if (k->keys[i] == p)
            return true;
    return piece_holds(k, p) && looks_short_lived(p);
}

/* every object constant in 'a' is one 'shared' can hold; with 'shared',
   it holds them, and the type hints that 'k' may be the only one to keep
   are dropped (they are only hints) */
static bool
shared_holds_all(le_piece_t *k, vinfo_array_t *a, le_piece_t *shared)
{
    int i;
    for (i = a->count; i--;) {
        vinfo_t *v = a->items[i];
        PyObject *p;
        if (v == NULL)
            continue;
        if (is_compiletime(v->source) &&
            (p = held_object(CompileTime_Get(v->source))) != NULL) {
            if (shared == NULL && held_for_values(k, p))
                return false;
            if (shared != NULL) {
                Py_INCREF(p);
                piece_keep(shared, p);
            }
        }
        if (shared != NULL && v->type_hint != NULL &&
            (p = held_object(v->type_hint)) != NULL) {
            if (held_for_values(k, p)) {
                sk_decref(v->type_hint);
                v->type_hint = NULL;
            }
            else {
                Py_INCREF(p);
                piece_keep(shared, p);
            }
        }
        if (v->array != NullArray && !shared_holds_all(k, v->array, shared))
            return false;
    }
    return true;
}

/* whether le_piece_continue_shared would go on in a shared piece */
DEFINEFN bool
le_piece_may_share(vinfo_array_t *a)
{
    le_piece_t *k = le_compiler()->piece;
    return k != NULL && k->nkeys > 0 && shared_holds_all(k, a, NULL);
}

DEFINEFN bool
le_piece_continue_shared(vinfo_array_t *a)
{
    le_piece_t *k = le_compiler()->piece, *shared;
    if (k == NULL || k->nkeys == 0 || !shared_holds_all(k, a, NULL))
        return false;
    shared = le_piece_begin(k->x, NULL);
    le_edge_add(k, shared, 0);
    shared_holds_all(k, a, shared);
    le_compiler()->piece = shared;
    return true;
}

static void
collect_init(void)
{
    PyObject *c;
    if (PyType_Ready(&Record_Type) < 0)
        PyErr_Clear();
    /* held for good */
    if (PyType_Ready(&CollectClock_Type) == 0) {
        PyObject *clock =
            (PyObject *)PyObject_GC_New(PyObject, &CollectClock_Type);
        if (clock != NULL)
            PyObject_GC_Track(clock);
    }
    PyErr_Clear();
    c = PyObject_CallFunction((PyObject *)&PyType_Type, "s()N", "C",
                              PyDict_New());
    /* c is held for good, as a class freed is left for the user's next
       gc.collect() */
    if (c != NULL)
        python_class_dealloc = ((PyTypeObject *)c)->tp_dealloc;
    else
        PyErr_Clear(); /* then no class is a promoted value kept apart */
}

DEFINEVAR unsigned long psyco_next_serial = 0;

#if LE_CODESTATS
DEFINEVAR PyObject *psyco_codestats_buffers =
    NULL; /* kind -> [count, bytes] */
DEFINEFN void
psyco_codestats_buffer(const char *kind, code_t *start, code_t *end)
{
    long n = end - start;
    PyObject *e;
    if (psyco_codestats_buffers == NULL &&
        (psyco_codestats_buffers = PyDict_New()) == NULL)
        OUT_OF_MEMORY();
    e = PyDict_GetItemString(psyco_codestats_buffers, kind);
    if (e == NULL) {
        e = Py_BuildValue("[ll]", 0L, 0L);
        if (e == NULL ||
            PyDict_SetItemString(psyco_codestats_buffers, kind, e) < 0)
            OUT_OF_MEMORY();
        Py_DECREF(e);
    }
    PyList_SetItem(e, 0,
                   PyLong_FromLong(PyLong_AsLong(PyList_GET_ITEM(e, 0)) + 1));
    PyList_SetItem(e, 1,
                   PyLong_FromLong(PyLong_AsLong(PyList_GET_ITEM(e, 1)) + n));
}
#endif
/*** Each thread's compile state ***/

DEFINEVAR _Thread_local le_compiler_t *le_compiler_here
    __attribute__((tls_model("initial-exec"))) = NULL;
DEFINEVAR int le_compiles_open = 0;
#if LE_GC_IN_ALLOCATION
/* the collector's flag when the first compile opened */
static int collecting_was;

DEFINEFN void
le_collections_hold(void)
{
    int *collecting = le_gc_collecting();
    collecting_was = *collecting;
    *collecting = 1;
}

/* Only a clear flag is put back. A set one was a collection's on another
   thread, whose finaliser let this thread take the GIL; that collection
   clears the flag itself when it ends, which may be before the compiles
   here do, and setting it again then would stop collections for good. */
DEFINEFN void
le_collections_release(void)
{
    if (!collecting_was)
        *le_gc_collecting() = 0;
}
#endif
static pthread_key_t compiler_key;
static pthread_once_t compiler_key_once = PTHREAD_ONCE_INIT;

/* the thread ends: its arrays are raw memory, freed without the GIL */
static void
compiler_free(void *p)
{
    le_compiler_t *c = p;
    if (le_compiler_here == c)
        le_compiler_here = NULL;
    PyMem_RawFree(c->journal);
    PyMem_RawFree(c->open_ext);
    PyMem_RawFree(c->open_pieces);
#if ALL_CHECKS
    PyMem_RawFree(c->made);
    PyMem_RawFree(c->notes);
#endif
    free(c);
}

static void
compiler_key_make(void)
{
    if (pthread_key_create(&compiler_key, compiler_free) != 0)
        Py_FatalError("LeJIT: no thread-local key for compiling");
}

DEFINEFN le_compiler_t *
le_compiler_make(void)
{
    le_compiler_t *c = calloc(1, sizeof *c);
    if (c == NULL)
        Py_FatalError("LeJIT: out of memory for a thread's compile state");
    pthread_once(&compiler_key_once, compiler_key_make);
    if (pthread_setspecific(compiler_key, c) != 0)
        Py_FatalError("LeJIT: out of memory for a thread's compile state");
    le_compiler_here = c;
    return c;
}

/*** The compiler's allocations, kept out of tracemalloc ***/

/* Plain CPython makes none of the compiler's allocations, so while
   tracemalloc traces they are made past it, in every domain (pymalloc
   takes large blocks from the raw one): by the allocators it was
   installed over, those seen the last time a compile started while
   nothing traced. A block freed or reallocated is forgotten by
   tracemalloc too, as its own hooks do, so no trace outlives its block.
   Each hook's context is the allocator under it, as tracemalloc's is:
   another thread allocating raw memory without the GIL while the hooks
   are swapped may read one's function with the other's context. */
typedef struct {
    PyMemAllocatorDomain domain;
    PyMemAllocatorEx under, traced;
} untraced_domain_t;
static untraced_domain_t untraced_domains[3] = {
    {PYMEM_DOMAIN_RAW}, {PYMEM_DOMAIN_MEM}, {PYMEM_DOMAIN_OBJ}};
/* 'untraced': the hooks are in; 'untraced_users': the begins not yet
   ended, on every thread, the first putting the hooks in and the last
   taking them out */
static bool have_under = false, untraced = false;
static int untraced_users = 0;

/* tracemalloc's domain for PyMem and PyObject blocks */
#define LE_TRACEMALLOC_DOMAIN 0

static void *
untraced_malloc(void *ctx, size_t size)
{
    PyMemAllocatorEx *a = ctx;
    return a->malloc(a->ctx, size);
}

static void *
untraced_calloc(void *ctx, size_t nelem, size_t elsize)
{
    PyMemAllocatorEx *a = ctx;
    return a->calloc(a->ctx, nelem, elsize);
}

static void *
untraced_realloc(void *ctx, void *ptr, size_t size)
{
    PyMemAllocatorEx *a = ctx;
    if (ptr != NULL)
        PyTraceMalloc_Untrack(LE_TRACEMALLOC_DOMAIN, (uintptr_t)ptr);
    return a->realloc(a->ctx, ptr, size);
}

static void
untraced_free(void *ctx, void *ptr)
{
    PyMemAllocatorEx *a = ctx;
    if (ptr == NULL)
        return;
    a->free(a->ctx, ptr);
    PyTraceMalloc_Untrack(LE_TRACEMALLOC_DOMAIN, (uintptr_t)ptr);
}

static bool
same_allocator(PyMemAllocatorEx *a, PyMemAllocatorEx *b)
{
    return a->ctx == b->ctx && a->malloc == b->malloc &&
           a->calloc == b->calloc && a->realloc == b->realloc &&
           a->free == b->free;
}

/* _tracemalloc.is_tracing, once _tracemalloc is imported */
static PyObject *is_tracing_fn = NULL;

/* 1 if tracemalloc traces, 0 if not, -1 if that can't be told. It can
   trace with its module not imported only if started as Python started
   (codemanager_init imports it then). */
DEFINEFN int
le_tracemalloc_tracing(void)
{
    PyObject *t, *v, *tb, *r;
    int result = -1;
    PyErr_Fetch(&t, &v, &tb);
    if (is_tracing_fn == NULL) {
        PyObject *name = PyUnicode_FromString("_tracemalloc");
        PyObject *m = name == NULL ? NULL : PyImport_GetModule(name);
        Py_XDECREF(name);
        if (m != NULL) {
            is_tracing_fn = PyObject_GetAttrString(m, "is_tracing");
            Py_DECREF(m);
        }
        else if (!PyErr_Occurred())
            result = 0;
    }
    if (is_tracing_fn != NULL) {
        r = PyObject_CallObject(is_tracing_fn, NULL);
        if (r != NULL) {
            result = PyObject_IsTrue(r);
            Py_DECREF(r);
        }
    }
    PyErr_Clear();
    PyErr_Restore(t, v, tb);
    return result;
}

DEFINEFN void
le_untraced_begin(void)
{
    PyMemAllocatorEx now[3];
    int i, tracing;
    if (untraced_users++ > 0)
        return;
    /* tracemalloc hooks every domain: the object one tells */
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &now[2]);
    if (have_under && same_allocator(&now[2], &untraced_domains[2].under))
        return; /* nothing is installed over them */
    for (i = 0; i < 2; i++)
        PyMem_GetAllocator(untraced_domains[i].domain, &now[i]);
    tracing = le_tracemalloc_tracing();
    if (tracing == 0) {
        for (i = 0; i < 3; i++) untraced_domains[i].under = now[i];
        have_under = true;
    }
    if (tracing != 1 || !have_under)
        return;
    for (i = 0; i < 3; i++) {
        PyMemAllocatorEx hook = {&untraced_domains[i].under, untraced_malloc,
                                 untraced_calloc, untraced_realloc,
                                 untraced_free};
        untraced_domains[i].traced = now[i];
        PyMem_SetAllocator(untraced_domains[i].domain, &hook);
    }
    untraced = true;
}

DEFINEFN void
le_untraced_object_allocator_changed(void)
{
    if (have_under && !untraced)
        PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &untraced_domains[2].under);
}

DEFINEFN void
le_untraced_end(void)
{
    int i;
    extra_assert(untraced_users > 0);
    if (--untraced_users > 0 || !untraced)
        return;
    untraced = false;
    /* tracemalloc's own, unless something replaced the hook meanwhile (a
       tracemalloc.stop() run by the compile) */
    for (i = 0; i < 3; i++) {
        PyMemAllocatorEx now;
        PyMem_GetAllocator(untraced_domains[i].domain, &now);
        if (now.malloc == untraced_malloc)
            PyMem_SetAllocator(untraced_domains[i].domain,
                               &untraced_domains[i].traced);
    }
}

#if ALL_CHECKS
DEFINEVAR long psyco_stat_compile_ns[LE_ENTER_KINDS];
DEFINEVAR long psyco_stat_compile_count[LE_ENTER_KINDS];
#endif
#if ALL_CHECKS || LE_CODESTATS
DEFINEVAR int psyco_stat_compile_kind = 0;

DEFINEFN long
le_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000L + t.tv_nsec;
}
#endif

/* The blocks registered under the open compile guards (le_compiler_t's
   journal), each guard's above where it began: unregistered if its compile
   is abandoned, published when it ends (psyco_guard_pop). Until then each
   is its compile's own (CodeBufferObject.pending): another compile's
   compare passes over it, as its code may not be written yet, and code it
   would reach may not be either. */
static void
journal_add(CodeBufferObject *b, global_entries_t *ge)
{
    le_compiler_t *c = le_compiler();
    le_compile_guard_t *g = c->guard;
    if (g == NULL) {
        ge->published++;
        return;
    }
    if (le_grow_raw(&c->journal, &c->journalcap, c->njournal + 1, 64,
                    sizeof *c->journal) < 0)
        OUT_OF_MEMORY();
    c->journal[c->njournal++] = b;
    b->pending = g;
    if (g->first == NULL) {
        g->first = b;
        g->first_published = ge->published;
    }
}

/* What the compile under 'g' listed and began goes: its blocks leave their
   lists, its open extents and the pieces it began hold nothing that is
   used. No edge leads to them, so the next mark frees them. */
static void
guard_undo(le_compiler_t *c, le_compile_guard_t *g)
{
    psyco_park_offer(NULL, NULL);
    while (c->njournal > g->njournal) {
        CodeBufferObject *b = c->journal[--c->njournal];
        if (b->ge != NULL)
            codebuf_unlist(b);
    }
    while (c->nopen > g->nopen) {
        open_extent_t x = c->open_ext[--c->nopen];
        if (!x.room) /* a room is its holder's already */
            piece_add_extent(x.piece, x.start, x.end);
    }
    while (c->nopen_pieces > g->npieces) {
        le_piece_t *p = c->open_pieces[--c->nopen_pieces];
        if (p->from != NULL)
            le_edge_drop(p->from, p, 0);
        if (p->site_from != NULL) {
            le_edge_drop(p->site_from, p, 1);
            p->site = NULL;
        }
        p->entry = 0;
        p->open = 0;
    }
    g->first = NULL;
    psyco_compile_abandoned();
}

DEFINEFN void
psyco_guard_undo(void)
{
    le_compiler_t *c = le_compiler();
    guard_undo(c, c->guard);
    LE_STAT(le_stat_compiles_dropped++);
}

#if ALL_CHECKS
DEFINEVAR long le_stat_compiles_dropped = 0;
#endif

DEFINEFN CodeBufferObject *
psyco_published_same(CodeBufferObject *b)
{
    le_compiler_t *c = le_compiler();
    le_compile_guard_t *g = c->guard;
    global_entries_t *ge = b->ge;
    int i;
    if (g == NULL || g->first != b || ge == NULL ||
        ge->published == g->first_published)
        return b;
    for (i = ge_count(ge); i--;) {
        CodeBufferObject *same = ge_blocks(ge)[i];
        if (same->pending == NULL &&
            psyco_same_snapshot(&b->snapshot, &same->snapshot)) {
            psyco_guard_undo();
            return same;
        }
    }
    return b;
}

#if ALL_CHECKS
DEFINEVAR long psyco_fail_after[LE_FAIL_SITES];
#endif

DEFINEFN void
psyco_guard_push(le_compile_guard_t *g)
{
    le_compiler_t *c = le_compiler();
    PyThreadState *ts = PyThreadState_GET();
    g->prev = c->guard;
    g->piece = c->piece;
    g->npieces = c->nopen_pieces;
    g->depth = c->depth;
    g->nopen = c->nopen;
    g->njournal = c->njournal;
    g->tries = 0;
    g->first = NULL;
    if (c->guard == NULL && (reserve == NULL || spare_code == NULL))
        reserve_refill(); /* not while a compile may need what was released */
    le_exc_get_current(ts, &g->exc_type, &g->exc_value, &g->exc_tb);
    g->keep_facts = c->keep_facts;
    g->offered_ps = c->offered_ps;
    g->offered_po = c->offered_po;
    c->keep_facts = false;
    c->offered_ps = NULL;
    c->offered_po = NULL;
#if ALL_CHECKS
    g->respawn_file = psyco_respawn_file;
    g->respawn_line = psyco_respawn_line;
    g->nmade = c->nmade;
    g->nnotes = c->nnotes;
#endif
    c->guard = g;
}

DEFINEFN void
psyco_guard_pop(le_compile_guard_t *g)
{
    le_compiler_t *c = le_compiler();
    extra_assert(c->guard == g);
#if ALL_CHECKS
    /* the compile is done: running out of memory as its code moves stops
       the process, as no guard catches it */
    c->guard = NULL;
    psyco_code_move_made(g->nmade, g->nnotes);
#endif
    c->guard = g->prev;
    while (c->njournal > g->njournal) {
        CodeBufferObject *b = c->journal[--c->njournal];
        if (b->ge != NULL) {
            b->pending = NULL;
            b->ge->published++;
        }
    }
    c->keep_facts = g->keep_facts;
    c->offered_ps = g->offered_ps;
    c->offered_po = g->offered_po;
}

DEFINEFN void
psyco_guard_retry(le_compile_guard_t *g)
{
    if (g->tries == LE_GUARD_RETRIES)
        reserve_release();
    else if (g->tries > LE_GUARD_RETRIES) {
        psyco_guard_pop(g);
        psyco_out_of_memory(__FILE__, __LINE__);
    }
}

DEFINEFN void
psyco_guard_abandon(void)
{
    le_compiler_t *c = le_compiler();
    le_compile_guard_t *g = c->guard;
    PyThreadState *ts = PyThreadState_GET();
    PyObject *type, *value, *tb;
    /* nothing below may run out of memory under this guard again */
    c->guard = g->prev;
    c->room_site = NULL;
    guard_undo(c, g);
    c->piece = g->piece;
    c->depth = g->depth;
#if ALL_CHECKS
    /* the jump skipped LE_RESPAWN_SITE's restore: the next point recorded
       would carry the abandoned one's site, which its replay can't match */
    psyco_respawn_file = g->respawn_file;
    psyco_respawn_line = g->respawn_line;
#endif
    le_exc_get_current(ts, &type, &value, &tb);
    if (type != g->exc_type || value != g->exc_value || tb != g->exc_tb) {
        PyErr_Clear();
        if (g->exc_type != NULL)
            PyErr_NoMemory(); /* the compile lost the run-time exception */
    }
    g->tries++;
    c->guard = g;
    siglongjmp(g->env, 1);
}

/*** Blocks ***/

/* A block (CodeBufferObject) is held by its piece, which takes the new
   reference: it is returned borrowed. A registered one is held by its
   list too, which it leaves when its compile is abandoned or its piece is
   released while the list lives on. */
static void
piece_add_buffer(le_piece_t *o, CodeBufferObject *b)
{
    b->piece = o;
    if (o == NULL)
        return; /* kept for good */
    if (le_grow(&o->bufs, &o->bufscap, o->nbufs + 1, 4, sizeof *o->bufs) < 0)
        OUT_OF_MEMORY();
    o->bufs[o->nbufs++] = b;
}

static void
codebuf_unlist(CodeBufferObject *b)
{
    if (ge_remove(b->ge, b))
        psyco_ge_changed(b->ge);
    b->ge = NULL;
}

static PyTypeObject CodeBuffer_Type, CodeBufferShort_Type,
    CodeBufferSummary_Type;

/* a block at 'codestart' of the state 'po' (none if NULL), registered in
   'ge' if both are given; 'po' then compiles as that block */
static CodeBufferObject *
codebuf_new(PsycoObject *po, global_entries_t *ge, code_t *codestart,
            bool proxy)
{
    CodeBufferObject *b;
    PyTypeObject *tp;

    if (po == NULL || ge == NULL)
        tp = &CodeBuffer_Type;
    else if (psyco_summary_short(&po->vlocals))
        tp = &CodeBufferShort_Type;
    else
        tp = &CodeBufferSummary_Type;
    b = PyObject_New(CodeBufferObject, tp);
    if (b == NULL || LE_FAIL(LE_FAIL_CODEBUF))
        OUT_OF_MEMORY();
    b->serial = psyco_next_serial++;
    b->ge = NULL;
    b->log = NULL;
    b->codestart = codestart;
    b->pending = NULL;
    LE_RELOC_SLOT(&b->codestart);
    /* in the journal before it is registered, so that running out of
       memory can't leave it registered */
    if (po != NULL && ge != NULL)
        journal_add(b, ge);

    fpo_mark_new(&b->snapshot);
    if (po == NULL)
        fpo_mark_unused(&b->snapshot);
    else {
        if (is_respawning(po))
            Py_FatalError("psyco: internal bug: respawning in codebuf_new()");
        if (ge != NULL || !psyco_park_take(&b->snapshot, po, b))
            fpo_build(&b->snapshot, po);
        /* a replay starts from the snapshot alone */
        frozen_unkept_clear(&po->pr);
        psyco_facts_settle(po, &b->snapshot);
        if (ge != NULL) {
            if (tp == &CodeBufferShort_Type)
                psyco_summary_build_short(&b->summary.head, &po->vlocals);
            else
                psyco_summary_build(&b->summary.full, &po->vlocals);
            if (ge_add(ge, b) < 0)
                OUT_OF_MEMORY();
            b->ge = ge;
        }
        po->respawn_cnt = 0;
        po->respawn_proxy = b;
    }
    piece_add_buffer(le_compiler()->piece, b);
    return b;
}

DEFINEFN
CodeBufferObject *
psyco_new_code_buffer(PsycoObject *po, global_entries_t *ge, code_t **limit)
{
    return codebuf_new(po, ge, psyco_code_open(limit), false);
}

DEFINEFN
CodeBufferObject *
psyco_proxy_code_buffer(PsycoObject *po, global_entries_t *ge)
{
    return codebuf_new(po, ge, po->code, true);
}

static PyObject *
codebuf_repr(CodeBufferObject *self)
{
    return PyUnicode_FromFormat("<code buffer ptr %p at %p>", self->codestart,
                                self);
}

#if ALL_CHECKS
DEFINEVAR long psyco_stat_code_buffers_freed = 0;
#endif

static void
codebuf_dealloc(CodeBufferObject *self)
{
    LE_STAT(psyco_stat_code_buffers_freed++);
    /* freed while a compile is open: the slot is not patched when it ends */
    le_reloc_forget(0, (code_t *)&self->codestart,
                    (code_t *)(&self->codestart + 1));
    fpo_release(&self->snapshot);
    PyObject_Del(self);
}

#define CODEBUF_TYPE(size)                                     \
    {                                                          \
        PyVarObject_HEAD_INIT(NULL, 0).tp_name = "CodeBuffer", \
        .tp_basicsize = (size),                                \
        .tp_dealloc = (destructor)codebuf_dealloc,             \
        .tp_repr = (reprfunc)codebuf_repr,                     \
    }
/* the three sizes of CodeBufferObject (codemanager.h) */
static PyTypeObject CodeBuffer_Type =
    CODEBUF_TYPE(offsetof(CodeBufferObject, summary));
static PyTypeObject CodeBufferShort_Type = CODEBUF_TYPE(
    offsetof(CodeBufferObject, summary) + sizeof(fz_summary_head_t));
static PyTypeObject CodeBufferSummary_Type =
    CODEBUF_TYPE(sizeof(CodeBufferObject));

DEFINEFN
void
codemanager_init(void)
{
    PyType_Ready(&CodeBuffer_Type);
    PyType_Ready(&CodeBufferShort_Type);
    PyType_Ready(&CodeBufferSummary_Type);
    collect_init();
    /* started as Python started, tracemalloc may trace with its module
       not imported */
    {
        const char *env = getenv("PYTHONTRACEMALLOC");
        PyObject *xoptions = PySys_GetXOptions();
        if ((env != NULL && env[0] != '\0') ||
            (xoptions != NULL &&
             PyDict_GetItemString(xoptions, "tracemalloc") != NULL)) {
            PyObject *m = PyImport_ImportModule("_tracemalloc");
            if (m != NULL) {
                is_tracing_fn = PyObject_GetAttrString(m, "is_tracing");
                Py_DECREF(m);
            }
        }
        PyErr_Clear();
    }
}