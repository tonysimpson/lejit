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
/* the unit of RETURN_GENERATOR in the code of a generator function, -1 if
   a record can't start there; '*takes_iter' if the code takes the
   iterator of its argument first, which the record's maker does then */
EXTERNFN long
le_gen_record_start_unit(PyCodeObject *co, bool *takes_iter);
/* The real generator of the record 'rec' that a frame's word holds,
   made now unless it has been: a new
   reference, or NULL with an exception. An ended one, whose function has
   gone, gives None. */
EXTERNFN PyObject *
le_gen_record_real(PyObject *rec);
/* the same, for the word of a frame that held 'rec', counted, and lets
   it go */
EXTERNFN PyObject *
le_gen_record_take(PyObject *rec);
/* the record's type made ready, if it isn't: false if it can't be. Done
   as code that makes records is first compiled. */
EXTERNFN bool
le_gen_record_ready(void);
#endif /* _GENRECORD_H */
