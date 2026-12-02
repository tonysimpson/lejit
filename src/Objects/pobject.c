/*
 * The generic object protocol at compile time, plus the two primitives that
 * everything else uses to learn types: Psyco_NeedType (promote the type to a
 * constant; may raise the promotion pseudo-exception) and Psyco_VerifyType
 * (true / false / error-or-promotion). GenericGetAttr is specialised on the
 * type (see its comment); it is what reaches the tp_descr_get metas in
 * pdescrobject.c and pfuncobject.c. Its guards are shared per (type, name,
 * what the load does) and repaired at run time (load_guard). SetAttr
 * on a heap type is specialised behind the same kind of guard
 * (heap_setattr), shared and repaired too (store_guard); a class with a
 * metaclass, which CPython 3.7 never gives a version tag, is given one
 * first (enable_version_tag). The instance dict store is then
 * inline (inline_store), checked against a (class, name) cache that holds
 * no keys (store_cache); its failed checks call one C helper out of line
 * instead of respawning (cimpl_store_miss). An instance dict load is
 * inline the same way (instance_dict_get), on the same cache or, for a
 * name expected absent, the dict's own probe; nothing compiled holds a
 * class's shared keys, which CPython re-shares only when the class holds
 * the sole reference.
 * Other slots of a heap type are read through Psyco_HeapSlot, a guard
 * against the value first seen. A new instance of a plain class stays
 * virtual while no Python code runs (psyco_computed_instance), its loads
 * and stores answered at compile time behind the same guards.
 */
#include "pobject.h"
#include "../pycodegen.h"
#include "../codemanager.h"
#include "pboolobject.h"
#include "pdictobject.h"
#include "pfloatobject.h"
#include "pfuncobject.h"
#include "plistobject.h"
#include "ptupleobject.h"
#include "ptypeobject.h"
#include "punicodeobject.h"
#include "../segments.h"
#include "../initialize.h"
#include "../idslots.h"
#include "../compact.h"
#include "../realsites.h"

/* Before a run-time value's type is promoted: if it was forgotten and
   vi->type_hint holds it, a guard against it, which leaves the type known
   on the likely path. False on error. */
static bool
Psyco_TypeHintGuard(PsycoObject *po, vinfo_t *vi);

DEFINEFN
PyTypeObject *
Psyco_NeedType(PsycoObject *po, vinfo_t *vi)
{
    vinfo_t *vtp;
    c_promotion_t *promotion;
    if (is_compiletime(vi->source) && !Psyco_ConstantClassMutable(vi)) {
        /* optimization for the type of a known object */
        PyObject *o = (PyObject *)CompileTime_Get(vi->source)->value;
        return o->ob_type;
    }
    if (PsycoInstance_IsCompact(vi)) {
        PyTypeObject *tp;
        int r = PsycoInstance_CompactType(po, vi, &tp);
        if (r != 0)
            return r == 1 ? tp : NULL;
    }
    /* a constant whose class can be assigned has its type checked
       (Psyco_ConstantType); it has no hint */
    if (!Psyco_TypeHintGuard(po, vi))
        return NULL;
    vtp = psyco_get_const(po, vi, OB_type);
    if (vtp == NULL)
        return NULL;
    /* the callers need a type, so a site past its limit can't go generic:
       the frame goes on interpreted from here, or a fused generator
       expression stops being fused */
    if (psyco_can_go_interpreted(po))
        promotion = &psyco_interp_pyobj_promotion;
    else if (psyco_generator_mode(po) != 0 &&
             psyco_generator_mode(po) != GENEXPR_RESUMABLE)
        promotion = &psyco_fused_pyobj_promotion;
    else
        promotion = &psyco_nonfixed_pyobj_promotion;
    return (PyTypeObject *)psyco_pyobj_atcompiletime_by(po, vtp, promotion);
}

DEFINEFN
PyTypeObject *
Psyco_KnownType(vinfo_t *vi)
{
    vinfo_t *vtp;
    if (is_compiletime(vi->source) && !Psyco_ConstantClassMutable(vi)) {
        PyObject *o = (PyObject *)CompileTime_Get(vi->source)->value;
        return o->ob_type;
    }
    vtp = vinfo_getitem(vi, iOB_TYPE);
    if (vtp != NULL && is_compiletime(vtp->source))
        return (PyTypeObject *)CompileTime_Get(vtp->source)->value;
    else
        return NULL;
}

/* A promoted type is a known field of a run-time value
   (iOB_TYPE), kept while the value lives, but assigning __class__ changes
   it. So after an instruction that emitted a call that may run Python
   code (po->pr.class_unchecked), the known types that can change are
   forgotten, and their next use promotes again, as are the
   constants' checked types (Psyco_ConstantType). A decref that may
   dealloc counts as such a call (a __del__). Depends only on the
   compile-time state, so a replay forgets the same. Not seen: a finaliser
   run by a collection that a CfPure function's allocation starts.
   Item iOB_TYPE of a run-time value is its type, as
   dispatcher.c:compatible_unused_fact assumes; a promoted one is an object
   (SkFlagPyObj), and only builtin types are asserted without the flag.
   A run-time value's forgotten type stays as its type_hint; a
   constant needs none, its next use checks again. */
#if ALL_CHECKS
DEFINEVAR long psyco_stat_forgotten_types = 0;
#endif

static void
forget_mutable_type(PsycoObject *po, vinfo_t *v, bool runtime)
{
    /* a constant's known type is one Psyco_ConstantType checked; any
       other item of a constant is a constant read when compiling */
    if (((runtime && is_runtime(v->source)) || is_compiletime(v->source)) &&
        v->array->count > iOB_TYPE) {
        vinfo_t *vt = v->array->items[iOB_TYPE];
        PyObject *t;
        if (vt != NULL && is_compiletime(vt->source) &&
            (CompileTime_Get(vt->source)->refcount1_flags & SkFlagPyObj) &&
            (t = (PyObject *)CompileTime_Get(vt->source)->value) != NULL &&
            LE_TYPE_CHECK(t) && Psyco_ClassMutable((PyTypeObject *)t)) {
            if (is_runtime(v->source)) {
                source_known_t *sk = CompileTime_Get(vt->source);
                sk_incref(sk);
                if (v->type_hint != NULL)
                    sk_decref(v->type_hint);
                v->type_hint = sk;
            }
            psyco_forget_field(po, v, OB_type);
            LE_STAT(psyco_stat_forgotten_types++);
        }
    }
}

static void
forget_mutable_types(PsycoObject *po, vinfo_array_t *a, bool runtime)
{
    int i;
    for (i = a->count; i--;) {
        vinfo_t *v = a->items[i];
        if (v == NULL || v->array == NullArray)
            continue;
        forget_mutable_type(po, v, runtime);
        forget_mutable_types(po, v->array, runtime);
    }
}

/* A type forgotten by forget_mutable_types is usually still the
   object's type when it is next needed, so instead of a promotion, which
   ends the block, the code compares ob_type with it and goes on with the
   type known; the other branch is a respawn, which promotes as before.
   The hint is part of the state a replay starts from (it is kept in
   snapshots), so a replay emits the same guards; states are compared
   without it, since a block that guards or promotes is right for any
   type. The type is held by the owner from when the hint's
   source_known_t is made (sk_new), so its address can't be reused while
   code compares with it. */
static bool
Psyco_TypeHintGuard(PsycoObject *po, vinfo_t *vi)
{
    source_known_t *sk = vi->type_hint;
    vinfo_t *vtp;
    condition_code_t cc;
    if (sk == NULL || !is_runtime(vi->source) ||
        vinfo_getitem(vi, iOB_TYPE) != NULL)
        return true;
    vi->type_hint = NULL; /* the reference is now sk's */
    vtp = psyco_get_const(po, vi, OB_type);
    if (vtp == NULL) {
        sk_decref(sk);
        return false;
    }
    cc = integer_cmp_i(po, vtp, sk->value, Py_NE);
    if (cc == CC_ERROR) {
        sk_decref(sk);
        return false;
    }
    if (runtime_condition_f(po, cc)) {
        sk_decref(sk); /* the type changed: the caller promotes vtp */
        return true;
    }
    sk_mark_used(po, sk);
    vinfo_setitem(po, vi, iOB_TYPE, vinfo_new(CompileTime_NewSk(sk)));
    return true;
}

DEFINEFN
void
Psyco_ForgetClasses(PsycoObject *po)
{
    if (!po->pr.class_unchecked)
        return;
    po->pr.class_unchecked = 0;
    forget_mutable_types(po, &po->vlocals, true);
}

DEFINEFN
void
Psyco_ForgetConstantClasses(PsycoObject *po)
{
    forget_mutable_types(po, &po->vlocals, false);
}

DEFINEFN
void
Psyco_ForgetConstantClass(PsycoObject *po, vinfo_t *v)
{
    forget_mutable_type(po, v, false);
    forget_mutable_types(po, v->array, false);
}

/* A constant object (a global never rebound, a class attribute, a
   default argument, a promoted value) may have its __class__ assigned, so
   its type is known only behind a run-time check, a fact of the constant
   that is forgotten as a run-time value's type is (Psyco_ForgetClasses)
   and at the start of each block (Psyco_ForgetConstantClasses). Only
   classes that object_set_class can change are checked.
   The checks form a chain: the k-th compares ob_type with the k-th type
   recorded for the object, and its failure branch, compiled when it first
   fails, is the (k+1)-th check. A type is recorded when a chain first
   reaches past the last one, as the object's type then, which differs
   from all before it (they failed in that same run), so a chain is at
   most as long as the classes the object has had. Records never change,
   so a respawn's replay emits the same checks. Records are kept by
   address (psyco_record) and hold their types; the object itself is held
   by the code that uses it as a constant. */
DEFINEFN
int
Psyco_ConstantType(PsycoObject *po, vinfo_t *vi, PyTypeObject **tp)
{
    static le_addrmap_t records; /* object address -> list of types */
    PyObject *o = (PyObject *)CompileTime_Get(vi->source)->value;
    PyObject **slot = psyco_record(&records, o), *types;
    Py_ssize_t k;
    if (*slot == NULL && (*slot = PyList_New(0)) == NULL)
        OUT_OF_MEMORY();
    types = *slot;
    for (k = 0;; k++) {
        vinfo_t *vnow, *vexp;
        condition_code_t cc;
        if (k == PyList_GET_SIZE(types) &&
            PyList_Append(types, (PyObject *)Py_TYPE(o)) < 0)
            OUT_OF_MEMORY();
        *tp = (PyTypeObject *)PyList_GET_ITEM(types, k);
        vnow = psyco_get_field(po, vi, FMUT(OB_type));
        if (vnow == NULL)
            return -1;
        vexp = vinfo_new(CompileTime_New((long)*tp));
        cc = integer_cmp(po, vnow, vexp, Py_NE);
        vinfo_decref(vexp, po);
        vinfo_decref(vnow, po);
        if (cc == CC_ERROR)
            return -1;
        if (!runtime_condition_f(po, cc))
            return 1;
    }
}

/* The value recorded for a slot never changes while code relies on it
   (psyco_record), so a respawn's replay (dispatcher.h) decides as the
   original compile did whatever the slot is then; a changed slot only
   fails the guard, for good. The types are held by the code that promoted
   them, so a slot's address is never reused under a record. */
typedef struct {
    void *p;
} slot_word_t;
#define SLOT_value FMUT(DEF_FIELD(slot_word_t, p, NO_PREV_FIELD))

/* 'hold': the value is an object (Py_None for NULL in the record), held
   by the record, so that a new object at the same address can't pass the
   guard */
static int
heap_word(PsycoObject *po, void *slot, void **value, bool hold)
{
    /* slot address -> value first seen */
    static le_addrmap_t words, objects;
    PyObject **rec = psyco_record(hold ? &objects : &words, slot);
    vinfo_t *vslot, *vnow, *vexp;
    condition_code_t cc;
    if (*rec == NULL) {
        if (!hold)
            *rec = PyLong_FromVoidPtr(*(void **)slot);
        else {
            *rec = *(PyObject **)slot != NULL ? *(PyObject **)slot : Py_None;
            Py_INCREF(*rec);
        }
        if (*rec == NULL)
            OUT_OF_MEMORY();
    }
    if (!hold)
        *value = PyLong_AsVoidPtr(*rec);
    else
        *value = *rec == Py_None ? NULL : *rec;

    vslot = vinfo_new(CompileTime_New((long)slot));
    vnow = psyco_get_field(po, vslot, SLOT_value);
    vinfo_decref(vslot, po);
    if (vnow == NULL)
        return -1;
    vexp = vinfo_new(CompileTime_New((long)*value));
    cc = integer_cmp(po, vnow, vexp, Py_NE);
    vinfo_decref(vexp, po);
    vinfo_decref(vnow, po);
    if (cc == CC_ERROR)
        return -1;
    return !runtime_condition_f(po, cc);
}

DEFINEFN
int
Psyco_HeapSlot(PsycoObject *po, void *slot, void **value)
{
    return heap_word(po, slot, value, false);
}

DEFINEFN
int
Psyco_TypeIsSubtype(PsycoObject *po, PyTypeObject *a, PyTypeObject *b,
                    bool *result)
{
    PyObject *mro;
    Py_ssize_t i;
    int r;
    if (!Psyco_SlotsMutable(a)) {
        *result = PyType_IsSubtype(a, b);
        return 1;
    }
    r = heap_word(po, &a->tp_mro, (void **)&mro, true);
    if (r <= 0)
        return r;
    *result = false;
    if (mro == NULL) /* not ready: PyType_IsSubtype's base chain */
        *result = PyType_IsSubtype(a, b);
    else
        for (i = 0; i < PyTuple_GET_SIZE(mro); i++)
            if (PyTuple_GET_ITEM(mro, i) == (PyObject *)b)
                *result = true;
    return 1;
}

DEFINEFN
vinfo_t *
PsycoObject_IsTrue(PsycoObject *po, vinfo_t *vi)
{
    PyTypeObject *tp;
    tp = (PyTypeObject *)Psyco_NeedType(po, vi);
    if (tp == NULL)
        return NULL;
    /* XXX tony: Need some way to check Py_True/Py_False quickly */
    /* XXX tony: Should make sure result is 0 or 1 like cPython */
    if (tp == Py_None->ob_type)
        return psyco_vi_Zero();
    else if (Psyco_SlotsMutable(tp) &&
             (tp->tp_as_number == NULL || tp->tp_as_mapping == NULL ||
              tp->tp_as_sequence == NULL))
        /* a static type PyType_Ready hasn't flagged immutable yet, which
           may lack a table and gain one from its base when it is */
        return psyco_generic_call(po, PyObject_IsTrue, CfCommonInquiry, "v",
                                  vi);
    else if (Psyco_SlotsMutable(tp)) {
        /* PyObject_IsTrue's order, each slot behind its own guard: a class
           with none of them is true only while it still has none (a heap
           type has all three tables) */
        void *slots[3];
        int i;
        slots[0] = &tp->tp_as_number->nb_bool;
        slots[1] = &tp->tp_as_mapping->mp_length;
        slots[2] = &tp->tp_as_sequence->sq_length;
        for (i = 0; i < 3; i++) {
            void *f;
            switch (Psyco_HeapSlot(po, slots[i], &f)) {
                case 1:
                    break;
                case 0:
                    return psyco_generic_call(po, PyObject_IsTrue,
                                              CfCommonInquiry, "v", vi);
                default:
                    return NULL;
            }
            if (f != NULL)
                return Psyco_META1(
                    po, f, i == 0 ? CfCommonInquiry : CfCommonPySSizeTResult,
                    "v", vi);
        }
        return psyco_vi_One();
    }
    else if (tp->tp_as_number != NULL && tp->tp_as_number->nb_bool != NULL)
        return Psyco_META1(po, tp->tp_as_number->nb_bool, CfCommonInquiry, "v",
                           vi);
    else if (tp->tp_as_mapping != NULL && tp->tp_as_mapping->mp_length != NULL)
        return Psyco_META1(po, tp->tp_as_mapping->mp_length,
                           CfCommonPySSizeTResult, "v", vi);
    else if (tp->tp_as_sequence != NULL &&
             tp->tp_as_sequence->sq_length != NULL)
        return Psyco_META1(po, tp->tp_as_sequence->sq_length,
                           CfCommonPySSizeTResult, "v", vi);
    else
        return psyco_vi_One();
}

static vinfo_t *
generic_getattr(PsycoObject *po, vinfo_t *obj, vinfo_t *vname, void *generic);
static vinfo_t *
class_getattr(PsycoObject *po, vinfo_t *vcls, vinfo_t *vname);
static bool
method_load_by_cpython(PsycoObject *po, PyTypeObject *tp, vinfo_t *vname);
static vinfo_t *
mega_getattr(PsycoObject *po, vinfo_t *obj, vinfo_t *vname);
static int
cimpl_mega_method(PyObject *obj, PyObject *name, PyObject *out[]);

/* The type of 'obj' as a constant, promoted for at most MEGAMORPHIC_MAX
   types at a site: 1 (*tp set), 0 (megamorphic: stay generic), or -1. A
   heap type made a constant stays alive with the code, so the bound also
   limits how many classes a site keeps. */
DEFINEFN int
Psyco_NeedTypeMega(PsycoObject *po, vinfo_t *obj, PyTypeObject **tp)
{
    vinfo_t *vtp;
    if (is_compiletime(obj->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(obj->source)->value;
        /* a module stays a module (object_set_class), and what is called for
           one is right whatever its class becomes: no check */
        if (PyModule_Check(o))
            return 0;
        if (!Psyco_ConstantClassMutable(obj)) {
            *tp = Py_TYPE(o);
            return 1;
        }
    }
    if (PsycoInstance_IsCompact(obj)) {
        int r = PsycoInstance_CompactType(po, obj, tp);
        if (r != 0)
            return r;
    }
    if (!Psyco_TypeHintGuard(po, obj))
        return -1;
    vtp = psyco_get_const(po, obj, OB_type);
    if (vtp == NULL)
        return -1;
    return psyco_pyobj_atcompiletime_mega(po, vtp, (PyObject **)tp);
}

DEFINEFN int
Psyco_NeedStaticType(PsycoObject *po, vinfo_t *obj, PyTypeObject **tp)
{
    vinfo_t *vtp;
    int r;
    if (is_compiletime(obj->source) && !Psyco_ConstantClassMutable(obj)) {
        *tp = Py_TYPE((PyObject *)CompileTime_Get(obj->source)->value);
        return 1;
    }
    vtp = psyco_get_const(po, obj, OB_type);
    if (vtp == NULL)
        return -1;
    r = psyco_atcompiletime_static_type(po, vtp, (PyObject **)tp);
    /* not a static type: the load is flagged megamorphic, which would keep
       the object's attributes from promoting its type; forgotten, their
       next use loads it again */
    if (r == 0 && is_runtime(obj->source))
        psyco_forget_field(po, obj, OB_type);
    return r;
}

/* exported by every CPython; internal, so undeclared here, from 3.13 */
PyAPI_FUNC(int)
    _PyObject_GetMethod(PyObject *obj, PyObject *name, PyObject **method);

/* ceval's method load: out[0] the function (1) or the attribute (0) */
static int
cimpl_get_method(PyObject *obj, PyObject *name, PyObject *out[])
{
    PyObject *meth = NULL;
    int found = _PyObject_GetMethod(obj, name, &meth);
    if (meth == NULL)
        return -1;
    out[0] = meth;
    return found != 0;
}

/* For a type LeJIT knows, the attribute, which a call of a virtual bound
   method unpacks; for one it doesn't, the load CPython does at run time,
   which makes no bound method for a function found on the type */
DEFINEFN
int
PsycoObject_GetMethod(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name,
                      vinfo_t **meth)
{
    PyTypeObject *tp;
    vinfo_array_t *out;
    vinfo_t *found;
    int r;
    /* a module: _PyObject_GetMethod's load is PyObject_GetAttr, as for
       any type whose tp_getattro isn't the generic one */
    if (is_compiletime(o->source) &&
        PyModule_Check((PyObject *)CompileTime_Get(o->source)->value) &&
        Py_TYPE((PyObject *)CompileTime_Get(o->source)->value)->tp_getattro !=
            PyObject_GenericGetAttr) {
        tp = Py_TYPE((PyObject *)CompileTime_Get(o->source)->value);
        r = 1;
    }
    else
        r = Psyco_NeedTypeMega(po, o, &tp);
    if (r < 0)
        return -1;
    if (r > 0 && !method_load_by_cpython(po, tp, attr_name)) {
        *meth = PsycoObject_GetAttr(po, o, attr_name);
        return *meth == NULL ? -1 : 0;
    }
    out = array_new(1);
    found = psyco_generic_call(
        po,
        is_compiletime(attr_name->source) &&
                PyUnicode_CheckExact(
                    (PyObject *)CompileTime_Get(attr_name->source)->value)
            ? (void *)cimpl_mega_method
            : (void *)cimpl_get_method,
        CfCommonIntBoolOrError, "vvA", o, attr_name, out);
    if (found == NULL) {
        array_release(out);
        return -1;
    }
    *meth = out->items[0];
    array_release(out);
    r = runtime_NON_NULL_t(po, found); /* consumes found */
    if (r < 0)
        vinfo_decref(*meth, po);
    return r;
}

/* A module's attribute, as _Py_module_getattro finds it: in the module's
   dict, where ModuleType (static, so looked up now) has no attribute of
   that name. Its class can be assigned a subclass of ModuleType, so it is
   checked at run time (Psyco_ConstantType, through OB_type), and any
   other class is CPython's load. NULL with no exception: the caller's
   run-time load. */
static vinfo_t *
module_getattr(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name)
{
    PyObject *m = (PyObject *)CompileTime_Get(o->source)->value;
    PyObject *name = (PyObject *)CompileTime_Get(attr_name->source)->value;
    vinfo_t *vtp, *v;
    if (_PyType_Lookup(&PyModule_Type, name) != NULL)
        return NULL;
    vtp = psyco_get_const(po, o, OB_type);
    if (vtp == NULL)
        return NULL;
    if (!is_compiletime(vtp->source) ||
        CompileTime_Get(vtp->source)->value != (long)&PyModule_Type)
        return NULL;
    if (!psyco_module_attr_cached(po, m, name, &v))
        return NULL;
    return v;
}

DEFINEFN
vinfo_t *
PsycoObject_GetAttr(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name)
{
    PyTypeObject *tp;
    int r;
    if (!is_compiletime(attr_name->source) ||
        !PyUnicode_CheckExact(
            (PyObject *)CompileTime_Get(attr_name->source)->value))
        goto generic;
    /* any module: a replay may see it with another class */
    if (is_compiletime(o->source) &&
        PyModule_Check((PyObject *)CompileTime_Get(o->source)->value)) {
        vinfo_t *v = module_getattr(po, o, attr_name);
        if (v != NULL || PycException_Occurred(po))
            return v;
        goto generic;
    }
    r = Psyco_NeedTypeMega(po, o, &tp);
    if (r < 0)
        return NULL;
    if (r == 0)
        return mega_getattr(po, o, attr_name);
    /* a heap type's tp_getattro can change (a new __getattr__), and a respawn
       replays this with the type as it is then: so don't test it here, before
       generic_getattr's guard, but after it */
    if (r > 0 && ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
                  tp->tp_getattro == PyObject_GenericGetAttr))
        return generic_getattr(po, o, attr_name, PyObject_GetAttr);
    if (r > 0 && tp == &PyType_Type && is_compiletime(o->source) &&
        (((PyTypeObject *)CompileTime_Get(o->source)->value)->tp_flags &
         Py_TPFLAGS_HEAPTYPE))
        return class_getattr(po, o, attr_name);
generic:
    return psyco_generic_call(po, PyObject_GetAttr, CfCommonNewRefPyObject,
                              "vv", o, attr_name);
}

/* PyObject_GenericGetAttr specialised on the type. The steps are
   those of 3.7's _PyObject_GenericGetAttrWithDict: the type's attribute
   (descr) is looked up now, and is only valid while the type is unchanged,
   which a run-time check of its version tag guards (every change to a type
   or a base, including a new __getattr__, invalidates the tag
   (version_tag_valid); a new tag is assigned at the next lookup).
   What the load does once the guard passes is load_kind's result, and the
   guard is shared by every site of (type, name, kind) (load_guard). A
   failed guard calls load_type_changed, which re-arms the guard of the
   kind the type now gives, then the generic load. Then, at run time: a data
   descriptor's __get__; else the instance __dict__; else a descriptor's
   __get__ (a function gives a virtual bound method, so a method call
   becomes a direct call); else the attribute itself.

   Respawns (dispatcher.h) replay compilation with the type as it is then,
   so, as for load_cached:
   - nothing before the guard depends on the type's mutable state (the
     expected tag is read from the guard record, which only the guard's
     address depends on);
   - the kind is read through the log (LE_LOG_READ), so a replay compiles
     the kind the compile did, which the type may no longer give: a replay
     must not set the shared guard, and uses a guard of its own.
   - A descriptor whose type is a heap type could gain or lose
     __get__/__set__ without the guard seeing it: the compiled code checks
     for __set__, and its __get__ is CPython's (load_kind).
   - The C descriptor metas don't check the instance's type, as
     descr_check does, so they are used only when it is a subtype of the
     descriptor's d_type.
   - The compiled code holds a reference to descr (never released), so a
     bound method made from it stays valid if the class changes later.
   Known gap: an instance __dict__ key with a Python __eq__ that changes the
   class during the lookup. */
typedef struct {
    unsigned long
        flags; /* tp_flags as compiled; 0 (never valid) if unusable */
    unsigned long tag;
} attr_guard_t;

/* The guard is inline (x64/ipyencoding.c:psyco_type_guard): the type
   changed if tp_flags (which may include Py_TPFLAGS_VALID_VERSION_TAG) or
   tp_version_tag differ from the guard's. All four are run-time loads, so
   a replay with an unset guard emits the same conditions. */

/* Whether tp's version tag stands for its current state. CPython marks a
   change either by clearing Py_TPFLAGS_VALID_VERSION_TAG, which keeps the
   old tag, or, where it never sets that flag, by setting the tag to 0. */
static bool
version_tag_valid(PyTypeObject *tp)
{
#if LE_HAS_VALID_VERSION_TAG_FLAG
    return PyType_HasFeature(tp, Py_TPFLAGS_VALID_VERSION_TAG);
#else
    return tp->tp_version_tag != 0;
#endif
}

/* the type differs from the guard's: a condition code */
static condition_code_t
type_changed(PsycoObject *po, PyTypeObject *tp, attr_guard_t *guard)
{
    return psyco_type_guard(po, tp, &guard->flags, &guard->tag);
}

/* borrowed, or NULL with no exception set (PyDict_GetItem) */
static PyObject *
cimpl_instance_dict_get(PyObject *obj, PyObject *name)
{
    PyObject **dictptr = _PyObject_GetDictPtr(obj);
    if (dictptr == NULL || *dictptr == NULL)
        return NULL;
    return PyDict_GetItem(*dictptr, name);
}

/* the instance dict's entry for 'name', whose hash is known: borrowed, or
   NULL. Like PyDict_GetItem, errors from a key's __eq__ are dropped; the
   compiled code has no exception pending here, so nothing is saved. */
static PyObject *
cimpl_dict_get_known(PyObject *dict, PyObject *name, Py_hash_t hash)
{
    PyObject *v = _PyDict_GetItem_KnownHash(dict, name, hash);
    if (v == NULL && PyErr_Occurred())
        PyErr_Clear();
    return v;
}

/* A class whose instances keep their attributes in values with no dict,
   indexed as the class keys hold the names. Those keys are made with the
   class and never replaced, and only grow, so a name's index in them
   never changes. */
static bool
has_managed_values(PyTypeObject *tp)
{
#if LE_HAS_INLINE_VALUES
    return (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) &&
           ((PyHeapTypeObject *)tp)->ht_cached_keys != NULL;
#elif LE_HAS_MANAGED_VALUES_POINTER || LE_HAS_TAGGED_DICT_OR_VALUES
    return (tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) &&
           ((PyHeapTypeObject *)tp)->ht_cached_keys != NULL;
#else
    return false;
#endif
}

static le_dictkeys_t *
class_keys(PyTypeObject *tp)
{
    return (le_dictkeys_t *)((PyHeapTypeObject *)tp)->ht_cached_keys;
}

/* the index of the exact str 'name' in class keys, as
   _PyDictKeys_StringLookup finds it, or -1 */
static Py_ssize_t
class_keys_index(le_dictkeys_t *keys, PyObject *name)
{
    Py_hash_t hash = PyObject_Hash(name);
    Py_ssize_t i;
    for (i = 0; i < keys->dk_nentries; i++) {
        PyObject *key = *le_dict_key_slot(keys, i);
        if (key == name ||
            (le_dict_hash(keys, i) == hash && le_unicode_eq(key, name)))
            return i;
    }
    return -1;
}

#if LE_MANAGED_VALUES
#if LE_HAS_INLINE_VALUES
/* where such an instance's values are */
static long
values_offset(PyTypeObject *tp)
{
    return tp->tp_basicsize;
}

/* its values, or NULL where they are no longer its attributes */
static PyObject **
instance_values(PyObject *obj)
{
    char *values = (char *)obj + values_offset(Py_TYPE(obj));
    return values[LE_VALUES_VALID] ? (PyObject **)(values + LE_VALUES_ARRAY)
                                   : NULL;
}
#elif LE_HAS_TAGGED_DICT_OR_VALUES
/* where such an instance's values pointer, less one, or its dict is */
static long
values_offset(PyTypeObject *tp)
{
    return LE_MANAGED_DICT_OFFSET;
}

static PyObject **
instance_values(PyObject *obj)
{
    char *w = *(char **)((char *)obj + LE_MANAGED_DICT_OFFSET);
    return ((uintptr_t)w & 1) ? (PyObject **)(w + 1) : NULL;
}
#else
/* where such an instance's values pointer is (NULL once its dict is made) */
static long
values_offset(PyTypeObject *tp)
{
    return -4 * (long)sizeof(PyObject *);
}

static PyObject **
instance_values(PyObject *obj)
{
    return *(PyObject ***)((char *)obj + values_offset(Py_TYPE(obj)));
}
#endif

#endif

#define INSTANCE_dict FMUT(DEF_ARRAY(PyObject *, 0))
#define DICT_ma_values FMUT(DEF_FIELD(PyDictObject, ma_values, NO_PREV_FIELD))

static store_cache_t *
store_cache(PyTypeObject *tp, PyObject *name);
static code_t *load_miss_glue;
#if LE_MANAGED_VALUES
static code_t *managed_load_miss_glue;
#endif

/* Whether to emit the inline path for 'tp', in a way that a replay repeats
   (see psyco_block_serial). CPython never gives a class shared keys again
   once it drops them. So: yes while it has them; no if LeJIT never saw it with
   them; otherwise yes only in blocks older than the moment LeJIT first saw
   them gone, which includes every block compiled while it had them. What
   LeJIT saw is a record (psyco_record), held by the code that relied on it:
   a new class at a dead one's address starts unseen. */
static bool
keys_inline(PsycoObject *po, PyTypeObject *tp)
{
    /* type -> None while it has shared keys, then the first block serial
       after LeJIT saw them gone */
    static le_addrmap_t seen;
    PyObject **slot = psyco_record(&seen, tp), *d = *slot;
    if (((PyHeapTypeObject *)tp)->ht_cached_keys != NULL) {
        if (d != Py_None) {
            Py_INCREF(Py_None);
            Py_XSETREF(*slot, Py_None);
        }
        return true;
    }
    if (d == NULL)
        return false;
    if (d == Py_None) {
        d = PyLong_FromUnsignedLong(psyco_next_serial);
        if (d == NULL)
            OUT_OF_MEMORY();
        Py_SETREF(*slot, d);
    }
    return psyco_block_serial(po) < PyLong_AsUnsignedLong(d);
}

/* The instance's __dict__ entry for 'name': a borrowed pointer or NULL.
   For a heap type whose instances share keys (PEP 412) this is inline
   (x64/ipyencoding.c:psyco_inline_load), checked against what the dict
   holds when it runs and never against keys seen at compile time, so the
   code holds no keys: a reference would be one more than CPython's
   _PyObjectDict_SetItem expects when it re-shares a class's grown keys.
   'absent' (a class attribute of that name exists, so the instance
   rarely has one) proves the name absent by the dict's own probe; else
   the name is read at the (class, name) cache's index, which the miss
   path points at the keys it finds (cimpl_load_miss). A name that isn't
   an exact str, whose hash and equality may be Python code, isn't inline.
   Otherwise a lookup
   with the name's hash computed now (cimpl_dict_get_known); no dict at
   all is "not found". */
static vinfo_t *
instance_dict_get(PsycoObject *po, vinfo_t *obj, PyTypeObject *tp,
                  PyObject *name, bool absent)
{
    vinfo_t *vd, *v;
    condition_code_t cc;
#if LE_MANAGED_VALUES
    if (has_managed_values(tp)) {
        inline_load_t s;
        if (!compute_vinfo(obj, po))
            return NULL;
        s.obj = obj;
        s.dictoffset = values_offset(tp);
        s.keys = class_keys(tp);
        s.cache = store_cache(tp, name);
        s.hash = PyObject_Hash(name);
        s.absent = absent;
        s.miss_glue = managed_load_miss_glue;
        return psyco_inline_load(po, &s);
    }
#endif
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || tp->tp_dictoffset <= 0)
        goto helper;
    if (PyUnicode_CheckExact(name) && keys_inline(po, tp)) {
        inline_load_t s;
        if (!compute_vinfo(obj, po))
            return NULL;
        s.obj = obj;
        s.dictoffset = tp->tp_dictoffset;
        s.keys = NULL;
        s.cache = store_cache(tp, name);
        s.hash = PyObject_Hash(name);
        s.absent = absent;
        s.miss_glue = load_miss_glue;
        return psyco_inline_load(po, &s);
    }
    vd = psyco_get_field_offset(po, obj, INSTANCE_dict, tp->tp_dictoffset);
    if (vd == NULL)
        return NULL;
    cc = integer_non_null(po, vd);
    if (cc == CC_ERROR || !runtime_condition_t(po, cc)) {
        vinfo_decref(vd, po);
        if (cc == CC_ERROR)
            return NULL;
        return psyco_vi_Zero(); /* no dict yet: not found */
    }
    v = psyco_generic_call(po, cimpl_dict_get_known,
                           CfReturnTypePtr | CfNoPython, "vll", vd, (long)name,
                           (long)PyObject_Hash(name));
    vinfo_decref(vd, po);
    return v;

helper:
    return psyco_generic_call(po, cimpl_instance_dict_get,
                              CfReturnTypePtr | CfNoPython, "vl", obj,
                              (long)name);
}

/* A virtual instance: a new instance of a plain class
   (PsycoInstance_TemplateOk) made by a class call, kept virtual while it
   stays in compiled code. Its parts:
   - [iOB_TYPE] the class;
   - [iINST_ADDRESS] the address it will have once real, once id() has
     asked for it (PsycoInstance_Address), else the fixed 0;
   - [iINST_KEYS] the class keys' count of names, or NULL
     (class_keys_have);
   - [iINST_KEYS_AT] the class keys as the type holds them where the code
     runs, or NULL (class_keys_have, where the type may replace them);
   - [iINST_ORDER] the order its attributes were first set in, which is
     the order CPython's instance dict keeps: 0 for slot order, else the
     slots packed (instance_order);
   - then one field per slot of the class's layout (layout_slot): the
     fixed 0 while the attribute is known not set, a run-time value that
     may be NULL (RunTime_MaybeNull) where it is set on some paths only
     (PsycoInstance_Widen), else its value, anything the compiler holds,
     a virtual object too.
   Made real (compute_instance) as CPython made it: the allocation, then
   each value stored into the instance's own storage. No Python code runs
   while one is virtual: every call that may run Python makes them compact
   (PsycoInstance_MakeCompact) or real (PsycoInstance_MakeReal) first, so
   no frame read, collector, tracer or
   class change sees one. No map can give one (no direct_compute_fn): a
   frame read and a resume in ceval make it real, a return compact. */
static source_virtual_t psyco_computed_instance;
#define iINST_ADDRESS (iOB_TYPE + 1)
#define iINST_KEYS (iOB_TYPE + 2)
#define iINST_KEYS_AT (iOB_TYPE + 3)
#define iINST_ORDER (iOB_TYPE + 4)
#define iINST_SLOTS (iOB_TYPE + 5)
#define INST_SLOTS_MAX 16 /* the order packs a slot in 4 bits */
#define INST_SLOT(v, s) ((v)->array->items[iINST_SLOTS + (s)])
#define NW_INSTANCES 4

/* A compact instance (compact.h) as compiled code holds it: a virtual
   value whose parts are
   - [iOB_TYPE] the class, known, or run-time for one read from another
     compact instance's slot (a promotion makes it known);
   - [iCOMPACT_BLOCK] the block, run-time;
   - [iCOMPACT_LAYOUT] the layout its head had when last checked, known,
     or run-time for one read from a slot or past a call, until a slot
     access promotes it (compact_check);
   - [iCOMPACT_MINE] known 1 where this frame made the block, which then
     no other frame holds across a call (PsycoInstance_Hold); absent
     where it was given or read from a slot.
   Its slots are read and written in place, behind one compare of the
   block's head with the layout expected, which fails where C code made
   the block real or a store through another value gave it another
   layout (compact_load, compact_store). A slot of a raw kind is read as
   a virtual int, float or constant (compact.h: LE_SLOT_...). Made real by
   compute_compact, with every compact instance it reaches
   (compact.c:le_compact_real), when given to C code. A compiled call that
   isn't inlined gives the callee the block, which it is compiled for; across
   it, and across any other call that may run Python, the caller holds it
   (PsycoInstance_MakeCompact, compact.h:le_compact_holds): a frame read
   meanwhile makes it real from the caller's map (direct_compute_compact). A
   compiled callee returns it as it is (x64/iencoding.c:psyco_vret_prepare). So
   only compiled code ever holds a block. A compact list is held the same
   way (pobject.h:PsycoCompact_Become), with the type list. */
DEFINEVAR source_virtual_t psyco_compact_instance;
static bool
instance_compact(PsycoObject *po, vinfo_t *v);
static bool
tuple_compact(PsycoObject *po, vinfo_t *v);
/* what compact_load and compact_store give besides a value */
#define COMPACT_UNSET ((vinfo_t *)1) /* not set: the class's attribute */
#define COMPACT_REAL ((vinfo_t *)2)  /* made real: the real object's path */
static vinfo_t *
compact_load(PsycoObject *po, vinfo_t *obj, int s);
static vinfo_t *
slot_read(PsycoObject *po, vinfo_t *block, le_layout_t *l, int s);
static int
compact_store(PsycoObject *po, vinfo_t *obj, PyObject *name, int s,
              vinfo_t *v);
static int
compact_layout(PsycoObject *po, vinfo_t *obj, le_layout_t **pl);
static bool
boxes_without_gc(vinfo_t *v);

DEFINEFN
bool
PsycoInstance_IsVirtual(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_instance);
}

static int
instance_nslots(vinfo_t *v)
{
    return v->array->count - iINST_SLOTS;
}

static PyTypeObject *
instance_type(vinfo_t *v)
{
    return (PyTypeObject *)CompileTime_Get(v->array->items[iOB_TYPE]->source)
        ->value;
}

static int
layout_find(PyTypeObject *tp, PyObject *name);
static int
instance_present(PsycoObject *po, vinfo_t *o, int s);

/* whether slot s of virtual instance v is known not to be set */
static bool
instance_unset(vinfo_t *v, int s)
{
    vinfo_t *f = s < instance_nslots(v) ? INST_SLOT(v, s) : NULL;
    return f == NULL || (is_compiletime(f->source) &&
                         CompileTime_Get(f->source)->value == 0);
}

/* The slots set (or maybe set) in virtual instance v, in the order first
   set, into 'slots': their number */
static int
instance_order(vinfo_t *v, int *slots)
{
    unsigned long packed =
        CompileTime_Get(v->array->items[iINST_ORDER]->source)->value;
    int s, n = 0, nslots = instance_nslots(v);
    for (s = 0; s < nslots; s++)
        if (!instance_unset(v, s)) {
            slots[n] = packed ? (int)((packed >> (4 * n)) & 15) : s;
            n++;
        }
    return n;
}

static void
instance_set_order(PsycoObject *po, vinfo_t *v, const int *slots, int n)
{
    unsigned long packed = 0;
    int i;
    bool ascending = true;
    for (i = 0; i < n; i++) {
        packed |= (unsigned long)slots[i] << (4 * i);
        if (i > 0 && slots[i] < slots[i - 1])
            ascending = false;
    }
    vinfo_setitem(po, v, iINST_ORDER,
                  vinfo_new(CompileTime_NewSk(
                      sk_new(ascending ? 0 : (long)packed, SkFlagFixed))));
}

/* descriptor types whose __get__ is C code that runs no Python code */
static bool
c_descriptor(PyTypeObject *dtp)
{
    return dtp == &PyMemberDescr_Type || dtp == &PyMethodDescr_Type ||
           dtp == &PyGetSetDescr_Type || dtp == &PyClassMethodDescr_Type;
}
static bool
safe_descriptor(PyTypeObject *dtp)
{
    return c_descriptor(dtp) || dtp == &PyFunction_Type ||
           dtp == &PyStaticMethod_Type || dtp == &PyClassMethod_Type ||
           dtp->tp_descr_get == NULL;
}

/* What a load compiled after a passed guard does, as a function of the
   type: LOAD_GENERIC (the generic call), NULL (no class attribute: the
   instance dict only) or the descriptor or class attribute it specialises
   on, a property among them (its getter is called as Python code is). A
   class attribute whose type is a heap type may gain or lose __set__
   without the guard seeing it, so the compiled code reads its type's
   tp_descr_set (heap_descr_slot): if set, the generic call; else the
   instance dict first, as CPython's lookup is (util.propertycache,
   functools.cached_property), then the generic call. Assigns the version
   tag. */
#define LOAD_GENERIC ((PyObject *)1)
static PyObject *
load_kind(PyTypeObject *tp, PyObject *name)
{
    PyObject *descr;
    PyTypeObject *dtp;
    if (tp->tp_getattro != PyObject_GenericGetAttr || le_type_dict(tp) == NULL)
        return LOAD_GENERIC;
    descr = _PyType_Lookup(tp, name); /* borrowed */
    if (descr == NULL)
        return NULL;
    dtp = Py_TYPE(descr);
    if (dtp == &PyProperty_Type)
        return descr;
    if (dtp->tp_flags & Py_TPFLAGS_HEAPTYPE)
        return descr;
    if (!safe_descriptor(dtp))
        return LOAD_GENERIC;
    if (c_descriptor(dtp) && !PyType_IsSubtype(tp, PyDescr_TYPE(descr)))
        return LOAD_GENERIC;
    return descr;
}

/* CPython 3.7 never gives a version tag to a class whose metaclass isn't
   type: type_mro_modified compares two bound methods of type.mro, which are
   never the same object, so it always clears Py_TPFLAGS_HAVE_VERSION_TAG
   (3.12 keeps it). A guard on such a class (an ABC, an Enum, Fraction)
   never passes. Set the flag where type_mro_modified means to keep it:
   the metaclass doesn't override mro, and every other class in the MRO
   and the bases is a heap type that has it (set first) and a supertype.
   Static types are left alone: an extension may change one's dict without
   PyType_Modified. CPython clears the flag again, with PyType_Modified,
   if the MRO is recomputed (__bases__ assigned). */
static void
enable_version_tag(PyTypeObject *tp)
{
    static PyObject *mro_name = NULL, *type_mro;
    PyObject *seq[2];
    Py_ssize_t i, k;
    if (PyType_HasFeature(tp, Py_TPFLAGS_HAVE_VERSION_TAG) ||
        !PyType_HasFeature(tp, Py_TPFLAGS_HEAPTYPE) ||
        !PyType_HasFeature(tp, Py_TPFLAGS_READY) || tp->tp_mro == NULL ||
        tp->tp_bases == NULL)
        return;
    if (mro_name == NULL) {
        mro_name = PyUnicode_InternFromString("mro");
        if (mro_name == NULL)
            OUT_OF_MEMORY();
        type_mro = _PyType_Lookup(&PyType_Type, mro_name);
    }
    if (type_mro == NULL || _PyType_Lookup(Py_TYPE(tp), mro_name) != type_mro)
        return;
    seq[0] = tp->tp_mro;
    seq[1] = tp->tp_bases;
    for (k = 0; k < 2; k++)
        for (i = 0; i < PyTuple_GET_SIZE(seq[k]); i++) {
            PyTypeObject *b = (PyTypeObject *)PyTuple_GET_ITEM(seq[k], i);
            if (b == tp)
                continue;
            if (!PyType_Check(b))
                return;
            enable_version_tag(b);
            if (!PyType_HasFeature(b, Py_TPFLAGS_HAVE_VERSION_TAG) ||
                !PyType_IsSubtype(tp, b))
                return;
        }
    tp->tp_flags |= Py_TPFLAGS_HAVE_VERSION_TAG;
}

/* The guards and caches that attribute sites share, found by (type,
   name, ...) at compile time and from the C helpers their failures call.
   Each lives in a capsule that every owner whose code points at it holds
   (psyco_owner_pin), and leaves its table when the last such owner dies:
   the sites also hold the type, so its address isn't reused while the
   entry is found. Classes made per call or reloaded would otherwise leave
   theirs for good. */
static PyObject *
shared_record(void *p, PyCapsule_Destructor d)
{
    PyObject *c = PyCapsule_New(p, NULL, d);
    if (c == NULL)
        OUT_OF_MEMORY();
    psyco_owner_keep(c); /* the owner's is the only reference */
    return c;
}

/* a record in a dict, at a key: the dict holds its address, not a
   reference; the capsule's context is (dict, key) */
static void
dict_record_dealloc(PyObject *c)
{
    PyObject *t, *v, *tb, *ctx = PyCapsule_GetContext(c);
    PyErr_Fetch(&t, &v, &tb);
    if (ctx != NULL &&
        PyDict_DelItem(PyTuple_GET_ITEM(ctx, 0), PyTuple_GET_ITEM(ctx, 1)) < 0)
        PyErr_Clear();
    Py_XDECREF(ctx);
    PyMem_Free(PyCapsule_GetPointer(c, NULL));
    PyErr_Restore(t, v, tb);
}

/* the record of 'key' in 'dict', made of 'size' bytes if there is none
   and 'create' (else NULL); *made says which. Pinned by the current owner
   when 'create'. */
static void *
dict_record(PyObject *dict, PyObject *key, size_t size, bool create,
            bool *made)
{
    PyObject *g = PyDict_GetItem(dict, key), *c, *ctx, *addr;
    void *p;
    *made = false;
    if (g != NULL) {
        c = PyLong_AsVoidPtr(g);
        if (create)
            psyco_owner_pin(c);
        return PyCapsule_GetPointer(c, NULL);
    }
    if (!create)
        return NULL;
    if ((p = PyMem_Malloc(size)) == NULL)
        OUT_OF_MEMORY();
    c = shared_record(p, dict_record_dealloc);
    ctx = PyTuple_Pack(2, dict, key);
    addr = PyLong_FromVoidPtr(c);
    if (ctx == NULL || addr == NULL || PyCapsule_SetContext(c, ctx) < 0 ||
        PyDict_SetItem(dict, key, addr) < 0)
        OUT_OF_MEMORY();
    Py_DECREF(addr);
    *made = true;
    return p;
}

/* The guards of loads, as store_guard's for stores: one per (type,
   name, kind), which only ever holds a state of the type in which
   load_kind gives that kind, so any site may set it to such a state, and a
   failed guard re-arms the sites of the kind the type now gives
   (load_type_changed). A table of pointers to the records (shared_record;
   the sites also hold the name and the kind's descriptor). */
typedef struct {
    attr_guard_t guard;
    PyTypeObject *tp;
    PyObject *name, *kind;
    PyObject *capsule;
} load_guard_t;

static load_guard_t **load_guards = NULL;
static size_t load_guards_mask = 0, load_guards_count = 0;

static size_t
load_guard_slot(PyTypeObject *tp, PyObject *name, PyObject *kind)
{
    size_t h = (size_t)tp * 0x9E3779B97F4A7C15UL ^
               (size_t)name * 0xC2B2AE3D27D4EB4FUL ^ (size_t)kind;
    return (h ^ (h >> 31)) & load_guards_mask;
}

/* the capsule's destructor: out of the table, by backward shift */
static void
load_guard_dealloc(PyObject *c)
{
    load_guard_t *g = PyCapsule_GetPointer(c, NULL);
    size_t i, j;
    for (i = load_guard_slot(g->tp, g->name, g->kind); load_guards[i] != g;
         i = (i + 1) & load_guards_mask);
    load_guards[i] = NULL;
    load_guards_count--;
    for (j = (i + 1) & load_guards_mask; load_guards[j] != NULL;
         j = (j + 1) & load_guards_mask) {
        load_guard_t *o = load_guards[j];
        size_t h = load_guard_slot(o->tp, o->name, o->kind);
        if (i < j ? (h <= i || h > j) : (h <= i && h > j)) {
            load_guards[i] = o;
            load_guards[j] = NULL;
            i = j;
        }
    }
    PyMem_Free(g);
}

/* pinned by the current owner when 'create' */
static load_guard_t *
load_guard(PyTypeObject *tp, PyObject *name, PyObject *kind, bool create)
{
    load_guard_t *g;
    size_t i;
    if (load_guards != NULL)
        for (i = load_guard_slot(tp, name, kind); (g = load_guards[i]) != NULL;
             i = (i + 1) & load_guards_mask)
            if (g->tp == tp && g->name == name && g->kind == kind) {
                if (create)
                    psyco_owner_pin(g->capsule);
                return g;
            }
    if (!create)
        return NULL;
    if (2 * (load_guards_count + 1) > load_guards_mask) { /* grow */
        load_guard_t **old = load_guards;
        size_t n = old == NULL ? 0 : load_guards_mask + 1;
        load_guards_mask = n == 0 ? 255 : 2 * n - 1;
        load_guards =
            PyMem_Calloc(load_guards_mask + 1, sizeof(load_guard_t *));
        if (load_guards == NULL)
            OUT_OF_MEMORY();
        for (i = 0; i < n; i++)
            if (old[i] != NULL) {
                size_t j =
                    load_guard_slot(old[i]->tp, old[i]->name, old[i]->kind);
                while (load_guards[j] != NULL) j = (j + 1) & load_guards_mask;
                load_guards[j] = old[i];
            }
        PyMem_Free(old);
    }
    g = PyMem_Malloc(sizeof(load_guard_t));
    if (g == NULL)
        OUT_OF_MEMORY();
    g->tp = tp;
    g->name = name;
    g->kind = kind;
    /* complete before it is in the table: a later failure leaves it there */
    g->capsule = PyCapsule_New(g, NULL, load_guard_dealloc);
    if (g->capsule == NULL) {
        PyMem_Free(g);
        OUT_OF_MEMORY();
    }
    for (i = load_guard_slot(tp, name, kind); load_guards[i] != NULL;
         i = (i + 1) & load_guards_mask);
    load_guards[i] = g;
    load_guards_count++;
    psyco_owner_keep(g->capsule); /* the owner's is the only reference */
    return g;
}

/* the guard takes the type as it is now (load_kind assigned the tag) */
static void
load_guard_set(attr_guard_t *guard, PyTypeObject *tp)
{
    guard->tag = tp->tp_version_tag;
    guard->flags = version_tag_valid(tp) ? tp->tp_flags : 0;
}

#if ALL_CHECKS
static unsigned long
tags_renewed(void);

/* what a type guard's kind depends on, for LE_LOG_READ: 0 if unknown. A
   tag given again after every type's was taken is another state. */
static unsigned long
type_witness(PyTypeObject *tp)
{
    unsigned long renewed = tags_renewed();
    return version_tag_valid(tp) ? tp->tp_version_tag ^ renewed << 32 : 0;
}
#endif

/* Whether a method load of 'vname' from an instance of 'tp' is left to
   CPython's own (cimpl_get_method): where the class attribute is a method
   descriptor that the attribute load doesn't bind virtually, such as a
   slot's wrapper (__init__, __len__), which ceval calls with its self and
   the attribute load would bind. */
static bool
method_load_by_cpython(PsycoObject *po, PyTypeObject *tp, vinfo_t *vname)
{
    bool by_cpython = false;
#ifdef Py_TPFLAGS_METHOD_DESCRIPTOR
    PyObject *name, *descr;
    if (!is_compiletime(vname->source))
        return false;
    name = (PyObject *)CompileTime_Get(vname->source)->value;
    if (PyUnicode_CheckExact(name) &&
        tp->tp_getattro == PyObject_GenericGetAttr) {
        enable_version_tag(tp);
        descr = _PyType_Lookup(tp, name); /* borrowed */
        by_cpython =
            descr != NULL &&
            PyType_HasFeature(Py_TYPE(descr), Py_TPFLAGS_METHOD_DESCRIPTOR) &&
            load_kind(tp, name) == LOAD_GENERIC;
    }
    LE_LOG_READ(po, by_cpython, type_witness(tp));
#endif
    return by_cpython;
}

/* The guard of a message that names a class (pycompiler.c:
   PycException_SetTypeFormat): the class's tp_name as it is now. A rename
   points tp_name at the new name's text (typeobject.c:type_set_name),
   which is all that every version does: 3.13 renames a class without a
   new version tag. Each name a guard compares with is kept, so that its
   text is never freed and its address never stands for another name. */
#define TYPE_tp_name FMUT(DEF_FIELD(PyTypeObject, tp_name, NO_PREV_FIELD))
DEFINEFN
condition_code_t
Psyco_TypeNameChanged(PsycoObject *po, PyTypeObject *tp)
{
    static PyObject *names = NULL;
    PyObject *name = ((PyHeapTypeObject *)tp)->ht_name, *key;
    vinfo_t *vtp, *vname;
    condition_code_t cc;
    if (names == NULL && (names = PyDict_New()) == NULL)
        OUT_OF_MEMORY();
    key = PyLong_FromVoidPtr(name);
    if (key == NULL || PyDict_SetItem(names, key, name) < 0)
        OUT_OF_MEMORY();
    Py_DECREF(key);
    psyco_owner_pin((PyObject *)tp); /* the code reads it by its address */
    vtp = vinfo_new(CompileTime_New((long)tp));
    vname = psyco_get_field(po, vtp, TYPE_tp_name);
    vinfo_decref(vtp, po);
    if (vname == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, vname, (long)tp->tp_name, Py_NE);
    vinfo_decref(vname, po);
    return cc;
}

#if ALL_CHECKS
DEFINEVAR long psyco_stat_load_type_changes = 0;
DEFINEVAR long psyco_stat_load_repairs = 0;
#endif
#if LE_CODESTATS
DEFINEVAR long psyco_cs_load[8];
DEFINEVAR bool psyco_cs_load_respawn = false;
#endif

/* A load whose type guard failed. If some sites were compiled for what
   the type now gives, their guard takes the type as it is now, so they
   pass again; then the generic load. */
static void
load_type_changed(PyObject *obj, PyObject *name)
{
    PyTypeObject *tp = Py_TYPE(obj);
    load_guard_t *g;
    LE_STAT(psyco_stat_load_type_changes++);
    enable_version_tag(tp);
    g = load_guard(tp, name, load_kind(tp, name), false);
    if (g != NULL) {
        load_guard_set(&g->guard, tp);
        LE_STAT(psyco_stat_load_repairs++);
    }
#if LE_CODESTATS
    if (tp->tp_getattro != PyObject_GenericGetAttr)
        psyco_cs_load[7]++;
    else if (!PyType_HasFeature(tp, Py_TPFLAGS_HAVE_VERSION_TAG))
        psyco_cs_load[6]++;
#endif
}
static PyObject *
cimpl_load_type_changed(PyObject *obj, PyObject *name)
{
    load_type_changed(obj, name);
    return PyObject_GetAttr(obj, name);
}
static PyObject *
cimpl_generic_load_type_changed(PyObject *obj, PyObject *name)
{
    load_type_changed(obj, name);
    return PyObject_GenericGetAttr(obj, name);
}

/* Psyco_TypeLookup's guards are load guards whose kind is the recorded
   attribute with bit 2 set: never a load_kind result (objects are 8-byte
   aligned, LOAD_GENERIC is 1), so loads and lookups never repair each
   other's guards. */
#define LOOKUP_KIND(descr) ((PyObject *)((uintptr_t)(descr) | 4))

DEFINEFN
int
Psyco_TypeLookup(PsycoObject *po, PyTypeObject *tp, void *key, PyObject *name,
                 PyObject **descr)
{
    /* key -> the attribute first seen, Py_None for none */
    static le_addrmap_t seen;
    PyObject **rec = psyco_record(&seen, key);
    PyObject *now;
    load_guard_t *guard;
    bool fresh;
    condition_code_t cc;

    enable_version_tag(tp);
    now = _PyType_Lookup(tp, name); /* borrowed; assigns the version tag */
    if (*rec == NULL) {
        *rec = now != NULL ? now : Py_None;
        Py_INCREF(*rec);
    }
    *descr = *rec == Py_None ? NULL : *rec;
    fresh = load_guard(tp, name, LOOKUP_KIND(*descr), false) == NULL;
    guard = load_guard(tp, name, LOOKUP_KIND(*descr), true);
    if (now == *descr)
        load_guard_set(&guard->guard, tp);
    else if (fresh) {
        guard->guard.flags = 0;
        guard->guard.tag = 0;
    }
    cc = type_changed(po, tp, &guard->guard);
    if (cc == CC_ERROR)
        return -1;
    return !runtime_condition_f(po, cc);
}

DEFINEFN
void
cimpl_type_lookup_changed(PyTypeObject *tp, PyObject *name, PyObject *descr)
{
    load_guard_t *g;
    LE_STAT(psyco_stat_load_type_changes++);
    enable_version_tag(tp);
    if (_PyType_Lookup(tp, name) != descr)
        return;
    g = load_guard(tp, name, LOOKUP_KIND(descr), false);
    if (g != NULL) {
        load_guard_set(&g->guard, tp);
        LE_STAT(psyco_stat_load_repairs++);
    }
}

/* A class's template guard: one guard of its version tag that stands for
   the facts 't->facts' checks about it, which code compiled for it relies
   on. It is a load guard of a name no attribute has and of the template as
   its kind, which no load has, so it only ever holds a state of the class
   in which those facts hold. A failed guard calls cimpl_template_changed,
   which re-arms it if they still do, so a change the facts don't depend on
   (a new method) leaves that code alone. Whether the facts held is
   recorded when first seen, as Psyco_TypeLookup records the attribute, so
   a replay decides what the first compile did. */
static PyObject *template_name;

static void
template_arm(PyTypeObject *tp, load_guard_t *g)
{
    enable_version_tag(tp);
    (void)_PyType_Lookup(tp, template_name); /* assigns the tag */
    load_guard_set(&g->guard, tp);
}

static void
cimpl_template_changed(PyTypeObject *tp, psyco_template_t *t)
{
    load_guard_t *g = load_guard(tp, template_name, (PyObject *)t, false);
    LE_STAT(psyco_stat_load_type_changes++);
    if (g != NULL && t->facts(tp)) {
        template_arm(tp, g);
        LE_STAT(psyco_stat_load_repairs++);
    }
}

DEFINEFN
int
Psyco_TemplateGuard(PsycoObject *po, PyTypeObject *tp, psyco_template_t *t)
{
    PyObject **rec = psyco_record(&t->seen, tp);
    load_guard_t *g;
    condition_code_t cc;
    bool now = t->facts(tp);
    if (*rec == NULL) {
        *rec = now ? Py_True : Py_False;
        Py_INCREF(*rec);
    }
    if (*rec == Py_False)
        return 0;
    g = load_guard(tp, template_name, (PyObject *)t, true);
    if (now)
        template_arm(tp, g);
    else if (g->guard.tag == tp->tp_version_tag) {
        g->guard.flags = 0;
        g->guard.tag = 0;
    }
    psyco_owner_pin((PyObject *)tp); /* the repair is passed its address */
    cc = type_changed(po, tp, &g->guard);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc)) {
        if (psyco_generic_call(po, cimpl_template_changed,
                               CfNoReturnValue | CfNoPython | CfNoBlock, "ll",
                               (long)tp, (long)t) == NULL)
            return -1;
        return 0;
    }
    return 1;
}

/* typeobject.c:do_super_lookup's search: 'name' in the classes of tp's
   MRO after cls, borrowed, or NULL (none, or cls not in it) */
static PyObject *
super_lookup_now(PyTypeObject *tp, PyTypeObject *cls, PyObject *name)
{
    PyObject *mro = tp->tp_mro, *r;
    Py_ssize_t i = 0, n;
    if (mro == NULL)
        return NULL;
    n = PyTuple_GET_SIZE(mro);
    while (i < n && PyTuple_GET_ITEM(mro, i) != (PyObject *)cls) i++;
    for (i++; i < n; i++) {
        PyObject *d = le_type_dict((PyTypeObject *)PyTuple_GET_ITEM(mro, i));
        if (d == NULL)
            return NULL;
        r = PyDict_GetItemWithError(d, name);
        if (r != NULL)
            return r;
        if (PyErr_Occurred()) {
            PyErr_Clear();
            return NULL;
        }
    }
    return NULL;
}

/* A super lookup's guards are load guards whose kind is the record of
   what the site first found, a tuple (descr or None,), with bit 2 set (as
   Psyco_TypeLookup's): never another lookup's or load's kind. */
#define SUPER_KIND(rec) LOOKUP_KIND(rec)

/* Psyco_TypeLookup for typeobject.c:do_super_lookup: 'name' in obj's
   type tp's MRO after cls, for super(cls, obj); *kind is the record of
   what the site first found, for the repair */
static int
super_lookup(PsycoObject *po, PyTypeObject *tp, PyTypeObject *cls, void *key,
             PyObject *name, PyObject **descr, PyObject **kind)
{
    /* key -> {(tp, cls): (the attribute first seen, or None,)} */
    static le_addrmap_t seen;
    PyObject **rec = psyco_record(&seen, key), *k, *first, *t;
    PyObject *now;
    load_guard_t *guard;
    bool fresh;
    condition_code_t cc;

    enable_version_tag(tp);
    _PyType_Lookup(tp, name); /* assigns the version tag */
    now = super_lookup_now(tp, cls, name);
    if (*rec == NULL && (*rec = PyDict_New()) == NULL)
        OUT_OF_MEMORY();
    k = PyTuple_Pack(2, (PyObject *)tp, (PyObject *)cls);
    t = PyTuple_Pack(1, now != NULL ? now : Py_None);
    if (k == NULL || t == NULL)
        OUT_OF_MEMORY();
    first = PyDict_SetDefault(*rec, k, t); /* borrowed */
    Py_DECREF(k);
    Py_DECREF(t);
    if (first == NULL)
        OUT_OF_MEMORY();
    *kind = first;
    *descr = PyTuple_GET_ITEM(first, 0);
    if (*descr == Py_None)
        *descr = NULL;
    fresh = load_guard(tp, name, SUPER_KIND(first), false) == NULL;
    guard = load_guard(tp, name, SUPER_KIND(first), true);
    if (now == *descr)
        load_guard_set(&guard->guard, tp);
    else if (fresh) {
        guard->guard.flags = 0;
        guard->guard.tag = 0;
    }
    cc = type_changed(po, tp, &guard->guard);
    if (cc == CC_ERROR)
        return -1;
    return !runtime_condition_f(po, cc);
}

/* 'kind' is the record, which the compiled code holds */
static void
cimpl_super_lookup_changed(PyTypeObject *tp, PyTypeObject *cls, PyObject *name,
                           PyObject *kind)
{
    load_guard_t *g;
    PyObject *descr = PyTuple_GET_ITEM(kind, 0);
    LE_STAT(psyco_stat_load_type_changes++);
    enable_version_tag(tp);
    _PyType_Lookup(tp, name);
    if (super_lookup_now(tp, cls, name) != (descr == Py_None ? NULL : descr))
        return;
    g = load_guard(tp, name, SUPER_KIND(kind), false);
    if (g != NULL) {
        load_guard_set(&g->guard, tp);
        LE_STAT(psyco_stat_load_repairs++);
    }
}

DEFINEFN
int
PsycoObject_SuperMethod(PsycoObject *po, vinfo_t *vclass, vinfo_t *self,
                        PyObject *name, void *key, PyObject **f)
{
    PyObject *cls, *descr, *kind;
    PyTypeObject *tp;
    int r;
    if (!PyUnicode_CheckExact(name) ||
        PyUnicode_CompareWithASCIIString(name, "__class__") == 0)
        return 0;
    r = psyco_pyobj_atcompiletime_mega(po, vclass, &cls);
    if (r <= 0 || !PyType_Check(cls))
        return r < 0 ? -1 : 0;
    r = Psyco_NeedTypeMega(po, self, &tp);
    if (r <= 0)
        return r;
    /* typeobject.c:supercheck's case of an instance */
    if (PyType_IsSubtype(tp, &PyType_Type))
        return 0;
    r = super_lookup(po, tp, (PyTypeObject *)cls, key, name, &descr, &kind);
    if (r < 0)
        return -1;
    if (r == 0)
        return psyco_generic_call(po, cimpl_super_lookup_changed,
                                  CfNoReturnValue | CfNoPython | CfNoBlock,
                                  "llll", (long)tp, (long)cls, (long)name,
                                  (long)kind) == NULL
                   ? -1
                   : 0;
    /* tp's MRO and slots can have changed when a respawn replays this, so
       they are read only under the guard. For a method load ceval asks
       for the method form only where tp's tp_getattro is the generic one,
       but a function called with self or bound to it does the same, so
       tp_getattro doesn't matter. */
    if (!PyType_IsSubtype(tp, (PyTypeObject *)cls) || descr == NULL ||
        !PyFunction_Check(descr))
        return 0;
    psyco_owner_pin(descr); /* the compiled code calls it */
    *f = descr;
    return 1;
}

#if LE_STACK_SEGMENTS
/* the name in an interned str made once, or NULL */
static PyObject *
interned(PyObject **cache, const char *name)
{
    if (*cache == NULL)
        *cache = PyUnicode_InternFromString(name);
    return *cache;
}

/* The load from an instance of 'tp' is a call of a Python function that
   CPython makes with no C stack: the type's own __getattribute__ where it
   has no __getattr__ (ceval's LOAD_ATTR_GETATTRIBUTE_OVERRIDDEN). */
static bool
load_calls_python(PyTypeObject *tp)
{
    static PyObject *s_getattribute, *s_getattr;
    PyObject *descr;
    if (interned(&s_getattribute, "__getattribute__") == NULL ||
        interned(&s_getattr, "__getattr__") == NULL) {
        PyErr_Clear();
        return false;
    }
    if (tp->tp_getattro == PyObject_GenericGetAttr)
        return false;
    descr = _PyType_Lookup(tp, s_getattribute);
    return descr != NULL && Py_TYPE(descr) == &PyFunction_Type &&
           _PyType_Lookup(tp, s_getattr) == NULL;
}
#endif

#if LE_HAS_MANAGED_DICT
/* An instance of a class with a managed dict and no values made for its
   attributes: whether it has a dict (or values, made while its class had
   keys to share) now, a condition code */
#define MANAGED_word FMUT(DEF_ARRAY(PyObject *, 0))
/* ... unless its instances may keep values that lazy_dict_made doesn't
   see: inline in the object */
static bool
lazy_dict_values(PyTypeObject *tp)
{
#if LE_HAS_INLINE_VALUES
    return (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0;
#else
    return false;
#endif
}
static condition_code_t
lazy_dict_made(PsycoObject *po, vinfo_t *obj)
{
    vinfo_t *w =
        psyco_get_field_offset(po, obj, MANAGED_word, LE_MANAGED_DICT_OFFSET);
    condition_code_t cc;
#if LE_HAS_MANAGED_VALUES_POINTER
    vinfo_t *values, *both;
    if (w == NULL)
        return CC_ERROR;
    values = psyco_get_field_offset(po, obj, MANAGED_word,
                                    -4 * (long)sizeof(PyObject *));
    if (values == NULL) {
        vinfo_decref(w, po);
        return CC_ERROR;
    }
    both = integer_or(po, w, values);
    vinfo_decref(values, po);
    vinfo_decref(w, po);
    w = both;
#endif
    if (w == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, w);
    vinfo_decref(w, po);
    return cc;
}
#endif

#define TYPE_tp_descr_get \
    FMUT(DEF_FIELD(PyTypeObject, tp_descr_get, NO_PREV_FIELD))
#define TYPE_tp_descr_set \
    FMUT(DEF_FIELD(PyTypeObject, tp_descr_set, NO_PREV_FIELD))

/* A class attribute whose type is a heap type, which may change, as may
   the attribute's __class__: that type's slot 'field' as it is now, read
   at run time */
static vinfo_t *
heap_descr_field(PsycoObject *po, PyObject *descr, defield_t field)
{
    vinfo_t *vd = vinfo_new(CompileTime_New((long)descr));
    vinfo_t *vt = psyco_get_field_offset(po, vd, FMUT(OB_type), 0);
    vinfo_t *vslot;
    vinfo_decref(vd, po);
    if (vt == NULL)
        return NULL;
    vslot = psyco_get_field(po, vt, field);
    vinfo_decref(vt, po);
    return vslot;
}

/* whether that slot is set now, a condition code */
static condition_code_t
heap_descr_slot(PsycoObject *po, PyObject *descr, defield_t field)
{
    vinfo_t *vslot = heap_descr_field(po, descr, field);
    condition_code_t cc;
    if (vslot == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, vslot);
    vinfo_decref(vslot, po);
    return cc;
}

/* After the instance dict didn't have the name: a heap type's descriptor
   'descr', found before the lookup, with the __get__ 'f' its type had
   then, as _PyObject_GenericGetAttrWithDict keeps both: the lookup may
   have run a key's __eq__, which may have removed the class attribute or
   changed its type (descr is held by the compiled code). */
static PyObject *
cimpl_heap_descr_get(descrgetfunc f, PyObject *descr, PyObject *obj,
                     PyTypeObject *tp)
{
    if (f == NULL) {
        Py_INCREF(descr);
        return descr;
    }
    return f(descr, obj, (PyObject *)tp);
}

/* the start of every CPython's property object */
typedef struct {
    PyObject_HEAD PyObject *prop_get;
} le_property_t;
#define PROPERTY_get FMUT(DEF_ARRAY(PyObject *, 0))

/* getter(obj), as property_descr_get calls it, for a getter that is a
   Python function: a direct call of a known one (never inlined: its
   return would restart the load), else a vectorcall */
static vinfo_t *
call_getter(PsycoObject *po, vinfo_t *obj, PyObject *known, vinfo_t *getter)
{
    vinfo_t *args = PsycoTuple_New(1, &obj), *v;
    if (known != NULL) {
        Py_INCREF(known);
        getter =
            vinfo_new(CompileTime_NewSk(sk_new((long)known, SkFlagPyObj)));
        v = pfunction_simple_call(po, getter, known, args, NULL, false);
        vinfo_decref(getter, po);
    }
    else
        v = PsycoFunction_RealCall(po, getter, args, NULL, false);
    vinfo_decref(args, po);
    return v;
}

/* 'generic' is the function the compiled code calls when the type has
   changed: PyObject_GetAttr from PsycoObject_GetAttr, because the change
   may have given the type a __getattr__ or __getattribute__. */
static vinfo_t *
generic_getattr(PsycoObject *po, vinfo_t *obj, vinfo_t *vname, void *generic)
{
    static load_guard_t respawn_guard; /* written for trashed code only */
    PyTypeObject *tp;
    PyObject *name, *descr;
    struct {
        PyObject *descr; /* load_kind's */
        long calls_python;
    } kind;
    PyObject *getter = NULL; /* a property's, if a Python function */
    bool dict_first;         /* a descriptor whose type is a heap type */
    vinfo_t *vget = NULL;    /* then its type's __get__, read before the
                                instance dict */
    descrgetfunc f = NULL;
    load_guard_t *guard;
    vinfo_t *v;
    condition_code_t cc;
    int r;

    if (!is_compiletime(vname->source))
        goto generic;
    name = (PyObject *)CompileTime_Get(vname->source)->value;
    if (!PyUnicode_CheckExact(name))
        goto generic;
    r = Psyco_NeedTypeMega(po, obj, &tp);
    if (r < 0)
        return NULL;
    /* a static type's tp_getattro never changes; a heap type's is checked
       after the guard */
    if (r == 0 || (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
                   tp->tp_getattro != PyObject_GenericGetAttr))
        goto generic;

    enable_version_tag(tp);
    kind.descr = load_kind(tp, name);
    kind.calls_python = false;
#if LE_STACK_SEGMENTS
    kind.calls_python = kind.descr == LOAD_GENERIC && load_calls_python(tp);
#endif
    LE_LOG_READ(po, kind, type_witness(tp));
    descr = kind.descr;
    /* a heap type's instance never gets a static type as its __class__ */
    dict_first = descr != NULL && descr != LOAD_GENERIC &&
                 (Py_TYPE(descr)->tp_flags & Py_TPFLAGS_HEAPTYPE);
    if (descr != NULL && descr != LOAD_GENERIC &&
        Py_TYPE(descr) == &PyProperty_Type) {
        /* not the type's state: property.__init__ changes it */
        getter = ((le_property_t *)descr)->prop_get;
        if (getter != NULL && !PyFunction_Check(getter))
            getter = NULL;
        LE_LOG_READ(po, getter, 0);
    }
    if (is_respawning(po))
        guard = &respawn_guard;
    else {
        guard = load_guard(tp, name, descr, true);
        load_guard_set(&guard->guard, tp);
    }
#if LE_CODESTATS
    if (!is_respawning(po))
        psyco_cs_load[0]++;
#endif
    cc = type_changed(po, tp, &guard->guard);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc)) {
#if LE_CODESTATS
        if (!is_respawning(po)) {
            psyco_cs_load[3]++;
            psyco_cs_load_respawn = true;
        }
#endif
        generic = generic == (void *)PyObject_GetAttr
                      ? (void *)cimpl_load_type_changed
                      : (void *)cimpl_generic_load_type_changed;
        goto generic;
    }

    /* the type is in a state that gives the kind compiled */
#if LE_STACK_SEGMENTS
    if (kind.calls_python)
        return psyco_generic_call(po, le_call_as_direct,
                                  CfCommonNewRefPyObject, "lvv", (long)generic,
                                  obj, vname);
#endif
    if (descr == LOAD_GENERIC)
        goto generic;
    if (descr != NULL)
        psyco_owner_pin(descr); /* held while the compiled code lives */
    if (descr != NULL && Py_TYPE(descr) == &PyProperty_Type) {
        /* a data descriptor: a call of the getter it had, a Python
           function, while it still has it (property.__init__ can change
           it); any other is CPython's load */
        vinfo_t *vd, *vget;
        if (getter == NULL)
            goto generic;
        vd = vinfo_new(CompileTime_New((long)descr));
        vget = psyco_get_field_offset(po, vd, PROPERTY_get,
                                      offsetof(le_property_t, prop_get));
        vinfo_decref(vd, po);
        if (vget == NULL)
            return NULL;
        cc = integer_cmp_i(po, vget, (long)getter, Py_NE);
        vinfo_decref(vget, po);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc))
            goto generic;
        return call_getter(po, obj, getter, NULL);
    }
    if (dict_first) {
        /* a data descriptor now, or its __get__: CPython's load */
        cc = heap_descr_slot(po, descr, TYPE_tp_descr_set);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc))
            goto generic;
        vget = heap_descr_field(po, descr, TYPE_tp_descr_get);
        if (vget == NULL)
            return NULL;
    }
    else if (descr != NULL)
        f = Py_TYPE(descr)->tp_descr_get;

    if (f != NULL && PyDescr_IsData(descr))
        return Psyco_META3(po, f, CfCommonNewRefPyObject, "lvl", descr, obj,
                           tp);

    /* a virtual instance's own attributes are known */
    if (PsycoInstance_IsVirtual(obj)) {
        int s = layout_find(instance_type(obj), name);
        int present = s >= 0 ? instance_present(po, obj, s) : 0;
        if (present < 0)
            return NULL;
        if (!present)
            goto class_attribute;
        v = INST_SLOT(obj, s);
        vinfo_incref(v);
        if (vget != NULL)
            vinfo_decref(vget, po);
        return v;
    }
    /* a compact instance's slot, read in place */
    if (PsycoInstance_IsCompact(obj)) {
        /* the class keys grow as instances gain names: a replay compiles
           for the slot the compile found */
        int s = layout_find(tp, name);
        LE_LOG_READ(po, s, 0);
        v = compact_load(po, obj, s);
        if (v == NULL)
            goto error;
        if (v == COMPACT_UNSET)
            goto class_attribute;
        if (v != COMPACT_REAL) {
            if (vget != NULL)
                vinfo_decref(vget, po);
            return v;
        }
    }
#if LE_HAS_MANAGED_DICT
    /* the attributes may be in values with no dict: read inline for an
       exact str (instance_dict_get); CPython makes the dict for any other
       name. Without values, a class attribute is the load while no dict
       is made, as ceval's LOAD_ATTR_METHOD_LAZY_DICT. */
    if ((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) &&
        !(has_managed_values(tp) && PyUnicode_CheckExact(name))) {
        if (descr == NULL || dict_first || lazy_dict_values(tp))
            goto generic;
        cc = lazy_dict_made(po, obj);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc))
            goto generic;
        goto class_attribute;
    }
#endif
    if (tp->tp_dictoffset != 0) {
        /* a value cached in the instance by its descriptor is likely
           there; an attribute shadowing a method is rare; one without a
           class attribute is likely in the instance */
        bool expect_absent = descr != NULL && !dict_first, found;
        v = instance_dict_get(po, obj, tp, name, expect_absent);
        if (v == NULL)
            goto error;
        cc = integer_non_null(po, v);
        if (cc == CC_ERROR) {
            vinfo_decref(v, po);
            goto error;
        }
        found = expect_absent ? runtime_condition_f(po, cc)
                              : runtime_condition_t(po, cc);
        if (found) {
            need_reference(po, v);
            if (vget != NULL)
                vinfo_decref(vget, po);
            return v;
        }
        vinfo_decref(v, po);
    }

class_attribute:
    if (vget != NULL) {
        v = psyco_generic_call(po, cimpl_heap_descr_get,
                               CfCommonNewRefPyObject, "vlvl", vget, descr,
                               obj, tp);
        vinfo_decref(vget, po);
        return v;
    }
    if (f != NULL)
        return Psyco_META3(po, f, CfCommonNewRefPyObject, "lvl", descr, obj,
                           tp);
    if (descr != NULL) {
        Py_INCREF(descr);
        return vinfo_new(CompileTime_NewSk(sk_new((long)descr, SkFlagPyObj)));
    }
    /* not found: the generic call raises AttributeError */
generic:
    if (vget != NULL)
        vinfo_decref(vget, po);
    return psyco_generic_call(po, generic, CfCommonNewRefPyObject, "vv", obj,
                              vname);
error:
    if (vget != NULL)
        vinfo_decref(vget, po);
    return NULL;
}

/* A load from a heap class whose metaclass is type, as type_getattro
   does it.
   An attribute of type itself (static, so looked up now) is CPython's
   load. Else the class's attribute, compiled under a guard of the class as
   generic_getattr's, whose kind (class_load_kind) is the attribute with
   bit 1 set, so loads from instances and from classes keep guards of
   their own: a function or an attribute that isn't a descriptor is the
   constant; a static or class method's __get__ is called with no
   instance; anything else, or no attribute, is CPython's load. An
   instance of a heap type may have or gain a __get__ (in its class, or by
   a new __class__) that the guard doesn't see: compiled code checks its
   type's tp_descr_get is NULL, and is CPython's load if not, so that the
   kind doesn't depend on it. */
#define CLASS_KIND(descr) ((PyObject *)((uintptr_t)(descr) | 2))
static PyObject *
class_load_kind(PyTypeObject *cls, PyObject *name)
{
    PyObject *descr;
    PyTypeObject *dtp;
    if (_PyType_Lookup(&PyType_Type, name) != NULL)
        return LOAD_GENERIC;
    descr = _PyType_Lookup(cls, name); /* borrowed */
    if (descr == NULL)
        return LOAD_GENERIC;
    dtp = Py_TYPE(descr);
    if ((dtp->tp_flags & Py_TPFLAGS_HEAPTYPE) || dtp->tp_descr_get == NULL ||
        dtp == &PyFunction_Type || dtp == &PyStaticMethod_Type ||
        dtp == &PyClassMethod_Type)
        return descr;
    return LOAD_GENERIC;
}

static PyObject *
cimpl_class_load_changed(PyObject *cls, PyObject *name)
{
    load_guard_t *g;
    LE_STAT(psyco_stat_load_type_changes++);
    enable_version_tag((PyTypeObject *)cls);
    g = load_guard((PyTypeObject *)cls, name,
                   CLASS_KIND(class_load_kind((PyTypeObject *)cls, name)),
                   false);
    if (g != NULL) {
        load_guard_set(&g->guard, (PyTypeObject *)cls);
        LE_STAT(psyco_stat_load_repairs++);
    }
    return PyObject_GetAttr(cls, name);
}

static vinfo_t *
class_getattr(PsycoObject *po, vinfo_t *vcls, vinfo_t *vname)
{
    PyTypeObject *cls = (PyTypeObject *)CompileTime_Get(vcls->source)->value;
    PyObject *name = (PyObject *)CompileTime_Get(vname->source)->value;
    PyObject *descr;
    PyTypeObject *dtp;
    load_guard_t *guard;
    condition_code_t cc;
    void *generic = PyObject_GetAttr;
    static load_guard_t respawn_guard; /* written for trashed code only */

    enable_version_tag(cls);
    descr = class_load_kind(cls, name);
    LE_LOG_READ(po, descr, type_witness(cls));
    if (is_respawning(po)) /* as generic_getattr's */
        guard = &respawn_guard;
    else {
        guard = load_guard(cls, name, CLASS_KIND(descr), true);
        load_guard_set(&guard->guard, cls);
    }
    cc = type_changed(po, cls, &guard->guard);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc)) {
        generic = cimpl_class_load_changed;
        goto generic;
    }
    if (descr == LOAD_GENERIC)
        goto generic;
    psyco_owner_pin(descr); /* held while the compiled code lives */
    dtp = Py_TYPE(descr);
    if (dtp->tp_flags & Py_TPFLAGS_HEAPTYPE) {
        cc = heap_descr_slot(po, descr, TYPE_tp_descr_get);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc))
            goto generic;
    }
    else if (dtp->tp_descr_get != NULL && dtp != &PyFunction_Type)
        return Psyco_META3(po, dtp->tp_descr_get, CfCommonNewRefPyObject,
                           "lll", descr, 0, cls);
    Py_INCREF(descr);
    return vinfo_new(CompileTime_NewSk(sk_new((long)descr, SkFlagPyObj)));
generic:
    return psyco_generic_call(po, generic, CfCommonNewRefPyObject, "vv", vcls,
                              vname);
}

static vinfo_t *
PsycoObject_GenericGetAttr(PsycoObject *po, vinfo_t *obj, vinfo_t *vname)
{
    return generic_getattr(po, obj, vname, PyObject_GenericGetAttr);
}

#if LE_HAS_OBJECTDICT_SETITEM_LINKABLE && LE_HAS_OBJECTDICT_SETITEM_OBJECT
/* exported, declared in an internal header */
PyAPI_FUNC(int)
    _PyObjectDict_SetItem(PyTypeObject *tp, PyObject *obj, PyObject **dictptr,
                          PyObject *name, PyObject *value);
#endif

/* The instance dict part of 3.7's _PyObject_GenericSetAttrWithDict:
   _PyObjectDict_SetItem creates the dict if there is none, keeps the
   class's shared keys as CPython does, and deletes if value is NULL.
   Where an extension can't link to it, the same through exported
   functions: PyObject_GenericGetDict makes the dict it would make, and
   PyDict_SetItem is its store wherever that can't change the class's
   shared keys (a dict on other keys, or a name already in them that the
   store fills in place: insertdict resizes a split table only otherwise).
   Anything else is the whole generic store, which looks for a data
   descriptor again (there is none: the caller found none). */
static int
cimpl_instance_dict_set(PyObject *obj, PyObject *name, PyObject *value)
{
    PyTypeObject *tp = Py_TYPE(obj);
    PyObject **dictptr = (PyObject **)((char *)obj + tp->tp_dictoffset);
    /* values with no dict: CPython's own store (the type has no data
       descriptor for the name) */
    if (has_managed_values(tp))
        return PyObject_GenericSetAttr(obj, name, value);
#if LE_HAS_OBJECTDICT_SETITEM_LINKABLE && LE_HAS_OBJECTDICT_SETITEM_OBJECT
    /* a missing name's error is CPython's own, which names the type */
    if (value == NULL)
        return PyObject_GenericSetAttr(obj, name, value);
    return _PyObjectDict_SetItem(tp, obj, dictptr, name, value);
#elif LE_HAS_OBJECTDICT_SETITEM_LINKABLE
    int r = _PyObjectDict_SetItem(tp, dictptr, name, value);
    if (r < 0 && PyErr_ExceptionMatches(PyExc_KeyError))
        PyErr_SetObject(PyExc_AttributeError, name);
    return r;
#else
    PyDictObject *d;
    le_dictkeys_t *cached =
        (tp->tp_flags & Py_TPFLAGS_HEAPTYPE)
            ? (le_dictkeys_t *)((PyHeapTypeObject *)tp)->ht_cached_keys
            : NULL;
    if (value == NULL || !PyUnicode_CheckExact(name))
        return PyObject_GenericSetAttr(obj, name, value);
    if (*dictptr == NULL) {
        PyObject *made = PyObject_GenericGetDict(obj, NULL);
        if (made == NULL)
            return -1;
        Py_DECREF(made);
    }
    d = (PyDictObject *)*dictptr;
    if (!PyDict_CheckExact(d))
        return PyObject_GenericSetAttr(obj, name, value);
    if (cached != NULL && (le_dictkeys_t *)d->ma_keys == cached) {
        Py_ssize_t i = d->ma_used; /* where an __init__ fills them in order */
        if (i >= cached->dk_nentries || *le_dict_key_slot(cached, i) != name)
            for (i = 0; i < cached->dk_nentries; i++)
                if (*le_dict_key_slot(cached, i) == name)
                    break;
        if (i == cached->dk_nentries ||
            (le_dict_values(d)[i] == NULL && d->ma_used != i))
            return PyObject_GenericSetAttr(obj, name, value);
    }
    return PyDict_SetItem((PyObject *)d, name, value);
#endif
}

/* the same for an existing combined dict, for which _PyObjectDict_SetItem
   is PyDict_SetItem; the name's hash is known */
static int
cimpl_dict_set_known(PyObject *dict, PyObject *name, PyObject *value,
                     Py_hash_t hash)
{
    int r = _PyDict_SetItem_KnownHash(dict, name, value, hash);
    if (r < 0 && PyErr_ExceptionMatches(PyExc_KeyError))
        PyErr_SetObject(PyExc_AttributeError, name);
    return r;
}

/* Inline stores (store_cache_t in pobject.h). */
#define STORE_CACHE_MAX_REFRESHES 64

DEFINEVAR uint64_t le_dict_version = (uint64_t)1 << 63;

#if !LE_HAS_DICT_VERSION_TAG
/* the counts, open addressed by dict address: each a record of its own,
   so its address stays when the table grows. Compiled code reads them, so
   the first are kept in LeJIT's own storage, each on a cache line: on the
   heap their place moves with every allocation made before them, and that
   alone moved a loop's cycles by 2-3%. */
typedef struct {
    PyDictObject *dict;
    uint64_t count;
} __attribute__((aligned(64))) dict_count_t;
static dict_count_t **dict_counts;
static size_t dict_counts_size, dict_counts_used;
#define DICT_COUNTS_POOL 256
static dict_count_t dict_counts_pool[DICT_COUNTS_POOL];
static size_t dict_counts_pool_used;
/* -2 until first asked for, -1 if none could be had */
static int dict_watcher_id = -2;

static size_t
dict_count_slot(dict_count_t **table, size_t size, PyDictObject *mp)
{
    size_t i = ((uintptr_t)mp >> 4) * 0x9E3779B97F4A7C15u & (size - 1);
    while (table[i] != NULL && table[i]->dict != mp) i = (i + 1) & (size - 1);
    return i;
}

/* every event of a watched dict comes before the change */
static int
dict_event(PyDict_WatchEvent event, PyObject *dict, PyObject *key,
           PyObject *value)
{
    dict_count_t *c;
    if (dict_counts_size == 0)
        return 0;
    c = dict_counts[dict_count_slot(dict_counts, dict_counts_size,
                                    (PyDictObject *)dict)];
    if (c != NULL)
        c->count++;
    return 0;
}

static bool
dict_counts_grow(void)
{
    size_t i, size = dict_counts_size ? 2 * dict_counts_size : 64;
    dict_count_t **table = PyMem_RawCalloc(size, sizeof(dict_count_t *));
    if (table == NULL)
        return false;
    for (i = 0; i < dict_counts_size; i++)
        if (dict_counts[i] != NULL)
            table[dict_count_slot(table, size, dict_counts[i]->dict)] =
                dict_counts[i];
    PyMem_RawFree(dict_counts);
    dict_counts = table;
    dict_counts_size = size;
    return true;
}

DEFINEFN
uint64_t *
le_dict_counter(PyDictObject *mp)
{
    size_t i;
    dict_count_t *c;
    if (dict_watcher_id == -2) {
        dict_watcher_id = PyDict_AddWatcher(dict_event);
        if (dict_watcher_id < 0)
            PyErr_Clear(); /* all taken: compiled code caches less */
    }
    if (dict_watcher_id < 0)
        return NULL;
    if (2 * (dict_counts_used + 1) > dict_counts_size && !dict_counts_grow())
        OUT_OF_MEMORY();
    i = dict_count_slot(dict_counts, dict_counts_size, mp);
    c = dict_counts[i];
    if (c == NULL) {
        c = dict_counts_pool_used < DICT_COUNTS_POOL
                ? &dict_counts_pool[dict_counts_pool_used++]
                : aligned_alloc(_Alignof(dict_count_t), sizeof(dict_count_t));
        if (c == NULL)
            OUT_OF_MEMORY();
        c->dict = mp;
        c->count = 0;
        dict_counts[i] = c;
        dict_counts_used++;
    }
    if (PyDict_Watch(dict_watcher_id, (PyObject *)mp) < 0)
        OUT_OF_MEMORY(); /* only for a bad id or a non-dict */
    return &c->count;
}
#endif

#if ALL_CHECKS
DEFINEVAR long psyco_stat_store_misses = 0;
DEFINEVAR long psyco_stat_store_type_changes = 0;
DEFINEVAR long psyco_stat_store_refreshes = 0;
#endif

/* point 'c' at its name in keys 'k' if they hold it: true if 'c' changed */
static bool
store_cache_set(store_cache_t *c, le_dictkeys_t *k)
{
    Py_ssize_t i;
    for (i = 0; i < k->dk_nentries; i++)
        if (*le_dict_key_slot(k, i) == c->name)
            break;
    if (i == k->dk_nentries || (c->shape == le_dict_shape(k) && c->ix == i))
        return false;
    c->shape = le_dict_shape(k);
    c->kword = le_dict_key_slot(k, i) - (PyObject **)k;
    c->ix = i;
    return true;
}

/* the cache of 'name' on 'tp': the same one in a compile and its
   replays (a record, dict_record) */
static store_cache_t *
store_cache(PyTypeObject *tp, PyObject *name)
{
    static PyObject *caches = NULL; /* (type, name) -> capsule address */
    PyObject *key;
    store_cache_t *c;
    bool made;
    if (caches == NULL && (caches = PyDict_New()) == NULL)
        OUT_OF_MEMORY();
    key = Py_BuildValue("(kO)", (unsigned long)tp, name);
    if (key == NULL)
        OUT_OF_MEMORY();
    c = dict_record(caches, key, sizeof(store_cache_t), true, &made);
    Py_DECREF(key);
    if (!made)
        return c;
    c->shape = c->kword = c->ix = 0;
    c->name = name;
    c->version = &le_dict_version;
    c->refreshes = 0;
#if LE_MANAGED_VALUES
    c->nentries = -1;
#endif
    if (((PyHeapTypeObject *)tp)->ht_cached_keys != NULL) /* a first hint */
        store_cache_set(
            c, (le_dictkeys_t *)((PyHeapTypeObject *)tp)->ht_cached_keys);
    return c;
}

/* an inline store that failed one of its checks: option 1's store, then
   the cache follows the dict the store used (a __del__ run by the store
   may have replaced it) */
static int
cimpl_store_attr_miss(PyObject *obj, PyObject *name, PyObject *value,
                      store_cache_t *c)
{
    int r = cimpl_instance_dict_set(obj, name, value);
    PyObject *d;
    LE_STAT(psyco_stat_store_misses++);
    if (r < 0 || c->refreshes >= STORE_CACHE_MAX_REFRESHES)
        return r;
    d = *(PyObject **)((char *)obj + Py_TYPE(obj)->tp_dictoffset);
    if (d != NULL && PyDict_Check(d) &&
        ((PyDictObject *)d)->ma_values != NULL &&
        store_cache_set(c, (le_dictkeys_t *)((PyDictObject *)d)->ma_keys)) {
        c->refreshes++;
        LE_STAT(psyco_stat_store_refreshes++);
    }
    return r;
}

/* The miss path of every inline store, reached through store_miss_glue
   (psyco_aligned_call_glue) with the type guard passed: a combined dict
   takes option 2's known-hash store, which is what _PyObjectDict_SetItem
   does for it; anything else cimpl_store_attr_miss. */
static int
cimpl_store_miss(PyObject *obj, PyObject *value, store_cache_t *c)
{
    PyObject *d = *(PyObject **)((char *)obj + Py_TYPE(obj)->tp_dictoffset);
    if (d != NULL && PyDict_Check(d) && ((PyDictObject *)d)->ma_values == NULL)
        return cimpl_dict_set_known(d, c->name, value, PyObject_Hash(c->name));
    return cimpl_store_attr_miss(obj, c->name, value, c);
}
static code_t *store_miss_glue;

/* The miss path of every inline load (psyco_inline_load), whatever it
   expected: the lookup, then, as cimpl_store_attr_miss does, the cache
   follows a split dict's keys if they hold the name. */
static PyObject *
cimpl_load_miss(PyObject *dict, store_cache_t *c)
{
    PyObject *v = cimpl_dict_get_known(dict, c->name, PyObject_Hash(c->name));
    if (((PyDictObject *)dict)->ma_values != NULL &&
        c->refreshes < STORE_CACHE_MAX_REFRESHES &&
        store_cache_set(c, (le_dictkeys_t *)((PyDictObject *)dict)->ma_keys)) {
        c->refreshes++;
        LE_STAT(psyco_stat_store_refreshes++);
    }
    return v;
}

#if LE_MANAGED_VALUES
/* point 'c' at the class keys' entry 'ix' of its name, or (-1) record
   that they don't hold it at their present size */
static void
class_keys_cache_set(store_cache_t *c, le_dictkeys_t *keys, Py_ssize_t ix)
{
    if (ix < 0) {
        c->nentries = keys->dk_nentries;
    }
    else if (*le_dict_key_slot(keys, ix) == c->name) {
        c->kword = le_dict_key_slot(keys, ix) - (PyObject **)keys;
        c->ix = ix;
    }
}

/* the array of values of a dict made from them, which shares the class
   keys 'keys', or NULL (a combined dict, or one on other keys) */
static PyObject **
split_dict_values(PyObject *dict, le_dictkeys_t *keys)
{
    PyDictObject *mp = (PyDictObject *)dict;
    if (mp->ma_values == NULL || (le_dictkeys_t *)mp->ma_keys != keys)
        return NULL;
#if LE_HAS_INLINE_VALUES
    return (PyObject **)((char *)mp->ma_values + LE_VALUES_ARRAY);
#else
    return (PyObject **)mp->ma_values;
#endif
}

/* The miss path of an inline load from an instance's values (inline_load_t
   with keys): the value, borrowed, or NULL, as CPython's lookup finds it,
   reading the dict if one was made; the cache follows the class keys,
   which a dict made from the values may still share. */
static PyObject *
cimpl_managed_load_miss(PyObject *obj, store_cache_t *c)
{
    PyObject **values = instance_values(obj);
    le_dictkeys_t *keys = class_keys(Py_TYPE(obj));
    Py_ssize_t ix;
    if (values == NULL) {
        PyObject *dict = *(PyObject **)((char *)obj + LE_MANAGED_DICT_OFFSET);
        if (dict == NULL)
            return NULL;
        values = split_dict_values(dict, keys);
        if (values == NULL)
            return cimpl_dict_get_known(dict, c->name, PyObject_Hash(c->name));
    }
    ix = class_keys_index(keys, c->name);
    class_keys_cache_set(c, keys, ix);
    return ix < 0 ? NULL : values[ix];
}

/* The miss path of an inline store into an instance's values: CPython's
   store (the type has no data descriptor for the name), after which the
   cache follows the class keys, which the store may have grown */
static int
cimpl_managed_store_miss(PyObject *obj, PyObject *value, store_cache_t *c)
{
    int r = PyObject_GenericSetAttr(obj, c->name, value);
    le_dictkeys_t *keys = class_keys(Py_TYPE(obj));
    LE_STAT(psyco_stat_store_misses++);
    if (r == 0 && instance_values(obj) != NULL)
        class_keys_cache_set(c, keys, class_keys_index(keys, c->name));
    return r;
}
static code_t *managed_store_miss_glue;
#endif

/* The member a store through 'descr' writes as PyMember_SetOne does for an
   object member (a __slots__ name): a pointer at a fixed offset of an
   instance of 'tp', or NULL. member_set's descr_setcheck is the subtype
   test; a read-only member raises, and one placed after the items moves
   with the size, so both are CPython's. */
static PyMemberDef *
slot_member(PyTypeObject *tp, PyObject *descr)
{
    PyMemberDef *l;
    if (descr == NULL || Py_TYPE(descr) != &PyMemberDescr_Type ||
        !PyType_IsSubtype(tp, PyDescr_TYPE(descr)))
        return NULL;
    l = ((PyMemberDescrObject *)descr)->d_member;
    if ((l->type != T_OBJECT_EX && l->type != T_OBJECT) ||
        (l->flags & READONLY))
        return NULL;
#ifdef Py_RELATIVE_OFFSET
    if (l->flags & Py_RELATIVE_OFFSET)
        return NULL;
#endif
#ifdef _Py_AFTER_ITEMS
    if (l->flags & _Py_AFTER_ITEMS)
        return NULL;
#endif
    return l;
}

/* store_kind's for a store into a member: the descriptor with bit 1 set,
   never a function's address, which is in the code, nor another kind */
#define SLOT_KIND(descr) ((void *)((uintptr_t)(descr) | 2))

/* What a compiled store does once its type guard passes: the function it
   calls. cimpl_instance_dict_set where 3.7's
   _PyObject_GenericSetAttrWithDict would go to the instance dict (no data
   descriptor for the name), SLOT_KIND for a member slot_member writes
   inline, else tp_setattro. A class attribute whose type is a heap type
   counts as a data descriptor: that type may gain __set__ without the
   class's guard seeing it. Assigns the version tag first. */
static void *
store_kind(PyTypeObject *tp, PyObject *name)
{
    PyObject *descr = NULL;
    if (le_type_dict(tp) != NULL)
        descr = _PyType_Lookup(tp, name); /* borrowed */
    if (tp->tp_setattro == PyObject_GenericSetAttr &&
        slot_member(tp, descr) != NULL)
        return SLOT_KIND(descr);
    if (tp->tp_setattro != PyObject_GenericSetAttr ||
        (tp->tp_dictoffset <= 0 && !has_managed_values(tp)) ||
        le_type_dict(tp) == NULL)
        return tp->tp_setattro;
    if (descr != NULL && ((Py_TYPE(descr)->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
                          Py_TYPE(descr)->tp_descr_set != NULL))
        return tp->tp_setattro;
    return (void *)cimpl_instance_dict_set;
}

/* The guard of every store site of 'name' on 'tp' compiled to do 'kind'
   (NULL if there is none and 'create' is false, or on an error). It only
   ever holds a state of the type in which store_kind gives 'kind', so any
   of those sites may set it to such a state. A record (dict_record). */
static attr_guard_t *
store_guard(PyTypeObject *tp, PyObject *name, void *kind, bool create)
{
    static PyObject *guards = NULL; /* (type, name, kind) -> capsule address */
    PyObject *key;
    attr_guard_t *guard;
    bool made;
    if (guards == NULL && (guards = PyDict_New()) == NULL)
        return NULL;
    key = Py_BuildValue("(kOk)", (unsigned long)tp, name, (unsigned long)kind);
    if (key == NULL)
        return NULL;
    guard = dict_record(guards, key, sizeof(attr_guard_t), create, &made);
    Py_DECREF(key);
    return guard;
}

static void
store_guard_set(attr_guard_t *guard, PyTypeObject *tp)
{
    guard->tag = tp->tp_version_tag;
    guard->flags = version_tag_valid(tp) ? tp->tp_flags : 0;
}

/* A store whose type guard failed: the class changed, often only by a new
   class attribute (a constant set after the class body, when __init__ was
   compiled by the first instance). If the store still does what some
   sites were compiled to do, their guard takes the type as it is now, so
   they pass again. */
static int
cimpl_store_type_changed(PyObject *obj, PyObject *name, PyObject *value)
{
    PyTypeObject *tp = Py_TYPE(obj);
    attr_guard_t *guard;
    enable_version_tag(tp);
    guard = store_guard(tp, name, store_kind(tp, name), false);
    LE_STAT(psyco_stat_store_type_changes++);
    if (guard != NULL)
        store_guard_set(guard, tp);
    else if (PyErr_Occurred())
        return -1;
    return PyObject_SetAttr(obj, name, value);
}

/* a store to the first argument of an __init__: likely the next empty slot.
   Depends only on the code, so a replay decides the same. */
static bool
init_store(PsycoObject *po, vinfo_t *obj)
{
    return po->pr.co->co_argcount > 0 && obj == LOC_LOCALS_PLUS[0] &&
           PyUnicode_CompareWithASCIIString(po->pr.co->co_name, "__init__") ==
               0;
}

/* The store into the instance dict, inline:
   x64/ipyencoding.c:psyco_inline_store_begin checks the dict against the cache
   and stores, with every failed check calling cimpl_store_miss out of line,
   then the error check of that call here. No check is a respawn point, so the
   emitted code depends only on constants and on what is known of the value's
   type, never on the cache's contents, and a replay emits the same. A
   'fresh' object is one just made, which has no old value and whose
   attributes are stored in order. */
static bool
inline_store(PsycoObject *po, vinfo_t *obj, PyTypeObject *tp, vinfo_t *v,
             store_cache_t *c, bool fresh)
{
    PyTypeObject *vtp = Psyco_KnownType(v);
    inline_store_t s;
    if (!compute_vinfo(obj, po))
        return false;
    s.obj = obj;
    s.value = v;
    s.dictoffset = tp->tp_dictoffset;
    s.keys = NULL;
    s.cache = c;
    s.gc = vtp == NULL         ? STORE_GC_FULL
           : PyType_IS_GC(vtp) ? STORE_GC_DICT
                               : STORE_GC_NONE;
    s.dict_gc = s.gc;
    /* filling a dict doesn't add to the insertion order that values keep
       where keys have a kind */
    s.fill = !LE_HAS_DICT_KEYS_KIND && (fresh || init_store(po, obj));
    s.miss_glue = store_miss_glue;
#if LE_MANAGED_VALUES
    if (has_managed_values(tp)) { /* values with no dict, nor its tracking */
        s.dictoffset = values_offset(tp);
        s.keys = class_keys(tp);
        s.gc = STORE_GC_NONE;
        s.fill = fresh || init_store(po, obj);
        s.miss_glue = managed_store_miss_glue;
    }
#endif
    /* the old value's dealloc may run Python */
    if (!fresh)
        po->pr.class_unchecked = 1;
    psyco_inline_store_begin(po, &s);
    if (runtime_condition_f(po, CC_NE)) {
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return false;
    }
    psyco_inline_store_end(po, &s);
    return true;
}

/* PyMember_SetOne's store of 'v' into an object member at 'offset', inline:
   the old value is read, the new one stored with a reference, then the
   old one released, which may run Python code */
#define SLOT_object FMUT(DEF_ARRAY(PyObject *, 0))
static vinfo_t *
slot_store(PsycoObject *po, vinfo_t *obj, long offset, vinfo_t *v)
{
    vinfo_t *old = psyco_get_field_offset(po, obj, SLOT_object, offset);
    if (old == NULL)
        return NULL;
    if (!psyco_put_field_offset(po, obj, SLOT_object, offset, v)) {
        vinfo_decref(old, po);
        return NULL;
    }
    consume_reference(po, v);
    po->pr.class_unchecked = 1;
    psyco_xdecref_v(po, old);
    vinfo_decref(old, po);
    return VINFO_OK;
}

#define KEYS_dk_nentries \
    FMUT(DEF_FIELD(le_dictkeys_t, dk_nentries, NO_PREV_FIELD))
#define HEAPTYPE_ht_cached_keys \
    FMUT(DEF_FIELD(PyHeapTypeObject, ht_cached_keys, NO_PREV_FIELD))

/* Whether the class keys of virtual instance 'o' have 'name': 1, 0, or
   -1 (an error, or a promotion). Keys only grow: ones that lack it now are
   read where the code runs, as their count of names, promoted, so that
   the code is compiled for the keys as they are then; [iINST_KEYS] holds
   that count. Past a few keys or counts at one site the answer is 0, so
   the instance is made real there rather than compiled for each. Where
   instances have a dict, the type replaces its keys with a grown copy, or
   drops them, as a store grows them, so the keys themselves are read and
   promoted first ([iINST_KEYS_AT]). */
static int
class_keys_have(PsycoObject *po, vinfo_t *o, PyObject *name)
{
    PyTypeObject *tp = instance_type(o);
    le_dictkeys_t *keys = class_keys(tp);
    vinfo_t *vn;
    Py_ssize_t i, n;
    bool have = keys == NULL || class_keys_index(keys, name) >= 0;
    LE_LOG_READ(po, have, 0);
    if (have)
        return 1;
    if (!has_managed_values(tp)) {
        vinfo_t *vk = o->array->items[iINST_KEYS_AT];
        if (vk == NULL) {
            vinfo_t *vt = vinfo_new(CompileTime_New((long)tp));
            psyco_owner_pin((PyObject *)tp);
            vk = psyco_get_field(po, vt, HEAPTYPE_ht_cached_keys);
            vinfo_decref(vt, po);
            if (vk == NULL)
                return -1;
            o->array->items[iINST_KEYS_AT] = vk;
        }
        if (!is_compiletime(vk->source)) {
            if (is_megamorphic(vk->source))
                return 0;
            PycException_Promote(po, vk, &psyco_nonfixed_promotion_mega);
            return -1;
        }
        keys = (le_dictkeys_t *)CompileTime_Get(vk->source)->value;
        if (keys == NULL)
            return 1;
    }
    vn = o->array->items[iINST_KEYS];
    if (vn == NULL) {
        vinfo_t *vk = vinfo_new(CompileTime_New((long)keys));
        psyco_owner_pin((PyObject *)tp);
        vn = psyco_get_field(po, vk, KEYS_dk_nentries);
        vinfo_decref(vk, po);
        if (vn == NULL)
            return -1;
        o->array->items[iINST_KEYS] = vn;
    }
    if (!is_compiletime(vn->source)) {
        if (is_megamorphic(vn->source))
            return 0;
        PycException_Promote(po, vn, &psyco_nonfixed_promotion_mega);
        return -1;
    }
    n = CompileTime_Get(vn->source)->value;
    /* keys promoted where the code ran may since have been replaced and
       freed: a replay takes the answer from the log, never from them */
    have = false;
    for (i = 0; i < n && !is_respawning(po); i++) {
        PyObject *key = *le_dict_key_slot(keys, i);
        if (key == name || le_unicode_eq(key, name)) {
            have = true;
            break;
        }
    }
    LE_LOG_READ(po, have, 0);
    return have;
}

/* The layout of a class's virtual instances: the slot of each attribute
   name. A name takes the next slot the first time an instance of the
   class sets it, and keeps it, so code compiled for a slot stays right as
   the class gains names. Where instances keep values (has_managed_values)
   the layout is the class keys, which CPython grows the same way and
   never replaces; elsewhere it is LeJIT's own list of names, kept per
   class. */
static le_addrmap_t own_layouts; /* class -> list of names */

static PyObject *
own_layout(PyTypeObject *tp)
{
    PyObject **rec = psyco_record(&own_layouts, tp);
    if (*rec == NULL && (*rec = PyList_New(0)) == NULL)
        OUT_OF_MEMORY();
    return *rec;
}

/* the slot of the exact str 'name', or -1 */
static int
layout_find(PyTypeObject *tp, PyObject *name)
{
    PyObject *names;
    Py_ssize_t i;
    if (has_managed_values(tp)) {
        i = class_keys_index(class_keys(tp), name);
        return i < INST_SLOTS_MAX ? (int)i : -1;
    }
    names = own_layout(tp);
    for (i = 0; i < PyList_GET_SIZE(names); i++) {
        PyObject *f = PyList_GET_ITEM(names, i);
        if (f == name || le_unicode_eq(f, name))
            return (int)i;
    }
    return -1;
}

/* the name in slot s: borrowed */
static PyObject *
layout_name(PyTypeObject *tp, int s)
{
    if (has_managed_values(tp))
        return *le_dict_key_slot(class_keys(tp), s);
    return PyList_GET_ITEM(own_layout(tp), s);
}

/* the slot a store of 'name' takes, a new one for a new name; -1 past the
   last slot. In the class keys, the caller found it already
   (class_keys_have). */
static int
layout_slot(PyTypeObject *tp, PyObject *name)
{
    PyObject *names;
    int s = layout_find(tp, name);
    if (s >= 0 || has_managed_values(tp))
        return s;
    names = own_layout(tp);
    if (PyList_GET_SIZE(names) >= INST_SLOTS_MAX)
        return -1;
    if (PyList_Append(names, name) < 0)
        OUT_OF_MEMORY();
    return (int)PyList_GET_SIZE(names) - 1;
}

/* the number of slots the class's layout has now: a block made with as
   many takes, in place, the attributes a callee sets first. Where the
   instances have dicts, the names CPython's shared keys for the class
   hold join the layout first, as a class's code that never ran compiled
   sets them. */
static int
layout_count(PyTypeObject *tp)
{
    Py_ssize_t n, i;
    if (has_managed_values(tp))
        n = class_keys(tp)->dk_nentries;
    else {
        le_dictkeys_t *keys =
            (tp->tp_flags & Py_TPFLAGS_HEAPTYPE)
                ? (le_dictkeys_t *)((PyHeapTypeObject *)tp)->ht_cached_keys
                : NULL;
        for (i = 0; keys != NULL && i < keys->dk_nentries; i++) {
            PyObject *key = *le_dict_key_slot(keys, i);
            if (key != NULL && PyUnicode_CheckExact(key))
                layout_slot(tp, key);
        }
        n = PyList_GET_SIZE(own_layout(tp));
    }
    return n < INST_SLOTS_MAX ? (int)n : INST_SLOTS_MAX;
}

/* the slot virtual instance 'o' takes 'v' as its attribute 'name' in;
   -1 where it can't, or -2. A name new to the class keys would join them
   with CPython's store, even if the instance then dies, so that store is
   a real one's. */
static int
instance_takes(PsycoObject *po, vinfo_t *o, PyObject *name, vinfo_t *v)
{
    int r;
    if (vinfo_would_be_recursive(o, v))
        return -1;
    r = class_keys_have(po, o, name);
    if (r <= 0)
        return r < 0 ? -2 : -1;
    return layout_slot(instance_type(o), name);
}

/* Whether slot s of virtual instance 'o' is set: 1 or 0, from then on
   known on this path; one that may be NULL is tested where the code runs.
   -1 on an error. */
static int
instance_present(PsycoObject *po, vinfo_t *o, int s)
{
    vinfo_t *f;
    condition_code_t cc;
    int slots[INST_SLOTS_MAX], i, n, k;
    if (instance_unset(o, s))
        return 0;
    f = INST_SLOT(o, s);
    if (!is_maybe_null(f->source))
        return 1;
    cc = integer_non_null(po, f);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_f(po, INVERT_CC(cc))) {
        f->source &= ~RunTime_MaybeNull;
        return 1;
    }
    /* NULL here: it owns nothing, and leaves the order */
    f->source = remove_rtref(f->source);
    n = instance_order(o, slots);
    for (i = k = 0; i < n; i++)
        if (slots[i] != s)
            slots[k++] = slots[i];
    vinfo_setitem(po, o, iINST_SLOTS + s, psyco_vi_Zero());
    instance_set_order(po, o, slots, k);
    return 0;
}

/* o.name = v into slot s of virtual instance 'o', where its dict would
   take it: the value replaces the one it had, or is added after the
   others */
static bool
instance_set(PsycoObject *po, vinfo_t *o, int s, vinfo_t *v)
{
    int slots[INST_SLOTS_MAX], n, i;
    int present = s < instance_nslots(o) ? instance_present(po, o, s) : 0;
    if (present < 0)
        return false;
    need_reference(po, v);
    vinfo_incref(v);
    if (!present) {
        n = instance_order(o, slots);
        slots[n++] = s;
        i = instance_nslots(o);
        if (s >= i) {
            vinfo_array_grow(o, iINST_SLOTS + s + 1);
            for (; i <= s; i++) INST_SLOT(o, i) = psyco_vi_Zero();
        }
        instance_set_order(po, o, slots, n);
    }
    vinfo_setitem(po, o, iINST_SLOTS + s, v);
    return true;
}

/* At a merge point past its cap (dispatcher.c:psyco_forget_values), each
   attribute of virtual instance v known not to be set becomes one that may
   be (RunTime_MaybeNull), which a set one and an unset one both join
   (dispatcher.c:compatible_vinfo), so paths that differ only in which
   attributes they set share a block. Not where the order isn't slot
   order: where the attribute would come in it isn't known. Returns
   whether anything changed. */
DEFINEFN
bool
PsycoInstance_Widen(PsycoObject *po, vinfo_t *v)
{
    int s;
    bool changed = false;
    if (!PsycoInstance_IsVirtual(v) ||
        CompileTime_Get(v->array->items[iINST_ORDER]->source)->value != 0)
        return false;
    for (s = 0; s < instance_nslots(v); s++) {
        vinfo_t *f = INST_SLOT(v, s);
        if (!instance_unset(v, s))
            continue;
        if (f->refcount > 1) {
            f = psyco_vi_Zero();
            vinfo_setitem(po, v, iINST_SLOTS + s, f);
        }
        psyco_unfix(po, f); /* the fixed 0: run-time, maybe NULL */
        changed = true;
    }
    return changed;
}

/* PyObject_SetAttr on a heap type, specialised on the type behind a guard
   like generic_getattr's: store_kind chooses now what the store calls,
   valid while the type is unchanged. A changed type calls
   cimpl_store_type_changed, which reads tp_setattro again (a __setattr__
   added later). An instance dict store on a class with shared keys
   (keys_inline, which a replay repeats) is inline_store. For a class
   without shared keys, a store into an existing combined dict uses the
   name's hash computed now.
   Respawns: the kind and the type's attribute are read through the log,
   so a replay compiles what the compile did, with a guard of its own, as
   generic_getattr's. */
static bool
heap_setattr(PsycoObject *po, vinfo_t *obj, PyTypeObject *tp, PyObject *name,
             vinfo_t *v)
{
    static attr_guard_t respawn_guard; /* written for trashed code only */
    struct {
        void *kind; /* store_kind's */
        PyObject *descr;
    } seen;
    void *kind;
    PyObject *descr;
    attr_guard_t *guard;
    vinfo_t *vd, *vv, *r;
    condition_code_t cc;
    int slot = -1; /* a virtual instance's, where it takes the value */
    enable_version_tag(tp);
    seen.kind = store_kind(tp, name);
    seen.descr = _PyType_Lookup(tp, name); /* borrowed */
    LE_LOG_READ(po, seen, type_witness(tp));
    kind = seen.kind;
    descr = seen.descr;
    if (is_respawning(po))
        guard = &respawn_guard;
    else {
        guard = store_guard(tp, name, kind, true);
        if (guard == NULL)
            OUT_OF_MEMORY();
        if (kind == SLOT_KIND(descr))
            /* held, so that its address names it while a guard of that
               kind can be repaired */
            psyco_owner_pin(descr);
        /* the guard takes the state store_kind saw */
        store_guard_set(guard, tp);
    }
    /* a virtual instance takes the value where its dict would */
    if (PsycoInstance_IsVirtual(obj)) {
        slot = v != NULL && kind == (void *)cimpl_instance_dict_set
                   ? instance_takes(po, obj, name, v)
                   : -1;
        if (slot == -2 || (slot == -1 && !compute_vinfo(obj, po)))
            return false;
    }
    /* a compact instance's slot is written in place, where it has one for
       the name: with a value that is compact or real */
    if (PsycoInstance_IsCompact(obj)) {
        le_layout_t *l;
        slot = v != NULL && kind == (void *)cimpl_instance_dict_set
                   ? layout_find(tp, name)
                   : -1;
        LE_LOG_READ(po, slot, 0);
        if (slot >= 0) {
            int known = compact_layout(po, obj, &l);
            if (known < 0)
                return false;
            if (known == 0 || slot >= l->nslots)
                slot = -1;
        }
        if (slot < 0 && !compute_vinfo(obj, po))
            return false;
        if (slot >= 0 && PsycoInstance_IsVirtual(v) &&
            !instance_compact(po, v))
            return false;
        if (slot >= 0 && PsycoList_IsVirtual(v) && !PsycoList_Compact(po, v))
            return false;
        if (slot >= 0 && PsycoTuple_IsPlain(v) && !tuple_compact(po, v))
            return false;
    }
    /* making a virtual value can collect garbage and so run any code: do it
       before the guard, and before the inline store's checks. An int or a
       float, which a compact slot may take unboxed, is made later if at
       all: making one never collects. */
    if (v != NULL && !PsycoInstance_IsVirtual(obj) &&
        !(PsycoInstance_IsCompact(obj) &&
          (PsycoInstance_IsCompact(v) || boxes_without_gc(v))) &&
        !compute_vinfo(v, po))
        return false;
    cc = type_changed(po, tp, guard);
    if (cc == CC_ERROR)
        return false;
    if (runtime_condition_f(po, cc)) {
        r = psyco_generic_call(po, cimpl_store_type_changed, CfCommonIntZeroOk,
                               v ? "vlv" : "vll", obj, (long)name, v);
        return r != NULL;
    }
    if (PsycoInstance_IsVirtual(obj))
        return instance_set(po, obj, slot, v);
    if (PsycoInstance_IsCompact(obj))
        return compact_store(po, obj, name, slot, v) == 0;
    if (kind == SLOT_KIND(descr)) {
        /* a deletion is CPython's, for its error */
        if (v == NULL)
            r = psyco_generic_call(po, PyObject_GenericSetAttr,
                                   CfCommonIntZeroOk, "vll", obj, (long)name,
                                   0L);
        else
            r = slot_store(po, obj, slot_member(tp, descr)->offset, v);
        return r != NULL;
    }
    if (kind != (void *)cimpl_instance_dict_set) {
        r = Psyco_META3(po, kind, CfCommonIntZeroOk, v ? "vlv" : "vll", obj,
                        (long)name, v);
        return r != NULL;
    }

    if (has_managed_values(tp)) {
        if (v == NULL)
            goto dict_set;
        return inline_store(po, obj, tp, v, store_cache(tp, name), false);
    }
    if (v != NULL && keys_inline(po, tp))
        return inline_store(po, obj, tp, v, store_cache(tp, name), false);
    if (v != NULL) {
        vd = psyco_get_field_offset(po, obj, INSTANCE_dict, tp->tp_dictoffset);
        if (vd == NULL)
            return false;
        cc = integer_non_null(po, vd);
        if (cc == CC_ERROR || !runtime_condition_t(po, cc)) {
            vinfo_decref(vd, po);
            if (cc == CC_ERROR)
                return false;
            goto dict_set; /* no dict yet */
        }
        vv = psyco_get_field(po, vd, DICT_ma_values);
        if (vv == NULL) {
            vinfo_decref(vd, po);
            return false;
        }
        cc = integer_NON_NULL(po, vv); /* consumes vv */
        if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
            vinfo_decref(vd, po);
            if (cc == CC_ERROR)
                return false;
            goto dict_set; /* a split dict on old keys */
        }
        r = psyco_generic_call(po, cimpl_dict_set_known, CfCommonIntZeroOk,
                               "vlvl", vd, (long)name, v,
                               (long)PyObject_Hash(name));
        vinfo_decref(vd, po);
        return r != NULL;
    }
dict_set:
    r = psyco_generic_call(po, cimpl_instance_dict_set, CfCommonIntZeroOk,
                           v ? "vlv" : "vll", obj, (long)name, v);
    return r != NULL;
}

/*** Virtual instances (psyco_computed_instance) ***/

/* a plain class with no __slots__, made by a class statement: its
   instances' layout, as type_new gives it, and its dealloc */
static PyTypeObject *plain_class;

/* The facts about class tp that a virtual instance of it relies on
   (Psyco_TemplateGuard): its instances are laid out as a plain class's
   and freed by its dealloc, as is every class in its MRO but object, so
   making one real is the allocation and its attributes, and dropping one
   unmade runs no other C; attribute access is the generic one, which
   compiled loads and stores do; no finaliser or __del__ would run when it
   dies; its attributes live where heap_setattr stores them; and its
   instances can be made (not abstract). */
DEFINEFN
bool
PsycoInstance_TemplateOk(PyTypeObject *tp)
{
    const unsigned long layout = 0
#ifdef Py_TPFLAGS_MANAGED_DICT
                                 | Py_TPFLAGS_MANAGED_DICT
#endif
#ifdef Py_TPFLAGS_INLINE_VALUES
                                 | Py_TPFLAGS_INLINE_VALUES
#endif
#ifdef Py_TPFLAGS_MANAGED_WEAKREF
                                 | Py_TPFLAGS_MANAGED_WEAKREF
#endif
                                 | Py_TPFLAGS_HAVE_GC;
    PyTypeObject *p = plain_class;
    Py_ssize_t i;
    if (p == NULL || !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        (tp->tp_flags & Py_TPFLAGS_IS_ABSTRACT) ||
        tp->tp_basicsize != p->tp_basicsize || tp->tp_itemsize != 0 ||
        tp->tp_dictoffset != p->tp_dictoffset ||
        tp->tp_weaklistoffset != p->tp_weaklistoffset ||
        (tp->tp_flags & layout) != (p->tp_flags & layout) ||
        tp->tp_alloc != p->tp_alloc || tp->tp_free != p->tp_free ||
        tp->tp_getattro != PyObject_GenericGetAttr ||
        tp->tp_setattro != PyObject_GenericSetAttr ||
        tp->tp_finalize != NULL || tp->tp_del != NULL ||
        !(tp->tp_dictoffset > 0 || has_managed_values(tp)) ||
        tp->tp_mro == NULL || !PyTuple_Check(tp->tp_mro))
        return false;
    for (i = 0; i < PyTuple_GET_SIZE(tp->tp_mro); i++) {
        PyTypeObject *b = (PyTypeObject *)PyTuple_GET_ITEM(tp->tp_mro, i);
        if (b != &PyBaseObject_Type &&
            (!PyType_Check(b) || !(b->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
             b->tp_dealloc != p->tp_dealloc))
            return false;
    }
    return true;
}

DEFINEFN
int
PsycoInstance_New(PsycoObject *po, PyTypeObject *tp, psyco_template_t *t,
                  vinfo_t **out)
{
    vinfo_t *v;
    int r = Psyco_TemplateGuard(po, tp, t);
    if (r <= 0)
        return r;
    v = vinfo_new(VirtualTime_New(&psyco_computed_instance));
    v->array = array_new(iINST_SLOTS);
    Py_INCREF(tp);
    v->array->items[iOB_TYPE] = vinfo_new(
        CompileTime_NewSk(sk_new((long)tp, SkFlagPyObj | SkFlagFixed)));
    v->array->items[iINST_ADDRESS] = psyco_vi_Zero();
    v->array->items[iINST_ORDER] =
        vinfo_new(CompileTime_NewSk(sk_new(0, SkFlagFixed)));
    po->pr.instances = 1;
    *out = v;
    return 1;
}

/* the store of a value into a new instance's own storage, as
   heap_setattr's into its dict: no Python ran since the store into the
   virtual instance, whose guard found the class gave no data descriptor
   for the name */
static bool
instance_store_made(PsycoObject *po, vinfo_t *obj, PyTypeObject *tp,
                    PyObject *name, vinfo_t *v)
{
    if (has_managed_values(tp) || keys_inline(po, tp))
        return inline_store(po, obj, tp, v, store_cache(tp, name), true);
    return psyco_generic_call(po, cimpl_instance_dict_set,
                              CfCommonIntZeroOk | CfNoPython, "vlv", obj,
                              (long)name, v) != NULL;
}

/* while the loop-head rules run (PsycoInstance_LoopHead,
   PsycoCompact_SettleAtHead) */
static bool at_loop_head = false;

/* the reserved address, while the instance stays virtual; where no slot is
   free (on that path), or none can be taken, the instance made real */
DEFINEFN
vinfo_t *
PsycoInstance_Address(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *a = v->array->items[iINST_ADDRESS];
    condition_code_t cc;
    if (is_runtime(a->source))
        return a;
    if (le_slots_ready()) {
        PyTypeObject *tp = instance_type(v);
        psyco_owner_pin((PyObject *)tp);
        a = psyco_generic_call(po, le_slot_reserve,
                               CfReturnTypePtr | CfNoPython, "l", (long)tp);
        if (a == NULL)
            return NULL;
        cc = integer_non_null(po, a);
        if (cc == CC_ERROR) {
            vinfo_decref(a, po);
            return NULL;
        }
        if (runtime_condition_t(po, cc)) {
            a->source = add_rtref(a->source);
            vinfo_setitem(po, v, iINST_ADDRESS, a);
            return a;
        }
        vinfo_decref(a, po);
    }
    return compute_vinfo(v, po) ? v : NULL;
}

/* the store of a value that may be NULL: none then */
static int
cimpl_instance_store_present(PyObject *obj, PyObject *name, PyObject *value)
{
    return value != NULL ? cimpl_instance_dict_set(obj, name, value) : 0;
}

/* made real: the allocation type_call made, at the address id() gave if
   it was asked, then the attributes in the order they were set; it then
   has the class as its known type, as a promoted one (forgotten after a
   call that may assign __class__) */
static bool
compute_instance(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = instance_type(v);
    int slots[INST_SLOTS_MAX], i, n = instance_order(v, slots);
    vinfo_t *address = v->array->items[iINST_ADDRESS];
    vinfo_t *newobj;
    bool has_id = is_runtime(address->source);
    psyco_owner_pin((PyObject *)tp);
    if (has_id) {
        /* the call takes the placeholder's reference; its id ints hold
           the address as a word */
        extra_assert(has_rtref(address->source));
        address->source = remove_rtref(address->source);
        newobj = psyco_generic_call(po, le_slot_made_at,
                                    CfCommonNewRefPyObject | CfNoPython, "lv",
                                    (long)tp, address);
    }
    else
        newobj = psyco_generic_call(po, psyco_object_new_checked,
                                    CfCommonNewRefPyObject | CfNoPython, "l",
                                    (long)tp);
    if (newobj == NULL)
        return false;
    for (i = 0; i < n; i++) {
        vinfo_t *f = INST_SLOT(v, slots[i]);
        PyObject *name = layout_name(tp, slots[i]);
        bool ok = compute_vinfo(f, po);
        if (ok && is_maybe_null(f->source))
            ok = psyco_generic_call(po, cimpl_instance_store_present,
                                    CfCommonIntZeroOk | CfNoPython, "vlv",
                                    newobj, (long)name, f) != NULL;
        else if (ok)
            ok = instance_store_made(po, newobj, tp, name, f);
        if (!ok) {
            vinfo_decref(newobj, po);
            return false;
        }
    }
    vinfo_array_shrink(po, v, iOB_TYPE);
    vinfo_move(po, v, newobj);
    Py_INCREF(tp);
    vinfo_setitem(po, v, iOB_TYPE,
                  vinfo_new(CompileTime_NewSk(sk_new((long)tp, SkFlagPyObj))));
    if (has_id)
        PsycoLong_IdsOwnerReal(po, &po->vlocals, v, 0);
    return true;
}

static PyTypeObject *
compact_type(vinfo_t *v);

/* whether compact instance v's block is laid out by its own code
   (compact.h:le_block_ops_t), which C code makes real as it needs it */
static bool
compact_own_layout(vinfo_t *v)
{
    PyTypeObject *tp = compact_type(v);
    return tp != NULL && le_compact_type_own(tp);
}

/* every virtual or compact instance in 'a' made real, but blocks laid out
   by their own code, which set *kept; *made counts those made */
static bool
instances_walk(PsycoObject *po, vinfo_array_t *a, int depth, int *made,
               bool *kept)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (PsycoInstance_IsCompact(v) && compact_own_layout(v)) {
            *kept = true;
            continue;
        }
        if (PsycoInstance_IsVirtual(v) || PsycoInstance_IsCompact(v) ||
            PsycoDict_IsShaped(v)) {
            if (!compute_vinfo(v, po))
                return false;
            (*made)++;
        }
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END) {
            if (!instances_walk(po, v->array, depth + 1, made, kept))
                return false;
        }
    }
    return true;
}

/* block, as its last holder in the compiler goes: its stack word and
   callee-saved register zeroed, where nothing else holds it */
static void
block_release(PsycoObject *po, vinfo_t *block)
{
    if (po != NULL && block->refcount == 1 && is_runtime(block->source))
        psyco_stack_word_clear(po, block);
    vinfo_decref(block, po);
}

/* the blocks noted in pr.dropped forgotten, to be freed later */
static void
drop_notes(PsycoObject *po)
{
    while (po->pr.ndropped > 0)
        block_release(po, po->pr.dropped[--po->pr.ndropped]);
}

DEFINEFN
bool
PsycoInstance_MakeReal(PsycoObject *po)
{
    int made = 0;
    bool kept = false;
    if (!po->pr.instances)
        return true;
    po->pr.instances = 0;
    /* then no block made real can be read again (compact.c), decided by
       what was made, so that a replay, which may start unsure, emits the
       same; the forget may free the blocks noted. A block left compact
       keeps the frame unsure, as a replay would be. */
    if (!instances_walk(po, &po->vlocals, 0, &made, &kept))
        return false;
    po->pr.instances = kept;
    if (made == 0)
        return true;
    drop_notes(po);
    return psyco_generic_call(po, le_compact_forget, CfNoReturnValue, "") !=
           NULL;
}

/*** Compact instances (psyco_compact_instance) ***/

#if LE_MANAGED_VALUES
static void
values_add_order(PyObject **values, Py_ssize_t ix);
#endif

/* run-time word v, borrowed, as a reference of its own */
static void
own_reference(PsycoObject *po, vinfo_t *v)
{
    v->source = remove_rtref(v->source);
    need_reference(po, v);
}

#define COMPACT_word FMUT(DEF_ARRAY(long, 0))
#define COMPACT_HEAD offsetof(le_compact_t, head)
/* the head's low half: the layout, or the real object tagged */
#define COMPACT_dword FMUT(DEF_ARRAY(unsigned int, 0))
/* the head's high half, which holds its flags */
#define COMPACT_FLAGS_HALF (COMPACT_HEAD + 4)
#define LAYOUT_word FMUT(DEF_ARRAY(long, 0))
#define LAYOUT_TP offsetof(le_layout_t, tp)
#define LAYOUT_NSLOTS offsetof(le_layout_t, nslots)
#define COMPACT_SLOT(s) \
    ((long)offsetof(le_compact_t, slots) + (long)(s) * (long)sizeof(uintptr_t))

DEFINEFN
bool
PsycoInstance_IsCompact(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_compact_instance);
}

/* the class of compact instance v, or NULL where it is run-time */
static PyTypeObject *
compact_type(vinfo_t *v)
{
    vinfo_t *t = v->array->items[iOB_TYPE];
    return is_compiletime(t->source)
               ? (PyTypeObject *)CompileTime_Get(t->source)->value
               : NULL;
}

/*** Regions (compact.h: le_compact_seq) ***/

/* A frame's mark (LOC_REGION) before it has made or been given back a
   block: no block its thread has made yet is its, so the mark is read only
   where it first makes one (region_mark), or a callee's is taken with the
   compact instance it returns (PsycoRegion_Adopt). A return with the mark
   still this frees nothing, so tests nothing. */
static source_virtual_t psyco_region_unmarked;

static vinfo_t *
region_seq(PsycoObject *po)
{
    vinfo_t *addr = vinfo_new(CompileTime_New((long)&le_compact_seq));
    vinfo_t *seq =
        psyco_get_field_offset(po, addr, FMUT(DEF_ARRAY(long, 0)), 0);
    vinfo_decref(addr, po);
    return seq;
}

static bool
compute_region_mark(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *seq = region_seq(po);
    if (seq == NULL)
        return false;
    vinfo_move(po, v, seq);
    return true;
}

static bool
region_unmarked(vinfo_t *v)
{
    return v != NULL && v->source == VirtualTime_New(&psyco_region_unmarked);
}

DEFINEFN
vinfo_t *
PsycoRegion_New(void)
{
    return vinfo_new(VirtualTime_New(&psyco_region_unmarked));
}

/* the mark of the region this frame's blocks go to: its own, or, where
   it was given compact instances, that of the nearest frame it is inlined
   in that has one; NULL if none has, the region then a caller's */
static vinfo_t **
region_slot(PsycoObject *po)
{
    int level;
    vinfo_t **slot = NULL;
    for (level = po->pr.inline_depth; level >= 0; level--) {
        slot = &psyco_level_vlocals(po, level)[INDEX_LOC_REGION];
        if (*slot != NULL)
            break;
    }
    return slot;
}

/* how deep reaches() looks */
#define REACH_DEPTH 32

static bool
reaches(vinfo_t *from, vinfo_t *v, int depth)
{
    int i;
    if (from == v)
        return true;
    if (from == NULL || depth == REACH_DEPTH)
        return false;
    for (i = 0; i < from->array->count; i++)
        if (reaches(from->array->items[i], v, depth + 1))
            return true;
    return false;
}

/* The mark of the region a block made of virtual instance v goes to:
   that of the frame that made v, which is the outermost of the inlined
   levels whose own values reach it, or the nearest one it is inlined in
   that has a mark. Where none is found, the machine frame's. */
static vinfo_t **
region_slot_of(PsycoObject *po, vinfo_t *v)
{
    int level, owner = 0, i;
    vinfo_t **slot = NULL;
    for (level = 0; level <= po->pr.inline_depth; level++) {
        vinfo_t **items = psyco_level_vlocals(po, level);
        int n = psyco_level_vlocals_count(po, level);
        for (i = 0; i < n; i++)
            if (i != INDEX_LOC_INLINING && reaches(items[i], v, 0))
                break;
        if (i < n)
            break;
    }
    if (level <= po->pr.inline_depth)
        owner = level;
    for (level = owner; level >= 0; level--) {
        slot = &psyco_level_vlocals(po, level)[INDEX_LOC_REGION];
        if (*slot != NULL)
            break;
    }
    return slot;
}

/* before a block of v is made: the mark of its region read, if not yet */
static bool
region_mark(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *m = *(v != NULL ? region_slot_of(po, v) : region_slot(po));
    return !region_unmarked(m) || compute_vinfo(m, po);
}

DEFINEFN
bool
PsycoRegion_MarkFor(PsycoObject *po, vinfo_t *v)
{
    return region_mark(po, v);
}

DEFINEFN
vinfo_t *
PsycoRegion_Mark(PsycoObject *po)
{
    vinfo_t *m = *region_slot(po);
    if (m == NULL || !region_mark(po, NULL))
        return NULL;
    return m;
}

DEFINEFN
void
PsycoRegion_Adopt(PsycoObject *po, vinfo_t *vmark)
{
    vinfo_t **slot = region_slot(po);
    if (region_unmarked(*slot)) {
        vinfo_decref(*slot, po);
        *slot = vmark;
    }
    else
        vinfo_decref(vmark, po);
}

/* whether v holds a compact instance, or a virtual one, which may become
   a block of the region of the frame that made it ('virtuals') */
static bool
has_compact(vinfo_t *v, int depth, bool virtuals)
{
    int i;
    if (v == NULL)
        return false;
    if (PsycoInstance_IsCompact(v) ||
        (virtuals && (PsycoInstance_IsVirtual(v) || PsycoList_IsVirtual(v))))
        return true;
    if (depth < NESTED_WEIGHT_END)
        for (i = 0; i < v->array->count; i++)
            if (has_compact(v->array->items[i], depth + 1, virtuals))
                return true;
    return false;
}

DEFINEFN
bool
PsycoInstance_Shared(vinfo_array_t *a)
{
    int i;
    for (i = 0; i < a->count; i++)
        if (has_compact(a->items[i], 0, true))
            return true;
    return false;
}

static bool
region_free(PsycoObject *po, vinfo_t *m)
{
    vinfo_t *seq;
    condition_code_t cc;
    if (m == NULL || region_unmarked(m))
        return true;
    /* the blocks noted may be among those freed */
    drop_notes(po);
    seq = region_seq(po);
    if (seq == NULL)
        return false;
    cc = integer_cmp(po, seq, m, Py_NE);
    vinfo_decref(seq, po);
    if (cc == CC_ERROR)
        return false;
    /* a decref of what the blocks hold, where one may run anyway */
    return !runtime_condition_f(po, cc) ||
           psyco_generic_call(po, le_compact_region_free,
                              CfNoReturnValue | CfNoPython, "v", m) != NULL;
}

DEFINEFN
bool
PsycoRegion_Free(PsycoObject *po)
{
    return region_free(po, *region_slot(po));
}

DEFINEFN
bool
PsycoRegion_Leave(PsycoObject *po, vinfo_t *vmark, vinfo_t *result)
{
    if (result != NULL && has_compact(result, 0, false)) {
        if (region_unmarked(vmark))
            vinfo_decref(vmark, po);
        else
            PsycoRegion_Adopt(po, vmark);
        return true;
    }
    if (!region_free(po, vmark)) {
        vinfo_decref(vmark, po);
        return false;
    }
    vinfo_decref(vmark, po);
    return true;
}

DEFINEFN
int
PsycoInstance_ReturnCompact(PsycoObject *po, vinfo_t *v)
{
    vinfo_array_t *a;
    int r;
    a = array_new(1);
    vinfo_incref(v);
    a->items[0] = v;
    r = PsycoInstance_MakeCompact(po, a);
    array_delete(a, po);
    return r;
}

/* A new block of 'layout', its slots filled from 'fields', borrowed, in
   compiled code: the slots in 'compact_mask' take compact blocks, tagged
   and counted, the other slots of kind LE_SLOT_OBJECT real objects, a
   reference each, the rest raw words or nothing (NULL: 0, or a constant
   the layout holds). Where the layout keeps an address, 'reserved' is its
   placeholder, whose reference the block takes, or NULL until id() takes
   one. NULL with an exception set. */
static vinfo_t *
compact_make(PsycoObject *po, le_layout_t *layout, long compact_mask,
             vinfo_array_t *fields, vinfo_t *reserved)
{
    vinfo_t *block = psyco_compact_new(po, layout), *w;
    long s;
    bool ok = true;
    if (runtime_condition_f(po, CC_E)) {
        vinfo_decref(block, po);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return NULL;
    }
    if (reserved != NULL)
        ok = psyco_put_field_offset(po, block, COMPACT_word,
                                    COMPACT_SLOT(layout->nslots), reserved);
    for (s = 0; ok && s < layout->nslots; s++) {
        vinfo_t *f = fields->items[s];
        if (f == NULL)
            continue;
        if ((compact_mask >> s) & 1) {
            w = integer_add_i(po, f, LE_COMPACT_TAG, true);
            ok = w != NULL && PsycoCompact_Link(po, w) &&
                 psyco_put_field_offset(po, block, COMPACT_word,
                                        COMPACT_SLOT(s), w);
            vinfo_xdecref(w, po);
            continue;
        }
        if (layout->kinds[s] == LE_SLOT_OBJECT) {
            vinfo_incref(f);
            consume_reference(po, f);
            ok = psyco_put_field_offset(po, block, COMPACT_word,
                                        COMPACT_SLOT(s), f);
            vinfo_decref(f, po);
            continue;
        }
        if (is_compiletime(f->source) &&
            CompileTime_Get(f->source)->value == 0)
            continue; /* the slot is 0 already */
        ok = psyco_put_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s),
                                    f);
    }
    if (!ok) {
        vinfo_decref(block, po);
        return NULL;
    }
    return block;
}

/* a virtual int or float read from a raw slot has one item more, known:
   PsycoObject_Is compares two of them by value, as both would be the
   same object in CPython where they are read from the same attribute */
#define iLONG_RAW LONG_TOTAL
#define iFLOAT_RAW FLOAT_TOTAL

static bool
read_raw(vinfo_t *v)
{
    int i;
    if (v->source == VirtualTime_New(&psyco_computed_long))
        i = iLONG_RAW;
    else if (v->source == VirtualTime_New(&psyco_computed_float))
        i = iFLOAT_RAW;
    else
        return false;
    return v->array->count > i && v->array->items[i] != NULL;
}

/* whether value v is an int or a float that making real allocates
   without collecting (neither is tracked by gc) */
static bool
boxes_without_gc(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_computed_long) ||
           v->source == VirtualTime_New(&psyco_computed_float);
}

/* The kind of slot (LE_SLOT_...) value v is stored in, with the word that
   stores it, a new reference in *pw, for LE_SLOT_INT and LE_SLOT_FLOAT:
   a virtual int's word, a constant int CPython caches, or a float's
   double, read from a run-time float (as the float's own slot is). Any
   other value is LE_SLOT_OBJECT, *pw NULL. */
static int
slot_kind(PsycoObject *po, vinfo_t *v, vinfo_t **pw)
{
    *pw = NULL;
    if (v->source == VirtualTime_New(&psyco_computed_long)) {
        *pw = vinfo_getitem(v, iLONG_VALUE);
        if (*pw == NULL)
            return LE_SLOT_OBJECT;
        vinfo_incref(*pw);
        return LE_SLOT_INT;
    }
    if (v->source == VirtualTime_New(&psyco_computed_bool)) {
        vinfo_t *w = vinfo_getitem(v, iLONG_VALUE);
        if (w == NULL || !is_compiletime(w->source))
            return LE_SLOT_OBJECT;
        return CompileTime_Get(w->source)->value ? LE_SLOT_TRUE
                                                 : LE_SLOT_FALSE;
    }
    if (v->source == VirtualTime_New(&psyco_computed_float) ||
        (is_runtime(v->source) && Psyco_KnownType(v) == &PyFloat_Type)) {
        *pw = PsycoFloat_AS_DOUBLE(po, v);
        if (*pw == NULL)
            return LE_SLOT_OBJECT;
        vinfo_incref(*pw);
        return LE_SLOT_FLOAT;
    }
    if (is_compiletime(v->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(v->source)->value;
        if (o == Py_None)
            return LE_SLOT_NONE;
        if (o == Py_True)
            return LE_SLOT_TRUE;
        if (o == Py_False)
            return LE_SLOT_FALSE;
        if (o != NULL && PyLong_CheckExact(o)) {
            /* only an int CPython caches: boxing its word again gives
               this object back, where a constant stored twice is one
               object in CPython */
            int overflow;
            long x = PyLong_AsLongAndOverflow(o, &overflow);
            if (overflow == 0 && !(x == -1 && PyErr_Occurred())) {
                PyObject *box = PyLong_FromLong(x);
                bool cached = box == o;
                Py_XDECREF(box);
                PyErr_Clear();
                if (cached) {
                    *pw = vinfo_new(CompileTime_New(x));
                    return LE_SLOT_INT;
                }
            }
            PyErr_Clear();
        }
        /* a float constant is never cached, so it is kept as the object */
    }
    return LE_SLOT_OBJECT;
}

/* The values in 'fields' of kind LE_SLOT_OBJECT, each made ready for a
   block (PsycoCompact_Ready) in turn, as a block stores them: a compact's
   block, its bit set in *mask, or the real object. Read only once all are
   ready, because making one real may make real one before it. */
static bool
fields_blocks(PsycoObject *po, vinfo_array_t *fields, unsigned char *kinds,
              long *mask)
{
    int s;
    for (s = 0; s < fields->count; s++) {
        vinfo_t *f = fields->items[s];
        if (kinds[s] != LE_SLOT_OBJECT)
            continue;
        if (PsycoInstance_IsCompact(f)) {
            *mask |= 1L << s;
            fields->items[s] = f->array->items[iCOMPACT_BLOCK];
            vinfo_incref(fields->items[s]);
            vinfo_decref(f, po);
        }
        else if (!compute_vinfo(f, po))
            return false;
    }
    return true;
}

/* Virtual instance v made compact, with every virtual instance it holds;
   one whose address id() took keeps it, its block holding the
   placeholder. An int, a float, None, True or False is kept in its slot's
   own kind (slot_kind); other virtual values are made real, boxed, for
   now: a virtual value of another kind could be stored as its parts. */
static bool
instance_compact(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = instance_type(v);
    int s, nset = instance_nslots(v), n = nset;
    long mask = 0;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    vinfo_array_t *fields;
    vinfo_t *block, *address = v->array->items[iINST_ADDRESS];
    le_layout_t *layout;
    bool has_address = is_runtime(address->source);
    if (!region_mark(po, v))
        return false;
    /* an instance with no attribute set yet, given to its __init__ where
       that isn't inlined, has a slot for each attribute the class has, for
       the callee to set in place. The class's layout grows as code runs:
       a replay makes the block its compile made. */
    for (s = 0; s < nset && instance_unset(v, s); s++);
    if (s == nset) {
        n = layout_count(tp);
        LE_LOG_READ(po, n, 0);
        if (n < nset)
            n = nset;
    }
    fields = array_new(n);
    for (s = 0; s < n; s++) {
        vinfo_t *f, *w;
        int present = s < nset ? instance_present(po, v, s) : 0;
        if (present < 0)
            goto fail;
        if (present == 0) {
            kinds[s] = LE_SLOT_UNSET;
            fields->items[s] = psyco_vi_Zero();
            continue;
        }
        f = INST_SLOT(v, s);
        kinds[s] = (unsigned char)slot_kind(po, f, &w);
        if (kinds[s] != LE_SLOT_OBJECT) {
            fields->items[s] = w; /* NULL for a constant */
            continue;
        }
        if (!PsycoCompact_Ready(po, f))
            goto fail;
        vinfo_incref(f);
        fields->items[s] = f;
    }
    if (!fields_blocks(po, fields, kinds, &mask))
        goto fail;
    layout = le_layout(
        tp, n, CompileTime_Get(v->array->items[iINST_ORDER]->source)->value,
        kinds);
    if (layout == NULL)
        OUT_OF_MEMORY();
    /* a word for the address where id() was taken, of this instance or
       of another of its class: tested as it is made, but at a loop head,
       where no run-time condition may be (no replay goes past it), as it
       is now */
    if (has_address || (at_loop_head && layout->id_taken))
        layout = le_layout_reserved(layout);
    else if (!at_loop_head) {
        condition_code_t cc = psyco_int32_nonzero_at(po, &layout->id_taken);
        if (cc == CC_ERROR) {
            array_delete(fields, po);
            return false;
        }
        if (runtime_condition_f(po, cc))
            layout = le_layout_reserved(layout);
    }
    if (layout == NULL)
        OUT_OF_MEMORY();
    psyco_owner_pin((PyObject *)tp);
    block =
        compact_make(po, layout, mask, fields, has_address ? address : NULL);
    array_delete(fields, po);
    if (block == NULL)
        return false;
    /* the block has the placeholder's reference; id ints keep the word */
    if (has_address)
        address->source = remove_rtref(address->source);
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_setitem(po, v, iCOMPACT_BLOCK, block);
    vinfo_setitem(
        po, v, iCOMPACT_LAYOUT,
        vinfo_new(CompileTime_NewSk(sk_new((long)layout, SkFlagFixed))));
    vinfo_setitem(po, v, iCOMPACT_MINE,
                  vinfo_new(CompileTime_NewSk(sk_new(1, SkFlagFixed))));
    v->source = VirtualTime_New(&psyco_compact_instance);
    return true;
fail:
    array_delete(fields, po);
    return false;
}

static bool
other_compact(vinfo_array_t *a, vinfo_t *v, PyTypeObject *tp, int depth);

/* whether w is, or holds, a compact instance other than v that may be the
   same block: of class tp, or any where tp or its class is not known */
static bool
other_compact_in(vinfo_t *w, vinfo_t *v, PyTypeObject *tp, int depth)
{
    if (w == NULL || w == v)
        return false;
    if (PsycoInstance_IsCompact(w)) {
        PyTypeObject *wtp = compact_type(w);
        if (tp == NULL || wtp == NULL || wtp == tp)
            return true;
    }
    return w->array != NullArray && depth < NESTED_WEIGHT_END &&
           other_compact(w->array, v, tp, depth + 1);
}

/* whether 'a' holds one. A callee may return the block it was given, as
   another value. */
static bool
other_compact(vinfo_array_t *a, vinfo_t *v, PyTypeObject *tp, int depth)
{
    int i;
    for (i = 0; i < a->count; i++)
        if (other_compact_in(a->items[i], v, tp, depth))
            return true;
    return false;
}

/* whether the frame does: its locals, or the value being returned or
   raised, which is not among them */
static bool
frame_other_compact(PsycoObject *po, vinfo_t *v, PyTypeObject *tp)
{
    return other_compact(&po->vlocals, v, tp, 0) ||
           other_compact_in(po->pr.exc, v, tp, 0) ||
           other_compact_in(po->pr.val, v, tp, 0) ||
           other_compact_in(po->pr.tb, v, tp, 0);
}

/* Virtual tuple v made compact, a block of the layout of its length and
   item kinds, with every virtual instance, list or tuple it holds; real
   where its length has no layout. Items are kept as an instance's slots
   are (slot_kind), but for a NaN, which is kept as an object
   (PsycoCompact_RawKind): a tuple compares its items by identity first. */
static bool
tuple_compact(PsycoObject *po, vinfo_t *v)
{
    int s, n = v->array->count - iTUPLE_OB_ITEM;
    long mask = 0;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    vinfo_array_t *fields;
    vinfo_t *block;
    le_layout_t *layout;
    if (n < 1 || n > LE_LAYOUT_SLOTS_MAX)
        return compute_vinfo(v, po);
    if (!region_mark(po, v))
        return false;
    fields = array_new(n);
    for (s = 0; s < n; s++) {
        vinfo_t *f = PsycoTuple_GET_ITEM(v, s), *w;
        kinds[s] = (unsigned char)slot_kind(po, f, &w);
        if (kinds[s] == LE_SLOT_FLOAT) {
            /* the same word, or an object where it is a NaN */
            int kind;
            vinfo_decref(w, po);
            kind = PsycoCompact_RawKind(po, f, &w);
            if (kind < 0)
                goto fail;
            kinds[s] = (unsigned char)kind;
        }
        if (kinds[s] != LE_SLOT_OBJECT) {
            fields->items[s] = w; /* NULL for a constant */
            continue;
        }
        if (!PsycoCompact_Ready(po, f))
            goto fail;
        vinfo_incref(f);
        fields->items[s] = f;
    }
    if (!fields_blocks(po, fields, kinds, &mask))
        goto fail;
    layout = le_layout(&PyTuple_Type, n, 0, kinds);
    if (layout == NULL)
        OUT_OF_MEMORY();
    block = compact_make(po, layout, mask, fields, NULL);
    array_delete(fields, po);
    if (block == NULL)
        return false;
    PsycoCompact_Become(po, v, block, layout);
    return true;
fail:
    array_delete(fields, po);
    return false;
}

DEFINEFN
bool
PsycoCompact_Settle(PsycoObject *po, vinfo_t *v)
{
    return PsycoTuple_IsPlain(v) ? tuple_compact(po, v) : compute_vinfo(v, po);
}

/* whether the frame or 'args' (or NULL) does: the arguments of a call just
   made, which the frame may hold outside its locals, such as the instance a
   class call made for __init__ */
static bool
other_compact_with(PsycoObject *po, vinfo_array_t *args, vinfo_t *v,
                   PyTypeObject *tp)
{
    return frame_other_compact(po, v, tp) ||
           (args != NULL && other_compact(args, v, tp, 0));
}

static condition_code_t
compact_moved(PsycoObject *po, vinfo_t *obj);
static int
holds_links(PsycoObject *po, vinfo_array_t *a, vinfo_t *skip, int depth);

/* made real (compact.c:le_compact_real); a known class stays known. Where
   the frame, or 'args' (other_compact_with), holds another value that may
   be the same block, that one reads the block again, so the block keeps its
   reference */
static bool
compact_real(PsycoObject *po, vinfo_t *v, vinfo_array_t *args)
{
    PyTypeObject *tp = compact_type(v);
    vinfo_t *block = v->array->items[iCOMPACT_BLOCK], *r;
    long alone = LE_REAL_ALONE;
    if (other_compact_with(po, args, v, tp)) {
#if LE_REALSITES
        r = psyco_generic_call(po, le_compact_real_compiled,
                               CfCommonNewRefPyObject | CfNoPython, "v",
                               block);
#else
        r = psyco_generic_call(po, le_compact_real,
                               CfCommonNewRefPyObject | CfNoPython, "v",
                               block);
#endif
        /* the block keeps its real object's reference for the locals that
           may be it, until none is live (PsycoInstance_Flush), which looks
           only at the locals */
        if (r != NULL && (args == NULL || !other_compact(args, v, tp, 0)) &&
            !other_compact_in(po->pr.exc, v, tp, 0) &&
            !other_compact_in(po->pr.val, v, tp, 0) &&
            !other_compact_in(po->pr.tb, v, tp, 0))
            PsycoInstance_Dropped(po, v);
    }
    else {
        if (other_compact_with(po, args, v, NULL)) {
            /* only lists of raw items among the locals and arguments: none
               refers to a block */
            int links = other_compact_in(po->pr.exc, v, NULL, 0) ||
                                other_compact_in(po->pr.val, v, NULL, 0) ||
                                other_compact_in(po->pr.tb, v, NULL, 0)
                            ? 1
                            : holds_links(po, &po->vlocals, v, 0);
            if (links == 0 && args != NULL)
                links = holds_links(po, args, v, 0);
            if (links < 0)
                return false;
            alone = links ? 0 : LE_REAL_BUT_RAW_LISTS;
        }
        r = psyco_generic_call(po, le_compact_real_own,
                               CfCommonNewRefPyObject | CfNoPython, "vl",
                               block, alone);
    }
    if (r == NULL)
        return false;
    vinfo_array_shrink(po, v, 0);
    vinfo_move(po, v, r);
    if (tp != NULL) {
        Py_INCREF(tp);
        vinfo_setitem(
            po, v, iOB_TYPE,
            vinfo_new(CompileTime_NewSk(sk_new((long)tp, SkFlagPyObj))));
    }
    PsycoLong_IdsOwnerReal(po, &po->vlocals, v, 0);
    return true;
}

static bool
compute_compact(PsycoObject *po, vinfo_t *v)
{
    return compact_real(po, v, NULL);
}

DEFINEFN
vinfo_t *
PsycoInstance_CompactAddress(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *a;
    condition_code_t cc;
    if (!le_slots_ready()) {
        if (!compute_vinfo(v, po))
            return NULL;
        vinfo_incref(v);
        return v;
    }
    a = psyco_generic_call(po, le_compact_address,
                           CfReturnTypePtr | CfNoPython, "v",
                           v->array->items[iCOMPACT_BLOCK]);
    if (a == NULL)
        return NULL;
    cc = integer_non_null(po, a);
    if (cc == CC_ERROR) {
        vinfo_decref(a, po);
        return NULL;
    }
    if (runtime_condition_t(po, cc))
        return a;
    vinfo_decref(a, po);
    if (!compute_vinfo(v, po))
        return NULL;
    vinfo_incref(v);
    return v;
}

/* whether compact instance c is the real object 'obj', which it is once
   C code made it real as obj: its head is obj tagged, with any flags */
static int
cimpl_compact_is(le_compact_t *c, PyObject *obj)
{
    return (c->head & LE_COMPACT_TAG) &&
           LE_COMPACT_POINTER(c->head) == (uintptr_t)obj;
}

/* whether two doubles read from raw slots are the same, bit for bit: a
   NaN is itself */
static int
cimpl_same_double(double a, double b)
{
    return memcmp(&a, &b, sizeof(a)) == 0;
}

/* 'a is b' for a virtual value a and any other value b, where it is known
   without making either real, as making them real would answer it: a
   value of a known type is no value of another; a float is made a new
   object; an int is made the object CPython shares for its value, or a new
   one; a bool is made True or False. Sets *cc and returns true where it is
   known. */
static bool
virtual_is(PsycoObject *po, vinfo_t *a, vinfo_t *b, condition_code_t *cc)
{
    PyTypeObject *ta, *tb;
    vinfo_t *va;
    PyObject *shared;
    if (!is_virtualtime(a->source))
        return false;
    ta = Psyco_KnownType(a);
    tb = psyco_known_NULL(b) ? NULL : Psyco_KnownType(b);
    if (ta != NULL && tb != NULL && ta != tb) {
        *cc = CC_ALWAYS_FALSE;
        return true;
    }
    if (a->source == VirtualTime_New(&psyco_computed_float)) {
        *cc = CC_ALWAYS_FALSE;
        return true;
    }
    if (a->source != VirtualTime_New(&psyco_computed_long) &&
        a->source != VirtualTime_New(&psyco_computed_bool))
        return false;
    va = a->array->items[iLONG_VALUE];
    if (is_compiletime(va->source)) {
        long value = CompileTime_Get(va->source)->value;
        shared = a->source == VirtualTime_New(&psyco_computed_bool)
                     ? (value ? Py_True : Py_False)
                     : PsycoLong_Shared(value);
        if (shared == NULL)
            *cc = CC_ALWAYS_FALSE;
        else if (is_compiletime(b->source))
            *cc = CompileTime_Get(b->source)->value == (long)shared
                      ? CC_ALWAYS_TRUE
                      : CC_ALWAYS_FALSE;
        else if (is_runtime(b->source))
            *cc = integer_cmp_i(po, b, (long)shared, Py_EQ);
        else
            return false;
        return true;
    }
    if (!is_compiletime(b->source) || psyco_known_NULL(b))
        return false;
    shared = (PyObject *)CompileTime_Get(b->source)->value;
    if (a->source == VirtualTime_New(&psyco_computed_bool)) {
        if (shared != Py_True && shared != Py_False)
            return false;
        *cc = integer_cmp_i(po, va, shared == Py_True, Py_EQ);
        return true;
    }
    if (Py_TYPE(shared) != &PyLong_Type)
        return false;
    {
        int overflow;
        long value = PyLong_AsLongAndOverflow(shared, &overflow);
        if (overflow || PsycoLong_Shared(value) != shared)
            *cc = CC_ALWAYS_FALSE;
        else
            *cc = integer_cmp_i(po, va, value, Py_EQ);
    }
    return true;
}

DEFINEFN
condition_code_t
PsycoObject_Is(PsycoObject *po, vinfo_t *a, vinfo_t *b)
{
    vinfo_t *r;
    condition_code_t cc;
    if (read_raw(a) && read_raw(b)) {
        if (a->source != b->source)
            return CC_ALWAYS_FALSE;
        if (a->source == VirtualTime_New(&psyco_computed_long))
            return integer_cmp(po, a->array->items[iLONG_VALUE],
                               b->array->items[iLONG_VALUE], Py_EQ);
        r = psyco_generic_call(
            po, cimpl_same_double, CfPure | CfReturnTypeInt | CfNoPython, "dd",
            a->array->items[iFLOAT_OB_FVAL], b->array->items[iFLOAT_OB_FVAL]);
        if (r == NULL)
            return CC_ERROR;
        cc = integer_non_null(po, r);
        vinfo_decref(r, po);
        return cc;
    }
    if (a == b)
        return CC_ALWAYS_TRUE;
    if (virtual_is(po, a, b, &cc) || virtual_is(po, b, a, &cc))
        return cc;
    if (!PsycoInstance_IsVirtual(a) && !PsycoInstance_IsCompact(a)) {
        vinfo_t *t = a;
        a = b;
        b = t;
    }
    if (!PsycoInstance_IsVirtual(a) && !PsycoInstance_IsCompact(a))
        return integer_cmp(po, a, b, Py_EQ);
    if (a == b)
        return CC_ALWAYS_TRUE;
    /* a virtual instance is not made yet, so it is no other value */
    if (PsycoInstance_IsVirtual(a) || PsycoInstance_IsVirtual(b))
        return CC_ALWAYS_FALSE;
    /* each block is made real as one object of its own */
    if (PsycoInstance_IsCompact(b))
        return integer_cmp(po, a->array->items[iCOMPACT_BLOCK],
                           b->array->items[iCOMPACT_BLOCK], Py_EQ);
    /* a compact instance's class is a heap type, a compact list's list, a
       compact tuple's tuple: None, or any other constant not of that
       type, is never it */
    if (is_compiletime(b->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(b->source)->value;
        PyTypeObject *tp = compact_type(a);
        if (o == NULL ||
            (tp != NULL ? Py_TYPE(o) != tp
                        : !(Py_TYPE(o)->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
                              Py_TYPE(o) != &PyList_Type &&
                              Py_TYPE(o) != &PyTuple_Type))
            return CC_ALWAYS_FALSE;
    }
    r = psyco_generic_call(po, cimpl_compact_is,
                           CfReturnTypeInt | CfNoPython | CfNoBlock, "vv",
                           a->array->items[iCOMPACT_BLOCK], b);
    if (r == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, r);
    vinfo_decref(r, po);
    return cc;
}

/* made real from a compiled frame's map, as a frame read finds it while
   the frame is in a compiled call (Python/frames.c:slot_locals) */
static PyObject *
direct_compute_compact(vinfo_t *v, char *data)
{
    return le_compact_real((le_compact_t *)direct_read_vinfo(
        v->array->items[iCOMPACT_BLOCK], data));
}

/* every virtual instance in 'a' made compact (instance_compact); *held
   is set where a compact instance is left in it */
static bool
compact_walk(PsycoObject *po, vinfo_array_t *a, int depth, bool *held)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (PsycoInstance_IsVirtual(v) && !instance_compact(po, v))
            return false;
        /* a shaped dict has no compact form yet */
        if (PsycoDict_IsShaped(v) && !compute_vinfo(v, po))
            return false;
        if (PsycoInstance_IsCompact(v))
            *held = true;
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END &&
                 !compact_walk(po, v->array, depth + 1, held))
            return false;
    }
    return true;
}

DEFINEFN
int
PsycoInstance_MakeCompact(PsycoObject *po, vinfo_array_t *a)
{
    bool held = false;
    /* walked even where no instance is thought live: 'a' may be values
       outside the locals, which PsycoInstance_MakeReal didn't reach */
    if (!compact_walk(po, a, 0, &held))
        return -1;
    if (held)
        po->pr.instances = 1;
    return held;
}

static bool
compact_mine(vinfo_t *v)
{
    return v->array->count > iCOMPACT_MINE &&
           v->array->items[iCOMPACT_MINE] != NULL;
}

/* the blocks of the compact instances in 'a' into out[n...], up to 'max',
   those this frame made only where 'mine'; the new n */
static int
hold_walk(vinfo_array_t *a, int depth, bool mine, vinfo_t **out, int n,
          int max)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (PsycoInstance_IsCompact(v)) {
            if (!mine || compact_mine(v)) {
                if (n < max)
                    out[n] = v->array->items[iCOMPACT_BLOCK];
                n++;
            }
        }
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END)
            n = hold_walk(v->array, depth + 1, mine, out, n, max);
    }
    return n;
}

/* PsycoInstance_HoldsLinks of the compact instances in 'a' but 'skip': 0
   where each is a list of raw items this frame made, with its head still
   the layout last checked; 1 for any other; -1 on an error */
static int
holds_links(PsycoObject *po, vinfo_array_t *a, vinfo_t *skip, int depth)
{
    int i, r;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL || v == skip)
            continue;
        if (PsycoInstance_IsCompact(v)) {
            vinfo_t *vl = v->array->items[iCOMPACT_LAYOUT];
            int kind;
            condition_code_t cc;
            if (compact_type(v) != &PyList_Type || !compact_mine(v) ||
                !is_compiletime(vl->source))
                return 1;
            kind = LE_LIST_KIND(
                (le_layout_t *)CompileTime_Get(vl->source)->value);
            if (kind == LE_LIST_OBJECT ||
                LE_LIST_REPEATED(kind) == LE_SLOT_OBJECT)
                return 1;
            cc = compact_moved(po, v);
            if (cc == CC_ERROR)
                return -1;
            if (runtime_condition_f(po, cc))
                return 1;
        }
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END) {
            r = holds_links(po, v->array, skip, depth + 1);
            if (r != 0)
                return r;
        }
    }
    return 0;
}

DEFINEFN
int
PsycoInstance_HoldsLinks(PsycoObject *po, vinfo_array_t *args)
{
    if (other_compact(args, NULL, NULL, 0))
        return 1;
    return holds_links(po, &po->vlocals, NULL, 0);
}

/* the blocks of the frame's values and of 'args', those it made only where
   'mine' */
static vinfo_array_t *
hold_blocks(PsycoObject *po, vinfo_array_t *args, bool mine)
{
    int n = hold_walk(&po->vlocals, 0, mine, NULL, 0, 0) +
            hold_walk(args, 0, mine, NULL, 0, 0);
    vinfo_array_t *blocks = array_new(n);
    int i;
    hold_walk(args, 0, mine, blocks->items,
              hold_walk(&po->vlocals, 0, mine, blocks->items, 0, n), n);
    for (i = 0; i < n; i++) vinfo_incref(blocks->items[i]);
    return blocks;
}

/* Every block is marked: one read from a slot that has since let it go,
   or given by a frame that didn't make it, is held by no frame that marks
   it. Only those the frame made are unmarked after the call, as another
   frame may have marked the others; theirs stay marked. */
DEFINEFN
vinfo_array_t *
PsycoInstance_Hold(PsycoObject *po, vinfo_array_t *args)
{
    vinfo_array_t *all = hold_blocks(po, args, false);
    int i;
    for (i = 0; i < all->count; i++)
        psyco_int32_or_in(po, all->items[i], COMPACT_FLAGS_HALF,
                          (long)(LE_COMPACT_HELD >> 32));
    array_delete(all, po);
    return hold_blocks(po, args, true);
}

DEFINEFN
void
PsycoInstance_Release(PsycoObject *po, vinfo_array_t *blocks)
{
    int i;
    for (i = 0; i < blocks->count; i++)
        psyco_int32_and_in(po, blocks->items[i], COMPACT_FLAGS_HALF,
                           (long)(int32_t)~(uint32_t)(LE_COMPACT_HELD >> 32));
    array_delete(blocks, po);
}

static void
cimpl_link_holds_dec(void)
{
    le_compact_link_holds--;
}

DEFINEFN
bool
PsycoInstance_Unmark(PsycoObject *po)
{
    PsycoInstance_Release(po, hold_blocks(po, NullArray, true));
    return psyco_generic_call(po, cimpl_link_holds_dec,
                              CfNoPython | CfNoReturnValue, "") != NULL;
}

DEFINEFN
bool
PsycoInstance_HasCompact(vinfo_t *v)
{
    return other_compact_in(v, NULL, NULL, 0);
}

DEFINEFN
bool
PsycoInstance_DirectHold(vinfo_t *v, char *data)
{
    bool any = false;
    int i;
    if (v == NULL)
        return false;
    if (PsycoInstance_IsCompact(v)) {
        le_compact_t *c = (le_compact_t *)direct_read_vinfo(
            v->array->items[iCOMPACT_BLOCK], data);
        if (c == NULL)
            return false;
        c->head |= LE_COMPACT_HELD;
        return true;
    }
    if (!is_virtualtime(v->source))
        return false;
    for (i = 0; i < v->array->count; i++)
        any |= PsycoInstance_DirectHold(v->array->items[i], data);
    return any;
}

static bool
given_walk(PsycoObject *po, vinfo_array_t *a, int depth)
{
    int i;
    bool any = false;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (PsycoInstance_IsCompact(v)) {
            any = true;
            if (compact_mine(v))
                vinfo_setitem(po, v, iCOMPACT_MINE, NULL);
        }
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END)
            any |= given_walk(po, v->array, depth + 1);
    }
    return any;
}

DEFINEFN
bool
PsycoInstance_Given(PsycoObject *po)
{
    return given_walk(po, &po->vlocals, 0);
}

static condition_code_t
compact_tagged(PsycoObject *po, vinfo_t *w);

/* The low half of obj's head read again as its layout, run-time: the
   condition that it is tagged instead, as C code made the block real */
static condition_code_t
compact_reread(PsycoObject *po, vinfo_t *obj)
{
    vinfo_t *head = psyco_get_field_offset(
        po, obj->array->items[iCOMPACT_BLOCK], COMPACT_dword, COMPACT_HEAD);
    if (head == NULL)
        return CC_ERROR;
    vinfo_setitem(po, obj, iCOMPACT_LAYOUT, head);
    return compact_tagged(po, head);
}

/* the condition that obj's head is not the layout it was last checked to
   have, known; CC_ALWAYS_TRUE where that is run-time */
static condition_code_t
compact_moved(PsycoObject *po, vinfo_t *obj)
{
    vinfo_t *vl = obj->array->items[iCOMPACT_LAYOUT];
    if (!is_compiletime(vl->source))
        return CC_ALWAYS_TRUE;
    return psyco_int32_differs_in(po, obj->array->items[iCOMPACT_BLOCK],
                                  COMPACT_HEAD,
                                  CompileTime_Get(vl->source)->value);
}

/* After a compiled call, each compact instance in 'a' whose block the
   callee, or C code it called, made real is made real here too, its
   class forgotten (forget_mutable_type): the callee may have assigned
   __class__. Past this check its class is known again. One whose layout
   the callee changed has it run-time again. */
static bool
after_call_walk(PsycoObject *po, vinfo_array_t *a, int depth, bool *made,
                vinfo_array_t *args)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        condition_code_t cc;
        if (v == NULL)
            continue;
        if (!PsycoInstance_IsCompact(v)) {
            if (v->array != NullArray && depth < NESTED_WEIGHT_END &&
                !after_call_walk(po, v->array, depth + 1, made, args))
                return false;
            continue;
        }
        if (compact_own_layout(v))
            continue; /* its own code reads it through what it was made */
        cc = compact_moved(po, v);
        if (cc == CC_ERROR)
            return false;
        if (!runtime_condition_f(po, cc))
            continue;
        cc = compact_reread(po, v);
        if (cc == CC_ERROR)
            return false;
        if (runtime_condition_f(po, cc)) {
            if (!compact_real(po, v, args))
                return false;
            forget_mutable_type(po, v, true);
            *made = true;
        }
    }
    return true;
}

DEFINEFN
bool
PsycoInstance_AfterCall(PsycoObject *po, vinfo_array_t *args)
{
    bool made = false;
    int links;
    if (!after_call_walk(po, &po->vlocals, 0, &made, args) ||
        !after_call_walk(po, args, 0, &made, args))
        return false;
    if (!made)
        return true;
    /* as in PsycoInstance_MakeReal, where this frame holds none now, or
       only lists of raw items, which refer to no block: the blocks made
       real hold their real objects no longer than CPython */
    links = holds_links(po, &po->vlocals, NULL, 0);
    if (links == 0)
        links = holds_links(po, args, NULL, 0);
    if (links < 0)
        return false;
    if (links)
        return true;
    /* the forget may free the blocks noted. Its call finds no instance
       among the locals, but the call's result, not yet among them, may be
       compact: still unsure after it, as a replay would be */
    drop_notes(po);
    if (psyco_generic_call(po, le_compact_forget, CfNoReturnValue, "") == NULL)
        return false;
    po->pr.instances = 1;
    return true;
}

/* obj's layout as last checked, promoted where it is run-time, unless
   too many have been seen there: 1 (*pl set, and its class known), 0
   where they have, or -1 to promote or on an error */
static int
compact_layout(PsycoObject *po, vinfo_t *obj, le_layout_t **pl)
{
    vinfo_t *vl = obj->array->items[iCOMPACT_LAYOUT];
    vinfo_t *vtp = obj->array->items[iOB_TYPE];
    source_known_t *sk;
    if (is_runtime(vl->source)) {
        if (is_megamorphic(vl->source))
            return 0;
        PycException_Promote(po, vl, &psyco_nonfixed_promotion_mega);
        return -1;
    }
    sk = CompileTime_Get(vl->source);
    sk_mark_used(po, sk);
    *pl = (le_layout_t *)sk->value;
    if (!is_compiletime(vtp->source)) {
        Py_INCREF((*pl)->tp);
        vinfo_setitem(po, obj, iOB_TYPE,
                      vinfo_new(CompileTime_NewSk(
                          sk_new((long)(*pl)->tp, SkFlagPyObj))));
    }
    return 1;
}

DEFINEFN
int
PsycoInstance_CompactType(PsycoObject *po, vinfo_t *obj, PyTypeObject **tp)
{
    le_layout_t *l;
    int r = compact_layout(po, obj, &l);
    if (r == 1)
        *tp = l->tp;
    return r;
}

/* Before a slot access: whether obj's head is the layout last checked,
   compared, and, where it is not, read again and promoted. 1 (*pl the
   layout), 0 where C code made the block real, or the layout seen is one
   of too many, and obj is now real, or -1 to promote or on an error. */
static int
compact_check(PsycoObject *po, vinfo_t *obj, le_layout_t **pl)
{
    condition_code_t cc = compact_moved(po, obj);
    int r;
    if (cc == CC_ERROR)
        return -1;
    if (cc != CC_ALWAYS_TRUE) {
        if (!runtime_condition_f(po, cc))
            return compact_layout(po, obj, pl);
        cc = compact_reread(po, obj);
        if (cc == CC_ERROR)
            return -1;
        if (runtime_condition_f(po, cc))
            return compute_vinfo(obj, po) ? 0 : -1;
    }
    /* run-time: read from a slot, or past a call, checked then */
    r = compact_layout(po, obj, pl);
    if (r == 0)
        return compute_vinfo(obj, po) ? 0 : -1;
    return r;
}

/* whether the word w has the tag of a compact block */
static condition_code_t
compact_tagged(PsycoObject *po, vinfo_t *w)
{
    vinfo_t *one = vinfo_new(CompileTime_New(LE_COMPACT_TAG));
    vinfo_t *t = integer_and(po, w, one);
    condition_code_t cc;
    vinfo_decref(one, po);
    if (t == NULL)
        return CC_ERROR;
    cc = integer_non_null(po, t);
    vinfo_decref(t, po);
    return cc;
}

/* What the word w of a compact slot of kind LE_SLOT_OBJECT holds, set: a
   real object, a new reference, or a compact instance, which is made real
   if C code made its block real. */
static vinfo_t *
compact_value(PsycoObject *po, vinfo_t *w)
{
    vinfo_t *block, *head, *v;
    condition_code_t cc = compact_tagged(po, w);
    if (cc == CC_ERROR)
        return NULL;
    if (!runtime_condition_f(po, cc)) {
        vinfo_incref(w);
        own_reference(po, w);
        return w;
    }
    block = integer_add_i(po, w, -LE_COMPACT_TAG, true);
    if (block == NULL)
        return NULL;
    head = psyco_get_field_offset(po, block, COMPACT_dword, COMPACT_HEAD);
    if (head == NULL) {
        vinfo_decref(block, po);
        return NULL;
    }
    cc = compact_tagged(po, head);
    if (cc == CC_ERROR) {
        vinfo_decref(head, po);
        vinfo_decref(block, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        /* made real by C code: the whole head is its real object, tagged
           (compact.h:LE_COMPACT_POINTER) */
        vinfo_t *mask, *full;
        vinfo_decref(head, po);
        full = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_HEAD);
        vinfo_decref(block, po);
        if (full == NULL)
            return NULL;
        mask = vinfo_new(CompileTime_New(
            (long)((((uintptr_t)1 << 48) - 1) & ~(uintptr_t)15)));
        v = integer_and(po, full, mask);
        vinfo_decref(mask, po);
        vinfo_decref(full, po);
        if (v == NULL)
            return NULL;
        own_reference(po, v);
        return v;
    }
    /* the head's low half is the layout */
    v = vinfo_new(VirtualTime_New(&psyco_compact_instance));
    v->array = array_new(iCOMPACT_LAYOUT + 1);
    v->array->items[iCOMPACT_BLOCK] = block;
    v->array->items[iCOMPACT_LAYOUT] = head;
    v->array->items[iOB_TYPE] =
        psyco_get_field_offset(po, head, LAYOUT_word, LAYOUT_TP);
    if (v->array->items[iOB_TYPE] == NULL) {
        vinfo_decref(v, po);
        return NULL;
    }
    po->pr.instances = 1;
    return v;
}

DEFINEFN
int
PsycoCompact_Check(PsycoObject *po, vinfo_t *v, le_layout_t **pl)
{
    le_layout_t *l;
    return compact_check(po, v, pl != NULL ? pl : &l);
}

DEFINEFN
int
PsycoCompact_Layout(PsycoObject *po, vinfo_t *v, le_layout_t **pl)
{
    return compact_layout(po, v, pl);
}

DEFINEFN
vinfo_t *
PsycoCompact_Slot(PsycoObject *po, vinfo_t *v, le_layout_t *l, int s)
{
    return slot_read(po, v->array->items[iCOMPACT_BLOCK], l, s);
}

DEFINEFN
vinfo_t *
PsycoCompact_Value(PsycoObject *po, vinfo_t *w)
{
    return compact_value(po, w);
}

DEFINEFN
void
PsycoCompact_Become(PsycoObject *po, vinfo_t *v, vinfo_t *block,
                    le_layout_t *layout)
{
    vinfo_array_shrink(po, v, iOB_TYPE);
    v->source = VirtualTime_New(&psyco_compact_instance);
    vinfo_setitem(po, v, iOB_TYPE,
                  vinfo_new(CompileTime_New((long)layout->tp)));
    vinfo_setitem(po, v, iCOMPACT_BLOCK, block);
    vinfo_setitem(
        po, v, iCOMPACT_LAYOUT,
        vinfo_new(CompileTime_NewSk(sk_new((long)layout, SkFlagFixed))));
    vinfo_setitem(po, v, iCOMPACT_MINE,
                  vinfo_new(CompileTime_NewSk(sk_new(1, SkFlagFixed))));
    v->source = VirtualTime_New(&psyco_compact_instance);
    po->pr.instances = 1;
}

DEFINEFN
void
PsycoCompact_WordRelease(PsycoObject *po, vinfo_t *w)
{
    block_release(po, w);
}

DEFINEFN
bool
PsycoCompact_Ready(PsycoObject *po, vinfo_t *v)
{
    if (PsycoInstance_IsVirtual(v))
        return instance_compact(po, v);
    if (PsycoList_IsVirtual(v))
        return PsycoList_Compact(po, v);
    if (PsycoTuple_IsPlain(v))
        return tuple_compact(po, v);
    return PsycoInstance_IsCompact(v) || compute_vinfo(v, po);
}

DEFINEFN
vinfo_t *
PsycoCompact_New(PsycoObject *po, vinfo_t *block, le_layout_t *layout)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_compact_instance));
    v->array = array_new(iCOMPACT_MINE + 1);
    PsycoCompact_Become(po, v, block, layout);
    return v;
}

DEFINEFN
vinfo_t *
PsycoCompact_Word(PsycoObject *po, vinfo_t *v)
{
    if (!PsycoCompact_Ready(po, v))
        return NULL;
    if (PsycoInstance_IsCompact(v)) {
        vinfo_t *block = v->array->items[iCOMPACT_BLOCK];
        return integer_add_i(po, block, LE_COMPACT_TAG, true);
    }
    if (!compute_vinfo(v, po))
        return NULL;
    vinfo_incref(v);
    return v;
}

/* a virtual int or float of its word w (consumed), read from a raw slot
   (iLONG_RAW) */
static vinfo_t *
raw_value(vinfo_t *w, source_virtual_t *sv, PyTypeObject *tp, int total)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(sv));
    v->array = array_new(total + 1);
    v->array->items[iOB_TYPE] = vinfo_new(CompileTime_New((long)tp));
    v->array->items[total - 1] = w;
    v->array->items[total] = psyco_vi_One();
    return v;
}

DEFINEFN
int
PsycoCompact_RawKind(PsycoObject *po, vinfo_t *v, vinfo_t **pw)
{
    int kind;
    if (PsycoInstance_IsCompact(v)) {
        *pw = NULL;
        return LE_SLOT_OBJECT;
    }
    if (is_runtime(v->source) && Psyco_KnownType(v) == &PyLong_Type) {
        /* a real int of one digit: its value */
        int r = PsycoLong_MediumValue(po, v, pw);
        if (r <= 0)
            *pw = NULL;
        return r < 0 ? -1 : r == 1 ? LE_SLOT_INT : LE_SLOT_OBJECT;
    }
    kind = slot_kind(po, v, pw);
    if (kind == LE_SLOT_FLOAT) {
        vinfo_t *w = *pw;
        bool nan;
        if (is_compiletime(w->source)) {
            long bits = CompileTime_Get(w->source)->value;
            double d;
            memcpy(&d, &bits, sizeof(d));
            nan = isnan(d);
        }
        else {
            condition_code_t cc = psyco_float_cmp(po, Py_NE, w, w);
            if (cc == CC_ERROR) {
                vinfo_decref(w, po);
                *pw = NULL;
                return -1;
            }
            nan = runtime_condition_f(po, cc);
        }
        if (nan) {
            vinfo_decref(w, po);
            *pw = NULL;
            return LE_SLOT_OBJECT;
        }
    }
    else if (kind != LE_SLOT_INT) {
        if (*pw != NULL)
            vinfo_decref(*pw, po);
        *pw = NULL;
        return LE_SLOT_OBJECT;
    }
    return kind;
}

DEFINEFN
vinfo_t *
PsycoCompact_RawValue(vinfo_t *w, int kind)
{
    if (kind == LE_SLOT_INT)
        return raw_value(w, &psyco_computed_long, &PyLong_Type,
                         iLONG_VALUE + 1);
    return raw_value(w, &psyco_computed_float, &PyFloat_Type,
                     iFLOAT_OB_FVAL + 1);
}

#if ALL_CHECKS
/* in checked builds, compiled code checks slot s of 'block' as it reads
   or has stored it (compact.h:le_verify_slot), and a word's block as it
   counts it (le_verify_word, le_verify_unlink), or a block it frees */
static bool
verify_slot(PsycoObject *po, vinfo_t *block, int s, const char *op)
{
    return psyco_generic_call(po, le_verify_slot, CfNoReturnValue | CfNoPython,
                              "vll", block, (long)s, (long)op) != NULL;
}

static bool
verify_word(PsycoObject *po, void *check, vinfo_t *w, const char *op)
{
    return psyco_generic_call(po, check, CfNoReturnValue | CfNoPython, "vl", w,
                              (long)op) != NULL;
}
#endif

/* The load of slot s of compact instance obj (-1: the class has no slot
   for the name): its value, COMPACT_UNSET, or COMPACT_REAL where C code
   made it real, which obj then is; NULL on an error. */
static vinfo_t *
compact_load(PsycoObject *po, vinfo_t *obj, int s)
{
    le_layout_t *l;
    int r = compact_check(po, obj, &l);
    if (r < 0)
        return NULL;
    if (r == 0)
        return COMPACT_REAL;
    if (s < 0 || s >= l->nslots)
        return COMPACT_UNSET;
    return slot_read(po, obj->array->items[iCOMPACT_BLOCK], l, s);
}

/* slot s of 'block', of layout l, read: its value, or COMPACT_UNSET where
   it isn't set; NULL on an error */
static vinfo_t *
slot_read(PsycoObject *po, vinfo_t *block, le_layout_t *l, int s)
{
    vinfo_t *w, *v;
#if ALL_CHECKS
    if (l->kinds[s] != LE_SLOT_UNSET &&
        !verify_slot(po, block, s, "slot read"))
        return NULL;
#endif
    switch (l->kinds[s]) {
        case LE_SLOT_UNSET:
            return COMPACT_UNSET;
        case LE_SLOT_NONE:
            return psyco_vi_None();
        case LE_SLOT_TRUE:
            return psyco_vi_Py_True();
        case LE_SLOT_FALSE:
            return psyco_vi_Py_False();
        case LE_SLOT_INT:
            w = psyco_get_field_offset(po, block, COMPACT_word,
                                       COMPACT_SLOT(s));
            return w == NULL ? NULL
                             : raw_value(w, &psyco_computed_long, &PyLong_Type,
                                         iLONG_VALUE + 1);
        case LE_SLOT_FLOAT:
            w = psyco_double_in(po, block, COMPACT_SLOT(s));
            return raw_value(w, &psyco_computed_float, &PyFloat_Type,
                             iFLOAT_OB_FVAL + 1);
    }
    w = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s));
    if (w == NULL)
        return NULL;
    v = compact_value(po, w);
    vinfo_decref(w, po);
    return v;
}

/* a compact slot no longer holds 'old', whose reference it held */
static void
cimpl_compact_drop(uintptr_t old)
{
    if (old & LE_COMPACT_TAG)
        le_compact_unlink(old);
    else
        Py_DECREF((PyObject *)old);
}

/* The block of compact instance obj given layout l's transition by a store
   of kind 'kind' into slot s, its word 'word' (NULL for none): the layout
   is known here, so the new one is a constant. false on an error. */
static bool
compact_transition(PsycoObject *po, vinfo_t *obj, le_layout_t *l, int s,
                   int kind, vinfo_t *word)
{
    vinfo_t *block = obj->array->items[iCOMPACT_BLOCK], *r;
    le_layout_t *next = le_layout_store(l, s, kind);
    bool ok;
    if (next == NULL)
        OUT_OF_MEMORY();
    r = vinfo_new(CompileTime_New((long)next));
    ok = (word == NULL || psyco_put_field_offset(po, block, COMPACT_word,
                                                 COMPACT_SLOT(s), word)) &&
         psyco_put_field_offset(po, block, COMPACT_dword, COMPACT_HEAD, r);
    vinfo_decref(r, po);
    if (ok)
        vinfo_setitem(
            po, obj, iCOMPACT_LAYOUT,
            vinfo_new(CompileTime_NewSk(sk_new((long)next, SkFlagFixed))));
    return ok;
}

/* obj.name = v into slot s of compact instance obj, in place: a value of
   the slot's kind as that kind; into an unset slot, as its own kind
   (slot_kind), which gives the block the layout with the slot set last;
   else as an object, which gives the block the layout with that slot an
   object's (towards boxed). Where the block has no slot s or C code made
   it real, the store is into the real object. 0, or -1 on an error. */
static int
compact_store_into(PsycoObject *po, vinfo_t *obj, PyObject *name, int s,
                   vinfo_t *v);

static int
compact_store(PsycoObject *po, vinfo_t *obj, PyObject *name, int s, vinfo_t *v)
{
    int r = compact_store_into(po, obj, name, s, v);
#if ALL_CHECKS
    vinfo_t *vl;
    if (r == 0 && PsycoInstance_IsCompact(obj) &&
        (vl = obj->array->items[iCOMPACT_LAYOUT]) != NULL &&
        is_compiletime(vl->source) &&
        s < ((le_layout_t *)CompileTime_Get(vl->source)->value)->nslots &&
        !verify_slot(po, obj->array->items[iCOMPACT_BLOCK], s, "slot store"))
        return -1;
#endif
    return r;
}

/* compact_store's store */
static int
compact_store_into(PsycoObject *po, vinfo_t *obj, PyObject *name, int s,
                   vinfo_t *v)
{
    vinfo_t *block = obj->array->items[iCOMPACT_BLOCK], *word, *old, *r;
    bool compact = PsycoInstance_IsCompact(v), ok;
    le_layout_t *l;
    int kind, vkind;
    int known = compact_check(po, obj, &l);
    word = NULL;
    if (known < 0)
        return -1;
    if (known == 0 || s >= l->nslots) {
        /* made real: v is made too */
        if ((known != 0 && !compute_vinfo(obj, po)) || !compute_vinfo(v, po))
            return -1;
        r = psyco_generic_call(po, cimpl_instance_dict_set,
                               CfCommonIntZeroOk | CfNoPython, "vlv", obj,
                               (long)name, v);
        return r == NULL ? -1 : 0;
    }
    kind = l->kinds[s];
    vkind = compact ? LE_SLOT_OBJECT : slot_kind(po, v, &word);
    if (vkind != LE_SLOT_OBJECT && (kind == vkind || kind == LE_SLOT_UNSET)) {
        /* raw, or a constant: no word */
        if (kind == vkind)
            ok =
                word == NULL || psyco_put_field_offset(po, block, COMPACT_word,
                                                       COMPACT_SLOT(s), word);
        else
            ok = compact_transition(po, obj, l, s, vkind, word);
        if (word != NULL)
            vinfo_decref(word, po);
        return ok ? 0 : -1;
    }
    if (vkind != LE_SLOT_OBJECT && word != NULL)
        vinfo_decref(word, po);
    if (!compact && !compute_vinfo(v, po))
        return -1;
    word = compact ? integer_add_i(po, v->array->items[iCOMPACT_BLOCK],
                                   LE_COMPACT_TAG, true)
                   : (vinfo_incref(v), v);
    if (word == NULL)
        return -1;
    if (!compact)
        consume_reference(po, word);
    else if (!PsycoCompact_Link(po, word)) {
        vinfo_decref(word, po);
        return -1;
    }
    if (kind != LE_SLOT_OBJECT) {
        /* an unset or raw slot takes an object: its old word holds no
           reference */
        ok = compact_transition(po, obj, l, s, LE_SLOT_OBJECT, word);
        vinfo_decref(word, po);
        return ok ? 0 : -1;
    }
    old = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s));
    if (old == NULL) {
        vinfo_decref(word, po);
        return -1;
    }
    ok =
        psyco_put_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s), word);
    vinfo_decref(word, po);
    r = ok ? psyco_generic_call(po, cimpl_compact_drop,
                                CfNoReturnValue | CfNoPython, "v", old)
           : NULL;
    /* the old block's count may have gone to zero */
    po->pr.unlinked = 1;
    vinfo_decref(old, po);
    return r == NULL ? -1 : 0;
}

DEFINEFN int
le_instance_fill(PyObject *obj, Py_ssize_t s, PyObject *value)
{
    PyTypeObject *tp = Py_TYPE(obj);
    int r;
#if LE_MANAGED_VALUES
    if (has_managed_values(tp)) {
        PyObject **values = instance_values(obj);
        if (values != NULL) {
            values[s] = value;
            values_add_order(values, s);
            return 0;
        }
    }
#endif
    r = cimpl_instance_dict_set(obj, layout_name(tp, (int)s), value);
    Py_DECREF(value);
    return r;
}

/* The loop-head rule: what keeps growing from one pass to the next leaves
   the registers. A virtual instance reached from a virtual instance of its
   own class, the older part of a linked list or a tree, is made compact
   with everything it holds; the newest stays virtual, so the state at the
   loop head has the same shape on every pass. */
#define LOOP_HEAD_PATH 16

static bool
loop_head_walk(PsycoObject *po, vinfo_array_t *a, PyTypeObject **path,
               int depth, int nest)
{
    int i, k;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL || PsycoInstance_IsCompact(v))
            continue;
        if (PsycoInstance_IsVirtual(v)) {
            PyTypeObject *tp = instance_type(v);
            for (k = 0; k < depth && path[k] != tp; k++);
            if (k < depth) {
                if (!instance_compact(po, v))
                    return false;
                continue;
            }
            if (depth == LOOP_HEAD_PATH)
                continue;
            path[depth] = tp;
            if (!loop_head_walk(po, v->array, path, depth + 1, nest + 1))
                return false;
        }
        else if (v->array != NullArray && nest < NESTED_WEIGHT_END) {
            if (!loop_head_walk(po, v->array, path, depth, nest + 1))
                return false;
        }
    }
    return true;
}

DEFINEFN
bool
PsycoInstance_LoopHead(PsycoObject *po)
{
    PyTypeObject *path[LOOP_HEAD_PATH];
    bool ok;
    if (!po->pr.instances)
        return true;
    at_loop_head = true;
    ok = loop_head_walk(po, &po->vlocals, path, 0, 0);
    at_loop_head = false;
    return ok;
}

DEFINEFN
bool
PsycoCompact_SettleAtHead(PsycoObject *po, vinfo_t *v)
{
    bool ok;
    at_loop_head = true;
    ok = PsycoCompact_Settle(po, v);
    at_loop_head = false;
    return ok;
}

/*** Megamorphic attribute sites ***/

/* A site whose object has had more types than it promotes
   (Psyco_NeedTypeMega) loads and stores through a cache in data: one
   table for every such site, with an entry per (type, version tag, name)
   saying what load_kind and store_kind would compile for it, and where
   the instance keeps its own attributes. Any change to a type or a base
   gives it a new tag (version_tag_valid), so an entry stands for the
   type's state, and its class attribute, borrowed, is alive while the
   type is in that state. No two types are given one tag, except that
   CPython 3.7-3.10's PyType_ClearCache gives every type its tag afresh
   from 0: it then takes the tag of every type, the witness's too, which
   only this cache looks up, so a witness without a tag empties the table
   first. Every miss fills the entry and loads or stores as a hit would. */
enum {
    MEGA_GENERIC,  /* CPython's own load or store */
    MEGA_INSTANCE, /* load: the instance's own attribute, then descr's */
    MEGA_PROPERTY, /* load: descr's getter, called by the compiled code */
    MEGA_DATA,     /* load: a data descriptor's __get__ */
    MEGA_SLOT,     /* the member at 'offset' */
    MEGA_DICT,   /* store: into the instance dict (cimpl_instance_dict_set) */
    MEGA_VALUES, /* store: into the instance's values at index 'ix' */
};
enum {
    IN_NONE, /* no attributes of its own */
    IN_DICT, /* in the dict at tp_dictoffset */
#if LE_MANAGED_VALUES
    IN_VALUES, /* in values, at the name's index 'ix' in the class keys,
                  or in the dict made from them */
#endif
};
typedef struct {
    PyTypeObject *tp; /* NULL: unused */
    PyObject *name;   /* a reference */
    PyObject *descr;  /* the class attribute, or NULL */
    Py_ssize_t ix;    /* -1: not in the class keys of 'nentries' names */
    Py_ssize_t nentries;
    Py_ssize_t offset; /* MEGA_SLOT's */
    unsigned int tag;
    unsigned char load, store, in;
} mega_entry_t;

#define MEGA_ENTRIES 4096
static mega_entry_t mega_table[MEGA_ENTRIES];

static PyTypeObject MegaWitness_Type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit.attribute_cache_witness",
    .tp_basicsize = sizeof(PyObject),
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

static mega_entry_t *
mega_slot(unsigned int tag, PyObject *name)
{
    size_t h = (size_t)tag * 0x9E3779B97F4A7C15UL ^ ((size_t)name >> 4);
    return &mega_table[(h ^ (h >> 29)) & (MEGA_ENTRIES - 1)];
}

/* the times the witness was found without a tag */
static unsigned long mega_renewals = 0;

/* whether the witness has a tag, given it again, with the table emptied
   first, where every type's tag was taken */
static bool
mega_witness_tagged(void)
{
    static PyObject *witness_name = NULL;
    int i;
    if (version_tag_valid(&MegaWitness_Type))
        return true;
    mega_renewals++;
    for (i = 0; i < MEGA_ENTRIES; i++) {
        mega_table[i].tp = NULL;
        Py_CLEAR(mega_table[i].name);
    }
    if (witness_name == NULL &&
        (witness_name = PyUnicode_InternFromString("tag")) == NULL)
        OUT_OF_MEMORY();
    (void)_PyType_Lookup(&MegaWitness_Type, witness_name);
    return version_tag_valid(&MegaWitness_Type);
}

#if ALL_CHECKS
/* changes whenever every type's tag has been taken */
static unsigned long
tags_renewed(void)
{
    (void)mega_witness_tagged();
    return mega_renewals;
}
#endif

/* the type's entry for 'name', filled if it isn't there; NULL where the
   type has no tag */
static mega_entry_t *
mega_fill(PyTypeObject *tp, PyObject *name)
{
    PyObject *descr, *kind;
    mega_entry_t *e, fresh;
    void *skind;
    if (!mega_witness_tagged())
        return NULL;
    enable_version_tag(tp);
    if (le_type_dict(tp) == NULL)
        return NULL;
    descr = _PyType_Lookup(tp, name); /* borrowed; assigns the tag */
    kind = load_kind(tp, name);
    skind = store_kind(tp, name);
    if (!version_tag_valid(tp))
        return NULL;
    fresh.tp = tp;
    fresh.tag = tp->tp_version_tag;
    fresh.descr = descr;
    fresh.ix = -1;
    fresh.nentries = -1;
    fresh.offset = 0;
    fresh.in = tp->tp_dictoffset != 0 ? IN_DICT : IN_NONE;
    fresh.load = MEGA_INSTANCE;
#if LE_HAS_MANAGED_DICT
    if (tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) {
        fresh.in = IN_NONE;
        fresh.load = MEGA_GENERIC; /* a dict made lazily: CPython's load */
    }
#endif
#if LE_MANAGED_VALUES
    if (has_managed_values(tp)) {
        fresh.in = IN_VALUES;
        fresh.load = MEGA_INSTANCE;
    }
#endif
    if (kind == LOAD_GENERIC ||
        (kind != NULL && (Py_TYPE(kind)->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
         PyDescr_IsData(kind)))
        fresh.load = MEGA_GENERIC;
    else if (kind != NULL && Py_TYPE(kind) == &PyProperty_Type)
        fresh.load = MEGA_PROPERTY;
    else if (kind != NULL && Py_TYPE(kind)->tp_descr_get != NULL &&
             PyDescr_IsData(kind))
        fresh.load = MEGA_DATA;
    if (skind == SLOT_KIND(descr)) {
        fresh.store = MEGA_SLOT;
        fresh.offset = slot_member(tp, descr)->offset;
    }
    else if (skind != (void *)cimpl_instance_dict_set)
        fresh.store = MEGA_GENERIC;
#if LE_MANAGED_VALUES
    else if (fresh.in == IN_VALUES)
        fresh.store = MEGA_VALUES;
#endif
    else
        fresh.store = MEGA_DICT;
    /* a member read as a store writes it */
    if (fresh.load == MEGA_DATA && fresh.store == MEGA_SLOT &&
        slot_member(tp, descr)->type == T_OBJECT_EX)
        fresh.load = MEGA_SLOT;
#if LE_MANAGED_VALUES
    if (fresh.in == IN_VALUES) {
        le_dictkeys_t *keys = class_keys(tp);
        fresh.ix = class_keys_index(keys, name);
        fresh.nentries = keys->dk_nentries;
    }
#endif
    e = mega_slot(fresh.tag, name);
    Py_INCREF(name);
    fresh.name = name;
    Py_XDECREF(e->name); /* a str: runs no code */
    *e = fresh;
    return e;
}

/* the entry for 'name' on obj's type */
static inline mega_entry_t *
mega_entry(PyObject *obj, PyObject *name)
{
    PyTypeObject *tp = Py_TYPE(obj);
    mega_entry_t *e = mega_slot(tp->tp_version_tag, name);
    if (e->tp == tp && e->tag == tp->tp_version_tag && e->name == name &&
        version_tag_valid(tp) && version_tag_valid(&MegaWitness_Type))
        return e;
    return mega_fill(tp, name);
}

#if LE_MANAGED_VALUES
/* the name's index in the class keys, which may have it now if they
   didn't, or -1 */
static Py_ssize_t
mega_values_ix(mega_entry_t *e)
{
    le_dictkeys_t *keys = class_keys(e->tp);
    if (e->ix < 0 && keys->dk_nentries != e->nentries) {
        e->ix = class_keys_index(keys, e->name);
        e->nentries = keys->dk_nentries;
    }
    return e->ix;
}

/* index 'ix', which they don't hold, added to the order of 'values', as
   _PyDictValues_AddToInsertionOrder does: the order's entries follow the
   values' 'capacity' words and 'size' is its length
   (LE_HAS_INLINE_VALUES); or its length is the byte below the values,
   its entries the bytes below that, the first nearest */
static void
values_add_order(PyObject **values, Py_ssize_t ix)
{
#if LE_HAS_INLINE_VALUES
    uint8_t *head = (uint8_t *)values - LE_VALUES_ARRAY;
    uint8_t size = head[LE_VALUES_SIZE];
    ((uint8_t *)(values + head[LE_VALUES_CAPACITY]))[size] = (uint8_t)ix;
    head[LE_VALUES_SIZE] = size + 1;
#else
    uint8_t *size = (uint8_t *)values - 2;
    size[-1 - *size] = (uint8_t)ix;
    (*size)++;
#endif
}
#endif

/* the instance's own attribute: borrowed, or NULL */
static PyObject *
mega_instance_attr(PyObject *obj, mega_entry_t *e)
{
    PyObject *dict = NULL, **dictptr;
    switch (e->in) {
#if LE_MANAGED_VALUES
        case IN_VALUES: {
            PyObject **values = instance_values(obj);
            if (values == NULL) {
                dict = *(PyObject **)((char *)obj + LE_MANAGED_DICT_OFFSET);
                break;
            }
            return mega_values_ix(e) < 0 ? NULL : values[e->ix];
        }
#endif
        case IN_DICT:
            dictptr = _PyObject_GetDictPtr(obj);
            if (dictptr != NULL)
                dict = *dictptr;
            break;
    }
    if (dict == NULL)
        return NULL;
    return cimpl_dict_get_known(dict, e->name, PyObject_Hash(e->name));
}

/* A load at a megamorphic site: 0 with the attribute in out[0], 1 with a
   property's getter that is a Python function, for the compiled code to
   call with obj, or -1 */
static int
cimpl_mega_load(PyObject *obj, PyObject *name, PyObject *out[])
{
    mega_entry_t *e = mega_entry(obj, name);
    PyObject *v, *descr;
    descrgetfunc f;
    if (e == NULL)
        goto generic;
    descr = e->descr;
    switch (e->load) {
        case MEGA_PROPERTY:
            v = ((le_property_t *)descr)->prop_get;
            if (v == NULL || !PyFunction_Check(v))
                goto generic;
            Py_INCREF(v);
            out[0] = v;
            return 1;
        case MEGA_SLOT:
            v = *(PyObject **)((char *)obj + e->offset);
            if (v == NULL)
                goto generic; /* CPython's error */
            Py_INCREF(v);
            out[0] = v;
            return 0;
        case MEGA_DATA:
            v = Py_TYPE(descr)->tp_descr_get(descr, obj,
                                             (PyObject *)Py_TYPE(obj));
            goto done;
        case MEGA_INSTANCE:
            /* a heap type's descriptor may have become a data one */
            if (descr != NULL && PyDescr_IsData(descr))
                goto generic;
            /* the descriptor and its __get__ as found before the dict
               lookup, which may run a key's __eq__ that removes them */
            f = descr != NULL ? Py_TYPE(descr)->tp_descr_get : NULL;
            Py_XINCREF(descr);
            v = mega_instance_attr(obj, e);
            if (v != NULL) {
                Py_INCREF(v);
                Py_XDECREF(descr);
                out[0] = v;
                return 0;
            }
            if (descr == NULL)
                goto generic; /* CPython's error */
            if (f == NULL) {
                Py_INCREF(descr);
                v = descr;
            }
            else if (PyFunction_Check(descr))
                v = PyMethod_New(descr, obj);
            else
                v = f(descr, obj, (PyObject *)Py_TYPE(obj));
            Py_DECREF(descr);
            goto done;
    }
generic:
    v = PyObject_GetAttr(obj, name);
done:
    if (v == NULL)
        return -1;
    out[0] = v;
    return 0;
}

/* A method load at a megamorphic site, as cimpl_get_method's */
static int
cimpl_mega_method(PyObject *obj, PyObject *name, PyObject *out[])
{
    mega_entry_t *e = mega_entry(obj, name);
    PyObject *v, *descr;
    descrgetfunc f;
    if (e == NULL || e->load != MEGA_INSTANCE ||
        (e->descr != NULL && PyDescr_IsData(e->descr)))
        return cimpl_get_method(obj, name, out);
    /* as cimpl_mega_load's, a heap type's descriptor and its __get__ are
       those found before the dict lookup */
    descr = e->descr;
    f = descr != NULL ? Py_TYPE(descr)->tp_descr_get : NULL;
    Py_XINCREF(descr);
    v = mega_instance_attr(obj, e);
    if (v != NULL) {
        Py_INCREF(v);
        Py_XDECREF(descr);
        out[0] = v;
        return 0;
    }
    if (descr == NULL)
        return cimpl_get_method(obj, name, out); /* CPython's error */
    if (PyFunction_Check(descr) || Py_TYPE(descr) == &PyMethodDescr_Type) {
        out[0] = descr; /* the reference taken */
        return 1;
    }
    if (!(Py_TYPE(descr)->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
        Py_DECREF(descr);
        return cimpl_get_method(obj, name, out);
    }
    if (f == NULL) {
        out[0] = descr;
        return 0;
    }
    v = f(descr, obj, (PyObject *)Py_TYPE(obj));
    Py_DECREF(descr);
    if (v == NULL)
        return -1;
    out[0] = v;
    return 0;
}

/* A store at a megamorphic site */
static int
cimpl_mega_store(PyObject *obj, PyObject *name, PyObject *value)
{
    mega_entry_t *e = mega_entry(obj, name);
    PyObject **at, *old;
    if (e == NULL)
        return PyObject_SetAttr(obj, name, value);
    switch (e->store) {
        case MEGA_SLOT:
            at = (PyObject **)((char *)obj + e->offset);
            break;
#if LE_MANAGED_VALUES
        case MEGA_VALUES: {
            /* into values with no dict, as CPython's
               STORE_ATTR_INSTANCE_VALUE: a new value is added to their
               order */
            PyObject **values = instance_values(obj);
#if LE_HAS_INLINE_VALUES
            if (*(PyObject **)((char *)obj + LE_MANAGED_DICT_OFFSET) != NULL)
                values = NULL;
#endif
            if (values == NULL || mega_values_ix(e) < 0)
                return PyObject_GenericSetAttr(obj, name, value);
            at = &values[e->ix];
            if (*at == NULL)
                values_add_order(values, e->ix);
            break;
        }
#endif
        case MEGA_DICT:
            return cimpl_instance_dict_set(obj, name, value);
        default:
            return PyObject_SetAttr(obj, name, value);
    }
    old = *at;
    Py_INCREF(value);
    *at = value;
    Py_XDECREF(old); /* last: may run any code */
    return 0;
}

static vinfo_t *
mega_getattr(PsycoObject *po, vinfo_t *obj, vinfo_t *vname)
{
    vinfo_array_t *out = array_new(1);
    vinfo_t *found, *v;
    int r;
    found = psyco_generic_call(po, cimpl_mega_load, CfCommonIntBoolOrError,
                               "vvA", obj, vname, out);
    if (found == NULL) {
        array_release(out);
        return NULL;
    }
    v = out->items[0];
    array_release(out);
    r = runtime_NON_NULL_f(po, found); /* consumes found */
    if (r <= 0) {
        if (r < 0)
            vinfo_decref(v, po);
        return r < 0 ? NULL : v;
    }
    Psyco_AssertType(po, v, &PyFunction_Type);
    found = call_getter(po, obj, NULL, v);
    vinfo_decref(v, po);
    return found;
}

DEFINEFN
bool
PsycoObject_SetAttr(PsycoObject *po, vinfo_t *o, vinfo_t *vattrname,
                    vinfo_t *v)
{
    PyObject *name;
    PyTypeObject *tp;
    vinfo_t *vresult;
    int r;
    /* as in PsycoObject_GenericGetAttr() we don't try to analyse
       a non-constant vattrname */
    if (!is_compiletime(vattrname->source))
        goto generic;
    name = (PyObject *)CompileTime_Get(vattrname->source)->value;
    if (!PyUnicode_CheckExact(name))
        goto generic; /* PyObject_SetAttr raises TypeError for a non-str */

    r = Psyco_NeedTypeMega(po, o, &tp);
    if (r < 0)
        return false;
    if (r == 0 && v == NULL)
        goto generic;
    Py_INCREF(name);
    PyUnicode_InternInPlace(&name);
    if (r == 0) {
        /* the interned name, held by the code */
        vinfo_t *vname =
            vinfo_new(CompileTime_NewSk(sk_new((long)name, SkFlagPyObj)));
        vresult = psyco_generic_call(po, cimpl_mega_store, CfCommonIntZeroOk,
                                     "vvv", o, vname, v);
        vinfo_decref(vname, po);
        return vresult != NULL;
    }
    /* a heap type's tp_setattro can change: read it only behind a guard */
    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) && tp->tp_setattro != NULL) {
        bool ok = heap_setattr(po, o, tp, name, v);
        Py_DECREF(name);
        return ok;
    }
    if (tp->tp_setattro != NULL) {
        vresult = Psyco_META3(po, tp->tp_setattro, CfCommonIntZeroOk,
                              v ? "vlv" : "vll", o, name, v);
        Py_DECREF(name);
        return vresult != NULL;
    }
    if (tp->tp_setattr != NULL) {
        vresult =
            Psyco_META3(po, tp->tp_setattr, CfCommonIntZeroOk,
                        v ? "vlv" : "vll", o, (long)PyUnicode_AsUTF8(name), v);
        Py_DECREF(name);
        return vresult != NULL;
    }
    Py_DECREF(name);

generic:
    /* fall-back implementation */
    return psyco_generic_call(po, PyObject_SetAttr, CfCommonIntZeroOk,
                              v ? "vvv" : "vvl", o, vattrname, v) != NULL;
}

/* Map rich comparison operators to their swapped version, e.g. LT --> GT */
static int swapped_op[] = {Py_GT, Py_GE, Py_EQ, Py_NE, Py_LT, Py_LE};

static const char *const opstrings[] = {
    LE_MSG_CMP_LT, LE_MSG_CMP_LE, "==", "!=", LE_MSG_CMP_GT, LE_MSG_CMP_GE};

/* object.c:do_richcompare after a slot that may have run Python code
   declined: the slots still to try, and the default, from the types as
   they are now. 'tried_v': v's slot has run; 'checked_reverse': w's has. */
static PyObject *
cimpl_richcompare_rest(PyObject *v, PyObject *w, int op, int tried_v,
                       int checked_reverse)
{
    richcmpfunc f;
    PyObject *res;
    if (!tried_v && (f = Py_TYPE(v)->tp_richcompare) != NULL) {
        res = (*f)(v, w, op);
        if (res != Py_NotImplemented)
            return res;
        Py_DECREF(res);
    }
    if (!checked_reverse && (f = Py_TYPE(w)->tp_richcompare) != NULL) {
        res = (*f)(w, v, swapped_op[op]);
        if (res != Py_NotImplemented)
            return res;
        Py_DECREF(res);
    }
    switch (op) {
        case Py_EQ:
            res = (v == w) ? Py_True : Py_False;
            break;
        case Py_NE:
            res = (v != w) ? Py_True : Py_False;
            break;
        default:
            PyErr_Format(PyExc_TypeError, LE_MSG_COMPARE_NOT_SUPPORTED,
                         opstrings[op], Py_TYPE(v)->tp_name,
                         Py_TYPE(w)->tp_name);
            return NULL;
    }
    Py_INCREF(res);
    return res;
}

/* The flags of a call of an operand's own slot f: object_richcompare there
   runs no Python code (its != calls the same slot for ==) */
static int
richcompare_flags(richcmpfunc f)
{
    return f == PyBaseObject_Type.tp_richcompare
               ? CfCommonCheckNotImplemented | CfNoPython
               : CfCommonCheckNotImplemented;
}

/* do_richcompare's slots, with the types and slots read when compiling.
   NotImplemented if none answered. Once a slot declines after a call that
   may have changed them (Psyco_TypesStale), cimpl_richcompare_rest
   finishes the comparison, default included. */
static vinfo_t *
try_rich_compare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    bool swap;
    PyTypeObject *vtp;
    PyTypeObject *wtp;
    richcmpfunc fv;
    richcmpfunc fw;
    vinfo_t *res;

    vtp = (PyTypeObject *)Psyco_NeedType(po, v);
    if (vtp == NULL)
        return NULL;
    wtp = (PyTypeObject *)Psyco_NeedType(po, w);
    if (wtp == NULL)
        return NULL;
    if (Psyco_TypesStale(po, vtp, wtp)) /* min(a, b, c)'s second compare */
        goto changed;
    switch (Psyco_TypeSlot(po, vtp, &vtp->tp_richcompare, (void **)&fv)) {
        case 1:
            break;
        case 0:
            goto changed;
        default:
            return NULL;
    }
    if (wtp == vtp)
        fw = fv;
    else
        switch (Psyco_TypeSlot(po, wtp, &wtp->tp_richcompare, (void **)&fw)) {
            case 1:
                break;
            case 0:
                goto changed;
            default:
                return NULL;
        }

    swap = false;
    if (vtp != wtp && fw != NULL)
        switch (Psyco_TypeIsSubtype(po, wtp, vtp, &swap)) {
            case 1:
                break;
            case 0:
                goto changed;
            default:
                return NULL;
        }
    if (swap) {
        res = Psyco_META3(po, fw, richcompare_flags(fw), "vvl", w, v,
                          swapped_op[op]);
        if (IS_IMPLEMENTED(res))
            return res; /* 'res' might be NULL */
        vinfo_decref(res, po);
        if (Psyco_TypesStale(po, vtp, wtp))
            return psyco_generic_call(po, cimpl_richcompare_rest,
                                      CfCommonNewRefPyObject, "vvlll", v, w,
                                      (long)op, 0L, 1L);
    }
    if (fv != NULL) {
        res = Psyco_META3(po, fv, richcompare_flags(fv), "vvl", v, w, op);
        if (IS_IMPLEMENTED(res))
            return res;
        vinfo_decref(res, po);
        if (Psyco_TypesStale(po, vtp, wtp))
            return psyco_generic_call(po, cimpl_richcompare_rest,
                                      CfCommonNewRefPyObject, "vvlll", v, w,
                                      (long)op, 1L, (long)swap);
    }
    if (!swap && fw != NULL) {
        res = Psyco_META3(po, fw, richcompare_flags(fw), "vvl", w, v,
                          swapped_op[op]);
        if (IS_IMPLEMENTED(res) || !Psyco_TypesStale(po, vtp, wtp))
            return res;
        vinfo_decref(res, po);
        return psyco_generic_call(po, cimpl_richcompare_rest,
                                  CfCommonNewRefPyObject, "vvlll", v, w,
                                  (long)op, 1L, 1L);
    }
    return psyco_vi_NotImplemented();

changed: /* a heap type's slot is not what was compiled, or may not be */
    return psyco_generic_call(po, PyObject_RichCompare, CfCommonNewRefPyObject,
                              "vvl", v, w, (long)op);
}

/* object.c:do_richcompare. The slots have run; their default must not run
   them again. */
DEFINEFN vinfo_t *
PsycoObject_RichCompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    condition_code_t cc;
    vinfo_t *res = try_rich_compare(po, v, w, op);
    if (IS_IMPLEMENTED(res))
        return res;
    vinfo_decref(res, po);
    switch (op) {
        case Py_EQ:
        case Py_NE:
            cc = integer_cmp(po, v, w, op);
            if (cc == CC_ERROR)
                return NULL;
            return PsycoBool_FromCondition(po, cc);
        default:
            PycException_SetTypeFormat(
                po, PyExc_TypeError, LE_MSG_COMPARE_NOT_SUPPORTED,
                opstrings[op], Psyco_FastType(v), Psyco_FastType(w));
            return NULL;
    }
}

DEFINEFN
vinfo_t *
PsycoObject_RichCompareBool(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    /* The result is a temporary, and only values in the frame can be
       promoted, so if its type isn't known its truth is a run-time call.
       CPython's identity shortcut for Py_EQ/Py_NE: the same object
       gives 1 for Py_EQ, 0 for Py_NE without calling __eq__ (nan == nan is
       False, (nan,) == (nan,) True). A virtual object is a new one, so it
       is identical only to itself; two run-time values are compared as
       words, the identical case being the rare branch. */
    vinfo_t *diff;
    vinfo_t *result;
    if (op == Py_EQ || op == Py_NE) {
        condition_code_t cc;
        if (v == w)
            cc = CC_ALWAYS_TRUE;
        else if (is_virtualtime(v->source) || is_virtualtime(w->source))
            cc = CC_ALWAYS_FALSE;
        else {
            cc = integer_cmp(po, v, w, Py_EQ);
            if (cc == CC_ERROR)
                return NULL;
        }
        if (runtime_condition_f(po, cc))
            return op == Py_EQ ? psyco_vi_One() : psyco_vi_Zero();
    }
    result = PsycoObject_RichCompare(po, v, w, op);
    if (result == NULL)
        return NULL;
    if (Psyco_KnownType(result) != NULL)
        diff = PsycoObject_IsTrue(po, result);
    else
        diff = psyco_generic_call(po, PyObject_IsTrue, CfCommonInquiry, "v",
                                  result);
    vinfo_decref(result, po);
    return diff;
}

DEFINEFN
vinfo_t *
PsycoObject_Hash(PsycoObject *po, vinfo_t *v)
{
    /* -1 is never a hash: it means an error */
    hashfunc f;
    PyTypeObject *tp = Psyco_NeedType(po, v);
    if (tp == NULL)
        return NULL;
    switch (Psyco_TypeSlot(po, tp, &tp->tp_hash, (void **)&f)) {
        case 1:
            /* NULL: a type not yet ready, which CPython readies */
            if (f != NULL)
                return Psyco_META1(po, f, CfReturnTypeLong | CfPyErrIfMinus1,
                                   "v", v);
            /* fall through */
        case 0:
            return psyco_generic_call(
                po, PyObject_Hash, CfReturnTypeLong | CfPyErrIfMinus1, "v", v);
        default:
            return NULL;
    }
}

static vinfo_t *
PsycoObject_SelfIter(PsycoObject *po, vinfo_t *);

static vinfo_t *
PsycoObject_SelfIter(PsycoObject *po, vinfo_t *obj)
{
    vinfo_incref(obj);
    return obj;
}

INITIALIZATIONFN
void
psy_object_init(void)
{
    /* associate the Python implementation of some functions with
       the one from Psyco */
    Psyco_DefineMeta(PyObject_GenericGetAttr, PsycoObject_GenericGetAttr);
    if (PyType_Ready(&MegaWitness_Type) < 0)
        OUT_OF_MEMORY();
    Psyco_DefineMeta(PyRangeIter_Type.tp_iter, PsycoObject_SelfIter);
    Psyco_DefineMeta(PySeqIter_Type.tp_iter, PsycoObject_SelfIter);
    INIT_SVIRTUAL_NOCALL(psyco_computed_instance, compute_instance,
                         NW_INSTANCES);
    INIT_SVIRTUAL(psyco_compact_instance, compute_compact,
                  direct_compute_compact, 0, 1, NW_FORCE);
    INIT_SVIRTUAL_NOCALL(psyco_region_unmarked, compute_region_mark, 0);
    template_name = PyUnicode_InternFromString("<lejit template>");
    plain_class = (PyTypeObject *)PyObject_CallFunction(
        (PyObject *)&PyType_Type, "s(O){}", "le_plain",
        (PyObject *)&PyBaseObject_Type);
    if (template_name == NULL || plain_class == NULL)
        OUT_OF_MEMORY();
    store_miss_glue = psyco_aligned_call_glue(cimpl_store_miss);
    load_miss_glue = psyco_aligned_call_glue(cimpl_load_miss);
#if LE_MANAGED_VALUES
    managed_load_miss_glue = psyco_aligned_call_glue(cimpl_managed_load_miss);
    managed_store_miss_glue =
        psyco_aligned_call_glue(cimpl_managed_store_miss);
#endif
}

/*** Freeing blocks as their last local and link go (compact.h) ***/

/* whether level 'level' or one it is inlined in has a mark taken: blocks
   made after it are its machine frame's, which no caller holds */
static bool
frame_marked(PsycoObject *po)
{
    int level;
    vinfo_t **items = po->vlocals.items;
    int count = po->vlocals.count;
    for (level = po->pr.inline_depth; level >= 0; level--) {
        vinfo_t *m, *rec;
        if (count <= INDEX_LOC_LOCALS_PLUS)
            return false;
        m = items[INDEX_LOC_REGION];
        if (m != NULL)
            return !region_unmarked(m);
        if (level == 0)
            break;
        rec = items[INDEX_LOC_INLINING];
        if (rec == NULL || rec->array->count < TOTAL_LOC_INLINE)
            return false;
        items = rec->array->items + TOTAL_LOC_INLINE;
        count = rec->array->count - TOTAL_LOC_INLINE;
    }
    return false;
}

/* the layout of compact instance v where it is known and of an
   instance's block with slots, not reserved; else NULL */
static le_layout_t *
known_layout(vinfo_t *v)
{
    vinfo_t *vl = v->array->items[iCOMPACT_LAYOUT];
    le_layout_t *l;
    if (vl == NULL || !is_compiletime(vl->source))
        return NULL;
    l = (le_layout_t *)CompileTime_Get(vl->source)->value;
    if (l->tp == &PyList_Type || l->reserved || l->nslots == 0 ||
        l->ops != NULL)
        return NULL;
    return l;
}

DEFINEFN
void
PsycoInstance_Dropped(PsycoObject *po, vinfo_t *v)
{
    int k = po->pr.ndropped;
    vinfo_t *b;
    bool mine;
    if (!PsycoInstance_IsCompact(v) || v->array->count <= iCOMPACT_BLOCK)
        return;
    b = v->array->items[iCOMPACT_BLOCK];
    if (b == NULL || !is_runtime(b->source))
        return;
    mine = compact_mine(v);
    /* one it didn't make, it can free only where it has a mark */
    if (k >= LE_DROPPED_MAX || (!mine && !frame_marked(po))) {
        if (b->refcount == 1)
            psyco_stack_word_clear(po, b);
        return;
    }
    vinfo_incref(b);
    po->pr.dropped[k] = b;
    po->pr.dropped_layout[k] = known_layout(v);
    if (mine)
        po->pr.dropped_mine |= 1 << k;
    else
        po->pr.dropped_mine &= ~(1 << k);
    if (compact_own_layout(v))
        po->pr.dropped_own |= 1 << k;
    else
        po->pr.dropped_own &= ~(1 << k);
    po->pr.ndropped = k + 1;
}

/* the blocks of the compact instances in 'a', each once, into out[n...],
   up to 'max'; the new n. *deep is set where it couldn't look everywhere. */
static int
live_walk(vinfo_array_t *a, int depth, vinfo_t **out, int n, int max,
          bool *deep)
{
    int i, j;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (PsycoInstance_IsCompact(v)) {
            vinfo_t *b = v->array->items[iCOMPACT_BLOCK];
            for (j = 0; j < n && j < max && out[j] != b; j++);
            if (j < n && j < max)
                continue;
            if (n < max)
                out[n] = b;
            n++;
        }
        else if (v->array != NullArray) {
            if (depth >= NESTED_WEIGHT_END)
                *deep = true;
            else
                n = live_walk(v->array, depth + 1, out, n, max, deep);
        }
    }
    return n;
}

/* the frame's mark for le_compact_free_dropped: -1 where it has none */
static vinfo_t *
free_mark(PsycoObject *po)
{
    vinfo_t **slot = region_slot(po), *m = slot != NULL ? *slot : NULL;
    if (m == NULL || region_unmarked(m))
        return vinfo_new(CompileTime_New(-1L));
    vinfo_incref(m);
    return m;
}

/* block, its count holding its size, freed: the tomb in its head's low
   half, and put on le_compact_pending through its first slot (compact.h) */
static bool
pend(PsycoObject *po, vinfo_t *block)
{
    vinfo_t *tomb = vinfo_new(CompileTime_New((long)LE_COMPACT_TOMB));
    vinfo_t *at = vinfo_new(CompileTime_New((long)&le_compact_pending));
    vinfo_t *next;
    bool ok =
        psyco_put_field_offset(po, block, COMPACT_dword, COMPACT_HEAD, tomb);
    vinfo_decref(tomb, po);
    next = ok ? psyco_get_field_offset(po, at, COMPACT_word, 0) : NULL;
    ok = next != NULL &&
         psyco_put_field_offset(po, block, COMPACT_word, COMPACT_SLOT(0),
                                next) &&
         psyco_put_field_offset(po, at, COMPACT_word, 0, block);
    vinfo_xdecref(next, po);
    vinfo_decref(at, po);
    return ok;
}

/* block, of layout l, its count zero and no longer referred to, freed,
   its size in its count */
static bool
raw_free(PsycoObject *po, vinfo_t *block, le_layout_t *l)
{
    if (!ALL_CHECKS && 2 + l->nslots + l->reserved < LE_FREE_SIZES) {
        psyco_compact_free_raw(po, block, l);
        return true;
    }
#if ALL_CHECKS
    if (!verify_word(po, le_verify_free, block, "free in compiled code"))
        return false;
#endif
    psyco_int32_or_in(po, block, offsetof(le_compact_t, meta),
                      2 + (long)l->nslots);
    return pend(po, block);
}

/* the word at 'address', read at run time */
static vinfo_t *
global_word(PsycoObject *po, void *address)
{
    vinfo_t *addr = vinfo_new(CompileTime_New((long)address));
    vinfo_t *w = psyco_get_field_offset(po, addr, FMUT(DEF_ARRAY(long, 0)), 0);
    vinfo_decref(addr, po);
    return w;
}

/* the condition that a block of 'meta' was made after the frame's mark */
static condition_code_t
seq_after(PsycoObject *po, vinfo_t *meta, vinfo_t *vmark)
{
    condition_code_t cc = CC_ERROR;
    vinfo_t *seq = integer_urshift_i(po, meta, LE_COUNT_BITS);
    if (seq != NULL)
        cc = integer_cmp(po, seq, vmark, Py_GT | COMPARE_UNSIGNED);
    vinfo_xdecref(seq, po);
    return cc;
}

static vinfo_t *
meta_of(PsycoObject *po, vinfo_t *block)
{
#if ALL_CHECKS
    if (psyco_generic_call(po, le_verify_meta, CfNoReturnValue | CfNoPython,
                           "v", block) == NULL)
        return NULL;
#endif
    return psyco_get_field_offset(po, block, FMUT(DEF_ARRAY(long, 0)),
                                  offsetof(le_compact_t, meta));
}

/* the condition that block was made after the frame's mark */
static condition_code_t
made_after(PsycoObject *po, vinfo_t *block, vinfo_t *vmark)
{
    condition_code_t cc;
    vinfo_t *meta = meta_of(po, block);
    if (meta == NULL)
        return CC_ERROR;
    cc = seq_after(po, meta, vmark);
    vinfo_decref(meta, po);
    return cc;
}

/* v & bits */
static vinfo_t *
and_i(PsycoObject *po, vinfo_t *v, long bits)
{
    vinfo_t *b = vinfo_new(CompileTime_New(bits)), *r = integer_and(po, v, b);
    vinfo_decref(b, po);
    return r;
}

DEFINEFN
bool
PsycoCompact_Link(PsycoObject *po, vinfo_t *w)
{
    vinfo_t *c, *meta, *x;
    condition_code_t cc;
    bool ok;
#if ALL_CHECKS
    if (!verify_word(po, le_verify_word, w, "link"))
        return false;
#endif
    c = integer_add_i(po, w, -LE_COMPACT_TAG, true);
    if (c == NULL)
        return false;
    meta = meta_of(po, c);
    x = meta == NULL ? NULL : and_i(po, meta, LE_COUNT_MAX);
    cc = x == NULL ? CC_ERROR : integer_cmp_i(po, x, LE_COUNT_MAX, Py_EQ);
    vinfo_xdecref(x, po);
    ok = cc != CC_ERROR;
    if (ok && !runtime_condition_f(po, cc)) {
        x = integer_add_i(po, meta, 1, true);
        ok = x != NULL &&
             psyco_put_field_offset(po, c, FMUT(DEF_ARRAY(long, 0)),
                                    offsetof(le_compact_t, meta), x);
        vinfo_xdecref(x, po);
    }
    vinfo_xdecref(meta, po);
    vinfo_decref(c, po);
    return ok;
}

DEFINEFN
bool
PsycoCompact_Unlink(PsycoObject *po, vinfo_t *w)
{
    vinfo_t *c, *meta, *x;
    condition_code_t cc;
    bool ok;
#if ALL_CHECKS
    if (!verify_word(po, le_verify_unlink, w, "unlink"))
        return false;
#endif
    c = integer_add_i(po, w, -LE_COMPACT_TAG, true);
    if (c == NULL)
        return false;
    meta = meta_of(po, c);
    x = meta == NULL ? NULL : and_i(po, meta, LE_COUNT_MAX);
    cc = x == NULL ? CC_ERROR : integer_cmp_i(po, x, LE_COUNT_MAX, Py_EQ);
    vinfo_xdecref(x, po);
    ok = cc != CC_ERROR;
    if (ok && !runtime_condition_f(po, cc)) {
        x = integer_add_i(po, meta, -1, true);
        ok = x != NULL &&
             psyco_put_field_offset(po, c, FMUT(DEF_ARRAY(long, 0)),
                                    offsetof(le_compact_t, meta), x);
        vinfo_xdecref(x, po);
    }
    vinfo_xdecref(meta, po);
    vinfo_decref(c, po);
    return ok;
}

#define INLINE_OBJECT_SLOTS 4
#define INLINE_LIVE 8

/* block, of layout l, its count zero and no local's, freed in compiled code
   where each object slot holds a real object, whose reference goes, or a
   compact block that stays (counted elsewhere too, or a live local's) or
   is of a raw layout and goes with it, as CPython's
   dealloc would take it: 1 where it was, 0 where le_compact_free_dropped
   must walk it, -1 on an error. A block in two slots goes to C. */
static int
inline_free(PsycoObject *po, vinfo_t *block, le_layout_t *l, vinfo_t *vmark,
            vinfo_t **live, int nlive)
{
    vinfo_t *child[INLINE_OBJECT_SLOTS], *meta[INLINE_OBJECT_SLOTS];
    vinfo_t *size[INLINE_OBJECT_SLOTS], *real[INLINE_OBJECT_SLOTS], *x;
    int n = 0, s, i, r = -1;
    condition_code_t cc;
    for (s = 0; s < l->nslots; s++) n += l->kinds[s] == LE_SLOT_OBJECT;
    if (n > INLINE_OBJECT_SLOTS || nlive > INLINE_LIVE)
        return 0;
    memset(child, 0, sizeof(child));
    memset(meta, 0, sizeof(meta));
    memset(size, 0, sizeof(size));
    memset(real, 0, sizeof(real));
    cc = psyco_int32_differs_in(po, block, COMPACT_HEAD, (long)l);
    if (cc == CC_ERROR)
        return -1;
    if (runtime_condition_f(po, cc))
        return 0;
#if ALL_CHECKS
    if (!verify_word(po, le_verify_free, block, "free in compiled code"))
        return -1;
#endif
    for (s = n = 0; s < l->nslots; s++) {
        vinfo_t *w;
        if (l->kinds[s] != LE_SLOT_OBJECT)
            continue;
        w = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s));
        x = w == NULL ? NULL : and_i(po, w, LE_COMPACT_TAG);
        cc = x == NULL ? CC_ERROR : integer_cmp_i(po, x, 0, Py_EQ);
        vinfo_xdecref(x, po);
        if (cc == CC_ERROR) {
            vinfo_xdecref(w, po);
            goto out;
        }
        if (runtime_condition_f(po, cc)) {
            /* a real object, its reference dropped as the block goes */
            real[n++] = w;
            cc = integer_cmp_i(po, w, 0, Py_EQ);
            if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
                r = cc == CC_ERROR ? -1 : 0;
                goto out;
            }
            continue;
        }
        child[n] = integer_add_i(po, w, -LE_COMPACT_TAG, true);
        vinfo_decref(w, po);
        if (child[n] == NULL)
            goto out;
        for (i = 0; i < n; i++) {
            if (child[i] == NULL)
                continue;
            cc = integer_cmp(po, child[n], child[i], Py_EQ);
            if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
                r = cc == CC_ERROR ? -1 : 0;
                n++;
                goto out;
            }
        }
        meta[n] = meta_of(po, child[n]);
        x = meta[n] == NULL ? NULL : and_i(po, meta[n], LE_COUNT_MAX);
        n++;
        if (x == NULL)
            goto out;
        cc = integer_cmp_i(po, x, 1, Py_NE);
        if (cc != CC_ERROR && runtime_condition_f(po, cc)) {
            /* counted elsewhere too: it stays, unless its count is stuck */
            cc = integer_cmp_i(po, x, LE_COUNT_MAX, Py_EQ);
            vinfo_decref(x, po);
            if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
                r = cc == CC_ERROR ? -1 : 0;
                goto out;
            }
            continue;
        }
        vinfo_decref(x, po);
        if (cc == CC_ERROR)
            goto out;
        for (i = 0; i < nlive; i++) {
            cc = integer_cmp(po, child[n - 1], live[i], Py_EQ);
            if (cc == CC_ERROR)
                goto out;
            if (runtime_condition_f(po, cc))
                break;
        }
        if (i < nlive)
            continue; /* a live local's: freed as that goes */
        /* only this slot refers to it: it goes, where of a raw layout and
           still compact, now where made after the mark */
        x = psyco_get_field_offset(po, child[n - 1], COMPACT_dword,
                                   COMPACT_HEAD);
        if (x == NULL)
            goto out;
        {
            vinfo_t *t = and_i(po, x, LE_COMPACT_TAG);
            cc = t == NULL ? CC_ERROR : integer_cmp_i(po, t, 0, Py_NE);
            vinfo_xdecref(t, po);
        }
        if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
            vinfo_decref(x, po);
            r = cc == CC_ERROR ? -1 : 0;
            goto out;
        }
        size[n - 1] = psyco_get_field_offset(po, x, LAYOUT_word,
                                             offsetof(le_layout_t, raw));
        vinfo_decref(x, po);
        cc = size[n - 1] == NULL ? CC_ERROR
                                 : integer_cmp_i(po, size[n - 1], 0, Py_EQ);
        if (cc == CC_ERROR || runtime_condition_f(po, cc)) {
            r = cc == CC_ERROR ? -1 : 0;
            goto out;
        }
        cc = seq_after(po, meta[n - 1], vmark);
        if (cc == CC_ERROR)
            goto out;
        if (!runtime_condition_t(po, cc)) {
            /* an outer frame's, freed at its region's end: holding no
               reference, it is not missed till then */
            vinfo_decref(size[n - 1], po);
            size[n - 1] = NULL;
        }
    }
    /* nothing runs from here: each child's count down by this block's
       link, those that go freed as it is */
    for (i = 0; i < n; i++) {
        bool ok;
        if (child[i] == NULL)
            continue;
        if (size[i] == NULL) {
            x = integer_add_i(po, meta[i], -1, true);
            ok = x != NULL &&
                 psyco_put_field_offset(po, child[i], FMUT(DEF_ARRAY(long, 0)),
                                        offsetof(le_compact_t, meta), x);
            vinfo_xdecref(x, po);
        }
        else {
            vinfo_t *m = integer_add(po, meta[i], size[i], false);
            x = m == NULL ? NULL : integer_add_i(po, m, -1, true);
            vinfo_xdecref(m, po);
            ok = x != NULL &&
                 psyco_put_field_offset(po, child[i], FMUT(DEF_ARRAY(long, 0)),
                                        offsetof(le_compact_t, meta), x) &&
                 pend(po, child[i]);
            vinfo_xdecref(x, po);
        }
        if (!ok)
            goto out;
    }
    if (!raw_free(po, block, l))
        goto out;
    /* then the real objects' references, in slot order, a tuple's last
       to first, as CPython's deallocs take them: what their deallocs run
       finds the blocks freed */
    for (i = 0; i < n; i++) {
        int at = l->tp == &PyTuple_Type ? n - 1 - i : i;
        if (real[at] != NULL)
            psyco_decref_rt(po, real[at]);
    }
    r = 1;
out:
    for (i = 0; i < n; i++) {
        vinfo_xdecref(real[i], po);
        vinfo_xdecref(child[i], po);
        vinfo_xdecref(meta[i], po);
        vinfo_xdecref(size[i], po);
    }
    return r;
}

DEFINEFN
bool
PsycoInstance_Flush(PsycoObject *po)
{
    vinfo_t *dropped[LE_DROPPED_MAX], *kept[LE_DROPPED_MAX];
    le_layout_t *raw[LE_DROPPED_MAX];
    vinfo_t *live_items[64], *vmark = NULL;
    int k = po->pr.ndropped, nlive, i, j, n = 0;
    unsigned mine = po->pr.dropped_mine, kept_mine = 0;
    unsigned owns = po->pr.dropped_own, kept_own = 0;
    bool unlinked = po->pr.unlinked, deep = false, ok = true;
    condition_code_t cc;
    vinfo_array_t *words;
    if (k == 0 && !unlinked)
        return true;
    memcpy(dropped, po->pr.dropped, k * sizeof(*dropped));
    po->pr.ndropped = 0;
    po->pr.unlinked = 0;
    nlive = live_walk(&po->vlocals, 0, live_items, 0, 64, &deep);
    /* where the locals aren't all known, the blocks wait for the
       region's end */
    if (deep || nlive > 64)
        goto done;
    /* a block a local still holds is known not to go; only one whose
       count is zero may */
    for (i = 0; i < k; i++) {
        for (j = 0; j < nlive && live_items[j] != dropped[i]; j++);
        if (j < nlive)
            continue;
        for (j = 0; j < n && kept[j] != dropped[i]; j++);
        if (j < n)
            continue;
        if ((mine >> i) & 1)
            kept_mine |= 1 << n;
        raw[n] = po->pr.dropped_layout[i];
        if ((owns >> i) & 1)
            kept_own |= 1 << n;
        kept[n++] = dropped[i];
    }
    vmark = free_mark(po);
    for (i = 0; i < n; i++) {
#if ALL_CHECKS
        if (psyco_generic_call(po, le_verify_meta,
                               CfNoReturnValue | CfNoPython, "v",
                               kept[i]) == NULL) {
            ok = false;
            goto done;
        }
#endif
        cc = psyco_int16_nonzero_in(po, kept[i], offsetof(le_compact_t, meta));
        if (cc == CC_ERROR) {
            ok = false;
            goto done;
        }
        if (!runtime_condition_f(po, INVERT_CC(cc)))
            continue;
        /* one it didn't make goes only where made after the mark */
        if (!((kept_mine >> i) & 1)) {
            cc = made_after(po, kept[i], vmark);
            if (cc == CC_ERROR) {
                ok = false;
                goto done;
            }
            if (!runtime_condition_t(po, cc))
                continue;
        }
        if (raw[i] != NULL || ((kept_own & kept_mine) >> i & 1)) {
            /* another value of the frame may be the same block, as a
               callee may return the block it was given: one a live local
               holds is freed as that goes */
            if (nlive > INLINE_LIVE)
                goto free;
            for (j = 0; j < nlive; j++) {
                cc = integer_cmp(po, kept[i], live_items[j], Py_EQ);
                if (cc == CC_ERROR) {
                    ok = false;
                    goto done;
                }
                if (runtime_condition_f(po, cc))
                    break;
            }
            if (j < nlive)
                continue;
        }
        if ((kept_own & kept_mine) >> i & 1) {
            /* one of its own code's layouts, which closes it */
            if (psyco_generic_call(po, le_compact_close_dropped,
                                   CfNoReturnValue | CfNoPython, "v",
                                   kept[i]) == NULL) {
                ok = false;
                goto done;
            }
            continue;
        }
        if (raw[i] != NULL && raw[i]->raw != 0) {
            /* still compact, of that layout: freed here, nothing to walk */
            cc = psyco_int32_differs_in(
                po, kept[i], offsetof(le_compact_t, head), (long)raw[i]);
            if (cc == CC_ERROR) {
                ok = false;
                goto done;
            }
            if (runtime_condition_f(po, cc))
                goto free;
            if (!raw_free(po, kept[i], raw[i])) {
                ok = false;
                goto done;
            }
            continue;
        }
        if (raw[i] != NULL) {
            int r = inline_free(po, kept[i], raw[i], vmark, live_items, nlive);
            if (r < 0) {
                ok = false;
                goto done;
            }
            if (r > 0)
                continue;
        }
        goto free;
    }
    /* an unmarked frame owns no block: those listed are its callers' */
    if (unlinked && !is_compiletime(vmark->source)) {
        vinfo_t *top;
        cc = psyco_int32_nonzero_at(po, &le_compact_nzero);
        if (cc == CC_ERROR) {
            ok = false;
            goto done;
        }
        if (runtime_condition_f(po, cc))
            goto free;
        top = global_word(po, &le_compact_zero_max);
        cc = top == NULL
                 ? CC_ERROR
                 : integer_cmp(po, top, vmark, Py_GT | COMPARE_UNSIGNED);
        vinfo_xdecref(top, po);
        if (cc == CC_ERROR) {
            ok = false;
            goto done;
        }
        if (runtime_condition_f(po, cc))
            goto free;
    }
    goto done;
free:
    words = array_new(n + nlive);
    for (i = 0; i < n; i++)
        words->items[i] =
            (kept_mine >> i) & 1
                ? (vinfo_incref(kept[i]), kept[i])
                : integer_add_i(po, kept[i], LE_COMPACT_TAG, true);
    for (i = 0; i < nlive; i++) {
        vinfo_incref(live_items[i]);
        words->items[n + i] = live_items[i];
    }
    ok = psyco_generic_call(po, le_compact_free_dropped,
                            CfNoReturnValue | CfNoPython, "vlli", vmark,
                            (long)n, (long)nlive, words) != NULL;
    array_delete(words, po);
done:
    vinfo_xdecref(vmark, po);
    for (i = 0; i < k; i++) block_release(po, dropped[i]);
    return ok;
}

DEFINEFN
void
PsycoInstance_ForgetDropped(PsycoObject *po)
{
    drop_notes(po);
}
