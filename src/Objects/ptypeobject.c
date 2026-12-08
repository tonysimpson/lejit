/*
 * typeobject.c's slot functions for special methods defined in Python
 * (slot_nb_add and the rest of SLOT1BINFULL, the in-place SLOT1 ones, the
 * SLOT0 unary ones, slot_tp_richcompare, slot_mp_subscript,
 * slot_mp_ass_subscript, slot_tp_call, slot_tp_iter, slot_tp_iternext,
 * slot_sq_length, slot_nb_bool, slot_sq_contains, slot_tp_hash,
 * slot_tp_init): a user's __add__, __iadd__, __getitem__, __call__,
 * __iter__, __next__, __len__, __bool__, __contains__, __hash__ or __init__
 * called from compiled code is a direct call of the compiled function, as
 * CALL_FUNCTION's, instead of the residual slot function entering it from C
 * through the eval hook.
 *
 * The slot functions are static in typeobject.c: their addresses are read
 * from a class made at start-up (probe_slots), as Psyco did for
 * slot_tp_init. Each meta follows its slot function with the types known:
 * the method comes from Psyco_TypeLookup (recorded, behind a version-tag
 * guard), and anything else CPython would do (a method that isn't a plain
 * function, the reflected operand's subclass case with method_is_overloaded,
 * a missing method that raises) is the slot function itself, called before
 * any method has been, so nothing runs twice.
 *
 * The known types are right only until something runs Python code
 * (po->pr.class_unchecked: a __class__ assignment), and the instruction
 * forgets them only when it ends. So a meta reached after an earlier call
 * of the same instruction (a second slot of binary_op1 or
 * try_rich_compare) is the slot function, and the reflected method after
 * self's declined is looked up then only if the types are still known,
 * else it is binary_rest, CPython's end of SLOT1BINFULL with the types as
 * they are then.
 *
 * The calls of operators' methods, __getitem__ for a subscript, __len__
 * for len(), __next__ for FOR_ITER and next() and __init__ for a class
 * call may be inlined: what the slot
 * function does with the result (a NotImplemented test, the reflected call,
 * the result's checks) is a step (psyfunc.h:inline_step_fn), run after the
 * direct call or, from the continuation, once the inlined body has returned
 * into the instruction. There the step also does what the layers above the
 * meta would have done: an operator's rest once both methods declined
 * (pabstract.c:PsycoNumber_Declined), len()'s int. The other metas' calls
 * are never inlined.
 */
#include "ptypeobject.h"
#include "pfuncobject.h"
#include "plongobject.h"
#include "ptupleobject.h"
#include "../initialize.h"
#include "../psyfunc.h"

DEFINEVAR getattrofunc psyco_slot_tp_getattr_hook = NULL;
DEFINEVAR getattrofunc psyco_slot_tp_getattro = NULL;
DEFINEVAR setattrofunc psyco_slot_tp_setattro = NULL;

/* the slot functions, from probe_slots; NULL if not found */
typedef struct {
    const char *op, *rop; /* rop NULL: a unary SLOT0 */
    size_t offset;        /* in PyNumberMethods */
    void *cfunc;
    PyObject *op_name, *rop_name;
} number_slot_t;

#define NB(slot) offsetof(PyNumberMethods, slot)
static number_slot_t number_slots[] = {
    {"__add__", "__radd__", NB(nb_add)},
    {"__sub__", "__rsub__", NB(nb_subtract)},
    {"__mul__", "__rmul__", NB(nb_multiply)},
    {"__mod__", "__rmod__", NB(nb_remainder)},
    {"__divmod__", "__rdivmod__", NB(nb_divmod)},
    {"__lshift__", "__rlshift__", NB(nb_lshift)},
    {"__rshift__", "__rrshift__", NB(nb_rshift)},
    {"__and__", "__rand__", NB(nb_and)},
    {"__xor__", "__rxor__", NB(nb_xor)},
    {"__or__", "__ror__", NB(nb_or)},
    {"__floordiv__", "__rfloordiv__", NB(nb_floor_divide)},
    {"__truediv__", "__rtruediv__", NB(nb_true_divide)},
    {"__matmul__", "__rmatmul__", NB(nb_matrix_multiply)},
    {"__neg__", NULL, NB(nb_negative)},
    {"__pos__", NULL, NB(nb_positive)},
    {"__abs__", NULL, NB(nb_absolute)},
    {"__invert__", NULL, NB(nb_invert)},
};
#define N_NUMBER_SLOTS (sizeof(number_slots) / sizeof(number_slots[0]))

/* SLOT1's in-place operators (not __ipow__, a ternary slot) */
typedef struct {
    const char *op;
    size_t offset; /* in PyNumberMethods */
    void *cfunc;
    PyObject *op_name;
} inplace_slot_t;

static inplace_slot_t inplace_slots[] = {
    {"__iadd__", NB(nb_inplace_add)},
    {"__isub__", NB(nb_inplace_subtract)},
    {"__imul__", NB(nb_inplace_multiply)},
    {"__imod__", NB(nb_inplace_remainder)},
    {"__ilshift__", NB(nb_inplace_lshift)},
    {"__irshift__", NB(nb_inplace_rshift)},
    {"__iand__", NB(nb_inplace_and)},
    {"__ixor__", NB(nb_inplace_xor)},
    {"__ior__", NB(nb_inplace_or)},
    {"__ifloordiv__", NB(nb_inplace_floor_divide)},
    {"__itruediv__", NB(nb_inplace_true_divide)},
    {"__imatmul__", NB(nb_inplace_matrix_multiply)},
};
#undef NB
#define N_INPLACE_SLOTS (sizeof(inplace_slots) / sizeof(inplace_slots[0]))

/* object.c's order of rich comparison operators */
static const char *const richcmp_names[] = {"__lt__", "__le__", "__eq__",
                                            "__ne__", "__gt__", "__ge__"};
static PyObject *richcmp_name[6], *init_name;
static richcmpfunc slot_tp_richcompare;

/* The special method 'name' of tp (a heap type, through whose slot the
   call came), at key 'key': 1 with *f the function (NULL: none), 0 with *f
   the method if it isn't a plain function (the caller calls the slot
   function, or handles None itself),
   2 on the path where the type changed (the repair is emitted: the caller
   calls the slot function), -1 on error. */
static int
class_attribute(PsycoObject *po, PyTypeObject *tp, void *key, PyObject *name,
                PyObject **descr)
{
    int r = Psyco_TypeLookup(po, tp, key, name, descr);
    if (r < 0)
        return -1;
    if (r == 0) {
        if (psyco_generic_call(po, cimpl_type_lookup_changed,
                               CfNoReturnValue | CfNoPython | CfNoBlock, "lll",
                               (long)tp, (long)name, (long)*descr) == NULL)
            return -1;
        return 2;
    }
    return 1;
}

static int
special_method(PsycoObject *po, PyTypeObject *tp, void *key, PyObject *name,
               PyObject **f)
{
    PyObject *descr;
    int r = class_attribute(po, tp, key, name, &descr);
    if (r != 1)
        return r;
    if (descr != NULL && !PyFunction_Check(descr))
        return 0;
    *f = descr;
    return descr == NULL || PyFunction_Check(descr) ? 1 : 0;
}

/* call_unbound(1, f, self, {args}): a direct call of f with self and
   'n' more arguments and the keywords 'kw' (NULL: none), compiled
   separately (see the header) */
DEFINEFN
vinfo_t *
psyco_call_special_n(PsycoObject *po, PyObject *f, vinfo_t *self,
                     vinfo_t **arg, int n, vinfo_t *kw)
{
    vinfo_t *vf, *args, *r;
    int i;
    args = PsycoTuple_New(n + 1, NULL);
    vinfo_incref(self);
    PsycoTuple_GET_ITEM(args, 0) = self;
    for (i = 0; i < n; i++) {
        vinfo_incref(arg[i]);
        PsycoTuple_GET_ITEM(args, i + 1) = arg[i];
    }
    Py_INCREF(f);
    vf = vinfo_new(CompileTime_NewSk(sk_new((long)f, SkFlagPyObj)));
    r = pfunction_simple_call(po, vf, f, args, kw, false);
    vinfo_decref(vf, po);
    vinfo_decref(args, po);
    return r;
}

static vinfo_t *
call_special(PsycoObject *po, PyObject *f, vinfo_t *self, vinfo_t *arg)
{
    return psyco_call_special_n(po, f, self, &arg, arg != NULL, NULL);
}

DEFINEFN vinfo_t *
psyco_call_special(PsycoObject *po, PyObject *f, vinfo_t *self, vinfo_t *arg)
{
    return call_special(po, f, self, arg);
}

/* r, or exactly psyco_vi_NotImplemented() on the path where it is
   NotImplemented at run time, as CfPyErrNotImplemented gives */
static vinfo_t *
not_implemented(PsycoObject *po, vinfo_t *r)
{
    condition_code_t cc;
    if (r == NULL)
        return NULL;
    /* a new object */
    if (is_virtualtime(r->source))
        return r;
    cc = integer_cmp_i(po, r, (long)Py_NotImplemented, Py_EQ);
    if (cc == CC_ERROR) {
        vinfo_decref(r, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(r, po);
        return psyco_vi_NotImplemented();
    }
    return r;
}

/* 1 with *f the slot, 0 on the path where it changed, -1 */
static int
number_slot(PsycoObject *po, PyTypeObject *tp, size_t offset, void **f)
{
    *f = NULL;
    if (tp->tp_as_number == NULL)
        return 1;
    return Psyco_TypeSlot(po, tp, (char *)tp->tp_as_number + offset, f);
}

/* SLOT1BINFULL's end after self's method returned NotImplemented, when
   other's slot was the same slot function: the method may have changed
   either class */
static PyObject *
binary_rest(PyObject *self, PyObject *other, PyObject *rop)
{
    PyObject *f, *r;
    descrgetfunc get;
    if (Py_TYPE(other) == Py_TYPE(self))
        Py_RETURN_NOTIMPLEMENTED;
    /* call_maybe(other, rop, {self}) */
    f = _PyType_Lookup(Py_TYPE(other), rop);
    if (f == NULL)
        Py_RETURN_NOTIMPLEMENTED;
    Py_INCREF(f);
    if (PyFunction_Check(f))
        r = PyObject_CallFunctionObjArgs(f, other, self, NULL);
    else {
        get = Py_TYPE(f)->tp_descr_get;
        if (get != NULL) {
            PyObject *bound = get(f, other, (PyObject *)Py_TYPE(other));
            Py_DECREF(f);
            if (bound == NULL)
                return NULL;
            f = bound;
        }
        r = PyObject_CallFunctionObjArgs(f, self, NULL);
    }
    Py_DECREF(f);
    return r;
}

static vinfo_t *
fixed_value(long value)
{
    return vinfo_new(CompileTime_NewSk(sk_new(value, SkFlagFixed)));
}

static long
fixed_of(vinfo_t *v)
{
    return CompileTime_Get(v->source)->value;
}

/* The steps of an operator's method (inline_step_fn), by number: the
   method's kind, and its slot's index in number_slots or inplace_slots.
   Saved: self, other, then the operator's rest and next slot
   (PsycoNumber_InlineRest; the rest is -1 where the call isn't for the
   instruction's operator). */
#define STEP_SELF 0      /* SLOT1BINFULL's call of self's method */
#define STEP_REFLECTED 1 /* its call of other's reflected method */
#define STEP_INPLACE 2   /* SLOT1's call of an in-place method */
#define STEP_KIND 3
#define STEP_DO_OTHER 4 /* self's: other's slot is the same function */
#define STEP_INDEX(no) ((no) >> 3)

/* the slot's result 'r', which is final: for the layers above, or for the
   instruction, where they are left to do once the slot declined */
static vinfo_t *
number_end(PsycoObject *po, vinfo_t *r, vinfo_t **saved, bool inlined)
{
    if (!inlined || IS_IMPLEMENTED(r))
        return r;
    vinfo_decref(r, po);
    return PsycoNumber_Declined(po, saved[0], saved[1], fixed_of(saved[2]),
                                (void *)fixed_of(saved[3]));
}

static vinfo_t *
number_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved,
            bool inlined)
{
    vinfo_t *self = saved[0], *other = saved[1];
    const number_slot_t *s;
    PyTypeObject *ts, *to;
    PyObject *mo = NULL;
    struct inline_step_s next;
    int i;

    r = not_implemented(po, r);
    if (r == NULL)
        return NULL;
    if (IS_IMPLEMENTED(r) || (no & STEP_KIND) != STEP_SELF ||
        !(no & STEP_DO_OTHER))
        return number_end(po, r, saved, inlined);
    vinfo_decref(r, po);
    /* self's method declined: other's reflected one, looked up now as
       binary_rest does, where the types are still known */
    s = &number_slots[STEP_INDEX(no)];
    ts = Psyco_KnownType(self);
    to = Psyco_KnownType(other);
    if (ts != NULL && to != NULL && ts != to && to->tp_as_number != NULL &&
        !po->pr.class_unchecked) {
        switch (special_method(po, to,
                               (char *)to->tp_as_number + s->offset + 1,
                               s->rop_name, &mo)) {
            case 1:
                if (mo == NULL)
                    return number_end(po, psyco_vi_NotImplemented(), saved,
                                      inlined);
                next.fn = number_step;
                next.no = STEP_REFLECTED | (no & ~STEP_KIND & ~STEP_DO_OTHER);
                next.nsaved = 4;
                for (i = 0; i < 4; i++) next.saved[i] = saved[i];
                return psyco_call_with_step(po, mo, other, &self, 1, &next,
                                            inlined);
            case -1:
                return NULL;
            default:
                break;
        }
    }
    r = psyco_generic_call(po, binary_rest, CfCommonCheckNotImplemented, "vvl",
                           self, other, (long)s->rop_name);
    if (r == NULL)
        return NULL;
    return number_end(po, r, saved, inlined);
}

/* m(self, other) or m(other, self) for the slot at 'offset', with the
   step 'no' after it; inlined where the call is the instruction's
   operator's (PsycoNumber_InlineRest) */
static vinfo_t *
number_call(PsycoObject *po, PyObject *m, vinfo_t *self, vinfo_t *other,
            size_t offset, bool inplace, long no)
{
    void *next = NULL;
    long rest =
        PsycoNumber_InlineRest(po, self, other, offset, inplace, &next);
    struct inline_step_s step;
    vinfo_t *r;
    int i;
    step.fn = number_step;
    step.no = no;
    step.nsaved = 4;
    step.saved[0] = self;
    step.saved[1] = other;
    step.saved[2] = fixed_value(rest);
    step.saved[3] = fixed_value((long)next);
    if ((no & STEP_KIND) == STEP_REFLECTED)
        r = psyco_call_with_step(po, m, other, &self, 1, &step, rest >= 0);
    else
        r = psyco_call_with_step(po, m, self, &other, 1, &step, rest >= 0);
    for (i = 2; i < 4; i++) vinfo_decref(step.saved[i], po);
    return r;
}

/* SLOT1BINFULL(FUNCNAME, FUNCNAME, ...) */
static vinfo_t *
slot_binary(PsycoObject *po, const number_slot_t *s, vinfo_t *self,
            vinfo_t *other)
{
    PyTypeObject *ts = Psyco_KnownType(self), *to = Psyco_KnownType(other);
    void *fs, *fo = NULL;
    PyObject *ms = NULL, *mo = NULL;
    bool do_other = false, self_has, sub;
    long index = s - number_slots;

    /* the slot was read from known types, unchecked only after an earlier
       call of this instruction */
    if (ts == NULL || to == NULL || po->pr.class_unchecked)
        goto generic;
    if (ts != to) {
        switch (number_slot(po, to, s->offset, &fo)) {
            case 1:
                break;
            case 0:
                goto generic;
            default:
                return NULL;
        }
        do_other = fo == s->cfunc;
    }
    switch (number_slot(po, ts, s->offset, &fs)) {
        case 1:
            break;
        case 0:
            goto generic;
        default:
            return NULL;
    }
    self_has = fs == s->cfunc;
    if (self_has && do_other) {
        switch (Psyco_TypeIsSubtype(po, to, ts, &sub)) {
            case 1:
                break;
            case 0:
                goto generic;
            default:
                return NULL;
        }
        /* method_is_overloaded reads both classes' attributes through their
           metaclass and compares them with PyObject_RichCompareBool */
        if (sub)
            goto generic;
    }
    if (self_has)
        switch (special_method(po, ts, (char *)ts->tp_as_number + s->offset,
                               s->op_name, &ms)) {
            case 1:
                break;
            case -1:
                return NULL;
            default:
                goto generic;
        }
    /* after self's method, its step finds other's */
    if (self_has && ms != NULL)
        return number_call(
            po, ms, self, other, s->offset, false,
            STEP_SELF | (do_other ? STEP_DO_OTHER : 0) | (index << 3));
    if (do_other) {
        switch (special_method(po, to,
                               (char *)to->tp_as_number + s->offset + 1,
                               s->rop_name, &mo)) {
            case 1:
                break;
            case -1:
                return NULL;
            default:
                goto generic;
        }
        if (mo != NULL)
            return number_call(po, mo, self, other, s->offset, false,
                               STEP_REFLECTED | (index << 3));
    }
    return psyco_vi_NotImplemented();

generic:
    return psyco_generic_call(po, s->cfunc, CfCommonCheckNotImplemented, "vv",
                              self, other);
}

/* SLOT1: vectorcall_method(self, op, {other}), whose lookup_method raises
   AttributeError for a missing method */
static vinfo_t *
slot_inplace(PsycoObject *po, const inplace_slot_t *s, vinfo_t *self,
             vinfo_t *other)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    if (ts == NULL || ts->tp_as_number == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, (char *)ts->tp_as_number + s->offset,
                           s->op_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m != NULL)
        return number_call(po, m, self, other, s->offset, true,
                           STEP_INPLACE | ((long)(s - inplace_slots) << 3));
generic:
    return psyco_generic_call(po, s->cfunc, CfCommonCheckNotImplemented, "vv",
                              self, other);
}

/* SLOT0: call_method(self, op), whose lookup_method raises
   AttributeError for a missing method */
static vinfo_t *
slot_unary(PsycoObject *po, const number_slot_t *s, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    if (ts == NULL || ts->tp_as_number == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, (char *)ts->tp_as_number + s->offset,
                           s->op_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m != NULL)
        return call_special(po, m, self, NULL);
generic:
    return psyco_generic_call(po, s->cfunc, CfCommonNewRefPyObject, "v", self);
}

/* slot_tp_richcompare: call_unbound with a method found, else
   NotImplemented */
static vinfo_t *
pslot_tp_richcompare(PsycoObject *po, vinfo_t *self, vinfo_t *other, long op)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    if (ts == NULL || op < 0 || op > 5 || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, (char *)&ts->tp_richcompare + op,
                           richcmp_name[op], &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m == NULL)
        return psyco_vi_NotImplemented();
    return not_implemented(po, call_special(po, m, self, other));
generic:
    return psyco_generic_call(po, slot_tp_richcompare,
                              CfCommonCheckNotImplemented, "vvl", self, other,
                              op);
}

/* a method's result as the slot's, and its instruction's where inlined
   there */
static vinfo_t *
result_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved,
            bool inlined)
{
    return r;
}

/* SLOT1(slot_mp_subscript, "__getitem__") and slot_mp_ass_subscript,
   whose vectorcall_method raises AttributeError for a missing method: the
   slot function then. A store's value is NULL for a delete, which
   PyObject_DelItem passes as a constant; __delitem__'s lookup is keyed
   one byte past the slot __setitem__'s shares. */
static binaryfunc slot_mp_subscript;
static objobjargproc slot_mp_ass_subscript;
static PyObject *getitem_name, *setitem_name, *delitem_name;

static vinfo_t *
pslot_mp_subscript(PsycoObject *po, vinfo_t *self, vinfo_t *key)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    if (ts == NULL || ts->tp_as_mapping == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_as_mapping->mp_subscript,
                           getitem_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m != NULL) {
        struct inline_step_s step;
        step.fn = result_step;
        step.no = 0;
        step.nsaved = 0;
        return psyco_call_with_step(
            po, m, self, &key, 1, &step,
            po->pr.inline_op == (const void *)PsycoObject_GetItem &&
                po->pr.inline_a == self);
    }
generic:
    return psyco_generic_call(po, slot_mp_subscript, CfCommonNewRefPyObject,
                              "vv", self, key);
}

/* slot_tp_call: __call__ looked up on the type, called with self first */
static ternaryfunc slot_tp_call;
static PyObject *call_name;

static vinfo_t *
pslot_tp_call(PsycoObject *po, vinfo_t *self, vinfo_t *args, vinfo_t *kw)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    int n = PsycoTuple_Load(args);
    if (ts == NULL || n < 0 || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_call, call_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m != NULL)
        return psyco_call_special_n(po, m, self, &PsycoTuple_GET_ITEM(args, 0),
                                    n, kw);
generic:
    return psyco_generic_call(po, slot_tp_call, CfCommonNewRefPyObject, "vvv",
                              self, args, kw);
}

/* slot_tp_iter: __iter__ looked up on the type, called with self; None or
   no __iter__ (not iterable, or iterated by __getitem__) is the slot
   function's */
DEFINEVAR getiterfunc psyco_slot_tp_iter;
static PyObject *iter_name;

static vinfo_t *
pslot_tp_iter(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    if (ts == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_iter, iter_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m != NULL)
        return call_special(po, m, self, NULL);
generic:
    return psyco_generic_call(po, psyco_slot_tp_iter, CfCommonNewRefPyObject,
                              "v", self);
}

/* slot_tp_iternext: __next__ looked up on the type, called with self,
   whose call_method raises AttributeError for a missing method: the slot
   function then, as for a __next__ that isn't a plain function. Its
   call may be inlined into FOR_ITER, which a StopIteration from it then
   ends (pycompiler.c:psyco_pycompiler_mainloop). */
DEFINEVAR iternextfunc psyco_slot_tp_iternext;
static PyObject *next_name;

/* __next__'s result is the slot's, and FOR_ITER's when inlined there */
static vinfo_t *
next_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved, bool inlined)
{
    return r;
}

static vinfo_t *
pslot_tp_iternext(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    struct inline_step_s step;
    if (ts == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_iternext, next_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m == NULL)
        goto generic;
    step.fn = next_step;
    step.no = 0;
    step.nsaved = 0;
    /* next(it, default)'s, whose tail gives the default on StopIteration */
    if (po->pr.inline_tail & LE_INLINE_CONT_STOP) {
        step.nsaved = 1;
        step.saved[0] = po->pr.inline_b;
    }
    return psyco_call_with_step(
        po, m, self, NULL, 0, &step,
        po->pr.inline_op == (const void *)PsycoIter_Next &&
            po->pr.inline_a == self);
generic:
    return psyco_generic_call(po, psyco_slot_tp_iternext, CfCommonIterNext,
                              "v", self);
}

static vinfo_t *
pslot_mp_ass_subscript(PsycoObject *po, vinfo_t *self, vinfo_t *key,
                       vinfo_t *value)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    vinfo_t *args[2], *r;
    if (ts == NULL || ts->tp_as_mapping == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(
        po, ts, (char *)&ts->tp_as_mapping->mp_ass_subscript + (value == NULL),
        value == NULL ? delitem_name : setitem_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m == NULL)
        goto generic;
    args[0] = key;
    args[1] = value;
    r = psyco_call_special_n(po, m, self, args, value != NULL ? 2 : 1, NULL);
    if (r == NULL)
        return NULL;
    vinfo_decref(r, po);
    return VINFO_OK;
generic:
    if (value == NULL)
        return psyco_generic_call(po, slot_mp_ass_subscript, CfCommonIntZeroOk,
                                  "vvl", self, key, (long)NULL);
    return psyco_generic_call(po, slot_mp_ass_subscript, CfCommonIntZeroOk,
                              "vvv", self, key, value);
}

/* slot_sq_length: __len__ looked up on the type, called with self, whose
   vectorcall_method raises AttributeError for a missing method: the slot
   function then. Its result's checks are cimpl_len_result. */
static lenfunc slot_sq_length;
static PyObject *len_name;

/* slot_sq_length's checks on __len__'s result, in its order: the index
   conversion, the sign, then PyNumber_AsSsize_t's OverflowError */
static Py_ssize_t
cimpl_len_result(PyObject *res)
{
    int overflow;
    long len;
    PyObject *index = PyNumber_Index(res);
    if (index == NULL)
        return -1;
    len = PyLong_AsLongAndOverflow(index, &overflow);
    if (overflow < 0 || (overflow == 0 && len < 0)) {
        Py_DECREF(index);
        PyErr_SetString(PyExc_ValueError, "__len__() should return >= 0");
        return -1;
    }
    if (overflow > 0)
        len = PyNumber_AsSsize_t(index, PyExc_OverflowError);
    Py_DECREF(index);
    return len;
}

/* __len__'s step: its result's checks, then for len() inlined
   (PsycoObject_Length) the int */
static vinfo_t *
len_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved, bool inlined)
{
    vinfo_t *len, *x;
    len = psyco_generic_call(
        po, cimpl_len_result,
        CfReturnTypeNative | CfNotNegative | CfPyErrIfNeg | CfNoBlock, "v", r);
    vinfo_decref(r, po);
    if (len == NULL || !inlined)
        return len;
    x = PsycoLong_FromSsize_t(po, len);
    vinfo_decref(len, po);
    return x;
}

static vinfo_t *
pslot_sq_length(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    struct inline_step_s step;
    if (ts == NULL || ts->tp_as_sequence == NULL || po->pr.class_unchecked)
        goto generic;
    switch (
        special_method(po, ts, &ts->tp_as_sequence->sq_length, len_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m == NULL)
        goto generic;
    step.fn = len_step;
    step.no = 0;
    step.nsaved = 0;
    return psyco_call_with_step(
        po, m, self, NULL, 0, &step,
        po->pr.inline_op == (const void *)PsycoObject_Length &&
            po->pr.inline_a == self);
generic:
    return psyco_generic_call(po, slot_sq_length, CfCommonPySSizeTResult, "v",
                              self);
}

/* PsycoInstance_GenIter's question: whether every class in tp's MRO but
   object is a heap class, so that no consumer takes the object by a C
   type's fast path (a set's or a dict's) instead of iterating it, and its
   only __len__ is a Python one */
static bool
mro_all_heap(PyTypeObject *tp)
{
    PyObject *mro = tp->tp_mro;
    Py_ssize_t i, n;
    if (mro == NULL || !PyTuple_Check(mro))
        return false;
    n = PyTuple_GET_SIZE(mro);
    for (i = 0; i < n; i++) {
        PyTypeObject *b = (PyTypeObject *)PyTuple_GET_ITEM(mro, i);
        if (b != &PyBaseObject_Type && !(b->tp_flags & Py_TPFLAGS_HEAPTYPE))
            return false;
    }
    return true;
}

static PyObject *length_hint_name;

/* Iterating an instance inside one instruction, as a C function does (list(x),
   sum(x), x in y...), is a loop, which compiled code has only in bytecode:
   a generator over the instance's iterator, of LeJIT's own code
   (iter_source), run fused into the consumer or compiled into the for loop
   that steps it (psyfunc.c). It stands for that iterator: CPython has no
   frame there, so it adds no traceback entry and no walk gives it
   (PsycoIter_HelperCode); its GET_ITER takes its argument as it is, the
   iterator already; and one made real, pending or paused at its yield, is
   the iterator it steps (PsycoIter_HelperReal). items() steps an iterator,
   items_again() iter() of one (PySequence_Fast's second iter());
   seq_items() a sequence, by __getitem__ from 0 until IndexError or
   StopIteration, as PySeqIter_New's iterator does, its index counted on
   before the item is given. */
static const char iter_source[] =
    "def items(it):\n"
    "    for v in it:\n"
    "        yield v\n"
    "def items_again(it):\n"
    "    it = _iter(it)\n"
    "    for v in it:\n"
    "        yield v\n"
    "def seq_items(o):\n"
    "    i = 0\n"
    "    while True:\n"
    "        try:\n"
    "            v = o[i]\n"
    "        except _stop:\n"
    "            return\n"
    "        i += 1\n"
    "        yield v\n";
static PyObject *items_fn, *items_again_fn, *seq_items_fn;
static PyCodeObject *items_code, *items_again_code, *seq_items_code;
static ssizeargfunc slot_sq_item;

static bool
iter_helpers_init(void)
{
    PyObject *g = PyDict_New(), *code, *r, *stop;
    bool ok = false;
    if (g == NULL)
        return false;
    stop = PyTuple_Pack(2, PyExc_IndexError, PyExc_StopIteration);
    code = Py_CompileString(iter_source, "<lejit>", Py_file_input);
    if (stop == NULL || code == NULL ||
        PyDict_SetItemString(g, "__builtins__", PyEval_GetBuiltins()) < 0 ||
        PyDict_SetItemString(g, "_stop", stop) < 0 ||
        PyDict_SetItemString(
            g, "_iter", PyDict_GetItemString(PyEval_GetBuiltins(), "iter")) <
            0)
        goto done;
    r = PyEval_EvalCode(code, g, g);
    if (r == NULL)
        goto done;
    Py_DECREF(r);
    items_fn = PyDict_GetItemString(g, "items");
    items_again_fn = PyDict_GetItemString(g, "items_again");
    seq_items_fn = PyDict_GetItemString(g, "seq_items");
    if (items_fn == NULL || items_again_fn == NULL || seq_items_fn == NULL)
        goto done;
    /* held for good, with their globals */
    Py_INCREF(items_fn);
    Py_INCREF(items_again_fn);
    Py_INCREF(seq_items_fn);
    items_code = (PyCodeObject *)PyFunction_GET_CODE(items_fn);
    items_again_code = (PyCodeObject *)PyFunction_GET_CODE(items_again_fn);
    seq_items_code = (PyCodeObject *)PyFunction_GET_CODE(seq_items_fn);
    ok = true;
done:
    Py_XDECREF(stop);
    Py_XDECREF(code);
    if (!ok)
        items_fn = seq_items_fn = NULL;
    Py_DECREF(g);
    return ok;
}

/* the standins, by pointer: compared, never hashed, as frame walks and
   making blocks real test them at run time */
#define STANDINS_MAX 64
static PyObject *standin_builtin[STANDINS_MAX], *standin_obj[STANDINS_MAX];
static int nstandins;
static PyObject *standin_file;

DEFINEFN bool
le_standin_code(PyCodeObject *co)
{
    return standin_file != NULL && co != NULL &&
           co->co_filename == standin_file;
}

DEFINEFN PyObject *
le_standin_builtin(PyObject *cls)
{
    int i;
    for (i = 0; i < nstandins; i++)
        if (standin_obj[i] == cls)
            return standin_builtin[i];
    return NULL;
}

/* a builtin's call is the standin's, but in a standin, whose own calls of
   the builtin (__real__'s) are CPython's. A call with keywords is the
   builtin's: standins take their arguments by position. */
DEFINEFN PyObject *
le_standin_of(PsycoObject *po, vinfo_t *callable, vinfo_t *kw)
{
    PyObject *b;
    int i;
    if (nstandins == 0 || !psyco_knowntobe(kw, 0) ||
        !is_compiletime(callable->source) ||
        le_standin_code(po->pr.co))
        return NULL;
    b = (PyObject *)CompileTime_Get(callable->source)->value;
    for (i = 0; i < nstandins; i++)
        if (standin_builtin[i] == b)
            return standin_obj[i];
    return NULL;
}

/* lejit._core._standin(builtin, standin): compiled code calls standin in
   place of builtin; every standin's code is in one file, its code
   objects' co_filename, held for good */
DEFINEFN PyObject *
le_standin_add(PyObject *self, PyObject *args)
{
    PyObject *b, *o, *file;
    int i;
    if (!PyArg_ParseTuple(args, "OOU", &b, &o, &file))
        return NULL;
    if (standin_file != NULL && file != standin_file) {
        PyErr_SetString(PyExc_ValueError,
                        "lejit: every standin is in one file");
        return NULL;
    }
    for (i = 0; i < nstandins && standin_builtin[i] != b; i++);
    if (i == STANDINS_MAX) {
        PyErr_SetString(PyExc_ValueError, "lejit: too many standins");
        return NULL;
    }
    Py_INCREF(b);
    Py_INCREF(o);
    if (i == nstandins)
        nstandins++;
    else {
        Py_DECREF(standin_builtin[i]);
        Py_DECREF(standin_obj[i]);
    }
    standin_builtin[i] = b;
    standin_obj[i] = o;
    if (standin_file == NULL) {
        Py_INCREF(file);
        standin_file = file;
    }
    Py_RETURN_NONE;
}

DEFINEFN bool
PsycoIter_HelperCode(PyCodeObject *co)
{
    return co != NULL && (co == items_code || co == items_again_code ||
                          co == seq_items_code);
}

/* An iterator a C consumer is given in place of one of LeJIT's generators
   over it (PsycoIter_HelperReal), when that iterator's iter() would run its
   Python __iter__ again: it steps the iterator, and iter() of it is
   itself, so the consumer runs nothing CPython's wouldn't. */
typedef struct {
    PyObject_HEAD PyObject *it;
} le_stepper_t;

static PyObject *
stepper_next(PyObject *self)
{
    PyObject *it = ((le_stepper_t *)self)->it;
    return Py_TYPE(it)->tp_iternext(it);
}

static int
stepper_traverse(PyObject *self, visitproc visit, void *arg)
{
    Py_VISIT(((le_stepper_t *)self)->it);
    return 0;
}

static void
stepper_dealloc(PyObject *self)
{
    PyObject_GC_UnTrack(self);
    Py_CLEAR(((le_stepper_t *)self)->it);
    PyObject_GC_Del(self);
}

static PyTypeObject le_stepper_type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "iterator",
    .tp_basicsize = sizeof(le_stepper_t),
    .tp_dealloc = stepper_dealloc,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
    .tp_traverse = stepper_traverse,
    .tp_iter = PyObject_SelfIter,
    .tp_iternext = stepper_next,
};

DEFINEFN PyObject *
PsycoIter_Unstepped(PyObject *o)
{
    return Py_TYPE(o) == &le_stepper_type ? ((le_stepper_t *)o)->it : o;
}

/* the iterator 'it', or a stepper of it where its iter() is a Python
   __iter__ */
static PyObject *
cimpl_iter_real(PyObject *it);

DEFINEFN PyObject *
PsycoIter_Stepped(PyObject *it)
{
    return cimpl_iter_real(it);
}

/* lejit._core._real(o): o as code outside compiled code sees it, the
   builtin's object its standin's __real__ gives for a standin's own */
DEFINEFN PyObject *
le_standin_real(PyObject *self, PyObject *o)
{
    if (le_standin_builtin((PyObject *)Py_TYPE(o)) != NULL)
        return PyObject_CallMethod(o, "__real__", NULL);
    Py_INCREF(o);
    return o;
}

static PyObject *
cimpl_iter_real(PyObject *it)
{
    le_stepper_t *s;
    if (Py_TYPE(it)->tp_iter != psyco_slot_tp_iter) {
        Py_INCREF(it);
        return it;
    }
    s = PyObject_GC_New(le_stepper_t, &le_stepper_type);
    if (s == NULL)
        return NULL;
    Py_INCREF(it);
    s->it = it;
    PyObject_GC_Track(s);
    return (PyObject *)s;
}

/* iter() of 'it', as the iterator cimpl_iter_real gives */
static PyObject *
cimpl_iter_again_real(PyObject *it)
{
    PyObject *r = PyObject_GetIter(it), *s;
    if (r == NULL)
        return NULL;
    s = cimpl_iter_real(r);
    Py_DECREF(r);
    return s;
}

/* the real iterator of a sequence, at 'index' */
static PyObject *
cimpl_seq_iter_at(PyObject *o, long index)
{
    PyObject *it = PySeqIter_New(o), *r;
    if (it == NULL || index == 0)
        return it;
    r = PyObject_CallMethod(it, "__setstate__", "l", index);
    if (r == NULL) {
        Py_DECREF(it);
        return NULL;
    }
    Py_DECREF(r);
    return it;
}

DEFINEFN vinfo_t *
PsycoIter_HelperReal(PsycoObject *po, PyCodeObject *co, vinfo_t *first,
                     vinfo_t *index, bool started)
{
    if (co == items_again_code && !started)
        return psyco_generic_call(po, cimpl_iter_again_real,
                                  CfCommonNewRefPyObject, "v", first);
    if (co == items_code || co == items_again_code)
        return psyco_generic_call(po, cimpl_iter_real,
                                  CfCommonNewRefPyObject | CfNoPython, "v",
                                  first);
    return psyco_generic_call(po, cimpl_seq_iter_at, CfCommonNewRefPyObject,
                              "vv", first,
                              index != NULL ? index : psyco_vi_Zero());
}

/* r, iter() of self, checked: stepped by items(), or items_again() if
   'again', but where it is known to be no instance whose iter() is itself
   (r, a call's result, is in no frame a promotion could restart: items()
   promotes it) */
static vinfo_t *
iter_items(PsycoObject *po, vinfo_t *r, bool again)
{
    PyTypeObject *tp = Psyco_KnownType(r);
    vinfo_t *g;
    if (tp != NULL && !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
        (!again || tp->tp_iter == PyObject_SelfIter))
        return r;
    g = call_special(po, again ? items_again_fn : items_fn, r, NULL);
    vinfo_decref(r, po);
    return g;
}

/* PyObject_Size(self), its TypeError ignored: false on another error */
static bool
size_ignoring_type_error(PsycoObject *po, vinfo_t *self)
{
    vinfo_t *n = PsycoObject_Size(po, self);
    if (n != NULL) {
        vinfo_decref(n, po);
        return true;
    }
    if (runtime_NON_NULL_t(po, PycException_Matches(po, PyExc_TypeError)) !=
        true)
        return false;
    PycException_Clear(po);
    return true;
}

DEFINEFN int
PsycoInstance_GenIter(PsycoObject *po, vinfo_t *self, int sizes, vinfo_t **it)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL, *hint;
    PyCodeObject *co;
    void *iter, *item = NULL, *len_sq = NULL, *len_mp = NULL;
    vinfo_t *r;
    int i;
    bool gen = false, again = (sizes & GENITER_AGAIN) != 0;
    bool size_first = (sizes & GENITER_SIZE_FIRST) != 0;
    sizes &= ~(GENITER_AGAIN | GENITER_SIZE_FIRST);
    /* a call before in the instruction (another argument's iter()) leaves
       a virtual or compact instance's class as it was: code that
       assigned it would have made it real */
    if (ts == NULL ||
        (po->pr.class_unchecked && !PsycoInstance_IsVirtual(self) &&
         !PsycoInstance_IsCompact(self)) ||
        !Psyco_SlotsMutable(ts) || psyco_slot_tp_iter == NULL ||
        items_fn == NULL || !mro_all_heap(ts))
        return 0;
    switch (Psyco_TypeSlot(po, ts, &ts->tp_iter, &iter)) {
        case 1:
            break;
        case -1:
            return -1;
        default:
            return 0;
    }
    if (iter == NULL) {
        /* iterated by __getitem__ (PySequence_Check) */
        switch (Psyco_TypeSlot(po, ts, &ts->tp_as_sequence->sq_item, &item)) {
            case 1:
                break;
            case -1:
                return -1;
            default:
                return 0;
        }
        if (item == NULL || item != (void *)slot_sq_item)
            return 0;
    }
    else if (iter != (void *)psyco_slot_tp_iter)
        return 0;
    else {
        switch (special_method(po, ts, &ts->tp_iter, iter_name, &m)) {
            case 1:
                break;
            case -1:
                return -1;
            default:
                return 0;
        }
        if (m == NULL)
            return 0;
        co = (PyCodeObject *)PyFunction_GET_CODE(m);
        gen =
            (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR |
                             CO_ITERABLE_COROUTINE)) == CO_GENERATOR &&
            co->co_argcount == 1 && co->co_kwonlyargcount == 0;
    }
    if (sizes > 0) {
        switch (
            Psyco_TypeSlot(po, ts, &ts->tp_as_sequence->sq_length, &len_sq)) {
            case 1:
                break;
            case -1:
                return -1;
            default:
                return 0;
        }
        switch (
            Psyco_TypeSlot(po, ts, &ts->tp_as_mapping->mp_length, &len_mp)) {
            case 1:
                break;
            case -1:
                return -1;
            default:
                return 0;
        }
        /* asked for only where __len__ raised TypeError, or there is none */
        switch (special_method(po, ts, (char *)&ts->tp_iter + 1,
                               length_hint_name, &hint)) {
            case 1:
                break;
            case -1:
                return -1;
            default:
                return 0;
        }
        if (hint != NULL)
            return 0;
        if (len_sq == NULL && len_mp == NULL)
            sizes = 0;
    }
    if (size_first && sizes > 0 && !size_ignoring_type_error(po, self))
        return -1;
    if (iter == NULL)
        r = call_special(po, seq_items_fn, self, NULL);
    else if (gen)
        r = call_special(po, m, self, NULL);
    else {
        r = call_special(po, m, self, NULL);
        if (r != NULL)
            r = PsycoObject_IterResult(po, ts, r);
        if (r != NULL)
            r = iter_items(po, r, again);
    }
    if (r == NULL)
        return -1;
    for (i = 0; i < sizes; i++)
        if (!size_ignoring_type_error(po, self)) {
            vinfo_decref(r, po);
            return -1;
        }
    *it = r;
    return 1;
}

/* slot_nb_bool: __bool__ looked up on the type, called with self, its
   result a bool. A missing __bool__ (the class lost it: __len__ is then
   called) and one that isn't a plain function (None) are the slot
   function's. */
static inquiry slot_nb_bool;
static PyObject *bool_name;

/* slot_nb_bool's error for a result that isn't a bool */
static int
cimpl_bool_result_error(PyObject *self, PyObject *res)
{
#ifdef LE_MSG_BOOL_RETURNED_NON_BOOL_QUALIFIED
    PyErr_Format(PyExc_TypeError, LE_MSG_BOOL_RETURNED_NON_BOOL_QUALIFIED,
                 Py_TYPE(self), Py_TYPE(res));
#else
    (void)self;
    PyErr_Format(PyExc_TypeError, LE_MSG_BOOL_RETURNED_NON_BOOL,
                 Py_TYPE(res)->tp_name);
#endif
    return -1;
}

/* __bool__'s step: 1 for True, 0 for False, else the error (saved: self).
   r isn't in the frame, so its type can't be promoted: one not known is
   compared with True and False. */
static vinfo_t *
bool_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved, bool inlined)
{
    PyTypeObject *t = Psyco_KnownType(r);
    condition_code_t cc;
    vinfo_t *x = NULL;
    (void)no;
    (void)inlined;
    if (t == &PyBool_Type) {
        cc = integer_cmp_i(po, r, (long)Py_True, Py_EQ);
        if (cc != CC_ERROR)
            x = psyco_vinfo_condition(po, cc);
        goto done;
    }
    if (t == NULL) {
        cc = integer_cmp_i(po, r, (long)Py_True, Py_EQ);
        if (cc == CC_ERROR)
            goto done;
        if (runtime_condition_t(po, cc)) {
            x = psyco_vi_One();
            goto done;
        }
        cc = integer_cmp_i(po, r, (long)Py_False, Py_EQ);
        if (cc == CC_ERROR)
            goto done;
        if (runtime_condition_t(po, cc)) {
            x = psyco_vi_Zero();
            goto done;
        }
    }
    psyco_generic_call(po, cimpl_bool_result_error,
                       CfReturnTypeInt | CfPyErrAlways, "vv", saved[0], r);
done:
    vinfo_decref(r, po);
    return x;
}

static vinfo_t *
pslot_nb_bool(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    struct inline_step_s step;
    if (ts == NULL || ts->tp_as_number == NULL || po->pr.class_unchecked)
        goto generic;
    switch (
        special_method(po, ts, &ts->tp_as_number->nb_bool, bool_name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m == NULL)
        goto generic;
    step.fn = bool_step;
    step.no = 0;
    step.nsaved = 1;
    step.saved[0] = self;
    return psyco_call_with_step(po, m, self, NULL, 0, &step, false);
generic:
    return psyco_generic_call(po, slot_nb_bool, CfCommonInquiry, "v", self);
}

/* the truth of a special method's result, as PyObject_IsTrue; its type
   is known only where the method's body was compiled with it */
static vinfo_t *
result_truth(PsycoObject *po, vinfo_t *r)
{
    vinfo_t *x;
    if (r == NULL)
        return NULL;
    if (Psyco_KnownType(r) != NULL)
        x = PsycoObject_IsTrue(po, r);
    else
        x = psyco_generic_call(po, PyObject_IsTrue, CfCommonInquiry, "v", r);
    vinfo_decref(r, po);
    return x;
}

/* slot_sq_contains: __contains__ looked up on the type and called with
   self and the value, its result's truth the answer; None raises. With no
   __contains__ (gone since the slot was set) the slot function iterates
   self. */
static objobjproc slot_sq_contains;
static PyObject *contains_name;

static vinfo_t *
pslot_sq_contains(PsycoObject *po, vinfo_t *self, vinfo_t *value)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    if (ts == NULL || ts->tp_as_sequence == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_as_sequence->sq_contains,
                           contains_name, &m)) {
        case 1:
            break;
        case 0:
            if (m != Py_None)
                goto generic;
            PycException_SetTypeFormat(po, PyExc_TypeError,
                                       LE_MSG_NOT_CONTAINER, NULL, ts, NULL);
            return NULL;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m == NULL)
        goto generic;
    return result_truth(po, call_special(po, m, self, value));
generic:
    return psyco_generic_call(po, slot_sq_contains, CfCommonIntBoolOrError,
                              "vv", self, value);
}

/* slot_tp_hash: __hash__ looked up on the type and called with self, its
   result made a hash by cimpl_hash_result; None, or none, is
   PyObject_HashNotImplemented's error */
static hashfunc slot_tp_hash;
static PyObject *hash_name;

static Py_hash_t
cimpl_hash_result(PyObject *res)
{
    Py_ssize_t h;
    if (!PyLong_Check(res)) {
        PyErr_SetString(PyExc_TypeError, LE_MSG_HASH_NOT_INT);
        return -1;
    }
    /* outside a Py_hash_t's range, int's own hash mixes it */
    h = PyLong_AsSsize_t(res);
    if (h == -1 && PyErr_Occurred()) {
        PyErr_Clear();
        h = PyLong_Type.tp_hash(res);
    }
    return h == -1 ? -2 : h;
}

/* cimpl_hash_result, done here for a virtual int, whose word is its value,
   and an id int, an address: its own hash */
static vinfo_t *
hash_of_result(PsycoObject *po, vinfo_t *r)
{
    vinfo_t *w;
    condition_code_t cc;
    if (PsycoLong_IsId(r) || PsycoLong_IsVirtual(r)) {
        w = r->array->items[iLONG_VALUE];
        if (!PsycoLong_IsId(r)) {
            cc = integer_cmp_i(po, w, -1, Py_EQ);
            if (cc == CC_ERROR)
                return NULL;
            if (runtime_condition_f(po, cc))
                return vinfo_new(CompileTime_New(-2));
        }
        vinfo_incref(w);
        return w;
    }
    return psyco_generic_call(
        po, cimpl_hash_result,
        CfReturnTypeLong | CfPyErrIfMinus1 | CfNoBlock | CfNoPython, "v", r);
}

static vinfo_t *
unhashable(PsycoObject *po, PyTypeObject *tp)
{
    PycException_SetTypeFormat(po, PyExc_TypeError, LE_MSG_UNHASHABLE, NULL,
                               tp, NULL);
    return NULL;
}

static vinfo_t *
pslot_tp_hash(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    vinfo_t *r, *h;
    if (ts == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_hash, hash_name, &m)) {
        case 1:
            break;
        case 0:
            if (m != Py_None)
                goto generic;
            return unhashable(po, ts);
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m == NULL)
        return unhashable(po, ts);
    r = call_special(po, m, self, NULL);
    if (r == NULL)
        return NULL;
    h = hash_of_result(po, r);
    vinfo_decref(r, po);
    return h;
generic:
    return psyco_generic_call(po, slot_tp_hash,
                              CfReturnTypeLong | CfPyErrIfMinus1, "v", self);
}

/* PyObject_HashNotImplemented, a class's tp_hash where it sets __hash__ to
   None */
static vinfo_t *
phash_not_implemented(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    if (ts == NULL)
        return psyco_generic_call(po, PyObject_HashNotImplemented,
                                  CfReturnTypeLong | CfPyErrIfMinus1, "v",
                                  self);
    return unhashable(po, ts);
}

DEFINEVAR getter psyco_instance_dict_get;

/* the attributes PsycoInstance_ClassAttr looks up */
static PyObject *block_special_name[LE_SPECIAL_COUNT];

DEFINEFN
int
PsycoInstance_ClassAttr(PsycoObject *po, vinfo_t *self, int which,
                        PyObject **f)
{
    PyTypeObject *tp;
    int r;
    if (po->pr.class_unchecked)
        return 0;
    if (PsycoInstance_IsVirtual(self))
        tp = Psyco_KnownType(self);
    else if (PsycoInstance_IsCompact(self)) {
        r = PsycoInstance_CompactType(po, self, &tp);
        if (r <= 0)
            return r;
    }
    else
        return 0;
    /* an address of the class's own, one for each name */
    r = class_attribute(po, tp, (char *)tp + 2 + which,
                        block_special_name[which], f);
    if (r < 0)
        return -1;
    return r == 1;
}

/* type_call(tp, args, NULL) for a heap class with no vectorcall whose
   tp_new is object_new and whose tp_init is slot_tp_init with a plain
   function as __init__, or object_init with no arguments; anything else is
   class_call. The instance is new, so its type is tp and type_call's
   subtype test passes. */
static initproc slot_tp_init;

#if LE_HAS_OBJECT_NEW_MAKES_VALUES
/* _PyObject_InitializeDict for an instance of a class with a managed dict
   and class keys: its values, all NULL, behind the prefix new_values
   makes */
static int
make_values(PyObject *obj, le_dictkeys_t *keys)
{
    Py_ssize_t size, prefix;
    uint8_t *mem;
    if (keys->dk_usable > 1)
        keys->dk_usable--;
    size = keys->dk_nentries + keys->dk_usable;
    prefix = (size + 2 + sizeof(PyObject *) - 1) & ~(sizeof(PyObject *) - 1);
    mem = PyMem_Malloc(prefix + size * sizeof(PyObject *));
    if (mem == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    mem[prefix - 1] = (uint8_t)prefix;
    mem[prefix - 2] = 0;
    memset(mem + prefix, 0, size * sizeof(PyObject *));
#if LE_HAS_TAGGED_DICT_OR_VALUES
    *(char **)((char *)obj + LE_MANAGED_DICT_OFFSET) =
        (char *)mem + prefix - 1;
#elif LE_HAS_MANAGED_VALUES_POINTER
    *(uint8_t **)((char *)obj - 4 * (long)sizeof(PyObject *)) = mem + prefix;
#else
#error "LeJIT: object_new makes values, but where they go is unknown"
#endif
    return 0;
}
#endif

/* object_new once its excess_args test has passed at compile time: the
   allocation and, where object_new makes them, a managed dict's values;
   object_new itself for its error for an abstract class, or for a dict it
   would make at a positive offset */
DEFINEFN
PyObject *
psyco_object_new_checked(PyTypeObject *tp)
{
    PyObject *r, *args;
    if (tp->tp_flags & Py_TPFLAGS_IS_ABSTRACT)
        goto object_new;
#if LE_HAS_OBJECT_NEW_MAKES_VALUES
    if (tp->tp_dictoffset != 0) {
        le_dictkeys_t *keys =
            (le_dictkeys_t *)((PyHeapTypeObject *)tp)->ht_cached_keys;
        if (!(tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) || keys == NULL)
            goto object_new;
        r = tp->tp_alloc(tp, 0);
        if (r != NULL && make_values(r, keys) < 0)
            Py_CLEAR(r);
        return r;
    }
#endif
    return tp->tp_alloc(tp, 0);
object_new:
    args = PyTuple_New(0);
    if (args == NULL)
        return NULL;
    r = PyBaseObject_Type.tp_new(tp, args, NULL);
    Py_DECREF(args);
    return r;
}

/* slot_tp_init's error for a result that isn't None */
static PyObject *
init_result_error(PyObject *res)
{
    PyErr_Format(PyExc_TypeError, LE_MSG_INIT_RETURNED, Py_TYPE(res)->tp_name);
    return NULL;
}

/* __init__'s step: slot_tp_init's test of its result, then type_call's
   instance (saved) */
static vinfo_t *
init_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved, bool inlined)
{
    condition_code_t cc = integer_cmp_i(po, r, (long)Py_None, Py_NE);
    if (cc == CC_ERROR)
        goto error;
    if (runtime_condition_f(po, cc)) {
        psyco_generic_call(po, init_result_error,
                           CfReturnTypePtr | CfPyErrAlways, "v", r);
        goto error;
    }
    vinfo_decref(r, po);
    vinfo_incref(saved[0]);
    return saved[0];
error:
    vinfo_decref(r, po);
    return NULL;
}

static bool
has_vectorcall(PyTypeObject *tp)
{
#if LE_HAS_VECTORCALL
    return PyVectorcall_Function((PyObject *)tp) != NULL;
#else
    return false;
#endif
}

/* PyObject_Call's call of the class tp: through its vectorcall where it
   has one, with the arguments in an array where they are known; else
   type_call, which takes the tuple and the dict (made of pending keywords)
   that PyObject_Vectorcall would make. A vectorcall gained later is still
   called: PyObject_Call reads it at run time. */
static vinfo_t *
class_call(PsycoObject *po, PyTypeObject *tp, vinfo_t *vtype, vinfo_t *varg,
           vinfo_t *vkw)
{
    if (has_vectorcall(tp))
        return psyco_residual_call(po, PyObject_Call, vtype, varg, vkw);
    return psyco_generic_call(po, PyObject_Call, CfCommonNewRefPyObject, "vvv",
                              vtype, varg, vkw);
}

/* The facts LeJIT's own class call relies on, behind the class's template
   guard: its instances may be virtual (PsycoInstance_TemplateOk), its
   __new__ is object.__new__, and its __init__ is object.__init__ (plain)
   or one from Python (with_init), whose function the call's lookup of it
   guards. The metaclass's __call__ is type.__call__ by the guard of the
   call itself (pabstract.c:PsycoObject_Call promotes it), and a class
   can't change its metaclass. */
static bool
plain_call_ok(PyTypeObject *tp)
{
    return tp->tp_new == PyBaseObject_Type.tp_new &&
           tp->tp_init == PyBaseObject_Type.tp_init && !has_vectorcall(tp) &&
           PsycoInstance_TemplateOk(tp);
}
static bool
init_call_ok(PyTypeObject *tp)
{
    return tp->tp_new == PyBaseObject_Type.tp_new &&
           tp->tp_init == slot_tp_init && !has_vectorcall(tp) &&
           PsycoInstance_TemplateOk(tp);
}
static psyco_template_t plain_call = {plain_call_ok};
static psyco_template_t with_init = {init_call_ok};

/* type_call for a class known now. LeJIT owns the call where the class's
   template holds: self is a virtual instance, and __init__ runs on it,
   inlined where it may be; then, as type_call, its result must be None
   (init_step). Elsewhere self is real: object_new behind guards of the
   class's slots, or CPython's whole call. */
DEFINEFN
vinfo_t *
psyco_heap_type_call(PsycoObject *po, PyTypeObject *tp, vinfo_t *vtype,
                     vinfo_t *varg, vinfo_t *vkw)
{
    newfunc new;
    initproc init;
    PyObject *m = NULL;
    vinfo_t *vobj, *r;
    struct inline_step_s step;
    struct {
        newfunc new;
        initproc init;
    } seen;
    bool inline_ok = (po->pr.inline_tail & LE_INLINE_CONT_CALL) != 0;
    int n = PsycoTuple_Load(varg);

    if (n < 0 || !psyco_knowntobe(vkw, 0) || slot_tp_init == NULL ||
        !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || has_vectorcall(tp))
        goto fallback;

    /* LeJIT's own call: the instance may stay virtual with
       object.__init__, or with an __init__ function that may be inlined;
       one that isn't makes it real first (psyfunc.c:call_pyfunc). The
       slots are read through the log, so a replay takes the path the
       compile took; the template's guard then stands for them. */
    seen.new = tp->tp_new;
    seen.init = tp->tp_init;
    LE_LOG_READ(po, seen, 0);
    if (seen.new == PyBaseObject_Type.tp_new &&
        (seen.init == PyBaseObject_Type.tp_init ? n == 0
                                                : seen.init == slot_tp_init)) {
        psyco_template_t *t = &plain_call;
        if (seen.init == slot_tp_init) {
            switch (special_method(po, tp, &tp->tp_init, init_name, &m)) {
                case 1:
                    break;
                case -1:
                    return NULL;
                default:
                    goto fallback;
            }
            /* none: lookup_method's AttributeError */
            if (m == NULL)
                goto fallback;
            t = &with_init;
        }
        if (m == NULL || (inline_ok && po->pr.inline_depth < LE_INLINE_DEPTH &&
                          PyFunction_Check(m)))
            switch (PsycoInstance_New(po, tp, t, &vobj)) {
                case 1:
                    goto made;
                case -1:
                    return NULL;
                default:
                    break;
            }
    }

    switch (Psyco_TypeSlot(po, tp, &tp->tp_new, (void **)&new)) {
        case 1:
            break;
        case 0:
            goto fallback;
        default:
            return NULL;
    }
    if (new != PyBaseObject_Type.tp_new)
        goto fallback;
    switch (Psyco_TypeSlot(po, tp, &tp->tp_init, (void **)&init)) {
        case 1:
            break;
        case 0:
            goto fallback;
        default:
            return NULL;
    }
    if (init == PyBaseObject_Type.tp_init ? n > 0 : init != slot_tp_init)
        goto fallback;
    m = NULL;
    if (init == slot_tp_init) {
        switch (special_method(po, tp, &tp->tp_init, init_name, &m)) {
            case 1:
                break;
            case -1:
                return NULL;
            default:
                goto fallback;
        }
        /* none: lookup_method's AttributeError */
        if (m == NULL)
            goto fallback;
    }
    vobj = psyco_generic_call(po, psyco_object_new_checked,
                              CfCommonNewRefPyObject, "l", (long)tp);
made:
    if (vobj == NULL || m == NULL)
        return vobj;
    /* slot_tp_init: _PyObject_Call_Prepend(__init__, self, args, NULL);
       inlined only as the call's whole result */
    step.fn = init_step;
    step.no = 0;
    step.nsaved = 1;
    step.saved[0] = vobj;
    r = psyco_call_with_step(po, m, vobj, &PsycoTuple_GET_ITEM(varg, 0), n,
                             &step, inline_ok);
    vinfo_decref(vobj, po);
    return r;
fallback:
    return class_call(po, tp, vtype, varg, vkw);
}

#define BINARY(i)                                                             \
    static vinfo_t *pslot_binary_##i(PsycoObject *po, vinfo_t *a, vinfo_t *b) \
    {                                                                         \
        return slot_binary(po, &number_slots[i], a, b);                       \
    }
#define UNARY(i)                                                 \
    static vinfo_t *pslot_unary_##i(PsycoObject *po, vinfo_t *a) \
    {                                                            \
        return slot_unary(po, &number_slots[i], a);              \
    }
/* clang-format off */
BINARY(0) BINARY(1) BINARY(2) BINARY(3) BINARY(4) BINARY(5) BINARY(6)
BINARY(7) BINARY(8) BINARY(9) BINARY(10) BINARY(11) BINARY(12)
UNARY(13) UNARY(14) UNARY(15) UNARY(16)
#undef BINARY
#undef UNARY
#define INPLACE(i)                                                      \
    static vinfo_t *pslot_inplace_##i(PsycoObject *po, vinfo_t *a,      \
                                      vinfo_t *b)                       \
    {                                                                   \
        return slot_inplace(po, &inplace_slots[i], a, b);               \
    }
/* clang-format off */
INPLACE(0) INPLACE(1) INPLACE(2) INPLACE(3) INPLACE(4) INPLACE(5)
INPLACE(6) INPLACE(7) INPLACE(8) INPLACE(9) INPLACE(10) INPLACE(11)
#undef INPLACE
static void *const inplace_metas[N_INPLACE_SLOTS] = {
    pslot_inplace_0, pslot_inplace_1, pslot_inplace_2,  pslot_inplace_3,
    pslot_inplace_4, pslot_inplace_5, pslot_inplace_6,  pslot_inplace_7,
    pslot_inplace_8, pslot_inplace_9, pslot_inplace_10, pslot_inplace_11,
};
/* clang-format on */
static void *const number_metas[N_NUMBER_SLOTS] = {
    pslot_binary_0,  pslot_binary_1, pslot_binary_2,  pslot_binary_3,
    pslot_binary_4,  pslot_binary_5, pslot_binary_6,  pslot_binary_7,
    pslot_binary_8,  pslot_binary_9, pslot_binary_10, pslot_binary_11,
    pslot_binary_12, pslot_unary_13, pslot_unary_14,  pslot_unary_15,
    pslot_unary_16,
};
/* clang-format on */

static PyObject *
slot_name(const char *s)
{
    PyObject *o = PyUnicode_InternFromString(s);
    if (o == NULL)
        OUT_OF_MEMORY();
    return o;
}

/* a class defining every special method above: type_new gives it the
   slot functions (update_one_slot's generic case, as the values are
   neither wrappers nor None) */
static PyTypeObject *
probe_slots(void)
{
    PyObject *d = PyDict_New(), *t = NULL;
    size_t i;
    if (d == NULL)
        return NULL;
    for (i = 0; i < N_NUMBER_SLOTS; i++)
        if (PyDict_SetItemString(d, number_slots[i].op, Py_True) < 0 ||
            (number_slots[i].rop != NULL &&
             PyDict_SetItemString(d, number_slots[i].rop, Py_True) < 0))
            goto done;
    for (i = 0; i < N_INPLACE_SLOTS; i++)
        if (PyDict_SetItemString(d, inplace_slots[i].op, Py_True) < 0)
            goto done;
    for (i = 0; i < 6; i++)
        if (PyDict_SetItemString(d, richcmp_names[i], Py_True) < 0)
            goto done;
    if (PyDict_SetItemString(d, "__init__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__getitem__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__setitem__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__call__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__iter__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__next__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__len__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__bool__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__contains__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__hash__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__getattr__", Py_True) < 0 ||
        PyDict_SetItemString(d, "__setattr__", Py_True) < 0)
        goto done;
    t = PyObject_CallFunction((PyObject *)&PyType_Type, "s(O)O", "le_slots",
                              (PyObject *)&PyBaseObject_Type, d);
    if (t != NULL && !PyType_Check(t))
        Py_CLEAR(t);
done:
    Py_DECREF(d);
    return (PyTypeObject *)t;
}

/* slot_tp_getattro: what slot_tp_getattr_hook makes a class's
   tp_getattro once a load finds it has __getattribute__ and no
   __getattr__; NULL if not found */
static getattrofunc
probe_getattro(void)
{
    PyObject *d = PyDict_New(), *t = NULL, *obj = NULL, *r = NULL;
    PyObject *len = PyDict_GetItemString(PyEval_GetBuiltins(), "len");
    getattrofunc f = NULL;
    if (d == NULL || len == NULL ||
        PyDict_SetItemString(d, "__getattribute__", len) < 0)
        goto done;
    t = PyObject_CallFunction((PyObject *)&PyType_Type, "s(O)O", "le_getattro",
                              (PyObject *)&PyBaseObject_Type, d);
    if (t == NULL || !PyType_Check(t))
        goto done;
    obj = PyObject_CallFunctionObjArgs(t, NULL);
    if (obj != NULL)
        r = PyObject_GetAttrString(obj, "x"); /* len("x") */
    if (r != NULL)
        f = ((PyTypeObject *)t)->tp_getattro;
done:
    Py_XDECREF(r);
    Py_XDECREF(obj);
    Py_XDECREF(d);
    PyErr_Clear();
    /* t is held for good, as probe_slots' */
    return f;
}

INITIALIZATIONFN
void
psy_typeobject_init(void)
{
    PyTypeObject *t = probe_slots();
    size_t i;
    if (t == NULL) {
        PyErr_Clear();
        return;
    }
    for (i = 0; i < N_NUMBER_SLOTS; i++) {
        number_slot_t *s = &number_slots[i];
        s->cfunc = *(void **)((char *)t->tp_as_number + s->offset);
        s->op_name = slot_name(s->op);
        s->rop_name = s->rop != NULL ? slot_name(s->rop) : NULL;
        if (s->cfunc != NULL)
            Psyco_DefineMeta(s->cfunc, number_metas[i]);
    }
    for (i = 0; i < N_INPLACE_SLOTS; i++) {
        inplace_slot_t *s = &inplace_slots[i];
        s->cfunc = *(void **)((char *)t->tp_as_number + s->offset);
        s->op_name = slot_name(s->op);
        if (s->cfunc != NULL)
            Psyco_DefineMeta(s->cfunc, inplace_metas[i]);
    }
    for (i = 0; i < 6; i++) richcmp_name[i] = slot_name(richcmp_names[i]);
    init_name = slot_name("__init__");
    slot_tp_init = t->tp_init;
    slot_tp_richcompare = t->tp_richcompare;
    if (slot_tp_richcompare != NULL)
        Psyco_DefineMeta(slot_tp_richcompare, pslot_tp_richcompare);
    getitem_name = slot_name("__getitem__");
    setitem_name = slot_name("__setitem__");
    delitem_name = slot_name("__delitem__");
    slot_mp_subscript = t->tp_as_mapping->mp_subscript;
    slot_mp_ass_subscript = t->tp_as_mapping->mp_ass_subscript;
    if (slot_mp_subscript != NULL)
        Psyco_DefineMeta(slot_mp_subscript, pslot_mp_subscript);
    if (slot_mp_ass_subscript != NULL)
        Psyco_DefineMeta(slot_mp_ass_subscript, pslot_mp_ass_subscript);
    call_name = slot_name("__call__");
    slot_tp_call = t->tp_call;
    if (slot_tp_call != NULL)
        Psyco_DefineMeta(slot_tp_call, pslot_tp_call);
    iter_name = slot_name("__iter__");
    psyco_slot_tp_iter = t->tp_iter;
    if (psyco_slot_tp_iter != NULL)
        Psyco_DefineMeta(psyco_slot_tp_iter, pslot_tp_iter);
    next_name = slot_name("__next__");
    psyco_slot_tp_iternext = t->tp_iternext;
    if (psyco_slot_tp_iternext != NULL)
        Psyco_DefineMeta(psyco_slot_tp_iternext, pslot_tp_iternext);
    block_special_name[LE_SPECIAL_ENTER] = slot_name("__enter__");
    block_special_name[LE_SPECIAL_EXIT] = slot_name("__exit__");
    block_special_name[LE_SPECIAL_DIR] = slot_name("__dir__");
    block_special_name[LE_SPECIAL_CLASS] = slot_name("__class__");
    block_special_name[LE_SPECIAL_DICT] = slot_name("__dict__");
    len_name = slot_name("__len__");
    length_hint_name = slot_name("__length_hint__");
    slot_sq_item = t->tp_as_sequence->sq_item;
    if (PyType_Ready(&le_stepper_type) < 0 || !iter_helpers_init()) {
        PyErr_Clear();
        items_fn = items_again_fn = seq_items_fn = NULL;
    }
    slot_sq_length = t->tp_as_sequence->sq_length;
    if (slot_sq_length != NULL)
        Psyco_DefineMeta(slot_sq_length, pslot_sq_length);
    bool_name = slot_name("__bool__");
    slot_nb_bool = t->tp_as_number->nb_bool;
    if (slot_nb_bool != NULL)
        Psyco_DefineMeta(slot_nb_bool, pslot_nb_bool);
    contains_name = slot_name("__contains__");
    slot_sq_contains = t->tp_as_sequence->sq_contains;
    if (slot_sq_contains != NULL)
        Psyco_DefineMeta(slot_sq_contains, pslot_sq_contains);
    hash_name = slot_name("__hash__");
    slot_tp_hash = t->tp_hash;
    if (slot_tp_hash != NULL)
        Psyco_DefineMeta(slot_tp_hash, pslot_tp_hash);
    Psyco_DefineMeta(PyObject_HashNotImplemented, phash_not_implemented);
    psyco_slot_tp_getattr_hook = t->tp_getattro;
    psyco_slot_tp_getattro = probe_getattro();
    psyco_slot_tp_setattro = t->tp_setattro;
    {
        PyObject *d = PyDict_GetItemString(le_type_dict(t), "__dict__");
        if (d != NULL && Py_TYPE(d) == &PyGetSetDescr_Type)
            psyco_instance_dict_get =
                ((PyGetSetDescrObject *)d)->d_getset->get;
    }
    /* t is held for good: a class is in reference cycles, which freeing
       it would leave to the user's next gc.collect() */
}
