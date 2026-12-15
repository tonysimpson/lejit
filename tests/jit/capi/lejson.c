/* lejson: json.loads written with LeJIT's experimental C API
   (src/include/lejit_capi.h). One pass over the str's UTF-8 bytes, as
   V8's JSON.parse: no regular expressions, a string with no escapes made
   straight from its bytes, an object's keys given to the dict as bytes,
   and ints and floats stored raw where the container is LeJIT's. The
   values are json.loads' own; an error is its JSONDecodeError with its
   message and position, for the errors here. */
#include "lejit_capi.h"
#include <stdlib.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

typedef struct {
    const char *start, *end;
    LeObject *doc;
    /* where an escaped string is unescaped */
    char *buf;
    Py_ssize_t room;
    /* 0 to scan only, building nothing (each value None), for measuring */
    int build;
} parser_t;

static PyObject *decode_error;

/* each byte of a word: the high bit of the lowest byte of x that is
   zero, or less than n (n at most 128), is set (and any above it may be) */
#define ONES 0x0101010101010101ULL
#define HAS_ZERO(x) (((x) - ONES) & ~(x) & (ONES * 0x80))
#define HAS_LESS(x, n) (((x) - ONES * (n)) & ~(x) & (ONES * 0x80))

static LeObject *
none(void)
{
    Py_INCREF(Py_None);
    return Py_None;
}

/* JSONDecodeError(msg, doc, pos), pos the character index of byte 'at' */
static void
fail(parser_t *p, const char *msg, const char *at)
{
    Py_ssize_t pos = 0;
    const char *c;
    PyObject *e;
    if (PyErr_Occurred())
        return;
    for (c = p->start; c < at; c++)
        if (((unsigned char)*c & 0xC0) != 0x80)
            pos++;
    if (decode_error == NULL) {
        PyObject *m = PyImport_ImportModule("json");
        if (m == NULL)
            return;
        decode_error = PyObject_GetAttrString(m, "JSONDecodeError");
        Py_DECREF(m);
        if (decode_error == NULL)
            return;
    }
    e = PyObject_CallFunction(decode_error, "sOn", msg, p->doc, pos);
    if (e != NULL) {
        PyErr_SetObject(decode_error, e);
        Py_DECREF(e);
    }
}

static inline const char *
skip(const char *s, const char *end)
{
    if (s < end && (unsigned char)*s > ' ')
        return s;
    while (s < end && (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t'))
        s++;
    return s;
}

static int
buf_room(parser_t *p, Py_ssize_t n)
{
    char *more;
    if (n <= p->room)
        return 0;
    more = PyMem_Realloc(p->buf, n);
    if (more == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    p->buf = more;
    p->room = n;
    return 0;
}

static int
hex4(const char *s, unsigned *out)
{
    unsigned v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= c - '0';
        else if (c >= 'a' && c <= 'f')
            v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            v |= c - 'A' + 10;
        else
            return -1;
    }
    *out = v;
    return 0;
}

/* the first quote, backslash or control character from s on, or end:
   sixteen bytes at a time with SSE2, reading past end only within the
   page end is in */
static inline const char *
string_stop(const char *s, const char *end)
{
#ifdef __SSE2__
    for (;;) {
        Py_ssize_t left = end - s;
        __m128i x, stop;
        int mask;
        if (left <= 0)
            return end;
        if (left < 16 && ((uintptr_t)s & 4095) > 4096 - 16)
            break;
        x = _mm_loadu_si128((const __m128i *)s);
        stop =
            _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(x, _mm_set1_epi8('"')),
                                      _mm_cmpeq_epi8(x, _mm_set1_epi8('\\'))),
                         _mm_cmpeq_epi8(_mm_max_epu8(x, _mm_set1_epi8(0x1F)),
                                        _mm_set1_epi8(0x1F)));
        mask = _mm_movemask_epi8(stop);
        if (left < 16)
            mask &= (1 << left) - 1;
        if (mask != 0)
            return s + __builtin_ctz(mask);
        if (left <= 16)
            return end;
        s += 16;
    }
#endif
    while (end - s >= 8) {
        uint64_t w, stop;
        memcpy(&w, s, 8);
        stop = (HAS_ZERO(w ^ (ONES * '"')) | HAS_ZERO(w ^ (ONES * '\\')) |
                HAS_LESS(w, 0x20));
        if (stop != 0)
            return s + __builtin_ctzll(stop) / 8;
        s += 8;
    }
    while (s < end && *s != '"' && *s != '\\' && (unsigned char)*s >= 0x20)
        s++;
    return s;
}

/* scan_string's string, from s, the first backslash or control character
   in it, or its end where it has no closing quote */
static __attribute__((noinline)) const char *
scan_escaped(parser_t *p, const char *q, const char *s, const char **pstr,
             Py_ssize_t *plen, int *psurrogate)
{
    const char *end = p->end, *run;
    Py_ssize_t n;
    *psurrogate = 0;
    if (s >= end) {
        fail(p, "Unterminated string starting at", q);
        return NULL;
    }
    /* escapes: unescaped into the buffer */
    if (buf_room(p, (s - q) + 64) < 0)
        return NULL;
    memcpy(p->buf, q + 1, s - (q + 1));
    n = s - (q + 1);
    for (;;) {
        unsigned char c;
        run = s;
        s = string_stop(s, end);
        if (buf_room(p, n + (s - run) + 8) < 0)
            return NULL;
        memcpy(p->buf + n, run, s - run);
        n += s - run;
        if (s >= end) {
            fail(p, "Unterminated string starting at", q);
            return NULL;
        }
        c = (unsigned char)*s;
        if (c == '"')
            break;
        if (c < 0x20) {
            fail(p, "Invalid control character at", s);
            return NULL;
        }
        /* a backslash */
        if (s + 1 >= end) {
            fail(p, "Unterminated string starting at", q);
            return NULL;
        }
        c = (unsigned char)s[1];
        switch (c) {
            case '"':
            case '\\':
            case '/':
                p->buf[n++] = (char)c;
                s += 2;
                continue;
            case 'b':
                p->buf[n++] = '\b';
                s += 2;
                continue;
            case 'f':
                p->buf[n++] = '\f';
                s += 2;
                continue;
            case 'n':
                p->buf[n++] = '\n';
                s += 2;
                continue;
            case 'r':
                p->buf[n++] = '\r';
                s += 2;
                continue;
            case 't':
                p->buf[n++] = '\t';
                s += 2;
                continue;
            case 'u': {
                unsigned u, lo;
                if (end - s < 6 || hex4(s + 2, &u) < 0) {
                    fail(p, "Invalid \\uXXXX escape", s + 1);
                    return NULL;
                }
                s += 6;
                if (u >= 0xD800 && u < 0xDC00 && end - s >= 6 &&
                    s[0] == '\\' && s[1] == 'u' && hex4(s + 2, &lo) == 0 &&
                    lo >= 0xDC00 && lo < 0xE000) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    s += 6;
                }
                else if (u >= 0xD800 && u < 0xE000)
                    *psurrogate = 1;
                if (u < 0x80)
                    p->buf[n++] = (char)u;
                else if (u < 0x800) {
                    p->buf[n++] = (char)(0xC0 | (u >> 6));
                    p->buf[n++] = (char)(0x80 | (u & 0x3F));
                }
                else if (u < 0x10000) {
                    p->buf[n++] = (char)(0xE0 | (u >> 12));
                    p->buf[n++] = (char)(0x80 | ((u >> 6) & 0x3F));
                    p->buf[n++] = (char)(0x80 | (u & 0x3F));
                }
                else {
                    p->buf[n++] = (char)(0xF0 | (u >> 18));
                    p->buf[n++] = (char)(0x80 | ((u >> 12) & 0x3F));
                    p->buf[n++] = (char)(0x80 | ((u >> 6) & 0x3F));
                    p->buf[n++] = (char)(0x80 | (u & 0x3F));
                }
                continue;
            }
            default:
                fail(p, "Invalid \\escape", s);
                return NULL;
        }
    }
    *pstr = p->buf;
    *plen = n;
    return s + 1;
}

/* The string whose opening quote is at q: its bytes in *pstr, *plen
   (the input's, or p->buf's where it has escapes), the byte after its
   closing quote returned; NULL with an exception. *psurrogate: whether
   it holds a lone surrogate, written as UTF-8 would be. */
static inline const char *
scan_string(parser_t *p, const char *q, const char **pstr, Py_ssize_t *plen,
            int *psurrogate)
{
    const char *s = string_stop(q + 1, p->end);
    if (s < p->end && *s == '"') {
        *pstr = q + 1;
        *plen = s - (q + 1);
        *psurrogate = 0;
        return s + 1;
    }
    return scan_escaped(p, q, s, pstr, plen, psurrogate);
}

static LeObject *
make_str(const char *s, Py_ssize_t n, int surrogate)
{
    if (surrogate)
        return PyUnicode_DecodeUTF8(s, n, "surrogatepass");
    return LeUnicode_FromStringAndSize(s, n);
}

static const char *
parse_value(parser_t *p, const char *s, LeValue *out);

/* a number starting at s: an int, raw where it fits in 64 bits, or a
   float, raw */
static const char *
parse_number(parser_t *p, const char *s, LeValue *out)
{
    const char *start = s, *end = p->end, *digits;
    int is_float = 0, neg = 0;
    uint64_t v = 0;
    if (*s == '-') {
        neg = 1;
        s++;
    }
    digits = s;
    if (s >= end || *s < '0' || *s > '9') {
        fail(p, "Expecting value", start);
        return NULL;
    }
    if (*s == '0')
        s++;
    else
        while (s < end && *s >= '0' && *s <= '9') {
            v = v * 10 + (uint64_t)(*s - '0');
            s++;
        }
    if (s + 1 < end && *s == '.' && s[1] >= '0' && s[1] <= '9') {
        is_float = 1;
        s += 2;
        while (s < end && *s >= '0' && *s <= '9') s++;
    }
    if (s < end && (*s == 'e' || *s == 'E')) {
        const char *e = s + 1;
        if (e < end && (*e == '+' || *e == '-'))
            e++;
        if (e < end && *e >= '0' && *e <= '9') {
            is_float = 1;
            s = e;
            while (s < end && *s >= '0' && *s <= '9') s++;
        }
    }
    if (!is_float && s - digits <= 18) {
        *out = LeValue_Int64(neg ? -(int64_t)v : (int64_t)v);
        return s;
    }
    {
        char small[64], *text = small;
        Py_ssize_t n = s - start;
        if (n >= (Py_ssize_t)sizeof(small) &&
            (text = PyMem_Malloc(n + 1)) == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        memcpy(text, start, n);
        text[n] = 0;
        if (is_float) {
            double d = PyOS_string_to_double(text, NULL, NULL);
            if (d == -1.0 && PyErr_Occurred())
                s = NULL;
            else
                *out = LeValue_Double(d);
        }
        else {
            LeObject *o = PyLong_FromString(text, NULL, 10);
            if (o == NULL)
                s = NULL;
            else
                *out = LeValue_Object(o);
        }
        if (text != small)
            PyMem_Free(text);
        return s;
    }
}

/* the object whose '{' is at s */
static const char *
parse_object(parser_t *p, const char *s, LeValue *out)
{
    const char *end = p->end, *key;
    Py_ssize_t klen;
    int surrogate, r;
    LeObject *d = p->build ? LeDict_New() : none();
    LeValue v;
    if (d == NULL)
        return NULL;
    s = skip(s + 1, end);
    if (s < end && *s == '}') {
        *out = LeValue_Object(d);
        return s + 1;
    }
    for (;;) {
        if (s >= end || *s != '"') {
            fail(p, "Expecting property name enclosed in double quotes", s);
            goto error;
        }
        if ((s = scan_string(p, s, &key, &klen, &surrogate)) == NULL)
            goto error;
        s = skip(s, end);
        if (s >= end || *s != ':') {
            fail(p, "Expecting ':' delimiter", s);
            goto error;
        }
        s = skip(s + 1, end);
        if (!p->build) {
            if ((s = parse_value(p, s, &v)) == NULL)
                goto error;
            if (v.kind == LE_VALUE_OBJECT)
                Le_DECREF(v.u.o);
            r = 0;
        }
        /* the key's bytes, which a value's string may overwrite in the
           buffer: a key with escapes is made a str first */
        else if (key == p->buf || surrogate) {
            LeObject *k = make_str(key, klen, surrogate);
            if (k == NULL)
                goto error;
            if ((s = parse_value(p, s, &v)) == NULL) {
                Le_DECREF(k);
                goto error;
            }
            if (v.kind == LE_VALUE_OBJECT) {
                r = LeDict_SetItem(d, k, v.u.o);
                Le_DECREF(v.u.o);
            }
            else {
                LeObject *o = LeValue_AsPyObject(v);
                r = o == NULL ? -1 : LeDict_SetItem(d, k, o);
                Py_XDECREF(o);
            }
            Py_DECREF(k);
        }
        else {
            if ((s = parse_value(p, s, &v)) == NULL)
                goto error;
            switch (v.kind) {
                case LE_VALUE_INT64:
                    r = LeDict_SetItemInt64(d, key, klen, v.u.i);
                    break;
                case LE_VALUE_DOUBLE:
                    r = LeDict_SetItemDouble(d, key, klen, v.u.d);
                    break;
                default:
                    r = LeDict_SetItemStringAndSize(d, key, klen, v.u.o);
                    Le_DECREF(v.u.o);
            }
        }
        if (r < 0)
            goto error;
        s = skip(s, end);
        if (s < end && *s == ',') {
            s = skip(s + 1, end);
            continue;
        }
        if (s < end && *s == '}') {
            *out = LeValue_Object(d);
            return s + 1;
        }
        fail(p, "Expecting ',' delimiter", s);
        goto error;
    }
error:
    Le_DECREF(d);
    return NULL;
}

/* the array whose '[' is at s */
static const char *
parse_array(parser_t *p, const char *s, LeValue *out)
{
    const char *end = p->end;
    LeObject *l = p->build ? LeList_New(0) : none();
    LeValue v;
    int r;
    if (l == NULL)
        return NULL;
    s = skip(s + 1, end);
    if (s < end && *s == ']') {
        *out = LeValue_Object(l);
        return s + 1;
    }
    for (;;) {
        if ((s = parse_value(p, s, &v)) == NULL)
            goto error;
        switch (p->build ? v.kind : -1) {
            case -1:
                if (v.kind == LE_VALUE_OBJECT)
                    Le_DECREF(v.u.o);
                r = 0;
                break;
            case LE_VALUE_INT64:
                r = LeList_AppendInt64(l, v.u.i);
                break;
            case LE_VALUE_DOUBLE:
                r = LeList_AppendDouble(l, v.u.d);
                break;
            default:
                r = LeList_Append(l, v.u.o);
                Le_DECREF(v.u.o);
        }
        if (r < 0)
            goto error;
        s = skip(s, end);
        if (s < end && *s == ',') {
            s = skip(s + 1, end);
            continue;
        }
        if (s < end && *s == ']') {
            *out = LeValue_Object(l);
            return s + 1;
        }
        fail(p, "Expecting ',' delimiter", s);
        goto error;
    }
error:
    Le_DECREF(l);
    return NULL;
}

static inline int
word_at(const char *s, const char *end, const char *w, size_t n)
{
    return (size_t)(end - s) >= n && memcmp(s, w, n) == 0;
}

static const char *
constant(LeObject *o, const char *s, LeValue *out)
{
    Py_INCREF(o);
    *out = LeValue_Object(o);
    return s;
}

/* the value at s (whitespace skipped): its end, *out set; NULL with an
   exception */
static const char *
parse_value(parser_t *p, const char *s, LeValue *out)
{
    const char *end = p->end, *str;
    Py_ssize_t len;
    int surrogate;
    LeObject *o;
    if (s >= end) {
        fail(p, "Expecting value", s);
        return NULL;
    }
    switch (*s) {
        case '"':
            if ((s = scan_string(p, s, &str, &len, &surrogate)) == NULL)
                return NULL;
            if (!p->build)
                return constant(Py_None, s, out);
            if ((o = make_str(str, len, surrogate)) == NULL)
                return NULL;
            *out = LeValue_Object(o);
            return s;
        case '{':
        case '[': {
            const char *r;
            if (Py_EnterRecursiveCall(" while decoding a JSON object from a "
                                      "unicode string"))
                return NULL;
            r = *s == '{' ? parse_object(p, s, out) : parse_array(p, s, out);
            Py_LeaveRecursiveCall();
            return r;
        }
        case 'n':
            if (word_at(s, end, "null", 4))
                return constant(Py_None, s + 4, out);
            break;
        case 't':
            if (word_at(s, end, "true", 4))
                return constant(Py_True, s + 4, out);
            break;
        case 'f':
            if (word_at(s, end, "false", 5))
                return constant(Py_False, s + 5, out);
            break;
        case 'N':
            if (word_at(s, end, "NaN", 3)) {
                *out = LeValue_Double(Py_NAN);
                return s + 3;
            }
            break;
        case 'I':
            if (word_at(s, end, "Infinity", 8)) {
                *out = LeValue_Double(Py_HUGE_VAL);
                return s + 8;
            }
            break;
        case '-':
            if (word_at(s, end, "-Infinity", 9)) {
                *out = LeValue_Double(-Py_HUGE_VAL);
                return s + 9;
            }
            return parse_number(p, s, out);
        default:
            if (*s >= '0' && *s <= '9')
                return parse_number(p, s, out);
    }
    fail(p, "Expecting value", s);
    return NULL;
}

static LeValue
run(const LeValue *args, Py_ssize_t nargs, int build)
{
    parser_t p;
    Py_ssize_t n;
    const char *s;
    LeValue v;
    if (nargs != 1) {
        PyErr_SetString(PyExc_TypeError, "loads() takes one argument");
        return LeValue_Error();
    }
    if ((s = LeArg_AsStrView(args[0], &n)) == NULL)
        return LeValue_Error();
    p.start = s;
    p.end = s + n;
    p.doc = args[0].u.o;
    p.buf = NULL;
    p.room = 0;
    p.build = build;
    s = parse_value(&p, skip(s, p.end), &v);
    if (s != NULL && (s = skip(s, p.end)) != p.end) {
        fail(&p, "Extra data", s);
        if (v.kind == LE_VALUE_OBJECT)
            Le_DECREF(v.u.o);
        s = NULL;
    }
    PyMem_Free(p.buf);
    return s == NULL ? LeValue_Error() : v;
}

static LeValue
loads_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    return run(args, nargs, 1);
}

/* the same scan as loads, with nothing built: None */
static LeValue
scan_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    return run(args, nargs, 0);
}

/* the sum walk_le gives o, a value of a loads result, in *total; -1 with
   an exception */
static int
walk_value(LeObject *o, int64_t *total)
{
    PyTypeObject *tp = Le_TYPE(o);
    LeObject *k, *v;
    Py_ssize_t i, n, pos = 0;
    const char *s;
    int64_t x;
    if (tp == &PyDict_Type) {
        while (LeDict_Next(o, &pos, &k, &v))
            if (walk_value(v, total) < 0)
                return -1;
        return 0;
    }
    if (tp == &PyList_Type) {
        if ((n = LeList_Size(o)) < 0)
            return -1;
        for (i = 0; i < n; i++)
            if ((v = LeList_GetItem(o, i)) == NULL || walk_value(v, total) < 0)
                return -1;
        return 0;
    }
    if (tp == &PyUnicode_Type) {
        if ((s = LeObject_AsUTF8AndSize(o, &n)) == NULL)
            return -1;
        /* its length in code points: its bytes less those that continue
           one (10xxxxxx), eight at a time */
        *total += n;
        for (i = 0; i + 8 <= n; i += 8) {
            uint64_t w;
            memcpy(&w, s + i, 8);
            *total -=
                __builtin_popcountll(w & ~(w << 1) & 0x8080808080808080ULL);
        }
        for (; i < n; i++) *total -= ((unsigned char)s[i] & 0xC0) == 0x80;
        return 0;
    }
    if (tp == &PyBool_Type)
        *total += 2;
    else if (tp == &PyFloat_Type)
        *total += 1;
    else if (tp == &PyLong_Type) {
        if ((x = LeObject_AsInt64(o)) == -1 && PyErr_Occurred())
            return -1;
        *total += x;
    }
    else if (o != Py_None) {
        PyErr_Format(PyExc_TypeError, "walk() can't read %s", tp->tp_name);
        return -1;
    }
    return 0;
}

/* walk(o): every value of o, a loads result, read through the readers and
   summed: an int its value, a str its length, a float 1, a bool 2, None 0 */
static LeValue
walk_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    int64_t total = 0;
    LeObject *o;
    if (nargs != 1) {
        PyErr_SetString(PyExc_TypeError, "walk() takes one argument");
        return LeValue_Error();
    }
    if (args[0].kind == LE_VALUE_INT64)
        return args[0];
    if (args[0].kind == LE_VALUE_DOUBLE)
        return LeValue_Int64(1);
    o = args[0].u.o;
    if (walk_value(o, &total) < 0)
        return LeValue_Error();
    return LeValue_Int64(total);
}

LE_PYFUNCTION(loads, loads_le)
LE_PYFUNCTION(scan, scan_le)
LE_PYFUNCTION(walk, walk_le)

static PyMethodDef methods[] = {
    {"loads", (PyCFunction)(void (*)(void))loads, METH_FASTCALL,
     "loads(s): json.loads(s)"},
    {"scan", (PyCFunction)(void (*)(void))scan, METH_FASTCALL,
     "scan(s): loads(s)'s scan, building nothing"},
    {"walk", (PyCFunction)(void (*)(void))walk, METH_FASTCALL,
     "walk(o): the values of o, a loads result, read and summed"},
    {NULL, NULL, 0, NULL},
};

static LeMethodDef le_methods[] = {
    {&methods[0], loads_le},
    {&methods[1], scan_le},
    {&methods[2], walk_le},
    {NULL, NULL},
};

LE_INIT(lejson, le_methods)

static struct PyModuleDef module = {
    PyModuleDef_HEAD_INIT, "lejson", NULL, -1, methods,
};

PyMODINIT_FUNC
PyInit_lejson(void)
{
    return PyModule_Create(&module);
}
