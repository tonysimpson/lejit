/* Returns from compiled code: a return is a jump into its caller.

   A compiled callee numbers the kinds of value it returns, its return
   contexts, in the order its return branches are compiled, one table per
   code object, which all its entries share: blocks after a merge point
   are shared by every entry whose state matches, so a return branch
   can't know its entry. A number keeps its meaning while the code object
   lives. A context is a frozen value: an object (one run-time word, the
   general context), or a shape whose run-time words, its parts, travel
   in registers (x64/iencoding.c), so that nothing is made by returning.

   Context 0 returns with a plain 'ret' to the code after the call.
   Context k > 0 returns through slot k of the table that follows the
   call's record (le_return_slots_t): the callee finds the record from
   its return address, through the no-op after the call, writes slot k
   over the return address and returns. A slot starts at a stub that
   compiles the caller's code after the call for that context when it is
   first used (a respawn at the call), and then holds that code, but
   for the times a touch stub stands in for it (codemanager.h, "Touch
   stubs"). After LE_RETURN_VERSIONS versions at a call, each slot but
   the object's points at a conversion that makes the value real and
   goes on in the version compiled for an object (the merged version).

   An error, with the exception set, returns as context LE_RETURN_ERROR,
   which no callee numbers: its slot's version is the caller's exception
   path, so no code tests a compiled callee's result. A generator's step
   returns its errors in that context too, wherever it runs. A shape returned
   as context 0 puts 1 in RAX, which only C entries read (le_return_from_c).
   Code that runs between a callee's return and its caller's code (stubs, the
   hand-off stub) keeps RAX, the part registers and R10, where a slot return
   leaves the return address it replaced. */
#ifndef _RETURNS_H
#define _RETURNS_H

#include "psyco.h"

/* kinds a callee numbers before the rest return as objects, the object
   context included */
#define LE_RETURN_CONTEXTS 5
/* an error's context, after the numbered ones */
#define LE_RETURN_ERROR LE_RETURN_CONTEXTS
#define LE_RETURN_SLOTS LE_RETURN_ERROR
/* versions a call site compiles before it merges */
#define LE_RETURN_VERSIONS 4
/* a respawn value at a call: the merged version, an object in RAX */
#define LE_RETURN_MERGED 16

typedef struct le_return_shape_s le_return_shape_t;

/* a code object's contexts (le_code_extra_t.returns): context k is an
   object where shapes[k] is NULL */
typedef struct le_returns_s {
    int count;
    le_return_shape_t *shapes[LE_RETURN_CONTEXTS];
} le_returns_t;

/* After the record of a call to compiled code (frames.h:le_call_record_t),
   and of the calls from C and the hand-off stub, whose records have no
   code: where each context but 0 goes on, and what compiles there */
typedef struct le_return_slots_s {
    code_t *slot[LE_RETURN_SLOTS]; /* context k's at slot[k - 1] */
    le_returns_t *callee;          /* the callee's contexts */
    /* the piece holding the call and this record; the code each slot
       holds is in a piece begun from it, which it reaches */
    le_piece_t *piece;
    /* the respawn at the call that compiles a version */
    CodeBufferObject *respawn_from;
    int respawn_cnt;
    int versions;             /* compiled, context 0's included */
    code_t *merged;           /* the merged version, once compiled */
    le_piece_t *merged_piece; /* and its piece */
    /* where the frame base is when the callee returns: this far above the
       stack pointer, or, if negative, in the word -landing_base above it
       (a call made on the thread's stack from a generator's segment) */
    long landing_base;
    /* whether the code there may call C on the stack it is on */
    bool landing_calls_c;
#if ALL_CHECKS
    struct respawn_check_s *check;
#endif
} le_return_slots_t;

/* the slots of the record at 'r', just before it */
#define LE_RETURN_SLOTS_OF(r) ((le_return_slots_t *)(r) - 1)

/* the code object's contexts, made on first use */
EXTERNFN le_returns_t *
le_returns_of(PyCodeObject *co);
EXTERNFN void
le_returns_free(le_returns_t *t);
/* the object context's number, given one if it has none */
EXTERNFN int
le_returns_object(le_returns_t *t);

/* the first stub of each slot, where it starts (x64/iprocessor.c) */
EXTERNVAR code_t *le_return_slot_stubs[LE_RETURN_SLOTS];
/* the code for context 'k' of the call that returns to 'retaddr', which
   a slot's stub compiles and stores in its slot (dispatcher.c) */
EXTERNFN code_t *
le_return_slot_enter(code_t *retaddr, long k);

/* new code that makes a value of 'shape' real, as it returned, and goes
   on at 'merged' with it in RAX, or, if that fails, at the address in
   '*error_slot', the call's error slot (x64/iprocessor.c); 'landing_base'
   as in le_return_slots_t where the code may call C there, else -1 */
EXTERNFN code_t *
le_return_conversion_new(le_return_shape_t *shape, code_t *merged,
                         code_t **error_slot, long landing_base);
/* the object a shape returned with 'parts' stands for, taking the parts'
   references; NULL with an exception set (x64/iencoding.c) */
EXTERNFN PyObject *
le_return_box(le_return_shape_t *shape, long *parts);
/* the object compiled code for 'co' run from C returned
   (x64/iprocessor.c): 'r' as the glue gave it, which is 1 for a shape,
   with its context and parts kept in the thread's state. The run's code
   buffer can't tell 'co': an entry that unifies with code already
   compiled is a buffer of moves with no snapshot. */
EXTERNFN PyObject *
le_return_from_c(PyCodeObject *co, PyObject *r);

#endif /* _RETURNS_H */
