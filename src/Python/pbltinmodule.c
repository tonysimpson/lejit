#include "pbltinmodule.h"
#include "../Objects/pweakrefobject.h"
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
#include "../Objects/pstrbuild.h"
#include "../Objects/punicodeobject.h"
#include "../Objects/pbytesobject.h"
#include "../psyfunc.h"
#include "../mergepoints.h"
#include "../initialize.h"
#include "../compact.h"
#include "../codegen.h"
#include "../dispatcher.h"
#include "../mechanisms/recursion.h"
#include "../Objects/pexcobject.h"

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
static PyCFunction cfunc_builtin_ord;
static PyCFunction cfunc_builtin_chr;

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

/* hasattr(obj, name) ('dflt' NULL) or getattr(obj, name, dflt), name a
   str: _PyObject_LookupAttr's, a __getattr__ hook inlined where the
   instruction is a call whose result this is, its AttributeError giving
   False or the default (LE_INLINE_CONT_ABSENT) */
static vinfo_t *
lookup_attr(PsycoObject *po, vinfo_t *obj, vinfo_t *name, vinfo_t *dflt)
{
    int tail = po->pr.inline_tail;
    vinfo_t *v, *r;
    bool absent;
    if (le_inline_call(po)) {
        le_inline_set(po, LE_CONT_KIND_CALL, tail | LE_INLINE_CONT_ABSENT,
                      (const void *)PsycoObject_LookupAttr, obj, name);
        po->pr.inline_dflt = dflt;
    }
    v = PsycoObject_LookupAttr(po, obj, name);
    po->pr.inline_dflt = NULL;
    le_inline_end(po, tail);
    if (v == NULL)
        return NULL;
    /* a miss is a constant 0 (a run-time NULL is split off as one) */
    absent =
        is_compiletime(v->source) && CompileTime_Get(v->source)->value == 0;
    if (dflt != NULL) {
        if (!absent)
            return v;
        vinfo_decref(v, po);
        vinfo_incref(dflt);
        return dflt;
    }
    vinfo_decref(v, po);
    v = absent ? psyco_vi_Zero() : psyco_vi_One();
    r = PsycoBool_FromLong(po, v);
    vinfo_decref(v, po);
    return r;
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
    return lookup_attr(po, ARG(0), ARG(1), ARG(2));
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
    return lookup_attr(po, obj, name, NULL);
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
    vinfo_t *res, *x;
    int tail = po->pr.inline_tail;
    /* a Python __hash__ may be inlined as the call's whole result, its
       step making the int (ptypeobject.c:hash_step) */
    if (le_inline_call(po))
        le_inline_set(po, LE_CONT_KIND_CALL, tail,
                      (const void *)PsycoObject_Hash, obj, NULL);
    x = PsycoObject_Hash(po, obj);
    le_inline_end(po, tail);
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
        /* unless it could have no id and was made real: the id int holds
           the block's weak cell, not the block */
        vinfo_t *cell, *address;
        switch (PsycoInstance_CompactCell(po, v, &cell)) {
            case -1:
                return NULL;
            case 1:
                address = PsycoCompact_CellAddress(po, cell);
                id = address == NULL ? NULL : PsycoLong_Id(po, address, cell);
                vinfo_xdecref(address, po);
                vinfo_decref(cell, po);
                return id;
        }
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
    /* PyObject_IsSubclass of a class whose metaclass is type: the derived
       class's MRO, which a static type's is for good. Not promoted: a
       heap class would pay a test for nothing. */
    if (is_compiletime(ARG(1)->source) && is_compiletime(ARG(0)->source) &&
        Py_TYPE((PyObject *)CompileTime_Get(ARG(1)->source)->value) ==
            &PyType_Type) {
        PyObject *derived = (PyObject *)CompileTime_Get(ARG(0)->source)->value;
        if (PyType_Check(derived) &&
            !(((PyTypeObject *)derived)->tp_flags & Py_TPFLAGS_HEAPTYPE))
            return PyType_IsSubtype(
                       (PyTypeObject *)derived,
                       (PyTypeObject *)CompileTime_Get(ARG(1)->source)->value)
                       ? psyco_vi_Py_True()
                       : psyco_vi_Py_False();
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

/* ord() of a str character is its code point, of an exact bytes of
   length 1 (a view too) its byte; anything else, and a str or bytes of
   another length, goes to the builtin */
static vinfo_t *
builtin_ord(PsycoObject *po, vinfo_t *module, vinfo_t *c)
{
    vinfo_t *r;
    if (Psyco_NeedType(po, c) == NULL)
        return NULL;
    r = PsycoBytes_Ord(po, c);
    if (r == BYTES_NOT_ONE)
        r = PsycoUnicode_Ord(po, c);
    if (r == (vinfo_t *)1)
        return psyco_generic_call(po, cfunc_builtin_ord,
                                  CfCommonNewRefPyObject, "vv", module, c);
    return r == NULL ? NULL : PsycoLong_FROM_LONG(po, r);
}

/* chr() of an int that is a word in range(0x110000) is a character not
   made yet; anything else goes to the builtin, which raises */
static vinfo_t *
builtin_chr(PsycoObject *po, vinfo_t *module, vinfo_t *i)
{
    vinfo_t *w, *r;
    condition_code_t cc;
    PyTypeObject *tp = Psyco_NeedType(po, i);
    if (tp == NULL)
        return NULL;
    if (tp == &PyLong_Type)
        switch (PsycoLong_Word(po, i, &w)) {
            case -1:
                return NULL;
            case 1:
                cc = integer_cmp_i(po, w, 0x110000, Py_LT | COMPARE_UNSIGNED);
                if (cc == CC_ERROR) {
                    vinfo_decref(w, po);
                    return NULL;
                }
                r = runtime_condition_t(po, cc) ? PsycoUnicode_Char(po, w)
                                                : NULL;
                vinfo_decref(w, po);
                if (r != NULL)
                    return r;
        }
    return psyco_generic_call(po, cfunc_builtin_chr, CfCommonNewRefPyObject,
                              "vv", module, i);
}

static vinfo_t *
builtin_len(PsycoObject *po, vinfo_t *module, vinfo_t *obj)
{
    vinfo_t *x;
    int tail = po->pr.inline_tail;
    /* a Python __len__ may be inlined as the call's whole result, its
       step making the int (ptypeobject.c:len_step) */
    if (le_inline_call(po))
        le_inline_set(po, LE_CONT_KIND_CALL, tail,
                      (const void *)PsycoObject_Length, obj, NULL);
    x = PsycoObject_Length(po, obj);
    le_inline_end(po, tail);
    return x;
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
    /* a class's own __repr__ is called directly */
    if (Psyco_NeedType(po, obj) == NULL)
        return NULL;
    return PsycoObject_Repr(po, obj);
}

/* format(value, spec): a spec that isn't an exact str is the C function's
   to check */
static vinfo_t *
builtin_format(PsycoObject *po, vinfo_t *module, vinfo_t *vargs)
{
    int nargs = nargs_between(vargs, 1, 2);
    if (nargs > 0 && Psyco_NeedType(po, ARG(0)) == NULL)
        return NULL;
    switch (nargs) {
        case 1:
            return PsycoUnicode_FormatValue(po, ARG(0), NULL);
        case 2:
            if (Psyco_KnownType(ARG(1)) == &PyUnicode_Type)
                return PsycoUnicode_FormatValue(po, ARG(0), ARG(1));
    }
    return PsycoCFunction_CallFast(po, cfunc_builtin_format, METH_FASTCALL,
                                   module, vargs);
}

/* next(g) of a generator is its step (psyfunc.c:psyco_gen_next),
   next() of an instance of a class with a Python __next__ calls it, a
   StopIteration from it giving the default as builtin_next does, and
   next() of a C iterator is its tp_iternext; next() of anything else is
   CPython's */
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
        if (nargs == 2 && le_inline_call(po))
            le_inline_set(po, LE_CONT_KIND_CALL, tail | LE_INLINE_CONT_STOP,
                          (const void *)PsycoIter_Next, ARG(0), ARG(1));
        found = python_next(po, tp, ARG(0), &r);
        le_inline_end(po, tail);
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
        /* a C iterator's step (a static class's is never
           _PyObject_NextNotImplemented), its end a StopIteration made
           only where something sees it, as FOR_ITER's */
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) && tp->tp_iternext != NULL) {
            r = PsycoIter_Next(po, ARG(0));
            if (r != NULL || nargs == 1)
                return r;
            if (runtime_NON_NULL_t(
                    po, PycException_Matches(po, PyExc_StopIteration)) != true)
                return NULL;
            PycException_Clear(po);
            vinfo_incref(ARG(1));
            return ARG(1);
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

/* iter(x) is GET_ITER's PyObject_GetIter; iter(f, sentinel) is CPython's */
static vinfo_t *
builtin_iter(PsycoObject *po, vinfo_t *self, vinfo_t *vargs)
{
    if (PsycoTuple_Load(vargs) == 1)
        return PsycoObject_GetIter(po, ARG(0));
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
static PyCFunction cimpl_round;
static PyCFunction cimpl_sorted;
/* the fastcall builtins' own ml_flags (Psyco_DefineModuleFast) */
static int round_flags, sorted_flags;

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

static vinfo_t *
pbuiltin_sorted(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    le_layout_t *l;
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
            return psyco_generic_call(po, PyObject_IsInstance,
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
    int m;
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
    /* set(), list(), tuple() and dict(): what the empty display makes */
    if (m != 0 && psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 0) {
        if (t == (PyObject *)&PySet_Type)
            return PsycoSet_New(po);
        if (t == (PyObject *)&PyList_Type)
            return PsycoList_New(po, 0, &varg); /* no items read */
        if (t == (PyObject *)&PyTuple_Type)
            return PsycoTuple_New(0, NULL);
        if (t == (PyObject *)&PyDict_Type) {
            x = PsycoDict_ShapedDisplay(po, NULL, NULL, 0);
            if (x == NULL)
                x = PsycoDict_NewTable(po, 0);
            if (x != NULL || PycException_Occurred(po))
                return x;
        }
    }
    if (m != 0 && t == (PyObject *)&PyDict_Type) {
        x = PsycoDict_Call(po, varg, vkw);
        if (x != VINFO_OK)
            return x;
    }
    if (m != 0 && t == (PyObject *)&PyFrozenSet_Type &&
        psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 1) {
        x = PsycoSet_Frozen(po, PsycoTuple_GET_ITEM(varg, 0));
        if (x != NULL || PycException_Occurred(po))
            return x;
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
    /* weakref.ref(x[, callback]) of a compact x: a compact weakref */
    if (m != 0 && t == (PyObject *)&_PyWeakref_RefType &&
        psyco_knowntobe(vkw, 0) &&
        (PsycoTuple_Load(varg) == 1 || PsycoTuple_Load(varg) == 2)) {
        x = PsycoWeakref_New(
            po, PsycoTuple_GET_ITEM(varg, 0),
            PsycoTuple_Load(varg) == 2 ? PsycoTuple_GET_ITEM(varg, 1) : NULL);
        if (x != VINFO_OK)
            return x;
    }
    /* an exception class whose instances may be virtual: made only if
       something looks at it */
    if (m != 0 && PyExceptionClass_Check(t) && psyco_knowntobe(vkw, 0) &&
        PsycoTuple_Load(varg) >= 0) {
        int plain = PsycoException_Plain(po, (PyTypeObject *)t);
        if (plain < 0)
            return NULL;
        if (plain > 0)
            return PsycoException_New(po, vtype, varg);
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
    /* str(x): an exact str itself, an exact int's decimal, not made yet,
       an exact float's repr */
    if (m != 0 && t == (PyObject *)&PyUnicode_Type &&
        psyco_knowntobe(vkw, 0) && PsycoTuple_Load(varg) == 1) {
        v = PsycoTuple_GET_ITEM(varg, 0);
        tp = Psyco_NeedType(po, v);
        if (tp == NULL)
            return NULL;
        if (tp == &PyUnicode_Type) {
            vinfo_incref(v);
            return v;
        }
        if (tp == &PyLong_Type)
            switch (PsycoUnicode_DecimalPart(po, v, &x)) {
                case 1:
                    return x;
                case -1:
                    return NULL;
            }
        if (tp == &PyFloat_Type) {
            x = PsycoFloat_Repr(po, v);
            if (x != VINFO_OK)
                return x;
        }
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
    if (t == (PyObject *)&PyType_Type)
        return PsycoObject_Type(po, v);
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
    PyObject *iter;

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
    cfunc_builtin_ord = Psyco_DefineModuleFn(md, "ord", METH_O, &builtin_ord);
    cfunc_builtin_chr = Psyco_DefineModuleFn(md, "chr", METH_O, &builtin_chr);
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
    cimpl_round =
        Psyco_DefineModuleFast(md, "round", &round_flags, &pbuiltin_round);
    cimpl_sorted =
        Psyco_DefineModuleFast(md, "sorted", &sorted_flags, &pbuiltin_sorted);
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
