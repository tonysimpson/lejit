/*
 * Compact weakrefs (compact.h:LE_WEAKREF_CELL): weakref.ref(x) of a
 * compact x is a block, held as a compact instance of type weakref.ref, so
 * that x stays compact and dies as CPython's object would. Calling one
 * reads x's weak cell in place: x, counted, or None once it died. Its hash
 * and == are its target's, read through the cell where the target's class
 * keeps object's; anything else, C code included, makes it real
 * (compact.c:weakref_face), which makes x real with it while x lives.
 */
#include "pweakrefobject.h"
#include "pabstract.h"
#include "ptupleobject.h"
#include "../compact.h"
#include "../Python/pycompiler.h"
#include "../initialize.h"

#define BLOCK_word FMUT(DEF_ARRAY(long, 0))
#define BLOCK_SLOT(s) \
    ((long)offsetof(le_compact_t, slots) + (long)(s) * (long)sizeof(uintptr_t))

static le_layout_t *weakref_layout;

DEFINEFN vinfo_t *
PsycoWeakref_New(PsycoObject *po, vinfo_t *target, vinfo_t *callback)
{
    le_layout_t *l;
    vinfo_t *block;
    int r;
    if (weakref_layout == NULL)
        return VINFO_OK;
    if (is_virtualtime(target->source) && !PsycoInstance_IsCompact(target) &&
        !PsycoCompact_Ready(po, target))
        return NULL;
    if (!PsycoInstance_IsCompact(target))
        return VINFO_OK;
    r = PsycoCompact_Check(po, target, &l);
    if (r <= 0)
        return r < 0 ? NULL : VINFO_OK;
    if (!le_weakref_target_ok(l))
        return VINFO_OK;
    /* the callback is real: C code calls it */
    if (callback != NULL && !compute_vinfo(callback, po))
        return NULL;
    block = psyco_generic_call(
        po, le_weakref_new, CfReturnTypePtr | CfPyErrIfNull | CfNoPython,
        callback != NULL ? "vv" : "vl", target->array->items[iCOMPACT_BLOCK],
        callback != NULL ? (long)callback : 0L);
    if (block == NULL)
        return NULL;
    return PsycoCompact_New(po, block, weakref_layout);
}

/* r() of compact weakref r, checked: its cell's target, counted, or None */
static vinfo_t *
weakref_target(PsycoObject *po, vinfo_t *r)
{
    vinfo_t *cell, *target;
    condition_code_t cc;
    cell = psyco_get_field_offset(po, r->array->items[iCOMPACT_BLOCK],
                                  BLOCK_word, BLOCK_SLOT(LE_WEAKREF_CELL));
    if (cell == NULL)
        return NULL;
    /* the link is tagged */
    target = psyco_get_field_offset(
        po, cell, BLOCK_word, BLOCK_SLOT(LE_CELL_TARGET) - LE_COMPACT_TAG);
    vinfo_decref(cell, po);
    if (target == NULL)
        return NULL;
    cc = integer_non_null(po, target);
    if (cc == CC_ERROR) {
        vinfo_decref(target, po);
        return NULL;
    }
    if (runtime_condition_t(po, cc))
        return PsycoCompact_OfBlock(po, target);
    vinfo_decref(target, po);
    return psyco_vi_None();
}

static vinfo_t *
pweakref_call(PsycoObject *po, vinfo_t *r, vinfo_t *args, vinfo_t *kw)
{
    if (PsycoInstance_IsCompact(r) && psyco_knowntobe(kw, 0) &&
        PsycoTuple_Load(args) == 0) {
        le_layout_t *l;
        int c = PsycoCompact_Check(po, r, &l);
        if (c < 0)
            return NULL;
        if (c == 1 && l == weakref_layout)
            return weakref_target(po, r);
    }
#ifdef Py_TPFLAGS_HAVE_VECTORCALL
    /* CPython calls it through its vectorcall function */
    if (_PyWeakref_RefType.tp_flags & Py_TPFLAGS_HAVE_VECTORCALL)
        return psyco_residual_call(po, PyObject_Call, r, args, kw);
#endif
    return psyco_generic_call(po, _PyWeakref_RefType.tp_call,
                              CfCommonNewRefPyObject, "vvv", r, args, kw);
}

static vinfo_t *
pweakref_hash(PsycoObject *po, vinfo_t *r)
{
    if (PsycoInstance_IsCompact(r))
        return psyco_generic_call(po, le_weakref_hash,
                                  CfReturnTypeLong | CfPyErrIfMinus1, "v",
                                  r->array->items[iCOMPACT_BLOCK]);
    return psyco_generic_call(po, _PyWeakref_RefType.tp_hash,
                              CfReturnTypeLong | CfPyErrIfMinus1, "v", r);
}

static vinfo_t *
pweakref_richcompare(PsycoObject *po, vinfo_t *a, vinfo_t *b, int op)
{
    if ((op == Py_EQ || op == Py_NE) && PsycoInstance_IsCompact(a) &&
        PsycoInstance_IsCompact(b) &&
        Psyco_KnownType(a) == &_PyWeakref_RefType &&
        Psyco_KnownType(b) == &_PyWeakref_RefType)
        return psyco_generic_call(po, le_weakref_richcompare,
                                  CfCommonNewRefPyObject, "vvl",
                                  a->array->items[iCOMPACT_BLOCK],
                                  b->array->items[iCOMPACT_BLOCK], (long)op);
    return psyco_generic_call(po, _PyWeakref_RefType.tp_richcompare,
                              CfCommonCheckNotImplemented, "vvl", a, b,
                              (long)op);
}

INITIALIZATIONFN
void
psy_weakrefobject_init(void)
{
    weakref_layout = le_weakref_layout();
    if (weakref_layout == NULL) {
        PyErr_Clear();
        return;
    }
    Psyco_DefineCallMeta(&_PyWeakref_RefType, pweakref_call);
    Psyco_DefineMeta(_PyWeakref_RefType.tp_hash, pweakref_hash);
    Psyco_DefineMeta(_PyWeakref_RefType.tp_richcompare, pweakref_richcompare);
}
