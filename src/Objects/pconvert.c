/*
 * The conversions that call an instance's special method: str(), repr(),
 * format() and f-strings (__str__, __repr__, __format__), int(), float(),
 * complex() (__int__, __float__, __complex__) and an index (__index__).
 *
 * For an instance of a heap class whose method is a Python function, the
 * method is called directly (ptypeobject.c:psyco_call_special), so a
 * virtual or compact instance stays as it is. A result of exactly the type
 * CPython's function wants is the conversion's result. Any other result
 * goes to CPython's own function with a stand-in for the instance
 * (stand_in), so the checks, errors, deprecation warnings and copies are
 * CPython's, naming the instance's class; the instance itself stays as it
 * is there too. The stand-ins are made once, and renamed for each use.
 *
 * The method is found as ptypeobject.c finds a slot's (Psyco_TypeSlot,
 * then Psyco_TypeLookup behind a version-tag guard); __format__ and
 * __complex__ have no slot of their own, so their lookups are keyed one
 * byte past tp_str's and nb_float's.
 */
#include "pconvert.h"
#include "ptypeobject.h"
#include "plongobject.h"
#include "pfloatobject.h"
#include "../Python/pycompiler.h"
#include "../initialize.h"

/* the conversions, which index method_names */
enum {
    CONV_STR,
    CONV_STR_BY_REPR, /* str() of a class whose only method is __repr__ */
    CONV_REPR,
    CONV_FORMAT,
    CONV_INT,
    CONV_FLOAT,
    CONV_COMPLEX,
    CONV_INDEX,
    CONVS
};
static const char *const method_strs[CONVS] = {
    "__str__", "__repr__",  "__repr__",    "__format__",
    "__int__", "__float__", "__complex__", "__index__",
};
static PyObject *method_names[CONVS];

/* typeobject.c's slot functions, from probe_slots; NULL if not found */
static void *slot_tp_str, *slot_tp_repr, *slot_nb_int, *slot_nb_float,
    *slot_nb_index;
/* object.__format__, as _PyType_Lookup finds it */
static PyObject *object_format;
static PyObject *empty_str, *module_name;

/* what the stand-ins' methods give: set just before CPython's function
   calls one, which it does before any Python code runs */
static PyObject *given;

static PyObject *
give(PyObject *self, PyObject *args)
{
    Py_INCREF(given);
    return given;
}
static PyMethodDef give_def = {"give", give, METH_VARARGS, NULL};

/* for each conversion, made when first needed: an instance of a class
   whose method for it gives 'given' */
static PyObject *stand_ins[CONVS];

/* the stand-in for 'op', its class given tp's name, qualified name and
   module, which are all CPython's messages read of it */
static PyObject *
stand_in(int op, PyTypeObject *tp)
{
    PyHeapTypeObject *from = (PyHeapTypeObject *)tp, *ht;
    PyObject *o = stand_ins[op], *d, *f, *sm, *cls, *module;
    if (o == NULL) {
        d = PyDict_New();
        f = PyCFunction_New(&give_def, NULL);
        sm = f == NULL ? NULL : PyStaticMethod_New(f);
        cls = d == NULL || sm == NULL ||
                      PyDict_SetItem(d, method_names[op], sm) < 0
                  ? NULL
                  : PyObject_CallFunction((PyObject *)&PyType_Type, "s(O)O",
                                          "le_stand_in",
                                          (PyObject *)&PyBaseObject_Type, d);
        o = cls == NULL ? NULL : PyObject_CallFunctionObjArgs(cls, NULL);
        Py_XDECREF(cls);
        Py_XDECREF(sm);
        Py_XDECREF(f);
        Py_XDECREF(d);
        if (o == NULL)
            return NULL;
        stand_ins[op] = o;
    }
    ht = (PyHeapTypeObject *)Py_TYPE(o);
    Py_INCREF(from->ht_name);
    Py_SETREF(ht->ht_name, from->ht_name);
    ht->ht_type.tp_name = tp->tp_name;
    Py_INCREF(from->ht_qualname);
    Py_SETREF(ht->ht_qualname, from->ht_qualname);
    module = PyDict_GetItem(le_type_dict(tp), module_name);
    if (PyDict_SetItem(le_type_dict(Py_TYPE(o)), module_name,
                       module != NULL ? module : Py_None) < 0)
        return NULL;
    PyType_Modified(Py_TYPE(o));
    return o;
}

/* CPython's function for 'op', on the stand-in for an instance of tp
   whose method gave r; 'arg' is format()'s spec */
static PyObject *
cimpl_convert_rest(long op, PyTypeObject *tp, PyObject *r, PyObject *arg)
{
    PyObject *o = stand_in(op, tp), *res;
    if (o == NULL)
        return NULL;
    given = r;
    switch (op) {
        case CONV_STR:
        case CONV_STR_BY_REPR:
            res = PyObject_Str(o);
            break;
        case CONV_REPR:
            res = PyObject_Repr(o);
            break;
        case CONV_FORMAT:
            res = PyObject_Format(o, arg);
            break;
        case CONV_INT:
            res = PyNumber_Long(o);
            break;
        case CONV_FLOAT:
            res = PyNumber_Float(o);
            break;
        case CONV_COMPLEX:
            res = PyObject_CallFunctionObjArgs((PyObject *)&PyComplex_Type, o,
                                               NULL);
            break;
        default:
            res = PyNumber_Index(o);
            break;
    }
    return res;
}

/* PyNumber_AsSsize_t(x, err) for an instance x of tp whose __index__ gave
   r, which isn't an int of one digit */
static Py_ssize_t
cimpl_index_rest(PyTypeObject *tp, PyObject *r, PyObject *err)
{
    PyObject *o;
    int overflow;
    long i;
    if (PyLong_CheckExact(r)) {
        /* a long is a Py_ssize_t here */
        i = PyLong_AsLongAndOverflow(r, &overflow);
        if (!overflow)
            return i;
    }
    o = stand_in(CONV_INDEX, tp);
    if (o == NULL)
        return -1;
    given = r;
    return PyNumber_AsSsize_t(o, err);
}

/* complex(x) once x's __complex__ gave r, an exact complex: a new complex
   of the same value */
static PyObject *
cimpl_complex_copy(PyObject *r)
{
    return PyComplex_FromCComplex(((PyComplexObject *)r)->cval);
}

/* v's class where it is a heap class known now, else NULL */
static PyTypeObject *
heap_type(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = Psyco_KnownType(v);
    if (tp == NULL || !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        po->pr.class_unchecked)
        return NULL;
    return tp;
}

/* _PyType_Lookup(tp, name) for the special method at 'key': 1 with *descr
   (NULL for none); 0 on the path where tp changed, repaired, for CPython's
   call; -1 */
static int
lookup(PsycoObject *po, PyTypeObject *tp, void *key, PyObject *name,
       PyObject **descr)
{
    int r = Psyco_TypeLookup(po, tp, key, name, descr);
    if (r == 0 &&
        psyco_generic_call(po, cimpl_type_lookup_changed,
                           CfNoReturnValue | CfNoPython | CfNoBlock, "lll",
                           (long)tp, (long)name, (long)*descr) == NULL)
        return -1;
    return r;
}

/* tp's slot at 'slot', where it is 'cfunc', and its method 'name' at
   'key', where it is a Python function: 1 with *f; 0 for CPython's call;
   -1. No slot is checked where 'slot' is NULL. */
static int
python_method(PsycoObject *po, PyTypeObject *tp, void *slot, void *cfunc,
              void *key, PyObject *name, PyObject **f)
{
    void *now;
    if (slot != NULL) {
        if (cfunc == NULL)
            return 0;
        switch (Psyco_TypeSlot(po, tp, slot, &now)) {
            case 1:
                if (now != cfunc)
                    return 0;
                break;
            case 0:
                return 0;
            default:
                return -1;
        }
    }
    switch (lookup(po, tp, key, name, f)) {
        case 1:
            return *f != NULL && PyFunction_Check(*f);
        case 0:
            return 0;
        default:
            return -1;
    }
}

/* 1 where r is exactly of type tp, 0 on the path where it isn't, -1 */
static int
result_is(PsycoObject *po, vinfo_t *r, PyTypeObject *tp)
{
    PyTypeObject *known = Psyco_KnownType(r);
    condition_code_t cc;
    vinfo_t *vt;
    if (known != NULL)
        return known == tp;
    vt = psyco_get_field(po, r, OB_type);
    if (vt == NULL)
        return -1;
    cc = integer_cmp_i(po, vt, (long)tp, Py_NE);
    vinfo_decref(vt, po);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return 0;
    Psyco_AssertType(po, r, tp);
    return 1;
}

/* f(v) or f(v, arg), f being v's method for 'op' (v of class tp), whose
   result is the conversion's where it is exactly of type 'want' */
static vinfo_t *
call_checked(PsycoObject *po, int op, PyTypeObject *tp, vinfo_t *v,
             PyObject *f, vinfo_t *arg, PyTypeObject *want)
{
    vinfo_t *r = psyco_call_special(po, f, v, arg), *x;
    if (r == NULL)
        return NULL;
    switch (result_is(po, r, want)) {
        case 1:
            if (op != CONV_COMPLEX)
                return r;
            x = psyco_generic_call(po, cimpl_complex_copy,
                                   CfCommonNewRefPyObject | CfNoPython, "v",
                                   r);
            if (x != NULL)
                Psyco_AssertType(po, x, &PyComplex_Type);
            vinfo_decref(r, po);
            return x;
        case 0:
            break;
        default:
            vinfo_decref(r, po);
            return NULL;
    }
    if (arg != NULL)
        x = psyco_generic_call(po, cimpl_convert_rest, CfCommonNewRefPyObject,
                               "llvv", (long)op, (long)tp, r, arg);
    else
        x = psyco_generic_call(po, cimpl_convert_rest, CfCommonNewRefPyObject,
                               "llvl", (long)op, (long)tp, r, 0L);
    vinfo_decref(r, po);
    /* int(), float() and complex() give exact numbers; str(), repr(),
       format() and, on some versions, PyNumber_Index may give a subclass */
    if (x != NULL && op >= CONV_INT && op != CONV_INDEX)
        Psyco_AssertType(po, x, want);
    return x;
}

/* str() or repr() ('op') of v */
static vinfo_t *
special_str(PsycoObject *po, vinfo_t *v, int op)
{
    PyTypeObject *tp = heap_type(po, v);
    PyObject *f;
    void *now;
    int r;
    if (tp == NULL)
        return VINFO_OK;
    if (op == CONV_STR) {
        switch (Psyco_TypeSlot(po, tp, &tp->tp_str, &now)) {
            case 1:
                break;
            case 0:
                return VINFO_OK;
            default:
                return NULL;
        }
        /* object_str calls tp_repr, with no check of its own */
        if (now == (void *)PyBaseObject_Type.tp_str)
            op = CONV_STR_BY_REPR;
        else if (now != slot_tp_str || slot_tp_str == NULL)
            return VINFO_OK;
    }
    if (op == CONV_STR)
        r = python_method(po, tp, NULL, NULL, &tp->tp_str,
                          method_names[CONV_STR], &f);
    else
        r = python_method(po, tp, &tp->tp_repr, slot_tp_repr, &tp->tp_repr,
                          method_names[CONV_REPR], &f);
    if (r <= 0)
        return r < 0 ? NULL : VINFO_OK;
    return call_checked(po, op, tp, v, f, NULL, &PyUnicode_Type);
}

/* int(), float(), complex() or PyNumber_Index() ('op') of v: 1 with *ptp
   and *f the method to call; 0 for CPython's call; -1 */
static int
number_method(PsycoObject *po, vinfo_t *v, int op, PyTypeObject **ptp,
              PyObject **f)
{
    PyTypeObject *tp = heap_type(po, v);
    PyNumberMethods *nb;
    void *slot, *cfunc;
    if (tp == NULL)
        return 0;
    nb = tp->tp_as_number;
    switch (op) {
        case CONV_INT:
            slot = &nb->nb_int;
            cfunc = slot_nb_int;
            break;
        case CONV_FLOAT:
            slot = &nb->nb_float;
            cfunc = slot_nb_float;
            break;
        case CONV_INDEX:
            /* an int is its own index */
            if (PyType_IsSubtype(tp, &PyLong_Type))
                return 0;
            slot = &nb->nb_index;
            cfunc = slot_nb_index;
            break;
        default:
            /* complex() parses a str */
            if (PyType_IsSubtype(tp, &PyUnicode_Type))
                return 0;
            *ptp = tp;
            return python_method(po, tp, NULL, NULL, (char *)&nb->nb_float + 1,
                                 method_names[op], f);
    }
    *ptp = tp;
    return python_method(po, tp, slot, cfunc, slot, method_names[op], f);
}

static vinfo_t *
special_number(PsycoObject *po, vinfo_t *v, int op, PyTypeObject *want)
{
    PyTypeObject *tp;
    PyObject *f;
    switch (number_method(po, v, op, &tp, &f)) {
        case 1:
            return call_checked(po, op, tp, v, f, NULL, want);
        case 0:
            return VINFO_OK;
        default:
            return NULL;
    }
}

DEFINEFN vinfo_t *
PsycoObject_Str(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *x;
    if (Psyco_KnownType(v) == &PyUnicode_Type) {
        vinfo_incref(v);
        return v;
    }
    if (Psyco_KnownType(v) == &PyFloat_Type) {
        x = PsycoFloat_Repr(po, v);
        if (x != VINFO_OK)
            return x;
    }
    x = special_str(po, v, CONV_STR);
    if (x != VINFO_OK)
        return x;
    return psyco_generic_call(po, PyObject_Str, CfCommonNewRefPyObject, "v",
                              v);
}

DEFINEFN vinfo_t *
PsycoObject_Repr(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *x;
    if (Psyco_KnownType(v) == &PyFloat_Type) {
        x = PsycoFloat_Repr(po, v);
        if (x != VINFO_OK)
            return x;
    }
    x = special_str(po, v, CONV_REPR);
    if (x != VINFO_OK)
        return x;
    return psyco_generic_call(po, PyObject_Repr, CfCommonNewRefPyObject, "v",
                              v);
}

/* whether 'spec' is no spec or the empty str */
static bool
empty_spec(vinfo_t *spec)
{
    PyObject *o;
    if (spec == NULL)
        return true;
    if (!is_compiletime(spec->source))
        return false;
    o = (PyObject *)CompileTime_Get(spec->source)->value;
    return o != NULL && PyUnicode_CheckExact(o) &&
           PyUnicode_GET_LENGTH(o) == 0;
}

DEFINEFN vinfo_t *
PsycoObject_Format(PsycoObject *po, vinfo_t *v, vinfo_t *spec)
{
    PyTypeObject *tp = heap_type(po, v);
    PyObject *descr;
    vinfo_t *r, *zero;
    /* float.__format__ with no spec is str() */
    if (Psyco_KnownType(v) == &PyFloat_Type && empty_spec(spec))
        return PsycoObject_Str(po, v);
    if (tp == NULL)
        goto generic;
    switch (lookup(po, tp, (char *)&tp->tp_str + 1, method_names[CONV_FORMAT],
                   &descr)) {
        case 1:
            break;
        case 0:
            goto generic;
        default:
            return NULL;
    }
    if (descr != NULL && PyFunction_Check(descr)) {
        if (spec != NULL)
            return call_checked(po, CONV_FORMAT, tp, v, descr, spec,
                                &PyUnicode_Type);
        /* PyObject_Format's spec for none */
        Py_INCREF(empty_str);
        spec =
            vinfo_new(CompileTime_NewSk(sk_new((long)empty_str, SkFlagPyObj)));
        r = call_checked(po, CONV_FORMAT, tp, v, descr, spec, &PyUnicode_Type);
        vinfo_decref(spec, po);
        return r;
    }
    /* object.__format__ raises for any other spec */
    if (descr == object_format && empty_spec(spec))
        return PsycoObject_Str(po, v);
generic:
    if (spec != NULL)
        return psyco_generic_call(po, PyObject_Format, CfCommonNewRefPyObject,
                                  "vv", v, spec);
    zero = psyco_vi_Zero();
    r = psyco_generic_call(po, PyObject_Format, CfCommonNewRefPyObject, "vv",
                           v, zero);
    vinfo_decref(zero, po);
    return r;
}

DEFINEFN vinfo_t *
PsycoSpecial_Convert(PsycoObject *po, PyTypeObject *tp, vinfo_t *v)
{
    if (tp == &PyUnicode_Type)
        return special_str(po, v, CONV_STR);
    if (tp == &PyLong_Type)
        return special_number(po, v, CONV_INT, &PyLong_Type);
    if (tp == &PyFloat_Type)
        return special_number(po, v, CONV_FLOAT, &PyFloat_Type);
    if (tp == &PyComplex_Type)
        return special_number(po, v, CONV_COMPLEX, &PyComplex_Type);
    return VINFO_OK;
}

DEFINEFN vinfo_t *
PsycoSpecial_Index(PsycoObject *po, vinfo_t *v)
{
    return special_number(po, v, CONV_INDEX, &PyLong_Type);
}

DEFINEFN vinfo_t *
PsycoSpecial_AsSsize_t(PsycoObject *po, vinfo_t *v, PyObject *err)
{
    PyTypeObject *tp;
    PyObject *f;
    vinfo_t *r, *w;
    switch (number_method(po, v, CONV_INDEX, &tp, &f)) {
        case 1:
            break;
        case 0:
            return VINFO_OK;
        default:
            return NULL;
    }
    r = psyco_call_special(po, f, v, NULL);
    if (r == NULL)
        return NULL;
    switch (result_is(po, r, &PyLong_Type)) {
        case 1:
            switch (PsycoLong_Word(po, r, &w)) {
                case 1:
                    vinfo_decref(r, po);
                    return w;
                case 0:
                    break;
                default:
                    vinfo_decref(r, po);
                    return NULL;
            }
            break;
        case 0:
            break;
        default:
            vinfo_decref(r, po);
            return NULL;
    }
    w = psyco_generic_call(po, cimpl_index_rest,
                           CfReturnTypeNative | CfPyErrCheckMinus1, "lvl",
                           (long)tp, r, (long)err);
    vinfo_decref(r, po);
    return w;
}

/* operator.index(x) */
static vinfo_t *
poperator_index(PsycoObject *po, vinfo_t *module, vinfo_t *x)
{
    vinfo_t *r = PsycoSpecial_Index(po, x);
    if (r != VINFO_OK)
        return r;
    return psyco_generic_call(po, PyNumber_Index, CfCommonNewRefPyObject, "v",
                              x);
}

static PyObject *
intern(const char *s)
{
    PyObject *o = PyUnicode_InternFromString(s);
    if (o == NULL)
        OUT_OF_MEMORY();
    return o;
}

INITIALIZATIONFN
void
psy_convert_init(void)
{
    PyObject *d = PyDict_New(), *t = NULL, *md;
    int i;
    for (i = 0; i < CONVS; i++) method_names[i] = intern(method_strs[i]);
    empty_str = intern("");
    module_name = intern("__module__");
    object_format =
        _PyType_Lookup(&PyBaseObject_Type, method_names[CONV_FORMAT]);
    /* a class defining the methods with slots: type_new gives it the slot
       functions */
    if (d != NULL && PyDict_SetItemString(d, "__str__", Py_True) == 0 &&
        PyDict_SetItemString(d, "__repr__", Py_True) == 0 &&
        PyDict_SetItemString(d, "__int__", Py_True) == 0 &&
        PyDict_SetItemString(d, "__float__", Py_True) == 0 &&
        PyDict_SetItemString(d, "__index__", Py_True) == 0)
        t = PyObject_CallFunction((PyObject *)&PyType_Type, "s(O)O",
                                  "le_convert_slots",
                                  (PyObject *)&PyBaseObject_Type, d);
    Py_XDECREF(d);
    if (t != NULL && PyType_Check(t)) {
        PyTypeObject *tp = (PyTypeObject *)t;
        slot_tp_str = (void *)tp->tp_str;
        slot_tp_repr = (void *)tp->tp_repr;
        slot_nb_int = (void *)tp->tp_as_number->nb_int;
        slot_nb_float = (void *)tp->tp_as_number->nb_float;
        slot_nb_index = (void *)tp->tp_as_number->nb_index;
        /* t is held for good: a class is in reference cycles, which freeing
           it would leave to the user's next gc.collect() */
    }
    else
        PyErr_Clear();
    md = Psyco_DefineMetaModule("_operator");
    if (md != NULL)
        Psyco_DefineModuleFn(md, "index", METH_O, &poperator_index);
    Py_XDECREF(md);
}
