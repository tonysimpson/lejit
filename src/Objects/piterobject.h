/***************************************************************/
/***            Psyco equivalent of iterobject.h               ***/
/***************************************************************/

#ifndef _PSY_ITEROBJECT_H
#define _PSY_ITEROBJECT_H

#include "pobject.h"
#include "pabstract.h"

/* seqiterobject, private to Objects/iterobject.c, is copied from the
   source into psyco.h */
#define SEQITER_it_index FMUT(DEF_FIELD(seqiterobject, it_index, OB_type))
#define SEQITER_it_seq DEF_FIELD(seqiterobject, it_seq, SEQITER_it_index)
#define iSEQITER_IT_INDEX FIELD_INDEX(SEQITER_it_index)
#define iSEQITER_IT_SEQ FIELD_INDEX(SEQITER_it_seq)
#define SEQITER_TOTAL FIELDS_TOTAL(SEQITER_it_seq)
/* a fused str.split loop's scan position (punicodeobject.c), past the
   fields: virtual iterators only */
#define iSEQITER_SPLIT_POS SEQITER_TOTAL

/* !! consumes a ref on 'seq' */
EXTERNFN vinfo_t *
PsycoSeqIter_NEW(PsycoObject *po, vinfo_t *seq);

PSY_INLINE vinfo_t *
PsycoSeqIter_New(PsycoObject *po, vinfo_t *seq)
{
    vinfo_incref(seq);
    return PsycoSeqIter_NEW(po, seq);
}

/* the same, of type list_iterator, for a list */
EXTERNFN vinfo_t *
PsycoListIter_NEW(PsycoObject *po, vinfo_t *list);

PSY_INLINE vinfo_t *
PsycoListIter_New(PsycoObject *po, vinfo_t *list)
{
    vinfo_incref(list);
    return PsycoListIter_NEW(po, list);
}

/* the same, of type tuple_iterator, for a tuple */
EXTERNFN vinfo_t *
PsycoTupleIter_NEW(PsycoObject *po, vinfo_t *tuple);

/* a str iterator over 'seq', an exact str (a reference is taken), of
   the type CPython's iter() gives it: the ASCII iterator where 'ascii'
   and the build has one */
EXTERNFN vinfo_t *
PsycoStrIter_New(PsycoObject *po, vinfo_t *seq, bool ascii);
/* whether str iterators have seqiterobject's layout, so the above can be
   made */
EXTERNFN bool
PsycoStrIter_Known(void);

/* the same for an exact bytes, where bytes iterators have
   seqiterobject's layout (PsycoBytesIter_Known) */
EXTERNFN vinfo_t *
PsycoBytesIter_New(PsycoObject *po, vinfo_t *seq);
EXTERNFN bool
PsycoBytesIter_Known(void);

/* whether v is a virtual sequence, list or tuple iterator */
EXTERNFN bool
PsycoSeqIter_IsVirtual(vinfo_t *v);

#endif /* _PSY_ITEROBJECT_H */
