/* Where values become real: lejit._core._realsites() (realsites.h). */
#include "realsites.h"

#if LE_REALSITES
#include "vcompiler.h"
#include "codegen.h"
#include <iencoding.h>
#include "Objects/pobject.h"
#include "Python/pycompiler.h"
#include <dlfcn.h>
#include <execinfo.h>

DEFINEVAR void *psyco_realsite_c_function = NULL;
DEFINEVAR int le_realsite_quiet = 0;

/* the type of the value whose parts are being made real, or NULL */
static PyTypeObject *part_of = NULL;

/* Each site's key is a bytes object of the words below, and its value the
   address of its counter. Keys are bytes, not tuples, as C code may make a
   value real while the garbage collector walks its lists. Never reset: the
   counters live as long as the code that increments them. */
static PyObject *sites = NULL;

enum {
    W_COMPILED,
    W_CODE,
    W_INSTR,
    W_COMPACT,
    W_TYPE,
    W_C_FUNCTION,
    W_PART_OF,
    W_LINKED,
    W_NFRAMES,
    W_FRAMES
};
#define MAX_FRAMES 10

/* the return addresses of the C code that made the value real, past the
   'skip' innermost, as a file (dladdr's name, which lives as long as the
   file is loaded) and an offset in it; the walk ends at the first address
   no file maps: compiled code, or the interpreter's JIT */
static int
c_frames(long *w, int skip)
{
    void *bt[MAX_FRAMES + 4];
    int n = backtrace(bt, MAX_FRAMES + skip), i, k = 0;
    for (i = skip; i < n; i++) {
        Dl_info info;
        if (!dladdr(bt[i], &info) || info.dli_fname == NULL) {
            w[2 * k] = 0;
            w[2 * k + 1] = 0;
            k++;
            break;
        }
        w[2 * k] = (long)info.dli_fname;
        w[2 * k + 1] = (long)((char *)bt[i] - (char *)info.dli_fbase);
        k++;
    }
    return k;
}

static long *
counter(long *w)
{
    PyObject *key, *c;
    long *p = NULL;
    PyObject *et, *ev, *tb;
    PyErr_Fetch(&et, &ev, &tb);
    if (sites == NULL && (sites = PyDict_New()) == NULL)
        goto done;
    key = PyBytes_FromStringAndSize(
        (char *)w, (W_FRAMES + 2 * w[W_NFRAMES]) * sizeof(long));
    if (key == NULL)
        goto done;
    c = PyDict_GetItem(sites, key);
    if (c != NULL)
        p = PyLong_AsVoidPtr(c);
    else if ((p = PyMem_Calloc(1, sizeof(long))) != NULL) {
        /* what the report names stays alive */
        Py_XINCREF((PyObject *)w[W_CODE]);
        Py_XINCREF((PyObject *)w[W_TYPE]);
        Py_XINCREF((PyObject *)w[W_PART_OF]);
        c = PyLong_FromVoidPtr(p);
        if (c == NULL || PyDict_SetItem(sites, key, c) < 0)
            p = NULL;
        Py_XDECREF(c);
    }
    Py_DECREF(key);
done:
    PyErr_Clear();
    PyErr_Restore(et, ev, tb);
    return p;
}

/* 'mov r11, &counter; inc qword [r11]', with the flags saved first; R11 is
   never allocated */
static void
emit_count(PsycoObject *po, long *c)
{
    BEGIN_CODE
    NEED_CC();
    code[0] = 0x49;
    code[1] = 0xBB;
    *(long *)(code + 2) = (long)c;
    code[10] = 0x49;
    code[11] = 0xFF;
    code[12] = 0x03;
    code += 13;
    END_CODE
}

DEFINEFN bool
psyco_realsite_compute(PsycoObject *po, vinfo_t *vi)
{
    source_virtual_t *sv = VirtualTime_Get(vi->source);
    PyTypeObject *tp = NULL, *outer = part_of;
    void *c_function = psyco_realsite_c_function;
    bool counted = vi->array->count > iOB_TYPE &&
                   sv != &psyco_vsource_not_important &&
                   psyco_frame_word_index(vi) < 0;
    bool ok;
    if (counted) {
        long w[W_FRAMES + 2 * MAX_FRAMES], *c;
        vinfo_t *t = vi->array->items[iOB_TYPE];
        if (t != NULL && is_compiletime(t->source))
            tp = (PyTypeObject *)CompileTime_Get(t->source)->value;
        w[W_COMPILED] = 1;
        w[W_CODE] = (long)po->pr.co;
        w[W_INSTR] = po->pr.next_instr & ~NEXT_INSTR_POP;
        w[W_COMPACT] = sv == &psyco_compact_instance;
        w[W_TYPE] = (long)tp;
        w[W_C_FUNCTION] = outer ? 0 : (long)c_function;
        w[W_PART_OF] = (long)outer;
        w[W_LINKED] = 0;
        w[W_NFRAMES] = c_frames(w + W_FRAMES, 1);
        c = counter(w);
        if (c != NULL)
            emit_count(po, c);
    }
    part_of = tp != NULL ? tp : outer;
    psyco_realsite_c_function = NULL;
    ok = sv->compute_fn(po, vi);
    part_of = outer;
    psyco_realsite_c_function = c_function;
    return ok;
}

DEFINEFN void
le_realsite_runtime(PyObject *made, const char *form, int linked)
{
    long w[W_FRAMES + 2 * MAX_FRAMES], *c;
    w[W_COMPILED] = 0;
    w[W_CODE] = 0;
    w[W_INSTR] = 0;
    w[W_COMPACT] = form[0] == 'c';
    w[W_TYPE] = (long)Py_TYPE(made);
    w[W_C_FUNCTION] = 0;
    w[W_PART_OF] = 0;
    w[W_LINKED] = linked;
    w[W_NFRAMES] = c_frames(w + W_FRAMES, 2);
    c = counter(w);
    if (c != NULL)
        (*c)++;
}

static PyObject *
c_address(long file, long offset)
{
    if (file == 0)
        return Py_BuildValue("(Ol)", Py_None, 0L);
    return Py_BuildValue("(sl)", (const char *)file, offset);
}

/* [(code or None, instruction, 'virtual' or 'compact', type or None,
     C function as (file, offset) or None, part of type or None, linked,
     ((file, offset), ...) the compiler's or C code's return addresses,
     count)] */
DEFINEFN PyObject *
le_realsites(PyObject *self, PyObject *unused)
{
    PyObject *r = PyList_New(0), *key, *value;
    Py_ssize_t pos = 0;
    if (r == NULL || sites == NULL)
        return r;
    while (PyDict_Next(sites, &pos, &key, &value)) {
        long *w = (long *)PyBytes_AS_STRING(key);
        long *c = PyLong_AsVoidPtr(value);
        PyObject *frames = PyTuple_New(w[W_NFRAMES]), *fn, *row;
        Dl_info info;
        int i;
        if (frames == NULL)
            goto error;
        for (i = 0; i < w[W_NFRAMES]; i++) {
            PyObject *f =
                c_address(w[W_FRAMES + 2 * i], w[W_FRAMES + 2 * i + 1]);
            if (f == NULL) {
                Py_DECREF(frames);
                goto error;
            }
            PyTuple_SET_ITEM(frames, i, f);
        }
        if (w[W_C_FUNCTION] && dladdr((void *)w[W_C_FUNCTION], &info) &&
            info.dli_fname != NULL)
            fn = c_address((long)info.dli_fname,
                           w[W_C_FUNCTION] - (long)info.dli_fbase);
        else {
            fn = Py_None;
            Py_INCREF(fn);
        }
        row = Py_BuildValue("(OlsOOOlNl)",
                            w[W_CODE] ? (PyObject *)w[W_CODE] : Py_None,
                            w[W_INSTR], w[W_COMPACT] ? "compact" : "virtual",
                            w[W_TYPE] ? (PyObject *)w[W_TYPE] : Py_None, fn,
                            w[W_PART_OF] ? (PyObject *)w[W_PART_OF] : Py_None,
                            w[W_LINKED], frames, *c);
        Py_DECREF(fn);
        if (row == NULL || PyList_Append(r, row) < 0) {
            Py_XDECREF(row);
            goto error;
        }
        Py_DECREF(row);
    }
    return r;
error:
    Py_DECREF(r);
    return NULL;
}
#endif
