#include "pbltinmodule.h"
#include "../Objects/pboolobject.h"
#include "../Objects/pfloatobject.h"
#include "../Objects/plistobject.h"
#include "../Objects/psetobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/pmethodobject.h"
#include "../Objects/prangeobject.h"
#include "../Objects/ptupleobject.h"
#include "../Objects/ptypeobject.h"
#include "../Objects/pconvert.h"
#include "../Objects/pdictobject.h"
#include "../psyfunc.h"
#include "../mergepoints.h"
#include "../initialize.h"
#include "../compact.h"
#include "../codegen.h"
#include "../dispatcher.h"
#include "../mechanisms/recursion.h"

#if LE_HAS_SUM_COMPENSATED
static bool
psyco_sum_start(PsycoObject *po, vinfo_t *start, int *phase, vinfo_t **acc,
                vinfo_t **comp);
#endif

/* the metas of Python/bltinmodule.c's abs, callable, delattr, divmod,
   getattr, hasattr, hash, id, isinstance, issubclass, len, pow and setattr;
   psyco_bltinmodule_init registers them. The rest of this file is LeJIT's
   own, each with its reason. */
/* the C functions, for the fallbacks: set by the registration */
static PyCFunction cfunc_builtin_abs;
static PyCFunction cfunc_builtin_callable;
static PyCFunction cfunc_builtin_delattr;
static PyCFunction cfunc_builtin_divmod;
static PyCFunction cfunc_builtin_getattr;
static PyCFunction cfunc_builtin_hasattr;
static PyCFunction cfunc_builtin_hash;
static PyCFunction cfunc_builtin_id;
static PyCFunction cfunc_builtin_isinstance;
static PyCFunction cfunc_builtin_issubclass;
static PyCFunction cfunc_builtin_len;
static PyCFunction cfunc_builtin_next;
static PyCFunction cfunc_builtin_format;
static PyCFunction cfunc_builtin_pow;
static PyCFunction cfunc_builtin_setattr;

/* CPython's code, copied for the metas to call at run time */
static PyObject *
cimpl_builtin_hasattr_impl(PyObject *module, PyObject *obj, PyObject *name)
{
    PyObject *v;
    if (!PyUnicode_Check(name)) {
        PyErr_SetString(PyExc_TypeError, LE_MSG_HASATTR_NAME_NOT_STR);
        return NULL;
    }
    if (le_lookup_attr(obj, name, &v) < 0) {
        return NULL;
    }
    if (v == NULL) {
        Py_RETURN_FALSE;
    }
    Py_DECREF(v);
    Py_RETURN_TRUE;
}

static vinfo_t *
builtin_abs(PsycoObject *po, vinfo_t *module, vinfo_t *x)
{
    return PsycoNumber_Absolute(po, x);
}

static vinfo_t *
builtin_callable(PsycoObject *po, vinfo_t *module, vinfo_t *obj)
{
    vinfo_t *res, *x;
    x = psyco_generic_call(po, PyCallable_Check,
                           CfReturnTypeInt | CfNoPython | CfNoBlock, "v", obj);
    res = PsycoBool_FromLong(po, x);
    vinfo_decref(x, po);
    return res;
}

/* the Argument Clinic wrappers' check of the number of arguments: the
   number, or -1 for the C function to raise its TypeError */
static int
nargs_between(vinfo_t *vargs, int min, int max)
{
    int nargs = PsycoTuple_Load(vargs);
    return nargs < min || nargs > max ? -1 : nargs;
}
#define ARG(i) PsycoTuple_GET_ITEM(vargs, i)

static vinfo_t *
builtin_delattr(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    if (nargs_between(vargs, 2, 2) < 0) {
        return PsycoCFunction_CallFast(po, cfunc_builtin_delattr,
                                       METH_FASTCALL, module, vargs);
    }
    if (!PsycoObject_SetAttr(po, ARG(0), ARG(1), NULL)) {
        return NULL;
    }
    return psyco_vi_None();
}

/* object.c:_dir_object's sort of what __dir__ returned */
static PyObject *
cimpl_dir_sorted(PyObject *result)
{
    PyObject *sorted = PySequence_List(result);
    if (sorted != NULL && PyList_Sort(sorted) < 0)
        Py_CLEAR(sorted);
    return sorted;
}

/* typeobject.c:merge_class_dict */
static int
merge_class_dict(PyObject *dict, PyObject *aclass)
{
    static PyObject *str___dict__, *str___bases__;
    PyObject *classdict, *bases;
    if (str___dict__ == NULL) {
        str___dict__ = PyUnicode_InternFromString("__dict__");
        str___bases__ = PyUnicode_InternFromString("__bases__");
        if (str___dict__ == NULL || str___bases__ == NULL)
            OUT_OF_MEMORY();
    }
    if (le_lookup_attr(aclass, str___dict__, &classdict) < 0)
        return -1;
    if (classdict != NULL) {
        int status = PyDict_Update(dict, classdict);
        Py_DECREF(classdict);
        if (status < 0)
            return -1;
    }
    if (le_lookup_attr(aclass, str___bases__, &bases) < 0)
        return -1;
    if (bases != NULL) {
        Py_ssize_t i, n = PySequence_Size(bases);
        for (i = 0; i < n; i++) {
            int status;
            PyObject *base = PySequence_GetItem(bases, i);
            if (base == NULL) {
                Py_DECREF(bases);
                return -1;
            }
            status = merge_class_dict(dict, base);
            Py_DECREF(base);
            if (status < 0) {
                Py_DECREF(bases);
                return -1;
            }
        }
        Py_DECREF(bases);
        if (n < 0)
            return -1;
    }
    return 0;
}

/* dir() of an instance of tp whose __dir__ is object.__dir__, its
   __dict__ and __class__ the ones every instance has, and whose dict holds
   'names': object___dir___impl's keys, sorted */
static PyObject *
cimpl_object_dir(PyTypeObject *tp, PyObject *names)
{
    PyObject *dict = PyDict_New(), *result = NULL;
    Py_ssize_t i;
    if (dict == NULL)
        return NULL;
    for (i = 0; i < PyTuple_GET_SIZE(names); i++)
        if (PyDict_SetItem(dict, PyTuple_GET_ITEM(names, i), Py_None) < 0)
            goto error;
    if (merge_class_dict(dict, (PyObject *)tp) < 0)
        goto error;
    result = PyDict_Keys(dict);
    if (result != NULL && PyList_Sort(result) < 0)
        Py_CLEAR(result);
error:
    Py_DECREF(dict);
    return result;
}

/* object.__dir__, and object.__class__ */
static PyObject *object_dir_descr, *object_class_descr;

DEFINEFN
vinfo_t *
PsycoBuiltin_DirOf(PsycoObject *po, vinfo_t *obj)
{
    PyObject *f, *names;
    vinfo_t *r, *vnames;
    PyTypeObject *tp;
    int known = PsycoInstance_ClassAttr(po, obj, LE_SPECIAL_DIR, &f);
    if (known < 0)
        return NULL;
    if (known == 0 || f == NULL)
        return NULL;
    if (PyFunction_Check(f)) {
        vinfo_t *sorted;
        r = psyco_call_special(po, f, obj, NULL);
        if (r == NULL)
            return NULL;
        sorted = psyco_generic_call(po, cimpl_dir_sorted,
                                    CfCommonNewRefPyObject, "v", r);
        vinfo_decref(r, po);
        return sorted;
    }
    if (f != object_dir_descr)
        return NULL;
    known = PsycoInstance_ClassAttr(po, obj, LE_SPECIAL_CLASS, &f);
    if (known < 0)
        return NULL;
    if (known == 0 || f != object_class_descr)
        return NULL;
    known = PsycoInstance_ClassAttr(po, obj, LE_SPECIAL_DICT, &f);
    if (known < 0)
        return NULL;
    if (known == 0 || f == NULL || Py_TYPE(f) != &PyGetSetDescr_Type ||
        ((PyGetSetDescrObject *)f)->d_getset->get != psyco_instance_dict_get)
        return NULL;
    tp = Psyco_KnownType(obj);
    if (tp == NULL)
        return NULL;
    known = PsycoInstance_AttrNames(po, obj, &names);
    if (known <= 0)
        return NULL;
    le_piece_pin((PyObject *)tp);
    vnames = vinfo_new(CompileTime_NewSk(sk_new((long)names, SkFlagPyObj)));
    r = psyco_generic_call(po, cimpl_object_dir, CfCommonNewRefPyObject, "lv",
                           (long)tp, vnames);
    vinfo_decref(vnames, po);
    return r;
}

static vinfo_t *
builtin_divmod(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    if (nargs_between(vargs, 2, 2) < 0) {
        return PsycoCFunction_CallFast(po, cfunc_builtin_divmod, METH_FASTCALL,
                                       module, vargs);
    }
    return PsycoNumber_Divmod(po, ARG(0), ARG(1));
}

static vinfo_t *
builtin_getattr(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    PyTypeObject *tp_name;
    int nargs = nargs_between(vargs, 2, 3);
    if (nargs < 0) {
        return PsycoCFunction_CallFast(po, cfunc_builtin_getattr,
                                       METH_FASTCALL, self, vargs);
    }
    tp_name = Psyco_NeedType(po, ARG(1));
    if (tp_name == NULL) {
        return NULL;
    }
    if ((tp_name->tp_flags & Py_TPFLAGS_UNICODE_SUBCLASS) == 0) {
        PycException_SetString(po, PyExc_TypeError,
                               LE_MSG_GETATTR_NAME_NOT_STR);
        return NULL;
    }
    if (nargs == 2) {
        return PsycoObject_GetAttr(po, ARG(0), ARG(1));
    }
    /* with a default: CPython's */
    return PsycoCFunction_CallFast(po, cfunc_builtin_getattr, METH_FASTCALL,
                                   self, vargs);
}

static vinfo_t *
builtin_hasattr_impl(PsycoObject *po, vinfo_t *module, vinfo_t *obj,
                     vinfo_t *name)
{
    PyTypeObject *tp_name = Psyco_NeedType(po, name);
    if (tp_name == NULL) {
        return NULL;
    }
    if ((tp_name->tp_flags & Py_TPFLAGS_UNICODE_SUBCLASS) == 0) {
        PycException_SetString(po, PyExc_TypeError,
                               LE_MSG_HASATTR_NAME_NOT_STR);
        return NULL;
    }
    /* a block stays one: its attributes and its class are known */
    if (PsycoInstance_IsVirtual(obj) || PsycoInstance_IsCompact(obj)) {
        vinfo_t *v = PsycoObject_LookupAttr(po, obj, name), *found;
        bool absent;
        if (v == NULL)
            return NULL;
        absent = is_compiletime(v->source) &&
                 CompileTime_Get(v->source)->value == 0;
        vinfo_decref(v, po);
        found = absent ? psyco_vi_Zero() : psyco_vi_One();
        v = PsycoBool_FromLong(po, found);
        vinfo_decref(found, po);
        return v;
    }
    return psyco_generic_call(po, cimpl_builtin_hasattr_impl,
                              CfCommonNewRefPyObject, "vvv", module, obj,
                              name);
}

static vinfo_t *
builtin_hasattr(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    if (nargs_between(vargs, 2, 2) < 0) {
        return PsycoCFunction_CallFast(po, cfunc_builtin_hasattr,
                                       METH_FASTCALL, module, vargs);
    }
    return builtin_hasattr_impl(po, module, ARG(0), ARG(1));
}

static vinfo_t *
builtin_hash(PsycoObject *po, vinfo_t *module, vinfo_t *obj)
{
    vinfo_t *res, *x = PsycoObject_Hash(po, obj);
    if (x == NULL) {
        return NULL;
    }
    res = PsycoLong_FromSsize_t(po, x);
    vinfo_decref(x, po);
    return res;
}

#if LE_HAS_AUDIT_HOOKS
/* PySys_Audit makes an event's arguments only when it has a hook to call
   them with: this converter then stops it */
static PyObject *
cimpl_hooked(void *hooked)
{
    *(int *)hooked = 1;
    PyErr_SetNone(PyExc_RuntimeError);
    return NULL;
}

DEFINEFN int
le_audit_hooked(const char *event)
{
    int hooked = 0;
    if (PySys_Audit(event, "O&", cimpl_hooked, &hooked) < 0)
        PyErr_Clear();
    return hooked;
}
#endif

static vinfo_t *
builtin_id(PsycoObject *po, vinfo_t *self, vinfo_t *v)
{
    vinfo_t *id;
    /* whether a hook may see the call */
    bool audited = LE_HAS_AUDIT_HOOKS;
    /* a virtual value is made compact, real where it can't be: a block's
       id is the address its real object will have (compact.c:
       le_compact_address) */
    if (is_virtualtime(v->source) && !PsycoInstance_IsCompact(v) &&
        !PsycoCompact_Ready(po, v))
        return NULL;
#if LE_HAS_AUDIT_HOOKS
    /* a compact instance's is the address it will have, and a real
       object's its address, as a word, where no hook would see it; where
       one would, the audit makes it real */
    {
        condition_code_t cc;
        vinfo_t *hooked = psyco_generic_call(po, le_audit_hooked,
                                             CfReturnTypeInt | CfNoPython, "l",
                                             (long)"builtins.id");
        if (hooked == NULL)
            return NULL;
        cc = integer_non_null(po, hooked);
        vinfo_decref(hooked, po);
        if (cc == CC_ERROR)
            return NULL;
        audited = runtime_condition_f(po, cc);
    }
#endif
    if (PsycoInstance_IsCompact(v) && !audited) {
        vinfo_t *address = PsycoInstance_CompactAddress(po, v);
        if (address == NULL)
            return NULL;
        /* unless its block had no twin and it was made real */
        id = PsycoInstance_IsCompact(v) ? PsycoLong_Id(address) : NULL;
        vinfo_decref(address, po);
        if (id != NULL)
            return id;
    }
    /* a real object's: its address, a virtual int, holding nothing (so
       that a set of them holds words) */
    if (!PsycoInstance_IsCompact(v) && !audited &&
        !is_virtualtime(v->source)) {
        vinfo_t *a =
            is_compiletime(v->source)
                ? vinfo_new(CompileTime_New(CompileTime_Get(v->source)->value))
                : make_runtime_copy(po, v);
        return a == NULL ? NULL : PsycoLong_FROM_WORD(a);
    }
    id = psyco_generic_call(po, PyLong_FromVoidPtr,
                            CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
                            "v", v);
#if LE_HAS_AUDIT_HOOKS
    if (id != NULL && audited &&
        psyco_generic_call(
            po, PySys_Audit, CfNoReturnValue | CfReturnTypeInt | CfPyErrIfNeg,
            "llv", (long)"builtins.id", (long)"O", id) == NULL) {
        vinfo_decref(id, po);
        return NULL;
    }
#endif
    return id;
}

static vinfo_t *
builtin_isinstance(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    vinfo_t *res, *retval;
    if (nargs_between(vargs, 2, 2) < 0) {
        return PsycoCFunction_CallFast(po, cfunc_builtin_isinstance,
                                       METH_FASTCALL, module, vargs);
    }
    retval = PsycoObject_IsInstance(po, ARG(0), ARG(1));
    if (retval == NULL) {
        return NULL;
    }
    res = PsycoBool_FromZeroOrOne(po, retval);
    vinfo_decref(retval, po);
    return res;
}

static vinfo_t *
builtin_issubclass(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    vinfo_t *res, *retval;
    if (nargs_between(vargs, 2, 2) < 0) {
        return PsycoCFunction_CallFast(po, cfunc_builtin_issubclass,
                                       METH_FASTCALL, module, vargs);
    }
    retval = psyco_generic_call(po, PyObject_IsSubclass,
                                CfCommonIntBoolOrError, "vv", ARG(0), ARG(1));
    if (retval == NULL) {
        return NULL;
    }
    res = PsycoBool_FromZeroOrOne(po, retval);
    vinfo_decref(retval, po);
    return res;
}

static vinfo_t *
builtin_len(PsycoObject *po, vinfo_t *module, vinfo_t *obj)
{
    return PsycoObject_Length(po, obj);
}

/* tp_iternext of 'it', of type 'tp', where it is Python's __next__ (its
   slot function's meta): 1 with the result in *r, 0 where it isn't, -1 */
static int
python_next(PsycoObject *po, PyTypeObject *tp, vinfo_t *it, vinfo_t **r)
{
    iternextfunc f;
    if (!Psyco_SlotsMutable(tp) || psyco_slot_tp_iternext == NULL)
        return 0;
    switch (Psyco_HeapSlot(po, &tp->tp_iternext, (void **)&f)) {
        case 1:
            break;
        case 0:
            return 0;
        default:
            return -1;
    }
    if (f != psyco_slot_tp_iternext)
        return 0;
    *r = Psyco_META1(po, f, CfCommonIterNext, "v", it);
    return 1;
}

static vinfo_t *
builtin_repr(PsycoObject *po, vinfo_t *module, vinfo_t *obj)
{
    return PsycoObject_Repr(po, obj);
}

/* format(value, spec): a spec that isn't an exact str is the C function's
   to check */
static vinfo_t *
builtin_format(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    switch (nargs_between(vargs, 1, 2)) {
        case 1:
            return PsycoObject_Format(po, ARG(0), NULL);
        case 2:
            if (Psyco_KnownType(ARG(1)) == &PyUnicode_Type)
                return PsycoObject_Format(po, ARG(0), ARG(1));
    }
    return PsycoCFunction_CallFast(po, cfunc_builtin_format, METH_FASTCALL,
                                   module, vargs);
}

/* next(g) of a generator is its step (psyfunc.c:psyco_gen_next), and
   next() of an instance of a class with a Python __next__ calls it, a
   StopIteration from it giving the default as builtin_next does; next()
   of anything else is CPython's */
static vinfo_t *
builtin_next(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    int nargs = nargs_between(vargs, 1, 2);
    if (nargs > 0) {
        vinfo_t *r = NULL;
        PyTypeObject *tp = Psyco_NeedType(po, ARG(0));
        if (tp == NULL)
            return NULL;
        int tail = po->pr.inline_tail, found;
        if (tp == &PyGen_Type && nargs == 1)
            return psyco_gen_next(po, ARG(0));
        /* with a default, __next__ may be inlined only as the call's
           whole result, its StopIteration giving the default */
        if (nargs == 2 && (tail & LE_INLINE_CONT_CALL)) {
            po->pr.inline_tail = tail | LE_INLINE_CONT_STOP;
            po->pr.inline_op = (const void *)PsycoIter_Next;
            po->pr.inline_a = ARG(0);
            po->pr.inline_b = ARG(1);
        }
        found = python_next(po, tp, ARG(0), &r);
        if (po->pr.inline_op == (const void *)PsycoIter_Next) {
            po->pr.inline_op = NULL;
            /* not taken: the call's own again */
            if (po->pr.inline_tail & LE_INLINE_CONT_STOP)
                po->pr.inline_tail = tail;
        }
        switch (found) {
            case 1:
                if (r != NULL || nargs == 1 || PycException_Is(po, &EInline))
                    return r;
                if (runtime_NON_NULL_t(
                        po, PycException_Matches(po, PyExc_StopIteration)) !=
                    true)
                    return NULL;
                PycException_Clear(po);
                vinfo_incref(ARG(1));
                return ARG(1);
            case 0:
                break;
            default:
                return NULL;
        }
    }
    return PsycoCFunction_CallFast(po, cfunc_builtin_next, METH_FASTCALL, self,
                                   vargs);
}

/* iter(x) of an instance of a class with a Python __iter__ calls it as
   GET_ITER does; any other iter() is CPython's, as GET_ITER's other
   iterators can be of a type iter() doesn't give (a list's virtual
   seq-iterator) */
static PyCFunction cfunc_builtin_iter;
static int iter_flags;

static vinfo_t *
builtin_iter(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    PyTypeObject *tp;
    getiterfunc f;
    if (PsycoTuple_Load(vargs) == 1 && psyco_slot_tp_iter != NULL &&
        (tp = Psyco_KnownType(ARG(0))) != NULL && Psyco_SlotsMutable(tp))
        switch (Psyco_HeapSlot(po, &tp->tp_iter, (void **)&f)) {
            case 1:
                if (f == psyco_slot_tp_iter)
                    return PsycoObject_CallIterSlot(po, ARG(0), tp, f);
                break;
            case 0:
                break;
            default:
                return NULL;
        }
    if (iter_flags == METH_VARARGS)
        return psyco_generic_call(po, cfunc_builtin_iter,
                                  CfCommonNewRefPyObject, "vv", self, vargs);
    return PsycoCFunction_CallFast(po, cfunc_builtin_iter, iter_flags, self,
                                   vargs);
}

#if LE_HAS_POW_KEYWORDS
#define POW_FLAGS (METH_FASTCALL | METH_KEYWORDS)
#else
#define POW_FLAGS METH_FASTCALL
#endif

static vinfo_t *
builtin_pow(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    vinfo_t *mod, *return_value;
    int nargs = nargs_between(vargs, 2, 3);
    if (nargs < 0) {
        return PsycoCFunction_CallFast(po, cfunc_builtin_pow, POW_FLAGS,
                                       module, vargs);
    }
    if (nargs == 3) {
        return PsycoNumber_Power(po, ARG(0), ARG(1), ARG(2));
    }
    mod = psyco_vi_None();
    return_value = PsycoNumber_Power(po, ARG(0), ARG(1), mod);
    vinfo_decref(mod, po);
    return return_value;
}

static vinfo_t *
builtin_setattr(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    if (nargs_between(vargs, 3, 3) < 0) {
        return PsycoCFunction_CallFast(po, cfunc_builtin_setattr,
                                       METH_FASTCALL, module, vargs);
    }
    if (!PsycoObject_SetAttr(po, ARG(0), ARG(1), ARG(2))) {
        return NULL;
    }
    return psyco_vi_None();
}
#undef ARG

static PyCFunction cimpl_globals;
static PyCFunction cimpl_min;
static PyCFunction cimpl_max;
static PyCFunction cimpl_round;
static PyCFunction cimpl_sum;
static PyCFunction cimpl_sorted;
/* the fastcall builtins' own ml_flags (Psyco_DefineModuleFast) */
static int round_flags, sum_flags, sorted_flags;
/* min's and max's, METH_VARARGS | METH_KEYWORDS or a fastcall convention */
static int min_max_flags;
static PyCFunction cimpl_any;
static PyCFunction cimpl_all;

/* sum(), min(), max(), any() and all() of a compact list (list_reduce) */
enum { REDUCE_SUM, REDUCE_MIN, REDUCE_MAX, REDUCE_ANY, REDUCE_ALL, REDUCES };
static vinfo_t *
list_reduce(PsycoObject *po, int which, vinfo_t *x);
static PyObject *reduce_fn[REDUCES];
static PyObject *sorted_fn;

/* the positional arguments 'vargs' with those from 'first' to 'end' - 1
   that are instances iterated by a generator function given as those
   generators (ptypeobject.h:PsycoInstance_GenIter, with 'sizes'), in
   their order, which is CPython's: 1 with the new tuple in *out, 0 where
   none is, -1 on error */
static int
args_gen_iter(PsycoObject *po, vinfo_t *vargs, int first, int end, int sizes,
              vinfo_t **out)
{
    vinfo_t *t = NULL, *it;
    int k, n = PsycoTuple_Load(vargs);
    if (n < end)
        return 0;
    for (k = first; k < end; k++) {
        switch (PsycoInstance_GenIter(po, PsycoTuple_GET_ITEM(vargs, k), sizes,
                                      &it)) {
            case 0:
                continue;
            case -1:
                vinfo_xdecref(t, po);
                return -1;
        }
        if (t == NULL)
            t = PsycoTuple_New(n, &PsycoTuple_GET_ITEM(vargs, 0));
        vinfo_decref(PsycoTuple_GET_ITEM(t, k), po);
        PsycoTuple_GET_ITEM(t, k) = it;
    }
    *out = t;
    return t != NULL;
}

/* f(*vargs, **vkw) for a builtin whose keywords meta gave its arguments
   generators (args_gen_iter) but did not run them */
static vinfo_t *
call_with_kw(PsycoObject *po, PyObject *f, vinfo_t *vargs, vinfo_t *vkw)
{
    return psyco_generic_call(po, PyObject_Call, CfCommonNewRefPyObject, "lvv",
                              (long)f, vargs, vkw);
}

/* frozenset(x) once x's items are added to the new frozenset 'fs': on
   some versions frozenset_new gives its empty one for none */
static PyObject *
cimpl_frozenset_end(PyObject *fs)
{
    if (PySet_GET_SIZE(fs) == 0)
        return PyObject_CallObject((PyObject *)&PyFrozenSet_Type, NULL);
    Py_INCREF(fs);
    return fs;
}

/* a pending generator (pfuncobject.h) consumed whole by a
   builtin: run its code fused with the consumer's step, so neither the
   generator nor its frame exists (psyfunc.c:psyco_call_genexpr). 'start'
   is sum()'s, or NULL. */
static vinfo_t *
genexpr_consume(PsycoObject *po, vinfo_t *vgen, int mode, PyTypeObject *tp,
                vinfo_t *start)
{
    vinfo_t *acc, *result, *t, *comp = NULL;
    if (mode == GENEXPR_LIST) {
        /* compact, its block the fused code's to fill, made real only where
           C code takes it */
        acc = PsycoList_New(po, 0, &acc);
        if (acc != NULL && !PsycoList_Compact(po, acc)) {
            vinfo_decref(acc, po);
            acc = NULL;
        }
    }
    else if (mode == GENEXPR_SET)
        /* PySet_Add fills a frozenset not yet seen, as make_new_set does */
        acc = psyco_generic_call(po,
                                 tp == &PyFrozenSet_Type
                                     ? (void *)PyFrozenSet_New
                                     : (void *)PySet_New,
                                 CfCommonNewRefPyObject, "l", 0L);
    else if (mode == GENEXPR_DICT) {
        acc = psyco_generic_call(po, PyDict_New, CfCommonNewRefPyObject, "");
        /* the count of items had, at run time: one block for every count */
        comp = make_runtime_copy(po, psyco_vi_Zero());
    }
    else if (mode == GENEXPR_SUM) {
#if LE_HAS_SUM_COMPENSATED
        /* the fused code goes on from the phase the start is in */
        if (!psyco_sum_start(po, start, &mode, &acc, &comp))
            return NULL;
#else
        if (start != NULL) {
            vinfo_incref(start);
            acc = start;
        }
        else
            acc = PsycoLong_FROM_LONG(po, psyco_vi_Zero());
#endif
    }
    else
        acc = psyco_vi_Zero();
    if (acc == NULL) {
        vinfo_xdecref(comp, po);
        return NULL;
    }
    result = psyco_call_genexpr(po, vgen, mode, acc, comp, NULL);
    vinfo_decref(acc, po);
    vinfo_xdecref(comp, po);
    if (result != NULL && (tp == &PyTuple_Type || tp == &PyFrozenSet_Type)) {
        t = tp == &PyTuple_Type
                ? PsycoList_AsTuple(po, result)
                : psyco_generic_call(po, cimpl_frozenset_end,
                                     CfCommonNewRefPyObject, "v", result);
        vinfo_decref(result, po);
        result = t;
    }
    if (result != NULL && tp != NULL)
        Psyco_AssertType(po, result, tp);
    return result;
}

DEFINEFN vinfo_t *
psyco_genexpr_into(PsycoObject *po, vinfo_t *vgen, int mode, vinfo_t *acc)
{
    vinfo_t *r, *count = NULL;
    if (!compute_vinfo(acc, po))
        return NULL;
    if (mode == GENEXPR_DICT)
        count = make_runtime_copy(po, psyco_vi_Zero());
    r = psyco_call_genexpr(po, vgen, mode, acc, count, NULL);
    vinfo_xdecref(count, po);
    if (r == NULL)
        return NULL;
    vinfo_decref(r, po);
    return psyco_vi_None();
}

/* s.update(x) of one pending generator only the call holds, into an
   exact set: run fused, adding to it as set() does (GENEXPR_SET), as
   set_update_internal adds what it iterates */
static PyCFunction cfunc_set_update;
static int set_update_flags;

static vinfo_t *
pset_update(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    int fuse = 0;
    if (Psyco_KnownType(self) == &PySet_Type && PsycoTuple_Load(vargs) == 1)
        fuse = psyco_genexpr_fuse(po, PsycoTuple_GET_ITEM(vargs, 0));
    if (fuse < 0)
        return NULL;
    if (fuse > 0)
        return psyco_genexpr_into(po, PsycoTuple_GET_ITEM(vargs, 0),
                                  GENEXPR_SET, self);
    if (set_update_flags == METH_VARARGS)
        return psyco_generic_call(po, cfunc_set_update, CfCommonNewRefPyObject,
                                  "vv", self, vargs);
    return PsycoCFunction_CallFast(po, cfunc_set_update, set_update_flags,
                                   self, vargs);
}

static vinfo_t *
pbuiltin_any(PsycoObject *po, vinfo_t *vself, vinfo_t *vobj)
{
    vinfo_t *r = list_reduce(po, REDUCE_ANY, vobj), *it;
    if (r != VINFO_OK)
        return r;
    switch (PsycoInstance_GenIter(po, vobj, 0, &it)) {
        case 1:
            r = pbuiltin_any(po, vself, it);
            vinfo_decref(it, po);
            return r;
        case -1:
            return NULL;
    }
    switch (psyco_genexpr_fuse(po, vobj)) {
        case 1:
            return genexpr_consume(po, vobj, GENEXPR_ANY, &PyBool_Type, NULL);
        case -1:
            return NULL;
    }
    return psyco_generic_call(po, cimpl_any, CfCommonNewRefPyObject, "vv",
                              vself, vobj);
}

static vinfo_t *
pbuiltin_all(PsycoObject *po, vinfo_t *vself, vinfo_t *vobj)
{
    vinfo_t *r = list_reduce(po, REDUCE_ALL, vobj), *it;
    if (r != VINFO_OK)
        return r;
    switch (PsycoInstance_GenIter(po, vobj, 0, &it)) {
        case 1:
            r = pbuiltin_all(po, vself, it);
            vinfo_decref(it, po);
            return r;
        case -1:
            return NULL;
    }
    switch (psyco_genexpr_fuse(po, vobj)) {
        case 1:
            return genexpr_consume(po, vobj, GENEXPR_ALL, &PyBool_Type, NULL);
        case -1:
            return NULL;
    }
    return psyco_generic_call(po, cimpl_all, CfCommonNewRefPyObject, "vv",
                              vself, vobj);
}
static ternaryfunc type_call;
static PyObject *str___class__;

/* globals() is the compiled function's own globals: the real builtin reads
   the nearest interpreted frame's */
static vinfo_t *
pbuiltin_globals(PsycoObject *po, vinfo_t *vself, vinfo_t *vnull)
{
    vinfo_incref(LOC_GLOBALS);
    return LOC_GLOBALS;
}

/* min_max's end for none: the default, or the error */
static PyObject *
cimpl_minmax_empty(PyObject *dflt, long is_min)
{
    if (dflt == NULL) {
        PyErr_Format(PyExc_ValueError, LE_MSG_MINMAX_EMPTY,
                     is_min ? LE_MSG_MINMAX_NAME_MIN : LE_MSG_MINMAX_NAME_MAX);
        return NULL;
    }
    Py_INCREF(dflt);
    return dflt;
}

/* the fused code's result 'r' made real: None for none, else a tuple of
   the best item */
static PyObject *
cimpl_minmax_end(PyObject *r, PyObject *dflt, long is_min)
{
    if (r == Py_None)
        return cimpl_minmax_empty(dflt, is_min);
    r = PyTuple_GET_ITEM(r, 0);
    Py_INCREF(r);
    return r;
}

DEFINEFN bool
psyco_minmax_step(PsycoObject *po, int op, vinfo_t *key, bool seen,
                  vinfo_t **best, vinfo_t **bestkey, vinfo_t *item,
                  vinfo_t **drop)
{
    vinfo_t *t, *w, *val, *cmp, *than;
    int better;
    *drop = NULL;
    /* the types compared, promoted before anything is emitted: after a
       key's call they can't be, and are compared as known or by CPython */
    if (key == NULL && seen &&
        (Psyco_NeedType(po, item) == NULL ||
         Psyco_NeedType(po, *best) == NULL))
        return false;
    if (key != NULL) {
        t = PsycoTuple_New(1, &item);
        w = psyco_vi_Zero();
        val = PsycoObject_Call(po, key, t, w);
        vinfo_decref(w, po);
        vinfo_decref(t, po);
        if (val == NULL)
            return false;
    }
    else {
        vinfo_incref(item);
        val = item;
    }
    if (!seen) {
        vinfo_incref(item);
        vinfo_decref(*best, po);
        *best = item;
        if (key != NULL) {
            vinfo_decref(*bestkey, po);
            *bestkey = val;
        }
        else
            *drop = val;
        return true;
    }
    than = key != NULL ? *bestkey : *best;
    if (key == NULL ||
        (!po->pr.class_unchecked && Psyco_KnownType(val) != NULL &&
         Psyco_KnownType(than) != NULL))
        cmp = PsycoObject_RichCompareBool(po, val, than, op);
    else
        cmp = psyco_generic_call(po, PyObject_RichCompareBool, CfCommonInquiry,
                                 "vvl", val, than, (long)op);
    if (cmp == NULL)
        goto fail;
    better = runtime_NON_NULL_f(po, cmp); /* consumes cmp */
    if (better < 0)
        goto fail;
    if (!better) {
        *drop = val;
        return true;
    }
    if (key != NULL) {
        vinfo_decref(*bestkey, po);
        *bestkey = val;
    }
    else
        *drop = val;
    vinfo_decref(*best, po);
    vinfo_incref(item);
    *best = item;
    return true;
fail:
    vinfo_decref(val, po);
    return false;
}

/* min() or max() of one pending generator only the call holds, with the
   keywords 'vkw' (pending, or NULL for none): run fused, as min_max
   steps it (GENEXPR_MIN, or GENEXPR_MIN_KEY with a key). NULL with no
   exception where it isn't. */
static vinfo_t *
minmax_fused(PsycoObject *po, vinfo_t *vargs, vinfo_t *vkw, int op)
{
    vinfo_t *vgen, *key = NULL, *dflt = NULL, *r, *x, **values;
    PyObject *names;
    PyTypeObject *tp;
    Py_ssize_t i;
    int fuse, mode;
    if (PsycoTuple_Load(vargs) != 1)
        return NULL;
    vgen = PsycoTuple_GET_ITEM(vargs, 0);
    if (vkw != NULL && !psyco_knowntobe(vkw, (long)NULL)) {
        names = PsycoDict_PendingNames(vkw, &values);
        if (names == NULL)
            return NULL;
        for (i = 0; i < PyTuple_GET_SIZE(names); i++) {
            if (PyUnicode_CompareWithASCIIString(PyTuple_GET_ITEM(names, i),
                                                 "key") == 0)
                key = values[i];
            else if (PyUnicode_CompareWithASCIIString(
                         PyTuple_GET_ITEM(names, i), "default") == 0)
                dflt = values[i];
            else
                return NULL;
        }
    }
    /* promoted before anything is emitted; key=None is CPython's to read,
       as it means no key on some versions only */
    if (key != NULL) {
        tp = Psyco_NeedType(po, key);
        if (tp == NULL || tp == Py_TYPE(Py_None))
            return NULL;
    }
    fuse = psyco_genexpr_fuse(po, vgen);
    if (fuse <= 0)
        return NULL;
    if (key != NULL)
        mode = op == Py_LT ? GENEXPR_MIN_KEY : GENEXPR_MAX_KEY;
    else
        mode = op == Py_LT ? GENEXPR_MIN : GENEXPR_MAX;
    x = psyco_vi_Zero();
    r = psyco_call_genexpr(po, vgen, mode, x, x, key);
    vinfo_decref(x, po);
    if (r == NULL)
        return NULL;
    /* each kind of result the fused code returned is its own version */
    if (PsycoTuple_Load(r) == 1) {
        x = PsycoTuple_GET_ITEM(r, 0);
        vinfo_incref(x);
    }
    else if (psyco_knowntobe(r, (long)Py_None) && dflt != NULL) {
        vinfo_incref(dflt);
        x = dflt;
    }
    else if (psyco_knowntobe(r, (long)Py_None))
        x = psyco_generic_call(po, cimpl_minmax_empty, CfCommonNewRefPyObject,
                               "ll", (long)NULL, (long)(op == Py_LT));
    else if (dflt != NULL)
        x = psyco_generic_call(po, cimpl_minmax_end, CfCommonNewRefPyObject,
                               "vvl", r, dflt, (long)(op == Py_LT));
    else
        x = psyco_generic_call(po, cimpl_minmax_end, CfCommonNewRefPyObject,
                               "vll", r, (long)NULL, (long)(op == Py_LT));
    vinfo_decref(r, po);
    return x;
}

/* bltinmodule.c:min_max with two or more positional arguments: compare in
   order, keeping the first extreme item, as CPython does. Each comparison
   picks a path at run time (respawn), so a virtual result stays virtual.
   Every type is promoted before the first comparison: a promotion restarts
   the instruction, which would run a comparison already emitted again
   (a user __gt__ twice). A comparison after one that may have changed a
   class is CPython's (pobject.h:Psyco_TypesStale). One pending generator
   runs fused (minmax_fused); any other one iterable argument, or
   key=/default=, goes to CPython: walking a sequence of run-time length
   can't be compiled (the NFS branch tried). vkw is NULL for a fastcall
   min and max, whose metas get no keywords (pbuiltin_min_kw has them). */
static vinfo_t *
pbuiltin_min_max(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs, vinfo_t *vkw,
                 int op, PyCFunction cimpl)
{
    int i, n = PsycoTuple_Load(vargs);
    vinfo_t *best, *item, *cmp, *t;
    bool no_kw = vkw == NULL || psyco_knowntobe(vkw, (long)NULL);
    if (n == 1)
        switch (args_gen_iter(po, vargs, 0, 1, 0, &t)) {
            case 1:
                best = pbuiltin_min_max(po, vself, t, vkw, op, cimpl);
                vinfo_decref(t, po);
                return best;
            case -1:
                return NULL;
        }
    best = minmax_fused(po, vargs, NULL, op);
    if (best != NULL || PycException_Occurred(po))
        return best;
    if (n == 1 && no_kw) {
        best = list_reduce(po, op == Py_LT ? REDUCE_MIN : REDUCE_MAX,
                           PsycoTuple_GET_ITEM(vargs, 0));
        if (best != VINFO_OK)
            return best;
    }
    if (vkw == NULL && n < 2)
        return PsycoCFunction_CallFast(po, cimpl, min_max_flags, vself, vargs);
    if (n < 2 || !no_kw)
        return psyco_generic_call(po, cimpl, CfCommonNewRefPyObject, "lvv",
                                  NULL, vargs, vkw);
    for (i = 0; i < n; i++)
        if (Psyco_NeedType(po, PsycoTuple_GET_ITEM(vargs, i)) == NULL)
            return NULL;
    best = PsycoTuple_GET_ITEM(vargs, 0);
    for (i = 1; i < n; i++) {
        item = PsycoTuple_GET_ITEM(vargs, i);
        cmp = PsycoObject_RichCompareBool(po, item, best, op);
        if (cmp == NULL)
            return NULL;
        switch (runtime_NON_NULL_f(po, cmp)) { /* consumes cmp */
            case true:
                best = item;
                break;
            case false:
                break;
            default:
                return NULL;
        }
    }
    vinfo_incref(best);
    return best;
}

static vinfo_t *
pbuiltin_min(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs, vinfo_t *vkw)
{
    return pbuiltin_min_max(po, vself, vargs, vkw, Py_LT, cimpl_min);
}

static vinfo_t *
pbuiltin_max(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs, vinfo_t *vkw)
{
    return pbuiltin_min_max(po, vself, vargs, vkw, Py_GT, cimpl_max);
}

/* min() and max() called with keywords (pmethodobject.h:keywords_meta_fn) */
static vinfo_t *
minmax_kw(PsycoObject *po, vinfo_t *vargs, vinfo_t *vkw, int op)
{
    vinfo_t *t, *r;
    if (PsycoTuple_Load(vargs) != 1)
        return minmax_fused(po, vargs, vkw, op);
    switch (args_gen_iter(po, vargs, 0, 1, 0, &t)) {
        case 0:
            return minmax_fused(po, vargs, vkw, op);
        case -1:
            return NULL;
    }
    r = minmax_fused(po, t, vkw, op);
    if (r == NULL && !PycException_Occurred(po))
        r = call_with_kw(po, reduce_fn[op == Py_LT ? REDUCE_MIN : REDUCE_MAX],
                         t, vkw);
    vinfo_decref(t, po);
    return r;
}

static vinfo_t *
pbuiltin_min_kw(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs, vinfo_t *vkw)
{
    return minmax_kw(po, vargs, vkw, Py_LT);
}

static vinfo_t *
pbuiltin_max_kw(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs, vinfo_t *vkw)
{
    return minmax_kw(po, vargs, vkw, Py_GT);
}

/* sorted(x, **kw), as builtin_sorted: list(x), then its sort(**kw), which
   checks the keywords. A pending generator only the call holds runs fused
   into the list (GENEXPR_LIST), as list() runs it; the sort is list_sort
   called as the bound method's vectorcall calls it. NULL with no exception
   where it isn't fused. */
static PyCFunction list_sort_fn;

static vinfo_t *
sorted_fused(PsycoObject *po, vinfo_t *vargs, vinfo_t *vkw)
{
    vinfo_t *list, *r, *vnames, **values = NULL;
    vinfo_array_t *array;
    PyObject *names = NULL;
    int fuse, i, k = 0;
    if (list_sort_fn == NULL || PsycoTuple_Load(vargs) != 1)
        return NULL;
    if (vkw != NULL && !psyco_knowntobe(vkw, (long)NULL)) {
        names = PsycoDict_PendingNames(vkw, &values);
        if (names == NULL)
            return NULL;
        k = (int)PyTuple_GET_SIZE(names);
        if (k == 0)
            names = NULL;
    }
    fuse = psyco_genexpr_fuse(po, PsycoTuple_GET_ITEM(vargs, 0));
    if (fuse <= 0)
        return NULL;
    list = genexpr_consume(po, PsycoTuple_GET_ITEM(vargs, 0), GENEXPR_LIST,
                           &PyList_Type, NULL);
    if (list == NULL)
        return NULL;
    if (names != NULL) {
        Py_INCREF(names);
        vnames =
            vinfo_new(CompileTime_NewSk(sk_new((long)names, SkFlagPyObj)));
    }
    else
        vnames = psyco_vi_Zero();
    array = array_new(k);
    for (i = 0; i < k; i++) array->items[i] = values[i];
    r = psyco_generic_call(po, list_sort_fn, CfCommonNewRefPyObject, "vilv",
                           list, array, 0L, vnames);
    array_release(array);
    vinfo_decref(vnames, po);
    if (r == NULL) {
        vinfo_decref(list, po);
        return NULL;
    }
    vinfo_decref(r, po);
    return list;
}

static vinfo_t *
pbuiltin_sorted(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    vinfo_t *r, *t;
    le_layout_t *l;
    /* sorted() is list(), whose length hint asks once */
    switch (args_gen_iter(po, vargs, 0, 1, 1, &t)) {
        case 1:
            r = pbuiltin_sorted(po, vself, t);
            vinfo_decref(t, po);
            return r;
        case -1:
            return NULL;
    }
    r = sorted_fused(po, vargs, NULL);
    if (r != NULL || PycException_Occurred(po))
        return r;
    if (PsycoTuple_Load(vargs) == 1)
        switch (PsycoList_Block(po, PsycoTuple_GET_ITEM(vargs, 0), &l)) {
            case 1:
                return PsycoList_Sorted(po, PsycoTuple_GET_ITEM(vargs, 0), l);
            case -1:
                return NULL;
        }
    return PsycoCFunction_CallFast(po, cimpl_sorted, sorted_flags, vself,
                                   vargs);
}

static vinfo_t *
pbuiltin_sorted_kw(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs,
                   vinfo_t *vkw)
{
    vinfo_t *t, *r;
    switch (args_gen_iter(po, vargs, 0, 1, 1, &t)) {
        case 0:
            return sorted_fused(po, vargs, vkw);
        case -1:
            return NULL;
    }
    r = sorted_fused(po, t, vkw);
    if (r == NULL && !PycException_Occurred(po))
        r = call_with_kw(po, sorted_fn, t, vkw);
    vinfo_decref(t, po);
    return r;
}

static vinfo_t *
pbuiltin_min_fast(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    return pbuiltin_min_max(po, vself, vargs, NULL, Py_LT, cimpl_min);
}

static vinfo_t *
pbuiltin_max_fast(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    return pbuiltin_min_max(po, vself, vargs, NULL, Py_GT, cimpl_max);
}

static PyObject *str___instancecheck__;
static PyObject *type_instancecheck; /* type.__instancecheck__ */

/* builtin_isinstance: Objects/abstract.c:object_recursive_isinstance
   decided at compile time from the promoted type tp of obj and the class,
   or tuple of classes, 'vcls'. Sets *r to 1 or 0 if known, -1 if it must be
   asked at run time, and raises *levels to the number of
   Py_EnterRecursiveCall tests, each inside the last, that CPython makes on
   the way to the answer, which the caller tests at run time. Only type's
   own __instancecheck__ is folded: for a class whose metaclass isn't type,
   the metaclass's lookup of it is guarded. A heap type's subtype relation
   can change (__bases__ assignment) and so is never folded; a static
   type's can't. A false answer also needs obj.__class__ to be the
   ordinary object.__class__, which object_isinstance consults next.
   'depth' is the number of tuples 'vcls' is in. False on error or
   promotion. */
static bool
isinstance_known_v(PsycoObject *po, PyTypeObject *tp, vinfo_t *vcls, int depth,
                   int *r, int *levels);

/* the same for a class, or a tuple, known at compile time */
static bool
isinstance_known_c(PsycoObject *po, PyTypeObject *tp, vinfo_t *vcls,
                   PyObject *cls, int depth, int *r, int *levels)
{
    *r = -1;
    if ((PyObject *)tp == cls) { /* CPython's quick test, made first */
        *r = 1;
        return true;
    }
    if (PyTuple_Check(cls)) {
        Py_ssize_t i;
        if (depth > 8)
            return true;
        if (*levels < depth + 1)
            *levels = depth + 1;
        *r = 0;
        for (i = 0; i < PyTuple_GET_SIZE(cls) && *r == 0; i++) {
            PyObject *item = PyTuple_GET_ITEM(cls, i);
            vinfo_t *vitem;
            bool ok;
            Py_INCREF(item);
            vitem =
                vinfo_new(CompileTime_NewSk(sk_new((long)item, SkFlagPyObj)));
            ok = isinstance_known_v(po, tp, vitem, depth + 1, r, levels);
            vinfo_decref(vitem, po);
            if (!ok)
                return false;
        }
        return true; /* found, not found, or unknown: then CPython decides */
    }
    if (!PyType_Check(cls) || (tp->tp_flags & Py_TPFLAGS_HEAPTYPE))
        return true;
    if (!PyType_CheckExact(cls)) {
        /* _PyObject_LookupSpecial(cls, "__instancecheck__"), then a call
           of the bound method found */
        PyTypeObject *meta = Py_TYPE(cls);
        PyObject *descr;
        int m;
        if (Psyco_ConstantClassMutable(vcls) &&
            Psyco_ConstantType(po, vcls, &meta) < 0)
            return false;
        if (!(meta->tp_flags & Py_TPFLAGS_HEAPTYPE))
            return true;
        /* the key: an address of meta's that no slot's lookup uses */
        m = Psyco_TypeLookup(po, meta, (char *)meta + 1, str___instancecheck__,
                             &descr);
        if (m < 0)
            return false;
        if (m == 0)
            return psyco_generic_call(po, cimpl_type_lookup_changed,
                                      CfNoReturnValue | CfNoPython | CfNoBlock,
                                      "lll", (long)meta,
                                      (long)str___instancecheck__,
                                      (long)descr) != NULL;
        if (descr != type_instancecheck)
            return true;
        /* the checker's test, then the C call's of it */
        if (*levels < depth + 2)
            *levels = depth + 2;
    }
    if (PyType_IsSubtype(tp, (PyTypeObject *)cls))
        *r = 1;
    else if (tp->tp_getattro == PyObject_GenericGetAttr &&
             _PyType_Lookup(tp, str___class__) == object_class_descr)
        *r = 0;
    return true;
}

/* a virtual tuple (built here) is walked item by item; otherwise only a
   static type is promoted. Anything else at run time (a heap class, which
   a constant would keep alive, or a tuple made elsewhere, a new object
   each call) is left to CPython. */
static bool
isinstance_known_v(PsycoObject *po, PyTypeObject *tp, vinfo_t *vcls, int depth,
                   int *r, int *levels)
{
    PyObject *cls;
    int m;
    if (Psyco_KnownType(vcls) == &PyTuple_Type &&
        !is_compiletime(vcls->source) && PsycoTuple_Load(vcls) >= 0) {
        int i, n = PsycoTuple_Load(vcls);
        *r = -1;
        if (depth > 8)
            return true;
        if (*levels < depth + 1)
            *levels = depth + 1;
        *r = 0;
        for (i = 0; i < n && *r == 0; i++)
            if (!isinstance_known_v(po, tp, PsycoTuple_GET_ITEM(vcls, i),
                                    depth + 1, r, levels))
                return false;
        return true;
    }
    m = psyco_atcompiletime_static_type(po, vcls, &cls);
    if (m < 0)
        return false;
    if (m == 0) {
        *r = -1;
        return true;
    }
    return isinstance_known_c(po, tp, vcls, cls, depth, r, levels);
}

/* PyObject_IsInstance for an instance of class tp, without the instance,
   where cls is a class of metaclass type: 1 or 0, or -1 where CPython
   must decide (another metaclass, or obj.__class__ may not be the
   ordinary one). Runs no Python code. */
static int
cimpl_isinstance_plain(PyTypeObject *tp, PyObject *cls)
{
    if ((PyObject *)tp == cls)
        return 1;
    if (!PyType_CheckExact(cls))
        return -1;
    if (PyType_IsSubtype(tp, (PyTypeObject *)cls))
        return 1;
    if (tp->tp_getattro == PyObject_GenericGetAttr &&
        _PyType_Lookup(tp, str___class__) == object_class_descr)
        return 0;
    return -1;
}

/* isinstance of a virtual or compact instance asked by its class alone, so
   that it and the others stay as they are; NULL with no exception set
   where CPython must decide */
static vinfo_t *
isinstance_of_instance(PsycoObject *po, vinfo_t *vobj, vinfo_t *vcls)
{
    vinfo_t *r, *vtp;
    condition_code_t cc;
    if (!PsycoInstance_IsVirtual(vobj) && !PsycoInstance_IsCompact(vobj))
        return NULL;
    if (Psyco_KnownType(vcls) == &PyTuple_Type)
        return NULL;
    vtp = vobj->array->items[iOB_TYPE];
    /* CPython's quick test */
    if (is_compiletime(vtp->source) && is_compiletime(vcls->source) &&
        CompileTime_Get(vtp->source)->value ==
            CompileTime_Get(vcls->source)->value)
        return psyco_vi_One();
    r = psyco_generic_call(po, cimpl_isinstance_plain,
                           CfReturnTypeInt | CfNoPython | CfNoBlock, "vv", vtp,
                           vcls);
    if (r == NULL)
        return NULL;
    cc = integer_cmp_i(po, r, 0, Py_GE);
    if (cc != CC_ERROR && runtime_condition_t(po, cc))
        return r;
    vinfo_decref(r, po);
    return NULL;
}

/* PyObject_IsInstance where its tests of the recursion limit could fail:
   with ceval's count brought up to date, as they read it */
static int
cimpl_isinstance_counted(PyObject *obj, PyObject *cls)
{
    PyThreadState *ts = PyThreadState_GET();
    le_depth_t d;
    int r;
    le_depth_count(ts, &d, true);
    r = PyObject_IsInstance(obj, cls);
    le_depth_uncount(ts, &d);
    return r;
}

/* Objects/abstract.c:PyObject_IsInstance's meta, by hand: the answer at
   compile time when isinstance_known_v gives one (never for a heap type)
   and CPython's tests of the recursion limit would pass, else the real
   call.
   Hand-written because the shortcut is judgement: the C has no
   compile-time form of it. A 0 or 1, or NULL on error. */
DEFINEFN
vinfo_t *
PsycoObject_IsInstance(PsycoObject *po, vinfo_t *vobj, vinfo_t *vcls)
{
    PyTypeObject *tp;
    int r, levels = 0;
    vinfo_t *v = isinstance_of_instance(po, vobj, vcls);
    if (v != NULL || PycException_Occurred(po))
        return v;
    /* isinstance_known_c never folds for a heap type, so only a static
       type is promoted: a constant heap type would keep the class alive, and a
       class made per call would compile a new path each time */
    r = Psyco_NeedStaticType(po, vobj, &tp);
    if (r < 0)
        return NULL;
    if (r == 0)
        r = -1;
    else if (!isinstance_known_v(po, tp, vcls, 0, &r, &levels))
        return NULL;
    if (r >= 0 && levels > 0) {
        /* near the limit, CPython decides whether a test fails */
        condition_code_t cc = psyco_recursion_levels_over(po, levels);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc))
            return psyco_generic_call(po, cimpl_isinstance_counted,
                                      CfCommonIntBoolOrError, "vv", vobj,
                                      vcls);
    }
    if (r == 1)
        return psyco_vi_One();
    if (r == 0)
        return psyco_vi_Zero();
    return psyco_generic_call(po, PyObject_IsInstance, CfCommonIntBoolOrError,
                              "vv", vobj, vcls);
}

/* whether an int fits a C long, as PyLong_AsLongAndOverflow tells */
static int
cimpl_long_fits(PyObject *v)
{
    int overflow;
    PyLong_AsLongAndOverflow(v, &overflow);
    return !overflow;
}

/* the C long of 'v', an exact int or bool, as builtin_sum_impl's int
   loop reads its total and each item (PyLong_AsLongAndOverflow): 1 with a
   new reference in *pw; 0 if it doesn't fit; -1 on error */
static int
sum_int_word(PsycoObject *po, vinfo_t *v, vinfo_t **pw)
{
    vinfo_t *fits;
    int t;
    if (is_compiletime(v->source)) {
        int overflow;
        long w = PyLong_AsLongAndOverflow(
            (PyObject *)CompileTime_Get(v->source)->value, &overflow);
        if (overflow)
            return 0;
        *pw = vinfo_new(CompileTime_New(w));
        return 1;
    }
    t = PsycoLong_Word(po, v, pw);
    if (t != 0)
        return t;
    fits = psyco_generic_call(
        po, cimpl_long_fits, CfReturnTypeInt | CfNoPython | CfNoBlock, "v", v);
    if (fits == NULL || (t = runtime_NON_NULL_t(po, fits)) < 0)
        return -1;
    if (!t)
        return 0;
    *pw = psyco_generic_call(
        po, PyLong_AsLong, CfReturnTypeLong | CfNoPython | CfNoBlock, "v", v);
    return *pw != NULL ? 1 : -1;
}

/* builtin_sum_impl's int loop, which keeps the total as a C long, not an
   int object: the total 'acc' + 'item', both exact ints or bools, as a
   virtual int; NULL with no exception set where either doesn't fit a C
   long or the sum overflows one, which ends CPython's loop */
static vinfo_t *
sum_int_add(PsycoObject *po, vinfo_t *acc, vinfo_t *item)
{
    vinfo_t *a, *b, *w;
    int t = sum_int_word(po, acc, &a);
    if (t <= 0)
        return NULL;
    t = sum_int_word(po, item, &b);
    if (t <= 0) {
        vinfo_decref(a, po);
        return NULL;
    }
    w = integer_add(po, a, b, true);
    vinfo_decref(a, po);
    vinfo_decref(b, po);
    return w != NULL ? PsycoLong_FROM_WORD(w) : NULL;
}

#if !LE_HAS_SUM_COMPENSATED
/* one item of a sum() where float sums aren't compensated: acc + item as
   builtin_sum_impl's loops give it (a new reference, NULL on error). A
   virtual int total is in its int loop, which adds a C long. */
DEFINEFN
vinfo_t *
psyco_sum_add(PsycoObject *po, vinfo_t *acc, vinfo_t *item)
{
    if (PsycoLong_IsVirtual(acc)) {
        PyTypeObject *tp = Psyco_NeedType(po, item);
        if (tp == NULL)
            return NULL;
        if (tp == &PyLong_Type || tp == &PyBool_Type) {
            vinfo_t *x = sum_int_add(po, acc, item);
            if (x != NULL || PycException_Occurred(po))
                return x;
        }
    }
    if (Psyco_KnownType(acc) != NULL)
        return PsycoNumber_Add(po, acc, item);
    /* e.g. from a user __add__: a temporary, so its type can't be
       promoted; CPython's generic loop */
    return psyco_generic_call(po, PyNumber_Add, CfCommonNewRefPyObject, "vv",
                              acc, item);
}
#endif

#if LE_HAS_SUM_COMPENSATED
/* builtin_sum_impl (Python/bltinmodule.c) where it compensates float sums
   runs in phases, one loop each, and never goes back to an earlier one:
   its int loop while the result is an exact int that fits a C long
   (GENEXPR_SUM: 'acc' the int), its float loop while it is an exact float
   (GENEXPR_SUM_FLOAT: 'acc' the float, 'comp' the compensation, a double),
   where SUM_COMPLEX_COMPENSATED its complex loop while it is an exact
   complex (GENEXPR_SUM_COMPLEX: 'acc' cimpl_sum_complex_*'s state), then
   plain + (GENEXPR_SUM_GENERIC). Compiled code follows the phase at
   compile time, and tests at run time only what CPython's loops test then:
   whether an int fits, and the result's type on leaving a loop. Types are
   promoted only before an addition: a promotion restarts the instruction,
   which would add again. */

/* the compensated sum (bltinmodule.c's float loop, or its cs_add and
   cs_to_double) */
static double
cimpl_cs_hi(double hi, double x)
{
    return psyco_addsd(hi, x);
}

static double
cimpl_cs_lo(double hi, double lo, double x)
{
    double t = hi + x;
    if (fabs(hi) >= fabs(x))
        lo += (hi - t) + x;
    else
        lo += (x - t) + hi;
    return lo;
}

/* the sum's double: the compensation is added only where it can't lose a
   negative zero's sign or turn an infinite or overflowed sum into a NaN */
static double
cimpl_cs_to_double(double hi, double lo)
{
    if (lo && isfinite(lo))
        return hi + lo;
    return hi;
}

#if !LE_HAS_SUM_INT_AS_DOUBLE
/* the float loop's int that fits a C long, as it converts it */
static double
cimpl_long_as_double(PyObject *v)
{
    return (double)PyLong_AsLong(v);
}
#endif

#if LE_HAS_SUM_COMPLEX_COMPENSATED
/* the complex loop's state: a bytearray of the real and the imaginary
   parts' compensated sums, (sum, compensation) each */
static PyObject *
cimpl_sum_complex_begin(PyObject *z)
{
    PyObject *box = PyByteArray_FromStringAndSize(NULL, 4 * sizeof(double));
    double *d;
    if (box == NULL)
        return NULL;
    d = (double *)PyByteArray_AS_STRING(box);
    d[0] = PyComplex_RealAsDouble(z);
    d[1] = 0.0;
    d[2] = PyComplex_ImagAsDouble(z);
    d[3] = 0.0;
    return box;
}

static void
complex_box_add(double *d, double x)
{
    double hi = d[0];
    d[0] = cimpl_cs_hi(hi, x);
    d[1] = cimpl_cs_lo(hi, d[1], x);
}

static PyObject *
complex_box_value(PyObject *box)
{
    double *d = (double *)PyByteArray_AS_STRING(box);
    return PyComplex_FromDoubles(cimpl_cs_to_double(d[0], d[1]),
                                 cimpl_cs_to_double(d[2], d[3]));
}

/* one item of the complex loop: the state itself (a new reference) while
   the loop goes on, or the result of leaving it, the sum + item; NULL on
   error */
static PyObject *
cimpl_sum_complex_step(PyObject *box, PyObject *item)
{
    double *d = (double *)PyByteArray_AS_STRING(box);
    PyObject *result, *x;
    if (PyComplex_CheckExact(item)) {
        Py_complex z = PyComplex_AsCComplex(item);
        complex_box_add(d, z.real);
        d += 2;
        complex_box_add(d, z.imag);
    }
#if LE_HAS_SUM_EXACT_NUMBERS
    else if (PyLong_CheckExact(item)) {
#else
    else if (PyLong_Check(item)) {
#endif
        double value = PyLong_AsDouble(item);
        if (value == -1.0 && PyErr_Occurred())
            return NULL;
        complex_box_add(d, value);
    }
#if LE_HAS_SUM_EXACT_NUMBERS
    else if (PyFloat_CheckExact(item))
#else
    else if (PyFloat_Check(item))
#endif
        complex_box_add(d, PyFloat_AS_DOUBLE(item));
    else {
        result = complex_box_value(box);
        if (result == NULL)
            return NULL;
        x = PyNumber_Add(result, item);
        Py_DECREF(result);
        return x;
    }
    Py_INCREF(box);
    return box;
}

static PyObject *
cimpl_sum_complex_end(PyObject *box)
{
    return complex_box_value(box);
}
#endif

/* 1 if x's type is tp at run time, known from then on; 0 if not; -1 on
   error. A run-time test, not a promotion. */
static int
sum_type_is(PsycoObject *po, vinfo_t *x, PyTypeObject *tp)
{
    PyTypeObject *known = Psyco_KnownType(x);
    vinfo_t *vtp;
    condition_code_t cc;
    bool t;
    if (known != NULL)
        return known == tp;
    vtp = psyco_get_field(po, x, OB_type);
    if (vtp == NULL)
        return -1;
    cc = integer_cmp_i(po, vtp, (long)tp, Py_EQ);
    if (cc == CC_ERROR) {
        vinfo_decref(vtp, po);
        return -1;
    }
    t = runtime_condition_t(po, cc);
    vinfo_decref(vtp, po);
    if (!t)
        return 0;
    Psyco_AssertType(po, x, tp);
    return 1;
}

/* a value whose type is known to be tp, for its later uses */
static void
sum_know_type(PsycoObject *po, vinfo_t *v, PyTypeObject *tp)
{
    if (!is_compiletime(v->source) && Psyco_KnownType(v) == NULL)
        Psyco_AssertType(po, v, tp);
}

static int
sum_rank(int phase)
{
    switch (phase) {
        case 0:
            return 0;
        case GENEXPR_SUM:
            return 1;
        case GENEXPR_SUM_FLOAT:
            return 2;
        case GENEXPR_SUM_COMPLEX:
            return 3;
        default:
            return 4;
    }
}

/* the phase that 'x' (consumed), the result after leaving phase 'after'
   (0 at the start), goes on in: the first later loop whose test it passes */
static bool
sum_enter(PsycoObject *po, int after, vinfo_t *x, int *phase, vinfo_t **acc,
          vinfo_t **comp)
{
    int r = sum_rank(after), t;
    *comp = psyco_vi_Zero();
    if (r < 1) {
        if ((t = sum_type_is(po, x, &PyLong_Type)) < 0)
            goto fail;
        if (t) {
            if (!PsycoLong_IsVirtual(x) && !is_compiletime(x->source)) {
                vinfo_t *fits = psyco_generic_call(
                    po, cimpl_long_fits,
                    CfReturnTypeInt | CfNoPython | CfNoBlock, "v", x);
                if (fits == NULL || (t = runtime_NON_NULL_t(po, fits)) < 0)
                    goto fail;
            }
            else if (is_compiletime(x->source))
                t = cimpl_long_fits(
                    (PyObject *)CompileTime_Get(x->source)->value);
            if (t) {
                *phase = GENEXPR_SUM;
                *acc = x;
                return true;
            }
        }
    }
    if (r < 2) {
        if ((t = sum_type_is(po, x, &PyFloat_Type)) < 0)
            goto fail;
        if (t) {
            *phase = GENEXPR_SUM_FLOAT;
            *acc = x;
            return true;
        }
    }
#if LE_HAS_SUM_COMPLEX_COMPENSATED
    if (r < 3) {
        if ((t = sum_type_is(po, x, &PyComplex_Type)) < 0)
            goto fail;
        if (t) {
            vinfo_t *box = psyco_generic_call(po, cimpl_sum_complex_begin,
                                              CfCommonNewRefPyObject, "v", x);
            vinfo_decref(x, po);
            if (box == NULL) {
                vinfo_decref(*comp, po);
                return false;
            }
            *phase = GENEXPR_SUM_COMPLEX;
            *acc = box;
            return true;
        }
    }
#endif
    *phase = GENEXPR_SUM_GENERIC;
    *acc = x;
    return true;
fail:
    vinfo_decref(*comp, po);
    vinfo_decref(x, po);
    return false;
}

/* the start of a sum(): 'start' is its start argument, or NULL for 0 */
static bool
psyco_sum_start(PsycoObject *po, vinfo_t *start, int *phase, vinfo_t **acc,
                vinfo_t **comp)
{
    vinfo_t *x;
    if (start != NULL) {
        vinfo_incref(start);
        x = start;
    }
    else
        x = PsycoLong_FROM_LONG(po, psyco_vi_Zero());
    if (x == NULL)
        return false;
    return sum_enter(po, 0, x, phase, acc, comp);
}

/* the float loop's step for an exact float or int's double 'xd' */
static bool
sum_float_add(PsycoObject *po, vinfo_t **acc, vinfo_t **comp, vinfo_t *xd,
              bool compensated)
{
    vinfo_t *hi = PsycoFloat_AS_DOUBLE(po, *acc), *nhi, *nlo;
    if (hi == NULL)
        return false;
    nhi = psyco_generic_call(
        po, cimpl_cs_hi, CfPure | CfReturnTypeDouble | CfNoPython | CfNoBlock,
        "dd", hi, xd);
    if (nhi == NULL)
        return false;
    if (compensated) {
        nlo = psyco_generic_call(
            po, cimpl_cs_lo,
            CfPure | CfReturnTypeDouble | CfNoPython | CfNoBlock, "ddd", hi,
            *comp, xd);
        if (nlo == NULL) {
            vinfo_decref(nhi, po);
            return false;
        }
        vinfo_decref(*comp, po);
        *comp = nlo;
    }
    vinfo_decref(*acc, po);
    *acc = PsycoFloat_FROM_DOUBLE(nhi);
    return true;
}

/* the float loop's double: a new reference */
static vinfo_t *
sum_float_value(PsycoObject *po, vinfo_t *acc, vinfo_t *comp)
{
    vinfo_t *hi = PsycoFloat_AS_DOUBLE(po, acc), *d;
    if (hi == NULL)
        return NULL;
    d = psyco_generic_call(
        po, cimpl_cs_to_double,
        CfPure | CfReturnTypeDouble | CfNoPython | CfNoBlock, "dd", hi, comp);
    return d != NULL ? PsycoFloat_FROM_DOUBLE(d) : NULL;
}

/* one item of a sum() in its phase: *acc and *comp (and *phase) replaced
   by the next ones; false on error, leaving them */
DEFINEFN
bool
psyco_sum_step(PsycoObject *po, int *phase, vinfo_t **acc, vinfo_t **comp,
               vinfo_t *item)
{
    PyTypeObject *tp;
    vinfo_t *x, *res, *xd;
    vinfo_t *nacc = *acc, *ncomp = *comp;
    int nphase = *phase;
    if (*phase == GENEXPR_SUM_GENERIC) {
        if (Psyco_KnownType(*acc) != NULL)
            x = PsycoNumber_Add(po, *acc, item);
        else
            x = psyco_generic_call(po, PyNumber_Add, CfCommonNewRefPyObject,
                                   "vv", *acc, item);
        if (x == NULL)
            return false;
        vinfo_decref(*acc, po);
        *acc = x;
        return true;
    }
#if LE_HAS_SUM_COMPLEX_COMPENSATED
    if (*phase == GENEXPR_SUM_COMPLEX) {
        condition_code_t cc;
        x = psyco_generic_call(po, cimpl_sum_complex_step,
                               CfCommonNewRefPyObject, "vv", *acc, item);
        if (x == NULL)
            return false;
        cc = integer_cmp(po, x, *acc, Py_EQ);
        if (cc == CC_ERROR) {
            vinfo_decref(x, po);
            return false;
        }
        if (!runtime_condition_t(po, cc))
            *phase = GENEXPR_SUM_GENERIC;
        vinfo_decref(*acc, po);
        *acc = x;
        return true;
    }
#endif
    /* every promotion first, before anything adds */
    tp = Psyco_NeedType(po, item);
    if (tp == NULL)
        return false;
    if (*phase == GENEXPR_SUM) {
        bool is_int = tp == &PyLong_Type || tp == &PyBool_Type;
        if (is_int) {
            x = sum_int_add(po, *acc, item);
            if (x != NULL) {
                vinfo_decref(*acc, po);
                *acc = x;
                return true;
            }
            if (PycException_Occurred(po))
                return false;
        }
        /* the int loop ends: its total + item */
        sum_know_type(po, *acc, &PyLong_Type);
        x = PsycoNumber_Add(po, *acc, item);
        if (x == NULL)
            return false;
        if (is_int) {
            /* an int, which goes on with plain + */
            sum_know_type(po, x, &PyLong_Type);
            vinfo_decref(*acc, po);
            *acc = x;
            *phase = GENEXPR_SUM_GENERIC;
            return true;
        }
        if (!sum_enter(po, GENEXPR_SUM, x, &nphase, &nacc, &ncomp))
            return false;
        vinfo_decref(*acc, po);
        vinfo_decref(*comp, po);
        *phase = nphase;
        *acc = nacc;
        *comp = ncomp;
        return true;
    }
    /* the float loop */
    sum_know_type(po, *acc, &PyFloat_Type);
    if (tp == &PyFloat_Type) {
        xd = PsycoFloat_AS_DOUBLE(po, item);
        return xd != NULL && sum_float_add(po, acc, comp, xd, true);
    }
#if LE_HAS_SUM_EXACT_NUMBERS
    if (tp == &PyLong_Type) {
#else
    if (PyType_IsSubtype(tp, &PyLong_Type)) {
#endif
#if LE_HAS_SUM_INT_AS_DOUBLE
        bool ok;
        xd = PsycoLong_AsDouble(po, item);
        if (xd == NULL)
            return false;
        ok = sum_float_add(po, acc, comp, xd, true);
        vinfo_decref(xd, po);
        return ok;
#else
        /* added as a C long, with plain +; one that doesn't fit ends the
           loop */
        bool ok;
        vinfo_t *fits;
        int t;
        if (PsycoLong_IsVirtual(item)) {
            xd = psyco_generic_call(
                po, cimpl_fp_from_long,
                CfPure | CfReturnTypeDouble | CfNoPython | CfNoBlock, "v",
                item->array->items[iLONG_VALUE]);
            if (xd == NULL)
                return false;
        }
        else {
            if (is_compiletime(item->source))
                t = cimpl_long_fits(
                    (PyObject *)CompileTime_Get(item->source)->value);
            else {
                fits = psyco_generic_call(
                    po, cimpl_long_fits,
                    CfReturnTypeInt | CfNoPython | CfNoBlock, "v", item);
                if (fits == NULL || (t = runtime_NON_NULL_t(po, fits)) < 0)
                    return false;
            }
            xd = !t ? NULL
                    : psyco_generic_call(
                          po, cimpl_long_as_double,
                          CfReturnTypeDouble | CfNoPython | CfNoBlock, "v",
                          item);
            if (t && xd == NULL)
                return false;
        }
        if (xd != NULL) {
            ok = sum_float_add(po, acc, comp, xd, false);
            vinfo_decref(xd, po);
            return ok;
        }
#endif
    }
    /* the float loop ends: its result + item */
    res = sum_float_value(po, *acc, *comp);
    if (res == NULL)
        return false;
    x = PsycoNumber_Add(po, res, item);
    vinfo_decref(res, po);
    if (x == NULL)
        return false;
    if (!sum_enter(po, GENEXPR_SUM_FLOAT, x, &nphase, &nacc, &ncomp))
        return false;
    vinfo_decref(*acc, po);
    vinfo_decref(*comp, po);
    *phase = nphase;
    *acc = nacc;
    *comp = ncomp;
    return true;
}

/* the sum's result, a new reference */
DEFINEFN
vinfo_t *
psyco_sum_result(PsycoObject *po, int phase, vinfo_t *acc, vinfo_t *comp)
{
    if (phase == GENEXPR_SUM_FLOAT)
        return sum_float_value(po, acc, comp);
#if LE_HAS_SUM_COMPLEX_COMPENSATED
    if (phase == GENEXPR_SUM_COMPLEX)
        return psyco_generic_call(po, cimpl_sum_complex_end,
                                  CfCommonNewRefPyObject, "v", acc);
#endif
    vinfo_incref(acc);
    return acc;
}
#endif /* LE_HAS_SUM_COMPENSATED */

/*** sum, min, max, any and all of a compact list ***/

/* sum() of a list of at least one raw float, or a repeat of one, as
   builtin_sum_impl adds it: its start, the int 0, and the first float as
   float_add adds them, then its float loop */
static double
cimpl_list_sum_floats(le_compact_list_t *c)
{
    int repeated = LE_LIST_REPEATED(
        LE_LIST_KIND((le_layout_t *)LE_COMPACT_POINTER(c->head)));
    uintptr_t *items = repeated >= 0 ? &c->value : c->items;
    double hi, x;
    Py_ssize_t i;
#if LE_HAS_SUM_COMPENSATED
    double lo = 0.0;
#endif
    x = le_float_word(items[0]);
    hi = psyco_addsd(0.0, x);
    for (i = 1; i < c->size; i++) {
        x = le_float_word(items[repeated >= 0 ? 0 : i]);
#if LE_HAS_SUM_COMPENSATED
        lo = cimpl_cs_lo(hi, lo, x);
        hi = cimpl_cs_hi(hi, x);
#else
        hi = psyco_addsd(hi, x);
#endif
    }
#if LE_HAS_SUM_COMPENSATED
    return cimpl_cs_to_double(hi, lo);
#else
    return hi;
#endif
}

static const char *const reduce_names[REDUCES] = {"sum", "min", "max", "any",
                                                  "all"};
/* the builtins themselves, which a compact list's iterator is given */

/* the condition that compact list x, of layout l, is empty */
static condition_code_t
list_empty(PsycoObject *po, vinfo_t *x, le_layout_t *l)
{
    condition_code_t cc;
    vinfo_t *size = PsycoBlock_Size(po, x, l);
    if (size == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, size, 0, Py_EQ);
    vinfo_decref(size, po);
    return cc;
}

/* sum(x), min(x), max(x), any(x) or all(x) ('which') of a list x that
   is or goes compact, which stays so: on raw items, LeJIT's own loop over
   them, where it gives CPython's result and runs no Python; else
   CPython's builtin over an iterator of x's items. VINFO_OK where x is
   no such list. */
static vinfo_t *
list_reduce(PsycoObject *po, int which, vinfo_t *x)
{
    le_layout_t *l;
    vinfo_t *block, *w, *r;
    condition_code_t cc;
    int kind, repeated;
    switch (PsycoList_Block(po, x, &l)) {
        case 0:
            return VINFO_OK;
        case -1:
            return NULL;
    }
    block = x->array->items[iCOMPACT_BLOCK];
    kind = LE_LIST_KIND(l);
    repeated = LE_LIST_REPEATED(kind);
    if (repeated == LE_SLOT_INT || repeated == LE_SLOT_FLOAT)
        kind = repeated;
    switch (which) {
        case REDUCE_ANY:
        case REDUCE_ALL:
            if (kind == LE_LIST_OBJECT || repeated == LE_SLOT_OBJECT)
                break;
            w = psyco_generic_call(po, le_list_truth,
                                   CfReturnTypeLong | CfNoPython | CfNoBlock,
                                   "vl", block, (long)(which == REDUCE_ALL));
            return w == NULL ? NULL : PsycoBool_FROM_WORD(w);
        case REDUCE_SUM:
            if (kind == LE_LIST_FLOAT) {
                cc = list_empty(po, x, l);
                if (cc == CC_ERROR)
                    return NULL;
                if (runtime_condition_f(po, cc))
                    return PsycoLong_FROM_LONG(po, psyco_vi_Zero());
                w = psyco_generic_call(
                    po, cimpl_list_sum_floats,
                    CfReturnTypeDouble | CfNoPython | CfNoBlock, "v", block);
                return w == NULL ? NULL : PsycoFloat_FROM_DOUBLE(w);
            }
            if (kind != LE_LIST_INT && kind != LE_LIST_EMPTY &&
                repeated != LE_SLOT_TRUE && repeated != LE_SLOT_FALSE)
                break;
            w = psyco_generic_call(po, le_list_sum_ints,
                                   CfReturnTypeLong | CfNoPython | CfNoBlock,
                                   "v", block);
            if (w == NULL)
                return NULL;
            cc = integer_cmp_i(po, w, LONG_MIN, Py_EQ);
            if (cc == CC_ERROR) {
                vinfo_decref(w, po);
                return NULL;
            }
            if (!runtime_condition_f(po, cc))
                return PsycoLong_FROM_LONG(po, w);
            vinfo_decref(w, po);
            r = psyco_generic_call(po, le_list_sum_wide,
                                   CfCommonNewRefPyObject | CfNoPython, "v",
                                   block);
            if (r != NULL)
                Psyco_AssertType(po, r, &PyLong_Type);
            return r;
        default:
            if (kind != LE_LIST_INT && kind != LE_LIST_FLOAT)
                break;
            cc = list_empty(po, x, l);
            if (cc == CC_ERROR)
                return NULL;
            if (runtime_condition_f(po, cc))
                break; /* CPython's error */
            w = psyco_generic_call(po,
                                   kind == LE_LIST_INT
                                       ? (void *)le_list_minmax_ints
                                       : (void *)le_list_minmax_floats,
                                   CfReturnTypeLong | CfNoPython | CfNoBlock,
                                   "vl", block, (long)(which == REDUCE_MIN));
            if (w == NULL)
                return NULL;
            return kind == LE_LIST_INT ? PsycoLong_FROM_LONG(po, w)
                                       : PsycoCompact_FloatValue(po, w);
    }
    r = psyco_generic_call(po, le_list_call_with, CfCommonNewRefPyObject,
                           "lvl", (long)reduce_fn[which], block, 0L);
    if (r != NULL && (which == REDUCE_ANY || which == REDUCE_ALL))
        Psyco_AssertType(po, r, &PyBool_Type);
    return r;
}

/* builtin_sum_impl (Python/bltinmodule.c) is a left fold of PyNumber_Add
   from start (default 0); its C fast path for exact ints gives the same
   results, and so does its one for floats except where SUM_COMPENSATED,
   where every sum() is CPython's. Compiled only when the length is known
   now: a tuple built here or a constant tuple. Every type is promoted before
   the first addition: a user __add__ must not run twice. A str, bytes or
   bytearray start raises, and anything else (lists, iterators: items that are
   not frame values can't be promoted) is CPython's, as before. */
static vinfo_t *
pbuiltin_sum(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    int n = PsycoTuple_Load(vargs);
    int i, k;

    vinfo_t *vit, *result, *x;
    PyTypeObject *tp;
    if (n != 1 && n != 2)
        goto fallback;
    switch (args_gen_iter(po, vargs, 0, 1, 0, &x)) {
        case 1:
            result = pbuiltin_sum(po, vself, x);
            vinfo_decref(x, po);
            return result;
        case -1:
            return NULL;
    }
    vit = PsycoTuple_GET_ITEM(vargs, 0);
    if (n == 1) {
        result = list_reduce(po, REDUCE_SUM, vit);
        if (result != VINFO_OK)
            return result;
    }
    if (psyco_genexpr_fusable(po, vit)) {
        if (n == 2) {
            tp = Psyco_NeedType(po, PsycoTuple_GET_ITEM(vargs, 1));
            if (tp == NULL)
                return NULL;
            if (PyType_IsSubtype(tp, &PyUnicode_Type) ||
                PyType_IsSubtype(tp, &PyBytes_Type) ||
                PyType_IsSubtype(tp, &PyByteArray_Type))
                goto fallback; /* sum() raises its own TypeError */
        }
        switch (psyco_genexpr_fuse(po, vit)) {
            case 0:
                goto fallback;
            case -1:
                return NULL;
        }
        return genexpr_consume(po, vit, GENEXPR_SUM, NULL,
                               n == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : NULL);
    }
    if (is_compiletime(vit->source)) {
        if (!PyTuple_CheckExact(
                (PyObject *)CompileTime_Get(vit->source)->value))
            goto fallback;
    }
    else if (Psyco_KnownType(vit) != &PyTuple_Type)
        goto fallback;
    k = PsycoTuple_Load(vit);
    if (k < 0)
        goto fallback;
    if (n == 2) {
        tp = Psyco_NeedType(po, PsycoTuple_GET_ITEM(vargs, 1));
        if (tp == NULL)
            return NULL;
        if (PyType_IsSubtype(tp, &PyUnicode_Type) ||
            PyType_IsSubtype(tp, &PyBytes_Type) ||
            PyType_IsSubtype(tp, &PyByteArray_Type))
            goto fallback;
    }
    for (i = 0; i < k; i++)
        if (Psyco_NeedType(po, PsycoTuple_GET_ITEM(vit, i)) == NULL)
            return NULL;
#if LE_HAS_SUM_COMPENSATED
    {
        int phase;
        vinfo_t *comp;
        if (!psyco_sum_start(po, n == 2 ? PsycoTuple_GET_ITEM(vargs, 1) : NULL,
                             &phase, &result, &comp))
            return NULL;
        for (i = 0; i < k; i++)
            if (!psyco_sum_step(po, &phase, &result, &comp,
                                PsycoTuple_GET_ITEM(vit, i)))
                break;
        x = i < k ? NULL : psyco_sum_result(po, phase, result, comp);
        vinfo_decref(result, po);
        vinfo_decref(comp, po);
        return x;
    }
#else
    if (n == 2) {
        result = PsycoTuple_GET_ITEM(vargs, 1);
        vinfo_incref(result);
    }
    else
        result = PsycoLong_FROM_LONG(po, psyco_vi_Zero());
    for (i = 0; i < k && result != NULL; i++) {
        x = psyco_sum_add(po, result, PsycoTuple_GET_ITEM(vit, i));
        vinfo_decref(result, po);
        result = x;
    }
    return result;
#endif
fallback:
    return PsycoCFunction_CallFast(po, cimpl_sum, sum_flags, vself, vargs);
}

/* An exact float's whole part (trunc or round-half-even) as an int, or
   NULL in *out (with true returned) if it doesn't fit a long: then the
   caller asks CPython, which raises for NaN and infinities or builds a
   big int. */
static bool
float_whole_to_int(PsycoObject *po, vinfo_t *vf, bool round_even,
                   vinfo_t **out)
{
    vinfo_t *vd, *vw;
    int r;
    *out = NULL;
    vd = PsycoFloat_AS_DOUBLE(po, vf); /* borrowed */
    if (vd == NULL)
        return false;
    vw = round_even ? PsycoFloat_RoundEven(po, vd) : PsycoFloat_Trunc(po, vd);
    if (vw == NULL)
        return false;
    r = PsycoFloat_WholeToLong(po, vw, out);
    vinfo_decref(vw, po);
    return r >= 0;
}

/* builtin_round (Python/bltinmodule.c) without ndigits calls
   type(number).__round__(): for an exact int that is long_round ->
   long_long, the same object; for an exact float float___round___impl,
   round half to even then PyLong_FromDouble. */
static vinfo_t *
pbuiltin_round(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    vinfo_t *v, *x;
    PyTypeObject *tp;
    if (PsycoTuple_Load(vargs) == 1) {
        v = PsycoTuple_GET_ITEM(vargs, 0);
        tp = Psyco_NeedType(po, v);
        if (tp == NULL)
            return NULL;
        if (tp == &PyLong_Type) {
            vinfo_incref(v);
            return v;
        }
        if (tp == &PyFloat_Type) {
            if (!float_whole_to_int(po, v, true, &x))
                return NULL;
            if (x != NULL)
                return x;
        }
    }
    return PsycoCFunction_CallFast(po, cimpl_round, round_flags, vself, vargs);
}

/* super() with no arguments: typeobject.c:super_init's frame lookup, with
   the frame being the compiled one, which a direct call (psyfunc.c) never
   makes real. 'argc' is the code's co_argcount, 'obj' its first local and
   'objcell' the cell holding the first argument instead, if any. */
static PyObject *
cimpl_super_noargs(long argc, PyObject *obj, PyObject *objcell,
                   PyObject *classcell)
{
    PyObject *type;
    if (argc == 0) {
        PyErr_SetString(PyExc_RuntimeError, LE_MSG_SUPER_NO_ARGS);
        return NULL;
    }
    if (obj == NULL && objcell != NULL)
        obj = PyCell_GET(objcell);
    if (obj == NULL) {
        PyErr_SetString(PyExc_RuntimeError, LE_MSG_SUPER_ARG0_DELETED);
        return NULL;
    }
    if (classcell == NULL) {
        PyErr_SetString(PyExc_RuntimeError, LE_MSG_SUPER_NO_CLASS_CELL);
        return NULL;
    }
    if (!PyCell_Check(classcell)) {
        PyErr_SetString(PyExc_RuntimeError, "super(): bad __class__ cell");
        return NULL;
    }
    type = PyCell_GET(classcell);
    if (type == NULL) {
        PyErr_SetString(PyExc_RuntimeError, LE_MSG_SUPER_EMPTY_CLASS_CELL);
        return NULL;
    }
    if (!PyType_Check(type)) {
        PyErr_Format(PyExc_RuntimeError, LE_MSG_SUPER_CLASS_NOT_TYPE,
                     Py_TYPE(type)->tp_name);
        return NULL;
    }
    return PyObject_CallFunctionObjArgs((PyObject *)&PySuper_Type, type, obj,
                                        NULL);
}

static vinfo_t *
psuper_noargs(PsycoObject *po)
{
    PyCodeObject *co = po->pr.co;
    Py_ssize_t i, ncells = le_code_ncells(co);
    int fv = psyco_class_cell(co);
    vinfo_t *obj, *objcell = NULL, *classcell = NULL, *zero, *r;
    zero = psyco_vi_Zero();
    /* the first argument, or the cell it went into */
    obj = co->co_argcount > 0 && !le_code_local_is_cell(co, 0)
              ? LOC_LOCALS_PLUS[0]
              : zero;
    if (obj == NULL)
        obj = zero;
    for (i = 0; i < ncells; i++)
        if (le_code_cell_arg(co, (int)i) == 0)
            objcell = LOC_LOCALS_PLUS[le_code_cell_slot(co, (int)i)];
    if (fv >= 0)
        classcell = LOC_LOCALS_PLUS[le_code_free_slot(co, fv)];
    r = psyco_generic_call(po, cimpl_super_noargs, CfCommonNewRefPyObject,
                           "lvvv", (long)co->co_argcount, obj,
                           objcell ? objcell : zero,
                           classcell ? classcell : zero);
    vinfo_decref(zero, po);
    return r;
}

/* list(x), tuple(x), set(x) or frozenset(x) ('tp') of a list x that is or
   goes compact, which stays so: a compact copy, a tuple made from its
   block, or the set CPython makes from an iterator of its items;
   VINFO_OK where x is no such list */
static vinfo_t *
list_made(PsycoObject *po, PyTypeObject *tp, vinfo_t *x)
{
    le_layout_t *l;
    vinfo_t *r;
    switch (PsycoList_Block(po, x, &l)) {
        case 0:
            return VINFO_OK;
        case -1:
            return NULL;
    }
    if (tp == &PyList_Type)
        return PsycoList_Copy(po, x, l);
    if (tp == &PyTuple_Type)
        r = PsycoList_AsTuple(po, x);
    else
        r = psyco_generic_call(po, le_list_call_with, CfCommonNewRefPyObject,
                               "lvl", (long)tp,
                               x->array->items[iCOMPACT_BLOCK], 0L);
    if (r != NULL)
        Psyco_AssertType(po, r, tp);
    return r;
}

/* range(a, ...) with 'n' arguments: range_new takes PyNumber_Index of
   each in order, so an instance's __index__ is called first (up to the
   first argument that is neither such an instance nor an int) */
static vinfo_t *
range_call(PsycoObject *po, vinfo_t *vtype, vinfo_t *varg, vinfo_t *vkw, int n)
{
    vinfo_t *args[3], *x = VINFO_OK, *vargs;
    int i, r;
    bool converted = false;
    /* the types are promoted before any method runs */
    for (i = 0; i < n; i++) {
        args[i] = PsycoTuple_GET_ITEM(varg, i);
        if (Psyco_NeedType(po, args[i]) == NULL)
            return NULL;
    }
    for (i = 0; i < n; i++) vinfo_incref(args[i]);
    for (i = 0; i < n && Psyco_KnownType(args[i]) != &PyLong_Type; i++) {
        x = PsycoSpecial_Index(po, args[i]);
        if (x == NULL || x == VINFO_OK)
            break;
        vinfo_decref(args[i], po);
        args[i] = x;
        converted = true;
    }
    /* a method's result of a type not known is not promoted */
    for (i = 0; i < n && Psyco_KnownType(args[i]) != NULL; i++);
    if (x != NULL) {
        r = i < n ? 0 : PsycoRange_New(po, args, n, &x);
        if (r == 0) {
            vargs = converted ? PsycoTuple_New(n, args) : varg;
            x = psyco_residual_call(po, PyObject_Call, vtype, vargs, vkw);
            if (converted)
                vinfo_decref(vargs, po);
        }
        else if (r < 0)
            x = NULL;
    }
    for (i = 0; i < n; i++) vinfo_decref(args[i], po);
    return x;
}

/* type_call (Objects/typeobject.c) for type(x), int(x) and float(x) with
   one positional argument of an exact type, for bool(x), and for a heap
   class already known (ptypeobject.c:psyco_heap_type_call); everything
   else is PyObject_Call, which calls a type through its tp_vectorcall
   where it has one, as ceval's calls do, and type_call otherwise.
   type(x): the "ugly exception", the type itself. int(x): long_new_impl ->
   PyNumber_Long, which returns an exact int unchanged and uses nb_int
   (float___trunc___impl) for a float. float(x): float_new_impl ->
   PyNumber_Float, which returns an exact float unchanged and uses nb_float
   (long_float -> PyLong_AsDouble) for an int. Only a static type
   callee is promoted: a promoted class would be kept alive by the compiled
   code (freeing.namedtuple_code_dies). */
static vinfo_t *
ptype_call(PsycoObject *po, vinfo_t *vtype, vinfo_t *varg, vinfo_t *vkw)
{
    PyObject *t;
    PyTypeObject *tp;
    vinfo_t *v, *x;
    int fuse, m;
    /* a class's call makes calls of its own: none is the instruction's */
    po->pr.main_call = 0;
    m = psyco_atcompiletime_static_type(po, vtype, &t);
    if (m < 0)
        return NULL;
    /* super(): also when the callee isn't known, if this code has the
       __class__ cell super() would look for */
    if (psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 0) {
        if (m != 0 && t == (PyObject *)&PySuper_Type)
            return psuper_noargs(po);
        if (m == 0 && psyco_class_cell(po->pr.co) >= 0) {
            condition_code_t cc =
                integer_cmp_i(po, vtype, (long)&PySuper_Type, Py_EQ);
            if (cc == CC_ERROR)
                return NULL;
            if (runtime_condition_f(po, cc))
                return psuper_noargs(po);
        }
    }
    if (m != 0 && t == (PyObject *)&PyRange_Type && psyco_knowntobe(vkw, 0)) {
        int n = PsycoTuple_Load(varg);
        if (n >= 1 && n <= 3)
            return range_call(po, vtype, varg, vkw, n);
        goto fallback;
    }
    /* reversed(range(...)): range is immutable, so its __reversed__ is
       range_reverse */
    if (m != 0 && t == (PyObject *)&PyReversed_Type &&
        psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 1) {
        int r = PsycoRange_Reversed(po, PsycoTuple_GET_ITEM(varg, 0), &x);
        if (r < 0)
            return NULL;
        if (r > 0)
            return x;
    }
    if (m != 0 && t == (PyObject *)&PySet_Type && psyco_knowntobe(vkw, 0) &&
        PsycoTuple_Load(varg) == 0)
        return PsycoSet_New(po);
    if (m != 0 && t == (PyObject *)&PyFrozenSet_Type &&
        psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 1) {
        x = PsycoSet_Frozen(po, PsycoTuple_GET_ITEM(varg, 0));
        if (x != NULL || PycException_Occurred(po))
            return x;
    }
    /* an instance iterated in compiled code: a generator, which the
       branches below take (ptypeobject.h:PsycoInstance_GenIter) */
    if (m != 0 && psyco_knowntobe(vkw, 0)) {
        int n = PsycoTuple_Load(varg), first = 0, end = n, sizes = 0;
        if (t == (PyObject *)&PyList_Type)
            sizes = LE_HAS_LIST_INIT_SIZES ? 1 | GENITER_SIZE_FIRST : 1;
        else if (t == (PyObject *)&PyTuple_Type)
            sizes = LE_HAS_TUPLE_LENGTH_HINT;
        if (t == (PyObject *)&PyEnum_Type)
            end = 1;
        else if (t == (PyObject *)&PyMap_Type)
            first = 1;
        else if (t == (PyObject *)&PyFilter_Type)
            first = 1, end = n == 2 ? 2 : 0;
        else if (t != (PyObject *)&PyZip_Type &&
                 ((t != (PyObject *)&PyList_Type &&
                   t != (PyObject *)&PyTuple_Type &&
                   t != (PyObject *)&PySet_Type &&
                   t != (PyObject *)&PyFrozenSet_Type) ||
                  n != 1))
            end = 0;
        switch (args_gen_iter(po, varg, first, end, sizes, &x)) {
            case 1:
                v = ptype_call(po, vtype, x, vkw);
                vinfo_decref(x, po);
                return v;
            case -1:
                return NULL;
        }
    }
    /* over generators, stepped by a for loop as its own */
    if (m != 0 && psyco_knowntobe(vkw, 0) &&
        (t == (PyObject *)&PyEnum_Type || t == (PyObject *)&PyZip_Type ||
         t == (PyObject *)&PyMap_Type || t == (PyObject *)&PyFilter_Type)) {
        int r = psyco_iter_over_new(po, (PyTypeObject *)t, varg, &x);
        if (r < 0)
            return NULL;
        if (r > 0)
            return x;
    }
    if (m != 0 && psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 1 &&
        (t == (PyObject *)&PyList_Type || t == (PyObject *)&PyTuple_Type ||
         t == (PyObject *)&PySet_Type || t == (PyObject *)&PyFrozenSet_Type ||
         t == (PyObject *)&PyDict_Type) &&
        (fuse = psyco_genexpr_fuse(po, PsycoTuple_GET_ITEM(varg, 0))) != 0) {
        if (fuse < 0)
            return NULL;
        return genexpr_consume(
            po, PsycoTuple_GET_ITEM(varg, 0),
            t == (PyObject *)&PySet_Type || t == (PyObject *)&PyFrozenSet_Type
                ? GENEXPR_SET
            : t == (PyObject *)&PyDict_Type ? GENEXPR_DICT
                                            : GENEXPR_LIST,
            (PyTypeObject *)t, NULL);
    }
    if (m != 0 && psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 1 &&
        (t == (PyObject *)&PyList_Type || t == (PyObject *)&PyTuple_Type ||
         t == (PyObject *)&PySet_Type || t == (PyObject *)&PyFrozenSet_Type)) {
        vinfo_t *words[3];
        if (t == (PyObject *)&PyList_Type &&
            PsycoRange_Words(PsycoTuple_GET_ITEM(varg, 0), words)) {
            x = PsycoList_FromRange(po, words);
            if (x != VINFO_OK)
                return x;
        }
        x = list_made(po, (PyTypeObject *)t, PsycoTuple_GET_ITEM(varg, 0));
        if (x != VINFO_OK)
            return x;
    }
    /* a class known now (a cached global, a class attribute): its code
       already holds it */
    if (m != 0 && PyType_Check(t) &&
        (((PyTypeObject *)t)->tp_flags & Py_TPFLAGS_HEAPTYPE))
        return psyco_heap_type_call(po, (PyTypeObject *)t, vtype, varg, vkw);
    /* bool(x): bool_new and bool_vectorcall are PyObject_IsTrue */
    if (m != 0 && t == (PyObject *)&PyBool_Type && psyco_knowntobe(vkw, 0) &&
        PsycoTuple_Load(varg) == 1) {
        condition_code_t cc;
        x = PsycoObject_IsTrue(po, PsycoTuple_GET_ITEM(varg, 0));
        if (x == NULL)
            return NULL;
        cc = integer_non_null(po, x);
        vinfo_decref(x, po);
        if (cc == CC_ERROR)
            return NULL;
        return PsycoBool_FromCondition(po, cc);
    }
    /* an instance's __str__, __int__, __float__ or __complex__ */
    if (m != 0 && psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 1) {
        x = PsycoSpecial_Convert(po, (PyTypeObject *)t,
                                 PsycoTuple_GET_ITEM(varg, 0));
        if (x != VINFO_OK)
            return x;
    }
    if (m == 0 || !psyco_knowntobe(vkw, 0) || PsycoTuple_Load(varg) != 1 ||
        (t != (PyObject *)&PyType_Type && t != (PyObject *)&PyLong_Type &&
         t != (PyObject *)&PyFloat_Type))
        goto fallback;
    v = PsycoTuple_GET_ITEM(varg, 0);
    if (t == (PyObject *)&PyType_Type) {
        vinfo_t *vt =
            is_runtime(v->source) ? vinfo_getitem(v, iOB_TYPE) : NULL;
        /* a run-time type already loaded (a megamorphic site's) is not
           forgotten after a call that may assign __class__: read it again */
        if (vt != NULL && is_runtime(vt->source))
            return psyco_get_field(po, v, FMUT(OB_type));
        vt = psyco_get_field(po, v, OB_type);
        /* a standin's object is the builtin's, to type() */
        if (vt != NULL && is_compiletime(vt->source)) {
            PyObject *b = le_standin_builtin(
                (PyObject *)CompileTime_Get(vt->source)->value);
            if (b != NULL) {
                vinfo_decref(vt, po);
                Py_INCREF(b);
                return vinfo_new(CompileTime_NewSk(sk_new((long)b, SkFlagPyObj)));
            }
        }
        return vt;
    }
    tp = Psyco_NeedType(po, v);
    if (tp == NULL)
        return NULL;
    if ((PyObject *)tp == t) {
        vinfo_incref(v);
        return v;
    }
    if (t == (PyObject *)&PyLong_Type && tp == &PyFloat_Type) {
        if (!float_whole_to_int(po, v, false, &x))
            return NULL;
        if (x != NULL)
            return x;
    }
    if (t == (PyObject *)&PyFloat_Type && tp == &PyLong_Type) {
        if ((x = PsycoLong_AsDouble(po, v)) == NULL)
            return NULL;
        return PsycoFloat_FROM_DOUBLE(x);
    }
fallback:
    return psyco_residual_call(po, PyObject_Call, vtype, varg, vkw);
}

/***************************************************************/

INITIALIZATIONFN
void
psyco_bltinmodule_init(void)
{
    /* a meta is registered only if the builtin's ml_flags match the meta's
       (either fastcall convention for Psyco_DefineModuleFast's), otherwise
       lejit._core._unregistered_metas() lists it. A METH_FASTCALL meta takes a
       tuple (pmethodobject.h). */
    PyObject *md = Psyco_DefineMetaModule("builtins");
    PyObject *min, *sort, *iter;
    int i;

    cfunc_builtin_abs = Psyco_DefineModuleFn(md, "abs", METH_O, &builtin_abs);
    cfunc_builtin_callable =
        Psyco_DefineModuleFn(md, "callable", METH_O, &builtin_callable);
    cfunc_builtin_delattr =
        Psyco_DefineModuleFn(md, "delattr", METH_FASTCALL, &builtin_delattr);
    cfunc_builtin_divmod =
        Psyco_DefineModuleFn(md, "divmod", METH_FASTCALL, &builtin_divmod);
    cfunc_builtin_getattr =
        Psyco_DefineModuleFn(md, "getattr", METH_FASTCALL, &builtin_getattr);
    cfunc_builtin_hasattr =
        Psyco_DefineModuleFn(md, "hasattr", METH_FASTCALL, &builtin_hasattr);
    cfunc_builtin_hash =
        Psyco_DefineModuleFn(md, "hash", METH_O, &builtin_hash);
    cfunc_builtin_id = Psyco_DefineModuleFn(md, "id", METH_O, &builtin_id);
    cfunc_builtin_isinstance = Psyco_DefineModuleFn(
        md, "isinstance", METH_FASTCALL, &builtin_isinstance);
    cfunc_builtin_issubclass = Psyco_DefineModuleFn(
        md, "issubclass", METH_FASTCALL, &builtin_issubclass);
    cfunc_builtin_len = Psyco_DefineModuleFn(md, "len", METH_O, &builtin_len);
    iter = Psyco_GetModuleObject(md, "iter", &PyCFunction_Type);
    if (iter != NULL) {
        iter_flags = PyCFunction_GET_FLAGS(iter);
        if (iter_flags == METH_VARARGS || iter_flags == METH_FASTCALL)
            cfunc_builtin_iter =
                Psyco_DefineModuleFn(md, "iter", iter_flags, &builtin_iter);
        Py_DECREF(iter);
    }
    cfunc_builtin_next =
        Psyco_DefineModuleFn(md, "next", METH_FASTCALL, &builtin_next);
    cfunc_builtin_pow =
        Psyco_DefineModuleFn(md, "pow", POW_FLAGS, &builtin_pow);
    Psyco_DefineModuleFn(md, "repr", METH_O, &builtin_repr);
    cfunc_builtin_format =
        Psyco_DefineModuleFn(md, "format", METH_FASTCALL, &builtin_format);
    cfunc_builtin_setattr =
        Psyco_DefineModuleFn(md, "setattr", METH_FASTCALL, &builtin_setattr);
    cimpl_globals =
        Psyco_DefineModuleFn(md, "globals", METH_NOARGS, &pbuiltin_globals);
    min_max_flags = METH_VARARGS | METH_KEYWORDS;
    min = Psyco_GetModuleObject(md, "min", &PyCFunction_Type);
    if (min != NULL && (PyCFunction_GET_FLAGS(min) & METH_FASTCALL)) {
        cimpl_min = Psyco_DefineModuleFast(md, "min", &min_max_flags,
                                           &pbuiltin_min_fast);
        cimpl_max =
            Psyco_DefineModuleFn(md, "max", min_max_flags, &pbuiltin_max_fast);
    }
    else {
        cimpl_min =
            Psyco_DefineModuleFn(md, "min", min_max_flags, &pbuiltin_min);
        cimpl_max =
            Psyco_DefineModuleFn(md, "max", min_max_flags, &pbuiltin_max);
    }
    Py_XDECREF(min);
    Psyco_DefineKeywordsMeta(cimpl_min, pbuiltin_min_kw);
    Psyco_DefineKeywordsMeta(cimpl_max, pbuiltin_max_kw);
    cimpl_round =
        Psyco_DefineModuleFast(md, "round", &round_flags, &pbuiltin_round);
    cimpl_sum = Psyco_DefineModuleFast(md, "sum", &sum_flags, &pbuiltin_sum);
    cimpl_sorted =
        Psyco_DefineModuleFast(md, "sorted", &sorted_flags, &pbuiltin_sorted);
    sort = PyDict_GetItemString(le_type_dict(&PySet_Type), "update");
    if (sort != NULL && Py_TYPE(sort) == &PyMethodDescr_Type) {
        set_update_flags = ((PyMethodDescrObject *)sort)->d_method->ml_flags;
        if (set_update_flags == METH_VARARGS ||
            set_update_flags == METH_FASTCALL)
            cfunc_set_update = Psyco_DefineMethodFn(
                &PySet_Type, "update", set_update_flags, pset_update);
    }
    Psyco_DefineKeywordsMeta(cimpl_sorted, pbuiltin_sorted_kw);
    sorted_fn = PyObject_GetAttrString(md, "sorted");
    sort = PyDict_GetItemString(le_type_dict(&PyList_Type), "sort");
    if (sort != NULL && Py_TYPE(sort) == &PyMethodDescr_Type &&
        ((PyMethodDescrObject *)sort)->d_method->ml_flags ==
            (METH_FASTCALL | METH_KEYWORDS))
        list_sort_fn = ((PyMethodDescrObject *)sort)->d_method->ml_meth;
    cimpl_any = Psyco_DefineModuleFn(md, "any", METH_O, &pbuiltin_any);
    cimpl_all = Psyco_DefineModuleFn(md, "all", METH_O, &pbuiltin_all);
    for (i = 0; i < REDUCES; i++) {
        reduce_fn[i] = PyObject_GetAttrString(md, reduce_names[i]);
        if (reduce_fn[i] == NULL)
            Py_FatalError("lejit: no builtin to reduce compact lists");
    }
    type_call = PyType_Type.tp_call;
    Psyco_DefineMeta(type_call, ptype_call);
    str___class__ = PyUnicode_InternFromString("__class__");
    object_class_descr = _PyType_Lookup(&PyBaseObject_Type, str___class__);
    object_dir_descr =
        PyDict_GetItemString(le_type_dict(&PyBaseObject_Type), "__dir__");
    str___instancecheck__ = PyUnicode_InternFromString("__instancecheck__");
    type_instancecheck = _PyType_Lookup(&PyType_Type, str___instancecheck__);
    Py_XDECREF(md);
}
