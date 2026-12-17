/***************************************************************/
/***         Support to manage the emitted code chunks         ***/
/***************************************************************/

#ifndef _CODEMANAGER_H
#define _CODEMANAGER_H

#include "psyco.h"
#include "dispatcher.h"

/* Executable memory (codemanager.c). psyco_code_open gives an extent to
   write code into, up to '*limit' and GUARANTEED_MINIMUM past it
   (psyco.h). psyco_code_close ends the extent 'end' is in at 'end',
   giving back the rest; psyco_code_continue ends the one '*pcode' is in
   with a jump to a new one, which '*pcode' and '*plimit' then describe.
   An open extent's limit leaves RECORDS_ROOM for psyco_code_record and
   psyco_code_stub. psyco_code_take gives 'n' bytes at once. What is
   written is held by the piece current when its extent was opened
   (taken). */
EXTERNFN code_t *
psyco_code_open(code_t **limit);
EXTERNFN void
psyco_code_close(code_t *end);
EXTERNFN void
psyco_code_continue(code_t **pcode, code_t **plimit);
EXTERNFN code_t *
psyco_code_take(size_t n);
/* A call's inline code (returns.h) is compiled into the room kept after
   the jump that ends its block: psyco_code_close keeps up to
   EXTENT_PREFERRED bytes after it, at least EXTENT_MIN, for the site
   le_return_site_wants_room named, in 'site->room', held by the piece
   that holds the code before it, with which it moves and is freed, but
   not counted as written. psyco_code_open_room opens [start, end) of the
   piece 'owner' as an extent of the current piece, as psyco_code_open
   would, its records written down from 'end'; closed, what was written
   counts as code and the rest goes back, or, if a call ends the code
   written there, is that call's room. psyco_code_room_give_back gives
   back a room never opened. */
EXTERNFN void
psyco_code_open_room(le_piece_t *owner, code_t *start, code_t *end,
                     code_t **limit);
EXTERNFN void
psyco_code_room_give_back(le_piece_t *owner, code_t *start, code_t *end);
/* 'size' bytes (at most RECORDS_ROOM) in the extent 'code' is in, for a
   call record (frames.h), zeroed: written down from the extent's end,
   with '*limit', the writer's, kept GUARANTEED_MINIMUM and RECORDS_ROOM
   below them. Taken at 'code', between blocks or inside one (a call on a
   path taken only at run time), so that the block stays clear of them:
   RECORDS_ROOM leaves room for a block's GUARANTEED_MINIMUM bytes and
   its records. Held with the code and freed with it. NULL if 'code' is
   in no open extent. */
EXTERNFN void *
psyco_code_record(code_t *code, code_t **limit, size_t size);
/* the same, unaligned and not zeroed, for a stub's code
   (dispatcher.c:psyco_new_stub): a piece's stubs are at the end of its
   own extents, but not of a call's room (psyco_code_open_room) */
EXTERNFN code_t *
psyco_code_stub(code_t *code, code_t **limit, size_t size);
#define RECORDS_ROOM (GUARANTEED_MINIMUM + 1024)
/* the extents open now: a new block is compiled at once only while fewer
   than OPEN_EXTENTS_MAX are, and starts with a coding pause otherwise
   (vcompiler.c:psyco_compile_code) */
EXTERNFN int
psyco_code_open_count(void);
#define OPEN_EXTENTS_MAX 5
/* whether 'p' is in one of the regions compiled code is written in,
   which stay mapped */
EXTERNFN bool
psyco_in_code_regions(const void *p);

#if LE_CODESTATS
/* bytes and count of the code closed, by kind */
EXTERNVAR PyObject *psyco_codestats_buffers;
EXTERNFN void
psyco_codestats_buffer(const char *kind, code_t *start, code_t *end);
#else
#define psyco_codestats_buffer(kind, start, end) ((void)(start))
#endif
/* psyco_code_close, the code from 'start' counted as 'kind' */
#define CLOSE_CODE(kind, start, end)                          \
    do {                                                      \
        psyco_codestats_buffer(kind, (code_t *)(start), end); \
        psyco_code_close(end);                                \
    } while (0)

/* A block: an entry point into compiled code, with the snapshot of the
   compiler state it was compiled from, and that snapshot's summary if the
   block is registered at a merge point. It is made at the start
   of a new extent (psyco_new_code_buffer) or where the code being written
   has got to (psyco_proxy_code_buffer, a proxy), and lives as long as its
   piece (codemanager.c, "Blocks"), or a parked state that reads its
   snapshot (dispatcher.h). */
struct CodeBufferObject_s {
    PyObject_HEAD void *codestart;
    FrozenPsycoObject snapshot;
    unsigned long serial;       /* order of creation: psyco_block_serial() */
    global_entries_t *ge;       /* the list it is registered in, or NULL */
    struct le_log_entry_s *log; /* its compile's reads (LE_LOG_READ) */
    le_piece_t *piece;          /* the piece it was made in */
    /* listed in 'ge' while its compile runs: that compile's guard, then
       NULL once the compile ends and publishes it */
    struct le_compile_guard_s *pending;
    /* of the snapshot, if 'ge' (dispatcher.h); last, and as large as its
       type says: none in a CodeBuffer_Type, 'head' in a
       CodeBufferShort_Type, 'full' in a CodeBufferSummary_Type */
    union {
        fz_summary_head_t head;
        fz_summary_t full;
    } summary;
};

/* Pieces (psyco.h, le_piece_t). Every compile makes one, held by the
   record of the code object it compiles (an inlined callee's code belongs
   to its caller's piece): a function's first compile or a generator's
   entry (an entry piece), a stop and resume, a respawn, a promotion's case,
   a callee compiled for a direct call, and code going on from a merge
   point whose state holds none of the promoted values the piece was
   compiled for. The piece current while code is compiled holds what the
   compile makes (le_compiler()->piece, each thread's own); NULL while
   nothing is compiled, and what is made then belongs to one permanent
   piece, never freed.
   LE_PIECE_ENTER makes 'p' current; LE_PIECE_LEAVE restores the one before
   and ends the compile of every piece begun since (le_piece_begin). */
EXTERNFN int
le_pieces_open_count(void);
EXTERNFN void
le_pieces_end(int count);
#define LE_PIECE_ENTER(p)                              \
    int _le_prev_open = le_pieces_open_count();        \
    le_piece_t *_le_prev_piece = le_compiler()->piece; \
    le_compiler()->piece = (p)
#define LE_PIECE_LEAVE() \
    (le_pieces_end(_le_prev_open), le_compiler()->piece = _le_prev_piece)

/* a new piece of 'x''s code, its compile begun. 'from': the piece whose
   state it is compiled from, or NULL: its stub's jump is patched to the
   new piece (an edge from 'from'), which is compiled for its promoted
   values too, and holds them. Out of memory with no compile guard,
   'from' itself. */
EXTERNFN le_piece_t *
le_piece_begin(le_code_extra_t *x, le_piece_t *from);
/* 'to' is reached from 'from''s code (one more of the same edge); an edge
   of a case (psyco.h, le_edge_t) if 'is_case'. Nothing for the permanent
   piece (NULL) or an edge to itself. */
EXTERNFN void
le_edge_add(le_piece_t *from, le_piece_t *to, int is_case);
/* one of those edges is gone: the jump was patched elsewhere */
EXTERNFN void
le_edge_drop(le_piece_t *from, le_piece_t *to, int is_case);
/* 'p', a piece whose compile ended, compiles more, for a call's inline
   code in a room it holds (psyco_code_open_room), without being begun
   again: reopened, its stub and constant chunks grow as a new piece's,
   and reclosed (unless 'was', what reopening gave), their unused ends go
   back */
EXTERNFN bool
le_piece_reopen(le_piece_t *p);
EXTERNFN void
le_piece_reclose(le_piece_t *p, bool was);
/* the current piece's code jumps into the block 'b' */
EXTERNFN void
le_piece_depend(CodeBufferObject *b);
/* the piece a block was made in, NULL for the permanent one */
#define le_piece_of(b) ((b)->piece)

/* give the current piece a reference, which it drops when it is freed
   (stolen: a constant's when its source_known_t is made, vcompiler.h:sk_new)
 */
EXTERNFN void
le_piece_keep(PyObject *o);
/* the same with a new reference: what the code relies on staying alive */
EXTERNFN void
le_piece_pin(PyObject *o);
/* memory for a record the code uses, freed with the piece (zeroed) */
EXTERNFN void *
le_piece_alloc(size_t size);
/* fn(closure) is called as the current piece, or 'o', is freed, before
   its records are */
EXTERNFN void
le_piece_on_free(void (*fn)(void *), void *closure);
EXTERNFN void
le_piece_on_free_in(le_piece_t *o, void (*fn)(void *), void *closure);
/* memory as le_piece_alloc's for piece 'o' */
EXTERNFN void *
le_piece_alloc_in(le_piece_t *o, size_t size);
/* the same, zeroed, carved with others from a block of the piece's */
EXTERNFN void *
le_piece_arena_alloc(le_piece_t *o, size_t size);
/* the piece that gets the open extent 'code' is in, whose records go
   with it: the current piece if 'code' is in none */
EXTERNFN le_piece_t *
psyco_code_piece(code_t *code);
/* the piece whose memory holds that code, with which it is freed: a call's
   room's owner (psyco_code_open_room), else the same */
EXTERNFN le_piece_t *
psyco_code_room_owner(code_t *code);
/* 'x''s code object died: its pieces belong to no code object and are
   no longer roots, for the mark to free */
EXTERNFN void
le_pieces_release(le_code_extra_t *x);

/* whether 'o' may die while code specialised on it lives
   (codemanager.c:looks_short_lived) */
EXTERNFN bool
le_looks_short_lived(PyObject *o);
/* the current piece's promoted values are the short-lived objects in 'a'
   (codemanager.c:looks_short_lived), which it holds: a callee compiled
   for them */
EXTERNFN void
le_piece_add_keys(vinfo_array_t *a);
/* a promotion's case: the current piece, begun for the value 'key' (an
   object if 'is_object') at the promotion site 'site' in the piece 'from' */
EXTERNFN void
le_piece_set_case(long key, bool is_object, void *site, le_piece_t *from);
/* the case of 'site' for 'key', dropped from it: a case of the current
   piece, the site's, which the mark frees once nothing else reaches it */
EXTERNFN void
le_case_drop(void *site, long key);
/* if the current piece was compiled for promoted values none of which,
   nor anything only it holds that looks short-lived, is in 'a': a new
   piece of the same code object, holding every object 'a' has, becomes
   current (the type hints that would keep a value are dropped), and
   true. Code going on from a merge point there is shared by every value. */
EXTERNFN bool
le_piece_continue_shared(vinfo_array_t *a);
EXTERNFN bool
le_piece_may_share(vinfo_array_t *a);
/* Touch stubs (codemanager.c). The stub a piece's code jumps to, which
   compiles a new piece and patches the jump to it (a respawn's, a coding
   pause's), is that jump's touch stub too: at each mark run as code grows,
   not at full collections, the jump goes back to the stub, which,
   entered again, only patches it back. A piece whose jumps
   in stayed on their stubs for LE_TOUCH_MARKS such marks while its code
   object's code ran (le_code_extra_t.entered), and that nothing else
   reaches, is freed, and its stubs compile again when entered.
   LE_STUB_ENTER/LEAVE bracket the run of a stub of the piece 'p', whose
   record (what its function is given) is 'record'; le_touch_enter, first,
   gives the code to go on at if the stub stood in for a jump, else NULL.
   le_touch_add is told of the jump ending at 'jump' that the stub running
   now is about to patch to 'target': touched if that is code of the
   current piece. */
#define LE_STUB_ENTER(p, record)                                \
    le_piece_t *_le_was_stub_piece = le_compiler()->stub_piece; \
    void *_le_was_stub_record = le_compiler()->stub_record;     \
    le_compiler()->stub_piece = (p);                            \
    le_compiler()->stub_record = (record)
#define LE_STUB_LEAVE()                              \
    (le_compiler()->stub_piece = _le_was_stub_piece, \
     le_compiler()->stub_record = _le_was_stub_record)
EXTERNFN code_t *
le_touch_enter(le_piece_t *p, void *record);
EXTERNFN void
le_touch_add(code_t *jump, code_t *target);
/* where the rel32 ending at 'end' goes */
EXTERNFN code_t *
le_jump_target(code_t *end);
/* A jump of a return site's chain (returns.h), ending at 'jump', is
   touched as a stub's is: its record is 'record', in the piece 'from'
   holding the call, its stub 'stub' the site's, and le_touch_add_jump is
   told it is about to go to code of the piece 'to'. le_touch_known: the
   record's stub compiled before, its code freed since or not;
   le_touch_forget: the jump is no longer touched, and goes to its code
   again if it was armed. */
EXTERNFN void
le_touch_add_jump(le_piece_t *from, void *record, code_t *jump, code_t *stub,
                  le_piece_t *to);
EXTERNFN bool
le_touch_known(le_piece_t *p, void *record);
EXTERNFN void
le_touch_forget(le_piece_t *p, void *record);
/* A direct call from compiled code into another code object's compiled
   code, or its own, is touched too, at the same marks, but only to count
   that code as run: the callee is never freed while its caller lives.
   Armed, the call goes to le_touch_call_glue (x64/iprocessor.c), which
   runs le_touch_call_enter with the call's return address: the call goes
   to its code again, which goes on as called, and the callee's code
   object has run since the mark. le_touch_add_call: the current piece's
   call returning to 'ret', to code of the piece 'to', is a rel32 call,
   or, 'far', a mov of the address into R10 and a call of R10. */
EXTERNFN void
le_touch_add_call(code_t *ret, bool far, le_piece_t *to);
EXTERNFN code_t *
le_touch_call_enter(code_t *ret);
/* A promotion's cases are touched the same way: at those marks, a case of a
   site of a piece that lives leaves the site's cache
   (dispatcher.c:psyco_promotion_arm), so that its next run asks
   do_promotion, which puts it back (le_case_touch, true if it was armed);
   one left unused so (LE_TOUCH_MARKS) is forgotten
   (dispatcher.c:psyco_promotion_touch_free). */
EXTERNFN bool
le_case_touch(void *site, long key);
/* marks run. A piece is freed unused only after LE_TOUCH_MARKS marks
   run as code grows in a row, at which its code object's code had run
   since the one before and
   its jumps in still went to their stubs: 4, doubled for its site each
   time the site's piece was freed so, as the cold limit is */
EXTERNVAR unsigned long le_marks;
#define LE_TOUCH_MARKS(frees) (4UL << ((frees) < 20 ? (frees) : 20))
/* dispatcher.c: the times a case of the site was freed unused */
EXTERNFN int
psyco_promotion_touch_frees(void *site);

/* frames.c: calls 'found' with where each compiled frame running on any
   thread goes on, the return address of the call it is in, found by the
   walk of the stack; 'found' returns -1 for an address that isn't code,
   and so does this, as where the walk can't tell which frames run */
EXTERNFN int
le_frames_running(int (*found)(code_t *at, void *arg), void *arg);
/* dispatcher.c: the site forgets the code it compiled for 'key', if any */
EXTERNFN void
psyco_promotion_forget(void *site, long key);
/* dispatcher.c: the site's case for 'key' leaves its cache until next
   run, if the site may be armed now; false if it isn't */
EXTERNFN bool
psyco_promotion_arm(void *site, long key);
/* dispatcher.c: the site forgets the code for 'key', freed unused */
EXTERNFN void
psyco_promotion_touch_free(void *site, long key);

EXTERNFN void
le_records_untrack(le_code_extra_t *x);
/* forgets the call records' thawed states Python/frames.c keeps: records
   may be freed */
EXTERNFN void
le_record_thaws_forget(void);
/* lejit._core._stats(): scans run and the code objects they found dead;
   marks run, the pieces they freed and its bytes, and the code objects
   whose code went cold, and the pieces freed unused in warm code; pieces
   made */
#if ALL_CHECKS
EXTERNVAR long le_stat_scans[2];
EXTERNVAR long le_stat_marks[5];
EXTERNVAR long le_stat_pieces_made;
#endif
EXTERNVAR long le_records_counted, le_pieces_live;
/* gc.collect() of every generation 'starting' (true) or done (false): at
   its start, the scan and the mark run, so that what died since the last
   one is freed by this collection, as in CPython; at its end, the mark
   again while a code object with code died since the last */
EXTERNFN void
le_collect_at_gc_collect(bool starting);
#if ALL_CHECKS
/* the scan and the mark, now, if no compile runs, as code growing runs
   them: lejit._core._collect() */
EXTERNFN bool
le_collect_now(void);
#endif

/* A map from addresses, for the caches that record what a compile saw at
   an address and must see the same in a replay. psyco_record gives the
   slot of the record for 'key', NULL in a new one, for the caller to fill
   with a reference the record then holds. The current piece holds the
   record, which dies, and leaves the map, when the last piece relying on
   it dies: the value is alive while some code relies on it, and the key
   object is too if the code holds it, so no address it records is ever
   reused under it. */
typedef struct {
    struct le_addrmap_item_s *items;
    size_t mask, n;
} le_addrmap_t;
EXTERNFN PyObject **
psyco_record(le_addrmap_t *map, void *key);
/* the value of the record for 'key', borrowed, or NULL where there is
   none; no code is made to rely on it */
EXTERNFN PyObject *
psyco_record_find(le_addrmap_t *map, void *key);
/* As psyco_record, for what compact blocks of class tp are read by, which
   outlive the code that made them: no piece holds the record, which lasts
   until le_class_record_drop, at the class's death
   (Objects/pobject.c:class_dealloc). */
EXTERNFN PyObject **
le_class_record(le_addrmap_t *map, PyTypeObject *tp);
EXTERNFN void
le_class_record_drop(le_addrmap_t *map, PyTypeObject *tp);

/* Compile guards. Each way into the compiler (eval_hook.c, the stub
   functions) pushes one; running out of memory under it (OUT_OF_MEMORY)
   drops what the compile registered, so that no half-written block can be
   matched, and returns to its sigsetjmp. The machine code and records
   already made stay with their pieces, unused; Python references the
   compile held are lost. Run-time error state is kept, or becomes a
   MemoryError if the compile replaced it. The caller then runs the
   interpreter instead (psyco_guard_pop), or compiles again from a state
   the compile didn't consume (psyco_guard_retry, which releases the
   emergency reserve before the last of LE_GUARD_RETRIES + 1 tries and
   aborts after it: compiled code can't go back to the interpreter). */
#include <setjmp.h>
#define LE_GUARD_RETRIES 3
typedef struct le_compile_guard_s {
    sigjmp_buf env;
    struct le_compile_guard_s *prev;
    le_piece_t *piece;
    int depth, nopen, npieces, njournal, tries;
    PyObject *exc_type, *exc_value, *exc_tb;
    /* the compile it interrupted on this thread, if any: its state that
       this one starts without, put back when this one ends */
    bool keep_facts;
    parked_state_t *offered_ps;
    PsycoObject *offered_po;
    /* the first block its compile listed at a merge point, and how many
       blocks had been published there then (psyco_published_same) */
    CodeBufferObject *first;
    long first_published;
#if ALL_CHECKS
    const char *respawn_file; /* dispatcher.h:LE_RESPAWN_SITE's, restored */
    int respawn_line;
    /* where the code its compile makes and the notes it takes begin in
       le_compiler_t's: what its pop moves (psyco_code_move_made) */
    int nmade;
    long nnotes;
#endif
} le_compile_guard_t;

/* What the compiles open on a thread keep while they run: each thread has
   its own, made the first time it is asked for and freed when the thread
   ends (le_compiler). Another thread compiles in its own, so a compile
   that lets the GIL go part-way (Python run by a collection or a free, or
   a C call that releases it) finds its state as it left it. A compile
   entered from run time while another is open on the same thread (Python
   that such a collection or free runs) works in the same one, above what
   the other has made: each compile guard marks where its compile's own
   begins. */
typedef struct le_compiler_s {
    le_compile_guard_t *guard; /* the innermost, or NULL */
    int depth;                 /* LE_COMPILE_BEGIN's count */
    le_piece_t *piece;         /* the current piece (LE_PIECE_ENTER) */
    /* the stub running now, of the piece 'stub_piece' (LE_STUB_ENTER) */
    le_piece_t *stub_piece;
    void *stub_record;
    /* blocks registered under the open guards, to unregister if the
       compile is abandoned (codemanager.c) */
    CodeBufferObject **journal;
    int njournal, journalcap;
    /* the extents being written, and the pieces whose compile runs,
       innermost last (codemanager.c) */
    struct open_extent_s *open_ext;
    int nopen, opencap;
    le_piece_t **open_pieces;
    int nopen_pieces, open_piecescap;
    /* dispatcher.c's: the stub entered (stub_frame_begin),
       the state offered to the next block (psyco_park_offer), and
       whether the compare at a promotion's own instruction runs, when no
       known fact is dropped (compatible_unused_fact) */
    le_call_record_t **stub_frame_word;
    parked_state_t *offered_ps;
    PsycoObject *offered_po;
    bool keep_facts;
    /* the code a stub compiles is compiled again for a frame handed off
       while it compiled (Python/frames.h:le_compile_begin): it goes on to
       where ceval takes the frame over, and nothing lists it */
    bool handoff_compile;
    /* the innermost of those compiles open on the thread */
    struct le_compiling_s *compiling;
    /* pycompiler.c's entry guard being respawned */
    struct changed_global_s *respawning_global;
    /* the return site whose call's block ended at 'room_at', which wants
       the room after it (psyco_code_close), and the inline code being
       compiled into a room (dispatcher.c) */
    struct le_return_site_s *room_site;
    code_t *room_at;
    struct le_in_place_s *in_place;
#if ALL_CHECKS
    /* the code made and the relocations noted by the compiles open
       (psyco.h), each guard's above where it began (codemanager.c) */
    struct made_s *made;
    int nmade, madecap;
    struct note_s *notes;
    long nnotes;
    int notescap;
#endif
} le_compiler_t;
EXTERNVAR _Thread_local le_compiler_t *le_compiler_here
    __attribute__((tls_model("initial-exec")));
EXTERNFN le_compiler_t *
le_compiler_make(void);
/* this thread's */
static inline le_compiler_t *
le_compiler(void)
{
    le_compiler_t *c = le_compiler_here;
    return __builtin_expect(c != NULL, 1) ? c : le_compiler_make();
}
EXTERNFN void
psyco_guard_push(le_compile_guard_t *g);
EXTERNFN void
psyco_guard_pop(le_compile_guard_t *g);
EXTERNFN void
psyco_guard_retry(le_compile_guard_t *g);
EXTERNFN void
psyco_guard_abandon(void); /* for psyco_out_of_memory */
/* The compile under the current guard is undone as if it had run out of
   memory, and goes on to its end: what it made is unlisted and freed by
   the next mark. Only before anything outside the compile has reached its
   code, as when another compile has meanwhile published what it made
   (another thread's, or one Python run part-way through it began). */
EXTERNFN void
psyco_guard_undo(void);
/* 'b', the block the compile running began with at a merge point and
   returns, or the block of the same state that another compile published
   there meanwhile, this compile then undone */
EXTERNFN CodeBufferObject *
psyco_published_same(CodeBufferObject *b);
#if ALL_CHECKS
/* compiles so undone: lejit._core._stats()['compiles_dropped'] */
EXTERNVAR long le_stat_compiles_dropped;
#endif

/* code buffers created so far; the next one's serial */
EXTERNVAR unsigned long psyco_next_serial;

/* The serial of the block that the current compile started from. A replay
   (dispatcher.c:do_respawn) starts from the snapshot at the head of its
   chain of respawned buffers, so it has the same serial as the original
   compile, and a decision that depends only on this serial and state that
   changes one way can be repeated exactly in the replay. */
PSY_INLINE unsigned long
psyco_block_serial(PsycoObject *po)
{
    CodeBufferObject *b = po->respawn_proxy;
    while (b->snapshot.fz_respawned_from != NULL)
        b = b->snapshot.fz_respawned_from;
    return b->serial;
}

/* A compile-time value that code is being compiled to rely on: fixed (it
   may never be un-promoted), and stamped with the current block's serial.
   A merge point may drop a run-time value's known field that no block
   since the last merge point has stamped (po->mp_serial,
   dispatcher.c:compatible_unused_fact).
   The stamp is only a guess about what code after the merge point needs;
   being wrong costs speed, never correctness. */
PSY_INLINE void
sk_mark_used(PsycoObject *po, source_known_t *sk)
{
    sk->refcount1_flags |= SkFlagFixed;
    if (po->respawn_proxy != NULL)
        sk->used = po->respawn_proxy->serial;
}

#if ALL_CHECKS
/* extents opened by psyco_code_open, and blocks freed: lejit._core._stats()'s
   code_buffers and code_buffers_freed */
EXTERNVAR long psyco_stat_code_buffers;
EXTERNVAR long psyco_stat_code_buffers_freed;
/* references held for good, given while no piece was current */
EXTERNVAR long psyco_stat_kept_for_good;
#endif
/* bytes of code not freed yet */
EXTERNVAR long le_code_bytes_live;
#if ALL_CHECKS || LE_CODESTATS
/* bytes of code emitted, proxies included */
EXTERNVAR long psyco_stat_code_bytes;
#endif

/* LE_COMPILE_BEGIN/END bracket each way in from run time, by how the
   compiler was entered; le_compiler_t.depth counts a thread's compiles
   open, and le_compiles_open the threads with one, during which no mark
   runs. The outermost on a thread keeps the compiler's
   allocations out of tracemalloc (le_untraced_begin). Checked builds time
   the outermost (lejit._core._stats()), so a compile nested in another
   isn't counted twice; codestats builds keep its kind. A normal build reads
   no clock. */
enum {
    LE_ENTER_ANALYSE,
    LE_ENTER_CALL,
    LE_ENTER_PAUSE,
    LE_ENTER_RESPAWN,
    LE_ENTER_PROMOTION,
    LE_ENTER_KINDS
};
/* from begin to end, while tracemalloc traces, the compiler's allocations
   are made past it; counted, on every thread, so that only the last end
   puts tracemalloc back */
EXTERNFN void
le_untraced_begin(void);
EXTERNFN void
le_untraced_end(void);
/* told the object allocator under tracemalloc's place changed, while it
   doesn't trace (blockmem.c's hook put in) */
EXTERNFN void
le_untraced_object_allocator_changed(void);
/* 1 if tracemalloc traces, 0 if not, -1 if that can't be told; may call
   Python */
EXTERNFN int
le_tracemalloc_tracing(void);
/* The outermost compile also runs with the headroom CPython gives the
   raising of RecursionError (recursion_headroom), where there is a C limit
   apart from the Python one: a compile entered at that limit (the branch
   compiled when compiled code first raises RecursionError) still makes C
   calls that check it, such as a dict lookup comparing keys, which would
   fail and change what it compiles. */
#if ALL_CHECKS
EXTERNVAR long psyco_stat_code_moved[3];
#endif
/* the threads with a compile open: nothing is freed while any is (a
   compile holds pointers into code and records it hasn't published) */
EXTERNVAR int le_compiles_open;
/* records whose code died while a compile was open, freed once none is
   (lejit.c) */
EXTERNVAR bool le_records_queued;
EXTERNFN void
le_records_free_queued(void);
EXTERNFN bool
le_records_pending_is_own(int (*func)(void *));
#if LE_GC_IN_ALLOCATION
/* From the first compile opened on any thread to the last closed, the
   collector's own flag says a collection runs (pyruntime.c:
   le_gc_collecting), so no allocation the compiler makes starts one: its
   finalisers would run between two steps of one instruction. A collection
   that falls due meanwhile starts at the first allocation after. Where
   collections start only at the eval breaker, the compiler's allocations
   only ask for one, and no compile passes the eval breaker but in Python
   code it runs. */
EXTERNFN void
le_collections_hold(void);
EXTERNFN void
le_collections_release(void);
#else
#define le_collections_hold() ((void)0)
#define le_collections_release() ((void)0)
#endif
static inline void
le_outer_compile_begin(void)
{
    if (le_compiles_open++ == 0)
        le_collections_hold();
    le_untraced_begin();
#if LE_HAS_PY_RECURSION_REMAINING
    PyThreadState_GET()->recursion_headroom++;
#endif
}
static inline void
le_outer_compile_end(void)
{
#if LE_HAS_PY_RECURSION_REMAINING
    PyThreadState_GET()->recursion_headroom--;
#endif
    le_untraced_end();
    if (--le_compiles_open == 0) {
        le_collections_release();
        if (le_records_queued)
            le_records_free_queued();
    }
}
#if ALL_CHECKS || LE_CODESTATS
EXTERNFN long
le_now_ns(void);
EXTERNVAR int psyco_stat_compile_kind; /* the outermost entry's kind */
#endif
#if ALL_CHECKS
EXTERNVAR long psyco_stat_compile_ns[LE_ENTER_KINDS];
EXTERNVAR long psyco_stat_compile_count[LE_ENTER_KINDS];
#define LE_COMPILE_BEGIN(kind)                     \
    long _le_t0 = le_compiler()->depth++           \
                      ? 0                          \
                      : (le_outer_compile_begin(), \
                         psyco_stat_compile_kind = (kind), le_now_ns())
#define LE_COMPILE_END(kind)                                     \
    do {                                                         \
        if (--le_compiler()->depth == 0) {                       \
            psyco_stat_compile_ns[kind] += le_now_ns() - _le_t0; \
            psyco_stat_compile_count[kind]++;                    \
            le_outer_compile_end();                              \
        }                                                        \
    } while (0)
#elif LE_CODESTATS
#define LE_COMPILE_BEGIN(kind)                                 \
    (void)(le_compiler()->depth++ ? 0                          \
                                  : (le_outer_compile_begin(), \
                                     psyco_stat_compile_kind = (kind)))
#define LE_COMPILE_END(kind) \
    ((void)(--le_compiler()->depth == 0 ? (le_outer_compile_end(), 0) : 0))
#else
#define LE_COMPILE_BEGIN(kind) \
    ((void)(le_compiler()->depth++ ? 0 : (le_outer_compile_begin(), 0)))
#define LE_COMPILE_END(kind) \
    ((void)(--le_compiler()->depth == 0 ? (le_outer_compile_end(), 0) : 0))
#endif

/* A block at the start of a new extent (psyco_code_open, whose limit it
   returns in '*limit'), or at 'po->code' (a proxy). If 'po' is given, the
   block holds a snapshot of it and 'po' goes on compiling as that block
   (its respawn_proxy); if 'ge' is given too, the block is registered
   there, as in psyco_compile(). */
EXTERNFN
CodeBufferObject *
psyco_new_code_buffer(PsycoObject *po, global_entries_t *ge, code_t **limit);
EXTERNFN
CodeBufferObject *
psyco_proxy_code_buffer(PsycoObject *po, global_entries_t *ge);

EXTERNFN
void
codemanager_init(void);

#endif /* _CODEMANAGER_H */
