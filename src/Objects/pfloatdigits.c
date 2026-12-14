/*
 * The shortest decimal digits of a double that read back as it, and
 * repr() of a float written from them, in place of CPython's dtoa
 * (David Gay's), whose shortest mode works in big integers.
 *
 * The digits come from Schubfach, the algorithm of Raffaello Giulietti,
 * "The Schubfach way to render doubles" (2020), which his Java code for
 * Double.toString in the JDK uses; this is written from the paper, with
 * thanks to him. It gives the same digits as dtoa's mode 0: the shortest
 * decimal in the rounding interval of x (closed when x's significand is
 * even, as round-half-even reading has it), the one closest to x among
 * those, an even last digit on a tie. Three 128-bit products with a
 * power of ten from a table (pfloatdigits_table.h, made by
 * tools/float_digits/make_table.py) find it, with no loop. Java's
 * Double.toString wants two digits at least and so looks for one digit
 * fewer only from 100 and multiplies tiny subnormals by 10; repr wants the
 * shortest, so this looks from 10, and takes tiny subnormals as they are.
 *
 * tests/jit/cases/float_repr_digits.py and tools/float_digits/check.py
 * compare it with PyOS_double_to_string through lejit._core._float_repr_check.
 */
#include "pfloatdigits.h"
#include "../initialize.h"

#include "pfloatdigits_table.h"

typedef unsigned __int128 le_u128;

DEFINEVAR bool le_float_repr_short;

/* the double is c * 2**q: c below 2**53, q from Q_MIN */
#define Q_MIN (-1074)
#define C_MIN ((uint64_t)1 << 52)

/* floor(log10(2**e)), floor(log10(3/4 * 2**e)) and floor(log2(10**e)),
   exact over the range used (make_table.py checks them) */
static inline int
flog10pow2(int e)
{
    return (int)((int64_t)e * 661971961083 >> 41);
}
static inline int
flog10_three_quarters_pow2(int e)
{
    return (int)(((int64_t)e * 661971961083 - 274743187321) >> 41);
}
static inline int
flog2pow10(int e)
{
    return (int)((int64_t)e * 913124641741 >> 38);
}

/* g * cp / 2**127 rounded to odd: its floor, with the low bit set where
   it isn't whole. A fraction below 2**-63 counts as none: it comes from
   g being above 10**-k, not from the value (the paper's section 9). */
static inline uint64_t
round_to_odd(const uint64_t *g, uint64_t cp)
{
    le_u128 mid = (le_u128)g[0] * cp + (((le_u128)g[1] * cp) >> 64);
    uint64_t fraction = (uint64_t)mid & (((uint64_t)1 << 63) - 1);
    return (uint64_t)(mid >> 63) | (fraction != 0);
}

/* the shortest d with d * 10**(*exp10) in the rounding interval of
   c * 2**q (> 0), the closest to it of those; d may end in zeros */
static uint64_t
shortest(int q, uint64_t c, int *exp10)
{
    /* 1 where the interval is open: an odd significand */
    uint64_t open = c & 1;
    /* the double, its interval's ends: 4 times, in units of 2**q */
    uint64_t cb = c << 2, cbr = cb + 2, cbl;
    uint64_t vb, vbl, vbr, s, t, sp10, tp10;
    const uint64_t *g;
    int k, h;
    bool uin, win;
    if (c != C_MIN || q == Q_MIN) {
        cbl = cb - 2;
        k = flog10pow2(q);
    }
    else {
        /* the next double down is half as far as the next one up */
        cbl = cb - 1;
        k = flog10_three_quarters_pow2(q);
    }
    h = q + flog2pow10(-k) + 2;
    g = le_g_table[-k - LE_G_E_MIN];
    /* the three, times 10**-k, rounded to odd */
    vb = round_to_odd(g, cb << h);
    vbl = round_to_odd(g, cbl << h);
    vbr = round_to_odd(g, cbr << h);
    *exp10 = k;
    s = vb >> 2;
    if (s >= 10) {
        /* at most one multiple of 10 * 10**k is in the interval: if one
           is, it is the shortest */
        sp10 = s / 10 * 10;
        tp10 = sp10 + 10;
        uin = vbl + open <= sp10 << 2;
        win = (tp10 << 2) + open <= vbr;
        if (uin != win)
            return uin ? sp10 : tp10;
    }
    t = s + 1;
    uin = vbl + open <= s << 2;
    win = (t << 2) + open <= vbr;
    if (uin != win)
        return uin ? s : t;
    /* both are in: the closer, the even one on a tie */
    {
        int64_t cmp = (int64_t)(vb - ((s + t) << 1));
        return cmp < 0 || (cmp == 0 && (s & 1) == 0) ? s : t;
    }
}

static const char digit_pairs[201] =
    "0001020304050607080910111213141516171819202122232425262728293031323334353"
    "6"
    "3738394041424344454647484950515253545556575859606162636465666768697071727"
    "3"
    "7475767778798081828384858687888990919293949596979899";

/* d's trailing zeros dropped, each adding 1 to *exp10 */
static inline uint64_t
without_zeros(uint64_t d, int *exp10)
{
    while (d % 100000000 == 0) {
        d /= 100000000;
        *exp10 += 8;
    }
    if (d % 10000 == 0) {
        d /= 10000;
        *exp10 += 4;
    }
    if (d % 100 == 0) {
        d /= 100;
        *exp10 += 2;
    }
    if (d % 10 == 0) {
        d /= 10;
        *exp10 += 1;
    }
    return d;
}

/* The copies below are of fixed sizes, which the compiler makes a few
   moves, longer than needed: what they write past the end is written over
   or past the result, within LE_DOUBLE_REPR_MAX; what they read past the
   digits is within 'digits'. */
#define DIGITS_END 24

DEFINEFN int
le_double_repr(double x, char *buf)
{
    uint64_t bits, frac, d;
    unsigned biased;
    int q, exp10, n, decpt;
    char digits[DIGITS_END + 24], *first = digits + DIGITS_END, *p = buf;
    memcpy(&bits, &x, sizeof(bits));
    biased = (unsigned)(bits >> 52) & 0x7ff;
    frac = bits & (C_MIN - 1);
    if (biased == 0x7ff && frac != 0) {
        /* a NaN's sign isn't shown */
        memcpy(buf, "nan", 3);
        return 3;
    }
    if (bits >> 63)
        *p++ = '-';
    if (biased == 0x7ff) {
        memcpy(p, "inf", 3);
        return (int)(p + 3 - buf);
    }
    if (biased == 0) {
        if (frac == 0) {
            memcpy(p, "0.0", 3);
            return (int)(p + 3 - buf);
        }
        q = Q_MIN;
        d = frac;
    }
    else {
        q = (int)biased - 1075;
        d = frac | C_MIN;
    }
    /* a whole number below 2**53 is its own shortest digits */
    if (q < 0 && q > -53 && (d & (((uint64_t)1 << -q) - 1)) == 0) {
        d >>= -q;
        exp10 = 0;
    }
    else
        d = shortest(q, d, &exp10);
    d = without_zeros(d, &exp10);
    /* d's digits, right to left, ending at DIGITS_END */
    while (d >= 100) {
        uint64_t rest = d / 100;
        first -= 2;
        memcpy(first, digit_pairs + 2 * (d - rest * 100), 2);
        d = rest;
    }
    if (d >= 10) {
        first -= 2;
        memcpy(first, digit_pairs + 2 * d, 2);
    }
    else
        *--first = (char)('0' + d);
    n = (int)(digits + DIGITS_END - first);
    /* the decimal point's place: x is 0.<digits> * 10**decpt */
    decpt = n + exp10;
    if (decpt <= -4 || decpt > 16) {
        int e = decpt - 1;
        p[0] = first[0];
        p[1] = '.';
        memcpy(p + 2, first + 1, 16);
        /* no point after a single digit */
        p += n > 1 ? n + 1 : 1;
        *p++ = 'e';
        if (e < 0) {
            *p++ = '-';
            e = -e;
        }
        else
            *p++ = '+';
        if (e >= 100) {
            *p++ = (char)('0' + e / 100);
            e %= 100;
        }
        memcpy(p, digit_pairs + 2 * e, 2);
        p += 2;
    }
    else if (decpt <= 0) {
        memcpy(p, "0.000", 5);
        p += 2 - decpt;
        memcpy(p, first, 24);
        p += n;
    }
    else if (decpt < n) {
        memcpy(p, first, 16);
        p += decpt;
        *p++ = '.';
        memcpy(p, first + decpt, 16);
        p += n - decpt;
    }
    else {
        memcpy(p, first, 16);
        p += n;
        memset(p, '0', 16);
        p += decpt - n;
        memcpy(p, ".0", 2);
        p += 2;
    }
    return (int)(p - buf);
}

DEFINEFN PyObject *
le_double_repr_str(double x)
{
    char buf[LE_DOUBLE_REPR_MAX];
    int n = le_double_repr(x, buf);
    PyObject *r = PyUnicode_New(n, 127);
    if (r != NULL)
        memcpy(PyUnicode_1BYTE_DATA(r), buf, n);
    return r;
}

INITIALIZATIONFN void
psy_floatdigits_init(void)
{
    /* a legacy repr gives 17 digits */
    char *s = PyOS_double_to_string(0.1, 'r', 0, Py_DTSF_ADD_DOT_0, NULL);
    if (s == NULL) {
        PyErr_Clear();
        return;
    }
    le_float_repr_short = strcmp(s, "0.1") == 0;
    PyMem_Free(s);
}
