#include "pobject.h"
#include "../pycodegen.h"
#include "pboolobject.h"

PyTypeObject *
Psyco_NeedType(CompilerState *state, Value *value)
{
    if (is_compiletime(value->source)) {
        /* optimization for the type of a known object */
        PyObject *o = (PyObject *)CompileTime_Get(value->source)->value;
        return o->ob_type;
    }
    else {
        Value *vtp = psyco_get_const(state, value, OB_type);
        if (vtp == NULL) {
            return NULL;
        }
        return (PyTypeObject *)psyco_pyobj_atcompiletime(state, vtp);
    }
}

PyTypeObject *
Psyco_KnownType(Value *value)
{
    if (is_compiletime(value->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(value->source)->value;
        return o->ob_type;
    }
    else {
        Value *vtp = Value_GetItem(value, iOB_TYPE);
        if (vtp != NULL && is_compiletime(vtp->source)) {
            return (PyTypeObject *)CompileTime_Get(vtp->source)->value;
        }
        else {
            return NULL;
        }
    }
}

Value *
PsycoObject_IsTrue(CompilerState *state, Value *v)
{
    PyTypeObject *tp;
    tp = (PyTypeObject *)Psyco_NeedType(state, v);
    if (tp == NULL) {
        return NULL;
    }
    if (Psyco_TypeCanChange(tp)) {
        return psyco_generic_call(state, PyObject_IsTrue, CfCommonInquiry, "v",
                                  v);
    }
    /* XXX tony: Should make sure result is 0 or 1 like cPython */
    if (tp == Py_None->ob_type) {
        return Value_Zero();
    }
    else if (tp->tp_as_number != NULL && tp->tp_as_number->nb_bool != NULL) {
        return Psyco_META1(state, tp->tp_as_number->nb_bool, CfCommonInquiry,
                           "v", v);
    }
    else if (tp->tp_as_mapping != NULL &&
             tp->tp_as_mapping->mp_length != NULL) {
        return Psyco_META1(state, tp->tp_as_mapping->mp_length,
                           CfCommonPySSizeTResult, "v", v);
    }
    else if (tp->tp_as_sequence != NULL &&
             tp->tp_as_sequence->sq_length != NULL) {
        return Psyco_META1(state, tp->tp_as_sequence->sq_length,
                           CfCommonPySSizeTResult, "v", v);
    }
    else {
        return Value_One();
    }
}

Value *
PsycoObject_Repr(CompilerState *state, Value *v)
{
    /* XXX implement me */
    Value *vstr = psyco_generic_call(state, PyObject_Repr,
                                     CfCommonNewRefPyObject, "v", v);
    if (vstr == NULL) {
        return NULL;
    }

    /* the result is a string */
    Psyco_AssertType(state, vstr, &PyUnicode_Type);
    return vstr;
}

/* A load site's memory of the class it last found using the generic lookup
   with nothing of the attribute's name: the class's version tag, which any
   change to the class replaces. 0 for none. Kept while the code lives. */
typedef struct {
    unsigned int class_tag;
} AttributeSite;

/* the attribute 'name' of 'obj', as PyObject_GetAttr gives it; but NULL
   with no error set where only the instance's dict could hold it and
   doesn't: its class uses the generic lookup and has nothing of that name.
   Where the class is the one 'site' remembers, it isn't looked up again. */
static PyObject *
cimpl_get_attr(PyObject *obj, PyObject *name, AttributeSite *site)
{
    PyTypeObject *type = Py_TYPE(obj);
    unsigned int tag = type->tp_version_tag;
    if (tag == 0 || tag != site->class_tag) {
        if (type->tp_getattro != PyObject_GenericGetAttr ||
            _PyType_Lookup(type, name) != NULL) {
            return PyObject_GetAttr(obj, name);
        }
        /* the lookup gave the class a tag, if it can have one */
        site->class_tag = type->tp_version_tag;
    }
    return _PyObject_GenericGetAttrWithDict(obj, name, NULL, 1);
}

/* whether a class that can't change has an attribute of a known name */
static bool
class_has_attribute(PyTypeObject *type, Value *name)
{
    return PyType_HasFeature(type, Py_TPFLAGS_IMMUTABLETYPE) &&
           is_compiletime(name->source) &&
           _PyType_Lookup(
               type, (PyObject *)CompileTime_Get(name->source)->value) != NULL;
}

Value *
Psyco_Found(CompilerState *state, Value *result)
{
    Condition found;
    if (result == NULL) {
        return NULL;
    }
    found = integer_non_null(state, result);
    if (found == CC_ERROR) {
        Value_Decref(result, state);
        return NULL;
    }
    if (runtime_condition_t(state, found)) {
        return result;
    }
    result->source = remove_rtref(result->source); /* NULL holds none */
    Value_Decref(result, state);
    if (runtime_condition_f(state, PsycoErr_Occurred(state))) {
        Exception_Raise(state, Value_New(VirtualTime_New(&ERtPython)), NULL);
    }
    return NULL;
}

Value *
PsycoObject_GetAttr(CompilerState *state, Value *o, Value *attr_name)
{
    PyTypeObject *type = Psyco_KnownType(o);
    AttributeSite *site;
    Value *value;
    if (type != NULL && (type->tp_getattro != PyObject_GenericGetAttr ||
                         class_has_attribute(type, attr_name))) {
        return psyco_generic_call(state, PyObject_GetAttr,
                                  CfCommonNewRefPyObject, "vv", o, attr_name);
    }
    site = PyMem_Calloc(1, sizeof(AttributeSite));
    if (site == NULL) {
        OUT_OF_MEMORY();
    }
    value = Psyco_Found(
        state, psyco_generic_call(state, cimpl_get_attr,
                                  CfCommonNewRefPyObjectNoError, "vvl", o,
                                  attr_name, (long)site));
    if (value == NULL && !Exception_Occurred(state)) {
        /* the AttributeError is made where it is caught or leaves the
           function */
        Exception_SetAttributeError(state, o, attr_name);
    }
    return value;
}

bool
PsycoObject_SetAttr(CompilerState *state, Value *o, Value *vattrname, Value *v)
{
    PyObject *name;
    PyTypeObject *tp;
    Value *vresult;
    /* as in PsycoObject_GenericGetAttr() we don't try to analyse
       a non-constant vattrname */
    if (!is_compiletime(vattrname->source)) {
        goto generic;
    }

    tp = (PyTypeObject *)Psyco_NeedType(state, o);
    if (tp == NULL) {
        return false;
    }
    if (Psyco_TypeCanChange(tp)) {
        goto generic;
    }

    name = (PyObject *)CompileTime_Get(vattrname->source)->value;
    if (!PyUnicode_Check(name)) {
        Exception_SetString(state, PyExc_TypeError,
                            "attribute name must be string");
        return false;
    }
    Py_INCREF(name);

    PyUnicode_InternInPlace(&name);
    if (tp->tp_setattro != NULL) {
        vresult = Psyco_META3(state, tp->tp_setattro, CfCommonIntZeroOk,
                              v ? "vlv" : "vll", o, name, v);
        Py_DECREF(name);
        return vresult != NULL;
    }
    if (tp->tp_setattr != NULL) {
        vresult =
            Psyco_META3(state, tp->tp_setattr, CfCommonIntZeroOk,
                        v ? "vlv" : "vll", o, (long)PyUnicode_AsUTF8(name), v);
        Py_DECREF(name);
        return vresult != NULL;
    }
    Py_DECREF(name);

generic:
    /* fall-back implementation */
    return psyco_generic_call(state, PyObject_SetAttr, CfCommonIntZeroOk,
                              v ? "vvv" : "vvl", o, vattrname, v) != NULL;
}

Value *
PsycoObject_GenericGetAttr(CompilerState *state, Value *obj, Value *vname)
{
    /* XXX tony: Optimize this but allow changes to type dict */
    return psyco_generic_call(state, PyObject_GenericGetAttr,
                              CfCommonNewRefPyObject, "vv", obj, vname);
}

/* Map rich comparison operators to their swapped version, e.g. LT --> GT */
static int swapped_op[] = {Py_GT, Py_GE, Py_EQ, Py_NE, Py_LT, Py_LE};

static Value *
try_rich_compare(CompilerState *state, Value *v, Value *w, int op)
{
    bool swap;
    PyTypeObject *vtp;
    PyTypeObject *wtp;
    richcmpfunc fv;
    richcmpfunc fw;
    Value *res;

    vtp = (PyTypeObject *)Psyco_NeedType(state, v);
    if (vtp == NULL) {
        return NULL;
    }
    wtp = (PyTypeObject *)Psyco_NeedType(state, w);
    if (wtp == NULL) {
        return NULL;
    }
    if (Psyco_TypeCanChange(vtp) || Psyco_TypeCanChange(wtp)) {
        return Value_NotImplemented();
    }
    fv = vtp->tp_richcompare;
    fw = wtp->tp_richcompare;

    swap = (vtp != wtp && PyType_IsSubtype(wtp, vtp) && fw != NULL);
    if (swap) {
        res = Psyco_META3(state, fw, CfCommonCheckNotImplemented, "vvl", w, v,
                          swapped_op[op]);
        if (IS_IMPLEMENTED(res)) {
            return res; /* 'res' might be NULL */
        }
        Value_Decref(res, state);
    }
    if (fv != NULL) {
        res = Psyco_META3(state, fv, CfCommonCheckNotImplemented, "vvl", v, w,
                          op);
        if (IS_IMPLEMENTED(res)) {
            return res;
        }
        Value_Decref(res, state);
    }
    if (!swap && fw != NULL) {
        return Psyco_META3(state, fw, CfCommonCheckNotImplemented, "vvl", w, v,
                           swapped_op[op]);
    }
    return Value_NotImplemented();
}

Value *
PsycoObject_RichCompare(CompilerState *state, Value *v, Value *w, int op)
{
    Value *res = try_rich_compare(state, v, w, op);
    if (IS_IMPLEMENTED(res)) {
        return res;
    }
    Value_Decref(res, state);
    return psyco_generic_call(state, PyObject_RichCompare,
                              CfCommonNewRefPyObject, "vvl", v, w, (long)op);
}

Value *
PsycoObject_RichCompareBool(CompilerState *state, Value *v, Value *w, int op)
{
    Value *diff;
    Value *result = PsycoObject_RichCompare(state, v, w, op);
    if (result == NULL) {
        return NULL;
    }
    diff = PsycoObject_IsTrue(state, result);
    Value_Decref(result, state);
    return diff;
}

static Value *
collect_undeletable_vars(Value *value, Value *link)
{
    int i;
    PyTypeObject *tp;
    switch (gettime(value->source)) {
    case RunTime:
        if (value->tmp != NULL || (value->source & RunTime_NoRef) != 0) {
            break; /* already seen or not holding a ref */
        }
        tp = Psyco_KnownType(value);
        if (tp && (tp == &PyUnicode_Type || tp == &PyBool_Type ||
                   tp == &PyFloat_Type || tp == &PyLong_Type ||
                   tp == Py_None->ob_type || tp == &PyRange_Type)) {
            break; /* known safe type */
        }
        /* make a linked list of results */
        value->tmp = link;
        link = value;
        break;

    case VirtualTime:
        for (i = value->array->count; i--;) {
            if (value->array->items[i] != NULL) {
                link = collect_undeletable_vars(value->array->items[i], link);
            }
        }
        break;

    default:
        break;
    }
    return link;
}

Value *
Psyco_SafelyDeleteVar(CompilerState *state, Value *value)
{
    Value *result;
    Value *head;
    Value *queue = (Value *)1;
    Value *p;
    int count;
    value->tmp = NULL;
    clear_tmp_marks(value->array);

    head = collect_undeletable_vars(value, queue);
    count = 0;
    for (p = head; p != queue; p = p->tmp) {
        ValueArray *a = p->array;
        p->array = NullArray;
        ValueArray_Delete(a, state);
        count++;
    }
    if (count == 0) {
        result = Value_Zero();
    }
    else if (count == 1) {
        result = head;
        Value_Incref(result);
    }
    else {
        result = Value_New(VirtualTime_New(&psyco_vsource_not_important));
        count += iOB_TYPE + 1;
        result->array = ValueArray_New(count);
        for (p = head; p != queue; p = p->tmp) {
            Value_Incref(p);
            result->array->items[--count] = p;
        }
    }
    return result;
}

void
psy_object_init(void)
{
    /* associate the Python implementation of some functions with
       the one from Psyco */
    Psyco_DefineMeta(PyObject_GenericGetAttr, PsycoObject_GenericGetAttr);
}
