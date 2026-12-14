/* Returns from compiled code: a return is a jump into its caller.

   A compiled callee numbers the kinds of value it returns, its return
   contexts, in the order its return branches are compiled, one table per
   code object, which all its entries share: blocks after a merge point
   are shared by every entry whose state matches, so a return branch
   can't know its entry. A number keeps its meaning while the code object
   lives. A context is a frozen value: an object (one run-time word, the
   general context), or a shape whose run-time words, its parts, travel
   in registers (x64/iencoding.c), so that nothing is made by returning.
   Once a function's shapes have taken the contexts they may, a value
   holding a compact block that has no shape's context goes compact
   itself and returns in the block context, its one part the block, whose
   layout and class the caller reads from its head (pobject.h:
   PsycoCompact_Returned), so that it isn't made real.

   Every return is a plain 'ret' to just after the call, with the
   context's number in R10 (LE_SITE_ENTRY's comment). A call to compiled
   code ends its block with a jump to its return site's chain
   (le_return_site_t), keeping the room after it (codemanager.c,
   psyco_code_close): the first context returned there, but an error,
   gets its code compiled into that room, in place of the jump, behind
   a compare of R10 with its number (the inline context), so the call
   falls through to it. Any other context goes through the site's chain
   of compares, which ends at a stub, which compiles the caller's code
   after the call for that context when it is first returned (a respawn
   at the call; the inline context's is one too) and chains one more
   compare to it, but for the times a touch stub stands in for it
   (codemanager.h, "Touch stubs"). After the tier's return_versions
   versions at a call (vcompiler.h:le_tier_t), a context not seen goes on in
   the version compiled for an object (the merged version): an object context
   through a compare, a shape through the stub, which makes the value real each
   time.

   An error, with the exception set, returns as context LE_RETURN_ERROR,
   which no callee numbers: its version is the caller's exception path,
   so no code tests a compiled callee's result. A generator's step
   returns its errors in that context too, wherever it runs, and a yield
   returns to the stepping code as a return does. A shape returned as
   context 0 puts 1 in RAX, which only C entries read
   (le_return_from_c). A generator's code numbers its end's contexts
   apart from its yields' (le_returns_t.ends), so the stepping code tells
   "ended" from "yielded" by the context alone. Code that runs between a
   callee's return and its caller's code (the stub, the hand-off stub) keeps
   RAX, the part registers and R10. A step resumes a yield the same way, the
   yield's code after it switching on the context it resumes in (segments.h).
 */
#ifndef _RETURNS_H
#define _RETURNS_H

#include "psyco.h"

/* kinds a callee numbers before the rest return as objects, the object
   context and the block context included; shapes leave room for both */
#define LE_RETURN_CONTEXTS 6
/* an error's context, after the numbered ones */
#define LE_RETURN_ERROR LE_RETURN_CONTEXTS
/* the most versions a call site compiles before it merges */
#define LE_RETURN_VERSIONS 4
/* a respawn value at a call: the merged version, an object in RAX */
#define LE_RETURN_MERGED 16

typedef struct le_return_shape_s le_return_shape_t;

/* a code object's contexts (le_code_extra_t.returns): context k is an
   object where shapes[k] is NULL, the block context where its shape is
   the block's (never a generator's), and a generator's end where bit k of
   'ends' is set; a generator's code has two object contexts, 0 for its
   yields and one for its end */
typedef struct le_returns_s {
    int count;
    unsigned ends;
    le_return_shape_t *shapes[LE_RETURN_CONTEXTS];
} le_returns_t;
/* whether context 'k' of 't' is a generator's end; never the error's or
   the merged version's */
#define LE_RETURNS_IS_END(t, k) \
    ((k) < (t)->count && ((t)->ends & (1u << (k))) != 0)

/* The register a callee leaves its context number in, just before its
   plain 'ret' (R10: no value travels in it, and nothing a caller keeps
   is in it after a call). After the call the caller compares it with
   the inline context, whose code follows (a 'cmp r10d, k; jne chain' of
   LE_SITE_ENTRY bytes, or for a yield 'test r10, r10; jne chain'), and
   goes for any other to the site's chain of compares, which ends at its
   stub. */
#define LE_SITE_ENTRY 10 /* cmp r10d, k; je version */
/* entries in a chain: a version for each context but the inline one up
   to LE_RETURN_VERSIONS in all, the error's, the object's once merged, and
   an async generator's await pause (generators.h:LE_GEN_AWAIT_PAUSE) */
#define LE_SITE_ENTRIES (LE_RETURN_VERSIONS + 2)
#define LE_SITE_STUB 16 /* lea r11, [rip + site]; jmp le_return_site_glue */
/* the stub, the entries and the jump to the stub after them */
#define LE_SITE_CODE \
    ((LE_SITE_STUB + LE_SITE_ENTRIES * LE_SITE_ENTRY + 5 + 7) & ~7)

/* Before the record of a call to compiled code (frames.h:
   le_call_record_t), its return site: where each context but 0 goes on,
   and what compiles there. Its code is the stub, which gives the site to
   le_return_site_enter through le_return_site_glue, and the chain. */
typedef struct le_return_site_s {
    le_returns_t *callee; /* the callee's contexts */
    /* the piece holding the call and this record; each version is in a
       piece begun from it, which it reaches */
    le_piece_t *piece;
    /* the respawn at the call that compiles a version */
    CodeBufferObject *respawn_from;
    int respawn_cnt;
    int versions;                 /* compiled, the inline one's included */
    unsigned char tier;           /* compiled under (vcompiler.h:le_tier_t) */
    int entries;                  /* in the chain */
    int context[LE_SITE_ENTRIES]; /* each entry's */
    /* the context whose code follows the call, -1 while none has */
    int inline_context;
    code_t *ret; /* the call's return address */
    /* the inline context's code, after the test; while there is none,
       the jump to the chain that its test and code will be written over */
    code_t *zero;
    /* the room kept after that jump for the inline context's code, until
       it is compiled, and the piece holding it (codemanager.h:
       psyco_code_open_room), or NULL */
    code_t *room, *room_end;
    le_piece_t *room_piece;
    code_t *merged;           /* the merged version, once compiled */
    le_piece_t *merged_piece; /* and its piece */
#if ALL_CHECKS
    struct respawn_check_s *check;
#endif
    code_t code[LE_SITE_CODE];
} le_return_site_t;

/* the site of the record at 'r', just before it */
#define LE_RETURN_SITE_OF(r) ((le_return_site_t *)(r) - 1)

/* where a site's stub goes, entered with the site in R11, the context in
   R10, the value in RAX and the part registers, and the frame base at
   the stack pointer, where the caller pushed it last (x64/iprocessor.c) */
EXTERNVAR code_t *le_return_site_glue;
/* the code for context 'k' at 'site', compiled once and chained, or the
   general context's; 'saved' the registers the glue pushed, the parts
   last first and then RAX, which a value made an object goes in
   (dispatcher.c) */
EXTERNFN code_t *
le_return_site_enter(le_return_site_t *site, long k, long *saved);
/* a site's code (x64/iprocessor.c): its stub and an empty chain
   written; entry 'i' written for context 'k' going to 'target', or
   pointed at 'target'; the end of entry 'i''s jump; the stub */
EXTERNFN void
le_return_site_write(le_return_site_t *site);
EXTERNFN void
le_return_site_entry(le_return_site_t *site, int i, long k, code_t *target);
EXTERNFN void
le_return_site_point(le_return_site_t *site, int i, code_t *target);
EXTERNFN code_t *
le_return_site_jump(le_return_site_t *site, int i);
EXTERNFN code_t *
le_return_site_stub(le_return_site_t *site);
/* the jump to the chain at 'site->zero' replaced by the inline context
   'k''s compare, its code just written after it (x64/iprocessor.c) */
EXTERNFN void
le_return_site_inline(le_return_site_t *site, long k);
/* the room kept for a call's inline code (codemanager.h): 'site' wants
   the room after 'at', the end of the jump that ends the compile's
   block */
EXTERNFN void
le_return_site_wants_room(le_return_site_t *site, code_t *at);

/* the code object's contexts, made on first use */
EXTERNFN le_returns_t *
le_returns_of(PyCodeObject *co);
EXTERNFN void
le_returns_free(le_returns_t *t);
/* the object context's number, given one if it has none; a
   generator's yields' */
EXTERNFN int
le_returns_object(le_returns_t *t);
/* the object context a return, which in a generator's code is its end,
   comes back in */
EXTERNFN int
le_returns_end_object(le_returns_t *t);

/* the object a shape returned with its parts in the registers 'slots'
   (iencoding.h:LE_RETURN_SLOTS) stands for, taking the parts' references;
   NULL with an exception set (x64/iencoding.c) */
EXTERNFN PyObject *
le_return_box(le_return_shape_t *shape, const long *slots);
/* whether a shape holds one of the virtual instances its caller shares
   with its callee, returned as itself, or carries, after its value, what
   the callee wrote into them: a call site compiles a version for it
   whatever its count, as boxing the value alone would lose them
   (x64/iencoding.c:vr_writes, VR_SHARED) */
EXTERNFN bool
le_return_shape_shares(const le_return_shape_t *shape);
/* the registers a shape's parts are in, from what glue that keeps them
   saved, 'saved' at the general ones (x64/iprocessor.c) */
EXTERNFN void
le_return_slots_kept(const long *saved, long *slots);
/* the object compiled code whose code's record is 'x' run from C returned
   (x64/iprocessor.c): 'r' as the glue gave it, which is 1 for a shape,
   with its context and parts kept in the thread's state. The run's code
   buffer can't tell the code: an entry that unifies with code already
   compiled is a buffer of moves with no snapshot. */
EXTERNFN PyObject *
le_return_from_c(le_code_extra_t *x, PyObject *r);

#endif /* _RETURNS_H */
