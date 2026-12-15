/* Strings built from parts, not made until something needs the object
   (pstrbuild.c): str and bytes made by +, BUILD_STRING, %, str.format,
   join and str(int), and a str grown by s += x. */
#ifndef _PSY_STRBUILD_H
#define _PSY_STRBUILD_H

#include "pobject.h"

/* FORMAT_VALUE of 'n', an exact int, with no conversion and no spec, or
   str(n): 1 with *part its str() not made yet, 0 if it is not made (an int
   too long), -1 on an error or promotion */
EXTERNFN int
PsycoUnicode_DecimalPart(PsycoObject *po, vinfo_t *n, vinfo_t **part);

/* BUILD_STRING of the n str from 'items': 1 with *result the str, 0 for
   CPython's way, -1 on an error */
EXTERNFN int
PsycoUnicode_BuildString(PsycoObject *po, vinfo_t **items, int n,
                         vinfo_t **result);

/* left + right, two exact str, stored back into the local 'left' came
   from (ceval.c:unicode_concatenate's case): a str growing in a buffer.
   'steal': the call may take the reference 'left' holds, which then holds
   none. A new reference, or NULL on an error. */
EXTERNFN vinfo_t *
PsycoUnicode_Append(PsycoObject *po, vinfo_t *left, vinfo_t *right,
                    bool steal);

/* sep.join(x) of an exact str 'sep' and a list or tuple whose items are
   known: the str, or VINFO_OK for CPython's way */
EXTERNFN vinfo_t *
PsycoUnicode_JoinParts(PsycoObject *po, vinfo_t *sep, vinfo_t *x);

/* len() and == of a str built from parts, read from them: VINFO_OK where
   'v' (or neither of v and w) is not one. The == result is a run-time int,
   1 if equal. */
/* format(v, spec) as FORMAT_VALUE makes it, spec NULL for none: a field
   of the str built where it is made for the built-in values, else
   PsycoObject_Format */
EXTERNFN vinfo_t *
PsycoUnicode_FormatValue(PsycoObject *po, vinfo_t *v, vinfo_t *spec);
EXTERNFN vinfo_t *
PsycoUnicode_BuiltLength(PsycoObject *po, vinfo_t *v);
EXTERNFN vinfo_t *
PsycoUnicode_BuiltEq(PsycoObject *po, vinfo_t *v, vinfo_t *w);

/* v.startswith(prefix) of a str built from parts and a constant str
   prefix: a run-time int, 1 if it starts so; VINFO_OK where it isn't */
EXTERNFN vinfo_t *
PsycoUnicode_PartsStartsWith(PsycoObject *po, vinfo_t *v, vinfo_t *prefix);

/* s[i] of a str built from parts, for a constant i in a constant part
   before any other: the character, cached as CPython's is; VINFO_OK
   otherwise */
EXTERNFN vinfo_t *
PsycoUnicode_BuiltItem(PsycoObject *po, vinfo_t *v, vinfo_t *i);

/* len() of bytes built from parts, or VINFO_OK */
EXTERNFN vinfo_t *
PsycoBytes_BuiltLength(PsycoObject *po, vinfo_t *v);

/* A str compiled code made and keeps (stored, returned, passed on):
   PsycoStr_Keepable, whether virtual v is one that PsycoStr_Keep makes as
   a str block or the str table's (compact.h:le_str_kept); PsycoStr_Keep,
   v made so (compact, or real where it is too long to be a block, or is
   the table's real str or one of the parts itself); false on an error */
EXTERNFN bool
PsycoStr_Keepable(vinfo_t *v);
EXTERNFN bool
PsycoStr_Keep(PsycoObject *po, vinfo_t *v);

/* lejit._core._join(sep, x): sep.join(x) for a str or bytes sep, which
   the join standins call, so that compiled code reaches the joins' own
   compiling (a call of the unbound method would not) */
EXTERNFN PyObject *
le_standin_join(PyObject *self, PyObject *args);

#endif /* _PSY_STRBUILD_H */
