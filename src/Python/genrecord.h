#ifndef _GENRECORD_H
#define _GENRECORD_H
/* Virtual generators' blocks and their records (genrecord.c,
   mechanisms/frames.h:le_gen_record_t) */
#include "frames.h"
#include "../compact.h"

/* the record of a generator block, and the block of a record */
#define LE_GEN_RECORD(c) ((le_gen_record_t *)((le_compact_t *)(c))->slots)
#define LE_GEN_BLOCK(r) \
    ((le_compact_t *)((char *)(r) - offsetof(le_compact_t, slots)))

#if ALL_CHECKS
/* records made, and escapes: of a paused or new one, of one dropped
   paused, of one running, of one ended (lejit._core._stats) */
EXTERNVAR long le_stat_gen_records[6];
#endif
/* The layout of the blocks of generators of 'co' (compact.h:
   le_layout_words); NULL with an exception. */
EXTERNFN le_layout_t *
le_gen_block_layout(PyCodeObject *co);
/* A new block of 'layout' (le_gen_block_layout) for a generator of the
   function 'func', paused as RETURN_GENERATOR leaves a new generator,
   which is at code unit 'start' of its code, with 'nstack' items on its
   stack: no words yet. Its count is 0: compiled code holds it as it holds
   a compact instance. NULL with an exception. */
EXTERNFN le_compact_t *
le_gen_block_new(PyObject *func, long start, long nstack, le_layout_t *layout);
#if LE_HAS_INTERPRETER_FRAME
/* The words le_gen_block_new puts in a new record of the code 'co' (the
   block's slots), '*nwords' of them, for the compiler to store inline:
   all but the frame's function, globals and builtins, which are 0, and
   whose offsets in the record are at[1], at[2] and at[3]. The frame's
   code is at at[0], as the code's word without the reference the frame
   holds, which it takes where '*code_ref'. A word that points into the
   words themselves stands for that place in the record. Freed with
   PyMem_Free; NULL with an exception. */
EXTERNFN uintptr_t *
le_gen_record_template(PyCodeObject *co, long start, long nstack,
                       size_t *nwords, long at[4], bool *code_ref);
#endif
/* frame 'f' cleared as CPython clears a frame that ends, but its code,
   which the caller lets go: a frame object that outlives it takes it;
   else its locals go, then its function (a record's frame, as a
   generator's, keeps its code for the record's life) */
EXTERNFN void
le_frame_clear(le_frame_t *f);
/* its arguments are in its words: its cells and free variables are made,
   as the instructions before RETURN_GENERATOR make them, or the call of
   'func' where frames are frame objects. -1 with an exception. */
EXTERNFN int
le_gen_record_start(PyObject *rec, PyObject *func);
/* The real generator the record 'rec' stands for, of the function 'func'
   (needed only once the record has finished): its face, made now, in the
   state it is in, unless it has been; the block forwards to it from then
   on, and the record holds nothing. A new reference, or NULL with an
   exception. */
EXTERNFN PyObject *
le_gen_record_escape(PyObject *rec, PyObject *func);
/* the same, for the record whose frame 'f' is, paused */
EXTERNFN PyObject *
le_gen_record_escape_frame(le_frame_t *f);
/* A run of the record's body from compiled code (psyfunc.c:gen_send) that
   didn't pause there in the usual way, and that the record didn't escape
   during, finished (eval_hook.c:le_gen_step_end): the run's result, with
   '*paused' set if it paused after all. Where a record holds a frame
   object, its runs are finished as a generator's. */
#if LE_HAS_INTERPRETER_FRAME
EXTERNFN PyObject *
le_gen_record_finish(PyThreadState *ts, PyObject *rec, PyObject *result,
                     int *paused);
#endif
/* the unit of RETURN_GENERATOR in the code of a generator function, -1 if
   a record can't start there; '*takes_iter' if the code takes the
   iterator of its argument first, which the record's maker does then */
EXTERNFN long
le_gen_record_start_unit(PyCodeObject *co, bool *takes_iter);
/* The real generator of the record 'rec' that a frame's word holds
   (pycompiler.c:yield_resumable), made now unless it has been: a new
   reference, or NULL with an exception. An ended one, whose function has
   gone, gives None. */
EXTERNFN PyObject *
le_gen_record_real(PyObject *rec);
/* the same, for the word of a frame that held 'rec', counted, and lets
   it go */
EXTERNFN PyObject *
le_gen_record_take(PyObject *rec);
/* the face the record's block forwards to, borrowed, or NULL if none was
   made */
static inline PyObject *
le_gen_record_face(PyObject *rec)
{
    le_compact_t *c = LE_GEN_BLOCK(rec);
    if (!(c->head & LE_COMPACT_TAG))
        return NULL;
    return (PyObject *)LE_COMPACT_POINTER(c->head);
}
/* the generator that steps as 'g', a record or not: a record's face,
   once one was made */
static inline PyGenObject *
le_gen_level(PyGenObject *g)
{
    PyObject *face;
    if (Py_TYPE(g) == &le_gen_record_type &&
        (face = le_gen_record_face((PyObject *)g)) != NULL)
        return (PyGenObject *)face;
    return g;
}
/* Whether ceval ran the record's body on after le_gen_record_escape_running,
   so that the step is ended as a generator's; le_gen_record_after_ceval
   gives the record back its frame then, made a face if a frame object was
   made for it. -1 with an exception. */
EXTERNFN int
le_gen_record_ran_in_ceval(PyObject *rec);
EXTERNFN int
le_gen_record_after_ceval(PyObject *rec);
/* the record's type made ready, if it isn't: false if it can't be. Done
   as code that makes records is first compiled. */
EXTERNFN bool
le_gen_record_ready(void);
/* the record whose frame 'f' is (a record's frame), given to ceval to
   run the body on (frames.c:psyco_resume_begin) as its generator, which
   it is laid out as: the record, borrowed, running; NULL with an
   exception */
EXTERNFN PyGenObject *
le_gen_record_escape_running(le_frame_t *f);
#endif /* _GENRECORD_H */
