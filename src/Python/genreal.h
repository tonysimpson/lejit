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

/* A coroutine 'coro' of ours made now while its origin is tracked
   (sys.set_coroutine_origin_tracking_depth) or a wrapper is set
   (sys.set_coroutine_wrapper): its origin recorded, or the wrapper's
   result. 'coro''s reference is taken; a new reference, or NULL with an
   exception. */
EXTERNFN PyObject *
le_coro_watched(PyObject *coro);

#endif /* LE_GENREAL_H */
