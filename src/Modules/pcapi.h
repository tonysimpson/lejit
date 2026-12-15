#ifndef _PSY_CAPI_H
#define _PSY_CAPI_H

#include "../Objects/pabstract.h"

/* the call ml(vself, *vargs) of a METH_FASTCALL builtin with no keywords,
   made to its LeValue function where its module gave one, or to its
   typed function's LeJIT entry (include/lejit_capi.h); NULL with no exception set where the builtin's
   own call is to be made (Modules/pcapi.c) */
EXTERNFN vinfo_t *
PsycoCapi_Call(PsycoObject *po, PyMethodDef *ml, vinfo_t *vself,
               vinfo_t *vargs);

/* _imp.create_dynamic wrapped, so that each extension module imported
   from now on has its LeInit_<name> called, and those in sys.modules
   already too; nothing where the compact forms the table builds aren't
   set up. Once, after the compiler is set up. */
EXTERNFN void
PsycoCapi_Start(void);

#endif /* _PSY_CAPI_H */
