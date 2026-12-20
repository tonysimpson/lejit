/***************************************************************/
/***            Psyco equivalent of iterobject.h               ***/
/***************************************************************/

#ifndef _PSY_ITEROBJECT_H
#define _PSY_ITEROBJECT_H

#include "pobject.h"
#include "pabstract.h"

/* this structure not exported by iterobject.h */
typedef struct {
    PyObject_HEAD long it_index;
    PyObject *it_seq;
} seqiterobject;

#define SEQITER_it_index                                                      \
    FMUT(DEF_FIELD(seqiterobject, long, it_index, OB_type))
#define SEQITER_it_seq                                                        \
    DEF_FIELD(seqiterobject, PyObject *, it_seq, SEQITER_it_index)
#define iSEQITER_IT_INDEX FIELD_INDEX(SEQITER_it_index)
#define iSEQITER_IT_SEQ FIELD_INDEX(SEQITER_it_seq)
#define SEQITER_TOTAL FIELDS_TOTAL(SEQITER_it_seq)

/*********************************************************************/
/* Virtual sequence iterators. Created if needed by PySeqIter_New(). */
extern VirtualSource psyco_computed_seqiter;

/* !! consumes a ref on 'seq' */
Value *PsycoSeqIter_NEW(CompilerState *state, Value *seq);

static inline Value *
PsycoSeqIter_New(CompilerState *state, Value *seq)
{
    Value_Incref(seq);
    return PsycoSeqIter_NEW(state, seq);
}

#endif /* _PSY_ITEROBJECT_H */
