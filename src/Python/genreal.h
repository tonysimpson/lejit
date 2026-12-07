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

#if ALL_CHECKS
/* generators made real (le_gen_make_real), for lejit._core._stats */
EXTERNVAR long le_stat_gen_real;
#endif

/* the words of a block's generator made real during a step compiled for
   the block ('w', the block's words): its real object's, published */
EXTERNFN le_gen_words_t *
le_gen_stepped_real_words(le_gen_words_t *w);

#if LE_HAS_INTERPRETER_FRAME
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
