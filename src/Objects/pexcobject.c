/*
 * Virtual exception instances, so that an exception raised and caught in
 * compiled code is made only if something looks at it (pexcobject.h).
 *
 * A call of a plain exception class (PsycoException_Plain) makes one; a
 * raise of it is a pseudo-exception whose value is it (pycompiler.c), and
 * a handler that catches it keeps it on its stack. Made real, it is what
 * CPython would have made by then: the class called with the arguments,
 * then its cause, context and traceback set as raise and catch set them.
 */
#include "pexcobject.h"
#include "ptupleobject.h"
#include "../mechanisms/exc.h"
#include "../initialize.h"

DEFINEVAR source_virtual_t psyco_computed_exception;

/* PyErr_SetObject's context chaining (3.12 errors.c:_PyErr_SetObject):
   'context' becomes value's context, after the link back to value in its
   own chain is cut, so that no cycle is made */
static void
exc_chain(PyObject *value, PyObject *context)
{
    PyObject *o = context, *next;
    PyObject *slow_o = o; /* Floyd's cycle detection */
    int slow_update_toggle = 0;
    if (context == value)
        return;
    while ((next = PyException_GetContext(o)) != NULL) {
        Py_DECREF(next);
        if (next == value) {
            PyException_SetContext(o, NULL);
            break;
        }
        o = next;
        if (o == slow_o)
            break; /* a cycle already there: all of it was checked */
        if (slow_update_toggle) {
            slow_o = PyException_GetContext(slow_o);
            Py_DECREF(slow_o);
        }
        slow_update_toggle = !slow_update_toggle;
    }
    Py_INCREF(context);
    PyException_SetContext(value, context);
}

DEFINEFN
PyObject *
cimpl_handled_now(void)
{
    PyObject *type, *value, *tb;
    le_exc_info_topmost(PyThreadState_GET(), &type, &value, &tb);
    if (value == NULL)
        value = Py_None;
    Py_INCREF(value);
    return value;
}

/* PyObject_GenericGetAttr's message for a missing attribute: the
   longest type name it shows; and whether PyObject_GetAttr gives the
   error its name and obj (found by asking CPython, psy_excobject_init) */
static int attr_msg_width = 50;
static bool attr_context_set;
static PyObject *s_name, *s_obj;

/* the AttributeError's arguments, as PyObject_GenericGetAttr formats them */
static PyObject *
attr_args(PyObject *name, PyObject *obj)
{
    PyObject *msg = PyUnicode_FromFormat(
        attr_msg_width == 50 ? "'%.50s' object has no attribute '%U'"
                             : "'%.100s' object has no attribute '%U'",
        Py_TYPE(obj)->tp_name, name);
    PyObject *args;
    if (msg == NULL)
        return NULL;
    args = PyTuple_Pack(1, msg);
    Py_DECREF(msg);
    return args;
}

/* the items set on the exception 'value' just made; NULL on error */
static PyObject *
exc_finish(PyObject *value, PyObject *cause, PyObject *context, PyObject *tb)
{
    if (value == NULL)
        return NULL;
    if (cause != NULL) {
        /* None: 'from None', no cause and the context suppressed */
        if (cause == Py_None)
            cause = NULL;
        Py_XINCREF(cause);
        PyException_SetCause(value, cause);
    }
    if (context == (PyObject *)LE_EXC_CONTEXT_NOW) {
        PyObject *now = cimpl_handled_now();
        if (now != Py_None)
            exc_chain(value, now);
        Py_DECREF(now);
    }
    else if (context != NULL && context != Py_None)
        exc_chain(value, context);
    if (tb != NULL && tb != Py_None)
        PyException_SetTraceback(value, tb);
    return value;
}

/* the class called with 'args': type_call's two steps, as the class's
   vectorcall would do them, with the tuple made only once */
static PyObject *
exc_new(PyTypeObject *tp, PyObject *args)
{
    PyObject *value = tp->tp_new(tp, args, NULL);
    if (value != NULL && tp->tp_init(value, args, NULL) < 0)
        Py_CLEAR(value);
    return value;
}

/* the instance made: the class called, then the items set on it */
static PyObject *
cimpl_exc_make(PyObject *type, PyObject *args, PyObject *cause,
               PyObject *context, PyObject *tb)
{
    return exc_finish(exc_new((PyTypeObject *)type, args), cause, context, tb);
}

/* PyObject_GetAttr's AttributeError for 'obj' without 'name' made */
static PyObject *
cimpl_exc_make_attr(PyObject *name, PyObject *obj, PyObject *cause,
                    PyObject *context, PyObject *tb)
{
    PyObject *args = attr_args(name, obj), *value;
    if (args == NULL)
        return NULL;
    value = exc_new((PyTypeObject *)PyExc_AttributeError, args);
    Py_DECREF(args);
    if (value != NULL && attr_context_set &&
        (PyObject_SetAttr(value, s_name, name) < 0 ||
         PyObject_SetAttr(value, s_obj, obj) < 0))
        Py_CLEAR(value);
    return exc_finish(value, cause, context, tb);
}

static bool
compute_exception(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *zero = psyco_vi_Zero();
    vinfo_t *items[EXC_TOTAL];
    vinfo_t *newobj;
    int i;
    for (i = iEXC_CAUSE; i < EXC_TOTAL; i++)
        items[i] = v->array->items[i] != NULL ? v->array->items[i] : zero;
    if (v->array->items[iEXC_ATTR_NAME] != NULL)
        newobj = psyco_generic_call(
            po, cimpl_exc_make_attr, CfCommonNewRefPyObject | CfNoPython,
            "vvvvv", items[iEXC_ATTR_NAME], items[iEXC_ATTR_OBJ],
            items[iEXC_CAUSE], items[iEXC_CONTEXT], items[iEXC_TRACEBACK]);
    else
        newobj = psyco_generic_call(
            po, cimpl_exc_make, CfCommonNewRefPyObject | CfNoPython, "vvvvv",
            v->array->items[iOB_TYPE], v->array->items[iEXC_ARGS],
            items[iEXC_CAUSE], items[iEXC_CONTEXT], items[iEXC_TRACEBACK]);
    vinfo_decref(zero, po);
    if (newobj == NULL)
        return false;
    /* the type stays known */
    vinfo_array_shrink(po, v, iEXC_ARGS);
    vinfo_move(po, v, newobj);
    return true;
}

DEFINEFN
void
PsycoException_SetItem(PsycoObject *po, vinfo_t *v, int i, vinfo_t *x)
{
    vinfo_t *old = v->array->items[i];
    v->array->items[i] = x;
    vinfo_xdecref(old, po);
}

/* the __init__s that only store what they are given (positional
   arguments only) */
static bool
init_plain(initproc init)
{
    return init == ((PyTypeObject *)PyExc_BaseException)->tp_init ||
           init == ((PyTypeObject *)PyExc_StopIteration)->tp_init ||
           init == ((PyTypeObject *)PyExc_AttributeError)->tp_init ||
           init == ((PyTypeObject *)PyExc_NameError)->tp_init;
}

DEFINEFN
int
PsycoException_Plain(PsycoObject *po, PyTypeObject *tp)
{
    void *slot;
    if (!PyExceptionClass_Check((PyObject *)tp) ||
        Py_TYPE(tp) != &PyType_Type || tp->tp_del != NULL)
        return 0;
    switch (Psyco_TypeSlot(po, tp, &tp->tp_new, &slot)) {
        case 1:
            break;
        case 0:
            return 0;
        default:
            return -1;
    }
    if (slot != (void *)((PyTypeObject *)PyExc_BaseException)->tp_new)
        return 0;
    switch (Psyco_TypeSlot(po, tp, &tp->tp_init, &slot)) {
        case 1:
            break;
        case 0:
            return 0;
        default:
            return -1;
    }
    if (!init_plain((initproc)slot))
        return 0;
    switch (Psyco_TypeSlot(po, tp, &tp->tp_finalize, &slot)) {
        case 1:
            break;
        case 0:
            return 0;
        default:
            return -1;
    }
    return slot == NULL;
}

DEFINEFN
vinfo_t *
PsycoException_New(PsycoObject *po, vinfo_t *vtype, vinfo_t *args)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_computed_exception));
    source_known_t *sk = CompileTime_Get(vtype->source);
    long flags = SkFlagFixed | (sk->refcount1_flags & SkFlagPyObj);
    v->array = array_new(EXC_TOTAL);
    /* fixed: a merge point must never make the class run-time */
    if (flags & SkFlagPyObj)
        Py_INCREF((PyObject *)sk->value);
    v->array->items[iOB_TYPE] =
        vinfo_new(CompileTime_NewSk(sk_new(sk->value, flags)));
    vinfo_incref(args);
    v->array->items[iEXC_ARGS] = args;
    return v;
}

DEFINEFN
void
PsycoException_RaiseAttr(PsycoObject *po, vinfo_t *obj, vinfo_t *name)
{
    vinfo_t *inst = vinfo_new(VirtualTime_New(&psyco_computed_exception));
    inst->array = array_new(EXC_TOTAL);
    inst->array->items[iOB_TYPE] = vinfo_new(
        CompileTime_NewSk(sk_new((long)PyExc_AttributeError, SkFlagFixed)));
    vinfo_incref(name);
    inst->array->items[iEXC_ATTR_NAME] = name;
    vinfo_incref(obj);
    inst->array->items[iEXC_ATTR_OBJ] = obj;
    PsycoException_Raise(po, inst);
}

/* what PyObject_GetAttr gives for a missing attribute of an instance of
   a class with a name of 60 characters */
static void
attr_error_probe(void)
{
    PyObject *cls, *inst, *t, *v, *tb, *n, *s;
    char name[61];
    memset(name, 'n', 60);
    name[60] = 0;
    s_name = PyUnicode_InternFromString("name");
    s_obj = PyUnicode_InternFromString("obj");
    cls = PyObject_CallFunction((PyObject *)&PyType_Type, "s(O){}", name,
                                (PyObject *)&PyBaseObject_Type);
    inst = cls != NULL ? PyObject_CallFunctionObjArgs(cls, NULL) : NULL;
    if (inst != NULL && PyObject_GetAttrString(inst, "missing") == NULL &&
        PyErr_ExceptionMatches(PyExc_AttributeError)) {
        PyErr_Fetch(&t, &v, &tb);
        PyErr_NormalizeException(&t, &v, &tb);
        s = v != NULL ? PyObject_Str(v) : NULL;
        if (s != NULL && PyUnicode_GET_LENGTH(s) > 90)
            attr_msg_width = 100;
        Py_XDECREF(s);
        n = v != NULL ? PyObject_GetAttr(v, s_name) : NULL;
        attr_context_set = n != NULL && n != Py_None;
        Py_XDECREF(n);
        Py_XDECREF(t);
        Py_XDECREF(v);
        Py_XDECREF(tb);
    }
    PyErr_Clear();
    Py_XDECREF(inst);
    /* cls is held for good: a class is in reference cycles, which freeing
       it would leave to the user's next gc.collect() */
}

INITIALIZATIONFN
void
psy_excobject_init(void)
{
    attr_error_probe();
    /* mutable, and made real across calls */
    INIT_SVIRTUAL_NOCALL(psyco_computed_exception, compute_exception, 4);
}
