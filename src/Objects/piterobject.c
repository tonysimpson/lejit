#include "piterobject.h"
#include "plistobject.h"
#include "ptupleobject.h"
/* for plist_getitem */

Value *
PsycoSeqIter_NEW(CompilerState *state, Value *seq)
{
    Value *zero;
    Value *result = Value_New(VirtualTime_New(&psyco_computed_seqiter));
    result->array = ValueArray_New(SEQITER_TOTAL);
    result->array->items[iOB_TYPE] =
        Value_New(CompileTime_New((long)(&PySeqIter_Type)));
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

static Value *
piter_getiter(CompilerState *state, Value *v)
{
    Value_Incref(v);
    return v;
}

static Value *
piter_iternext(CompilerState *state, Value *v)
{
    Value *seq;
    Value *index;
    Value *result;
    PyTypeObject *tp;

    if (v->source != VirtualTime_New(&psyco_computed_seqiter)) {
        /* a real iterator may be used elsewhere, or have finished already */
        return psyco_generic_call(state, PySeqIter_Type.tp_iternext,
                                  CfCommonIterNext, "v", v);
    }

    seq = psyco_get_const(state, v, SEQITER_it_seq);
    if (seq == NULL) {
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
        Value *matches = PycException_Matches(state, PyExc_IndexError);
        if (runtime_NON_NULL_t(state, matches) == true) {
            PycException_SetArgs(state, PyExc_StopIteration,
                                 PsycoTuple_New(0, NULL));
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

    newobj = psyco_generic_call(state, PySeqIter_New, CfCommonNewRefPyObject,
                                "v", seq);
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
    Psyco_DefineMeta(PySeqIter_Type.tp_iternext, &piter_iternext);

    /* iterator object are mutable;
       they must be forced out of virtual-time across function calls */
    INIT_SVIRTUAL_NOCALL(psyco_computed_seqiter, compute_seqiter, 1);
}
