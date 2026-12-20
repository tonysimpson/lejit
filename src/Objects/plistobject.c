#include "plistobject.h"
#include "plongobject.h"
#include "piterobject.h"
#include "../pycodegen.h"

/***************************************************************/
/* virtual short lists.                                        */

/*Value* psyco_empty_list;*/
static VirtualSource psyco_computed_vlist;

static inline int
vlist_length(Value *v)
{
    int len = v->array->count - VLIST_ITEMS;
#if ALL_CHECKS
    Value *vlen = Value_GetItem(v, iVAR_SIZE);
    extra_assert(vlen != NULL);
    extra_assert(len == CompileTime_Get(vlen->source)->value);
#endif
    return len;
}

static bool
compute_vlist(CompilerState *state, Value *v)
{
    int length = vlist_length(v);
    Value *newobj;
    Value *ob_item;

    newobj = psyco_generic_call(state, PyList_New, CfCommonNewRefPyObject, "l",
                                (long)length);
    if (newobj == NULL) {
        return false;
    }

    /* write the storing of the objects in the list */
    if (length > 0) {
        int i;
        ob_item = psyco_get_field(state, newobj, LIST_ob_item);
        if (ob_item == NULL) {
            goto fail;
        }

        for (i = 0; i < length; i++) {
            Value *item = v->array->items[VLIST_ITEMS + i];
            extra_assert(item != NULL);
            if (!psyco_put_nth_field(state, ob_item, FPYREF(LIST_itemsarray),
                                     i, item)) {
                goto fail2;
            }
        }
        Value_Decref(ob_item, state);
    }

    /* forget fields that were only relevant in virtual-time */
    Value_ShrinkArray(state, v, LIST_TOTAL);
    psyco_forget_field(state, v, VAR_size);

    /* move the resulting non-virtual Python object back into 'v' */
    Value_Move(state, v, newobj);
    return true;

fail2:
    Value_Decref(ob_item, state);
fail:
    Value_Decref(newobj, state);
    return false;
}

static inline Value *
list_maybe_compute(CompilerState *state, Value *v)
{
    /* force a list out of virtual-time if it is too long.
       decref v in case of error. */
    if (vlist_length(v) > VLIST_LENGTH_MAX) {
        if (!Value_Compute(v, state)) {
            /* error */
            Value_Decref(v, state);
            v = NULL;
        }
    }
    return v;
}

static inline Value *
PsycoList_NEW(int size)
{
    /* returns a virtual list. The caller should use list_maybe_compute()
       after initialization. */
    Value *r = Value_New(VirtualTime_New(&psyco_computed_vlist));
    r->array = ValueArray_New(VLIST_ITEMS + size);
    r->array->items[iOB_TYPE] =
        Value_New(CompileTime_New((long)(&PyList_Type)));
    r->array->items[iVAR_SIZE] =
        Value_New(CompileTime_NewSk(sk_new(size, SkFlagFixed)));
    return r;
}

Value *
PsycoList_New(CompilerState *state, int size, Value **source)
{
    Value *v;
    int i;
    Value *r = PsycoList_NEW(size);
    extra_assert(source != NULL);
    for (i = 0; i < size; i++) {
        v = source[i];
        Value_Incref(v);
        r->array->items[VLIST_ITEMS + i] = v;
    }
    return list_maybe_compute(state, r);
}

Value *
PsycoList_SingletonNew(Value *vitem)
{
    Value *r = PsycoList_NEW(1);
    Value_Incref(vitem);
    r->array->items[VLIST_ITEMS + 0] = vitem;
    return r;
}

int
PsycoList_Load(Value *list)
{
    /* only for virtual lists */
    if (list->source == VirtualTime_New(&psyco_computed_vlist)) {
        return vlist_length(list);
    }
    else {
        return -1;
    }
}

/***************************************************************/
/*** list objects meta-implementation                        ***/

Value *
plist_item(CompilerState *state, Value *a, Value *i)
{
    Condition condition;
    Value *vlen;
    Value *ob_item;
    Value *result;

    vlen = psyco_get_field(state, a, VAR_size);
    if (vlen == NULL) {
        return NULL;
    }

    condition = integer_cmp(state, i, vlen, Py_GE | COMPARE_UNSIGNED);
    Value_Decref(vlen, state);
    if (condition == CC_ERROR) {
        return NULL;
    }

    if (runtime_condition_f(state, condition)) {
        PycException_SetString(state, PyExc_IndexError,
                               "list index out of range");
        return NULL;
    }
    assert_nonneg(i);

    if (a->source == VirtualTime_New(&psyco_computed_vlist) &&
        is_compiletime(i->source)) {
        /* optimize virtual lists */
        vlist_length(a); /* for the assert()s */
        result =
            Value_GetItem(a, VLIST_ITEMS + CompileTime_Get(i->source)->value);
        extra_assert(result != NULL);
        Value_Incref(result);
        need_reference(state, result);
        return result;
    }

    ob_item = psyco_get_field(state, a, LIST_ob_item);
    if (ob_item == NULL) {
        return NULL;
    }

    result = psyco_get_field_array(state, ob_item, FPYREF(LIST_itemsarray), i);
    Value_Decref(ob_item, state);
    return result;
}

static Value *
plist_ass_item(CompilerState *state, Value *a, Value *i, Value *v)
{
    Condition condition;
    Value *vlen;
    Value *ob_item;
    Value *old_value;
    bool ok;

    if (v == NULL) {
        /* XXX implement item deletion */
        return psyco_generic_call(state,
                                  PyList_Type.tp_as_sequence->sq_ass_item,
                                  CfCommonIntZeroOk, "vvl", a, i, (long)NULL);
    }

    vlen = psyco_get_field(state, a, VAR_size);
    if (vlen == NULL) {
        return NULL;
    }

    condition = integer_cmp(state, i, vlen, Py_GE | COMPARE_UNSIGNED);
    Value_Decref(vlen, state);
    if (condition == CC_ERROR) {
        return NULL;
    }

    if (runtime_condition_f(state, condition)) {
        PycException_SetString(state, PyExc_IndexError,
                               "list assignment index out of range");
        return NULL;
    }
    assert_nonneg(i);

    if (a->source == VirtualTime_New(&psyco_computed_vlist) &&
        is_compiletime(i->source) && !Value_WouldBeRecursive(a, v)) {
        /* optimize virtual lists */
        vlist_length(a); /* for the assert()s */
        Value_Incref(v);
        Value_SetItem(state, a,
                      VLIST_ITEMS + CompileTime_Get(i->source)->value, v);
        return VALUE_OK;
    }

    ob_item = psyco_get_field(state, a, LIST_ob_item);
    if (ob_item == NULL) {
        return NULL;
    }

    old_value = psyco_get_field_array(state, ob_item, LIST_itemsarray, i);
    ok = (old_value != NULL) &&
         psyco_put_field_array(state, ob_item, FPYREF(LIST_itemsarray), i, v);

    Value_Decref(ob_item, state);
    if (ok) {
        psyco_decref_v(state, old_value);
    }
    Value_XDecref(old_value, state);

    return ok ? VALUE_OK : NULL;
}

Value *
psyco_plist_concat(CompilerState *state, Value *a, Value *b)
{
    PyTypeObject *btp = Psyco_NeedType(state, b);
    if (btp == NULL) {
        return NULL;
    }

    if (PyType_TypeCheck(btp, &PyList_Type)) {
        Value *r;
        int alen, blen;

        blen = PsycoList_Load(b);
        if (blen >= 0) {
            alen = PsycoList_Load(a);
            if (alen >= 0) {
                /* known source list lengths:
                   build a virtual list */
                Value *buffer[VLIST_LENGTH_MAX * 2];
                extra_assert(alen <= VLIST_LENGTH_MAX);
                extra_assert(blen <= VLIST_LENGTH_MAX);
                memcpy(buffer, a->array->items + VLIST_ITEMS,
                       alen * sizeof(Value *));
                memcpy(buffer + alen, b->array->items + VLIST_ITEMS,
                       blen * sizeof(Value *));
                return PsycoList_New(state, alen + blen, buffer);
            }
            else if (blen == 1) {
                /* XXX - fallback to an append ? */
            }
        }
        /* fallback - but we still know that the result is a list */
        r = psyco_generic_call(state, PyList_Type.tp_as_sequence->sq_concat,
                               CfCommonNewRefPyObject, "vv", a, b);
        if (r != NULL) {
            Psyco_AssertType(state, r, &PyList_Type);
        }
        return r;
    }

    /* fallback */
    return psyco_generic_call(state, PyList_Type.tp_as_sequence->sq_concat,
                              CfCommonNewRefPyObject, "vv", a, b);
}

bool
PsycoList_Append(CompilerState *state, Value *v, Value *vitem)
{
    /* use the real PyList_Append */
    return psyco_generic_call(state, PyList_Append, CfCommonIntZeroOk, "vv", v,
                              vitem) != NULL;
}

void
psy_listobject_init(void)
{
    PyMappingMethods *mm;
    PySequenceMethods *m = PyList_Type.tp_as_sequence;
    Psyco_DefineMeta(m->sq_length, psyco_generic_mut_ob_size);
    Psyco_DefineMeta(m->sq_item, plist_item);
    Psyco_DefineMeta(m->sq_ass_item, plist_ass_item);
    Psyco_DefineMeta(m->sq_concat, psyco_plist_concat);

    mm = PyList_Type.tp_as_mapping;
    Psyco_DefineMeta(mm->mp_subscript, psyco_generic_subscript);
    Psyco_DefineMeta(mm->mp_ass_subscript, psyco_generic_ass_subscript);

    /* Lists have their own iterator type for
       performance, because generic sequence iterators have an
       extra overhead -- which is however completely removed by
       Psyco. So we redirect list iterators to generic iterators.
       (thus in Psyco, iter(l) never returns a listiterator) */
    Psyco_DefineMeta(PyList_Type.tp_iter, &PsycoSeqIter_New);

    /* list object are mutable;
       they must be forced out of virtual-time across function calls */
    INIT_SVIRTUAL_NOCALL(psyco_computed_vlist, compute_vlist, NW_VLISTS);

    /*psyco_empty_list = PsycoList_NEW(0);*/
}
