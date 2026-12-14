#ifndef _PSY_SEARCH_H
#define _PSY_SEARCH_H

#include "pabstract.h"
#include "pobject.h"

/* 'sub in str' for a str or str view 'str' known only at run time and a
   constant one-character str 'sub': one call to psearch.c's find helper. 1
   with the result (an int 0 or 1, or NULL on an error) in *result; 0 for
   anything else, with nothing done. */
EXTERNFN int
PsycoSearch_Contains(PsycoObject *po, vinfo_t *str, vinfo_t *sub,
                     vinfo_t **result);

#endif /* _PSY_SEARCH_H */
