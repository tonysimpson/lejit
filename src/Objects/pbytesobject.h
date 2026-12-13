#ifndef _PSY_BYTESOBJECT_H
#define _PSY_BYTESOBJECT_H

#include "pobject.h"

/* the next item of a bytes iterator over 'seq' at 'index': 1 with *r the
   byte, a virtual int; 0 at the end; -1 on an error */
EXTERNFN int
PsycoBytes_IterItem(PsycoObject *po, vinfo_t *seq, vinfo_t *index,
                    vinfo_t **r);

#endif /* _PSY_BYTESOBJECT_H */
