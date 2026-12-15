/* The functions tests/jit/cases/capi_*.py call: each part of LeJIT's
   experimental C API (src/include/lejit_capi.h), the same with LeJIT as
   without it */
#include "lejit_capi.h"
#include <math.h>

#define CHECK(x)        \
    do {                \
        if ((x) < 0)    \
            goto error; \
    } while (0)

/* point(x, y): {'x': x, 'y': y}, floats stored raw */
static LeValue
point_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    double x = LeArg_AsDouble(args[0]), y;
    LeObject *d;
    if (x == -1.0 && PyErr_Occurred())
        return LeValue_Error();
    y = LeArg_AsDouble(args[1]);
    if (y == -1.0 && PyErr_Occurred())
        return LeValue_Error();
    if ((d = LeDict_New()) == NULL)
        return LeValue_Error();
    CHECK(LeDict_SetItemDouble(d, "x", 1, x));
    CHECK(LeDict_SetItemDouble(d, "y", 1, y));
    return LeValue_Object(d);
error:
    Le_DECREF(d);
    return LeValue_Error();
}

/* norm2(x, y): x * x + y * y, a raw double */
static LeValue
norm2_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    double x = LeArg_AsDouble(args[0]), y = LeArg_AsDouble(args[1]);
    if (PyErr_Occurred())
        return LeValue_Error();
    return LeValue_Double(x * x + y * y);
}

/* incr(i): i + 1, a raw int */
static LeValue
incr_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    int64_t i = LeArg_AsInt64(args[0]);
    if (i == -1 && PyErr_Occurred())
        return LeValue_Error();
    return LeValue_Int64(i + 1);
}

/* fail(msg): ValueError(msg) */
static LeValue
fail_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    PyObject *msg = LeArg_AsPyObject(args[0]);
    if (msg != NULL) {
        PyErr_SetObject(PyExc_ValueError, msg);
        Py_DECREF(msg);
    }
    return LeValue_Error();
}

/* silent(): fails with no exception set */
static LeValue
silent_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    return LeValue_Error();
}

/* rows(n): n dicts of one site, each with an int, a str, a float, a list
   of ints, a bool and None */
static LeValue
rows_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    int64_t i, n = LeArg_AsInt64(args[0]);
    LeObject *rows, *d = NULL, *v = NULL;
    if (n == -1 && PyErr_Occurred())
        return LeValue_Error();
    if ((rows = LeList_New(0)) == NULL)
        return LeValue_Error();
    for (i = 0; i < n; i++) {
        char name[32];
        int len = snprintf(name, sizeof(name), "row%d", (int)i);
        if ((d = LeDict_New()) == NULL)
            goto error;
        CHECK(LeDict_SetItemInt64(d, "id", 2, i));
        if ((v = LeUnicode_FromStringAndSize(name, len)) == NULL)
            goto error;
        CHECK(LeDict_SetItemString(d, "name", v));
        Le_DECREF(v);
        v = NULL;
        CHECK(LeDict_SetItemDouble(d, "score", 5, i / 2.0));
        if ((v = LeList_New(0)) == NULL)
            goto error;
        CHECK(LeList_AppendInt64(v, i));
        CHECK(LeList_AppendInt64(v, i + 1));
        CHECK(LeDict_SetItemString(d, "tags", v));
        Le_DECREF(v);
        v = NULL;
        CHECK(LeDict_SetItemString(d, "ok", (i & 1) ? Py_True : Py_False));
        CHECK(LeDict_SetItemString(d, "none", Py_None));
        CHECK(LeList_Append(rows, d));
        Le_DECREF(d);
        d = NULL;
    }
    return LeValue_Object(rows);
error:
    Le_XDECREF(v);
    Le_XDECREF(d);
    Le_DECREF(rows);
    return LeValue_Error();
}

/* keep(v): ({'v': v}, [v]), v stored as an object */
static LeValue
keep_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    PyObject *v = LeArg_AsPyObject(args[0]), *t;
    LeObject *d = NULL, *l = NULL;
    if (v == NULL)
        return LeValue_Error();
    if ((d = LeDict_New()) == NULL || LeDict_SetItemString(d, "v", v) < 0 ||
        (l = LeList_New(0)) == NULL || LeList_Append(l, v) < 0)
        goto error;
    Py_DECREF(v);
    /* a tuple is old C code: its items are made real */
    t = Py_BuildValue("(NN)", LeObject_AsPyObject(d), LeObject_AsPyObject(l));
    Le_DECREF(d);
    Le_DECREF(l);
    return LeValue_Object(t);
error:
    Py_DECREF(v);
    Le_XDECREF(d);
    Le_XDECREF(l);
    return LeValue_Error();
}

/* shown(n): repr() of rows(n), made real for C code that knows only
   CPython's API */
static LeValue
shown_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    LeValue rows = rows_le(self, args, nargs);
    PyObject *real, *r;
    if (rows.kind == LE_VALUE_ERROR)
        return rows;
    real = LeObject_AsPyObject(rows.u.o);
    Le_DECREF(rows.u.o);
    if (real == NULL)
        return LeValue_Error();
    r = PyObject_Repr(real);
    Py_DECREF(real);
    return LeValue_Object(r);
}

/* keyed(k, v): {k: v, 'n': 1.5}, k any key */
static LeValue
keyed_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    PyObject *k = LeArg_AsPyObject(args[0]), *v = LeArg_AsPyObject(args[1]);
    LeObject *d = NULL;
    if (k == NULL || v == NULL || (d = LeDict_New()) == NULL ||
        LeDict_SetItem(d, k, v) < 0 ||
        LeDict_SetItemDouble(d, "n", 1, 1.5) < 0) {
        Py_XDECREF(k);
        Py_XDECREF(v);
        Le_XDECREF(d);
        return LeValue_Error();
    }
    Py_DECREF(k);
    Py_DECREF(v);
    return LeValue_Object(d);
}

/* mixed(): a list given an int, a float, a NaN and a str, and one given
   floats only */
static LeValue
mixed_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    LeObject *a = LeList_New(0), *b = NULL, *s = NULL, *t;
    if (a == NULL)
        return LeValue_Error();
    if (LeList_AppendInt64(a, 7) < 0 || LeList_AppendDouble(a, 0.5) < 0 ||
        LeList_AppendDouble(a, Py_NAN) < 0 ||
        (s = LeUnicode_FromStringAndSize("é!", 3)) == NULL ||
        LeList_Append(a, s) < 0 || (b = LeList_New(0)) == NULL ||
        LeList_AppendDouble(b, 1.25) < 0 || LeList_AppendDouble(b, -2.0) < 0 ||
        (t = LeList_New(0)) == NULL)
        goto error;
    Le_DECREF(s);
    s = NULL;
    if (LeList_Append(t, a) < 0 || LeList_Append(t, b) < 0) {
        Le_DECREF(t);
        goto error;
    }
    Le_DECREF(a);
    Le_DECREF(b);
    return LeValue_Object(t);
error:
    Le_XDECREF(s);
    Le_XDECREF(b);
    Le_DECREF(a);
    return LeValue_Error();
}

/* The block readers. A value read is borrowed: given back as a new
   reference (a raw number as itself). */
static LeValue
give(LeObject *v)
{
    if (v == NULL)
        return LeValue_Error();
    Le_INCREF(v);
    return LeValue_Object(v);
}

/* get(d, k): d[k] */
static LeValue
get_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    PyObject *k = LeArg_AsPyObject(args[1]);
    LeValue r;
    if (k == NULL)
        return LeValue_Error();
    r = give(LeDict_GetItem(args[0].u.o, k));
    Py_DECREF(k);
    return r;
}

/* gets(d, k): d[k], k a str read as bytes */
static LeValue
gets_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    Py_ssize_t n;
    const char *k = LeObject_AsUTF8AndSize(args[1].u.o, &n);
    if (k == NULL)
        return LeValue_Error();
    return give(LeDict_GetItemStringAndSize(args[0].u.o, k, n));
}

/* sumxy(d): d['x'] + d['y'] as floats, a failed read passed on */
static LeValue
sumxy_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    double x = LeObject_AsDouble(LeDict_GetItemString(args[0].u.o, "x")), y;
    if (x == -1.0 && PyErr_Occurred())
        return LeValue_Error();
    y = LeObject_AsDouble(LeDict_GetItemString(args[0].u.o, "y"));
    if (y == -1.0 && PyErr_Occurred())
        return LeValue_Error();
    return LeValue_Double(x + y);
}

/* items(d): [(k, v), ...] by LeDict_Next, a real list */
static LeValue
items_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    LeObject *k, *v;
    Py_ssize_t pos = 0;
    PyObject *out = PyList_New(0), *rk, *rv, *t;
    if (out == NULL)
        return LeValue_Error();
    while (LeDict_Next(args[0].u.o, &pos, &k, &v)) {
        rk = LeObject_AsPyObject(k);
        rv = LeObject_AsPyObject(v);
        t = rk == NULL || rv == NULL ? NULL : PyTuple_Pack(2, rk, rv);
        Py_XDECREF(rk);
        Py_XDECREF(rv);
        if (t == NULL || PyList_Append(out, t) < 0) {
            Py_XDECREF(t);
            Py_DECREF(out);
            return LeValue_Error();
        }
        Py_DECREF(t);
    }
    if (PyErr_Occurred()) {
        Py_DECREF(out);
        return LeValue_Error();
    }
    return LeValue_Object(out);
}

/* nth(l, i): l[i] */
static LeValue
nth_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    int64_t i = LeArg_AsInt64(args[1]);
    if (i == -1 && PyErr_Occurred())
        return LeValue_Error();
    return give(LeList_GetItem(args[0].u.o, (Py_ssize_t)i));
}

/* size(l): len(l) */
static LeValue
size_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    Py_ssize_t n = LeList_Size(args[0].u.o);
    if (n == -1 && PyErr_Occurred())
        return LeValue_Error();
    return LeValue_Int64(n);
}

/* conv(l, i): of o = l[i], (LeObject_AsDouble(o), LeObject_AsInt64(o),
   LeObject_AsUTF8AndSize(o), o's type name), each an error's type name
   where it fails */
static PyObject *
failed(void)
{
    PyObject *type, *value, *tb, *r;
    PyErr_Fetch(&type, &value, &tb);
    r = PyUnicode_FromString(((PyTypeObject *)type)->tp_name);
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(tb);
    return r;
}

static LeValue
conv_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    LeObject *o;
    Py_ssize_t n;
    double d;
    int64_t i = LeArg_AsInt64(args[1]);
    const char *s;
    PyObject *a, *b, *c;
    if ((i == -1 && PyErr_Occurred()) ||
        (o = LeList_GetItem(args[0].u.o, (Py_ssize_t)i)) == NULL)
        return LeValue_Error();
    d = LeObject_AsDouble(o);
    a = d == -1.0 && PyErr_Occurred() ? failed() : PyFloat_FromDouble(d);
    i = LeObject_AsInt64(o);
    b = i == -1 && PyErr_Occurred() ? failed() : PyLong_FromLongLong(i);
    s = LeObject_AsUTF8AndSize(o, &n);
    c = s == NULL ? failed() : PyUnicode_DecodeUTF8(s, n, NULL);
    return LeValue_Object(
        Py_BuildValue("(NNNs)", a, b, c, Le_TYPE(o)->tp_name));
}

/* missing(): each reader given NULL, which leaves the exception */
static LeValue
missing_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    LeObject *v = LeDict_GetItemString(args[0].u.o, "absent");
    int64_t i = LeObject_AsInt64(v);
    if (v != NULL || i != -1 || !PyErr_Occurred())
        return LeValue_Object(PyUnicode_FromString("no error"));
    return LeValue_Error();
}

/* add(d, n): d['added'] = n, an argument changed, d returned */
static LeValue
add_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    int64_t n = LeArg_AsInt64(args[1]);
    if ((n == -1 && PyErr_Occurred()) ||
        LeDict_SetItemInt64(args[0].u.o, "added", 5, n) < 0)
        return LeValue_Error();
    return give(args[0].u.o);
}

/* copy(d): a new dict of d's items, read and stored as they are (raw
   numbers raw) */
static LeValue
copy_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    LeObject *k, *v, *d = LeDict_New();
    Py_ssize_t pos = 0;
    if (d == NULL)
        return LeValue_Error();
    while (LeDict_Next(args[0].u.o, &pos, &k, &v))
        if (LeDict_SetItem(d, k, v) < 0) {
            Le_DECREF(d);
            return LeValue_Error();
        }
    return LeValue_Object(d);
}

/* call(f, x): (f(x), a dict made after the call), f called by
   LeObject_Call in real mode, the mode put back after it */
static LeValue
call_le(LeObject *self, const LeValue *args, Py_ssize_t nargs)
{
    PyObject *x = LeArg_AsPyObject(args[1]), *t, *r;
    LeObject *d;
    if (x == NULL)
        return LeValue_Error();
    t = PyTuple_Pack(1, x);
    Py_DECREF(x);
    if (t == NULL)
        return LeValue_Error();
    r = LeObject_Call(args[0].u.o, t, NULL);
    Py_DECREF(t);
    if (r == NULL)
        return LeValue_Error();
    if ((d = LeDict_New()) == NULL ||
        LeDict_SetItemDouble(d, "after", 5, 1.5) < 0 ||
        LeDict_SetItemString(d, "r", r) < 0) {
        Py_DECREF(r);
        Le_XDECREF(d);
        return LeValue_Error();
    }
    Py_DECREF(r);
    return LeValue_Object(d);
}

LE_PYFUNCTION(point, point_le)
LE_PYFUNCTION(norm2, norm2_le)
LE_PYFUNCTION(incr, incr_le)
LE_PYFUNCTION(fail, fail_le)
LE_PYFUNCTION(silent, silent_le)
LE_PYFUNCTION(rows, rows_le)
LE_PYFUNCTION(keep, keep_le)
LE_PYFUNCTION(shown, shown_le)
LE_PYFUNCTION(keyed, keyed_le)
LE_PYFUNCTION(mixed, mixed_le)
LE_PYFUNCTION(get, get_le)
LE_PYFUNCTION(gets, gets_le)
LE_PYFUNCTION(sumxy, sumxy_le)
LE_PYFUNCTION(items, items_le)
LE_PYFUNCTION(nth, nth_le)
LE_PYFUNCTION(size, size_le)
LE_PYFUNCTION(conv, conv_le)
LE_PYFUNCTION(missing, missing_le)
LE_PYFUNCTION(add, add_le)
LE_PYFUNCTION(copy, copy_le)
LE_PYFUNCTION(call, call_le)

#define DEF(name, n) \
    {#name, (PyCFunction)(void (*)(void))name, METH_FASTCALL, NULL}
static PyMethodDef methods[] = {
    DEF(point, 2),  DEF(norm2, 2),         DEF(incr, 1), DEF(fail, 1),
    DEF(silent, 0), DEF(rows, 1),          DEF(keep, 1), DEF(shown, 1),
    DEF(keyed, 2),  DEF(mixed, 0),         DEF(get, 2),  DEF(gets, 2),
    DEF(sumxy, 1),  DEF(items, 1),         DEF(nth, 2),  DEF(size, 1),
    DEF(conv, 2),   DEF(missing, 1),       DEF(add, 2),  DEF(copy, 1),
    DEF(call, 2),   {NULL, NULL, 0, NULL},
};

static LeMethodDef le_methods[] = {
    {&methods[0], point_le},  {&methods[1], norm2_le},
    {&methods[2], incr_le},   {&methods[3], fail_le},
    {&methods[4], silent_le}, {&methods[5], rows_le},
    {&methods[6], keep_le},   {&methods[7], shown_le},
    {&methods[8], keyed_le},  {&methods[9], mixed_le},
    {&methods[10], get_le},   {&methods[11], gets_le},
    {&methods[12], sumxy_le}, {&methods[13], items_le},
    {&methods[14], nth_le},   {&methods[15], size_le},
    {&methods[16], conv_le},  {&methods[17], missing_le},
    {&methods[18], add_le},   {&methods[19], copy_le},
    {&methods[20], call_le},  {NULL, NULL},
};

LE_INIT(capitest, le_methods)

static struct PyModuleDef module = {
    PyModuleDef_HEAD_INIT, "capitest", NULL, -1, methods,
};

PyMODINIT_FUNC
PyInit_capitest(void)
{
    return PyModule_Create(&module);
}
