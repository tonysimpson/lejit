/*
 * Strings built from parts. A str or bytes made by +, BUILD_STRING, %,
 * str.format, join or str(int) is a virtual listing its parts, made only
 * when something needs the object: one pass sums the lengths and finds the
 * widest kind, one allocation, then the copies (cimpl_str_build). This is
 * Psyco's catstr, a virtual list of the strings to join, with an int's
 * decimal and a view as parts of their own. A str grown by s += x is
 * Psyco's bufstr: an over-allocated buffer the string is a prefix of.
 *
 * A part is a str (bytes), a view (punicodeobject.c), an int's decimal, or
 * a grown str's buffer and length. Each value is formatted at the operation
 * that formats it in CPython (PyObject_Str, __format__, repr()): only the
 * copy waits. A sum of at most PARTS_MAX lengths of strings that exist
 * can't pass PY_SSIZE_T_MAX, so the OverflowError CPython's builders test
 * for can't arise; a MemoryError comes where the string is made.
 *
 * Identity follows the C function CPython calls. PyUnicode_Concat and
 * PyUnicode_Append give one operand itself when the other is empty, so a
 * part given as an operand is marked 'whole': where it is the only part
 * that isn't empty it is the result. A virtual operand held elsewhere is
 * made first, so that it is the object returned; one only the stack holds
 * can't be told apart from a copy. Joins and formats of two parts or more
 * give a new string; an empty result is the shared '' or b''.
 */
#include "pstrbuild.h"
#include "punicodeobject.h"
#include "plongobject.h"
#include "plistobject.h"
#include "ptupleobject.h"
#include "pconvert.h"
#include "pmethodobject.h"
#include "../pycodegen.h"
#include "../psyfunc.h"
#include "../Python/pycheader.h"
#include "../initialize.h"

/* ---- parts at run time ---- */

/* A part is a tag word and its words: PART_STR the object; PART_VIEW the
   root, start and length; PART_INT the int; PART_WORD an int's value;
   PART_BUF a buffer (or str) and the length of the string in it;
   PART_CHAR a character's code point, below 256. */
enum {
    PART_STR,
    PART_VIEW,
    PART_INT,
    PART_WORD,
    PART_BUF,
    PART_DIGITS,
    PART_CHAR
};
#define PART_KIND 7
#define PART_WHOLE 8   /* the part may be the result itself */
#define PART_FORMAT 16 /* on the first: a format's result (unicode_result) */
#define PARTS_MAX 32

typedef struct {
    int tag, whole, format;
    PyObject *obj;
    Py_ssize_t start, len;
    long word;
    /* PART_DIGITS: len characters below 256, an int's digits or a
       character (word its code point) */
    const unsigned char *digits;
    PyObject *made; /* an int's str, made for its digits */
    char buf[24];
} part_t;

static PyObject *unicode_empty, *bytes_empty;

static void
parts_parse(long n, const long *w, part_t *p)
{
    long i;
    for (i = 0; i < n; i++, p++) {
        long tag = *w++;
        p->tag = (int)(tag & PART_KIND);
        p->whole = (tag & PART_WHOLE) != 0;
        p->format = (tag & PART_FORMAT) != 0;
        p->made = NULL;
        p->start = 0;
        switch (p->tag) {
            case PART_STR:
            case PART_INT:
                p->obj = (PyObject *)*w++;
                break;
            case PART_VIEW:
                p->obj = (PyObject *)*w++;
                p->start = *w++;
                p->len = *w++;
                break;
            case PART_WORD:
                p->word = *w++;
                break;
            case PART_BUF:
                p->obj = (PyObject *)*w++;
                p->len = *w++;
                break;
            case PART_CHAR:
                p->word = *w++;
                p->buf[0] = (char)p->word;
                p->digits = (const unsigned char *)p->buf;
                p->len = 1;
                p->tag = PART_DIGITS;
                break;
        }
    }
}

static void
parts_release(part_t *p, long n)
{
    long i;
    for (i = 0; i < n; i++) Py_XDECREF(p[i].made);
}

/* an int's part as its digits */
static int
int_digits(part_t *p)
{
    if (p->tag == PART_INT) {
        int overflow;
        long x = PyLong_AsLongAndOverflow(p->obj, &overflow);
        if (x == -1 && PyErr_Occurred())
            return -1;
        if (overflow) {
            /* below int_max_str_digits (PsycoUnicode_DecimalPart) */
            if ((p->made = PyObject_Str(p->obj)) == NULL)
                return -1;
            p->digits = PyUnicode_1BYTE_DATA(p->made);
            p->len = PyUnicode_GET_LENGTH(p->made);
            p->tag = PART_DIGITS;
            return 0;
        }
        p->word = x;
    }
    {
        unsigned long u = p->word < 0 ? 0UL - (unsigned long)p->word
                                      : (unsigned long)p->word;
        char *end = p->buf + sizeof(p->buf), *d = end;
        do *--d = (char)('0' + u % 10);
        while ((u /= 10) != 0);
        if (p->word < 0)
            *--d = '-';
        p->digits = (const unsigned char *)d;
        p->len = end - d;
        p->tag = PART_DIGITS;
    }
    return 0;
}

/* the widest character of s[start:start + len], s a ready str or buffer */
static Py_UCS4
range_maxchar(PyObject *s, Py_ssize_t start, Py_ssize_t len)
{
    int kind;
    const void *data;
    Py_UCS4 m = 0, c;
    Py_ssize_t i;
    if (PyUnicode_IS_ASCII(s) || len == 0)
        return 0;
    kind = PyUnicode_KIND(s);
    data = PyUnicode_DATA(s);
    for (i = start; i < start + len; i++)
        if ((c = PyUnicode_READ(kind, data, i)) > m)
            m = c;
    return m;
}

/* the widest character a str or buffer's kind holds */
static Py_UCS4
kind_max(PyObject *s)
{
    return PyUnicode_MAX_CHAR_VALUE(s);
}

/* the lengths of the n str parts, their sum in *total, the widest
   character in *maxchar (if not NULL), and the one part not empty in
   *sole where there is exactly one (else NULL). -1 on an error. */
static int
str_parts_load(part_t *p, long n, Py_ssize_t *total, Py_UCS4 *maxchar,
               part_t **sole)
{
    Py_ssize_t sz = 0;
    Py_UCS4 m = 0;
    long i, nonempty = 0;
    *sole = NULL;
    for (i = 0; i < n; i++) {
        part_t *q = &p[i];
        switch (q->tag) {
            case PART_INT:
            case PART_WORD:
                if (int_digits(q) < 0)
                    return -1;
                if (maxchar != NULL && m < 127)
                    m = 127;
                break;
            case PART_STR:
                if (PyUnicode_READY(q->obj) == -1)
                    return -1;
                q->len = PyUnicode_GET_LENGTH(q->obj);
                if (maxchar != NULL && q->len > 0 && kind_max(q->obj) > m)
                    m = kind_max(q->obj);
                break;
            case PART_DIGITS: /* a character */
                if (maxchar != NULL && (Py_UCS4)q->word > m)
                    m = (Py_UCS4)q->word;
                break;
            case PART_VIEW:
            case PART_BUF:
                if (maxchar != NULL) {
                    Py_UCS4 c = range_maxchar(q->obj, q->start, q->len);
                    if (c > m)
                        m = c;
                }
                break;
        }
        sz += q->len;
        if (q->len > 0) {
            nonempty++;
            *sole = q;
        }
    }
    if (nonempty != 1)
        *sole = NULL;
    *total = sz;
    if (maxchar != NULL)
        *maxchar = m;
    return 0;
}

/* n characters of src from start into 'res' from 'pos' */
static void
range_write(PyObject *res, Py_ssize_t pos, PyObject *src, Py_ssize_t start,
            Py_ssize_t n)
{
    int kind = PyUnicode_KIND(res), from = PyUnicode_KIND(src);
    void *data = PyUnicode_DATA(res);
    const char *s = (const char *)PyUnicode_DATA(src) + start * from;
    Py_ssize_t j;
    if (from == kind)
        memcpy((char *)data + pos * kind, s, n * kind);
    else
        for (j = 0; j < n; j++)
            PyUnicode_WRITE(kind, data, pos + j, PyUnicode_READ(from, s, j));
}

/* the characters of the parts into 'res' from 'pos' */
static void
str_parts_write(PyObject *res, Py_ssize_t pos, part_t *p, long n)
{
    int kind = PyUnicode_KIND(res);
    void *data = PyUnicode_DATA(res);
    long i;
    Py_ssize_t j;
    for (i = 0; i < n; i++) {
        part_t *q = &p[i];
        if (q->tag == PART_DIGITS) {
            for (j = 0; j < q->len; j++)
                PyUnicode_WRITE(kind, data, pos + j, q->digits[j]);
        }
        else if (q->len > 0)
            range_write(res, pos, q->obj, q->start, q->len);
        pos += q->len;
    }
}

/* _PyUnicode_JoinArray('', parts), or PyUnicode_Concat's chain of them
   where a part is whole: one PyUnicode_New, the copies. A format's result
   is _PyUnicodeWriter_Finish's: one character below 256 is the cached
   one. */
/* cimpl_str_build where every part is a str or an int that fits a word
   (the most often): 1 with the result or NULL on an error, 0 for the
   general way. Two whole strs are PyUnicode_Concat's. */
/* n bytes from src to dst, by overlapping words up to 16 bytes, where a
   memcpy call costs more than the copy */
static inline void
bytes_copy(char *dst, const char *src, Py_ssize_t n)
{
    uint64_t a, b;
    uint32_t c, d;
    if (n > 16)
        memcpy(dst, src, n);
    else if (n >= 8) {
        memcpy(&a, src, 8);
        memcpy(&b, src + n - 8, 8);
        memcpy(dst, &a, 8);
        memcpy(dst + n - 8, &b, 8);
    }
    else if (n >= 4) {
        memcpy(&c, src, 4);
        memcpy(&d, src + n - 4, 4);
        memcpy(dst, &c, 4);
        memcpy(dst + n - 4, &d, 4);
    }
    else if (n > 0) {
        char e = src[0], f = src[n >> 1], g = src[n - 1];
        dst[0] = e;
        dst[n >> 1] = f;
        dst[n - 1] = g;
    }
}

/* cimpl_str_build of two to four ASCII str parts, none empty (the most
   often: a str between two separators), which is a new str: 1 with it or
   NULL on an error, 0 for the other ways */
static int
str_build_ascii(long n, const long *w, PyObject **res)
{
    Py_ssize_t sz = 0, len;
    long i;
    PyObject *o, *r;
    char *data;
    if (n < 2 || n > 4)
        return 0;
    for (i = 0; i < n; i++) {
        if ((w[2 * i] & PART_KIND) != PART_STR)
            return 0;
        o = (PyObject *)w[2 * i + 1];
        if (!PyUnicode_IS_COMPACT_ASCII(o) ||
            (len = PyUnicode_GET_LENGTH(o)) == 0)
            return 0;
        sz += len;
    }
    if ((r = PyUnicode_New(sz, 127)) == NULL) {
        *res = NULL;
        return 1;
    }
    data = (char *)PyUnicode_1BYTE_DATA(r);
    for (i = 0; i < n; i++) {
        o = (PyObject *)w[2 * i + 1];
        len = PyUnicode_GET_LENGTH(o);
        bytes_copy(data, (const char *)PyUnicode_1BYTE_DATA(o), len);
        data += len;
    }
    *res = r;
    return 1;
}

static int
str_build_simple(long n, const long *w, PyObject **res)
{
    Py_ssize_t sz = 0, pos = 0, len, dl[PARTS_MAX];
    Py_UCS4 m = 0;
    long i, nonempty = 0, whole = 0;
    PyObject *o, *r, *sole = NULL;
    char digits[PARTS_MAX][24];
    const char *dp[PARTS_MAX];
    int kind;
    char *data;
    if (n == 2 && w[0] == (PART_STR | PART_WHOLE) &&
        w[2] == (PART_STR | PART_WHOLE)) {
        *res = PyUnicode_Concat((PyObject *)w[1], (PyObject *)w[3]);
        return 1;
    }
    for (i = 0; i < n; i++) {
        int tag = (int)(w[2 * i] & PART_KIND);
        if (tag == PART_INT || tag == PART_WORD) {
            long x = w[2 * i + 1];
            unsigned long u;
            char *end = digits[i] + sizeof(digits[i]), *d = end;
            if (tag == PART_INT) {
                int overflow;
                x = PyLong_AsLongAndOverflow((PyObject *)x, &overflow);
                if (overflow)
                    return 0;
                if (x == -1 && PyErr_Occurred())
                    return 1;
            }
            u = x < 0 ? 0UL - (unsigned long)x : (unsigned long)x;
            do *--d = (char)('0' + u % 10);
            while ((u /= 10) != 0);
            if (x < 0)
                *--d = '-';
            dp[i] = d;
            dl[i] = end - d;
            sz += dl[i];
            nonempty += 2; /* never the sole part */
            if (m < 127)
                m = 127;
            continue;
        }
        if (tag != PART_STR)
            return 0;
        o = (PyObject *)w[2 * i + 1];
        dp[i] = NULL;
        if (PyUnicode_READY(o) == -1)
            return 1;
        if ((len = PyUnicode_GET_LENGTH(o)) > 0) {
            sz += len;
            nonempty++;
            sole = o;
            whole = w[2 * i] & PART_WHOLE;
            if (PyUnicode_MAX_CHAR_VALUE(o) > m)
                m = PyUnicode_MAX_CHAR_VALUE(o);
        }
    }
    if (nonempty == 1 && whole) {
        Py_INCREF(sole);
        *res = sole;
        return 1;
    }
    if ((r = PyUnicode_New(sz, m)) == NULL)
        return 1;
    kind = PyUnicode_KIND(r);
    data = (char *)PyUnicode_DATA(r);
    for (i = 0; i < n && pos < sz; i++) {
        int from;
        Py_ssize_t j;
        if (dp[i] != NULL) {
            for (j = 0; j < dl[i]; j++)
                PyUnicode_WRITE(kind, data, pos + j, dp[i][j]);
            pos += dl[i];
            continue;
        }
        o = (PyObject *)w[2 * i + 1];
        len = PyUnicode_GET_LENGTH(o);
        from = PyUnicode_KIND(o);
        if (from == kind)
            memcpy(data + pos * kind, PyUnicode_DATA(o), len * kind);
        else {
            const void *src = PyUnicode_DATA(o);
            for (j = 0; j < len; j++)
                PyUnicode_WRITE(kind, data, pos + j,
                                PyUnicode_READ(from, src, j));
        }
        pos += len;
    }
    if (n > 0 && (w[0] & PART_FORMAT) && sz == 1 && m < 256)
        Py_SETREF(r, PyUnicode_FromOrdinal(PyUnicode_READ_CHAR(r, 0)));
    *res = r;
    return 1;
}

/* the result where 'sole' is the one part not empty and may be it: the
   str itself, or a character's cached str (what the character is made
   as); NULL otherwise */
static PyObject *
sole_result(part_t *sole)
{
    PyObject *r = NULL;
    if (sole != NULL && sole->whole) {
        if (sole->tag == PART_STR) {
            r = sole->obj;
            Py_INCREF(r);
        }
        else if (sole->tag == PART_DIGITS)
            r = PyUnicode_FromOrdinal((int)sole->word);
    }
    return r;
}

static PyObject *
cimpl_str_build(long n, const long *w)
{
    part_t p[PARTS_MAX], *sole;
    Py_ssize_t sz;
    Py_UCS4 maxchar;
    PyObject *res = NULL;
    if (str_build_ascii(n, w, &res) || str_build_simple(n, w, &res))
        return res;
    parts_parse(n, w, p);
    if (str_parts_load(p, n, &sz, &maxchar, &sole) < 0)
        goto done;
    if ((res = sole_result(sole)) != NULL)
        goto done;
    res = PyUnicode_New(sz, maxchar);
    if (res != NULL && sz > 0)
        str_parts_write(res, 0, p, n);
    if (res != NULL && n > 0 && p[0].format && sz == 1 && maxchar < 256) {
        PyObject *c = PyUnicode_FromOrdinal(PyUnicode_READ_CHAR(res, 0));
        Py_SETREF(res, c);
    }
done:
    parts_release(p, n);
    return res;
}

static Py_ssize_t
cimpl_str_parts_len(long n, const long *w)
{
    part_t p[PARTS_MAX], *sole;
    Py_ssize_t sz;
    int r;
    parts_parse(n, w, p);
    r = str_parts_load(p, n, &sz, NULL, &sole);
    parts_release(p, n);
    return r < 0 ? -1 : sz;
}

/* whether the first 'count' characters of the parts are those of
   t[0:count] */
static int
str_parts_match(part_t *p, long n, PyObject *t, Py_ssize_t count)
{
    int tkind = PyUnicode_KIND(t);
    const char *tdata = (const char *)PyUnicode_DATA(t);
    Py_ssize_t pos = 0, j, len;
    long i;
    for (i = 0; i < n && pos < count; i++) {
        part_t *q = &p[i];
        len = q->len < count - pos ? q->len : count - pos;
        if (q->tag == PART_DIGITS) {
            for (j = 0; j < len; j++)
                if (PyUnicode_READ(tkind, tdata, pos + j) !=
                    (Py_UCS4)q->digits[j])
                    return 0;
        }
        else if (len > 0) {
            int kind = PyUnicode_KIND(q->obj);
            const char *src =
                (const char *)PyUnicode_DATA(q->obj) + q->start * kind;
            if (kind == tkind) {
                if (memcmp(src, tdata + pos * kind, len * kind) != 0)
                    return 0;
            }
            else
                for (j = 0; j < len; j++)
                    if (PyUnicode_READ(kind, src, j) !=
                        PyUnicode_READ(tkind, tdata, pos + j))
                        return 0;
        }
        pos += len;
    }
    return 1;
}

/* the parts' string == t, a str; 1 if equal, -1 on an error */
static int
cimpl_str_parts_eq(long n, const long *w, PyObject *t)
{
    part_t p[PARTS_MAX], *sole;
    Py_ssize_t sz;
    int r = -1;
    parts_parse(n, w, p);
    if (PyUnicode_READY(t) == 0 && str_parts_load(p, n, &sz, NULL, &sole) == 0)
        r = sz == PyUnicode_GET_LENGTH(t) && str_parts_match(p, n, t, sz);
    parts_release(p, n);
    return r;
}

/* the parts' string starts with t, a str */
static int
cimpl_str_parts_startswith(long n, const long *w, PyObject *t)
{
    part_t p[PARTS_MAX], *sole;
    Py_ssize_t sz;
    int r = -1;
    parts_parse(n, w, p);
    if (str_parts_load(p, n, &sz, NULL, &sole) == 0)
        r = PyUnicode_GET_LENGTH(t) <= sz &&
            str_parts_match(p, n, t, PyUnicode_GET_LENGTH(t));
    parts_release(p, n);
    return r;
}

/* _PyBytes_Join(b'', parts), bytes_concat's chain, or bytes % values,
   whose one byte is the cached one (_PyBytesWriter_Finish) */
static PyObject *
cimpl_bytes_build(long n, const long *w)
{
    part_t p[PARTS_MAX], *sole = NULL;
    Py_ssize_t sz = 0;
    PyObject *res = NULL;
    long i, nonempty = 0;
    char *d;
    parts_parse(n, w, p);
    for (i = 0; i < n; i++) {
        if (p[i].tag == PART_STR)
            p[i].len = PyBytes_GET_SIZE(p[i].obj);
        else if (int_digits(&p[i]) < 0)
            goto done;
        sz += p[i].len;
        if (p[i].len > 0) {
            nonempty++;
            sole = &p[i];
        }
    }
    if (nonempty == 1 && sole->tag == PART_STR && sole->whole) {
        res = sole->obj;
        Py_INCREF(res);
        goto done;
    }
    if (n > 0 && p[0].format && sz == 1) {
        for (i = 0; p[i].len == 0; i++);
        res = PyBytes_FromStringAndSize(p[i].tag == PART_STR
                                            ? PyBytes_AS_STRING(p[i].obj)
                                            : (const char *)p[i].digits,
                                        1);
        goto done;
    }
    res = PyBytes_FromStringAndSize(NULL, sz);
    if (res == NULL || sz == 0)
        goto done;
    d = PyBytes_AS_STRING(res);
    for (i = 0; i < n; i++) {
        memcpy(d,
               p[i].tag == PART_STR ? PyBytes_AS_STRING(p[i].obj)
                                    : (const char *)p[i].digits,
               p[i].len);
        d += p[i].len;
    }
done:
    parts_release(p, n);
    return res;
}

static Py_ssize_t
cimpl_bytes_parts_len(long n, const long *w)
{
    part_t p[PARTS_MAX];
    Py_ssize_t sz = 0;
    long i;
    parts_parse(n, w, p);
    for (i = 0; i < n; i++) {
        if (p[i].tag == PART_STR)
            p[i].len = PyBytes_GET_SIZE(p[i].obj);
        else if (int_digits(&p[i]) < 0) {
            sz = -1;
            break;
        }
        sz += p[i].len;
    }
    parts_release(p, n);
    return sz;
}

/* ---- the buffer a str grows in ---- */

/* A buffer is a compact str of its capacity in length whose type is
   StrBuf_Type, so that nothing takes it for a str, with the count of
   characters written kept in its hash. A grown str's virtual holds the
   buffer and its own length, the count it had when made: buffers are
   shared, as one str may be grown twice, and only the one whose length is
   the count writes on in place. Made, it becomes a str in place where it
   is the whole of its buffer. Kinds are canonical: a buffer is as wide as
   its widest character needs, and one more character wider is copied to a
   new buffer, as PyUnicode_Append copies. */
static void
strbuf_dealloc(PyObject *op)
{
    PyObject_Free(op);
}

static PyTypeObject StrBuf_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit.str_buffer",
    .tp_dealloc = strbuf_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

#define BUF_USED(op) (((PyASCIIObject *)(op))->hash)
#define STR_LENGTH(op) (((PyASCIIObject *)(op))->length)

/* The second result of cimpl_strbuf_append, which the code loads right
   after the call (STRBUF_OUT_len is mutable, so it is never folded or
   kept). */
struct strbuf_out {
    Py_ssize_t len;
};
static struct strbuf_out strbuf_out;
#define STRBUF_OUT_len \
    FMUT(NONNEG_FIELD(struct strbuf_out, len, NO_PREV_FIELD))

/* the first len characters of s, a new str */
static PyObject *
str_prefix(PyObject *s, Py_ssize_t len)
{
    PyObject *r = PyUnicode_New(len, range_maxchar(s, 0, len));
    part_t q;
    if (r == NULL || len == 0)
        return r;
    q.tag = PART_BUF;
    q.obj = s;
    q.start = 0;
    q.len = len;
    str_parts_write(r, 0, &q, 1);
    return r;
}

/* the capacity of a buffer made for 'need' characters: doubled, so that a
   string built by n appends is copied about twice in all */
static Py_ssize_t
strbuf_room(Py_ssize_t need)
{
    return need < 16 ? 32 : need < PY_SSIZE_T_MAX / 8 ? 2 * need : need;
}

/* a new buffer of the first alen characters of a (a str or a buffer)
   followed by n of src from start: a new reference, its length in
   strbuf_out, or NULL with an error set */
static PyObject *
strbuf_grown(PyObject *a, Py_ssize_t alen, PyObject *src, Py_ssize_t start,
             Py_ssize_t n, Py_UCS4 m)
{
    Py_ssize_t need = alen + n, cap = strbuf_room(need);
    Py_UCS4 ma = range_maxchar(a, 0, alen);
    PyObject *res;
    if (ma > m)
        m = ma;
    res = PyUnicode_New(cap, m);
    if (res == NULL && cap > need) {
        /* no room to spare: the string alone */
        PyErr_Clear();
        res = PyUnicode_New(need, m);
    }
    if (res == NULL)
        return NULL;
    if (alen > 0)
        range_write(res, 0, a, 0, alen);
    range_write(res, alen, src, start, n);
    ((PyObject *)res)->ob_type = &StrBuf_Type;
    BUF_USED(res) = need;
    strbuf_out.len = need;
    return res;
}

/* a (a buffer or a str, or NULL for none) of which the str is the first
   alen characters, with the parts appended, as PyUnicode_Append: a new
   reference, and the new length in strbuf_out. 'steal': the reference to
   'a' is the call's, and 'a' may be resized in place where nothing else
   holds it, as unicode_resize does. */
static PyObject *
cimpl_strbuf_append(PyObject *a, Py_ssize_t alen, long n, const long *w,
                    long steal)
{
    part_t p[PARTS_MAX], *sole;
    Py_ssize_t sz, need, cap;
    Py_UCS4 maxchar, m;
    PyObject *res = NULL;
    parts_parse(n, w, p);
    if (str_parts_load(p, n, &sz, &maxchar, &sole) < 0)
        goto done;
    if (sz == 0) {
        res = a != NULL ? a : unicode_empty;
        Py_INCREF(res);
        strbuf_out.len = alen;
        goto done;
    }
    if (alen == 0 && (res = sole_result(sole)) != NULL) {
        strbuf_out.len = sz;
        goto done;
    }
    need = alen + sz;
    if (a != NULL && Py_TYPE(a) == &StrBuf_Type && BUF_USED(a) == alen &&
        need <= STR_LENGTH(a) && maxchar <= kind_max(a)) {
        res = a;
        Py_INCREF(res);
    }
    else {
        m = a != NULL ? range_maxchar(a, 0, alen) : 0;
        if (maxchar > m)
            m = maxchar;
        cap = strbuf_room(need);
        if (steal && a != NULL && PyUnicode_CheckExact(a) &&
            STR_LENGTH(a) == alen && Py_REFCNT(a) == 1 && kind_max(a) >= m) {
            /* PyUnicode_Resize takes this reference, given or not */
            res = a;
            a = NULL;
            if (PyUnicode_Resize(&res, cap) < 0) {
                Py_DECREF(res);
                res = NULL;
                goto done;
            }
        }
        else {
            res = PyUnicode_New(cap, m);
            if (res == NULL && cap > need) {
                /* no room to spare: the string alone */
                PyErr_Clear();
                res = PyUnicode_New(need, m);
            }
            if (res == NULL)
                goto done;
            if (a != NULL && alen > 0) {
                part_t q;
                q.tag = PART_BUF;
                q.obj = a;
                q.start = 0;
                q.len = alen;
                str_parts_write(res, 0, &q, 1);
            }
        }
        ((PyObject *)res)->ob_type = &StrBuf_Type;
    }
    str_parts_write(res, alen, p, n);
    BUF_USED(res) = need;
    strbuf_out.len = need;
done:
    if (steal)
        Py_XDECREF(a);
    parts_release(p, n);
    return res;
}

/* STRBUF_WHOLE: src is a str that is the part itself, which an empty
   string gives as the sum (PyUnicode_Append); STRBUF_STR: a str copied
   whole, a new string's part */
#define STRBUF_WHOLE (-1)
#define STRBUF_STR (-2)

/* buf (a buffer or a str) of which the str is the first len characters,
   with n characters of src from start appended (n STRBUF_WHOLE or
   STRBUF_STR: all of src, a str), src a str or a buffer: a new reference,
   the new length in strbuf_out. Written in place where buf is a buffer
   whose count is len with the room, and src's characters fit its kind;
   else cimpl_strbuf_append's way. */
static PyObject *
cimpl_strbuf_add(PyObject *buf, Py_ssize_t len, PyObject *src,
                 Py_ssize_t start, Py_ssize_t n)
{
    long w[4];
    int k = 0;
    Py_ssize_t count;
    if (!PyUnicode_IS_COMPACT(src))
        goto general; /* not ready yet, before 3.12 */
    count = n < 0 ? STR_LENGTH(src) : n;
    if (Py_TYPE(buf) == &StrBuf_Type && BUF_USED(buf) == len &&
        count <= STR_LENGTH(buf) - len) {
        int kind = PyUnicode_KIND(buf), from = PyUnicode_KIND(src);
        char *to = (char *)PyUnicode_DATA(buf) + len * kind;
        const char *data = (const char *)PyUnicode_DATA(src) + start * from;
        Py_ssize_t j;
        if (from == kind) {
            if (PyUnicode_IS_ASCII(buf) && !PyUnicode_IS_ASCII(src))
                goto general;
            memcpy(to, data, count * kind);
        }
        else if (from > kind)
            goto general;
        else if (kind == PyUnicode_2BYTE_KIND)
            for (j = 0; j < count; j++)
                ((Py_UCS2 *)to)[j] = ((const Py_UCS1 *)data)[j];
        else if (from == PyUnicode_1BYTE_KIND)
            for (j = 0; j < count; j++)
                ((Py_UCS4 *)to)[j] = ((const Py_UCS1 *)data)[j];
        else
            for (j = 0; j < count; j++)
                ((Py_UCS4 *)to)[j] = ((const Py_UCS2 *)data)[j];
        BUF_USED(buf) = len + count;
        strbuf_out.len = len + count;
        Py_INCREF(buf);
        return buf;
    }
    /* a new buffer, unless the characters may fit this one */
    if (PyUnicode_IS_COMPACT(buf) &&
        (Py_TYPE(buf) != &StrBuf_Type || BUF_USED(buf) != len ||
         count > STR_LENGTH(buf) - len)) {
        if (count == 0) {
            Py_INCREF(buf);
            strbuf_out.len = len;
            return buf;
        }
        if (len == 0 && n == STRBUF_WHOLE) {
            Py_INCREF(src);
            strbuf_out.len = count;
            return src;
        }
        return strbuf_grown(
            buf, len, src, start < 0 ? 0 : start, count,
            n < 0 ? kind_max(src) : range_maxchar(src, start, count));
    }
general:
    if (n < 0) {
        w[k++] = PART_STR | (n == STRBUF_WHOLE ? PART_WHOLE : 0);
        w[k++] = (long)src;
    }
    else {
        w[k++] = PART_VIEW;
        w[k++] = (long)src;
        w[k++] = start;
        w[k++] = n;
    }
    return cimpl_strbuf_append(buf, len, 1, w, 0);
}

/* cimpl_strbuf_add's result and length, as the inline append's miss path
   takes them (x64/ipyencoding.h:inline_strbuf_t) */
typedef struct {
    PyObject *obj;
    Py_ssize_t len;
} strbuf_pair_t;

static strbuf_pair_t
cimpl_strbuf_add_pair(PyObject *buf, Py_ssize_t len, PyObject *src,
                      Py_ssize_t start, Py_ssize_t n)
{
    strbuf_pair_t r;
    r.obj = cimpl_strbuf_add(buf, len, src, start, n);
    r.len = strbuf_out.len;
    return r;
}
static code_t *strbuf_add_glue;

/* the str of the first len characters of a (a buffer or a str), a new
   reference. A buffer whose count is len becomes that str in place, its
   room given back where nothing else holds it. 'steal' as above. */
static PyObject *
cimpl_strbuf_finish(PyObject *a, Py_ssize_t len, long steal)
{
    PyObject *r;
    if (Py_TYPE(a) == &StrBuf_Type && BUF_USED(a) == len) {
        bool alone = steal && Py_REFCNT(a) == 1;
        /* in place, but for a buffer of 4-byte characters made smaller
           while shared where a str keeps a wchar_t form: it may share
           their memory, and only PyUnicode_Resize keeps its length */
        if (len == STR_LENGTH(a) || alone || !LE_HAS_STR_WSTR ||
            PyUnicode_KIND(a) != PyUnicode_4BYTE_KIND) {
            ((PyObject *)a)->ob_type = &PyUnicode_Type;
            BUF_USED(a) = -1;
            if (!steal)
                Py_INCREF(a);
            if (len != STR_LENGTH(a)) {
                if (alone) {
                    if (PyUnicode_Resize(&a, len) < 0) {
                        Py_DECREF(a);
                        return NULL;
                    }
                }
                else {
                    STR_LENGTH(a) = len;
                    PyUnicode_WRITE(PyUnicode_KIND(a), PyUnicode_DATA(a), len,
                                    0);
                }
            }
            return a;
        }
    }
    if (Py_TYPE(a) == &PyUnicode_Type && STR_LENGTH(a) == len) {
        if (!steal)
            Py_INCREF(a);
        return a;
    }
    r = str_prefix(a, len);
    if (steal)
        Py_DECREF(a);
    return r;
}

/* ---- the virtuals ---- */

/* An exact str or bytes as its parts: [iPARTS_WHOLE] a constant, bit k
   set where part k is whole, and the parts from [iPARTS_FIRST], each a
   str (bytes), a view or a decimal, a grown str, or a constant. The
   length, at the type's own index, is set once asked for. */
#define iPARTS_WHOLE FIELDS_TOTAL(UNICODE_state)
#define PARTS_FORMAT (1L << 62) /* in [iPARTS_WHOLE]: a format's result */
#define iPARTS_FIRST (iPARTS_WHOLE + 1)
#define iPARTS_LENGTH iUNICODE_LENGTH /* iFIX_SIZE too */

/* An int's str not made yet: FORMAT_VALUE or str() of an exact int,
   forced by PyObject_Str; as a part, its digits are written. Made only
   for an int that can't reach int_max_str_digits' error (at most
   DEC_DIGITS_MAX digits of PyLong_SHIFT bits, below the threshold CPython
   tests first), so writing it later fails only where an allocation
   would. */
#define iDEC_INT FIELDS_TOTAL(UNICODE_state)
#define DEC_TOTAL (iDEC_INT + 1)
#define DEC_DIGITS_MAX 70

/* A str grown by s += x: [iBUF_OBJ] the buffer (or a str, where the sum
   was one operand) and the length. */
#define iBUF_OBJ FIELDS_TOTAL(UNICODE_state)
#define BUF_TOTAL (iBUF_OBJ + 1)

static source_virtual_t psyco_computed_strparts;
static source_virtual_t psyco_computed_bytesparts;
static source_virtual_t psyco_computed_decimal, psyco_shared_decimal;
static source_virtual_t psyco_computed_strbuf, psyco_shared_strbuf;

static bool
is_strparts(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_strparts);
}

static bool
is_bytesparts(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_bytesparts);
}

static bool
is_decimal(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_decimal);
}

/* a grown str, or one a callee shares with the frame that grew it */
static bool
is_strbuf(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_strbuf) ||
           v->source == VirtualTime_New(&psyco_shared_strbuf);
}

DEFINEFN
bool
PsycoUnicode_IsGrown(vinfo_t *v)
{
    return is_strbuf(v);
}

static bool
is_view(vinfo_t *v)
{
    vinfo_t *root, *start, *len;
    long map;
    return PsycoUnicode_KeyParts(v, &root, &start, &len, &map) && map == -1;
}

static int
parts_count(vinfo_t *v)
{
    return v->array->count - iPARTS_FIRST;
}

static long
parts_whole(vinfo_t *v)
{
    return CompileTime_Get(v->array->items[iPARTS_WHOLE]->source)->value;
}

/* the words one part 'p' is passed as, appended to a */
static void
part_words(vinfo_t *p, bool whole, long format, vinfo_array_t **a, int *nw)
{
    vinfo_t *w[4];
    long tag;
    int k = 0, i;
    vinfo_t *root, *start, *len;
    long map;
    if (PsycoUnicode_KeyParts(p, &root, &start, &len, &map)) {
        extra_assert(map == -1);
        tag = PART_VIEW;
        w[k++] = root;
        w[k++] = start;
        w[k++] = len;
    }
    else if (is_decimal(p)) {
        vinfo_t *x = p->array->items[iDEC_INT];
        if (PsycoLong_IsVirtual(x)) {
            tag = PART_WORD;
            w[k++] = x->array->items[iLONG_VALUE];
        }
        else {
            tag = PART_INT;
            w[k++] = x;
        }
    }
    else if (PsycoUnicode_IsChar(p)) {
        tag = PART_CHAR | (whole ? PART_WHOLE : 0);
        w[k++] = PsycoUnicode_SmallCharCode(p);
    }
    else if (is_strbuf(p)) {
        tag = PART_BUF;
        w[k++] = p->array->items[iBUF_OBJ];
        w[k++] = p->array->items[iUNICODE_LENGTH];
    }
    else {
        tag = PART_STR | (whole ? PART_WHOLE : 0);
        w[k++] = p;
    }
    if ((*a)->count < *nw + k + 1)
        *a = array_grow1(*a, *nw + k + 1 + 8);
    (*a)->items[(*nw)++] = vinfo_new(CompileTime_New(tag | format));
    for (i = 0; i < k; i++) {
        vinfo_incref(w[i]);
        (*a)->items[(*nw)++] = w[i];
    }
}

/* the words of v (a parts virtual, a single part or a str), a new array of
   exactly them, and the count of parts in *n */
static vinfo_array_t *
words_of(vinfo_t *v, long *n)
{
    vinfo_array_t *a = array_new(8), *r;
    int nw = 0, i;
    if (is_strparts(v) || is_bytesparts(v)) {
        long whole = parts_whole(v);
        *n = parts_count(v);
        for (i = 0; i < *n; i++)
            part_words(v->array->items[iPARTS_FIRST + i], (whole >> i) & 1,
                       i == 0 && (whole & PARTS_FORMAT) ? PART_FORMAT : 0, &a,
                       &nw);
    }
    else {
        *n = 1;
        part_words(v, false, 0, &a, &nw);
    }
    r = array_new(nw);
    for (i = 0; i < nw; i++) r->items[i] = a->items[i];
    array_release(a);
    return r;
}

/* a call of fn(n, words of v, extra...) */
static vinfo_t *
parts_call(PsycoObject *po, void *fn, int flags, vinfo_t *v, vinfo_t *extra)
{
    long n;
    vinfo_array_t *a = words_of(v, &n);
    vinfo_t *r;
    /* the words go as one array: a collection inside the call can walk
       the frame, so it takes no stack arguments (x64/iencoding.c) */
    if (extra != NULL)
        r = psyco_generic_call(po, fn, flags | CfNoPython | CfNoBlock, "liv",
                               n, a, extra);
    else
        r = psyco_generic_call(po, fn, flags | CfNoPython | CfNoBlock, "li", n,
                               a);
    array_delete(a, po);
    return r;
}

static bool
compute_parts(PsycoObject *po, vinfo_t *v)
{
    bool str = is_strparts(v);
    long whole = parts_whole(v);
    vinfo_t *a, *b, *r;
    if (str && parts_count(v) == 2 && whole == 3 &&
        !is_virtualtime((a = v->array->items[iPARTS_FIRST])->source) &&
        !is_virtualtime((b = v->array->items[iPARTS_FIRST + 1])->source))
        r = psyco_generic_call(po, PyUnicode_Concat,
                               CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                               "vv", a, b);
    else
        r = parts_call(
            po, str ? (void *)cimpl_str_build : (void *)cimpl_bytes_build,
            CfCommonNewRefPyObject, v, NULL);
    if (r == NULL)
        return false;
    /* the length stays, if known: it is the real string's */
    vinfo_array_shrink(po, v, iPARTS_WHOLE);
    vinfo_move(po, v, r);
    return true;
}

static PyObject *
direct_compute_parts(vinfo_t *v, char *data)
{
    long w[2 * PARTS_MAX], whole;
    PyObject *objs[PARTS_MAX], *r = NULL;
    int n = parts_count(v), i, k;
    whole = CompileTime_Get(vinfo_getitem(v, iPARTS_WHOLE)->source)->value;
    for (i = 0; i < n; i++) {
        objs[i] = direct_xobj_vinfo(vinfo_getitem(v, iPARTS_FIRST + i), data);
        if (objs[i] == NULL)
            goto done;
        w[2 * i] = PART_STR | (((whole >> i) & 1) ? PART_WHOLE : 0) |
                   (i == 0 && (whole & PARTS_FORMAT) ? PART_FORMAT : 0);
        w[2 * i + 1] = (long)objs[i];
    }
    r = is_strparts(v) ? cimpl_str_build(n, w) : cimpl_bytes_build(n, w);
done:
    for (k = 0; k < i; k++) Py_DECREF(objs[k]);
    return r;
}

static bool
compute_decimal(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *r = psyco_generic_call(po, PyObject_Str, CfCommonNewRefPyObject,
                                    "v", v->array->items[iDEC_INT]);
    if (r == NULL)
        return false;
    vinfo_array_shrink(po, v, iDEC_INT);
    vinfo_move(po, v, r);
    return true;
}

static PyObject *
direct_compute_decimal(vinfo_t *v, char *data)
{
    PyObject *n = direct_xobj_vinfo(vinfo_getitem(v, iDEC_INT), data), *r;
    if (n == NULL)
        return NULL;
    r = PyObject_Str(n);
    Py_DECREF(n);
    return r;
}

static bool
compute_strbuf(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *buf = v->array->items[iBUF_OBJ], *r;
    long steal = buf->refcount == 1 && has_rtref(buf->source);
    if (steal)
        buf->source = remove_rtref(buf->source);
    r = psyco_generic_call(po, cimpl_strbuf_finish,
                           CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                           "vvl", buf, v->array->items[iUNICODE_LENGTH],
                           steal);
    if (r == NULL)
        return false;
    vinfo_array_shrink(po, v, iBUF_OBJ);
    vinfo_move(po, v, r);
    return true;
}

static PyObject *
direct_compute_strbuf(vinfo_t *v, char *data)
{
    PyObject *buf = direct_xobj_vinfo(vinfo_getitem(v, iBUF_OBJ), data);
    Py_ssize_t len =
        direct_read_vinfo(vinfo_getitem(v, iUNICODE_LENGTH), data);
    if (buf == NULL)
        return NULL;
    /* this reference only: the code's stays */
    return cimpl_strbuf_finish(buf, len, 1);
}

/* takes the references to obj and len */
static vinfo_t *
strbuf_new(vinfo_t *obj, vinfo_t *len)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_computed_strbuf));
    v->array = array_new(BUF_TOTAL);
    v->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)&PyUnicode_Type));
    assert_nonneg(len);
    v->array->items[iUNICODE_LENGTH] = len;
    v->array->items[iBUF_OBJ] = obj;
    return v;
}

DEFINEFN
int
PsycoUnicode_DecimalPart(PsycoObject *po, vinfo_t *n, vinfo_t **part)
{
    vinfo_t *v;
    condition_code_t cc;
    if (is_compiletime(n->source)) {
        Py_ssize_t s =
            le_long_size((PyObject *)CompileTime_Get(n->source)->value);
        if (s < -DEC_DIGITS_MAX || s > DEC_DIGITS_MAX)
            return 0;
    }
    else if (!PsycoLong_IsVirtual(n)) {
        if (is_virtualtime(n->source) && !compute_vinfo(n, po))
            return -1;
        cc = PsycoLong_SizeWithin(po, n, DEC_DIGITS_MAX);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_t(po, cc))
            return 0;
    }
    v = vinfo_new(VirtualTime_New(&psyco_computed_decimal));
    v->array = array_new(DEC_TOTAL);
    v->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_New((long)&PyUnicode_Type));
    need_reference(po, n);
    vinfo_incref(n);
    v->array->items[iDEC_INT] = n;
    *part = v;
    return 1;
}

/* ---- gathering parts at compile time ---- */

typedef struct {
    vinfo_t *items[PARTS_MAX];
    long whole;
    int n;
} parts_t;

enum { MODE_CONCAT, MODE_JOIN, MODE_FORMAT };

static void
parts_clear(PsycoObject *po, parts_t *P)
{
    while (P->n > 0) vinfo_decref(P->items[--P->n], po);
}

/* one part, a new reference taken */
static int
parts_push(PsycoObject *po, parts_t *P, vinfo_t *p, bool whole)
{
    if (P->n == PARTS_MAX)
        return 0;
    need_reference(po, p);
    vinfo_incref(p);
    if (whole)
        P->whole |= 1L << P->n;
    P->items[P->n++] = p;
    return 1;
}

/* v, a str (bytes, for tp the bytes type) of either form, added as its
   parts: 1, 0 if there are too many, -1 on an error. A virtual held only
   by 'alone' references can't be told apart from a copy. */
static int
parts_add_held(PsycoObject *po, parts_t *P, vinfo_t *v, int mode,
               PyTypeObject *tp, int alone)
{
    if (is_compiletime(v->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(v->source)->value;
        if (tp == &PyUnicode_Type ? PyUnicode_GET_LENGTH(o) == 0
                                  : PyBytes_GET_SIZE(o) == 0)
            return 1;
    }
    if (tp == &PyUnicode_Type ? is_strparts(v) : is_bytesparts(v)) {
        if (v->refcount <= alone) {
            long whole = parts_whole(v);
            int i, n = parts_count(v);
            if (P->n + n > PARTS_MAX)
                return 0;
            for (i = 0; i < n; i++)
                parts_push(po, P, v->array->items[iPARTS_FIRST + i],
                           (whole >> i) & 1);
            return 1;
        }
    }
    else if (tp == &PyUnicode_Type &&
             (is_view(v) || is_decimal(v) || is_strbuf(v))) {
        if (mode != MODE_CONCAT || v->refcount <= alone)
            return parts_push(po, P, v, false);
    }
    else if (tp == &PyUnicode_Type && PsycoUnicode_SmallCharCode(v) != NULL) {
        /* in a concatenation it may be the result, which is the cached
           str the character is made as */
        if (mode != MODE_CONCAT || v->refcount <= alone)
            return parts_push(po, P, v, mode == MODE_CONCAT);
    }
    if (is_virtualtime(v->source) && !compute_vinfo(v, po))
        return -1;
    return parts_push(po, P, v, mode == MODE_CONCAT);
}

static int
parts_add(PsycoObject *po, parts_t *P, vinfo_t *v, int mode, PyTypeObject *tp)
{
    return parts_add_held(po, P, v, mode, tp, 1);
}

/* the str or bytes of the parts, which it takes */
static vinfo_t *
parts_new(PsycoObject *po, parts_t *P, int mode, PyTypeObject *tp)
{
    vinfo_t *v;
    int i;
    if (P->n == 0) {
        PyObject *e = tp == &PyUnicode_Type ? unicode_empty : bytes_empty;
        Py_INCREF(e);
        return vinfo_new(CompileTime_NewSk(sk_new((long)e, SkFlagPyObj)));
    }
    if (P->n == 1 && mode != MODE_FORMAT) {
        vinfo_t *p = P->items[0];
        if ((P->whole & 1) || is_decimal(p) ||
            (mode == MODE_CONCAT && is_virtualtime(p->source))) {
            P->n = 0;
            return p;
        }
    }
    v = vinfo_new(VirtualTime_New(tp == &PyUnicode_Type
                                      ? &psyco_computed_strparts
                                      : &psyco_computed_bytesparts));
    v->array = array_new(iPARTS_FIRST + P->n);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)tp));
    v->array->items[iPARTS_WHOLE] = vinfo_new(CompileTime_NewSk(sk_new(
        P->whole | (mode == MODE_FORMAT ? PARTS_FORMAT : 0), SkFlagFixed)));
    for (i = 0; i < P->n; i++) v->array->items[iPARTS_FIRST + i] = P->items[i];
    P->n = 0;
    return v;
}

/* a + b of two exact str (bytes) as parts, or NULL with no error set
   where there are too many */
static vinfo_t *
concat_parts(PsycoObject *po, vinfo_t *a, vinfo_t *b, PyTypeObject *tp)
{
    parts_t P = {.n = 0, .whole = 0};
    int r = parts_add(po, &P, a, MODE_CONCAT, tp);
    if (r > 0)
        r = parts_add(po, &P, b, MODE_CONCAT, tp);
    if (r > 0)
        return parts_new(po, &P, MODE_CONCAT, tp);
    parts_clear(po, &P);
    if (r == 0) {
        /* too many: the operands made first */
        if (!compute_vinfo(a, po) || !compute_vinfo(b, po))
            return NULL;
        P.whole = 0;
        if (parts_add(po, &P, a, MODE_CONCAT, tp) < 0 ||
            parts_add(po, &P, b, MODE_CONCAT, tp) < 0) {
            parts_clear(po, &P);
            return NULL;
        }
        return parts_new(po, &P, MODE_CONCAT, tp);
    }
    return NULL;
}

/* ---- the builders ---- */

/* the new length cimpl_strbuf_append or cimpl_strbuf_add left */
static vinfo_t *
strbuf_out_len(PsycoObject *po)
{
    vinfo_t *g = vinfo_new(CompileTime_New((long)&strbuf_out)), *len;
    len = psyco_get_field(po, g, STRBUF_OUT_len);
    vinfo_decref(g, po);
    return len;
}

/* part p (a str, a view or a grown str; whole or not) appended to the
   string a grown str's buffer 'obj' holds the first 'alen' characters of,
   inline (x64/ipyencoding.h:inline_strbuf_t) or by cimpl_strbuf_add;
   *obj and *alen become the result's (new references, the old ones
   released); false on an error */
static bool
strbuf_add(PsycoObject *po, vinfo_t **obj, vinfo_t **alen, vinfo_t *p,
           bool whole)
{
    vinfo_t *zero = NULL, *r, *len;
    long map;
    PyObject *text = NULL;
    inline_strbuf_t s;
    s.src = s.start = s.count = NULL;
    if (PsycoUnicode_KeyParts(p, &s.src, &s.start, &s.count, &map)) {
        extra_assert(map == -1);
    }
    else if (is_strbuf(p)) {
        s.src = p->array->items[iBUF_OBJ];
        s.start = zero = psyco_vi_Zero();
        s.count = p->array->items[iUNICODE_LENGTH];
    }
    else {
        if (is_compiletime(p->source))
            text = (PyObject *)CompileTime_Get(p->source)->value;
        /* a constant of one to sixteen ASCII characters is stored as one
           or two words */
        if (text == NULL || !PyUnicode_IS_ASCII(text) ||
            PyUnicode_GET_LENGTH(text) < 1 ||
            PyUnicode_GET_LENGTH(text) > 16) {
            text = NULL;
            s.src = p;
        }
    }
    if (!compute_vinfo(*obj, po) || !compute_vinfo(*alen, po) ||
        (s.src != NULL && !compute_vinfo(s.src, po))) {
        vinfo_xdecref(zero, po);
        return false;
    }
    s.obj = *obj;
    s.len = *alen;
    s.text = text;
    s.buf_type = &StrBuf_Type;
    PsycoUnicode_Forms(&s.form_mask, &s.form_ascii, &s.form_kind1,
                       &s.data_ascii, &s.data_compact);
    s.miss_n = whole ? STRBUF_WHOLE : STRBUF_STR;
    s.miss_glue = strbuf_add_glue;
    psyco_inline_strbuf_begin(po, &s);
    vinfo_xdecref(zero, po);
    if (runtime_condition_f(po, CC_E)) {
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return false;
    }
    psyco_inline_strbuf_end(po, &s, &r, &len);
    vinfo_decref(*obj, po);
    vinfo_decref(*alen, po);
    *obj = r;
    *alen = len;
    return true;
}

/* the call of cimpl_strbuf_append for 'obj' (or NULL) of length alen
   with the parts P appended, as a grown str; takes P's references. Where
   obj is a grown str's buffer ('buffer'), or a str not to be resized in
   place, a part that is a str, a view or a grown str is copied on its own
   (strbuf_add). */
static vinfo_t *
strbuf_append(PsycoObject *po, vinfo_t *obj, vinfo_t *alen, parts_t *P,
              bool steal, bool buffer)
{
    vinfo_array_t *a, *w;
    int nw = 0, i, first = 0;
    vinfo_t *r, *len, *zero = NULL;
    long n;
    /* a str that can't be resized in place grows the same way */
    if (buffer || (obj != NULL && !steal)) {
        buffer = true;
        vinfo_incref(obj);
        vinfo_incref(alen);
        for (; first < P->n; first++) {
            vinfo_t *p = P->items[first];
            if (is_decimal(p) || PsycoUnicode_IsChar(p))
                break;
            if (!strbuf_add(po, &obj, &alen, p, (P->whole >> first) & 1)) {
                vinfo_decref(obj, po);
                vinfo_decref(alen, po);
                parts_clear(po, P);
                return NULL;
            }
        }
        if (first == P->n) {
            parts_clear(po, P);
            return strbuf_new(obj, alen);
        }
        /* the rest the general way; obj and alen are this call's */
        steal = false;
    }
    a = array_new(8);
    n = P->n - first;
    for (i = first; i < P->n; i++)
        part_words(P->items[i], (P->whole >> i) & 1, 0, &a, &nw);
    w = array_new(nw);
    for (i = 0; i < nw; i++) w->items[i] = a->items[i];
    array_release(a);
    if (obj == NULL)
        obj = alen = zero = psyco_vi_Zero();
    r = psyco_generic_call(po, cimpl_strbuf_append,
                           CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                           "vvlil", obj, alen, n, w, (long)steal);
    vinfo_xdecref(zero, po);
    if (buffer) {
        vinfo_decref(obj, po);
        vinfo_decref(alen, po);
    }
    array_delete(w, po);
    parts_clear(po, P);
    if (r == NULL)
        return NULL;
    len = strbuf_out_len(po);
    if (len == NULL) {
        vinfo_decref(r, po);
        return NULL;
    }
    return strbuf_new(r, len);
}

/* PyUnicode_Concat. A grown str grows on. */
static vinfo_t *
punicode_concat(PsycoObject *po, vinfo_t *left, vinfo_t *right)
{
    if (Psyco_KnownType(left) == &PyUnicode_Type &&
        Psyco_KnownType(right) == &PyUnicode_Type) {
        if (is_strbuf(left)) {
            parts_t P = {.n = 0, .whole = 0};
            int ok = parts_add(po, &P, right, MODE_CONCAT, &PyUnicode_Type);
            if (ok < 0)
                return NULL;
            if (ok > 0)
                return strbuf_append(po, left->array->items[iBUF_OBJ],
                                     left->array->items[iUNICODE_LENGTH], &P,
                                     false, true);
        }
        return concat_parts(po, left, right, &PyUnicode_Type);
    }
    return psyco_generic_call(po, PyUnicode_Concat,
                              CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                              "vv", left, right);
}

DEFINEFN
vinfo_t *
PsycoUnicode_Append(PsycoObject *po, vinfo_t *left, vinfo_t *right, bool steal)
{
    parts_t P = {.n = 0, .whole = 0};
    vinfo_t *obj = NULL, *alen = NULL, *r;
    bool own_alen = false, left_in_parts = false;
    int ok = 1;
    if (is_strbuf(left)) {
        obj = left->array->items[iBUF_OBJ];
        alen = left->array->items[iUNICODE_LENGTH];
        steal = false;
    }
    else if (is_virtualtime(left->source)) {
        /* the local is about to hold the sum: a virtual only it and the
           stack hold can't be told apart from a copy */
        steal = false;
        ok = left->refcount <= 2 ? parts_add_held(po, &P, left, MODE_CONCAT,
                                                  &PyUnicode_Type, 2)
                                 : 0;
        if (ok == 0) {
            parts_clear(po, &P);
            if (!compute_vinfo(left, po))
                return NULL;
        }
        else if (ok < 0)
            goto error;
        else
            left_in_parts = true;
    }
    /* parts_add_held may have made the left operand and taken it as a
       part: it is then not the buffer too */
    if (obj == NULL && !left_in_parts && !is_virtualtime(left->source)) {
        if (is_compiletime(left->source) &&
            PyUnicode_GET_LENGTH(
                (PyObject *)CompileTime_Get(left->source)->value) == 0)
            steal = false;
        else {
            obj = left;
            alen = psyco_get_field(po, left, UNICODE_length);
            if (alen == NULL)
                goto error;
            own_alen = true;
        }
    }
    ok = parts_add(po, &P, right, MODE_CONCAT, &PyUnicode_Type);
    if (ok == 0) {
        /* too many parts: the right operand made first */
        if (!compute_vinfo(right, po))
            goto error;
        ok = parts_add(po, &P, right, MODE_CONCAT, &PyUnicode_Type);
    }
    if (ok <= 0)
        goto error;
    if (steal)
        left->source = remove_rtref(left->source);
    r = strbuf_append(po, obj, alen, &P, steal, is_strbuf(left));
    if (own_alen)
        vinfo_decref(alen, po);
    return r;
error:
    if (own_alen)
        vinfo_decref(alen, po);
    parts_clear(po, &P);
    return NULL;
}

DEFINEFN
int
PsycoUnicode_BuildString(PsycoObject *po, vinfo_t **items, int n,
                         vinfo_t **result)
{
    parts_t P = {.n = 0, .whole = 0};
    int i, r = 1;
    if (n == 1) {
        if (Psyco_KnownType(items[0]) != &PyUnicode_Type)
            return 0;
        vinfo_incref(items[0]);
        *result = items[0];
        return 1;
    }
    if (n > PARTS_MAX)
        return 0;
    /* a grown str first grows on, where a constant part not empty makes
       the result a new string, as CPython's join gives */
    if (n > 1 && is_strbuf(items[0])) {
        bool grows = false;
        for (i = 1; i < n; i++)
            if (is_compiletime(items[i]->source) &&
                PyUnicode_GET_LENGTH(
                    (PyObject *)CompileTime_Get(items[i]->source)->value) > 0)
                grows = true;
        for (i = 1; i < n && grows; i++)
            if ((r = parts_add(po, &P, items[i], MODE_JOIN,
                               &PyUnicode_Type)) <= 0)
                break;
        if (grows && i == n) {
            *result = strbuf_append(po, items[0]->array->items[iBUF_OBJ],
                                    items[0]->array->items[iUNICODE_LENGTH],
                                    &P, false, true);
            return *result == NULL ? -1 : 1;
        }
        parts_clear(po, &P);
        P.whole = 0;
        if (grows && r < 0)
            return -1;
    }
    for (i = 0; i < n; i++)
        if ((r = parts_add(po, &P, items[i], MODE_JOIN, &PyUnicode_Type)) <= 0)
            break;
    if (i < n) {
        parts_clear(po, &P);
        return r < 0 ? -1 : 0;
    }
    *result = parts_new(po, &P, MODE_JOIN, &PyUnicode_Type);
    return 1;
}

/* the items of a list or tuple known now, borrowed, or -1 */
static int
known_items(vinfo_t *x, vinfo_t ***items)
{
    PyTypeObject *tp = Psyco_KnownType(x);
    int n;
    if (tp == &PyTuple_Type && (n = PsycoTuple_Load(x)) >= 0) {
        *items = &PsycoTuple_GET_ITEM(x, 0);
        return n;
    }
    if (tp == &PyList_Type && PsycoList_IsVirtual(x) &&
        (n = PsycoList_Load(x)) >= 0) {
        *items = x->array->items + VLIST_ITEMS;
        return n;
    }
    return -1;
}

/* _PyUnicode_JoinArray or _PyBytes_Join of the items, with sep between */
static vinfo_t *
join_parts(PsycoObject *po, vinfo_t *sep, vinfo_t *x, PyTypeObject *tp)
{
    parts_t P = {.n = 0, .whole = 0};
    vinfo_t **items;
    int n = known_items(x, &items), i, r = 1;
    bool held;
    if (n < 0 || n > PARTS_MAX || Psyco_KnownType(sep) != tp)
        return VINFO_OK;
    /* nothing but these checks is compiled before them */
    held = psyco_held_in(&po->vlocals, x);
    for (i = 0; i < n; i++) {
        PyTypeObject *itp = Psyco_KnownType(items[i]);
        if (itp == NULL && held &&
            (itp = Psyco_NeedType(po, items[i])) == NULL)
            return NULL;
        if (itp != tp)
            return VINFO_OK;
    }
    if (n == 1) {
        vinfo_incref(items[0]);
        return items[0];
    }
    for (i = 0; i < n && r > 0; i++) {
        if (i > 0)
            r = parts_add(po, &P, sep, MODE_JOIN, tp);
        if (r > 0)
            r = parts_add(po, &P, items[i], MODE_JOIN, tp);
    }
    if (r <= 0) {
        parts_clear(po, &P);
        return r < 0 ? NULL : VINFO_OK;
    }
    return parts_new(po, &P, MODE_JOIN, tp);
}

DEFINEFN
vinfo_t *
PsycoUnicode_JoinParts(PsycoObject *po, vinfo_t *sep, vinfo_t *x)
{
    return join_parts(po, sep, x, &PyUnicode_Type);
}

/* ---- formats with a constant format, parsed at compile time ---- */

/* str() of v as PyUnicode_Format's %s and format()'s !s give it */
static vinfo_t *
str_of(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = Psyco_KnownType(v);
    vinfo_t *r;
    if (tp == &PyLong_Type) {
        switch (PsycoUnicode_DecimalPart(po, v, &r)) {
            case 1:
                return r;
            case -1:
                return NULL;
        }
    }
    return PsycoObject_Str(po, v);
}

/* PyObject_Format(v, '') as str.format renders a field with no spec */
static vinfo_t *
format_empty(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = Psyco_KnownType(v);
    if (tp == &PyUnicode_Type) {
        vinfo_incref(v);
        return v;
    }
    if (tp == &PyLong_Type)
        return str_of(po, v);
    return PsycoObject_Format(po, v, NULL);
}

/* the conversion 'c' (s, r or a) of v */
static vinfo_t *
convert(PsycoObject *po, vinfo_t *v, int c)
{
    if (c == 's')
        return str_of(po, v);
    if (c == 'r')
        return PsycoObject_Repr(po, v);
    return psyco_generic_call(po, PyObject_ASCII, CfCommonNewRefPyObject, "v",
                              v);
}

/* A constant format as its pieces: text, and fields each taking a value
   by its index with a conversion. */
typedef struct {
    int nfields, npieces;
    struct {
        PyObject *text; /* a reference; NULL for a field */
        int arg, conv;  /* conv: 's', 'r', 'a', 'd' or 0 */
    } p[PARTS_MAX];
} format_t;

static void
format_clear(format_t *f)
{
    int i;
    for (i = 0; i < f->npieces; i++) Py_XDECREF(f->p[i].text);
}

/* text fmt[i:j] as a piece; false where there are too many */
static bool
format_text(format_t *f, PyObject *fmt, Py_ssize_t i, Py_ssize_t j, bool bytes)
{
    PyObject *t;
    if (i == j)
        return true;
    if (f->npieces == PARTS_MAX)
        return false;
    t = bytes ? PyBytes_FromStringAndSize(PyBytes_AS_STRING(fmt) + i, j - i)
              : PyUnicode_Substring(fmt, i, j);
    if (t == NULL) {
        PyErr_Clear();
        return false;
    }
    f->p[f->npieces].text = t;
    f->p[f->npieces++].conv = 0;
    return true;
}

static bool
format_field(format_t *f, int arg, int conv)
{
    if (f->npieces == PARTS_MAX)
        return false;
    f->p[f->npieces].text = NULL;
    f->p[f->npieces].arg = arg;
    f->p[f->npieces++].conv = conv;
    f->nfields++;
    return true;
}

/* a %-format with only %s, %r, %a (str), %b (bytes), %d, %i and %%, no
   flags, widths or keys: false for anything else */
static bool
parse_percent(format_t *f, PyObject *fmt, bool bytes)
{
    Py_ssize_t n = bytes ? PyBytes_GET_SIZE(fmt) : PyUnicode_GET_LENGTH(fmt);
    Py_ssize_t i, start = 0;
    int kind = bytes ? 1 : PyUnicode_KIND(fmt);
    const void *data =
        bytes ? (void *)PyBytes_AS_STRING(fmt) : PyUnicode_DATA(fmt);
    f->nfields = f->npieces = 0;
    for (i = 0; i < n; i++) {
        Py_UCS4 c = PyUnicode_READ(kind, data, i), d;
        if (c != '%')
            continue;
        if (i + 1 == n)
            return false;
        d = PyUnicode_READ(kind, data, i + 1);
        if (d == '%') {
            if (!format_text(f, fmt, start, i + 1, bytes))
                return false;
            start = i + 2;
            i++;
            continue;
        }
        if (!format_text(f, fmt, start, i, bytes))
            return false;
        if (d == 'i')
            d = 'd';
        if (bytes ? d == 'b' : (d == 'r' || d == 'a'))
            ;
        else if (d != 's' && d != 'd')
            return false;
        if (!format_field(f, f->nfields, bytes && d == 'b' ? 's' : (int)d))
            return false;
        start = i + 2;
        i++;
    }
    return format_text(f, fmt, start, n, bytes);
}

/* a str.format() format with only {}, {N}, their !s, !r and !a, {{ and
   }}: false for anything else */
static bool
parse_braces(format_t *f, PyObject *fmt)
{
    Py_ssize_t n = PyUnicode_GET_LENGTH(fmt), i, start = 0;
    int kind = PyUnicode_KIND(fmt), autonum = -1, next = 0;
    const void *data = PyUnicode_DATA(fmt);
    f->nfields = f->npieces = 0;
    for (i = 0; i < n; i++) {
        Py_UCS4 c = PyUnicode_READ(kind, data, i);
        int arg = 0, conv = 0, digits = 0;
        if (c == '}') {
            if (i + 1 == n || PyUnicode_READ(kind, data, i + 1) != '}')
                return false;
            if (!format_text(f, fmt, start, i + 1, false))
                return false;
            start = i + 2;
            i++;
            continue;
        }
        if (c != '{')
            continue;
        if (i + 1 < n && PyUnicode_READ(kind, data, i + 1) == '{') {
            if (!format_text(f, fmt, start, i + 1, false))
                return false;
            start = i + 2;
            i++;
            continue;
        }
        if (!format_text(f, fmt, start, i, false))
            return false;
        for (i++; i < n; i++) {
            c = PyUnicode_READ(kind, data, i);
            if (c < '0' || c > '9' || digits > 6)
                break;
            arg = arg * 10 + (int)(c - '0');
            digits++;
        }
        if (i < n && c == '!' && i + 2 < n) {
            conv = PyUnicode_READ(kind, data, i + 1);
            if (conv != 's' && conv != 'r' && conv != 'a')
                return false;
            i += 2;
            c = PyUnicode_READ(kind, data, i);
        }
        if (i >= n || c != '}')
            return false;
        /* auto and manual numbering don't mix (CPython raises) */
        if (autonum == -1)
            autonum = digits == 0;
        else if (autonum != (digits == 0))
            return false;
        if (digits == 0)
            arg = next++;
        if (!format_field(f, arg, conv))
            return false;
        start = i + 1;
    }
    return format_text(f, fmt, start, n, false);
}

/* how CPython's formats share a str a field writes (the writer's readonly
   buffer), found at start-up: [0] for %, [1] for str.format. shares: a
   field's str written where nothing was is the result if nothing else is
   written; keeps: empty strs written after it keep it so. */
static bool shares[2], keeps[2];

/* the format's string from the values: their conversions made now, in
   order, as CPython makes them; NULL on an error, VINFO_OK for CPython's
   way. A str format's result is _PyUnicodeWriter_Finish's: one written
   whole by a format of one field (its str itself), or the cached
   character or '' (unicode_result), or a field's str as above. */
static vinfo_t *
format_build(PsycoObject *po, format_t *f, vinfo_t **args, bool braces,
             PyTypeObject *tp)
{
    parts_t P = {.n = 0, .whole = 0};
    int i;
    if (f->npieces == 1 && tp == &PyUnicode_Type) {
        vinfo_t *v = args[f->p[0].arg];
        if (f->p[0].conv == 's' || (braces && f->p[0].conv == 0)) {
            if (Psyco_KnownType(v) == &PyUnicode_Type) {
                vinfo_incref(v);
                return v;
            }
        }
        /* '%s' or '%r' alone: the str the conversion gives, written whole
           (an exact int's digits are written as they are made) */
        if (!braces && shares[0] &&
            (f->p[0].conv == 's' || f->p[0].conv == 'r') &&
            Psyco_KnownType(v) != NULL && Psyco_KnownType(v) != &PyLong_Type)
            return f->p[0].conv == 's' ? PsycoObject_Str(po, v)
                                       : PsycoObject_Repr(po, v);
        return VINFO_OK;
    }
    for (i = 0; i < f->npieces; i++) {
        vinfo_t *x;
        int r;
        if (f->p[i].text != NULL) {
            Py_INCREF(f->p[i].text);
            x = vinfo_new(
                CompileTime_NewSk(sk_new((long)f->p[i].text, SkFlagPyObj)));
        }
        else {
            vinfo_t *v = args[f->p[i].arg];
            int c = f->p[i].conv;
            if (tp == &PyBytes_Type) {
                if (c == 'd' && PsycoUnicode_DecimalPart(po, v, &x) == 1)
                    ;
                else if (c == 'd') {
                    /* too long for a decimal: CPython's own way */
                    parts_clear(po, &P);
                    return VINFO_OK;
                }
                else {
                    vinfo_incref(v);
                    x = v;
                }
            }
            else if (c == 'd' || (c == 's' && !braces))
                x = str_of(po, v);
            else if (c != 0)
                x = convert(po, v, c);
            else
                x = format_empty(po, v);
            if (braces && c != 0 && x != NULL) {
                vinfo_t *y = format_empty(po, x);
                vinfo_decref(x, po);
                x = y;
            }
        }
        if (x == NULL) {
            parts_clear(po, &P);
            return NULL;
        }
        /* a str or a decimal (bytes: an exact bytes or a decimal) */
        if (is_decimal(x))
            r = parts_push(po, &P, x, false);
        else if (shares[braces] && (i == f->npieces - 1 || keeps[braces]) &&
                 f->p[i].text == NULL && tp == &PyUnicode_Type &&
                 !is_virtualtime(x->source) && !is_compiletime(x->source))
            r = parts_push(po, &P, x, true);
        else
            r = parts_add(po, &P, x, MODE_FORMAT, tp);
        vinfo_decref(x, po);
        if (r < 0) {
            parts_clear(po, &P);
            return NULL;
        }
    }
    return parts_new(po, &P, MODE_FORMAT, tp);
}

/* the values a %-format takes: a tuple's items, or the one value */
static int
percent_args(PsycoObject *po, vinfo_t *w, vinfo_t ***args, vinfo_t **one)
{
    PyTypeObject *tp = Psyco_NeedType(po, w);
    if (tp == NULL)
        return -2;
    if (tp == &PyTuple_Type)
        return known_items(w, args);
    if (PyType_IsSubtype(tp, &PyTuple_Type))
        return -1;
    *one = w;
    *args = one;
    return 1;
}

/* the format's fields all take values of the kind they can: false for
   CPython's way */
static int
percent_values_known(PsycoObject *po, format_t *f, vinfo_t **args, int n,
                     bool bytes)
{
    int i;
    if (f->nfields != n)
        return 0;
    for (i = 0; i < f->npieces; i++) {
        PyTypeObject *tp;
        if (f->p[i].text != NULL)
            continue;
        if (f->p[i].conv != 'd' && !bytes)
            continue;
        tp = Psyco_NeedType(po, args[f->p[i].arg]);
        if (tp == NULL)
            return -1;
        if (tp != (f->p[i].conv == 'd' ? &PyLong_Type : &PyBytes_Type))
            return 0;
    }
    return 1;
}

static binaryfunc unicode_mod, bytes_mod;

/* PyUnicode_Format (unicode_mod) of a constant format */
static vinfo_t *
punicode_mod(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    format_t f;
    vinfo_t **args, *one, *r = VINFO_OK;
    PyObject *fmt;
    int n;
    if (!is_compiletime(v->source) ||
        !PyUnicode_CheckExact(
            fmt = (PyObject *)CompileTime_Get(v->source)->value))
        goto generic;
    n = percent_args(po, w, &args, &one);
    if (n == -2)
        return NULL;
    if (n < 0 || !parse_percent(&f, fmt, false))
        goto generic;
    switch (f.nfields == 0 ? 0
                           : percent_values_known(po, &f, args, n, false)) {
        case 1:
            r = format_build(po, &f, args, false, &PyUnicode_Type);
            break;
        case -1:
            r = NULL;
            break;
    }
    format_clear(&f);
    if (r != VINFO_OK)
        return r;
generic:
    return psyco_generic_call(po, unicode_mod, CfCommonCheckNotImplemented,
                              "vv", v, w);
}

/* bytes % values (bytes_mod) of a constant format */
static vinfo_t *
pbytes_mod(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    format_t f;
    vinfo_t **args, *one, *r = VINFO_OK;
    PyObject *fmt;
    int n;
    if (!is_compiletime(v->source) ||
        !PyBytes_CheckExact(fmt =
                                (PyObject *)CompileTime_Get(v->source)->value))
        goto generic;
    n = percent_args(po, w, &args, &one);
    if (n == -2)
        return NULL;
    if (n < 0 || !parse_percent(&f, fmt, true))
        goto generic;
    switch (f.nfields == 0 ? 0 : percent_values_known(po, &f, args, n, true)) {
        case 1:
            r = format_build(po, &f, args, false, &PyBytes_Type);
            break;
        case -1:
            r = NULL;
            break;
    }
    format_clear(&f);
    if (r != VINFO_OK)
        return r;
generic:
    return psyco_generic_call(po, bytes_mod, CfCommonCheckNotImplemented, "vv",
                              v, w);
}

static PyCFunction cfunc_unicode_format;

/* str.format (do_string_format) of a constant format and positional
   values */
static vinfo_t *
punicode_format(PsycoObject *po, vinfo_t *self, vinfo_t *args, vinfo_t *kwargs)
{
    format_t f;
    vinfo_t **items, *r = VINFO_OK;
    PyObject *fmt;
    int n, i;
    if (is_compiletime(self->source) &&
        PyUnicode_CheckExact(
            fmt = (PyObject *)CompileTime_Get(self->source)->value) &&
        psyco_knowntobe(kwargs, 0) && (n = PsycoTuple_Load(args)) >= 0 &&
        parse_braces(&f, fmt)) {
        items = &PsycoTuple_GET_ITEM(args, 0);
        for (i = 0; i < f.npieces; i++)
            if (f.p[i].text == NULL && f.p[i].arg >= n)
                break;
        if (f.nfields > 0 && i == f.npieces)
            r = format_build(po, &f, items, true, &PyUnicode_Type);
        format_clear(&f);
        if (r != VINFO_OK)
            return r;
    }
    return psyco_generic_call(po, cfunc_unicode_format, CfCommonNewRefPyObject,
                              "vvv", self, args, kwargs);
}

/* bytes_concat */
static binaryfunc bytes_concat;

static vinfo_t *
pbytes_concat(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    if (Psyco_KnownType(a) == &PyBytes_Type &&
        Psyco_KnownType(b) == &PyBytes_Type) {
        vinfo_t *r = concat_parts(po, a, b, &PyBytes_Type);
        if (r != NULL)
            Psyco_AssertType(po, r, &PyBytes_Type);
        return r;
    }
    return psyco_generic_call(po, bytes_concat, CfCommonNewRefPyObject, "vv",
                              a, b);
}

static PyCFunction cfunc_bytes_join;

static vinfo_t *
pbytes_join(PsycoObject *po, vinfo_t *self, vinfo_t *x)
{
    vinfo_t *r = join_parts(po, self, x, &PyBytes_Type);
    if (r != VINFO_OK)
        return r;
    return psyco_generic_call(po, cfunc_bytes_join, CfCommonNewRefPyObject,
                              "vv", self, x);
}

static PyCFunction bytes_join_meth;

DEFINEFN
PyObject *
le_standin_join(PyObject *self, PyObject *args)
{
    PyObject *sep, *x;
    if (!PyArg_UnpackTuple(args, "_join", 2, 2, &sep, &x))
        return NULL;
    if (PyUnicode_Check(sep))
        return PyUnicode_Join(sep, x);
    return bytes_join_meth(sep, x);
}

static vinfo_t *
pstandin_join(PsycoObject *po, vinfo_t *module, vinfo_t *args)
{
    if (PsycoTuple_Load(args) == 2) {
        vinfo_t *sep = PsycoTuple_GET_ITEM(args, 0);
        vinfo_t *x = PsycoTuple_GET_ITEM(args, 1);
        PyTypeObject *tp = Psyco_NeedType(po, sep);
        if (tp == NULL)
            return NULL;
        if (PyType_IsSubtype(tp, &PyUnicode_Type))
            return PsycoUnicode_Join(po, sep, x);
        if (PyType_IsSubtype(tp, &PyBytes_Type))
            return pbytes_join(po, sep, x);
    }
    return psyco_generic_call(po, le_standin_join, CfCommonNewRefPyObject,
                              "lv", 0L, args);
}

/* ---- reading a built string without making it ---- */

static bool
is_built_str(vinfo_t *v)
{
    return is_strparts(v) || is_strbuf(v) || is_decimal(v);
}

DEFINEFN
vinfo_t *
PsycoUnicode_BuiltLength(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *len;
    if (!is_built_str(v))
        return VINFO_OK;
    len = vinfo_getitem(v, iUNICODE_LENGTH);
    if (len == NULL) {
        len = parts_call(po, cimpl_str_parts_len, CfCommonPySSizeTResult, v,
                         NULL);
        if (len == NULL)
            return NULL;
        /* asked once */
        if (is_strparts(v)) {
            vinfo_incref(len);
            vinfo_setitem(po, v, iUNICODE_LENGTH, len);
        }
        return len;
    }
    vinfo_incref(len);
    return len;
}

DEFINEFN
vinfo_t *
PsycoBytes_BuiltLength(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *len;
    if (!is_bytesparts(v))
        return VINFO_OK;
    len = vinfo_getitem(v, iPARTS_LENGTH);
    if (len == NULL) {
        len = parts_call(po, cimpl_bytes_parts_len, CfCommonPySSizeTResult, v,
                         NULL);
        if (len == NULL)
            return NULL;
        vinfo_incref(len);
        vinfo_setitem(po, v, iPARTS_LENGTH, len);
        return len;
    }
    vinfo_incref(len);
    return len;
}

DEFINEFN
vinfo_t *
PsycoUnicode_BuiltEq(PsycoObject *po, vinfo_t *v, vinfo_t *w)
{
    if (!is_built_str(v)) {
        vinfo_t *t = v;
        v = w;
        w = t;
    }
    if (!is_built_str(v) || is_decimal(v))
        return VINFO_OK;
    /* the other made first, unless both are built */
    if (is_virtualtime(w->source) && !compute_vinfo(w, po))
        return NULL;
    return parts_call(po, cimpl_str_parts_eq,
                      CfCommonIntBoolOrError | CfNoPython | CfNoBlock, v, w);
}

DEFINEFN
vinfo_t *
PsycoUnicode_BuiltItem(PsycoObject *po, vinfo_t *v, vinfo_t *i)
{
    Py_ssize_t k;
    int n;
    if (!is_strparts(v) || !is_compiletime(i->source))
        return VINFO_OK;
    k = CompileTime_Get(i->source)->value;
    for (n = 0; n < parts_count(v) && k >= 0; n++) {
        vinfo_t *p = v->array->items[iPARTS_FIRST + n];
        PyObject *o;
        Py_UCS4 c;
        if (!is_compiletime(p->source))
            break;
        o = (PyObject *)CompileTime_Get(p->source)->value;
        if (k >= PyUnicode_GET_LENGTH(o)) {
            k -= PyUnicode_GET_LENGTH(o);
            continue;
        }
        c = PyUnicode_READ_CHAR(o, k);
        if (c >= 256)
            break;
        o = PyUnicode_FromOrdinal(c);
        if (o == NULL)
            OUT_OF_MEMORY();
        return vinfo_new(CompileTime_NewSk(sk_new((long)o, SkFlagPyObj)));
    }
    return VINFO_OK;
}

DEFINEFN
vinfo_t *
PsycoUnicode_PartsStartsWith(PsycoObject *po, vinfo_t *v, vinfo_t *prefix)
{
    PyObject *t;
    if (!(is_strparts(v) || is_strbuf(v)) || !is_compiletime(prefix->source) ||
        !PyUnicode_CheckExact(
            t = (PyObject *)CompileTime_Get(prefix->source)->value))
        return VINFO_OK;
    (void)t;
    return parts_call(po, cimpl_str_parts_startswith, CfCommonIntBoolOrError,
                      v, prefix);
}

/* ---- start-up ---- */

static PyCFunction
method_flags(PyTypeObject *tp, const char *name, int *flags)
{
    PyObject *d = PyDict_GetItemString(le_type_dict(tp), name);
    if (d == NULL || Py_TYPE(d) != &PyMethodDescr_Type)
        return NULL;
    *flags = ((PyMethodDescrObject *)d)->d_method->ml_flags;
    return ((PyMethodDescrObject *)d)->d_method->ml_meth;
}

INITIALIZATIONFN
void
psy_strbuild_init(void)
{
    int flags;
    if (iUNICODE_LENGTH != iFIX_SIZE)
        Py_FatalError("lejit: str and bytes keep their lengths apart");
    if ((unicode_empty = PyUnicode_New(0, 0)) == NULL ||
        (bytes_empty = PyBytes_FromStringAndSize(NULL, 0)) == NULL)
        Py_FatalError("lejit: no empty str or bytes");
    Psyco_DefineMeta(PyUnicode_Type.tp_as_sequence->sq_concat,
                     punicode_concat);
    bytes_concat = PyBytes_Type.tp_as_sequence->sq_concat;
    Psyco_DefineMeta(bytes_concat, pbytes_concat);
    unicode_mod = PyUnicode_Type.tp_as_number->nb_remainder;
    Psyco_DefineMeta(unicode_mod, punicode_mod);
    bytes_mod = PyBytes_Type.tp_as_number->nb_remainder;
    Psyco_DefineMeta(bytes_mod, pbytes_mod);
    {
        /* a str the formats can't have made: not cached, not interned */
        PyObject *s = PyUnicode_FromString("shared?"),
                 *e = PyUnicode_New(0, 0);
        PyObject *pf = PyUnicode_FromString("%s%s");
        PyObject *bf = PyUnicode_FromString("{}{}");
        PyObject *a = PyTuple_Pack(2, e, s), *b = PyTuple_Pack(2, s, e), *r;
        if (a == NULL || b == NULL || pf == NULL || bf == NULL)
            Py_FatalError("lejit: no str");
        r = PyUnicode_Format(pf, a);
        shares[0] = r == s;
        Py_XDECREF(r);
        r = PyUnicode_Format(pf, b);
        keeps[0] = r == s;
        Py_XDECREF(r);
        r = PyObject_CallMethod(bf, "format", "OO", e, s);
        shares[1] = r == s;
        Py_XDECREF(r);
        r = PyObject_CallMethod(bf, "format", "OO", s, e);
        keeps[1] = r == s;
        Py_XDECREF(r);
        PyErr_Clear();
        Py_DECREF(a);
        Py_DECREF(b);
        Py_DECREF(pf);
        Py_DECREF(bf);
        Py_DECREF(s);
        Py_DECREF(e);
    }
    if (method_flags(&PyUnicode_Type, "format", &flags) != NULL &&
        flags == (METH_VARARGS | METH_KEYWORDS))
        cfunc_unicode_format = Psyco_DefineMethodFn(&PyUnicode_Type, "format",
                                                    flags, punicode_format);
    cfunc_bytes_join =
        Psyco_DefineMethodFn(&PyBytes_Type, "join", METH_O, pbytes_join);
    bytes_join_meth = method_flags(&PyBytes_Type, "join", &flags);
    if (bytes_join_meth == NULL || flags != METH_O)
        Py_FatalError("lejit: bytes.join is not METH_O");
    Psyco_DefineMeta(le_standin_join, pstandin_join);
    INIT_SVIRTUAL(psyco_computed_strparts, compute_parts, direct_compute_parts,
                  ~0UL << iPARTS_FIRST, 4, NW_FORCE);
    INIT_SVIRTUAL(psyco_computed_bytesparts, compute_parts,
                  direct_compute_parts, ~0UL << iPARTS_FIRST, 4, NW_FORCE);
    INIT_SVIRTUAL(psyco_computed_decimal, compute_decimal,
                  direct_compute_decimal, 1 << iDEC_INT, 4, NW_FORCE);
    psyco_vshare_kind(&psyco_shared_decimal, &psyco_computed_decimal, NULL,
                      iDEC_INT);
    INIT_SVIRTUAL(psyco_computed_strbuf, compute_strbuf, direct_compute_strbuf,
                  1 << iBUF_OBJ, 4, NW_FORCE);
    psyco_vshare_kind(&psyco_shared_strbuf, &psyco_computed_strbuf, NULL,
                      iBUF_OBJ);
    strbuf_add_glue = psyco_aligned_call_glue(cimpl_strbuf_add_pair);
}
