#ifndef _PSY_RANGEOBJECT_H
#define _PSY_RANGEOBJECT_H

#include "pabstract.h"
#include "pobject.h"

/* range(args) for 1 to 3 int arguments, as a virtual range. Returns 1 with
   a new reference in *result, 0 if the arguments aren't ones it handles or
   the range layouts psyco.h copies aren't this CPython's (the caller falls
   back to the real call), -1 on error or promotion. */
EXTERNFN int
PsycoRange_New(PsycoObject *po, vinfo_t **args, int n, vinfo_t **result);

/* reversed(v): 1 with a virtual range iterator in *result where v is a
   virtual range, 0 where it isn't, -1 on error */
EXTERNFN int
PsycoRange_Reversed(PsycoObject *po, vinfo_t *v, vinfo_t **result);
/* whether v is a virtual range: its start, stop and step, one-digit int
   words, borrowed, in words[0..2] */
EXTERNFN bool
PsycoRange_Words(vinfo_t *v, vinfo_t **words);

#endif /* _PSY_RANGEOBJECT_H */
