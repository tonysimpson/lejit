/* The shortest digits of a double, and repr() of a float made from them */

#ifndef _PSY_FLOATDIGITS_H
#define _PSY_FLOATDIGITS_H

#include "../psyco.h"

/* the longest repr of a double is 24 bytes, "-2.2250738585072014e-308";
   le_double_repr writes some bytes past the end, up to this */
#define LE_DOUBLE_REPR_MAX 48

/* Writes repr(x) into buf (LE_DOUBLE_REPR_MAX bytes, not NUL-terminated,
   anything after the result written over) as CPython's short float repr writes it,
   PyOS_double_to_string(x, 'r', 0, Py_DTSF_ADD_DOT_0, NULL): the
   shortest digits that read back as x, the exponent form below 1e-4 and
   from 1e16, "inf", "-inf", "nan" and "-0.0". Returns its length.
   Only for a CPython whose repr is short (le_float_repr_short). */
EXTERNFN int
le_double_repr(double x, char *buf);

/* whether this CPython's float repr is the short one (sys.float_repr_style
   'short'), which le_double_repr writes; a legacy one is left to CPython */
EXTERNVAR bool le_float_repr_short;

/* repr(x) as a new str, NULL with no memory */
EXTERNFN PyObject *
le_double_repr_str(double x);

#endif /* _PSY_FLOATDIGITS_H */
