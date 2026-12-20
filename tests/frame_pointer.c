#define _GNU_SOURCE
#include <Python.h>
#include <dlfcn.h>
#include <string.h>

typedef struct frame {
    struct frame *caller;
    void *return_address;
} frame_t;

/* Follow the frame pointer out of the compiled code that called us, and
   return the name of the file it leads to */
static PyObject *
add(PyObject *left, PyObject *right)
{
    frame_t *frame = __builtin_frame_address(0);
    Dl_info info;
    if (!dladdr(frame->caller->return_address, &info)) {
        Py_RETURN_NONE;
    }
    return PyUnicode_FromString(strrchr(info.dli_fname, '/') + 1);
}

static PyNumberMethods number_methods = {.nb_add = add};

static PyTypeObject Caller_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "Caller",
    .tp_basicsize = sizeof(PyObject),
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_as_number = &number_methods,
};

PyObject *
new_caller(void)
{
    if (PyType_Ready(&Caller_Type) < 0) {
        return NULL;
    }
    return PyObject_New(PyObject, &Caller_Type);
}
