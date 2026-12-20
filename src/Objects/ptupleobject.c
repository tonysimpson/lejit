#include "ptupleobject.h"
/* _PyTuple_FromArraySteal */
#define Py_BUILD_CORE
#include <internal/pycore_tuple.h>
#undef Py_BUILD_CORE

/***************************************************************/
/***   Virtual tuples                                        ***/

static VirtualSource psyco_computed_tuple;

#if ALL_CHECKS
static void
check_ituple(Value *v)
{
    int tuple_end = v->array->count;
    int l1 = CompileTime_Get(v->array->items[iFIX_SIZE]->source)->value;
    psyco_assert(tuple_end == iTUPLE_OB_ITEM + l1);
}
#else
#define check_ituple(v) ;
#endif

static bool
compute_tuple(CompilerState *state, Value *v)
{
    int i, tuple_end;
    check_ituple(v);
    tuple_end = v->array->count;

    /* check whether all tuple objects are constant */
    for (i = iTUPLE_OB_ITEM; i < tuple_end; i++) {
        Value *item = v->array->items[i];
        if (!is_compiletime(item->source)) {
            break; /* no */
        }
    }
    if (i == tuple_end) {
        /* yes -- let's build a constant compile-time tuple */
        KnownSource *sk;
        PyObject *constant = PyTuple_New(tuple_end - iTUPLE_OB_ITEM);
        if (constant == NULL) {
            OUT_OF_MEMORY();
        }
        for (i = iTUPLE_OB_ITEM; i < tuple_end; i++) {
            PyObject *obj;
            sk = CompileTime_Get(v->array->items[i]->source);
            obj = (PyObject *)sk->value;
            Py_INCREF(obj);
            PyTuple_SET_ITEM(constant, i - iTUPLE_OB_ITEM, obj);
        }

        /* move the resulting non-virtual Python object back into 'v' */
        sk = sk_new((long)constant, SkFlagPyObj);
        v->source = CompileTime_NewSk(sk);
    }
    else {
        /* no -- code a call to PyTuple_FromArray(), which, as CPython's
           BUILD_TUPLE, leaves the tuple untracked by the garbage collector if
           none of its items can be in a cycle */
        int tuple_len = tuple_end - iTUPLE_OB_ITEM;
        ValueArray *items = ValueArray_New(tuple_len);
        Value *tuple;
        for (i = 0; i < tuple_len; i++) {
            items->items[i] = PsycoTuple_GET_ITEM(v, i);
        }
        tuple = psyco_generic_call(state, PyTuple_FromArray,
                                   CfCommonNewRefPyObject, "il", items,
                                   (long)tuple_len);
        ValueArray_Release(items);
        if (tuple == NULL) {
            return false;
        }
        /* move the resulting non-virtual Python object back into 'v' */
        Value_Move(state, v, tuple);
    }
    return true;
}

static PyObject *
direct_compute_tuple(Value *v, char *data)
{
    int count;
    check_ituple(v);
    count = v->array->count - iTUPLE_OB_ITEM;
    PyObject *items[count];
    for (int i = 0; i < count; i++) {
        items[i] =
            direct_xobj_value(v->array->items[iTUPLE_OB_ITEM + i], data);
        if (items[i] == NULL) {
            while (i--) {
                Py_DECREF(items[i]);
            }
            return NULL;
        }
    }
    /* untracked by the garbage collector, as in compute_tuple */
    return _PyTuple_FromArraySteal(items, count);
}

Value *
PsycoTuple_New(int count, Value **source)
{
    int i;
    Value *r = Value_New(VirtualTime_New(&psyco_computed_tuple));
    r->array = ValueArray_New(iTUPLE_OB_ITEM + count);
    r->array->items[iOB_TYPE] =
        Value_New(CompileTime_New((long)(&PyTuple_Type)));
    r->array->items[iFIX_SIZE] = Value_New(CompileTime_New(count));
    if (source != NULL) {
        for (i = 0; i < count; i++) {
            Value_Incref(source[i]);
            PsycoTuple_GET_ITEM(r, i) = source[i];
        }
    }
    return r;
}

/* do not load a constant tuple into a ValueArray if longer than: */
#define CT_TUPLE_LOAD_SIZE_LIMIT 15

int
PsycoTuple_Load(Value *tuple)
{
    int size;
    /* if the tuple is virtual, then all items in its
       ValueArray are already filled */
    if (tuple->source == VirtualTime_New(&psyco_computed_tuple)) {
        size = tuple->array->count - iTUPLE_OB_ITEM;
    }
    else if (is_compiletime(tuple->source)) {
        /* a constant tuple means constant tuple items */
        int i;
        PyObject *o = (PyObject *)(CompileTime_Get(tuple->source)->value);
        extra_assert(PyTuple_Check(o));
        size = PyTuple_GET_SIZE(o);
        if (tuple->array->count < iTUPLE_OB_ITEM + size) {
            if (/*not_too_much &&*/ size > CT_TUPLE_LOAD_SIZE_LIMIT) {
                return -1;
            }
            Value_GrowArray(tuple, iTUPLE_OB_ITEM + size);
        }
        /* load the tuple into the ValueArray */
        for (i = 0; i < size; i++) {
            if (PsycoTuple_GET_ITEM(tuple, i) == NULL) {
                PyObject *item = PyTuple_GET_ITEM(o, i);
                KnownSource *sk = sk_new((long)item, SkFlagPyObj);
                Py_INCREF(item);
                PsycoTuple_GET_ITEM(tuple, i) =
                    Value_New(CompileTime_NewSk(sk));
            }
        }
    }
    else {
        return -1;
    }
    return size;
}

Value *
PsycoTuple_Concat(CompilerState *state, Value *v1, Value *v2)
{
    Value *result;
    int len1, len2;

    if (Psyco_VerifyType(state, v1, &PyTuple_Type) != true) {
        return NULL;
    }
    switch (Psyco_VerifyType(state, v2, &PyTuple_Type)) {
    case true: /* 'v2' is a tuple */
        break;
    case false: /* fallback */
        return psyco_generic_call(state,
                                  PyTuple_Type.tp_as_sequence->sq_concat,
                                  CfCommonNewRefPyObject, "vv", v1, v2);
    default:
        return NULL;
    }

    /* XXX a "virtual tuple concatenation" would be cool */
    len1 = PsycoTuple_Load(v1); /* -1 if unknown */
    if (len1 == 0) {
        Value_Incref(v2);
        return v2;
    }
    len2 = PsycoTuple_Load(v2); /* -1 if unknown */
    if (len2 == 0) {
        Value_Incref(v1);
        return v1;
    }

    if (len1 == -1 || len2 == -1) {
        /* cannot do it now. Fall back. */
        result =
            psyco_generic_call(state, PyTuple_Type.tp_as_sequence->sq_concat,
                               CfCommonNewRefPyObject, "vv", v1, v2);
        if (result == NULL) {
            return NULL;
        }

        /* the result is a tuple */
        Psyco_AssertType(state, result, &PyTuple_Type);
    }
    else {
        int i;
        result = PsycoTuple_New(len1 + len2, NULL);
        for (i = 0; i < len1; i++) {
            Value *v = PsycoTuple_GET_ITEM(v1, i);
            Value_Incref(v);
            PsycoTuple_GET_ITEM(result, i) = v;
        }
        for (i = 0; i < len2; i++) {
            Value *v = PsycoTuple_GET_ITEM(v2, i);
            Value_Incref(v);
            PsycoTuple_GET_ITEM(result, len1 + i) = v;
        }
    }
    return result;
}

/***************************************************************/
/*** tuple objects meta-implementation                       ***/

static Value *
ptuple_item(CompilerState *state, Value *a, Value *i)
{
    Condition condition;
    Value *vlen;

    vlen = psyco_get_const(state, a, FIX_size);
    if (vlen == NULL) {
        return NULL;
    }

    condition = integer_cmp(state, i, vlen, Py_GE | COMPARE_UNSIGNED);
    if (condition == CC_ERROR) {
        return NULL;
    }

    if (runtime_condition_f(state, condition)) {
        PycException_SetString(state, PyExc_IndexError,
                               "tuple index out of range");
        return NULL;
    }

    return psyco_get_field_array(state, a, FPYREF(TUPLE_ob_item), i);
}

void
psy_tupleobject_init(void)
{
    PyMappingMethods *mm;
    PySequenceMethods *m = PyTuple_Type.tp_as_sequence;
    Psyco_DefineMeta(m->sq_length, psyco_generic_immut_ob_size);
    Psyco_DefineMeta(m->sq_item, ptuple_item);
    Psyco_DefineMeta(m->sq_concat, PsycoTuple_Concat);

    mm = PyTuple_Type.tp_as_mapping;
    Psyco_DefineMeta(mm->mp_subscript, psyco_generic_subscript);

    INIT_SVIRTUAL(psyco_computed_tuple, compute_tuple, direct_compute_tuple,
                  (-1 << iTUPLE_OB_ITEM), /* sign bit of bitfield will
                                             be extended indefinitely */
                  NW_TUPLES_NORMAL, NW_TUPLES_FUNCALL);
}
