/***************************************************************/
/***   str(), repr(), format(), int(), float(), complex() and  ***/
/***   index of an instance of a heap class                  ***/
/***************************************************************/

#ifndef _PSY_CONVERT_H
#define _PSY_CONVERT_H

#include "pobject.h"

/* PyObject_Str(v), PyObject_Repr(v) and PyObject_Format(v, spec) ('spec'
   NULL for none): an instance of a heap class whose method is a Python
   function calls it directly, so the instance stays as it is; anything
   else is CPython's call */
EXTERNFN vinfo_t *
PsycoObject_Str(PsycoObject *po, vinfo_t *v);
EXTERNFN vinfo_t *
PsycoObject_Repr(PsycoObject *po, vinfo_t *v);
EXTERNFN vinfo_t *
PsycoObject_Format(PsycoObject *po, vinfo_t *v, vinfo_t *spec);

/* tp(v) for tp str, int, float or complex, PyNumber_Index(v) and
   PyNumber_AsSsize_t(v, err), done the same way; VINFO_OK where the
   caller is to make CPython's call (v is no such instance, or on the path
   where its class changed) */
EXTERNFN vinfo_t *
PsycoSpecial_Convert(PsycoObject *po, PyTypeObject *tp, vinfo_t *v);
EXTERNFN vinfo_t *
PsycoSpecial_Index(PsycoObject *po, vinfo_t *v);
EXTERNFN vinfo_t *
PsycoSpecial_AsSsize_t(PsycoObject *po, vinfo_t *v, PyObject *err);

#endif /* _PSY_CONVERT_H */
