/* Real generators (genreal.c): what the eval hook and the other parts of
   this area use that isn't the shared interface (generators.h). */
#ifndef LE_GENREAL_H
#define LE_GENREAL_H
#include "../generators.h"

/* the real object of the generator whose words are 'w', a real one's or
   a block's, made real if a block's: borrowed (the block holds it), or
   NULL with an exception */
EXTERNFN PyObject *
le_gen_real_of_words(le_gen_words_t *w);
/* whether the words 'w' are a real generator's, not a block's */
EXTERNFN bool
le_gen_words_real(le_gen_words_t *w);
/* what keeps the words 'w': the real generator (borrowed), or NULL and
   in *block its compact block */
EXTERNFN PyObject *
le_gen_holder_of_words(le_gen_words_t *w, le_compact_t **block);

#if ALL_CHECKS
/* generators made real (le_gen_make_real), for lejit._core._stats */
EXTERNVAR long le_stat_gen_real;
#endif

/* the words of the generator 'g', made real from a block during a step
   compiled for the block: its real object's, published */
EXTERNFN le_gen_words_t *
le_gen_stepped_real_words(PyObject *g);

/* The body whose top is 'top' ends, its finished stub stored and its
   locals not yet gone: a real one shows itself ended, as CPython's does
   while it clears the frame. Nothing to do for a block's body where no
   frame record is listed (Python/frames.h:le_frame_records), which
   compiled code tests first (pycompiler.c:gen_body_ended). */
EXTERNFN void
le_gen_ended(le_gen_top_t *top);
/* the word after a generator's words: a real one's own address, tagged;
   a block's function (generators.c), never tagged */
#define LE_GEN_REAL_WORD_AT ((long)sizeof(le_gen_words_t))

/* frame.clear() on the frame object of 'g', ours and not started yet:
   ended as CPython's clear ends it, a coroutine warned of as never
   awaited, the arguments its call bound dropped */
EXTERNFN void
le_gen_unstarted_clear(PyObject *g);

/* whether the frame of 'co' took its argument's iterator before
   RETURN_GENERATOR, at the call, as a 3.15 generator expression does: it
   holds it on its stack, and a body compiled from the start would take
   it again */
EXTERNFN bool
le_gen_iter_taken_at_call(PyCodeObject *co);
#if LE_HAS_OPCODE_RETURN_GENERATOR
/* the real generator CPython's call of 'func' makes with the parameters
   'params' (a tuple only the caller holds), whose iterator, taken at the
   call (le_gen_iter_taken_at_call), is 'iter' already; NULL with an
   exception */
EXTERNFN PyObject *
le_gen_call_iter_taken(PyObject *func, PyObject *params, PyObject *iter);
#endif
#if LE_HAS_INTERPRETER_FRAME
/* the frame of the real 'g', whose body has ended, cleared as CPython
   clears an ended generator's: a frame object linked to it takes its own
   copy */
EXTERNFN void
le_gen_frame_clear(PyObject *g);

/* The eval hook given the frame 'f' of a call of a generator function,
   before any of its instructions has run: the generator, coroutine or
   async generator the call makes, ours and real, the frame ended as the
   hook ends any frame ('done' as le_frame_finish takes it). A new
   reference, or NULL with an exception; '*made' false, nothing done, where
   ceval must make it (a tool watches the call, or the frame can't be
   taken). */
EXTERNFN PyObject *
le_gen_of_call(PyThreadState *ts, le_frame_t *f, PyObject *done, bool *made);
#endif

/* The eval hook given the frame 'f' of a generator or coroutine CPython
   made, about to take its first step: made ours, to be stepped compiled
   (le_gen_hook), or false, nothing done, where ceval must run it */
EXTERNFN bool
le_gen_adopt(PyThreadState *ts, le_frame_t *f);

#endif /* LE_GENREAL_H */
