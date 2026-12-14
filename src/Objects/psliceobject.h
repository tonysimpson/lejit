#ifndef _PSY_SLICEOBJECT_H
#define _PSY_SLICEOBJECT_H

#include "pabstract.h"
#include "pobject.h"

/* BUILD_SLICE: a virtual slice of start, stop and step (NULL for None).
   Takes new references to the three. */
EXTERNFN vinfo_t *
PsycoSlice_New(vinfo_t *start, vinfo_t *stop, vinfo_t *step);

/* the same of a slice constant's start, stop and step, which is that
   constant when forced; 'slice' is borrowed and must outlive the compiled
   code */
EXTERNFN vinfo_t *
PsycoSlice_FromConstant(PyObject *slice);

/* PySlice_Unpack for a virtual slice whose step is None and whose bounds
   are None or ints: start and stop as Py_ssize_t words, new references in
   *pstart and *pstop. Returns 1; 0 for anything else (the caller passes the
   slice on, which computes the real object); -1 on error or promotion. */
EXTERNFN int
PsycoSlice_Unpack(PsycoObject *po, vinfo_t *slice, vinfo_t **pstart,
                  vinfo_t **pstop);

/* the same for bounds that are None or exact ints, also for a constant step
   other than 0, in *pstep (1 where it is None) */
EXTERNFN int
PsycoSlice_UnpackStep(PsycoObject *po, vinfo_t *slice, vinfo_t **pstart,
                      vinfo_t **pstop, long *pstep);

/* _PyEval_SliceIndex of a bound that is None ('dflt') or an int (a
   subclass too, read without calling it): a new reference to the
   Py_ssize_t word in *pw. Returns 1; 0 for anything else, which calls
   nothing; -1 on error or promotion. */
EXTERNFN int
PsycoSlice_Index(PsycoObject *po, vinfo_t *v, Py_ssize_t dflt, vinfo_t **pw);

/* PySlice_AdjustIndices's step-1 bounds of x[i:j] on a length n (i and j
   words as PsycoSlice_Unpack gives them): new references to the start in
   *pstart and the length, 0 if empty, in *plen; false on an error. In line
   where 0 <= i <= j <= n (a j of None is n), else by a call. */
EXTERNFN bool
PsycoSlice_Bounds(PsycoObject *po, vinfo_t *n, vinfo_t *i, vinfo_t *j,
                  vinfo_t **pstart, vinfo_t **plen);
#endif /* _PSY_SLICEOBJECT_H */
