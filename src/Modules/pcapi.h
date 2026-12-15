#ifndef _PSY_CAPI_H
#define _PSY_CAPI_H

#include "../Objects/pabstract.h"

/* the call ml(vself, *vargs) of a METH_FASTCALL builtin with no keywords,
   made to its LeValue function where its module gave one
   (include/lejit_capi.h); NULL with no exception set where the builtin's
   own call is to be made (Modules/pcapi.c) */
EXTERNFN vinfo_t *
PsycoCapi_Call(PsycoObject *po, PyMethodDef *ml, vinfo_t *vself,
               vinfo_t *vargs);

#endif /* _PSY_CAPI_H */
