/*
 * LeJIT's own renderers for format() specs and % conversions of the
 * built-in values (pformat.h). The layouts are CPython's: format()'s is
 * calc_number_widths, fill_number, the thousands grouping and
 * format_string_internal (Python/formatter_unicode.c, from 3.15
 * Objects/unicode_formatter.c); %'s is unicode_format_arg_output and
 * _PyBytes_FormatEx's, which lay out alike. Digits are LeJIT's for word
 * ints, CPython's own for longer ints (PyNumber_ToBase, PyObject_Str) and
 * for every float (PyOS_double_to_string, with the mode and flags
 * format_float_internal and formatfloat choose). The parsers refuse
 * anything outside the grammar they know and anything CPython raises for,
 * so a spec LeJIT renders is one CPython renders the same; what CPython's
 * grammar has on this version is found at start-up by formatting a probe
 * value per feature.
 */
#include "pformat.h"
#include "pfloatdigits.h"
#include "../initialize.h"
#include <math.h>

/* what this CPython's spec grammar has, found at start-up */
static bool has_z;          /* 'z', no negative zero (3.11) */
static bool has_frac_group; /* ',' or '_' after the '.' (3.14) */
/* a '0' before the width makes '=' the alignment only where the kind's
   default is '>' (3.10); before, for a str too, which then raises */
static bool zero_keeps_align;

static PyObject *empty_str;

/* ---- parsing ---- */

static bool
is_align(Py_UCS4 c)
{
    return c == '<' || c == '>' || c == '=' || c == '^';
}

/* ASCII digits at *pos into *out (left as it is where there are none):
   how many, or -1 for a number LeJIT doesn't take (a decimal digit that
   isn't ASCII, which CPython reads too, or one too large) */
static int
read_digits(int kind, const void *data, Py_ssize_t n, Py_ssize_t *pos,
            Py_ssize_t *out)
{
    Py_ssize_t x = 0;
    int count = 0;
    for (; *pos < n; (*pos)++, count++) {
        Py_UCS4 c = PyUnicode_READ(kind, data, *pos);
        if (c < '0' || c > '9') {
            if (c >= 128 && Py_UNICODE_TODECIMAL(c) >= 0)
                return -1;
            break;
        }
        x = x * 10 + (c - '0');
        if (x > LE_FSPEC_MAX)
            return -1;
    }
    if (count > 0)
        *out = x;
    return count;
}

DEFINEFN int
le_fspec_parse(PyObject *spec, int vk, le_fspec_t *f)
{
    Py_ssize_t n, pos = 0;
    int kind, consumed;
    const void *data;
    bool fill_given = false, align_given = false;
    char deftype = vk == LE_VK_STR ? 's' : vk == LE_VK_INT ? 'd' : 0;
    char defalign = vk == LE_VK_STR ? '<' : '>';
    Py_UCS4 c;
    memset(f, 0, sizeof(*f));
    f->fill = ' ';
    f->align = defalign;
    f->width = f->precision = -1;
    if (!PyUnicode_CheckExact(spec) || PyUnicode_READY(spec) < 0) {
        PyErr_Clear();
        return 0;
    }
    n = PyUnicode_GET_LENGTH(spec);
    kind = PyUnicode_KIND(spec);
    data = PyUnicode_DATA(spec);
    f->type = deftype;
    if (n == 0) {
        f->plain = true;
        return 1;
    }
#define AT(i) PyUnicode_READ(kind, data, (i))
    if (n >= 2 && is_align(AT(1))) {
        f->align = (char)AT(1);
        f->fill = AT(0);
        fill_given = align_given = true;
        pos = 2;
    }
    else if (is_align(AT(0))) {
        f->align = (char)AT(0);
        align_given = true;
        pos = 1;
    }
    if (pos < n && ((c = AT(pos)) == ' ' || c == '+' || c == '-')) {
        f->sign = (char)c;
        pos++;
    }
    if (pos < n && AT(pos) == 'z') {
        if (!has_z)
            return 0;
        f->z = true;
        pos++;
    }
    if (pos < n && AT(pos) == '#') {
        f->alt = true;
        pos++;
    }
    if (!fill_given && pos < n && AT(pos) == '0') {
        f->fill = '0';
        if (!align_given && (defalign == '>' || !zero_keeps_align))
            f->align = '=';
        pos++;
    }
    if (read_digits(kind, data, n, &pos, &f->width) < 0)
        return 0;
    if (pos < n && AT(pos) == ',') {
        f->group = ',';
        pos++;
    }
    if (pos < n && AT(pos) == '_') {
        if (f->group)
            return 0;
        f->group = '_';
        pos++;
    }
    if (pos < n && AT(pos) == ',')
        return 0;
    if (pos < n && AT(pos) == '.') {
        pos++;
        consumed = read_digits(kind, data, n, &pos, &f->precision);
        if (consumed < 0)
            return 0;
        if (has_frac_group) {
            if (pos < n && AT(pos) == ',') {
                f->frac_group = ',';
                pos++;
                consumed++;
            }
            if (pos < n && AT(pos) == '_') {
                if (f->frac_group)
                    return 0;
                f->frac_group = '_';
                pos++;
                consumed++;
            }
            if (pos < n && AT(pos) == ',')
                return 0;
        }
        if (consumed == 0)
            return 0;
    }
    if (n - pos > 1)
        return 0;
    if (n - pos == 1) {
        c = AT(pos);
        if (c >= 128 || c == 0)
            return 0;
        f->type = (char)c;
    }
#undef AT
    if (f->group) {
        switch (f->type) {
            case 'd':
            case 'e':
            case 'f':
            case 'g':
            case 'E':
            case 'G':
            case '%':
            case 'F':
            case 0:
                break;
            case 'b':
            case 'o':
            case 'x':
            case 'X':
                if (f->group == '_')
                    break;
                return 0;
            default:
                return 0;
        }
    }
    switch (vk) {
        case LE_VK_STR:
            if (f->type != 's' || f->sign || f->z || f->alt || f->align == '=')
                return 0;
            return 1;
        case LE_VK_INT:
            switch (f->type) {
                case 'c':
                    if (f->sign || f->alt)
                        return 0;
                    /* fall through */
                case 'b':
                case 'd':
                case 'o':
                case 'x':
                case 'X':
                    return f->precision == -1 && !f->z;
                case 'e':
                case 'E':
                case 'f':
                case 'F':
                case 'g':
                case 'G':
                case '%':
                    f->as_float = true;
                    return 1;
            }
            return 0;
        default:
            switch (f->type) {
                case 0:
                case 'e':
                case 'E':
                case 'f':
                case 'F':
                case 'g':
                case 'G':
                case '%':
                    return 1;
            }
            return 0;
    }
}

DEFINEFN int
le_pfield_parse(int kind, const void *data, Py_ssize_t pos, Py_ssize_t n,
                bool bytes, le_pfield_t *pf, Py_ssize_t *end)
{
    le_fspec_t *f = &pf->spec;
    Py_UCS4 c;
    bool plus = false, blank = false;
    memset(pf, 0, sizeof(*pf));
    f->percent = true;
    f->bytes = bytes;
    f->fill = ' ';
    f->width = f->precision = -1;
    pf->key_start = -1;
#define AT(i) PyUnicode_READ(kind, data, (i))
    if (pos >= n)
        return 0;
    if (AT(pos) == '(') {
        int depth = 1;
        Py_ssize_t ks = ++pos;
        while (pos < n && depth > 0) {
            c = AT(pos);
            if (c == ')')
                depth--;
            else if (c == '(')
                depth++;
            pos++;
        }
        if (depth > 0)
            return 0;
        pf->key_start = ks;
        pf->key_len = pos - 1 - ks;
    }
    for (; pos < n; pos++) {
        c = AT(pos);
        if (c == '-')
            f->ljust = true;
        else if (c == '+')
            plus = true;
        else if (c == ' ')
            blank = true;
        else if (c == '#')
            f->alt = true;
        else if (c == '0')
            f->zero = true;
        else
            break;
    }
    f->sign = plus ? '+' : blank ? ' ' : 0;
    if (pos < n && AT(pos) == '*') {
        if (pf->key_start >= 0)
            return 0;
        pf->star_width = true;
        pos++;
    }
    else if (read_digits(kind, data, n, &pos, &f->width) < 0)
        return 0;
    if (pos < n && AT(pos) == '.') {
        pos++;
        f->precision = 0;
        if (pos < n && AT(pos) == '*') {
            if (pf->key_start >= 0)
                return 0;
            pf->star_prec = true;
            pos++;
        }
        else if (read_digits(kind, data, n, &pos, &f->precision) < 0)
            return 0;
    }
    if (pos < n && ((c = AT(pos)) == 'h' || c == 'l' || c == 'L'))
        pos++;
    if (pos >= n)
        return 0;
    c = AT(pos);
#undef AT
    pos++;
    switch (c) {
        case 'i':
        case 'u':
            c = 'd';
            break;
        case 'b':
            if (!bytes)
                return 0;
            c = 's';
            break;
        case 's':
        case 'r':
        case 'a':
        case 'd':
        case 'o':
        case 'x':
        case 'X':
        case 'e':
        case 'E':
        case 'f':
        case 'F':
        case 'g':
        case 'G':
        case 'c':
            break;
        default:
            return 0;
    }
    f->type = (char)c;
    *end = pos;
    return 1;
}

DEFINEFN int
le_pfield_takes(const le_fspec_t *f, int vk)
{
    switch (f->type) {
        case 's':
            /* bytes %s takes bytes only */
            return !f->bytes || vk == LE_VK_STR;
        case 'r':
        case 'a':
            /* a str's repr is CPython's; bytes %r is ascii() */
            return !f->bytes && vk != LE_VK_STR;
        case 'd':
        case 'o':
        case 'x':
        case 'X':
        case 'c':
            return vk == LE_VK_INT;
        default:
            return vk != LE_VK_STR;
    }
}

/* ---- the spec as two words ---- */

static const char aligns[4] = {'<', '>', '^', '='};
static const char signs[4] = {0, '+', ' ', '-'};
static const char groups[3] = {0, ',', '_'};

static int
code_of(const char *codes, int n, char c)
{
    int i;
    for (i = 0; i < n; i++)
        if (codes[i] == c)
            return i;
    return 0;
}

DEFINEFN void
le_fspec_pack(const le_fspec_t *f, int form, long *a, long *b)
{
    unsigned long x = f->fill;
    x |= (unsigned long)(unsigned char)f->type << 21;
    x |= (unsigned long)code_of(aligns, 4, f->align) << 28;
    x |= (unsigned long)code_of(signs, 4, f->sign) << 31;
    x |= (unsigned long)f->z << 33;
    x |= (unsigned long)f->alt << 34;
    x |= (unsigned long)code_of(groups, 3, f->group) << 35;
    x |= (unsigned long)code_of(groups, 3, f->frac_group) << 37;
    x |= (unsigned long)f->percent << 39;
    x |= (unsigned long)f->ljust << 40;
    x |= (unsigned long)f->zero << 41;
    x |= (unsigned long)f->plain << 42;
    x |= (unsigned long)f->as_float << 43;
    x |= (unsigned long)f->bytes << 44;
    x |= (unsigned long)form << 48;
    *a = (long)x;
    *b = (long)((unsigned long)(f->width + 1) |
                ((unsigned long)(f->precision + 1) << 32));
}

DEFINEFN int
le_fspec_unpack(long a, long b, le_fspec_t *f)
{
    unsigned long x = (unsigned long)a, y = (unsigned long)b;
    f->fill = (Py_UCS4)(x & 0x1fffff);
    f->type = (char)((x >> 21) & 0x7f);
    f->align = aligns[(x >> 28) & 3];
    f->sign = signs[(x >> 31) & 3];
    f->z = (x >> 33) & 1;
    f->alt = (x >> 34) & 1;
    f->group = groups[(x >> 35) & 3];
    f->frac_group = groups[(x >> 37) & 3];
    f->percent = (x >> 39) & 1;
    f->ljust = (x >> 40) & 1;
    f->zero = (x >> 41) & 1;
    f->plain = (x >> 42) & 1;
    f->as_float = (x >> 43) & 1;
    f->bytes = (x >> 44) & 1;
    f->width = (Py_ssize_t)(y & 0xffffffffUL) - 1;
    f->precision = (Py_ssize_t)(y >> 32) - 1;
    return (int)((x >> 48) & 15);
}

/* ---- layout ---- */

/* The digits d[0:n] grouped every g (0 for none) with the separator sep
   (0 for an empty one), padded with '0' to min_width, as
   _PyUnicode_InsertThousandsGrouping lays them out: the count of
   characters, and where data isn't NULL, them written into data from pos
   (count characters, known from the counting call). 'forward': groups
   from the left (a fraction's). */
static Py_ssize_t
grouping(const char *d, Py_ssize_t n, Py_ssize_t min_width, int g, char sep,
         bool forward, int kind, void *data, Py_ssize_t pos,
         Py_ssize_t count_known)
{
    Py_ssize_t count = 0, remaining = n, len, zeros, chars, j;
    Py_ssize_t seplen = sep ? 1 : 0;
    Py_ssize_t bpos = forward ? pos : pos + count_known,
               dpos = forward ? 0 : n;
    bool use_sep = false, broken = false;
    if (min_width < 0)
        min_width = 0;
    for (;;) {
        if (g > 0) {
            Py_ssize_t m = remaining > min_width ? remaining : min_width;
            len = g < (m > 1 ? m : 1) ? g : (m > 1 ? m : 1);
        }
        else {
            len = remaining > min_width ? remaining : min_width;
            if (len < 1)
                len = 1;
        }
        zeros = len - remaining > 0 ? len - remaining : 0;
        chars = remaining < len ? remaining : len;
        if (chars < 0)
            chars = 0;
        count += (use_sep ? seplen : 0) + zeros + chars;
        if (data != NULL) {
            if (forward) {
                if (use_sep && seplen)
                    PyUnicode_WRITE(kind, data, bpos++, sep);
                for (j = 0; j < chars; j++)
                    PyUnicode_WRITE(kind, data, bpos++, d[dpos++]);
                for (j = 0; j < zeros; j++)
                    PyUnicode_WRITE(kind, data, bpos++, '0');
            }
            else {
                if (use_sep && seplen)
                    PyUnicode_WRITE(kind, data, --bpos, sep);
                for (j = 0; j < chars; j++)
                    PyUnicode_WRITE(kind, data, --bpos, d[--dpos]);
                for (j = 0; j < zeros; j++)
                    PyUnicode_WRITE(kind, data, --bpos, '0');
            }
        }
        if (g <= 0 || broken)
            break;
        use_sep = true;
        remaining -= chars;
        min_width -= len;
        if (remaining <= 0 && min_width <= 0)
            break;
        min_width -= seplen;
    }
    return count;
}

/* digits of a word in base 2, 8, 10 or 16, at the end of buf (at least
   65 bytes): their start, and their count in *n (no sign) */
static char *
word_digits(unsigned long u, int base, bool upper, char *end, Py_ssize_t *n)
{
    const char *hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char *d = end;
    do *--d = hex[u % base];
    while ((u /= base) != 0);
    *n = end - d;
    return d;
}

static int
base_of(char type)
{
    switch (type) {
        case 'b':
            return 2;
        case 'o':
            return 8;
        case 'x':
        case 'X':
            return 16;
    }
    return 10;
}

/* an int's digits in the base, without its sign: in f->buf, or of a str
   CPython made (f->made); *neg whether it is negative. -1 on an error. */
static int
int_digits(le_field_t *f, bool is_word, long word, PyObject *obj, int base,
           bool upper, const char **digits, Py_ssize_t *n, bool *neg)
{
    if (!is_word) {
        int overflow;
        word = PyLong_AsLongAndOverflow(obj, &overflow);
        if (word == -1 && PyErr_Occurred())
            return -1;
        if (overflow) {
            Py_ssize_t skip;
            const char *s;
            f->made =
                base == 10 ? PyObject_Str(obj) : PyNumber_ToBase(obj, base);
            if (f->made == NULL)
                return -1;
            s = (const char *)PyUnicode_DATA(f->made);
            *n = PyUnicode_GET_LENGTH(f->made);
            *neg = s[0] == '-';
            skip = (*neg ? 1 : 0) + (base == 10 ? 0 : 2);
            *digits = s + skip;
            *n -= skip;
            if (upper) {
                /* made for this field alone */
                char *w = (char *)PyUnicode_DATA(f->made);
                Py_ssize_t j;
                for (j = skip; j < skip + *n; j++)
                    if (w[j] >= 'a' && w[j] <= 'f')
                        w[j] -= 'a' - 'A';
            }
            return 0;
        }
    }
    *neg = word < 0;
    *digits =
        word_digits(word < 0 ? 0UL - (unsigned long)word : (unsigned long)word,
                    base, upper, f->buf + sizeof(f->buf), n);
    return 0;
}

/* format()'s padding around a number whose characters other than the
   integer digits are n_other, and the integer digits grouped */
static void
number_widths(le_field_t *f, Py_ssize_t n_other)
{
    const le_fspec_t *s = &f->s;
    Py_ssize_t pad;
    f->min_width = s->fill == '0' && s->align == '=' ? s->width - n_other : 0;
    f->n_grouped = f->n_int > 0
                       ? grouping(NULL, f->n_int, f->min_width, f->group_len,
                                  s->group, false, 0, NULL, 0, 0)
                       : 0;
    pad = s->width - (n_other + f->n_grouped);
    if (pad > 0) {
        switch (s->align) {
            case '<':
                f->rpad = pad;
                break;
            case '^':
                f->lpad = pad / 2;
                f->rpad = pad - f->lpad;
                break;
            case '=':
                f->spad = pad;
                break;
            default:
                f->lpad = pad;
        }
        f->lfill = f->sfill = f->rfill = s->fill;
        if (s->fill > f->maxchar)
            f->maxchar = s->fill;
    }
    f->total = f->lpad + n_other + f->n_grouped + f->spad + f->rpad;
}

/* format()'s sign for a number, negative or not */
static void
number_sign(le_field_t *f, bool neg)
{
    if (neg)
        f->sign = '-';
    else if (f->s.sign == '+' || f->s.sign == ' ')
        f->sign = f->s.sign;
}

/* format() of an int as an int (format_long_internal) */
static int
int_layout(le_field_t *f, bool is_word, long word, PyObject *obj)
{
    const le_fspec_t *s = &f->s;
    bool neg;
    int base = base_of(s->type);
    f->maxchar = 127;
    if (s->type == 'c') {
        if (!is_word && (word = PyLong_AsLong(obj)) == -1 && PyErr_Occurred())
            return -1;
        f->is_char = true;
        f->ch = (Py_UCS4)word;
        if (f->ch > f->maxchar)
            f->maxchar = f->ch;
        number_widths(f, 1);
        return 0;
    }
    if (int_digits(f, is_word, word, obj, base, s->type == 'X', &f->digits,
                   &f->n_int, &neg) < 0)
        return -1;
    number_sign(f, neg);
    if (s->alt && base != 10) {
        f->prefix[0] = '0';
        f->prefix[1] = base == 2 ? 'b' : base == 8 ? 'o' : 'x';
        if (s->type == 'X')
            f->prefix[1] = 'X';
        f->nprefix = 2;
    }
    f->group_len = !s->group ? 0 : s->group == '_' && base != 10 ? 4 : 3;
    number_widths(f, (f->sign != 0) + f->nprefix);
    return 0;
}

/* the digits of a double as PyOS_double_to_string gives them, NUL
   terminated, with room for one more character: repr's shortest digits
   in f->buf where LeJIT makes them, else in f->heap; NULL on an error */
static char *
double_text(le_field_t *f, double x, char type, int precision, int flags)
{
    if (type == 'r' && flags == Py_DTSF_ADD_DOT_0 && le_float_repr_short) {
        f->buf[le_double_repr(x, f->buf)] = '\0';
        return f->buf;
    }
    f->heap = PyOS_double_to_string(x, type, precision, flags, NULL);
    return f->heap;
}

/* format() of a double (format_float_internal) */
static int
float_layout(le_field_t *f, double x)
{
    const le_fspec_t *s = &f->s;
    char type = s->type;
    int precision = (int)s->precision, defprec = 6, flags = 0;
    bool pct = false, neg;
    const char *p;
    Py_ssize_t n, other;
    if (s->alt)
        flags |= Py_DTSF_ALT;
#ifdef Py_DTSF_NO_NEG_0
    /* without it, z isn't parsed (has_z) */
    if (s->z)
        flags |= Py_DTSF_NO_NEG_0;
#endif
    if (type == 0) {
        flags |= Py_DTSF_ADD_DOT_0;
        type = 'r';
        defprec = 0;
    }
    if (type == '%') {
        type = 'f';
        x *= 100;
        pct = true;
    }
    if (precision < 0)
        precision = defprec;
    else if (type == 'r')
        type = 'g';
    char *t = double_text(f, x, type, precision, flags);
    if (t == NULL)
        return -1;
    n = (Py_ssize_t)strlen(t);
    if (pct)
        t[n++] = '%'; /* over the trailing zero, as CPython does */
    p = t;
    neg = p[0] == '-';
    if (neg) {
        p++;
        n--;
    }
    f->digits = p;
    while (f->n_int < n && Py_ISDIGIT(p[f->n_int])) f->n_int++;
    f->dot = f->n_int < n && p[f->n_int] == '.';
    while (f->n_int + f->dot + f->n_frac < n &&
           Py_ISDIGIT(p[f->n_int + f->dot + f->n_frac]))
        f->n_frac++;
    f->n_rest = n - f->n_int - f->dot - f->n_frac;
    f->maxchar = 127;
    number_sign(f, neg);
    f->group_len = s->group ? 3 : 0;
    f->n_grouped_frac =
        f->n_frac == 0  ? 0
        : s->frac_group ? grouping(p + f->n_int + f->dot, f->n_frac, f->n_frac,
                                   3, s->frac_group, true, 0, NULL, 0, 0)
                        : f->n_frac;
    other = (f->sign != 0) + f->dot + f->n_grouped_frac + f->n_rest;
    number_widths(f, other);
    return 0;
}

/* PyUnicode_Format's (and bytes %'s) layout of a conversion's text, s
   (its first character a sign for a number's), len characters, its
   widest maxchar: unicode_format_arg_output */
static void
percent_layout(le_field_t *f, Py_ssize_t len, Py_UCS4 first, Py_UCS4 m)
{
    const le_fspec_t *s = &f->s;
    bool number = !(s->type == 's' || s->type == 'r' || s->type == 'a' ||
                    s->type == 'c');
    bool sign = number;
    Py_UCS4 fill = number && s->zero ? '0' : ' ';
    Py_ssize_t width = s->width, pad;
    if (!number && s->type != 'c' && s->precision >= 0 && len > s->precision)
        len = s->precision;
    if (sign) {
        if (first == '-' || first == '+') {
            f->sign = (char)first;
            f->start++;
            len--;
        }
        else if (s->sign)
            f->sign = s->sign;
        else
            sign = false;
    }
    if (width < len)
        width = len;
    if (sign && width > len)
        width--;
    if (s->alt && (s->type == 'x' || s->type == 'X' || s->type == 'o')) {
        f->prefix[0] = '0';
        f->prefix[1] = s->type;
        f->nprefix = 2;
        f->start += 2;
        width -= 2;
        if (width < 0)
            width = 0;
        len -= 2;
    }
    pad = width > len ? width - len : 0;
    if (s->ljust) {
        f->rpad = pad;
        f->rfill = ' ';
    }
    else if (fill == '0') {
        f->spad = pad;
        f->sfill = '0';
    }
    else {
        f->lpad = pad;
        f->lfill = ' ';
    }
    f->len = len;
    f->maxchar = m;
    f->total = f->lpad + (f->sign != 0) + f->nprefix + f->spad + len + f->rpad;
}

/* the text written for an ASCII string, as a % conversion's */
static void
ascii_text(le_field_t *f, const char *p, Py_ssize_t n)
{
    f->digits = p;
    f->is_text = true;
    f->src = NULL;
    f->start = 0;
    percent_layout(f, n, n > 0 ? (Py_UCS4)p[0] : 0, 127);
}

/* the widest character of s[start:start + len], s a ready str */
static Py_UCS4
max_char(PyObject *s, Py_ssize_t start, Py_ssize_t len)
{
    int kind;
    const void *data;
    Py_UCS4 m = 0, c;
    Py_ssize_t i;
    if (PyUnicode_IS_ASCII(s) || len == 0)
        return 127;
    kind = PyUnicode_KIND(s);
    data = PyUnicode_DATA(s);
    for (i = start; i < start + len; i++)
        if ((c = PyUnicode_READ(kind, data, i)) > m)
            m = c;
    return m;
}

/* a str's, a view's or bytes' characters, f->src[start:start + len] */
static void
text_layout(le_field_t *f)
{
    const le_fspec_t *s = &f->s;
    Py_ssize_t len = f->len, pad;
    bool bytes = PyBytes_Check(f->src);
    f->is_text = true;
    if (s->percent) {
        Py_ssize_t cut = len;
        if (s->precision >= 0 && cut > s->precision)
            cut = s->precision;
        percent_layout(f, len, 0,
                       bytes ? 127 : max_char(f->src, f->start, cut));
        return;
    }
    if (!s->plain && s->precision >= 0 && len > s->precision)
        len = s->precision;
    f->len = len;
    f->maxchar = max_char(f->src, f->start, len);
    pad = s->plain || s->width <= len ? 0 : s->width - len;
    if (pad > 0) {
        switch (s->align) {
            case '>':
                f->lpad = pad;
                break;
            case '^':
                f->lpad = pad / 2;
                break;
        }
        f->rpad = pad - f->lpad;
        f->lfill = f->rfill = s->fill;
        if (s->fill > f->maxchar)
            f->maxchar = s->fill;
    }
    f->total = f->lpad + len + f->rpad;
}

/* a number as str() writes it, as a conversion's text (%s, %r, or an
   empty spec): digits for an int, repr for a float */
static int
number_text(le_field_t *f, bool is_double, double x, bool is_word, long word,
            PyObject *obj)
{
    const char *d;
    Py_ssize_t n;
    bool neg;
    if (is_double) {
        if ((d = double_text(f, x, 'r', 0, Py_DTSF_ADD_DOT_0)) == NULL)
            return -1;
        n = (Py_ssize_t)strlen(d);
    }
    else {
        if (int_digits(f, is_word, word, obj, 10, false, &d, &n, &neg) < 0)
            return -1;
        if (neg && f->made == NULL) {
            /* word_digits left room for it */
            *(char *)--d = '-';
            n++;
        }
        else if (neg) {
            d = (const char *)PyUnicode_DATA(f->made);
            n++;
        }
    }
    f->s.precision = f->s.plain ? -1 : f->s.precision;
    if (f->s.plain) {
        f->s.percent = true;
        f->s.type = 's';
        f->s.width = -1;
    }
    ascii_text(f, d, n);
    return 0;
}

/* % of an int (as _PyUnicode_FormatLong gives it) or a double
   (formatfloat), then laid out */
static int
percent_number(le_field_t *f, bool is_double, double x, bool is_word,
               long word, PyObject *obj)
{
    const le_fspec_t *s = &f->s;
    const char *d;
    char *t;
    Py_ssize_t n, j, k = 0, zeros;
    bool neg;
    if (s->type == 'c') {
        if (!is_word && (word = PyLong_AsLong(obj)) == -1 && PyErr_Occurred())
            return -1;
        f->is_char = true;
        f->ch = (Py_UCS4)word;
        percent_layout(f, 1, 0, f->ch > 127 ? f->ch : 127);
        return 0;
    }
    if (is_double || !(s->type == 'd' || s->type == 'o' || s->type == 'x' ||
                       s->type == 'X')) {
        if (!is_double) {
            if (is_word)
                x = (double)word;
            else if ((x = PyLong_AsDouble(obj)) == -1.0 && PyErr_Occurred())
                return -1;
        }
        const char *t = double_text(f, x, s->type,
                                    s->precision < 0 ? 6 : (int)s->precision,
                                    s->alt ? Py_DTSF_ALT : 0);
        if (t == NULL)
            return -1;
        ascii_text(f, t, (Py_ssize_t)strlen(t));
        return 0;
    }
    if (int_digits(f, is_word, word, obj, base_of(s->type), s->type == 'X', &d,
                   &n, &neg) < 0)
        return -1;
    /* "-"? ("0x" | "0X" | "0o")? digits, at least 'precision' of them */
    zeros = s->precision > n ? s->precision - n : 0;
    t = f->heap = PyMem_Malloc(n + zeros + 4);
    if (t == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    if (neg)
        t[k++] = '-';
    if (s->alt && s->type != 'd') {
        t[k++] = '0';
        t[k++] = s->type;
    }
    for (j = 0; j < zeros; j++) t[k++] = '0';
    memcpy(t + k, d, n);
    k += n;
    ascii_text(f, t, k);
    return 0;
}

DEFINEFN int
le_field_measure(le_field_t *f, long a, long b, const long *w)
{
    int form = le_fspec_unpack(a, b, &f->s);
    const le_fspec_t *s = &f->s;
    bool is_double = false, is_word = false;
    double x = 0.0;
    long word = 0;
    PyObject *obj = NULL;
    f->lpad = f->spad = f->rpad = f->total = 0;
    f->lfill = f->sfill = f->rfill = ' ';
    f->maxchar = 0;
    f->sign = f->upper = 0;
    f->nprefix = 0;
    f->digits = NULL;
    f->n_int = f->n_frac = f->n_rest = f->min_width = 0;
    f->n_grouped = f->n_grouped_frac = 0;
    f->group_len = 0;
    f->dot = f->is_char = f->is_text = false;
    f->ch = 0;
    f->src = NULL;
    f->start = f->len = 0;
    f->heap = NULL;
    f->made = NULL;
    switch (form) {
        case LE_FV_STR:
            f->src = (PyObject *)w[0];
            if (PyUnicode_READY(f->src) < 0)
                return -1;
            f->len = PyUnicode_GET_LENGTH(f->src);
            text_layout(f);
            return 0;
        case LE_FV_VIEW:
            f->src = (PyObject *)w[0];
            f->start = w[1];
            f->len = w[2];
            text_layout(f);
            return 0;
        case LE_FV_BYTES:
            f->src = (PyObject *)w[0];
            f->len = PyBytes_GET_SIZE(f->src);
            text_layout(f);
            return 0;
        case LE_FV_WORD:
            is_word = true;
            word = w[0];
            break;
        case LE_FV_INT:
            obj = (PyObject *)w[0];
            break;
        case LE_FV_DOUBLE:
            is_double = true;
            memcpy(&x, &w[0], sizeof(x));
            break;
        case LE_FV_FLOAT:
            is_double = true;
            x = PyFloat_AS_DOUBLE((PyObject *)w[0]);
            break;
    }
    if (s->plain ||
        (s->percent && (s->type == 's' || s->type == 'r' || s->type == 'a')))
        return number_text(f, is_double, x, is_word, word, obj);
    if (s->percent)
        return percent_number(f, is_double, x, is_word, word, obj);
    if (!is_double && s->as_float) {
        is_double = true;
        if (is_word)
            x = (double)word;
        else if ((x = PyLong_AsDouble(obj)) == -1.0 && PyErr_Occurred())
            return -1;
    }
    if (is_double)
        return float_layout(f, x);
    return int_layout(f, is_word, word, obj);
}

DEFINEFN int
le_field_is_plain_text(const le_field_t *f)
{
    return f->is_text && f->src != NULL && f->start == 0 &&
           f->total == f->len &&
           f->len == (PyBytes_Check(f->src) ? PyBytes_GET_SIZE(f->src)
                                            : PyUnicode_GET_LENGTH(f->src));
}

static Py_ssize_t
fill_chars(int kind, void *data, Py_ssize_t pos, Py_UCS4 c, Py_ssize_t n)
{
    Py_ssize_t j;
    if (kind == PyUnicode_1BYTE_KIND)
        memset((char *)data + pos, (int)c, n);
    else
        for (j = 0; j < n; j++) PyUnicode_WRITE(kind, data, pos + j, c);
    return pos + n;
}

DEFINEFN void
le_field_write(const le_field_t *f, int kind, void *data, Py_ssize_t pos)
{
    Py_ssize_t j;
    pos = fill_chars(kind, data, pos, f->lfill, f->lpad);
    if (f->sign)
        PyUnicode_WRITE(kind, data, pos++, f->sign);
    for (j = 0; j < f->nprefix; j++)
        PyUnicode_WRITE(kind, data, pos++, f->prefix[j]);
    pos = fill_chars(kind, data, pos, f->sfill, f->spad);
    if (f->is_char)
        PyUnicode_WRITE(kind, data, pos++, f->ch);
    else if (f->is_text) {
        if (f->src == NULL) {
            for (j = 0; j < f->len; j++)
                PyUnicode_WRITE(kind, data, pos++,
                                (unsigned char)f->digits[f->start + j]);
        }
        else if (PyBytes_Check(f->src)) {
            const char *p = PyBytes_AS_STRING(f->src) + f->start;
            for (j = 0; j < f->len; j++)
                PyUnicode_WRITE(kind, data, pos++, (unsigned char)p[j]);
        }
        else {
            int from = PyUnicode_KIND(f->src);
            const void *src = PyUnicode_DATA(f->src);
            if (from == kind)
                memcpy((char *)data + pos * kind,
                       (const char *)src + f->start * from, f->len * kind);
            else
                for (j = 0; j < f->len; j++)
                    PyUnicode_WRITE(kind, data, pos + j,
                                    PyUnicode_READ(from, src, f->start + j));
            pos += f->len;
        }
    }
    else {
        const char *p = f->digits + f->n_int;
        if (f->n_int > 0)
            grouping(f->digits, f->n_int, f->min_width, f->group_len,
                     f->s.group, false, kind, data, pos, f->n_grouped);
        pos += f->n_grouped;
        if (f->dot) {
            PyUnicode_WRITE(kind, data, pos++, '.');
            p++;
        }
        if (f->n_frac > 0) {
            if (f->s.frac_group)
                grouping(p, f->n_frac, f->n_frac, 3, f->s.frac_group, true,
                         kind, data, pos, f->n_grouped_frac);
            else
                for (j = 0; j < f->n_frac; j++)
                    PyUnicode_WRITE(kind, data, pos + j, p[j]);
            pos += f->n_grouped_frac;
            p += f->n_frac;
        }
        for (j = 0; j < f->n_rest; j++)
            PyUnicode_WRITE(kind, data, pos++, (unsigned char)p[j]);
    }
    fill_chars(kind, data, pos, f->rfill, f->rpad);
}

DEFINEFN void
le_field_release(le_field_t *f)
{
    PyMem_Free(f->heap);
    f->heap = NULL;
    Py_CLEAR(f->made);
}

/* ---- rendering one value ---- */

/* the form a value is written as, and its kind: -1 for one the
   renderers don't take */
static int
form_of(PyObject *value, bool bytes, int *vk)
{
    PyTypeObject *tp = Py_TYPE(value);
    if (tp == &PyLong_Type || tp == &PyBool_Type) {
        *vk = LE_VK_INT;
        return LE_FV_INT;
    }
    if (tp == &PyFloat_Type) {
        *vk = LE_VK_FLOAT;
        return LE_FV_FLOAT;
    }
    if (tp == (bytes ? &PyBytes_Type : &PyUnicode_Type)) {
        *vk = LE_VK_STR;
        return bytes ? LE_FV_BYTES : LE_FV_STR;
    }
    return -1;
}

/* whether a % conversion or a spec writes a value as text (str()): a
   bool's is 'True' or 'False', CPython's */
static bool
as_text(const le_fspec_t *f)
{
    return f->plain || (f->percent &&
                        (f->type == 's' || f->type == 'r' || f->type == 'a'));
}

DEFINEFN bool
le_fspec_value_fits(PyObject *value, const le_fspec_t *f, int vk)
{
    Py_ssize_t size;
    if (vk != LE_VK_INT)
        return true;
    if (Py_TYPE(value) == &PyBool_Type)
        return !as_text(f);
    if (f->type == 'c') {
        int overflow;
        long x = PyLong_AsLongAndOverflow(value, &overflow);
        return !overflow && x >= 0 && x <= (f->bytes ? 255 : 0x10ffff);
    }
    size = le_long_size(value);
    if (size < 0)
        size = -size;
    return size <= le_fspec_digits_max(f);
}

DEFINEFN int
le_fspec_digits_max(const le_fspec_t *f)
{
    if (f->as_float ||
        (f->percent && !(f->type == 'd' || f->type == 'o' || f->type == 'x' ||
                         f->type == 'X' || as_text(f))))
        return LE_FIELD_FLOAT_DIGITS_MAX;
    return LE_FIELD_DIGITS_MAX;
}

DEFINEFN PyObject *
le_render(PyObject *value, const le_fspec_t *spec)
{
    int vk, form = form_of(value, spec->bytes, &vk);
    long a, b, w[1];
    le_field_t f;
    PyObject *r = NULL;
    if (form < 0 || !le_fspec_value_fits(value, spec, vk))
        return NULL;
    le_fspec_pack(spec, form, &a, &b);
    w[0] = (long)value;
    if (le_field_measure(&f, a, b, w) < 0)
        goto done;
    if (spec->bytes) {
        if ((r = PyBytes_FromStringAndSize(NULL, f.total)) != NULL)
            le_field_write(&f, PyUnicode_1BYTE_KIND, PyBytes_AS_STRING(r), 0);
    }
    else if ((r = PyUnicode_New(f.total, f.maxchar)) != NULL)
        le_field_write(&f, PyUnicode_KIND(r), PyUnicode_DATA(r), 0);
done:
    le_field_release(&f);
    return r;
}

/* a % field's conversion as text CPython reads, made from the spec */
static PyObject *
percent_text(const le_fspec_t *f)
{
    char t[64];
    int k = 0;
    t[k++] = '%';
    if (f->ljust)
        t[k++] = '-';
    if (f->sign)
        t[k++] = f->sign;
    if (f->alt)
        t[k++] = '#';
    if (f->zero)
        t[k++] = '0';
    if (f->width >= 0)
        k += sprintf(t + k, "%zd", f->width);
    if (f->precision >= 0)
        k += sprintf(t + k, ".%zd", f->precision);
    t[k++] = f->type;
    return f->bytes ? PyBytes_FromStringAndSize(t, k)
                    : PyUnicode_FromStringAndSize(t, k);
}

/* CPython's output for one value: format(value, spec), or the %
   conversion; NULL with an error where it raises */
static PyObject *
cpython_render(PyObject *value, PyObject *spec, const le_fspec_t *f)
{
    PyObject *t, *args, *r;
    if (!f->percent)
        return PyObject_Format(value, spec);
    if ((t = percent_text(f)) == NULL)
        return NULL;
    args = PyTuple_Pack(1, value);
    r = args == NULL ? NULL
        : f->bytes   ? PyNumber_Remainder(t, args)
                     : PyUnicode_Format(t, args);
    Py_XDECREF(args);
    Py_DECREF(t);
    return r;
}

/* the probe values for each kind, made at start-up */
static PyObject *probes[3], *char_probes;

DEFINEFN bool
le_fspec_probe(PyObject *spec, const le_fspec_t *f, int vk)
{
    PyObject *values =
        vk == LE_VK_INT && f->type == 'c' ? char_probes : probes[vk];
    Py_ssize_t i;
    bool same = true;
    if (values == NULL)
        return false;
    if (vk == LE_VK_STR && f->bytes)
        return true; /* bytes are copied, nothing laid out differs */
    for (i = 0; i < PyTuple_GET_SIZE(values) && same; i++) {
        PyObject *v = PyTuple_GET_ITEM(values, i), *mine, *theirs;
        if (!le_fspec_value_fits(v, f, vk))
            continue; /* not given to the renderer */
        mine = le_render(v, f);
        theirs = cpython_render(v, spec, f);
        same = mine != NULL && theirs != NULL &&
               PyObject_RichCompareBool(mine, theirs, Py_EQ) == 1;
        Py_XDECREF(mine);
        Py_XDECREF(theirs);
    }
    PyErr_Clear();
    return same;
}

/* ---- specs known at run time ---- */

DEFINEFN PyObject *
cimpl_format_dynamic(PyObject *value, PyObject *spec)
{
    le_fspec_t f;
    int vk;
    PyObject *r;
    if (PyUnicode_CheckExact(spec) && form_of(value, false, &vk) >= 0 &&
        le_fspec_parse(spec, vk, &f)) {
        r = le_render(value, &f);
        if (r != NULL || PyErr_Occurred())
            return r;
    }
    return PyObject_Format(value, spec);
}

DEFINEFN PyObject *
cimpl_format_dynamic_double(PyObject *spec, double x)
{
    PyObject *v = PyFloat_FromDouble(x), *r;
    if (v == NULL)
        return NULL;
    r = cimpl_format_dynamic(v, spec);
    Py_DECREF(v);
    return r;
}

/* ---- the test entry ---- */

DEFINEFN PyObject *
le_format_check(PyObject *self, PyObject *args)
{
    PyObject *value, *spec, *mine = NULL, *theirs, *r;
    int percent = 0, vk;
    le_fspec_t f;
    bool parsed = false;
    if (!PyArg_ParseTuple(args, "OO|p:_format_check", &value, &spec, &percent))
        return NULL;
    /* lejit._core may not be started */
    psy_format_init();
    if (percent) {
        le_pfield_t pf;
        Py_ssize_t end;
        bool bytes = PyBytes_Check(spec);
        PyObject *s = bytes
                          ? PyUnicode_FromEncodedObject(spec, "latin-1", NULL)
                          : (Py_INCREF(spec), spec);
        if (s == NULL)
            return NULL;
        if (PyUnicode_Check(s) && PyUnicode_READY(s) == 0 &&
            PyUnicode_GET_LENGTH(s) > 1 && PyUnicode_READ_CHAR(s, 0) == '%' &&
            le_pfield_parse(PyUnicode_KIND(s), PyUnicode_DATA(s), 1,
                            PyUnicode_GET_LENGTH(s), bytes, &pf, &end) &&
            end == PyUnicode_GET_LENGTH(s) && pf.key_start < 0 &&
            !pf.star_width && !pf.star_prec &&
            form_of(value, bytes, &vk) >= 0 && le_pfield_takes(&pf.spec, vk)) {
            f = pf.spec;
            parsed = true;
        }
        Py_DECREF(s);
    }
    else if (form_of(value, false, &vk) >= 0 && le_fspec_parse(spec, vk, &f))
        parsed = true;
    if (parsed) {
        mine = le_render(value, &f);
        if (mine == NULL && PyErr_Occurred())
            return NULL;
    }
    if (mine == NULL && !percent && value == Py_None &&
        PyUnicode_CheckExact(spec) && PyUnicode_GET_LENGTH(spec) == 0) {
        mine = PyUnicode_FromString("None");
        if (mine == NULL)
            return NULL;
    }
    if (percent) {
        PyObject *t = PyTuple_Pack(1, value);
        theirs = t == NULL ? NULL : PyNumber_Remainder(spec, t);
        Py_XDECREF(t);
    }
    else
        theirs = PyObject_Format(value, spec);
    if (theirs == NULL) {
        PyObject *type, *val, *tb;
        PyErr_Fetch(&type, &val, &tb);
        PyErr_NormalizeException(&type, &val, &tb);
        Py_XDECREF(type);
        Py_XDECREF(tb);
        if (val == NULL) {
            Py_XDECREF(mine);
            return NULL;
        }
        theirs = val;
    }
    if (mine == NULL) {
        mine = Py_None;
        Py_INCREF(mine);
    }
    r = PyTuple_Pack(2, mine, theirs);
    Py_DECREF(mine);
    Py_DECREF(theirs);
    return r;
}

/* ---- start-up ---- */

/* format(value, spec) gives 'want' */
static bool
formats_as(PyObject *value, const char *spec, const char *want)
{
    PyObject *s = PyUnicode_FromString(spec), *r;
    bool same = false;
    if (s == NULL)
        Py_FatalError("lejit: no str");
    r = PyObject_Format(value, s);
    if (r != NULL)
        same = PyUnicode_CompareWithASCIIString(r, want) == 0;
    Py_XDECREF(r);
    Py_DECREF(s);
    PyErr_Clear();
    return same;
}

INITIALIZATIONFN
void
psy_format_init(void)
{
    PyObject *negzero, *x, *a;
    if (empty_str != NULL)
        return;
    negzero = PyFloat_FromDouble(-0.0);
    x = PyFloat_FromDouble(1.5);
    a = PyUnicode_FromString("a");
    if (negzero == NULL || x == NULL || a == NULL)
        Py_FatalError("lejit: no float");
    has_z = formats_as(negzero, "z", "0.0");
    has_frac_group = formats_as(x, ".,f", "1.500,000");
    zero_keeps_align = formats_as(a, "03", "a00");
    Py_DECREF(negzero);
    Py_DECREF(x);
    Py_DECREF(a);
    empty_str = PyUnicode_New(0, 0);
    probes[LE_VK_INT] =
        Py_BuildValue("(iiiill)", 0, -1, 7, 1234567, LONG_MAX, LONG_MIN);
    probes[LE_VK_FLOAT] = Py_BuildValue(
        "(dddddddddd)", 0.0, -0.0, 1.5, 1e16, (double)NAN, (double)INFINITY,
        -(double)INFINITY, 123456.789, 1e-7, -2.5);
    probes[LE_VK_STR] = Py_BuildValue("(ssss)", "", "a", "hello world",
                                      "\xc3\xa9\xe2\x82\xac");
    char_probes = Py_BuildValue("(iiii)", 0, 65, 233, 0x10ffff);
    if (empty_str == NULL || probes[0] == NULL || probes[1] == NULL ||
        probes[2] == NULL || char_probes == NULL)
        Py_FatalError("lejit: no probe values");
}
