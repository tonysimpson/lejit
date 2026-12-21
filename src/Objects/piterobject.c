#include "piterobject.h"
#include "plistobject.h"
#include "ptupleobject.h"
/* for plist_getitem */

/* a virtual iterator of class 'type' over 'seq' (taking the reference) */
static Value *
new_iterator(CompilerState *state, Value *seq, PyTypeObject *type)
{
    Value *zero;
    Value *result = Value_New(VirtualTime_New(&psyco_computed_seqiter));
    result->array = ValueArray_New(SEQITER_TOTAL);
    result->array->items[iOB_TYPE] = Value_New(CompileTime_New((long)type));
    /* the iterator index is immediately run-time because it is
       very likely to be unpromoted to run-time anyway */
    zero = Value_Zero();
    result->array->items[iSEQITER_IT_INDEX] = make_runtime_copy(state, zero);
    Value_Decref(zero, state);
    /*result->array->items[SEQITER_IT_INDEX] =
        Value_New(CompileTime_New(0));*/
    result->array->items[iSEQITER_IT_SEQ] = seq;
    return result;
}

Value *
PsycoSeqIter_NEW(CompilerState *state, Value *seq)
{
    return new_iterator(state, seq, &PySeqIter_Type);
}

/* iter(list): a list_iterator, laid out as a sequence iterator is */
static Value *
plist_iter(CompilerState *state, Value *list)
{
    Value_Incref(list);
    return new_iterator(state, list, &PyListIter_Type);
}

static Value *
piter_getiter(CompilerState *state, Value *v)
{
    Value_Incref(v);
    return v;
}

/* the next item of a sequence or list iterator; 'real_next' is its class's
   own, for one made real */
static Value *
virtual_iter_next(CompilerState *state, Value *v, iternextfunc real_next)
{
    Value *seq;
    Value *index;
    Value *result;
    PyTypeObject *tp;

    if (v->source != VirtualTime_New(&psyco_computed_seqiter)) {
        /* a real iterator may be used elsewhere, or have finished already */
        return psyco_generic_call(state, real_next, CfCommonIterNext, "v", v);
    }

    seq = psyco_get_const(state, v, SEQITER_it_seq);
    if (seq == NULL) {
        return NULL;
    }
    if (psyco_knowntobe(seq, 0)) {
        /* finished: it stays so, as CPython's drops its sequence */
        Exception_SetArgs(state, PyExc_StopIteration, PsycoTuple_New(0, NULL));
        return NULL;
    }

    tp = Psyco_NeedType(state, seq);
    if (tp == NULL) {
        return NULL;
    }

    index = psyco_get_field(state, v, SEQITER_it_index);
    if (index == NULL) {
        return NULL;
    }
    assert_nonneg(index);

    if (PyType_IsSubtype(tp, &PyList_Type)) {
        /* If the sequence is a list, explicitly ignore a
           user-overridden __getitem__ slot.  This is what
           Python does (although it uses a different trick to
           reach that effect). */
        result = plist_item(state, seq, index);
    }
    else {
        result = PsycoSequence_GetItem(state, seq, index);
    }
    if (result == NULL) {
        Value *matches = PsycoErr_ExceptionMatches(state, PyExc_IndexError);
        if (runtime_NON_NULL_t(state, matches) == true) {
            Exception_SetArgs(state, PyExc_StopIteration,
                              PsycoTuple_New(0, NULL));
            Value_SetItem(state, v, iSEQITER_IT_SEQ, Value_Zero());
        }
    }
    else {
        Value *index_plus_1 = integer_add_i(state, index, 1, true);
        if (index_plus_1 == NULL ||
            !psyco_put_field(state, v, SEQITER_it_index, index_plus_1)) {
            Value_Decref(result, state);
            result = NULL;
        }
        Value_XDecref(index_plus_1, state);
    }
    Value_Decref(index, state);
    return result;
}

static Value *
pseqiter_next(CompilerState *state, Value *v)
{
    return virtual_iter_next(state, v, PySeqIter_Type.tp_iternext);
}

static Value *
plistiter_next(CompilerState *state, Value *v)
{
    return virtual_iter_next(state, v, PyListIter_Type.tp_iternext);
}

/* a finished iterator of class 'type', as CPython leaves one: made over
   nothing and taken to its end */
static PyObject *
cimpl_finished_iterator(PyTypeObject *type)
{
    PyObject *empty =
        type == &PyListIter_Type ? PyList_New(0) : PyTuple_New(0);
    PyObject *iterator;
    if (empty == NULL) {
        return NULL;
    }
    iterator = type == &PyListIter_Type ? PyObject_GetIter(empty)
                                        : PySeqIter_New(empty);
    Py_DECREF(empty);
    if (iterator != NULL) {
        Py_XDECREF(Py_TYPE(iterator)->tp_iternext(iterator));
        PyErr_Clear();
    }
    return iterator;
}

static bool
compute_seqiter(CompilerState *state, Value *v)
{
    Value *seq;
    Value *index;
    Value *newobj;

    index = Value_GetItem(v, iSEQITER_IT_INDEX);
    if (index == NULL) {
        return false;
    }

    seq = Value_GetItem(v, iSEQITER_IT_SEQ);
    if (seq == NULL) {
        return false;
    }
    if (psyco_knowntobe(seq, 0)) {
        newobj = psyco_generic_call(
            state, cimpl_finished_iterator, CfCommonNewRefPyObject, "l",
            CompileTime_Get(Value_GetItem(v, iOB_TYPE)->source)->value);
        if (newobj == NULL) {
            return false;
        }
        psyco_forget_field(state, v, SEQITER_it_index);
        Value_Move(state, v, newobj);
        return true;
    }

    if (CompileTime_Get(Value_GetItem(v, iOB_TYPE)->source)->value ==
        (long)&PyListIter_Type) {
        newobj = psyco_generic_call(state, PyList_Type.tp_iter,
                                    CfCommonNewRefPyObject, "v", seq);
    }
    else {
        newobj = psyco_generic_call(state, PySeqIter_New,
                                    CfCommonNewRefPyObject, "v", seq);
    }
    if (newobj == NULL) {
        return false;
    }

    /* Put the current index into the seq iterator.
       This is done by putting the value directly in the
       seqiterobject structure; it could be done by calling
       PyIter_Next() n times but obviously that's not too
       good a solution */
    if (!psyco_knowntobe(index, 0)) {
        if (!psyco_put_field(state, newobj, SEQITER_it_index, index)) {
            Value_Decref(newobj, state);
            return false;
        }
    }

    /* Remove the SEQITER_IT_INDEX entry from v->array because it
       is a mutable field now, and could be changed at any time by
       anybody .*/
    psyco_forget_field(state, v, SEQITER_it_index);

    Value_Move(state, v, newobj);
    return true;
}

VirtualSource psyco_computed_seqiter;

void
psy_iterobject_init(void)
{
    Psyco_DefineMeta(PySeqIter_Type.tp_iter, &piter_getiter);
    Psyco_DefineMeta(PySeqIter_Type.tp_iternext, &pseqiter_next);
    Psyco_DefineMeta(PyList_Type.tp_iter, &plist_iter);
    Psyco_DefineMeta(PyListIter_Type.tp_iternext, &plistiter_next);

    /* iterator object are mutable;
       they must be forced out of virtual-time across function calls */
    INIT_SVIRTUAL_NOCALL(psyco_computed_seqiter, compute_seqiter, 1);
}
