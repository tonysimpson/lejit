/* LeJIT's own renderers for format() specs and % conversions of the
   built-in values: word ints and ints of a few digits, bools, floats
   (raw or not), strs and their views, and bytes for bytes %. A spec is
   parsed once, where the code is compiled, into an le_fspec_t, which a
   part of a built string carries as two words; the part is written where
   the string is made (pstrbuild.c). A parser refuses anything it doesn't
   know, and anything CPython would raise for: CPython's own function is
   called then, so its output and errors are CPython's. Writing a field
   fails only where an allocation does. */
#ifndef _PSY_FORMAT_H
#define _PSY_FORMAT_H

#include "../psyco.h"

/* The kind of value a spec is parsed for, as CPython picks its formatter
   by type: an int (or bool), a float, a str (or bytes for bytes %). */
enum { LE_VK_INT, LE_VK_FLOAT, LE_VK_STR };

/* A parsed spec. 'percent' for a % conversion, whose layout is
   PyUnicode_Format's (unicode_format_arg_output); otherwise format()'s
   (calc_number_widths and fill_number, format_string_internal). */
typedef struct {
    Py_UCS4 fill;
    char type;  /* format(): the presentation type, with the kind's default
                   given; %: the conversion character */
    char align; /* format(): '<', '>', '^' or '=' */
    char sign;  /* 0, '+' or ' ' */
    char group, frac_group; /* 0, ',' or '_' */
    bool z, alt, plain;     /* plain: an empty spec, which is str() */
    bool percent, ljust, zero;
    bool as_float;               /* an int formatted as a float (e, f, g, %) */
    bool bytes;                  /* written as bytes (bytes %) */
    Py_ssize_t width, precision; /* -1 for none */
} le_fspec_t;

/* The words a value is passed as, after the spec's two words, by its
   form (LE_FV_...): a word int's value; an int's object (an exact int of
   at most LE_FIELD_DIGITS_MAX digits, or a bool); a double's bits; a
   float, str or bytes object; a view's root, start and length. */
enum {
    LE_FV_WORD,
    LE_FV_INT,
    LE_FV_DOUBLE,
    LE_FV_FLOAT,
    LE_FV_STR,
    LE_FV_VIEW,
    LE_FV_BYTES
};
#define LE_FV_WORDS(form) ((form) == LE_FV_VIEW ? 3 : 1)

/* An int written by digits CPython made (PyNumber_ToBase, PyObject_Str)
   has at most this many of PyLong_SHIFT bits: under any
   int_max_str_digits limit, so making them can't raise. One formatted as
   a float has at most LE_FIELD_FLOAT_DIGITS_MAX, below a double's range. */
#define LE_FIELD_DIGITS_MAX 70
#define LE_FIELD_FLOAT_DIGITS_MAX 34

/* the largest width and precision a spec keeps in its words */
#define LE_FSPEC_MAX 0x7ffffffeL

/* format(): spec (an exact str) parsed for a value of kind vk; 1 if
   LeJIT renders it exactly as CPython would, 0 for CPython's call (which
   may raise) */
EXTERNFN int
le_fspec_parse(PyObject *spec, int vk, le_fspec_t *f);

/* A % conversion parsed from fmt (kind and data, n characters) at 'pos',
   just after its '%'; *pf gets it and *end where the next text starts.
   1 if LeJIT can compile it, 0 for CPython's call. The conversion is
   pf->spec.type; star_width and star_prec: taken from the values. */
typedef struct {
    le_fspec_t spec;
    Py_ssize_t key_start, key_len; /* the mapping key; key_start -1 none */
    bool star_width, star_prec;
} le_pfield_t;
EXTERNFN int
le_pfield_parse(int kind, const void *data, Py_ssize_t pos, Py_ssize_t n,
                bool bytes, le_pfield_t *pf, Py_ssize_t *end);
/* whether the spec of conversion pf->spec.type takes a value of kind vk
   (and form), where LeJIT writes it: 1 yes, 0 CPython's call */
EXTERNFN int
le_pfield_takes(const le_fspec_t *f, int vk);

/* the spec as two words and back */
EXTERNFN void
le_fspec_pack(const le_fspec_t *f, int form, long *a, long *b);
EXTERNFN int
le_fspec_unpack(long a, long b, le_fspec_t *f);

/* A field's layout, measured before it is written (one pass for the
   lengths, one for the characters, as the parts are). */
typedef struct {
    le_fspec_t s;
    Py_ssize_t lpad, spad, rpad, total;
    Py_UCS4 lfill, sfill, rfill, maxchar;
    char sign, upper;
    char prefix[3];
    int nprefix;
    /* a number: digits[0:n_int] then, if dot, '.' and n_frac digits, then
       n_rest characters (an exponent, '%', 'inf', 'nan') */
    const char *digits;
    Py_ssize_t n_int, n_frac, n_rest, min_width, n_grouped, n_grouped_frac;
    int group_len;
    bool dot;
    Py_UCS4 ch; /* 'c': the character, the only thing written */
    bool is_char;
    /* a str or bytes: src[start:start + len] */
    PyObject *src;
    Py_ssize_t start, len;
    bool is_text;
    /* what was made for the digits, freed by le_field_release */
    char *heap;
    PyObject *made;
    char buf[80];
} le_field_t;

/* the field of value words w (form 'form') with the spec's words a and
   b: its length and widest character in f; -1 on an error (an
   allocation) */
EXTERNFN int
le_field_measure(le_field_t *f, long a, long b, const long *w);
/* its characters into data (of the given kind, 1 for bytes) from pos */
EXTERNFN void
le_field_write(const le_field_t *f, int kind, void *data, Py_ssize_t pos);
EXTERNFN void
le_field_release(le_field_t *f);
/* where the field is a str's or bytes' characters as they are (no
   padding or cut): 1 */
EXTERNFN int
le_field_is_plain_text(const le_field_t *f);

/* whether the renderer takes 'value' (of kind vk) with this spec: the
   checks compiled code makes where a field is formatted (an int short
   enough, a character in range; a bool not written as text) */
EXTERNFN bool
le_fspec_value_fits(PyObject *value, const le_fspec_t *f, int vk);
/* the most PyLong_SHIFT-bit digits an int may have for this spec */
EXTERNFN int
le_fspec_digits_max(const le_fspec_t *f);

/* format(value, spec) or a % conversion of value by LeJIT's renderer
   (value an exact int, bool, float, str or bytes): a new str (bytes), or
   NULL with no error where it doesn't render it, NULL with an error on
   one */
EXTERNFN PyObject *
le_render(PyObject *value, const le_fspec_t *f);

/* Whether LeJIT's renderer gives CPython's output for a few probe values
   of kind vk with this spec: 'spec' the format() spec, or for a % field
   NULL (the conversion's text is made from f). Compiled code uses the
   renderer only where it does. */
EXTERNFN bool
le_fspec_probe(PyObject *spec, const le_fspec_t *f, int vk);

/* PyObject_Format(value, spec) with a spec known only at run time: the
   renderer where it renders it, else CPython's call; for raw doubles and
   word ints too */
EXTERNFN PyObject *
cimpl_format_dynamic(PyObject *value, PyObject *spec);
EXTERNFN PyObject *
cimpl_format_dynamic_double(PyObject *spec, double x);

/* lejit._core._format_check(value, spec, percent=False): (LeJIT's str or
   None, CPython's str or the exception it raised) */
EXTERNFN PyObject *
le_format_check(PyObject *self, PyObject *args);

#endif /* _PSY_FORMAT_H */
