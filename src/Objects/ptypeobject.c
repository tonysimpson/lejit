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
 * The known types stay right across calls: assigning __class__ hands the
 * frame to ceval (Python/frames.c:class_set). Only the replay of the rest
 * of an instruction to where ceval takes over (po->pr.class_unchecked)
 * doesn't know them, and forgets them when the instruction ends; there a
 * meta (a second slot of binary_op1 or try_rich_compare) is the slot
 * function, and the reflected method after self's declined is looked up
 * only if the types are still known, else it is binary_rest, CPython's
 * end of SLOT1BINFULL with the types as they are then.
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
#include "pboolobject.h"
#include "ptupleobject.h"
#include "pdictobject.h"
#include "pmethodobject.h"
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
/* object's comparison methods (object_richcompare): __eq__ is True for
   the same object, __ne__ inverts __eq__, the others decline */
static PyObject *object_cmp[6];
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
    *f = descr;
    return descr == NULL || PyFunction_Check(descr) ? 1 : 0;
}

/* The wrappers CPython makes of a C class's slots as its special methods
   (typeobject.c's slotdefs), by name: for each name the metas here look
   up, the wrapper that calls the slot's C function as the meta would call
   it, found at start-up from a C class that has one (slot_wrapper_add).
   Where names share a slot (__setitem__ and __delitem__, an operator and
   its reflection, the six comparisons), a class defining one of them in
   Python has the slot function there, and may inherit another from a C
   class (special_method's 0): that C function is called directly
   (inherited_slot), through its meta where it has one. */
typedef struct {
    PyObject *name;
    wrapperfunc wrapper;
    int flags;
} slot_wrapper_t;
#define SLOT_WRAPPERS_MAX 64
static slot_wrapper_t slot_wrappers[SLOT_WRAPPERS_MAX];
static int n_slot_wrappers;

/* the C function of 'm', the method 'name' that special_method found for
   the class 'ts', where it is a C class's wrapper of its slot for that
   name (slot_wrappers) and is for instances of ts, as its call checks;
   else NULL */
static void *
inherited_slot(PyObject *m, PyTypeObject *ts, PyObject *name)
{
    PyWrapperDescrObject *d = (PyWrapperDescrObject *)m;
    int i;
    if (m == NULL || Py_TYPE(m) != &PyWrapperDescr_Type ||
        !PyType_IsSubtype(ts, PyDescr_TYPE(d)))
        return NULL;
    for (i = 0; i < n_slot_wrappers; i++)
        if (slot_wrappers[i].name == name)
            return d->d_base->wrapper == slot_wrappers[i].wrapper &&
                           d->d_base->flags == slot_wrappers[i].flags
                       ? d->d_wrapped
                       : NULL;
    return NULL;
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
    void *fo;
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
            case 0:
                /* a reflected wrapper calls it with self first */
                if ((fo = inherited_slot(mo, to, s->rop_name)) == NULL)
                    break;
                return number_step(
                    po,
                    Psyco_META2(po, fo, CfCommonCheckNotImplemented, "vv",
                                self, other),
                    STEP_REFLECTED | (no & ~STEP_KIND & ~STEP_DO_OTHER), saved,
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
   operator's (PsycoNumber_InlineRest). Where m is a C class's wrapper,
   'f' is its C function (inherited_slot), called with self first, as the
   reflected wrapper calls it too. */
static vinfo_t *
number_call(PsycoObject *po, PyObject *m, void *f, vinfo_t *self,
            vinfo_t *other, size_t offset, bool inplace, long no)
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
    if (f != NULL)
        r = number_step(
            po,
            Psyco_META2(po, f, CfCommonCheckNotImplemented, "vv", self, other),
            no, step.saved, false);
    else if ((no & STEP_KIND) == STEP_REFLECTED)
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
    void *fs, *fo = NULL, *self_c = NULL, *other_c = NULL;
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
            case 0:
                if ((self_c = inherited_slot(ms, ts, s->op_name)) != NULL)
                    break;
                goto generic;
            case -1:
                return NULL;
            default:
                goto generic;
        }
    /* after self's method, its step finds other's */
    if (self_has && ms != NULL)
        return number_call(
            po, ms, self_c, self, other, s->offset, false,
            STEP_SELF | (do_other ? STEP_DO_OTHER : 0) | (index << 3));
    if (do_other) {
        switch (special_method(po, to,
                               (char *)to->tp_as_number + s->offset + 1,
                               s->rop_name, &mo)) {
            case 1:
                break;
            case 0:
                if ((other_c = inherited_slot(mo, to, s->rop_name)) != NULL)
                    break;
                goto generic;
            case -1:
                return NULL;
            default:
                goto generic;
        }
        if (mo != NULL)
            return number_call(po, mo, other_c, self, other, s->offset, false,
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
    void *f = NULL;
    if (ts == NULL || ts->tp_as_number == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, (char *)ts->tp_as_number + s->offset,
                           s->op_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, s->op_name)) != NULL)
                break;
            goto generic;
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m != NULL)
        return number_call(po, m, f, self, other, s->offset, true,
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
    void *f;
    if (ts == NULL || ts->tp_as_number == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, (char *)ts->tp_as_number + s->offset,
                           s->op_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, s->op_name)) == NULL)
                goto generic;
            return Psyco_META1(po, f, CfCommonNewRefPyObject, "v", self);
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

/* after a rich comparison method: its result, or inlined into COMPARE_OP,
   what the instruction pushes, the rest of do_richcompare run where the
   method declined ('no' the op, and STEP_TO_BOOL) */
#define STEP_TO_BOOL 8
/* the method is __eq__ for object.__ne__, which inverts its result */
#define STEP_NE_BY_EQ 16
static vinfo_t *
result_truth(PsycoObject *po, vinfo_t *r);

/* the bool of 't', a truth (1 or 0) or NULL, which it takes; with
   'invert', of its negation */
static vinfo_t *
truth_to_bool(PsycoObject *po, vinfo_t *t, bool invert)
{
    condition_code_t cc;
    vinfo_t *b;
    if (t == NULL)
        return NULL;
    cc = integer_non_null(po, t);
    b = cc == CC_ERROR
            ? NULL
            : PsycoBool_FromCondition(po, invert ? INVERT_CC(cc) : cc);
    vinfo_decref(t, po);
    return b;
}

static vinfo_t *
richcompare_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved,
                 bool inlined)
{
    r = not_implemented(po, r);
    if (r != NULL && (no & STEP_NE_BY_EQ) && !IS_NOTIMPLEMENTED(r))
        return truth_to_bool(po, result_truth(po, r), true);
    if (!inlined || r == NULL)
        return r;
    if (IS_NOTIMPLEMENTED(r)) {
        vinfo_decref(r, po);
        r = PsycoObject_RichCompareRest(po, saved[0], saved[1], (int)(no & 7));
        if (r == NULL)
            return NULL;
    }
    if (!(no & STEP_TO_BOOL))
        return r;
    return truth_to_bool(po, result_truth(po, r), false);
}

/* object.__eq__ of self and other: True for the same object, else
   NotImplemented */
static vinfo_t *
object_eq(PsycoObject *po, vinfo_t *self, vinfo_t *other)
{
    condition_code_t cc = integer_cmp(po, self, other, Py_EQ);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc))
        return psyco_vi_Py_True();
    return psyco_vi_NotImplemented();
}

/* slot_tp_richcompare: call_unbound with a method found, else
   NotImplemented */
static vinfo_t *
pslot_tp_richcompare(PsycoObject *po, vinfo_t *self, vinfo_t *other, long op)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    struct inline_step_s step;
    long ne_by_eq = 0;
    bool here;
    int r;
    void *f;
    if (ts == NULL || op < 0 || op > 5 || po->pr.class_unchecked)
        goto generic;
    r = special_method(po, ts, (char *)&ts->tp_richcompare + op,
                       richcmp_name[op], &m);
    if (r == 0 && m != NULL && m == object_cmp[op]) {
        /* object's own method (object_richcompare) */
        if (op == Py_EQ)
            return object_eq(po, self, other);
        if (op != Py_NE)
            return psyco_vi_NotImplemented();
        /* object.__ne__: the inverse of the class's __eq__, which it calls
           through the type's slot, this one */
        r = special_method(po, ts, (char *)&ts->tp_richcompare + Py_EQ,
                           richcmp_name[Py_EQ], &m);
        if (r == 1 && m == NULL)
            goto generic;
        ne_by_eq = STEP_NE_BY_EQ;
    }
    if (r < 0)
        return NULL;
    if (r == 0 && !ne_by_eq) {
        /* each comparison's wrapper passes its own op */
        if ((f = inherited_slot(m, ts, richcmp_name[op])) == NULL)
            goto generic;
        return Psyco_META3(po, f, CfCommonCheckNotImplemented, "vvl", self,
                           other, op);
    }
    if (r != 1)
        goto generic;
    if (m == NULL)
        return psyco_vi_NotImplemented();
    here =
        le_inline_for(po, (const void *)PsycoObject_RichCompare, self, other);
    step.fn = richcompare_step;
    step.no =
        op | ne_by_eq |
        (here && (po->pr.inline_tail & LE_INLINE_CONT_TO_BOOL) ? STEP_TO_BOOL
                                                               : 0);
    step.nsaved = 2;
    step.saved[0] = self;
    step.saved[1] = other;
    return psyco_call_with_step(po, m, self, &other, 1, &step, here);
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
    void *f;
    if (ts == NULL || ts->tp_as_mapping == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_as_mapping->mp_subscript,
                           getitem_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, getitem_name)) == NULL)
                goto generic;
            return Psyco_META2(po, f, CfCommonNewRefPyObject, "vv", self, key);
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
            le_inline_for(po, (const void *)PsycoObject_GetItem, self, NULL));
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
    void *f;
    int n = PsycoTuple_Load(args);
    if (ts == NULL || n < 0 || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_call, call_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, call_name)) == NULL)
                goto generic;
            return Psyco_META3(po, f, CfCommonNewRefPyObject, "vvv", self,
                               args, kw);
        case -1:
            return NULL;
        default:
            goto generic;
    }
    /* inlined where the call is its CALL's, its result the call's */
    if (m != NULL && (kw == NULL || psyco_knowntobe(kw, 0))) {
        struct inline_step_s step;
        step.fn = result_step;
        step.no = 0;
        step.nsaved = 0;
        return psyco_call_with_step(
            po, m, self, &PsycoTuple_GET_ITEM(args, 0), n, &step,
            (po->pr.inline_tail & LE_INLINE_CONT_CALL) != 0);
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

/* __iter__'s step: inlined into GET_ITER, PyObject_GetIter's check that
   it returned an iterator, for self's type (saved), which
   PsycoObject_CallIterSlot makes otherwise */
static vinfo_t *
iter_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved, bool inlined)
{
    (void)no;
    if (!inlined)
        return r;
    return PsycoObject_IterResult(
        po, (PyTypeObject *)CompileTime_Get(saved[0]->source)->value, r);
}

static vinfo_t *
pslot_tp_iter(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    struct inline_step_s step;
    vinfo_t *r;
    void *f;
    if (ts == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_iter, iter_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, iter_name)) == NULL)
                goto generic;
            return Psyco_META1(po, f, CfCommonNewRefPyObject, "v", self);
        case -1:
            return NULL;
        default:
            goto generic;
    }
    if (m == NULL)
        goto generic;
    step.fn = iter_step;
    step.no = 0;
    step.nsaved = 1;
    step.saved[0] = fixed_value((long)ts);
    r = psyco_call_with_step(
        po, m, self, NULL, 0, &step,
        le_inline_for(po, (const void *)PsycoObject_GetIter, self, NULL));
    vinfo_decref(step.saved[0], po);
    return r;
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
    bool here;
    void *f;
    if (ts == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_iternext, next_name, &m)) {
        case 1:
            break;
        case 0:
            /* its end without StopIteration, which the wrapper sets */
            if ((f = inherited_slot(m, ts, next_name)) == NULL)
                goto generic;
            return Psyco_META1(po, f, CfCommonIterNext, "v", self);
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
    here = le_inline_for(po, (const void *)PsycoIter_Next, self, NULL);
    /* next(it, default)'s, whose tail gives the default on StopIteration */
    if (here && (po->pr.inline_tail & LE_INLINE_CONT_STOP)) {
        step.nsaved = 1;
        step.saved[0] = po->pr.inline_b;
    }
    return psyco_call_with_step(po, m, self, NULL, 0, &step, here);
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
    PyObject *name = value == NULL ? delitem_name : setitem_name;
    vinfo_t *args[2], *r;
    struct inline_step_s step;
    void *f;
    if (ts == NULL || ts->tp_as_mapping == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(
        po, ts, (char *)&ts->tp_as_mapping->mp_ass_subscript + (value == NULL),
        name, &m)) {
        case 1:
            break;
        case -1:
            return NULL;
        case 0:
            /* __delitem__'s wrapper passes a NULL value */
            if ((f = inherited_slot(m, ts, name)) == NULL)
                goto generic;
            if (value == NULL)
                return Psyco_META3(po, f, CfCommonIntZeroOk, "vvl", self, key,
                                   (long)NULL);
            return Psyco_META3(po, f, CfCommonIntZeroOk, "vvv", self, key,
                               value);
        default:
            goto generic;
    }
    if (m == NULL)
        goto generic;
    args[0] = key;
    args[1] = value;
    step.fn = result_step;
    step.no = 0;
    step.nsaved = 0;
    r = psyco_call_with_step(
        po, m, self, args, value != NULL ? 2 : 1, &step,
        le_inline_for(po,
                      value != NULL ? (const void *)PsycoObject_SetItem
                                    : (const void *)PsycoObject_DelItem,
                      self, NULL));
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

/* 'r', a special method's result, as a word where it is an exact int
   that fits in one and is not 'op' 'bad' (Py_LT 0: negative): 1 with *pw
   a new reference; 0 where it isn't, on a path of its own; -1 on an
   error */
static int
exact_int_word(PsycoObject *po, vinfo_t *r, int op, long bad, vinfo_t **pw)
{
    condition_code_t cc;
    vinfo_t *w;
    int k;
    *pw = NULL;
    if (Psyco_KnownType(r) != &PyLong_Type)
        return 0;
    k = PsycoLong_Word(po, r, &w);
    if (k <= 0)
        return k;
    cc = integer_cmp_i(po, w, bad, op);
    if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
        vinfo_decref(w, po);
        return cc == CC_ERROR ? -1 : 0;
    }
    *pw = w;
    return 1;
}

/* __len__'s step: its result's checks, then for len() inlined
   (PsycoObject_Length) the int */
static vinfo_t *
len_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved, bool inlined)
{
    vinfo_t *len = NULL, *x;
    /* an exact int in a word, not negative, is the length itself */
    if (r != NULL && exact_int_word(po, r, Py_LT, 0, &len) < 0) {
        vinfo_decref(r, po);
        return NULL;
    }
    if (len == NULL)
        len = psyco_generic_call(
            po, cimpl_len_result,
            CfReturnTypeNative | CfNotNegative | CfPyErrIfNeg | CfNoBlock, "v",
            r);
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
    void *f;
    if (ts == NULL || ts->tp_as_sequence == NULL || po->pr.class_unchecked)
        goto generic;
    switch (
        special_method(po, ts, &ts->tp_as_sequence->sq_length, len_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, len_name)) == NULL)
                goto generic;
            return Psyco_META1(po, f, CfCommonPySSizeTResult, "v", self);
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
        le_inline_for(po, (const void *)PsycoObject_Length, self, NULL));
generic:
    return psyco_generic_call(po, slot_sq_length, CfCommonPySSizeTResult, "v",
                              self);
}

/* the standins, by pointer: compared, never hashed, as frame walks and
   making blocks real test them at run time */
#define STANDINS_MAX 64
static PyObject *standin_builtin[STANDINS_MAX], *standin_obj[STANDINS_MAX];
/* whether the standin takes a call with keywords, else the builtin does */
static char standin_keywords[STANDINS_MAX];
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
   the builtin (__real__'s) are CPython's. A builtin type may have a class
   standing for its objects and a function standing for its calls (reversed,
   whose call may give another type's object): the call is the function's.
   A call with keywords known now is the builtin's where the standin would
   only pass it on. */
DEFINEFN PyObject *
le_standin_of(PsycoObject *po, vinfo_t *callable, vinfo_t *kw)
{
    PyObject *b, *names;
    vinfo_t **values;
    int i, found = -1;
    if (nstandins == 0 || !is_compiletime(callable->source) ||
        le_standin_code(po->pr.co))
        return NULL;
    b = (PyObject *)CompileTime_Get(callable->source)->value;
    for (i = 0; i < nstandins; i++)
        if (standin_builtin[i] == b) {
            found = i;
            if (!PyType_Check(standin_obj[i]))
                break;
        }
    if (found < 0)
        return NULL;
    if (!standin_keywords[found] &&
        (names = PsycoDict_PendingNames(kw, &values)) != NULL &&
        PyTuple_GET_SIZE(names) > 0)
        return NULL;
    return standin_obj[found];
}

/* the standin of method 'ml' (its C function) of 'self', where compiled
   code knows self's type to be the type whose method descriptor the
   standin stands for */
DEFINEFN PyObject *
le_standin_method(PsycoObject *po, PyMethodDef *ml, vinfo_t *self)
{
    int i;
    if (nstandins == 0 || le_standin_code(po->pr.co))
        return NULL;
    for (i = 0; i < nstandins; i++) {
        PyObject *b = standin_builtin[i];
        if (Py_TYPE(b) == &PyMethodDescr_Type &&
            ((PyMethodDescrObject *)b)->d_method == ml)
            return Psyco_KnownType(self) == PyDescr_TYPE(b) ? standin_obj[i]
                                                            : NULL;
    }
    return NULL;
}

/* the helper registered under 'name' (a str in place of the builtin),
   which C code compiling an operation calls, or NULL */
DEFINEFN PyObject *
le_standin_named(PsycoObject *po, const char *name)
{
    int i;
    if (le_standin_code(po->pr.co))
        return NULL;
    for (i = 0; i < nstandins; i++)
        if (PyUnicode_Check(standin_builtin[i]) &&
            PyUnicode_CompareWithASCIIString(standin_builtin[i], name) == 0)
            return standin_obj[i];
    return NULL;
}

/* lejit._core._standin(builtin, standin, file, keywords): compiled code
   calls standin in place of builtin, a call with keywords too only with
   'keywords'; every standin's code is in one file, its code objects'
   co_filename, held for good */
DEFINEFN PyObject *
le_standin_add(PyObject *self, PyObject *args)
{
    PyObject *b, *o, *file;
    int i, keywords;
    if (!PyArg_ParseTuple(args, "OOUp", &b, &o, &file, &keywords))
        return NULL;
    if (standin_file != NULL && file != standin_file) {
        PyErr_SetString(PyExc_ValueError,
                        "lejit: every standin is in one file");
        return NULL;
    }
    /* a class and a function of the same builtin are both kept */
    for (i = 0;
         i < nstandins && (standin_builtin[i] != b ||
                           PyType_Check(standin_obj[i]) != PyType_Check(o));
         i++);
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
    standin_keywords[i] = (char)keywords;
    if (standin_file == NULL) {
        Py_INCREF(file);
        standin_file = file;
    }
    Py_RETURN_NONE;
}

/* lejit._core._real(o): o as code outside compiled code sees it, the
   builtin's object its standin's __real__ gives for a standin's own */
DEFINEFN PyObject *
le_standin_real(PyObject *self, PyObject *o)
{
    static PyObject *real_name;
    if (le_standin_builtin((PyObject *)Py_TYPE(o)) == NULL) {
        Py_INCREF(o);
        return o;
    }
    if (real_name == NULL &&
        (real_name = PyUnicode_InternFromString("__real__")) == NULL)
        return NULL;
    return PyObject_CallMethodObjArgs(o, real_name, NULL);
}

/* lejit._core._reverse_iter(tp, seq, index): a new object of tp, reversed
   or list_reverseiterator, holding seq (None: it has ended) and index as
   they are, for a standin's __real__: reversed() would call seq's methods
   again, and __setstate__ moves the index into the list's length */
DEFINEFN PyObject *
le_standin_reverse_iter(PyObject *self, PyObject *args)
{
    PyTypeObject *tp;
    PyObject *seq;
    Py_ssize_t index;
    reverseiterobject *r;
    if (!PyArg_ParseTuple(args, "O!On", &PyType_Type, &tp, &seq, &index))
        return NULL;
    if ((tp != &PyReversed_Type && tp != &PyListRevIter_Type) ||
        (tp == &PyListRevIter_Type && seq != Py_None && !PyList_Check(seq))) {
        PyErr_BadInternalCall();
        return NULL;
    }
    r = PyObject_GC_New(reverseiterobject, tp);
    if (r == NULL)
        return NULL;
    r->index = index;
    r->seq = seq == Py_None ? NULL : seq;
    Py_XINCREF(r->seq);
    PyObject_GC_Track((PyObject *)r);
    return (PyObject *)r;
}

/* lejit._core._stepped(x): whether a consumer standin steps x in Python,
   a generator or an instance of a heap type. Read from the type's slots
   only: a type that never went through PyType_Ready may have no type of
   its own, so Python code can't look at it. */
static bool
stepped_type(PyTypeObject *tp)
{
    return tp == &PyGen_Type || (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0;
}

DEFINEFN PyObject *
le_standin_stepped(PyObject *self, PyObject *x)
{
    return PyBool_FromLong(stepped_type(Py_TYPE(x)));
}

static vinfo_t *
pstandin_stepped(PsycoObject *po, vinfo_t *module, vinfo_t *x)
{
    PyTypeObject *tp = Psyco_NeedType(po, x);
    if (tp == NULL)
        return NULL;
    return stepped_type(tp) ? psyco_vi_Py_True() : psyco_vi_Py_False();
}

#ifdef _PyObject_GC_IS_TRACKED
#define GC_TRACKED(o) _PyObject_GC_IS_TRACKED(o)
#else
#define GC_TRACKED(o) PyObject_GC_IsTracked(o)
#endif

/* whether 's', a frozenset, holds nothing the collector may need to see,
   as CPython's untracking of a new frozenset tests its items */
static bool
frozen_items_untracked(PyObject *s)
{
    PyObject *it = PyObject_GetIter(s), *k;
    bool r = it != NULL;
    while (r && (k = PyIter_Next(it)) != NULL) {
        if (PyObject_IS_GC(k) && (!PyTuple_CheckExact(k) || GC_TRACKED(k)))
            r = false;
        Py_DECREF(k);
    }
    Py_XDECREF(it);
    PyErr_Clear();
    return r;
}

/* whether CPython leaves untracked a new frozenset of untracked items */
static int
frozen_untracks(void)
{
    static int untracks = -1;
    PyObject *t, *f;
    if (untracks >= 0)
        return untracks;
    t = Py_BuildValue("(i)", 1);
    f = t == NULL ? NULL : PyFrozenSet_New(t);
    Py_XDECREF(t);
    if (f == NULL) {
        PyErr_Clear();
        return 0;
    }
    untracks = !GC_TRACKED(f);
    Py_DECREF(f);
    return untracks;
}

/* lejit._core._frozen(s): the new set 's', which only its caller holds,
   made the frozenset frozenset_new would have filled with the same adds,
   its table as it is, and untracked where CPython would untrack it */
DEFINEFN PyObject *
le_standin_frozen(PyObject *self, PyObject *s)
{
    if (Py_TYPE(s) != &PySet_Type) {
        PyErr_BadInternalCall();
        return NULL;
    }
    s->ob_type = &PyFrozenSet_Type;
    if (frozen_untracks() && GC_TRACKED(s) && frozen_items_untracked(s))
        PyObject_GC_UnTrack(s);
    Py_INCREF(s);
    return s;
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
    /* inlined: the bool the instruction tests when compiled again */
    return inlined ? truth_to_bool(po, x, false) : x;
}

static vinfo_t *
pslot_nb_bool(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    struct inline_step_s step;
    void *f;
    if (ts == NULL || ts->tp_as_number == NULL || po->pr.class_unchecked)
        goto generic;
    switch (
        special_method(po, ts, &ts->tp_as_number->nb_bool, bool_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, bool_name)) == NULL)
                goto generic;
            return Psyco_META1(po, f, CfCommonInquiry, "v", self);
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
    return psyco_call_with_step(
        po, m, self, NULL, 0, &step,
        le_inline_for(po, (const void *)PsycoObject_IsTrue, self, NULL));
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

/* after __contains__: its result's truth, or inlined into CONTAINS_OP, the
   bool the instruction pushes ('no' for 'not in') */
static vinfo_t *
contains_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved,
              bool inlined)
{
    vinfo_t *t = result_truth(po, r);
    (void)saved;
    return inlined ? truth_to_bool(po, t, no != 0) : t;
}

static vinfo_t *
pslot_sq_contains(PsycoObject *po, vinfo_t *self, vinfo_t *value)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    struct inline_step_s step;
    bool here;
    void *f;
    if (ts == NULL || ts->tp_as_sequence == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_as_sequence->sq_contains,
                           contains_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, contains_name)) != NULL)
                return Psyco_META2(po, f, CfCommonIntBoolOrError, "vv", self,
                                   value);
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
    here = le_inline_for(po, (const void *)PsycoSequence_Contains, self, NULL);
    step.fn = contains_step;
    step.no = here && (po->pr.inline_tail & LE_INLINE_CONT_NOT_IN);
    step.nsaved = 0;
    return psyco_call_with_step(po, m, self, &value, 1, &step, here);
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
    /* an exact int in a word is its own hash, but -1 (cimpl_hash_result's
       -2) */
    switch (exact_int_word(po, r, Py_EQ, -1, &w)) {
        case 1:
            return w;
        case -1:
            return NULL;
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

/* __hash__'s step: its result made a hash, then for hash() inlined
   (builtin hash) the int */
static vinfo_t *
hash_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved, bool inlined)
{
    vinfo_t *h, *x;
    (void)no;
    (void)saved;
    if (r == NULL)
        return NULL;
    h = hash_of_result(po, r);
    vinfo_decref(r, po);
    if (h == NULL || !inlined)
        return h;
    x = PsycoLong_FromSsize_t(po, h);
    vinfo_decref(h, po);
    return x;
}

static vinfo_t *
pslot_tp_hash(PsycoObject *po, vinfo_t *self)
{
    PyTypeObject *ts = Psyco_KnownType(self);
    PyObject *m = NULL;
    struct inline_step_s step;
    void *f;
    if (ts == NULL || po->pr.class_unchecked)
        goto generic;
    switch (special_method(po, ts, &ts->tp_hash, hash_name, &m)) {
        case 1:
            break;
        case 0:
            if ((f = inherited_slot(m, ts, hash_name)) != NULL)
                return Psyco_META1(po, f, CfReturnTypeLong | CfPyErrIfMinus1,
                                   "v", self);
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
    step.fn = hash_step;
    step.no = 0;
    step.nsaved = 0;
    return psyco_call_with_step(
        po, m, self, NULL, 0, &step,
        le_inline_for(po, (const void *)PsycoObject_Hash, self, NULL));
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
    else if (which == LE_SPECIAL_ENTER || which == LE_SPECIAL_EXIT) {
        /* a with's manager, in the frame: of the type it has */
        tp = Psyco_NeedType(po, self);
        if (tp == NULL)
            return -1;
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE))
            return 0;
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

/* object.__new__ (tp_new_wrapper with object as self) and a class's own
   __new__ (slot_tp_new), from probe_slots and object's dict */
static PyCFunction tp_new_wrapper;
static newfunc slot_tp_new;
static PyObject *new_name;

/* The facts object.__new__(tp)'s virtual instance relies on: tp_new_wrapper's
   test of tp's static base passes (the first class in tp_base's chain
   without a __new__ of its own has object's), and the instance's own. */
static bool
object_new_ok(PyTypeObject *tp)
{
    PyTypeObject *base = tp;
    while (base != NULL && base->tp_new == slot_tp_new) base = base->tp_base;
    return base != NULL && base->tp_new == PyBaseObject_Type.tp_new &&
           PsycoInstance_TemplateOk(tp);
}
static psyco_template_t object_new_call = {object_new_ok};

/* The same test of tp's static base alone: a real instance, of tp known
   (one with __slots__, or one LeJIT's instances don't cover) */
static bool
object_new_base_ok(PyTypeObject *tp)
{
    PyTypeObject *base = tp;
    while (base != NULL && base->tp_new == slot_tp_new) base = base->tp_base;
    return base != NULL && base->tp_new == PyBaseObject_Type.tp_new &&
           (tp->tp_flags & Py_TPFLAGS_HEAPTYPE);
}
static psyco_template_t object_new_real = {object_new_base_ok};

/* tp_new_wrapper: object.__new__(cls), however reached (explicit,
   cls.__new__ or super()), for a class known now, with no other argument
   (object_new's errors are for more): LeJIT's own instance, as a class
   call makes it, so the stores that follow compile. Anything else is
   CPython's. tp_new_wrapper takes a tuple and a dict, or (3.13+) an array
   with keyword names: 'vkw' NULL for none in the second form. */
static int tp_new_wrapper_flags;

static vinfo_t *
object_new_call_meta(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs,
                     vinfo_t *vkw)
{
    vinfo_t *vcls, *vobj;
    if (psyco_knowntobe(vself, (long)&PyBaseObject_Type) &&
        (vkw == NULL || psyco_knowntobe(vkw, 0)) &&
        PsycoTuple_Load(vargs) == 1) {
        vcls = PsycoTuple_GET_ITEM(vargs, 0);
        if (is_compiletime(vcls->source)) {
            source_known_t *sk = CompileTime_Get(vcls->source);
            sk_mark_used(po, sk);
            if (PyType_Check((PyObject *)sk->value)) {
                PyTypeObject *tp = (PyTypeObject *)sk->value;
                switch (PsycoInstance_New(po, tp, &object_new_call, &vobj)) {
                    case 1:
                        return vobj;
                    case -1:
                        return NULL;
                    default:
                        break;
                }
                switch (Psyco_TemplateGuard(po, tp, &object_new_real)) {
                    case 1:
                        vobj = psyco_generic_call(po, psyco_object_new_checked,
                                                  CfCommonNewRefPyObject, "l",
                                                  (long)tp);
                        if (vobj != NULL) {
                            Py_INCREF(tp);
                            vinfo_setitem(po, vobj, iOB_TYPE,
                                          vinfo_new(CompileTime_NewSk(
                                              sk_new((long)tp, SkFlagPyObj))));
                        }
                        return vobj;
                    case -1:
                        return NULL;
                    default:
                        break;
                }
            }
        }
    }
    if (vkw == NULL)
        return PsycoCFunction_CallFast(po, tp_new_wrapper,
                                       tp_new_wrapper_flags, vself, vargs);
    return psyco_generic_call(po, tp_new_wrapper, CfCommonNewRefPyObject,
                              "vvv", vself, vargs, vkw);
}

static vinfo_t *
ptp_new_wrapper(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs, vinfo_t *vkw)
{
    return object_new_call_meta(po, vself, vargs, vkw);
}

static vinfo_t *
ptp_new_wrapper_fast(PsycoObject *po, vinfo_t *vself, vinfo_t *vargs)
{
    return object_new_call_meta(po, vself, vargs, NULL);
}

/* type_call's end once tp_new gave obj, with no keywords: obj's __init__
   if it is an instance of type */
static PyObject *
cimpl_type_call_rest(PyTypeObject *type, PyObject *obj, PyObject *args)
{
    Py_INCREF(obj);
    if (!PyObject_TypeCheck(obj, type))
        return obj;
    type = Py_TYPE(obj);
    if (type->tp_init != NULL && type->tp_init(obj, args, NULL) < 0)
        Py_CLEAR(obj);
    return obj;
}

/* The facts type_call's end relies on for a class whose __new__ is its
   own, read after __new__ has run: its __init__ is object's, which takes
   any arguments where __new__ isn't object's, or one from Python. */
static bool
new_object_init_ok(PyTypeObject *tp)
{
    return tp->tp_new == slot_tp_new &&
           tp->tp_init == PyBaseObject_Type.tp_init;
}
static bool
new_slot_init_ok(PyTypeObject *tp)
{
    return tp->tp_init == slot_tp_init;
}
static psyco_template_t new_object_init = {new_object_init_ok};
static psyco_template_t new_slot_init = {new_slot_init_ok};

/* __new__'s step: type_call's end for the object r it gave, saved the
   call's arguments and the class. An object whose type is known now is
   no instance of the class when that type can't change and isn't a
   subclass; a virtual instance of the class itself has its __init__
   run here, inlined where it may be, under a guard of the class read
   now (__new__ may have changed it). Anything else is CPython's end. */
static vinfo_t *
new_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved, bool inlined)
{
    vinfo_t *varg = saved[0], *x;
    PyTypeObject *tp = (PyTypeObject *)fixed_of(saved[1]);
    PyTypeObject *rt = Psyco_KnownType(r);
    psyco_template_t *t;
    struct inline_step_s step;
    PyObject *m = NULL;
    initproc init;
    if (rt != NULL && rt != tp && !Psyco_TypeMutable(rt) &&
        !PyType_IsSubtype(rt, tp))
        return r;
    if (rt != tp || !PsycoInstance_IsVirtual(r))
        goto rest;
    init = tp->tp_init;
    LE_LOG_READ(po, init, 0);
    if (init == PyBaseObject_Type.tp_init)
        t = &new_object_init;
    else if (init == slot_tp_init)
        t = &new_slot_init;
    else
        goto rest;
    switch (Psyco_TemplateGuard(po, tp, t)) {
        case 1:
            break;
        case 0:
            goto rest;
        default:
            goto error;
    }
    if (t == &new_object_init)
        return r;
    switch (special_method(po, tp, &tp->tp_init, init_name, &m)) {
        case 1:
            break;
        case -1:
            goto error;
        default:
            goto rest;
    }
    /* none: lookup_method's AttributeError */
    if (m == NULL)
        goto rest;
    step.fn = init_step;
    step.no = 0;
    step.nsaved = 1;
    step.saved[0] = r;
    x = psyco_call_with_step(po, m, r, &PsycoTuple_GET_ITEM(varg, 0),
                             PsycoTuple_Load(varg), &step, inlined);
    vinfo_decref(r, po);
    return x;
rest:
    x = psyco_generic_call(po, cimpl_type_call_rest, CfCommonNewRefPyObject,
                           "lvv", (long)tp, r, varg);
    vinfo_decref(r, po);
    return x;
error:
    vinfo_decref(r, po);
    return NULL;
}

/* The facts LeJIT's call of a class with a __new__ of its own relies on,
   behind the class's template guard: tp_new is slot_tp_new, which calls
   the class's __new__ (looked up behind a guard of its own), and nothing
   replaces type_call. */
static bool
new_call_ok(PyTypeObject *tp)
{
    return tp->tp_new == slot_tp_new && !has_vectorcall(tp);
}
static psyco_template_t new_call = {new_call_ok};

/* The facts slot_tp_new's lookup of __new__ on a class relies on for a
   metaclass other than type (abc.ABCMeta): its load is type's, and what it
   has of that name is no data descriptor, so the class's own wins. Its
   type is static, so it can't gain a __set__ the guard doesn't see. */
static bool
meta_new_ok(PyTypeObject *meta)
{
    PyObject *d;
    if (meta->tp_getattro != PyType_Type.tp_getattro)
        return false;
    d = _PyType_Lookup(meta, new_name);
    return d == NULL || (!(Py_TYPE(d)->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
                         Py_TYPE(d)->tp_descr_set == NULL);
}
static psyco_template_t meta_new = {meta_new_ok};

/* type_call for a class whose __new__ is its own: slot_tp_new's lookup of
   __new__ on the class, where the metaclass's own is no data descriptor
   (type's never is), and its call with the class first, inlined where it
   may be, then type_call's end (new_step). NULL with no exception set
   where the class is not such a class now: the caller's call. */
static vinfo_t *
new_class_call(PsycoObject *po, PyTypeObject *tp, vinfo_t *vtype,
               vinfo_t *varg, vinfo_t *vkw, int n, bool inline_ok)
{
    PyObject *descr;
    vinfo_t *vnew, *r;
    struct inline_step_s step;
    PyTypeObject *meta = Py_TYPE(tp);
    if (meta != &PyType_Type &&
        (!(meta->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
         Psyco_TemplateGuard(po, meta, &meta_new) <= 0))
        return NULL;
    if (Psyco_TemplateGuard(po, tp, &new_call) <= 0)
        return NULL;
    switch (class_attribute(po, tp, &tp->tp_new, new_name, &descr)) {
        case 1:
            break;
        case -1:
            return NULL;
        default:
            return class_call(po, tp, vtype, varg, vkw);
    }
    if (descr != NULL && Py_TYPE(descr) == &PyStaticMethod_Type)
        vnew = Psyco_META3(po, PyStaticMethod_Type.tp_descr_get,
                           CfCommonNewRefPyObject, "lll", descr, 0, tp);
    else if (descr != NULL && PyFunction_Check(descr)) {
        Py_INCREF(descr);
        vnew = vinfo_new(CompileTime_NewSk(sk_new((long)descr, SkFlagPyObj)));
    }
    else
        return class_call(po, tp, vtype, varg, vkw);
    if (vnew == NULL)
        return NULL;
    step.fn = new_step;
    step.no = 0;
    step.nsaved = 2;
    step.saved[0] = varg;
    step.saved[1] = fixed_value((long)tp);
    if (is_compiletime(vnew->source) &&
        PyFunction_Check((PyObject *)CompileTime_Get(vnew->source)->value))
        r = psyco_call_with_step(
            po, (PyObject *)CompileTime_Get(vnew->source)->value, vtype,
            &PsycoTuple_GET_ITEM(varg, 0), n, &step, inline_ok);
    else {
        /* _PyObject_Call_Prepend(__new__, tp, args, NULL) */
        vinfo_t *targs = PsycoTuple_New(n + 1, NULL);
        int i;
        vinfo_incref(vtype);
        PsycoTuple_GET_ITEM(targs, 0) = vtype;
        for (i = 0; i < n; i++) {
            vinfo_incref(PsycoTuple_GET_ITEM(varg, i));
            PsycoTuple_GET_ITEM(targs, i + 1) = PsycoTuple_GET_ITEM(varg, i);
        }
        r = PsycoObject_Call(po, vnew, targs, vkw);
        vinfo_decref(targs, po);
        if (r != NULL)
            r = new_step(po, r, 0, step.saved, false);
    }
    vinfo_decref(step.saved[1], po);
    vinfo_decref(vnew, po);
    return r;
}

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
       object.__init__, or with an __init__ function, inlined or not: one
       not inlined shares it (psyfunc.c:psyco_call_pyfunc). The
       slots are read through the log, so a replay takes the path the
       compile took; the template's guard then stands for them. */
    seen.new = tp->tp_new;
    seen.init = tp->tp_init;
    LE_LOG_READ(po, seen, 0);
    if (seen.new == slot_tp_new && slot_tp_new != NULL) {
        r = new_class_call(po, tp, vtype, varg, vkw, n, inline_ok);
        if (r != NULL || PycException_Occurred(po))
            return r;
    }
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
        if (m == NULL || PyFunction_Check(m))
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
        PyDict_SetItemString(d, "__new__", Py_True) < 0 ||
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

/* 'name' (one of the names above) as a C class's wrapper of its slot,
   which calls its C function as tp's method 'like' does */
static void
slot_wrapper_add(PyObject *name, PyTypeObject *tp, const char *like)
{
    PyObject *w = PyDict_GetItemString(le_type_dict(tp), like);
    slot_wrapper_t *e = &slot_wrappers[n_slot_wrappers];
    if (w == NULL || Py_TYPE(w) != &PyWrapperDescr_Type ||
        n_slot_wrappers == SLOT_WRAPPERS_MAX)
        return;
    e->name = name;
    e->wrapper = ((PyWrapperDescrObject *)w)->d_base->wrapper;
    e->flags = ((PyWrapperDescrObject *)w)->d_base->flags;
    n_slot_wrappers++;
}

INITIALIZATIONFN
void
psy_typeobject_init(void)
{
    PyTypeObject *t;
    size_t i;
    Psyco_DefineMeta(le_standin_stepped, pstandin_stepped);
    t = probe_slots();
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
    new_name = slot_name("__new__");
    slot_tp_new = t->tp_new;
    {
        PyObject *f =
            PyDict_GetItemString(le_type_dict(&PyBaseObject_Type), "__new__");
        if (f != NULL && PyCFunction_Check(f)) {
            tp_new_wrapper = PyCFunction_GET_FUNCTION(f);
            tp_new_wrapper_flags = PyCFunction_GET_FLAGS(f);
            if (tp_new_wrapper_flags == (METH_VARARGS | METH_KEYWORDS))
                Psyco_DefineMeta(tp_new_wrapper, ptp_new_wrapper);
            else if (tp_new_wrapper_flags & METH_FASTCALL)
                Psyco_DefineMeta(tp_new_wrapper, ptp_new_wrapper_fast);
        }
    }
    for (i = 0; i < 6; i++)
        object_cmp[i] = _PyType_Lookup(&PyBaseObject_Type, richcmp_name[i]);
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
    for (i = 0; i < N_NUMBER_SLOTS; i++) {
        number_slot_t *s = &number_slots[i];
        if (s->rop_name == NULL)
            slot_wrapper_add(s->op_name, &PyLong_Type, "__neg__");
        else {
            slot_wrapper_add(s->op_name, &PyLong_Type, "__add__");
            slot_wrapper_add(s->rop_name, &PyLong_Type, "__radd__");
        }
    }
    for (i = 0; i < N_INPLACE_SLOTS; i++)
        slot_wrapper_add(inplace_slots[i].op_name, &PySet_Type, "__ior__");
    for (i = 0; i < 6; i++)
        slot_wrapper_add(richcmp_name[i], &PyLong_Type, richcmp_names[i]);
    slot_wrapper_add(getitem_name, &PyTuple_Type, "__getitem__");
    slot_wrapper_add(setitem_name, &PyDict_Type, "__setitem__");
    slot_wrapper_add(delitem_name, &PyDict_Type, "__delitem__");
    slot_wrapper_add(call_name, &PyType_Type, "__call__");
    slot_wrapper_add(iter_name, &PyList_Type, "__iter__");
    slot_wrapper_add(next_name, &PyTupleIter_Type, "__next__");
    slot_wrapper_add(len_name, &PyList_Type, "__len__");
    slot_wrapper_add(bool_name, &PyLong_Type, "__bool__");
    slot_wrapper_add(contains_name, &PyTuple_Type, "__contains__");
    slot_wrapper_add(hash_name, &PyLong_Type, "__hash__");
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
