#ifndef _PSY_BYTESOBJECT_H
#define _PSY_BYTESOBJECT_H

#include "pobject.h"

/* the next item of a bytes iterator over 'seq' at 'index': 1 with *r the
   byte, a virtual int; 0 at the end; -1 on an error */
EXTERNFN int
PsycoBytes_IterItem(PsycoObject *po, vinfo_t *seq, vinfo_t *index,
                    vinfo_t **r);

/* 'x in b' for a constant b and an int x of a word in range(256): a test
   of x's byte (PsycoCode_In). 1 with *result set, 0 for anything else,
   with nothing done, -1 on error. */
EXTERNFN int
PsycoBytes_ConstContains(PsycoObject *po, vinfo_t *b, vinfo_t *x,
                         vinfo_t **result);

#define BYTES_NOT_ONE ((vinfo_t *)1)

/* ord() of an exact bytes, real or a view, of length 1: its byte as a
   word, read from the root; BYTES_NOT_ONE for anything else (another
   length, another type), with nothing done; NULL on an error */
EXTERNFN vinfo_t *
PsycoBytes_Ord(PsycoObject *po, vinfo_t *v);

#endif /* _PSY_BYTESOBJECT_H */
