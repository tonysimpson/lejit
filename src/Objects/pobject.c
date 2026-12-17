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
#include "pclassobject.h"
#include "pexcobject.h"
#include "pdictobject.h"
#include "pfloatobject.h"
#include "pfuncobject.h"
#include "plistobject.h"
#include "ptupleobject.h"
#include "ptypeobject.h"
#include "punicodeobject.h"
#include "pstrbuild.h"
#include "../segments.h"
#include "../initialize.h"
#include "../compact.h"
#include "../blockmem.h"
#include "../Python/frames.h"
#include "../generators.h"
#include "../psyfunc.h"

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
    if (!PsycoCompact_LinkResolve(po, vi))
        return NULL;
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
       the frame goes on in ceval from here (a generator's body in its
       generator), or a fused generator expression stops being fused */
    if (psyco_generator_mode(po) != GENEXPR_INLINED &&
        psyco_frame_by_record(po))
        promotion = &psyco_interp_pyobj_promotion;
    else if (psyco_generator_mode(po) != 0)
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
   (iOB_TYPE), kept while the value lives, across calls and frees:
   assigning __class__ hands every compiled frame to ceval
   (Python/frames.c:class_set). The replay of the rest of an instruction
   to where ceval takes the frame over (po->pr.class_unchecked) forgets the
   known types that can change as each instruction ends, and their next
   use promotes again, as are the constants' checked types
   (Psyco_ConstantType). Depends only on the compile-time state, so a
   replay forgets the same.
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
    /* a hand-off's replay reads classes again until it hands the frame
       over, the instructions of levels out from the call's included */
    if (!po->pr.handing_off)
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
   its type is known only behind a run-time check at the start of each
   block (Psyco_ForgetConstantClasses), as the code serves every frame that
   reaches it; within a block a frame relies on it, as on a run-time
   value's, until a __class__ assignment hands the frame to ceval. Only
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
    /* a value of many types at this site is tested by CPython's call */
    switch (Psyco_NeedTypeMega(po, vi, &tp)) {
        case 1:
            break;
        case 0:
            return psyco_generic_call(po, PyObject_IsTrue, CfCommonInquiry,
                                      "v", vi);
        default:
            return NULL;
    }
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
getattr_as(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name, bool method);
static vinfo_t *
mega_getattr(PsycoObject *po, vinfo_t *obj, vinfo_t *vname);
static int
cimpl_mega_method(PyObject *obj, PyObject *name, PyObject *out[]);
static bool
take_back_at(PsycoObject *po, vinfo_t *obj, PyObject *name);

/* The type of 'obj' as a constant, promoted for at most MEGAMORPHIC_MAX
   types at a site: 1 (*tp set), 0 (megamorphic: stay generic), or -1. A
   heap type made a constant stays alive with the code, so the bound also
   limits how many classes a site keeps. */
DEFINEFN int
Psyco_NeedTypeMega(PsycoObject *po, vinfo_t *obj, PyTypeObject **tp)
{
    vinfo_t *vtp;
    if (!PsycoCompact_LinkResolve(po, obj))
        return -1;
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
    if (!PsycoCompact_LinkResolve(po, obj))
        return -1;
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
        *meth = getattr_as(po, o, attr_name, true);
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

/* Whether 'd' is one of object's own methods that compiled code calls as
   the default operation it stands for: the wrappers of __getattribute__,
   __setattr__, __delattr__ and __init__ (pwrapperdescr_call), and __new__
   (ptypeobject.c's meta of tp_new_wrapper); with 'name' not NULL, the one
   of that name, else NULL. Loaded from object they are always the ones in
   its dict (type's own are not data descriptors), which nothing changes. */
static PyObject *object_new_method;

static PyObject *
object_method(PyObject *d, PyObject *name)
{
    void *w;
    if (name != NULL) {
        if (!PyUnicode_CheckExact(name))
            return NULL;
        d = PyDict_GetItem(le_type_dict(&PyBaseObject_Type), name);
    }
    if (d == NULL)
        return NULL;
    if (d == object_new_method)
        return d;
    if (Py_TYPE(d) != &PyWrapperDescr_Type ||
        PyDescr_TYPE(d) != &PyBaseObject_Type)
        return NULL;
    w = ((PyWrapperDescrObject *)d)->d_wrapped;
    if (w != (void *)PyObject_GenericGetAttr &&
        w != (void *)PyObject_GenericSetAttr &&
        w != (void *)PyBaseObject_Type.tp_init)
        return NULL;
    return d;
}

/* type_getattro's result for a static type 'cls', where it is the same
   object at every load, else NULL: an attribute in cls's MRO that isn't a
   descriptor, or a slot wrapper or method descriptor, which give
   themselves with no instance, unless type has a data descriptor of that
   name. Nothing changes a static type's dict or MRO. */
static PyObject *
static_type_attr(PyTypeObject *cls, PyObject *name)
{
    PyObject *meta = _PyType_Lookup(&PyType_Type, name);
    PyObject *d;
    PyTypeObject *dtp;
    if (meta != NULL && Py_TYPE(meta)->tp_descr_set != NULL)
        return NULL;
    d = _PyType_Lookup(cls, name);
    if (d == NULL)
        return NULL;
    dtp = Py_TYPE(d);
    if (dtp->tp_descr_get == NULL || dtp == &PyWrapperDescr_Type ||
        dtp == &PyMethodDescr_Type)
        return d;
    return NULL;
}

/* o.name for an 'o' whose type is type: static_type_attr's constant,
   with o promoted where it is a static type (type(x).attr). NULL when not
   taken, and on an error (PycException_Occurred). */
static vinfo_t *
static_type_load(PsycoObject *po, vinfo_t *o, vinfo_t *vname)
{
    PyObject *cls, *d;
    if (is_virtualtime(o->source) || PsycoInstance_IsCompact(o) ||
        !is_compiletime(vname->source) ||
        !PyUnicode_CheckExact(
            (PyObject *)CompileTime_Get(vname->source)->value))
        return NULL;
    if (psyco_atcompiletime_static_type(po, o, &cls) <= 0 ||
        Psyco_TypeMutable((PyTypeObject *)cls))
        return NULL;
    d = static_type_attr((PyTypeObject *)cls,
                         (PyObject *)CompileTime_Get(vname->source)->value);
    if (d == NULL)
        return NULL;
    Py_INCREF(d);
    return vinfo_new(CompileTime_NewSk(sk_new((long)d, SkFlagPyObj)));
}

DEFINEFN
vinfo_t *
PsycoObject_GetAttr(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name)
{
    return getattr_as(po, o, attr_name, false);
}

/* 'method': the load of a method call's attribute (LOAD_METHOD), which
   makes no bound method of a function found on the type where the type has
   changed since compiling, as ceval's makes none: one made between the
   load and the call could start a collection there */
static vinfo_t *
getattr_as(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name, bool method)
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
    /* a class whose metaclass is a heap type whose load is type's */
    if (r > 0 && (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
        is_compiletime(o->source) && PyType_IsSubtype(tp, &PyType_Type) &&
        (((PyTypeObject *)CompileTime_Get(o->source)->value)->tp_flags &
         Py_TPFLAGS_HEAPTYPE)) {
        bool type_load = tp->tp_getattro == PyType_Type.tp_getattro;
        LE_LOG_READ(po, type_load, 0);
        if (type_load)
            return class_getattr(po, o, attr_name);
    }
    if (r > 0 && ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
                  tp->tp_getattro == PyObject_GenericGetAttr))
        return generic_getattr(
            po, o, attr_name,
            method ? (void *)cimpl_get_method : (void *)PyObject_GetAttr);
    if (r > 0 && tp == &PyType_Type && is_compiletime(o->source) &&
        (((PyTypeObject *)CompileTime_Get(o->source)->value)->tp_flags &
         Py_TPFLAGS_HEAPTYPE))
        return class_getattr(po, o, attr_name);
    if (r > 0 && tp == &PyType_Type && is_compiletime(o->source) &&
        CompileTime_Get(o->source)->value == (long)&PyBaseObject_Type) {
        PyObject *d = object_method(
            NULL, (PyObject *)CompileTime_Get(attr_name->source)->value);
        if (d != NULL) {
            Py_INCREF(d);
            return vinfo_new(CompileTime_NewSk(sk_new((long)d, SkFlagPyObj)));
        }
    }
    if (r > 0 && tp == &PyType_Type) {
        vinfo_t *v = static_type_load(po, o, attr_name);
        if (v != NULL || PycException_Occurred(po))
            return v;
    }
generic:
    return psyco_generic_call(po, PyObject_GetAttr, CfCommonNewRefPyObject,
                              "vv", o, attr_name);
}

static PyObject *
cimpl_lookup_attr(PyObject *obj, PyObject *name);

DEFINEFN
vinfo_t *
PsycoObject_LookupAttr(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name)
{
    PyTypeObject *tp;
    vinfo_t *v;
    int r = Psyco_NeedTypeMega(po, o, &tp);
    if (r < 0)
        return NULL;
    if (r > 0 && tp == &PyType_Type) {
        v = static_type_load(po, o, attr_name);
        if (v != NULL || PycException_Occurred(po))
            return v;
    }
    if (r > 0 && is_compiletime(attr_name->source) &&
        PyUnicode_CheckExact(
            (PyObject *)CompileTime_Get(attr_name->source)->value) &&
        ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
         tp->tp_getattro == PyObject_GenericGetAttr))
        v = generic_getattr(po, o, attr_name, cimpl_lookup_attr);
    else
        v = psyco_generic_call(po, cimpl_lookup_attr,
                               CfReturnTypePtr | CfNewRef | CfPyErrCheckNull,
                               "vv", o, attr_name);
    /* an AttributeError from a descriptor or a property's getter (a hook
       inlined gives its own, LE_INLINE_CONT_ABSENT) */
    if (v == NULL && PycException_Occurred(po) && PycException_IsPython(po) &&
        !PycException_Is(po, &EInline)) {
        r = runtime_NON_NULL_t(po,
                               PycException_Matches(po, PyExc_AttributeError));
        if (r != true)
            return NULL;
        PycException_Clear(po);
        v = psyco_vi_Zero();
    }
    return v;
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
     must not set the shared guard, and checks one that never holds or,
     where class spots are made, the shared one as it is (replay_guard).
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
typedef struct attr_guard_s {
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

/* whether 'guard' holds tp's state as it is now */
static bool
guard_holds_now(attr_guard_t *guard, PyTypeObject *tp)
{
    return version_tag_valid(tp) && guard->tag == tp->tp_version_tag &&
           guard->flags == tp->tp_flags;
}

#if LE_CLASS_SPOTS
/* the class's spot was made a jump: its state changed */
typedef struct {
    PyTypeObject *tp; /* borrowed: the piece holds it */
} class_spot_t;

static code_t *
class_spot_tripped(class_spot_t *c)
{
    return psyco_do_respawn(c, sizeof(*c));
}
#endif

/* Whether class tp no longer has the state 'state', as the first check of
   the class on a path: true on the path that goes on where it changed.
   With LeJIT's type watcher, compiled code checks nothing: the check is a
   spot, a nop that the watcher makes a jump to that path when the class
   changes (frames.c:class_changed), as it hands off the frames running
   then. The piece holds the class, so no other class takes its address
   while the spot is listed. Where the path doesn't watch the class
   ('watched' false, class_watched), a run-time check of its version tag
   and flags. */
static bool
class_spot_or_check(PsycoObject *po, PyTypeObject *tp, attr_guard_t *state,
                    bool watched)
{
#if LE_CLASS_SPOTS
    if (watched) {
        condition_code_t cc = psyco_global_spot(po);
        class_spot_t *c;
        if (detect_respawn(po))
            return true;
        c = (class_spot_t *)psyco_prepare_respawn_ex(
            po, cc, &class_spot_tripped, sizeof(class_spot_t));
        if (c != NULL) {
            code_t *end = psyco_respawn_jump_end(c, sizeof(*c));
            c->tp = tp;
            le_piece_pin((PyObject *)tp);
            le_class_spot_new(end - SIZE_OF_FAR_JUMP, le_jump_target(end), tp);
        }
        return false;
    }
#endif
    (void)watched;
    return runtime_condition_f(
        po, psyco_type_guard(po, tp, &state->flags, &state->tag));
}

/* Whether a path may rely on class tp's state from its first check until
   the path ends, a change to it handing off the frames running then:
   where LeJIT has a type watcher, unless the class changed
   LE_GLOBAL_SPOT_TRIPS times (a counter), as a global that keeps changing
   is loaded at run time (pycompiler.c:global_churns). Such a class is
   checked as where there is no watcher, and its changes hand nothing off
   (frames.c:class_changed). A replay decides as its compile did. */
static bool
class_watched(PsycoObject *po, PyTypeObject *tp)
{
    bool watched = false;
#if LE_HAS_TYPE_WATCHERS
    watched = le_class_watcher >= 0;
#endif
#if LE_CLASS_SPOTS
    watched = watched && le_class_spot_trips(tp) < LE_GLOBAL_SPOT_TRIPS;
    LE_LOG_READ(po, watched, 0);
#endif
    (void)po;
    (void)tp;
    return watched;
}

/* The type differs from the guard's: a condition code. A path checks a
   class's state once until something that can change a class is emitted
   (LE_TYPES_MAY_CHANGE), or, where a type watcher hands off the frames
   running when a class it watches changes, until the path ends
   (frames.c:le_class_watch): the first guard of the class compares it with a
   state of its own, set to the class's state now and never changed, which
   stands for every guard of the class after it on the path whose record
   holds that same state when compiled, as each fact a record stands for
   depends only on the class's state. A record that doesn't hold it keeps
   its own check. The first guard's failed path checks each guard on its
   own, as before. A class not watched (class_watched) is forgotten
   again by anything that may change a class. Which guards are left out
   depends on the state of classes when compiling, so it is logged for a
   replay; the state's address is logged too, so that a block respawned
   from a replay leaves out guards after it as the first compile did. */
static condition_code_t
type_changed(PsycoObject *po, PyTypeObject *tp, attr_guard_t *guard)
{
    int i, n = po->pr.types_checked;
    attr_guard_t *state = NULL;
    char known;
    bool watched;
    for (i = 0; i < n; i++)
        if (po->pr.type_checked[i].tp == tp)
            break;
    if (i < n) {
        state = po->pr.type_checked[i].state;
        known = state != NULL && guard_holds_now(state, tp) &&
                guard_holds_now(guard, tp);
        LE_LOG_READ(po, known, 0);
        if (known)
            return CC_ALWAYS_FALSE;
        return psyco_type_guard(po, tp, &guard->flags, &guard->tag);
    }
    known = n < LE_TYPES_CHECKED && guard_holds_now(guard, tp);
    LE_LOG_READ(po, known, 0);
    if (!known)
        return psyco_type_guard(po, tp, &guard->flags, &guard->tag);
    if (!is_respawning(po)) {
        state =
            le_piece_arena_alloc(le_compiler()->piece, sizeof(attr_guard_t));
        *state = *guard;
    }
    LE_LOG_READ(po, state, 0);
    watched = class_watched(po, tp);
    if (watched)
        le_class_watch(tp);
    po->pr.type_checked[n].tp = tp;
    po->pr.type_checked[n].unwatched = !watched;
    po->pr.types_checked = n + 1;
    if (class_spot_or_check(po, tp, state, watched)) {
        po->pr.type_checked[n].state = NULL;
        return psyco_type_guard(po, tp, &guard->flags, &guard->tag);
    }
    po->pr.type_checked[n].state = state;
    return CC_ALWAYS_FALSE;
}

DEFINEFN bool
Psyco_ClassStateWatched(PsycoObject *po, PyTypeObject *tp)
{
#if LE_HAS_TYPE_WATCHERS
    int i;
    if (le_class_watcher < 0)
        return false;
    for (i = 0; i < po->pr.types_checked; i++)
        if (po->pr.type_checked[i].tp == tp)
            return po->pr.type_checked[i].state != NULL &&
                   !po->pr.type_checked[i].unwatched;
#endif
    (void)po;
    (void)tp;
    return false;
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

/* whether instances of tp have a dict, or values in its place */
static bool
instance_has_dict(PyTypeObject *tp)
{
#ifdef Py_TPFLAGS_MANAGED_DICT
    if (tp->tp_flags & Py_TPFLAGS_MANAGED_DICT)
        return true;
#endif
    return tp->tp_dictoffset != 0;
}

/* the most attributes a virtual or compact instance has */
#define INST_SLOTS_MAX 16 /* the order packs a slot in 4 bits */

/* The members __slots__ gave heap class tp and its bases: into 'defs',
   base classes' first, which is their order in the object; their number,
   or -1 where a class in its MRO but object is a static type, or there is
   a member that isn't an object one, more than INST_SLOTS_MAX, or two of
   one name. They are the first slots of its layout. A member is the slot
   of the attribute only where the class's lookup of its name finds its
   descriptor (member_slot). */
static int
class_members_scan(PyTypeObject *tp, PyMemberDef **defs)
{
    PyObject *mro = tp->tp_mro;
    Py_ssize_t i;
    int n = 0, k;
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || tp->tp_itemsize != 0 ||
        mro == NULL || !PyTuple_Check(mro))
        return -1;
    for (i = PyTuple_GET_SIZE(mro) - 1; i >= 0; i--) {
        PyTypeObject *b = (PyTypeObject *)PyTuple_GET_ITEM(mro, i);
        PyMemberDef *m;
        if (b == &PyBaseObject_Type)
            continue;
        if (!PyType_Check(b) || !(b->tp_flags & Py_TPFLAGS_HEAPTYPE))
            return -1;
        for (m = b->tp_members; m != NULL && m->name != NULL; m++) {
            /* __weaklistoffset__ and __dictoffset__, where listed */
            if (m->flags & READONLY)
                continue;
            if (m->type != T_OBJECT_EX || n == INST_SLOTS_MAX ||
                m->offset < (Py_ssize_t)sizeof(PyObject) ||
                m->offset + (Py_ssize_t)sizeof(PyObject *) >
                    tp->tp_basicsize ||
                (n > 0 && m->offset <= defs[n - 1]->offset))
                return -1;
#ifdef Py_RELATIVE_OFFSET
            if (m->flags & Py_RELATIVE_OFFSET)
                return -1;
#endif
            for (k = 0; k < n; k++)
                if (strcmp(defs[k]->name, m->name) == 0)
                    return -1;
            defs[n++] = m;
        }
    }
    return n;
}

static bool
mega_witness_tagged(void);

/* class_members_scan's answers, by type and version tag: making a compact
   instance real asks for every slot it fills. A type's tag changes with
   its MRO, and the table is emptied with the megamorphic attribute
   cache's, where every type's tag was taken (mega_witness_tagged). */
#define MEMBERS_ENTRIES 64
typedef struct {
    PyTypeObject *tp; /* NULL: unused */
    unsigned int tag;
    int n;
    PyMemberDef *defs[INST_SLOTS_MAX];
} members_entry_t;
static members_entry_t members_table[MEMBERS_ENTRIES];

/* class_members_scan's answer for tp, its members in *defs, which stand
   until the next call: where tp's tag can't stand for its state, they
   are found again each time */
static int
class_members(PyTypeObject *tp, PyMemberDef *const **defs)
{
    static members_entry_t untagged;
    members_entry_t *e = &untagged;
    if (!version_tag_valid(tp) || !mega_witness_tagged())
        e->n = class_members_scan(tp, e->defs);
    else {
        e = &members_table[((size_t)tp >> 4 ^ tp->tp_version_tag) &
                           (MEMBERS_ENTRIES - 1)];
        if (e->tp != tp || e->tag != tp->tp_version_tag) {
            e->tp = NULL;
            e->n = class_members_scan(tp, e->defs);
            e->tp = tp;
            e->tag = tp->tp_version_tag;
        }
    }
    *defs = e->defs;
    return e->n;
}

/* whether heap class tp's instances have no members: nothing but the
   object, its dict and its weak references */
static bool
no_members(PyTypeObject *tp)
{
    Py_ssize_t size = sizeof(PyObject);
    if (tp->tp_dictoffset > 0)
        size += sizeof(PyObject *);
    if (tp->tp_weaklistoffset > 0)
        size += sizeof(PyObject *);
    return tp->tp_basicsize == size;
}

/* the number of members that are the first slots of heap class tp's
   layout, in *defs as class_members gives them */
static int
layout_members(PyTypeObject *tp, PyMemberDef *const **defs)
{
    int n;
    *defs = NULL;
    if (no_members(tp))
        return 0;
    n = class_members(tp, defs);
    return n > 0 ? n : 0;
}

/* whether heap class tp's instances keep their attributes in members
   alone */
static bool
members_alone(PyTypeObject *tp)
{
    PyMemberDef *const *defs;
    return !instance_has_dict(tp) && class_members(tp, &defs) >= 0;
}

/* the slot of class tp's attribute whose descriptor the class's lookup
   found, 'descr', where that is one of its members (class_members), else
   -1 */
static int
member_slot(PyTypeObject *tp, PyObject *descr)
{
    PyMemberDef *const *defs;
    int s, n;
    if (descr == NULL || Py_TYPE(descr) != &PyMemberDescr_Type)
        return -1;
    n = class_members(tp, &defs);
    for (s = 0; s < n; s++)
        if (defs[s] == ((PyMemberDescrObject *)descr)->d_member)
            return s;
    return -1;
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

#if LE_MANAGED_VALUES
/* the inline load from an instance's values, through the (class, name)
   cache, which probes a dict made from them inline */
static vinfo_t *
values_inline_load(PsycoObject *po, vinfo_t *obj, PyTypeObject *tp,
                   PyObject *name, bool absent)
{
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

/* where an instance's attributes are read at a fixed index of its values
   (values_fixed_get) */
#define LE_FIXED_VALUES \
    (LE_CLASS_SPOTS && (LE_HAS_INLINE_VALUES || LE_HAS_TAGGED_DICT_OR_VALUES))
#if LE_FIXED_VALUES
#define VALUES_valid FMUT(DEF_ARRAY(unsigned char, 0))
#define VALUES_item FMUT(DEF_ARRAY(PyObject *, 0))
#define KEYS_nentries FMUT(DEF_ARRAY(Py_ssize_t, 0))

/* The attribute of an instance of class tp, whose state is a fact of the path
   (Psyco_ClassStateWatched), as CPython's LOAD_ATTR_INSTANCE_VALUE reads it: a
   borrowed pointer or NULL. The class keys are made with the class and only
   grow, so a name they hold has its index for good: while the instance's
   values are its attributes, the load is the value at that index, NULL where
   unset. A name they don't hold is absent while they keep their count of
   names; past it, the read is compiled again for the keys as they are then.
   Values that are no longer the attributes (a dict was made apart from them)
   are the inline load through the cache, which probes the dict inline
   (values_inline_load). */
static vinfo_t *
values_fixed_get(PsycoObject *po, vinfo_t *obj, PyTypeObject *tp,
                 PyObject *name, bool absent)
{
    le_dictkeys_t *keys = class_keys(tp);
    struct {
        Py_ssize_t ix, n;
    } at;
    vinfo_t *base, *w, *v;
    long base_at;
    condition_code_t cc;
#if LE_HAS_INLINE_VALUES
    w = psyco_get_field_offset(po, obj, VALUES_valid,
                               values_offset(tp) + LE_VALUES_VALID);
    if (w == NULL)
        return NULL;
    base = obj;
    vinfo_incref(base);
    base_at = values_offset(tp) + LE_VALUES_ARRAY;
#elif LE_HAS_TAGGED_DICT_OR_VALUES
    /* the values pointer less one, tagged, or the dict */
    vinfo_t *one = vinfo_new(CompileTime_New(1));
    base =
        psyco_get_field_offset(po, obj, VALUES_item, LE_MANAGED_DICT_OFFSET);
    if (base == NULL) {
        vinfo_decref(one, po);
        return NULL;
    }
    w = integer_and(po, base, one);
    vinfo_decref(one, po);
    if (w == NULL) {
        vinfo_decref(base, po);
        return NULL;
    }
    base_at = 1;
#endif
    cc = integer_non_null(po, w);
    vinfo_decref(w, po);
    if (cc == CC_ERROR) {
        vinfo_decref(base, po);
        return NULL;
    }
    if (runtime_condition_f(po, INVERT_CC(cc))) {
        vinfo_decref(base, po);
        return values_inline_load(po, obj, tp, name, absent);
    }
    for (;;) {
        vinfo_t *vk, *vn;
        at.ix = class_keys_index(keys, name);
        at.n = keys->dk_nentries;
        LE_LOG_READ(po, at, 0);
        if (at.ix >= 0) {
            v = psyco_get_field_offset(
                po, base, VALUES_item,
                base_at + at.ix * (long)sizeof(PyObject *));
            vinfo_decref(base, po);
            return v;
        }
        vk = vinfo_new(CompileTime_New((long)keys));
        vn = psyco_get_field_offset(po, vk, KEYS_nentries,
                                    offsetof(le_dictkeys_t, dk_nentries));
        vinfo_decref(vk, po);
        if (vn == NULL)
            break;
        cc = integer_cmp_i(po, vn, (long)at.n, Py_NE);
        vinfo_decref(vn, po);
        if (cc == CC_ERROR)
            break;
        if (!runtime_condition_f(po, cc)) {
            vinfo_decref(base, po);
            return psyco_vi_Zero();
        }
        /* the keys grew since: compiled for them as they are now */
    }
    vinfo_decref(base, po);
    return NULL;
}
#endif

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
#if LE_FIXED_VALUES
    if (has_managed_values(tp) && Psyco_ClassStateWatched(po, tp))
        return values_fixed_get(po, obj, tp, name, absent);
#endif
    if (has_managed_values(tp))
        return values_inline_load(po, obj, tp, name, absent);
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
   - [iINST_KEYS] the class keys' count of names, or NULL
     (class_keys_have);
   - [iINST_KEYS_AT] the class keys as the type holds them where the code
     runs, or NULL (class_keys_have, where the type may replace them);
   - [iINST_ORDER] the order its attributes were first set in, which is
     the order CPython's instance dict keeps: 0 for slot order, else the
     slots packed (instance_order);
   - [iINST_HOME] for one taken back from a compact block this frame
     alone held (psyco_take_back), that block, owned, holding nothing
     (its head an empty layout of [iINST_ROOM] slots), else NULL. It is
     the value's home: made compact again it is written back into that
     block, so its id never changes; dying virtual, its fields go and
     then the block, as CPython frees the object;
   - [iINST_ROOM] the home's slots, known, or NULL;
   - [iINST_WORD] while it is passed into a compiled call that isn't
     inlined (psyfunc.c:share_instances), the address of its identity
     word, run-time, else NULL. Every frame of the call is given the
     same fields: the first that needs the object (a store it can't keep
     in its fields, an escape, a call that may run Python) makes it compact
     through the word (instance_compact), whose block the others take
     after their calls (PsycoInstance_Take). The frame that pushed the
     word owns its count;
   - [iINST_WRITTEN] while it is shared, fixed: its index among the
     instances the call shares (psyfunc.c:share_instances) << 16, and the
     slots this frame has written since it was given it, a bit mask. A
     store into a slot already set writes the field here, in this frame
     alone; the frame's holder (pycheader.h:INDEX_LOC_SHARED) keeps it
     at its index from then on, and the frame's return gives the new
     values back to its caller in its return context
     (PsycoInstance_Writes, x64/iencoding.c:return_context), which takes
     them into its own fields (PsycoInstance_Take). Any other store, and
     an escape, makes it compact through the word, with the fields as
     this frame has them. NULL while it isn't shared;
   - then one field per slot of the class's layout (layout_slot): the
     fixed 0 while the attribute is known not set, a run-time value that
     may be NULL (RunTime_MaybeNull) where it is set on some paths only
     (PsycoInstance_Widen), else its value, anything the compiler holds,
     a virtual object too.
   Made real (compute_instance) as CPython made it: the allocation, then
   each value stored into the instance's own storage; one with a home is
   made compact in it, then real from it, its face in the home's
   reservation where an id was taken.
   Every call that may run Python makes them compact
   (PsycoInstance_MakeCompact) or real (PsycoInstance_MakeReal) first, but
   a free: a __del__ it runs may read the frame, whose record gives them
   (direct_compute_instance). A return from a compiled call that isn't
   inlined gives them back in their parts where its context can carry
   them (x64/iencoding.c:vr_walk), else compact. */
static source_virtual_t psyco_computed_instance;
#define iINST_KEYS (iOB_TYPE + 1)
#define iINST_KEYS_AT (iOB_TYPE + 2)
#define iINST_ORDER (iOB_TYPE + 3)
#define iINST_HOME (iOB_TYPE + 4)
#define iINST_ROOM (iOB_TYPE + 5)
#define iINST_WORD (iOB_TYPE + 6)
#define iINST_WRITTEN (iOB_TYPE + 7)
#define iINST_SLOTS (iOB_TYPE + 8)
#define iCOMPACT_TAKEN (iCOMPACT_LENDER + 1)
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
   - [iCOMPACT_LENDER] for one read from a slot or an item, borrowed
     (its block has RunTime_NoRef), the block word it was read from, so
     that holder stays counted while this one is used; else absent;
   - [iCOMPACT_TAKEN] for one taken back after a call (word_compact),
     until its instruction ends (PsycoInstance_TakenSettle), a known 1:
     its layout isn't promoted meanwhile, as a promotion would start the
     instruction, and the call in it, again; else absent.
   The block word is a value of le_block_type (compact.h): where the frame
   owns it (no RunTime_NoRef), the block's count has the frame's
   reference, which Psyco's reference calls move and drop as they do an
   object's (pycodegen.h). One borrowed with a lender is owned before
   anything that could drop it runs (PsycoCompact_OwnBorrowed).
   Its slots are read and written in place, behind one compare of the
   block's head with the layout expected, which fails where C code made
   the block real or a store through another value gave it another
   layout (compact_check, compact_store); a block of a deprecated layout
   found there is moved to its class's current one (compact_check). A
   slot of a raw format is read as a virtual int, float, bool or constant
   (compact.h: LE_SLOT_...). Made real by
   compute_compact, with every compact instance it reaches
   (compact.c:le_compact_real), when given to C code. A compiled call that
   isn't inlined gives the callee the block, which it is compiled for; across
   it, and across any other call that may run Python, the caller's count
   keeps it (PsycoInstance_MakeCompact): a frame read meanwhile makes it
   real from the caller's map (direct_compute_compact). A
   compiled callee returns it as it is (x64/iencoding.c:psyco_return_context).
   So only compiled code ever holds a block. A compact list is held the same
   way (pobject.h:PsycoCompact_Become), with the type list. */
DEFINEVAR source_virtual_t psyco_compact_instance;
DEFINEVAR source_virtual_t psyco_link_or_none;
static bool
instance_compact(PsycoObject *po, vinfo_t *v);
static bool
tuple_compact(PsycoObject *po, vinfo_t *v);
static bool
compact_real(PsycoObject *po, vinfo_t *v);
/* what compact_store and PsycoBlock_GetSlot give besides a value */
#define COMPACT_UNSET ((vinfo_t *)1) /* not set: the class's attribute */
#define COMPACT_REAL ((vinfo_t *)2)  /* made real: the real object's path */
static int
compact_delete(PsycoObject *po, vinfo_t *obj, PyObject *name, int s);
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

/* virtual instance v's home (iINST_HOME), or NULL */
static vinfo_t *
instance_home(vinfo_t *v)
{
    return v->array->items[iINST_HOME];
}

/* the address of virtual instance v's identity word (iINST_WORD), or
   NULL */
static vinfo_t *
instance_word(vinfo_t *v)
{
    return v->array->items[iINST_WORD];
}

/* where virtual instance or shaped dict v keeps its identity word while
   shared (iINST_WORD, pdictobject.c:iDICT_WORD), its written mask the
   part after it, and its fields from *first on */
static int
shared_parts(vinfo_t *v, int *first)
{
    int word;
    if (PsycoInstance_IsVirtual(v)) {
        *first = iINST_SLOTS;
        return iINST_WORD;
    }
    word = PsycoDict_SharedParts();
    *first = word + 2;
    return word;
}

/* the address of shared v's identity word */
static vinfo_t *
shared_word(vinfo_t *v)
{
    int first;
    return v->array->items[shared_parts(v, &first)];
}

DEFINEFN
vinfo_t *
PsycoInstance_SharedWord(vinfo_t *v)
{
    return PsycoInstance_IsShared(v) ? shared_word(v) : NULL;
}

/* how many fields shared v has */
static int
shared_nfields(vinfo_t *v)
{
    int first;
    shared_parts(v, &first);
    return v->array->count - first;
}

/* field s of shared v */
static vinfo_t *
shared_field(vinfo_t *v, int s)
{
    int first;
    shared_parts(v, &first);
    return v->array->items[first + s];
}

DEFINEFN
bool
PsycoInstance_IsShared(vinfo_t *v)
{
    return (PsycoInstance_IsVirtual(v) && instance_word(v) != NULL) ||
           PsycoDict_IsShared(v);
}

/* how many slots virtual instance v's home has */
static int
instance_room(vinfo_t *v)
{
    return (int)CompileTime_Get(v->array->items[iINST_ROOM]->source)->value;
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
    /* members keep no order */
    if (!instance_has_dict(instance_type(v)))
        ascending = true;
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

/* the names of the attribute hooks, interned */
static PyObject *s_getattr, *s_getattribute, *s_setattr, *s_delattr;

/* tp's attribute hook 'name' behind a guard of its own (Psyco_TypeLookup):
   1 with *descr what it is (NULL: none), 0 on the path where the type
   changed (with the repair emitted), -1 */
static int
hook_lookup(PsycoObject *po, PyTypeObject *tp, void *key, PyObject *name,
            PyObject **descr)
{
    int r = Psyco_TypeLookup(po, tp, key, name, descr);
    if (r == 0 &&
        psyco_generic_call(po, cimpl_type_lookup_changed,
                           CfNoReturnValue | CfNoPython | CfNoBlock, "lll",
                           (long)tp, (long)name, (long)*descr) == NULL)
        return -1;
    return r;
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
generic_load_kind(PyTypeObject *tp, PyObject *name)
{
    PyObject *descr;
    PyTypeObject *dtp;
    if (le_type_dict(tp) == NULL)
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

/* The load from an instance of 'tp' is a call of its __getattribute__, a
   Python function, as it has no __getattr__ (CPython makes the call with
   no C stack where it can: ceval's LOAD_ATTR_GETATTRIBUTE_OVERRIDDEN). */
static bool
load_calls_python(PyTypeObject *tp)
{
    PyObject *descr;
    if (tp->tp_getattro == PyObject_GenericGetAttr)
        return false;
    descr = _PyType_Lookup(tp, s_getattribute);
    return descr != NULL && Py_TYPE(descr) == &PyFunction_Type &&
           _PyType_Lookup(tp, s_getattr) == NULL;
}

/* tp_getattro is slot_tp_getattr_hook with object's __getattribute__: the
   generic load, then __getattr__ where it raises AttributeError */
static bool
getattr_hook_after_generic(PyTypeObject *tp)
{
    PyObject *descr;
    if (psyco_slot_tp_getattr_hook == NULL ||
        tp->tp_getattro != psyco_slot_tp_getattr_hook)
        return false;
    descr = _PyType_Lookup(tp, s_getattribute);
    return descr != NULL && Py_TYPE(descr) == &PyWrapperDescr_Type &&
           ((PyWrapperDescrObject *)descr)->d_wrapped ==
               (void *)PyObject_GenericGetAttr;
}

/* The kinds of a type whose tp_getattro isn't the generic one, tagged in
   the low bits, so that no state of the type in which the compiled code
   would be wrong shares their guard:
   - BYPASS_KIND(k): object.__getattribute__'s load (load_kind's
     'generic_only'), which ignores tp_getattro: k as for the generic load;
   - HOOK_KIND(k): getattr_hook_after_generic: k's load, and where it
     finds nothing, a call of __getattr__ (behind a guard of its own); only
     for a k whose load raises no AttributeError, which would go to
     __getattr__ too;
   - LOAD_CALLS_PYTHON: load_calls_python: a call of __getattribute__
     (behind a guard of its own).
   Any other is LOAD_GENERIC. */
#define BYPASS_KIND(k) ((PyObject *)((uintptr_t)(k) | 3))
#define HOOK_KIND(k) ((PyObject *)((uintptr_t)(k) | 5))
#define LOAD_CALLS_PYTHON ((PyObject *)7)
#define KIND_TAG(k) ((uintptr_t)(k) & 7)
#define KIND_DESCR(k) ((PyObject *)((uintptr_t)(k) & ~(uintptr_t)7))
static PyObject *
load_kind(PyTypeObject *tp, PyObject *name, bool generic_only)
{
    PyObject *k = generic_load_kind(tp, name);
    PyTypeObject *dtp = k != NULL && k != LOAD_GENERIC ? Py_TYPE(k) : NULL;
    if (tp->tp_getattro == PyObject_GenericGetAttr)
        return k;
    if (generic_only)
        return k == LOAD_GENERIC ? k : BYPASS_KIND(k);
    if (k != LOAD_GENERIC && getattr_hook_after_generic(tp) &&
        (dtp == NULL ||
         (!(dtp->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
          (dtp->tp_descr_get == NULL || dtp == &PyFunction_Type ||
           dtp == &PyMethodDescr_Type))))
        return HOOK_KIND(k);
    return load_calls_python(tp) ? LOAD_CALLS_PYTHON : LOAD_GENERIC;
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
   Each lives in a capsule that every piece whose code points at it holds
   (le_piece_pin), and leaves its table when the last such piece dies:
   the sites also hold the type, so its address isn't reused while the
   entry is found. Classes made per call or reloaded would otherwise leave
   theirs for good. */
static PyObject *
shared_record(void *p, PyCapsule_Destructor d)
{
    PyObject *c = PyCapsule_New(p, NULL, d);
    if (c == NULL)
        OUT_OF_MEMORY();
    le_piece_keep(c); /* the owner's is the only reference */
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
            le_piece_pin(c);
        return PyCapsule_GetPointer(c, NULL);
    }
    if (!create)
        return NULL;
    if ((p = PyMem_Calloc(1, size)) == NULL)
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
                    le_piece_pin(g->capsule);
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
    g->guard.flags = 0; /* never valid until set */
    g->guard.tag = 0;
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
    le_piece_keep(g->capsule); /* the owner's is the only reference */
    return g;
}

/* The guard of a load of kind 'kind', set to the type as it is now, but
   in a replay, which compiles the kind its compile did: where class spots
   are made, past its respawn point the path a replay compiles goes on with
   the class changed (class_spot_or_check), so it checks the shared guard
   as it is, never setting it; tags are never given again there. Elsewhere
   a tag may be given again to another state (CPython 3.7-3.10 empty the
   type cache so): 'never', a guard that never holds. */
static void
load_guard_set(attr_guard_t *guard, PyTypeObject *tp);
static load_guard_t *
replay_guard(PsycoObject *po, PyTypeObject *tp, PyObject *name, PyObject *kind,
             load_guard_t *never)
{
    load_guard_t *guard;
    if (is_respawning(po)) {
#if LE_CLASS_SPOTS
        if (le_class_watcher >= 0)
            return load_guard(tp, name, kind, true);
#endif
        return never;
    }
    guard = load_guard(tp, name, kind, true);
    load_guard_set(&guard->guard, tp);
    return guard;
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
            load_kind(tp, name, false) == LOAD_GENERIC;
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
    le_piece_pin((PyObject *)tp); /* the code reads it by its address */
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
load_type_changed(PyObject *obj, PyObject *name, bool generic_only)
{
    PyTypeObject *tp = Py_TYPE(obj);
    load_guard_t *g;
    LE_STAT(psyco_stat_load_type_changes++);
    enable_version_tag(tp);
    g = load_guard(tp, name, load_kind(tp, name, generic_only), false);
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
    load_type_changed(obj, name, false);
    return PyObject_GetAttr(obj, name);
}
/* out[0] the function (1) or the attribute (0) */
static int
cimpl_method_type_changed(PyObject *obj, PyObject *name, PyObject *out[])
{
    load_type_changed(obj, name, false);
    return cimpl_get_method(obj, name, out);
}
static PyObject *
cimpl_generic_load_type_changed(PyObject *obj, PyObject *name)
{
    load_type_changed(obj, name, true);
    return PyObject_GenericGetAttr(obj, name);
}
/* hasattr's lookup: the attribute, or NULL with no exception where there
   is none */
static PyObject *
cimpl_lookup_attr(PyObject *obj, PyObject *name)
{
    PyObject *v;
    if (le_lookup_attr(obj, name, &v) < 0)
        return NULL;
    return v;
}
static PyObject *
cimpl_lookup_type_changed(PyObject *obj, PyObject *name)
{
    load_type_changed(obj, name, false);
    return cimpl_lookup_attr(obj, name);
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
   a replay decides what the first compile did. Whether the class has a
   finaliser counts as one of the facts, as first recorded for the class
   (finaliser_recorded), which a virtual instance's free is compiled for
   (PsycoInstance_Dying): a class that gains or loses __del__ no longer
   passes the guard of code compiled before. */
static PyObject *template_name;

/* whether tp has a finaliser, as first recorded at a compile (each
   decision a compile takes from it is the same in its replays), or, at
   run time, -1 where nothing records it now */
static le_addrmap_t finalisers_seen;

static bool
finaliser_recorded(PyTypeObject *tp)
{
    PyObject **rec = psyco_record(&finalisers_seen, tp);
    if (*rec == NULL) {
        *rec = PSYCO_TYPE_FINALISES(tp) ? Py_True : Py_False;
        Py_INCREF(*rec);
    }
    return *rec == Py_True;
}

static int
finaliser_recorded_now(PyTypeObject *tp)
{
    PyObject *rec = psyco_record_find(&finalisers_seen, tp);
    return rec == NULL ? -1 : rec == Py_True;
}

/* whether the template's facts hold for tp, its finaliser as recorded
   ('recorded') */
static PyObject *
template_state(PyTypeObject *tp, psyco_template_t *t, int recorded)
{
    return t->facts(tp) && PSYCO_TYPE_FINALISES(tp) == recorded ? Py_True
                                                                : Py_False;
}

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
    if (g != NULL &&
        template_state(tp, t, finaliser_recorded_now(tp)) == Py_True) {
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
    PyObject *state = template_state(tp, t, finaliser_recorded(tp));
    bool now = state == Py_True;
    if (*rec == NULL) {
        *rec = state;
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
    le_piece_pin((PyObject *)tp); /* the repair is passed its address */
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
    PyObject *cls, *descr, *kind, *selfobj;
    PyTypeObject *tp;
    bool class_mode = false;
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
    /* typeobject.c:supercheck: a class known now is the start type
       itself where it is a subclass of cls (tested under the guard); any
       other type is CPython's */
    if (PyType_IsSubtype(tp, &PyType_Type)) {
        source_known_t *sk;
        if (!is_compiletime(self->source))
            return 0;
        sk = CompileTime_Get(self->source);
        sk_mark_used(po, sk);
        selfobj = (PyObject *)sk->value;
        if (!PyType_Check(selfobj))
            return 0;
        tp = (PyTypeObject *)selfobj;
        class_mode = true;
    }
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
       tp_getattro doesn't matter. object.__new__ has no __get__: it is
       the attribute in either form. */
    if (!PyType_IsSubtype(tp, (PyTypeObject *)cls) || descr == NULL)
        return 0;
    if (descr == object_new_method)
        r = 2;
    else if (!class_mode &&
             (PyFunction_Check(descr) || object_method(descr, NULL)))
        r = 1;
    else
        return 0;
    le_piece_pin(descr); /* the compiled code calls it */
    *f = descr;
    return r;
}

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
   Python function not known: a vectorcall */
static vinfo_t *
call_getter(PsycoObject *po, vinfo_t *obj, vinfo_t *getter)
{
    vinfo_t *args = PsycoTuple_New(1, &obj), *v;
    v = PsycoFunction_RealCall(po, getter, args, NULL, false);
    vinfo_decref(args, po);
    return v;
}

#if LE_HAS_GETATTR_SETS_ERROR_CONTEXT
static PyObject *s_name, *s_obj;

/* PyObject_GetAttr's set_attribute_error_context on the exception being
   raised */
static void
cimpl_attribute_error_context(PyObject *obj, PyObject *name)
{
    PyObject *t, *v, *tb;
    PyAttributeErrorObject *e;
    if (!PyErr_ExceptionMatches(PyExc_AttributeError))
        return;
    PyErr_Fetch(&t, &v, &tb);
    PyErr_NormalizeException(&t, &v, &tb);
    e = (PyAttributeErrorObject *)v;
    if (v != NULL && PyErr_GivenExceptionMatches(v, PyExc_AttributeError) &&
        e->name == NULL && e->obj == NULL &&
        (PyObject_SetAttr(v, s_name, name) < 0 ||
         PyObject_SetAttr(v, s_obj, obj) < 0)) {
        Py_XDECREF(t);
        Py_XDECREF(v);
        Py_XDECREF(tb);
        return;
    }
    PyErr_Restore(t, v, tb);
}
#endif

DEFINEFN
bool
PsycoObject_AttributeErrorContext(PsycoObject *po, vinfo_t *o,
                                  vinfo_t *attr_name)
{
#if LE_HAS_GETATTR_SETS_ERROR_CONTEXT
    return psyco_generic_call(po, cimpl_attribute_error_context,
                              CfNoReturnValue, "vv", o, attr_name) != NULL;
#else
    return true;
#endif
}

/* r, the result of __getattr__ called for a load: where the load is
   PyObject_GetAttr's and r is an AttributeError raised, given the object
   and the name as PyObject_GetAttr gives them (no specialised load of
   CPython's calls __getattr__) */
static vinfo_t *
error_context(PsycoObject *po, vinfo_t *r, void *generic, vinfo_t *obj,
              vinfo_t *vname)
{
    if (r == NULL && generic == (void *)PyObject_GetAttr &&
        PycException_Occurred(po) && PycException_Is(po, &ERtPython) &&
        !PsycoObject_AttributeErrorContext(po, obj, vname))
        return NULL;
    return r;
}

/* a hook's result as the attribute instruction's; inlined into hasattr
   ('no' 1), True, unless it is the False saved for an AttributeError
   (LE_INLINE_CONT_ABSENT) */
static vinfo_t *
hook_result_step(PsycoObject *po, vinfo_t *r, long no, vinfo_t **saved,
                 bool inlined)
{
    vinfo_t *one, *b;
    if (!inlined || !no || r == saved[0])
        return r;
    vinfo_decref(r, po);
    one = psyco_vi_One();
    b = PsycoBool_FromLong(po, one);
    vinfo_decref(one, po);
    return b;
}

/* The call of the Python hook 'f' with 'obj' and 'n' more arguments, the
   first the name (args[0] is the name even where n is 0: a property's
   getter). Its body may be inlined where the instruction being
   compiled is the operation 'op' on 'obj' (pr.inline_op), returning into
   its end; with 'context' (a load's __getattr__), an exception it raises
   then gets the AttributeError context error_context gives the call's. */
static vinfo_t *
call_hook(PsycoObject *po, PyObject *f, vinfo_t *obj, vinfo_t **args, int n,
          const void *op, bool context)
{
    struct inline_step_s step;
    /* a load's, hasattr's and getattr's tail is for the name too */
    bool named = op == (const void *)PsycoObject_GetAttr ||
                 op == (const void *)PsycoObject_LookupAttr;
    bool inline_ok = le_inline_for(po, op, obj, named ? args[0] : NULL);
    vinfo_t *r, *made = NULL;
    step.fn = hook_result_step;
    step.no = 0;
    step.nsaved = 0;
    /* hasattr's or getattr's with a default (PsycoObject_LookupAttrHook):
       the name, then the default, NULL for hasattr's False */
    if (inline_ok && op == (const void *)PsycoObject_LookupAttr &&
        (po->pr.inline_tail & LE_INLINE_CONT_EXC) == LE_INLINE_CONT_ABSENT) {
        step.no = po->pr.inline_dflt == NULL;
        step.nsaved = 1;
        if (step.no) {
            vinfo_t *zero = psyco_vi_Zero();
            made = PsycoBool_FromLong(po, zero);
            vinfo_decref(zero, po);
        }
        step.saved[0] = step.no ? made : po->pr.inline_dflt;
    }
    if (inline_ok && context && LE_HAS_GETATTR_SETS_ERROR_CONTEXT) {
        extra_assert(!(po->pr.inline_tail & LE_INLINE_CONT_EXC));
        po->pr.inline_tail |= LE_INLINE_CONT_ATTR_ERROR;
        step.nsaved = 2;
        step.saved[0] = obj;
        step.saved[1] = args[0];
    }
    r = psyco_call_with_step(po, f, obj, args, n, &step, inline_ok);
    if ((po->pr.inline_tail & LE_INLINE_CONT_EXC) == LE_INLINE_CONT_ATTR_ERROR)
        po->pr.inline_tail &= ~LE_INLINE_CONT_EXC;
    vinfo_xdecref(made, po);
    return r;
}

static PyMemberDef *
slot_member(PyTypeObject *tp, PyObject *descr);

/* A method call's load where the type has changed: ceval's, a function
   found on the type given as a virtual bound method that the call unpacks */
static vinfo_t *
method_type_changed(PsycoObject *po, vinfo_t *obj, vinfo_t *vname)
{
    vinfo_array_t *out = array_new(1);
    vinfo_t *found, *meth, *bound;
    int r;
    found = psyco_generic_call(po, cimpl_method_type_changed,
                               CfCommonIntBoolOrError, "vvA", obj, vname, out);
    if (found == NULL) {
        array_release(out);
        return NULL;
    }
    meth = out->items[0];
    array_release(out);
    r = runtime_NON_NULL_t(po, found); /* consumes found */
    if (r < 0) {
        vinfo_decref(meth, po);
        return NULL;
    }
    if (r == 0)
        return meth;
    bound = PsycoMethod_New(meth, obj);
    vinfo_decref(meth, po);
    return bound;
}

/* 'generic' is the function the compiled code calls when the type has
   changed: PyObject_GetAttr from PsycoObject_GetAttr, because the change
   may have given the type a __getattr__ or __getattribute__. */
static vinfo_t *
generic_getattr(PsycoObject *po, vinfo_t *obj, vinfo_t *vname, void *generic)
{
    static load_guard_t respawn_guard; /* never valid */
    PyTypeObject *tp;
    PyObject *name, *descr;
    struct {
        PyObject *descr; /* load_kind's */
    } kind;
    bool hook;               /* HOOK_KIND */
    PyObject *getter = NULL; /* a property's, if a Python function */
    bool dict_first;         /* a descriptor whose type is a heap type */
    vinfo_t *vget = NULL;    /* then its type's __get__, read before the
                                instance dict */
    descrgetfunc f = NULL;
    load_guard_t *guard;
    vinfo_t *v;
    condition_code_t cc;
    int r;
    bool again = false; /* compiling the load a second time, below */
    /* hasattr's lookup: a miss is psyco_vi_Zero(), with no exception */
    bool lookup = generic == (void *)cimpl_lookup_attr;
    /* a method call's load (getattr_as) */
    bool method = generic == (void *)cimpl_get_method;
    int flags = lookup ? CfReturnTypePtr | CfNewRef | CfPyErrCheckNull
                       : CfCommonNewRefPyObject;

    if (method)
        generic = (void *)PyObject_GetAttr;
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

kind_now:
    enable_version_tag(tp);
    kind.descr =
        load_kind(tp, name, generic == (void *)PyObject_GenericGetAttr);
    LE_LOG_READ(po, kind, type_witness(tp));
    descr = kind.descr;
    hook = KIND_TAG(descr) == KIND_TAG(HOOK_KIND(NULL));
    if (KIND_TAG(descr) == KIND_TAG(HOOK_KIND(NULL)) ||
        KIND_TAG(descr) == KIND_TAG(BYPASS_KIND(NULL)))
        descr = KIND_DESCR(descr);
    /* a heap type's instance never gets a static type as its __class__ */
    dict_first = descr != NULL && KIND_TAG(descr) == 0 &&
                 (Py_TYPE(descr)->tp_flags & Py_TPFLAGS_HEAPTYPE);
    if (descr != NULL && KIND_TAG(descr) == 0 &&
        Py_TYPE(descr) == &PyProperty_Type) {
        /* not the type's state: property.__init__ changes it */
        getter = ((le_property_t *)descr)->prop_get;
        if (getter != NULL && !PyFunction_Check(getter))
            getter = NULL;
        LE_LOG_READ(po, getter, 0);
    }
    /* before the guard is chosen: a respawn at the take back's test must
       compile the guard on from there */
    if (!again && PsycoInstance_IsCompact(obj) && !take_back_at(po, obj, name))
        return NULL;
    guard = replay_guard(po, tp, name, kind.descr, &respawn_guard);
#if LE_CODESTATS
    if (!is_respawning(po))
        psyco_cs_load[0]++;
#endif
    cc = type_changed(po, tp, &guard->guard);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc)) {
        /* the path where the class changed, compiled when first taken:
           the load once more, for the kind the class gives then, if
           another, as a path compiled for a kind the class has left (a
           spot's respawn, made while the class was in another state)
           would otherwise load through CPython for as long as it runs.
           Its own changed path is the generic load. */
        if (!again) {
            PyObject *now = load_kind(
                tp, name, generic == (void *)PyObject_GenericGetAttr);
            LE_LOG_READ(po, now, type_witness(tp));
            if (now != kind.descr) {
                again = true;
                getter = NULL;
                goto kind_now;
            }
        }
#if LE_CODESTATS
        if (!is_respawning(po)) {
            psyco_cs_load[3]++;
            psyco_cs_load_respawn = true;
        }
#endif
        if (method)
            return method_type_changed(po, obj, vname);
        generic = generic == (void *)PyObject_GetAttr
                      ? (void *)cimpl_load_type_changed
                  : generic == (void *)cimpl_lookup_attr
                      ? (void *)cimpl_lookup_type_changed
                      : (void *)cimpl_generic_load_type_changed;
        goto generic;
    }

    /* the type is in a state that gives the kind compiled */
    if (descr == LOAD_CALLS_PYTHON) {
        PyObject *f;
        r = hook_lookup(po, tp, (char *)&tp->tp_getattro + 1, s_getattribute,
                        &f);
        if (r < 0)
            return NULL;
        if (r > 0 && f != NULL && PyFunction_Check(f))
            return call_hook(po, f, obj, &vname, 1, PsycoObject_GetAttr,
                             false);
#if LE_STACK_SEGMENTS
        return psyco_generic_call(po, le_call_as_direct, flags, "lvv",
                                  (long)generic, obj, vname);
#else
        goto generic;
#endif
    }
    if (descr == LOAD_GENERIC)
        goto generic;
    if (descr != NULL)
        le_piece_pin(descr); /* held while the compiled code lives */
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
        /* as a hook's: inlined into the load's instruction */
        return call_hook(po, getter, obj, &vname, 0, PsycoObject_GetAttr,
                         true);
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

    /* a member __slots__ gave the class: a virtual instance's is known, a
       compact one's read in place; an unset one is CPython's load, for its
       error (hasattr's lookup: none). One whose class keeps its attributes
       in members alone has nothing else of its own. */
    if ((PsycoInstance_IsVirtual(obj) || PsycoInstance_IsCompact(obj)) &&
        (member_slot(tp, descr) >= 0 || !instance_has_dict(tp))) {
        int s = member_slot(tp, descr);
        if (s < 0)
            goto class_attribute;
        if (PsycoInstance_IsVirtual(obj)) {
            r = instance_present(po, obj, s);
            if (r < 0)
                return NULL;
            v = r ? INST_SLOT(obj, s) : COMPACT_UNSET;
            if (r)
                vinfo_incref(v);
        }
        else {
            le_layout_t *l;
            r = PsycoCompact_Check(po, obj, &l);
            if (r < 0)
                return NULL;
            v = r > 0 && s < l->nslots ? PsycoBlock_GetSlot(po, obj, l, s)
                                       : COMPACT_REAL;
            if (v == NULL)
                return NULL;
        }
        if (v == COMPACT_UNSET) {
            if (lookup)
                return psyco_vi_Zero();
            goto generic;
        }
        if (v != COMPACT_REAL)
            return v;
    }
    /* hasattr's lookup of a member __slots__ made: none where unset,
       with no AttributeError made and dropped */
    if (lookup && f != NULL) {
        PyMemberDef *l = slot_member(tp, descr);
        if (l != NULL && l->type == T_OBJECT_EX && l->flags == 0) {
            v = psyco_get_field_offset(po, obj, FMUT(DEF_ARRAY(PyObject *, 0)),
                                       l->offset);
            if (v == NULL)
                return NULL;
            cc = integer_non_null(po, v);
            if (cc == CC_ERROR) {
                vinfo_decref(v, po);
                return NULL;
            }
            if (runtime_condition_f(po, INVERT_CC(cc))) {
                vinfo_decref(v, po);
                return psyco_vi_Zero();
            }
            need_reference(po, v);
            return v;
        }
    }
    if (f != NULL && PyDescr_IsData(descr))
        return Psyco_META3(po, f, CfCommonNewRefPyObject, "lvl", descr, obj,
                           tp);

    /* a virtual instance's own attributes are known */
    if (PsycoInstance_IsVirtual(obj)) {
        int s, present;
        v = psyco_slot_of(po, obj, NULL, vname);
        if (v == NULL)
            return NULL;
        s = (int)CompileTime_Get(v->source)->value;
        vinfo_decref(v, po);
        present = s >= 0 ? instance_present(po, obj, s) : 0;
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
        le_layout_t *l;
        int s;
        r = PsycoCompact_Check(po, obj, &l);
        if (r < 0)
            goto error;
        v = COMPACT_REAL;
        /* a compact dict's slots hold its keys, never its attributes */
        if (r > 0 && l->keys != NULL)
            goto class_attribute;
        if (r > 0) {
            v = psyco_slot_of(po, obj, l, vname);
            if (v == NULL)
                goto error;
            s = (int)CompileTime_Get(v->source)->value;
            vinfo_decref(v, po);
            if (s < 0)
                goto class_attribute;
            v = PsycoBlock_GetSlot(po, obj, l, s);
        }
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
    /* not found: __getattr__, or the generic call raises AttributeError
       (hasattr's lookup: none) */
    if (hook) {
        PyObject *f;
        r = hook_lookup(po, tp, &tp->tp_getattro, s_getattr, &f);
        if (r < 0)
            return NULL;
        if (r > 0 && f != NULL && PyFunction_Check(f))
            return error_context(
                po,
                call_hook(po, f, obj, &vname, 1,
                          lookup ? (const void *)PsycoObject_LookupAttr
                                 : (const void *)PsycoObject_GetAttr,
                          generic == (void *)PyObject_GetAttr),
                generic, obj, vname);
    }
    else if (lookup)
        return psyco_vi_Zero();
    /* PyObject_GetAttr's AttributeError, made only if something looks */
    else if (generic == (void *)PyObject_GetAttr && vget == NULL) {
        PsycoException_RaiseAttr(po, obj, vname);
        return NULL;
    }
generic:
    if (vget != NULL)
        vinfo_decref(vget, po);
    return psyco_generic_call(po, generic, flags, "vv", obj, vname);
error:
    if (vget != NULL)
        vinfo_decref(vget, po);
    return NULL;
}

/* A load from a heap class whose metaclass is type, or a heap metaclass
   whose load is type's (abc.ABCMeta), as type_getattro does it.
   A data descriptor of type itself (static, so looked up now) is
   CPython's load; type's other attributes come only after the class's
   own. A heap metaclass's attribute is looked up behind a guard of its
   own (Psyco_TypeLookup), keyed by the class's guard: a data descriptor,
   or one whose type is a heap type, which may gain __set__, is CPython's
   load; its other attributes come only after the class's own. Else the class's
   attribute, compiled under a guard of the class as generic_getattr's, whose
   kind (class_load_kind) is the attribute with bit 1 set, so loads from
   instances and from classes keep guards of their own: a function, a C slot's
   wrapper or an attribute that isn't a descriptor is the constant; a static or
   class method's __get__ is called with no instance; anything else, or no
   attribute, is CPython's load. An instance of a heap type may have or gain a
   __get__ (in its class, or by a new __class__) that the guard doesn't see:
   compiled code checks its type's tp_descr_get is NULL, and is CPython's load
   if not, so that the kind doesn't depend on it. */
#define CLASS_KIND(descr) ((PyObject *)((uintptr_t)(descr) | 2))
static PyObject *
class_load_kind(PyTypeObject *cls, PyObject *name)
{
    PyObject *descr = _PyType_Lookup(&PyType_Type, name);
    PyTypeObject *dtp;
    if (descr != NULL && Py_TYPE(descr)->tp_descr_set != NULL)
        return LOAD_GENERIC;
    descr = _PyType_Lookup(cls, name); /* borrowed */
    if (descr == NULL)
        return LOAD_GENERIC;
    dtp = Py_TYPE(descr);
    if ((dtp->tp_flags & Py_TPFLAGS_HEAPTYPE) || dtp->tp_descr_get == NULL ||
        dtp == &PyFunction_Type || dtp == &PyStaticMethod_Type ||
        dtp == &PyClassMethod_Type || dtp == &PyWrapperDescr_Type)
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
    static load_guard_t respawn_guard; /* never valid */

    enable_version_tag(cls);
    descr = class_load_kind(cls, name);
    LE_LOG_READ(po, descr, type_witness(cls));
    guard = replay_guard(po, cls, name, CLASS_KIND(descr), &respawn_guard);
    cc = type_changed(po, cls, &guard->guard);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc)) {
        generic = cimpl_class_load_changed;
        goto generic;
    }
    if (descr == LOAD_GENERIC)
        goto generic;
    if (Py_TYPE(cls) != &PyType_Type) {
        PyTypeObject *meta = Py_TYPE(cls), *mtp;
        PyObject *mdescr;
        int r = Psyco_TypeLookup(
            po, meta,
            (char *)load_guard(cls, name, CLASS_KIND(descr), true) + 1, name,
            &mdescr);
        if (r < 0)
            return NULL;
        if (r == 0) {
            if (psyco_generic_call(po, cimpl_type_lookup_changed,
                                   CfNoReturnValue | CfNoPython | CfNoBlock,
                                   "lll", (long)meta, (long)name,
                                   (long)mdescr) == NULL)
                return NULL;
            goto generic;
        }
        mtp = mdescr != NULL ? Py_TYPE(mdescr) : NULL;
        if (mtp != NULL && ((mtp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
                            mtp->tp_descr_set != NULL))
            goto generic;
    }
    le_piece_pin(descr); /* held while the compiled code lives */
    dtp = Py_TYPE(descr);
    if (dtp->tp_flags & Py_TPFLAGS_HEAPTYPE) {
        cc = heap_descr_slot(po, descr, TYPE_tp_descr_get);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc))
            goto generic;
    }
    else if (dtp->tp_descr_get != NULL && dtp != &PyFunction_Type &&
             dtp != &PyWrapperDescr_Type) /* both give themselves */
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
       descriptor for the name); members alone, or members and a managed
       dict with no values, too */
    if (has_managed_values(tp) || !instance_has_dict(tp) ||
        (tp->tp_dictoffset < 0 && !no_members(tp)))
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

#if LE_HAS_DICT_WATCHERS
/* -2 until first asked for, -1 if none could be had */
static int dict_watcher_id = -2;

static int
dict_event(PyDict_WatchEvent event, PyObject *dict, PyObject *key,
           PyObject *value);

DEFINEFN
bool
le_dict_watch(PyDictObject *mp)
{
    if (dict_watcher_id == -2) {
        dict_watcher_id = PyDict_AddWatcher(dict_event);
        if (dict_watcher_id < 0)
            PyErr_Clear(); /* all taken: compiled code caches less */
    }
    if (dict_watcher_id < 0)
        return false;
    if (PyDict_Watch(dict_watcher_id, (PyObject *)mp) < 0)
        OUT_OF_MEMORY(); /* only for a bad id or a non-dict */
    return true;
}

/* The listed spots, chained in buckets by dict and name hash. A trip
   writes into the code, and a nop is written back only by
   le_global_spot_rearm, from the spot's own stub. */
static le_spot_link_t **spot_buckets;
static size_t spot_buckets_size, spot_links;
/* how often each (dict, name hash) tripped, saturating; names that share
   a counter only fall back sooner */
#define SPOT_TRIPS_SIZE 4096
static unsigned char spot_trips[SPOT_TRIPS_SIZE];

static size_t
spot_mix(PyObject *dict, Py_hash_t hash)
{
    return (((uintptr_t)dict >> 4) ^ (size_t)hash) * 0x9E3779B97F4A7C15u >> 17;
}

static void
spot_link_out(le_spot_link_t *l)
{
    if (l->pprev == NULL)
        return;
    *l->pprev = l->next;
    if (l->next != NULL)
        l->next->pprev = l->pprev;
    l->next = NULL;
    l->pprev = NULL;
    spot_links--;
}

static void
spot_link_in(le_spot_link_t *l)
{
    le_spot_link_t **b = &spot_buckets[spot_mix(l->dict, l->spot->hash) &
                                       (spot_buckets_size - 1)];
    l->next = *b;
    if (l->next != NULL)
        l->next->pprev = &l->next;
    l->pprev = b;
    *b = l;
    spot_links++;
}

static bool
spot_buckets_grow(void)
{
    size_t i, old = spot_buckets_size;
    size_t size = old ? 2 * old : 256;
    le_spot_link_t **was = spot_buckets, *l, *next;
    le_spot_link_t **table = PyMem_RawCalloc(size, sizeof(le_spot_link_t *));
    if (table == NULL)
        return false;
    spot_buckets = table;
    spot_buckets_size = size;
    spot_links = 0;
    for (i = 0; i < old; i++)
        for (l = was[i]; l != NULL; l = next) {
            next = l->next;
            spot_link_in(l);
        }
    PyMem_RawFree(was);
    return true;
}

static void
spot_unlist(le_global_spot_t *s)
{
    spot_link_out(&s->link[0]);
    spot_link_out(&s->link[1]);
}

/* a piece holding the spot's code is freed */
static void
spot_release(void *closure)
{
    le_global_spot_t *s = (le_global_spot_t *)closure;
    spot_unlist(s);
    if (--s->holders == 0)
        PyMem_Free(s);
}

static bool
spot_list(le_global_spot_t *s)
{
    int i;
    spot_unlist(s);
    for (i = 0; i < 2; i++)
        if (s->name != NULL && s->link[i].dict != NULL &&
            !le_dict_watch((PyDictObject *)s->link[i].dict))
            return false;
    if (2 * (spot_links + 2) > spot_buckets_size && !spot_buckets_grow())
        return false;
    for (i = 0; i < 2; i++)
        if (s->link[i].dict != NULL)
            spot_link_in(&s->link[i]);
    return true;
}

static void
spot_trip(le_global_spot_t *s)
{
    spot_unlist(s);
    psyco_global_spot_trip(s->at, s->stub);
}

static le_global_spot_t *
spot_new(code_t *at, code_t *stub)
{
    le_piece_t *o = psyco_code_piece(at), *owner = psyco_code_room_owner(at);
    le_global_spot_t *s = PyMem_Calloc(1, sizeof(le_global_spot_t));
    if (s == NULL)
        OUT_OF_MEMORY();
    s->holders = (o != NULL) + (owner != NULL && owner != o);
    if (s->holders == 0) /* kept for good, as the code is */
        s->holders = 1;
    else {
        if (o != NULL)
            le_piece_on_free_in(o, spot_release, s);
        if (owner != NULL && owner != o)
            le_piece_on_free_in(owner, spot_release, s);
    }
    s->at = at;
    s->stub = stub;
    LE_RELOC_SLOT(&s->at);
    LE_RELOC_SLOT(&s->stub);
    s->link[0].spot = s->link[1].spot = s;
    return s;
}

static void
spot_arm_first(le_global_spot_t *s)
{
    psyco_global_spot_arm(s->at, s->stub);
    if (!spot_list(s))
        psyco_global_spot_trip(s->at, s->stub);
}

DEFINEFN
le_global_spot_t *
le_global_spot_new(code_t *at, code_t *stub, PyObject *name, PyObject *globals,
                   PyObject *builtins)
{
    le_global_spot_t *s = spot_new(at, stub);
    s->name = name;
    s->hash = PyObject_Hash(name);
    s->link[0].dict = globals;
    s->link[1].dict = builtins != globals ? builtins : NULL;
    spot_arm_first(s);
    return s;
}

#if LE_CLASS_SPOTS
DEFINEFN
le_global_spot_t *
le_class_spot_new(code_t *at, code_t *stub, PyTypeObject *tp)
{
    le_global_spot_t *s = spot_new(at, stub);
    s->link[0].dict = (PyObject *)tp;
    spot_arm_first(s);
    return s;
}

DEFINEFN
bool
le_class_spots_trip(PyTypeObject *tp)
{
    le_spot_link_t *l, *next;
    bool tripped = false;
    unsigned char *t =
        &spot_trips[spot_mix((PyObject *)tp, 0) & (SPOT_TRIPS_SIZE - 1)];
    if (*t < UCHAR_MAX)
        (*t)++;
    if (spot_links == 0)
        return false;
    l = spot_buckets[spot_mix((PyObject *)tp, 0) & (spot_buckets_size - 1)];
    for (; l != NULL; l = next) {
        next = l->next;
        if (l->dict == (PyObject *)tp && l->spot->name == NULL) {
            spot_trip(l->spot);
            tripped = true;
        }
    }
    return tripped;
}

DEFINEFN
int
le_class_spot_trips(PyTypeObject *tp)
{
    return spot_trips[spot_mix((PyObject *)tp, 0) & (SPOT_TRIPS_SIZE - 1)];
}
#endif

DEFINEFN
bool
le_global_spot_rearm(le_global_spot_t *s)
{
    if (!spot_list(s))
        return false;
    psyco_global_spot_arm(s->at, s->stub);
    return true;
}

DEFINEFN
int
le_global_spot_trips(PyObject *dict, PyObject *name)
{
    Py_hash_t hash = PyObject_Hash(name);
    return spot_trips[spot_mix(dict, hash) & (SPOT_TRIPS_SIZE - 1)];
}

/* A trip unlists both links of its spot: the other, if next in the
   chain walked, is skipped. Every spot of the dict: */
static int
spots_trip_all(PyObject *dict)
{
    le_spot_link_t *l, *next;
    size_t i;
    for (i = 0; i < spot_buckets_size; i++)
        for (l = spot_buckets[i]; l != NULL; l = next) {
            next = l->next;
            if (l->dict == dict && l->spot->name != NULL) {
                if (next != NULL && next->spot == l->spot)
                    next = next->next;
                spot_trip(l->spot);
            }
        }
    return 0;
}

/* the spots of the name 'key', an exact str of hash 'hash', in 'dict',
   in the chain from 'l' */
static int
spots_trip_name(PyObject *dict, PyObject *key, Py_hash_t hash,
                le_spot_link_t *l)
{
    le_spot_link_t *next;
    bool tripped = false;
    for (; l != NULL; l = next) {
        next = l->next;
        if (l->dict == dict && l->spot->name != NULL &&
            l->spot->hash == hash &&
            (l->spot->name == key ||
             PyUnicode_Compare(l->spot->name, key) == 0)) {
            if (next != NULL && next->spot == l->spot)
                next = next->next;
            spot_trip(l->spot);
            tripped = true;
        }
    }
    if (tripped) {
        unsigned char *t =
            &spot_trips[spot_mix(dict, hash) & (SPOT_TRIPS_SIZE - 1)];
        if (*t < UCHAR_MAX)
            (*t)++;
    }
    return 0;
}
#endif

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

static size_t
dict_count_slot(dict_count_t **table, size_t size, PyDictObject *mp)
{
    size_t i = ((uintptr_t)mp >> 4) * 0x9E3779B97F4A7C15u & (size - 1);
    while (table[i] != NULL && table[i]->dict != mp) i = (i + 1) & (size - 1);
    return i;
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
    if (!le_dict_watch(mp))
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
    return &c->count;
}
#endif

#if LE_HAS_DICT_WATCHERS
#if !LE_HAS_DICT_VERSION_TAG
static void
dict_event_count(PyObject *dict)
{
    dict_count_t *c = dict_counts[dict_count_slot(
        dict_counts, dict_counts_size, (PyDictObject *)dict)];
    if (c != NULL)
        c->count++;
}
#endif

/* Every event of a watched dict comes before the change. A store's walks
   no further than an empty bucket, with only tail calls, as it comes with
   every store into a module's globals. */
static int
dict_event(PyDict_WatchEvent event, PyObject *dict, PyObject *key,
           PyObject *value)
{
    Py_hash_t hash;
    le_spot_link_t *l;
#if !LE_HAS_DICT_VERSION_TAG
    if (dict_counts_size != 0)
        dict_event_count(dict);
#endif
    if (event == PyDict_EVENT_DEALLOCATED)
        le_code_globals_freed(dict);
    if (spot_links == 0)
        return 0;
    if (event != PyDict_EVENT_ADDED && event != PyDict_EVENT_MODIFIED &&
        event != PyDict_EVENT_DELETED) /* cleared, cloned into, freed */
        return spots_trip_all(dict);
    if (!PyUnicode_CheckExact(key)) /* it may equal any name */
        return spots_trip_all(dict);
    /* a str's hash, kept once made, as it is for a key */
    hash = *(Py_hash_t *)((char *)key + LE_OFS_PyASCIIObject__hash);
    if (hash == -1)
        hash = PyObject_Hash(key);
    l = spot_buckets[spot_mix(dict, hash) & (spot_buckets_size - 1)];
    if (l == NULL)
        return 0;
    return spots_trip_name(dict, key, hash, l);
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

/* object.__setattr__ or __delattr__ (value NULL) called on obj, check of
   the class and all */
static int
cimpl_object_setattr(PyObject *obj, PyObject *name, PyObject *value)
{
    PyObject *f = PyDict_GetItem(le_type_dict(&PyBaseObject_Type),
                                 value != NULL ? s_setattr : s_delattr);
    PyObject *r = f == NULL ? NULL
                  : value != NULL
                      ? PyObject_CallFunctionObjArgs(f, obj, name, value, NULL)
                      : PyObject_CallFunctionObjArgs(f, obj, name, NULL);
    if (r == NULL)
        return -1;
    Py_DECREF(r);
    return 0;
}

/* object.__setattr__ and __delattr__ refuse an instance of a class with a
   C base that overrides tp_setattro (typeobject.c:hackcheck): never one of
   a class whose MRO is Python classes and object */
static bool
object_setattr_applies(PyTypeObject *tp)
{
    PyObject *mro = tp->tp_mro;
    Py_ssize_t i;
    if (mro == NULL || !PyTuple_Check(mro))
        return false;
    for (i = 0; i < PyTuple_GET_SIZE(mro); i++) {
        PyTypeObject *b = (PyTypeObject *)PyTuple_GET_ITEM(mro, i);
        if (b != &PyBaseObject_Type &&
            (!PyType_Check(b) || !(b->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
             (b->tp_setattro != PyObject_GenericSetAttr &&
              b->tp_setattro != psyco_slot_tp_setattro)))
            return false;
    }
    return true;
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
   class's guard seeing it. Assigns the version tag first.
   With 'generic_only', for object.__setattr__ and __delattr__, which
   ignore tp_setattro: as if it were PyObject_GenericSetAttr, or
   cimpl_object_setattr where their check of the class (hackcheck) might
   refuse it. */
static void *
store_kind(PyTypeObject *tp, PyObject *name, bool generic_only)
{
    PyObject *descr = NULL;
    setattrofunc setattro = tp->tp_setattro;
    if (generic_only && !object_setattr_applies(tp))
        return (void *)cimpl_object_setattr;
    if (generic_only)
        setattro = PyObject_GenericSetAttr;
    if (le_type_dict(tp) != NULL)
        descr = _PyType_Lookup(tp, name); /* borrowed */
    if (setattro == PyObject_GenericSetAttr && slot_member(tp, descr) != NULL)
        return SLOT_KIND(descr);
    if (setattro != PyObject_GenericSetAttr ||
        (tp->tp_dictoffset <= 0 && !has_managed_values(tp) &&
         !(tp->tp_dictoffset < 0 && !no_members(tp))) ||
        le_type_dict(tp) == NULL)
        return setattro;
    if (descr != NULL && ((Py_TYPE(descr)->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
                          Py_TYPE(descr)->tp_descr_set != NULL))
        return setattro;
    return (void *)cimpl_instance_dict_set;
}

/* A store of object.__setattr__ or __delattr__ ignores tp_setattro: its
   guard is not shared with other stores' where tp_setattro isn't the
   generic one */
static bool
store_bypasses(PyTypeObject *tp, bool generic_only)
{
    return generic_only && tp->tp_setattro != PyObject_GenericSetAttr;
}

/* The guard of every store site of 'name' on 'tp' compiled to do 'kind'
   (NULL if there is none and 'create' is false, or on an error). It only
   ever holds a state of the type in which store_kind gives 'kind', so any
   of those sites may set it to such a state. A record (dict_record). */
static attr_guard_t *
store_guard(PyTypeObject *tp, PyObject *name, void *kind, bool bypass,
            bool create)
{
    /* (type, name, kind, bypass) -> capsule address */
    static PyObject *guards = NULL;
    PyObject *key;
    attr_guard_t *guard;
    bool made;
    if (guards == NULL && (guards = PyDict_New()) == NULL)
        return NULL;
    key = Py_BuildValue("(kOki)", (unsigned long)tp, name, (unsigned long)kind,
                        (int)bypass);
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
    guard = store_guard(tp, name, store_kind(tp, name, false), false, false);
    LE_STAT(psyco_stat_store_type_changes++);
    if (guard != NULL)
        store_guard_set(guard, tp);
    else if (PyErr_Occurred())
        return -1;
    return PyObject_SetAttr(obj, name, value);
}

/* the same for object.__setattr__ or __delattr__ */
static int
cimpl_generic_store_type_changed(PyObject *obj, PyObject *name,
                                 PyObject *value)
{
    PyTypeObject *tp = Py_TYPE(obj);
    attr_guard_t *guard;
    enable_version_tag(tp);
    guard = store_guard(tp, name, store_kind(tp, name, true),
                        store_bypasses(tp, true), false);
    LE_STAT(psyco_stat_store_type_changes++);
    if (guard != NULL)
        store_guard_set(guard, tp);
    else if (PyErr_Occurred())
        return -1;
    return cimpl_object_setattr(obj, name, value);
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
    PyTypeObject *vtp;
    inline_store_t s;
    vinfo_t *old = NULL;
    bool ok;
    if (!compute_vinfo(obj, po))
        return false;
    /* a number over the value it replaces: read first, as a load would */
    if (!fresh && PsycoObject_Reusable(v)) {
        old = instance_dict_get(po, obj, tp, c->name, false);
        if (old == NULL)
            return false;
    }
    ok = PsycoObject_ComputeOver(po, v, old);
    vinfo_xdecref(old, po);
    if (!ok)
        return false;
    vtp = Psyco_KnownType(v);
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
        LE_TYPES_MAY_CHANGE(po);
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
    vinfo_t *old;
    old = psyco_get_field_offset(po, obj, SLOT_object, offset);
    if (old == NULL)
        return NULL;
    /* the member is a real object's: what it holds is real */
    if (!PsycoObject_ComputeOver(po, v, old) ||
        !psyco_put_field_offset(po, obj, SLOT_object, offset, v)) {
        vinfo_decref(old, po);
        return NULL;
    }
    consume_reference(po, v);
    LE_TYPES_MAY_CHANGE(po);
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
static PyObject *
layout_name(PyTypeObject *tp, int s);

/* The class keys of an instance of class tp with the attributes in
   'slots' (n of them, in the order set) given 'name' as CPython's store
   would give it them: an instance of the class, made as object.__new__
   makes it, takes those attributes, in that order, then 'name', through
   CPython's own store, and is dropped, its class's finaliser put aside
   meanwhile, as it never lived. Not for a class with a C tp_del, nor one
   object.__new__ refuses (an abstract class). Where making the scratch
   instance took one from the room the keys have left (CPython shrinks
   dk_usable by one per instance made with values), it is given back: one
   per name learnt would leave the class's instances too little room for
   their attributes, which would then go into a dict of their own. */
static void
class_keys_grow(PyTypeObject *tp, const int *slots, int n, PyObject *name)
{
    PyObject *type, *value, *tb, *args, *scratch;
    destructor finalize = tp->tp_finalize;
    le_dictkeys_t *keys = class_keys(tp);
    Py_ssize_t usable = keys != NULL ? keys->dk_usable : 0;
    int i;
    if (tp->tp_del != NULL)
        return;
    PyErr_Fetch(&type, &value, &tb);
    args = PyTuple_New(0);
    scratch = args ? PyBaseObject_Type.tp_new(tp, args, NULL) : NULL;
    Py_XDECREF(args);
    if (keys != NULL && class_keys(tp) == keys &&
        keys->dk_usable == usable - 1)
        keys->dk_usable = usable;
    if (scratch != NULL) {
        for (i = 0; i < n; i++)
            if (PyObject_GenericSetAttr(scratch, layout_name(tp, slots[i]),
                                        Py_None) < 0)
                break;
        if (i == n)
            PyObject_GenericSetAttr(scratch, name, Py_None);
        /* its dealloc runs no Python: it holds only None */
        tp->tp_finalize = NULL;
        Py_DECREF(scratch);
        tp->tp_finalize = finalize;
    }
    PyErr_Clear();
    PyErr_Restore(type, value, tb);
}

static int
class_keys_have(PsycoObject *po, vinfo_t *o, PyObject *name)
{
    PyTypeObject *tp = instance_type(o);
    le_dictkeys_t *keys = class_keys(tp);
    vinfo_t *vn;
    Py_ssize_t i, n;
    bool have = keys == NULL || class_keys_index(keys, name) >= 0;
    /* a name new to the keys joins them now, as the store of a real
       instance would have joined it: the instance stays virtual. The keys
       only grow, so code compiled for them stays right; a replay reads
       the answer from the log */
    if (!have && !is_respawning(po)) {
        int slots[INST_SLOTS_MAX], n = instance_order(o, slots);
        class_keys_grow(tp, slots, n, name);
        keys = class_keys(tp);
        have = keys == NULL || class_keys_index(keys, name) >= 0;
    }
    LE_LOG_READ(po, have, 0);
    if (have)
        return 1;
    if (!has_managed_values(tp)) {
        vinfo_t *vk = o->array->items[iINST_KEYS_AT];
        if (vk == NULL) {
            vinfo_t *vt = vinfo_new(CompileTime_New((long)tp));
            le_piece_pin((PyObject *)tp);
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
        le_piece_pin((PyObject *)tp);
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
   never replaces; elsewhere it is LeJIT's own list of names, kept as long
   as the class, as its compact blocks outlive the code that made them.
   The members __slots__ gave its instances come first, which never
   change (layout_members): the slot of a name in the class keys is its
   index past them. A member is never found by its name, as a name in the
   dict may be the same, but where the class's descriptor is its
   (member_slot); where the instances keep their attributes in members
   alone, their names are the layout. */
static le_addrmap_t own_layouts; /* class -> list of names */

static PyObject *
own_layout(PyTypeObject *tp)
{
    PyObject **rec = le_class_record(&own_layouts, tp), *names;
    PyMemberDef *const *defs;
    int i, n;
    if (*rec != NULL)
        return *rec;
    n = layout_members(tp, &defs);
    if ((names = PyList_New(n)) == NULL)
        OUT_OF_MEMORY();
    for (i = 0; i < n; i++) {
        PyObject *name = PyUnicode_InternFromString(defs[i]->name);
        if (name == NULL) {
            Py_DECREF(names);
            OUT_OF_MEMORY();
        }
        PyList_SET_ITEM(names, i, name);
    }
    PyObject_GC_UnTrack(names); /* not the program's to find */
    *rec = names;
    return names;
}

/* the slot of the exact str 'name', or -1; nothing is made, so that a
   real instance being taken into a block can be asked about */
static int
layout_find(PyTypeObject *tp, PyObject *name)
{
    PyObject *names;
    PyMemberDef *const *defs;
    const char *utf8;
    Py_ssize_t i;
    int n = layout_members(tp, &defs);
    if (!instance_has_dict(tp)) {
        utf8 = PyUnicode_AsUTF8(name);
        if (utf8 == NULL) {
            PyErr_Clear();
            return -1;
        }
        for (i = 0; i < n; i++)
            if (strcmp(defs[i]->name, utf8) == 0)
                return (int)i;
        return -1;
    }
    if (has_managed_values(tp)) {
        i = class_keys_index(class_keys(tp), name);
        return i >= 0 && i + n < INST_SLOTS_MAX ? (int)i + n : -1;
    }
    names = psyco_record_find(&own_layouts, tp);
    for (i = n; names != NULL && i < PyList_GET_SIZE(names); i++) {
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
    PyMemberDef *const *defs;
    int n = layout_members(tp, &defs);
    if (s >= n && has_managed_values(tp))
        return *le_dict_key_slot(class_keys(tp), s - n);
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
    if (s >= 0 || has_managed_values(tp) || !instance_has_dict(tp))
        return s;
    names = own_layout(tp);
    if (PyList_GET_SIZE(names) >= INST_SLOTS_MAX)
        return -1;
    if (PyList_Append(names, name) < 0)
        OUT_OF_MEMORY();
    return (int)PyList_GET_SIZE(names) - 1;
}

/* the most slots an instance block has */
#define INST_ROOM INST_SLOTS_MAX

/* the names class tp has slots for now */
static int
layout_count(PyTypeObject *tp)
{
    PyObject *names;
    PyMemberDef *const *defs;
    Py_ssize_t n = layout_members(tp, &defs);
    if (!instance_has_dict(tp))
        ;
    else if (has_managed_values(tp))
        n += class_keys(tp)->dk_nentries;
    else if ((names = psyco_record_find(&own_layouts, tp)) != NULL)
        n = PyList_GET_SIZE(names);
    return n < INST_ROOM ? (int)n : INST_ROOM;
}

/* The slots an instance block of class tp is made with, 'nset' or more:
   one for each name the class has, ROOM_SPARE more for names it learns
   later (le_layout_store) where it can learn any (not one whose names are
   its members), and the word pymalloc's 16-byte rounding would leave
   free. A block given a name it has no slot for is made real. */
#define ROOM_SPARE 2

static int
class_room(PyTypeObject *tp, int nset)
{
    int n = layout_count(tp), spare = instance_has_dict(tp) ? ROOM_SPARE : 0;
    if (n < nset)
        n = nset;
    n += spare + (3 + n + spare) % 2;
    return n < INST_ROOM ? n : INST_ROOM;
}

/* Classes that needed a name past their layout's last slot: their
   instances are made real from then on, never compact (PsycoInstance_New,
   instance_take). */
static le_addrmap_t classes_full;

static bool
class_full(PyTypeObject *tp)
{
    return psyco_record_find(&classes_full, tp) != NULL;
}

static void
class_set_full(PyTypeObject *tp)
{
    PyObject **rec = le_class_record(&classes_full, tp);
    if (*rec == NULL) {
        Py_INCREF(Py_True);
        *rec = Py_True;
    }
}

/* a plain class with no __slots__, made by a class statement: its
   instances' layout, as type_new gives it, and its dealloc */
static PyTypeObject *plain_class;

/* CPython's dealloc of a class */
static destructor type_dealloc;

/* type's tp_dealloc: what LeJIT keeps by the class's address is forgotten.
   Only the main interpreter's classes have any. */
static void
class_dealloc(PyObject *o)
{
    PyTypeObject *tp = (PyTypeObject *)o;
#if LE_HAS_GC_STATE_IN_INTERP
    /* a class dies in its own interpreter, which may not hold the main
       one's GIL */
    if (PyThreadState_GET()->interp == PyInterpreterState_Main())
#endif
    {
        le_class_dies(tp);
        le_class_record_drop(&own_layouts, tp);
        le_class_record_drop(&classes_full, tp);
    }
    type_dealloc(o);
}

/* whether class_dealloc is told of heap class tp's death: not where its
   metaclass, or the static type that one is made from, has a dealloc of
   its own, or took type's before LeJIT was there */
static bool
death_told(PyTypeObject *tp)
{
    PyTypeObject *meta = Py_TYPE(tp);
    while (meta->tp_dealloc == plain_class->tp_dealloc) meta = meta->tp_base;
    return meta->tp_dealloc == class_dealloc;
}

/* the set slots of block layout l, in the order set, into 'slots': their
   number */
static int
layout_order(le_layout_t *l, int *slots)
{
    int s, n = 0;
    for (s = 0; s < l->nslots; s++)
        if (LE_SLOT_SET(l, s)) {
            slots[n] = l->order != 0 ? (int)((l->order >> (4 * n)) & 15) : s;
            n++;
        }
    return n;
}

/* Before a store of 'name' into a compact block of layout l: a name new to
   the class joins its keys, as CPython's store into an instance with the
   block's attributes would join it (class_keys_grow), and its layout,
   last, as a virtual instance's store joins them (class_keys_have,
   layout_slot). A name with no slot left marks the class full. A replay
   reads the slot the compile found (psyco_slot_of). */
static void
compact_learns(PsycoObject *po, le_layout_t *l, PyObject *name)
{
    PyTypeObject *tp = l->tp;
    le_dictkeys_t *keys;
    int slots[INST_SLOTS_MAX], n;
    if (is_respawning(po) || !PyUnicode_CheckExact(name) ||
        layout_find(tp, name) >= 0)
        return;
    keys = (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ? class_keys(tp) : NULL;
    if (keys != NULL && class_keys_index(keys, name) < 0) {
        n = layout_order(l, slots);
        class_keys_grow(tp, slots, n, name);
    }
    if (layout_slot(tp, name) < 0)
        class_set_full(tp);
}

/* the slot virtual instance 'o' takes 'v' as its attribute 'name' in;
   -1 where it can't, or -2. A name new to the class keys joins them first
   (class_keys_have); where it can't, the store is a real one's. */
static int
instance_takes(PsycoObject *po, vinfo_t *o, PyObject *name, vinfo_t *v)
{
    int r;
    extra_assert(!vinfo_would_be_recursive(o, v));
    r = class_keys_have(po, o, name);
    if (r <= 0)
        return r < 0 ? -2 : -1;
    r = layout_slot(instance_type(o), name);
    if (r < 0)
        class_set_full(instance_type(o));
    return r;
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

/* the slot of virtual instance 'o' that holds its attribute 'name', -1
   where it has none, or -2 */
static int
instance_has(PsycoObject *po, vinfo_t *o, PyObject *name)
{
    vinfo_t *vname = vinfo_new(CompileTime_New((long)name));
    vinfo_t *vs = psyco_slot_of(po, o, NULL, vname);
    int s, present;
    vinfo_decref(vname, po);
    if (vs == NULL)
        return -2;
    s = (int)CompileTime_Get(vs->source)->value;
    vinfo_decref(vs, po);
    present = s >= 0 ? instance_present(po, o, s) : 0;
    if (present < 0)
        return -2;
    return present ? s : -1;
}

#define WRITTEN_MASK 0xffff
#define WRITTEN_INDEX 16

/* shared virtual instance or shaped dict v's iINST_WRITTEN (or
   iDICT_WRITTEN), -1 for none */
static long
instance_written_word(vinfo_t *v)
{
    int first;
    vinfo_t *m = v->array->items[shared_parts(v, &first) + 1];
    return m != NULL ? CompileTime_Get(m->source)->value : -1;
}

/* the slots shared virtual instance v was written in by this frame */
static int
instance_written_mask(vinfo_t *v)
{
    long w = instance_written_word(v);
    return w < 0 ? 0 : (int)(w & WRITTEN_MASK);
}

static void
instance_set_written(PsycoObject *po, vinfo_t *v, long word)
{
    int first;
    vinfo_setitem(po, v, shared_parts(v, &first) + 1,
                  vinfo_new(CompileTime_NewSk(sk_new(word, SkFlagFixed))));
}

/* the machine frame's holder of the shared instances it wrote */
static vinfo_t **
holder_of(PsycoObject *po)
{
    return &psyco_level_vlocals(po, 0)[INDEX_LOC_SHARED];
}

/* written shared virtual instance v kept by the machine frame's holder,
   at its index */
static void
holder_keep(PsycoObject *po, vinfo_t *v)
{
    vinfo_t **h = holder_of(po);
    int i = (int)(instance_written_word(v) >> WRITTEN_INDEX);
    if (*h == NULL) {
        *h = vinfo_new(SOURCE_NOT_IMPORTANT);
        (*h)->array = array_new(i + 1);
    }
    else if ((*h)->array->count <= i)
        vinfo_array_grow(*h, i + 1);
    if ((*h)->array->items[i] == NULL) {
        vinfo_incref(v);
        (*h)->array->items[i] = v;
    }
}

/* shared virtual instance v, no longer virtual, out of the holder,
   unless the holder's is its last reference, which the frame's exit lets
   go of: whoever is making it compact or real is still using it */
static void
holder_drop(PsycoObject *po, vinfo_t *v, long word)
{
    vinfo_t *h = *holder_of(po);
    int i = (int)(word >> WRITTEN_INDEX);
    if (word >= 0 && h != NULL && i < h->array->count &&
        h->array->items[i] == v && v->refcount > 1)
        vinfo_setitem(po, h, i, NULL);
}

/* slot s of shared virtual instance v, or entry s of a shared shaped
   dict, written by this frame */
static void
instance_written(PsycoObject *po, vinfo_t *v, int s)
{
    instance_set_written(po, v, instance_written_word(v) | (1L << s));
    holder_keep(po, v);
}

DEFINEFN
void
PsycoInstance_FieldWritten(PsycoObject *po, vinfo_t *v, int s)
{
    instance_written(po, v, s);
}

/* whether a store of 'name' into shared virtual instance 'obj' can be
   kept in this frame's fields: into a slot set on every path, which
   leaves its order and its slots as the caller has them. A replay reads
   the slot the compile found. */
static bool
shared_writes_at(PsycoObject *po, vinfo_t *obj, PyObject *name)
{
    int s = layout_find(instance_type(obj), name);
    vinfo_t *f;
    LE_LOG_READ(po, s, 0);
    if (s < 0 || s >= instance_nslots(obj) || instance_unset(obj, s))
        return false;
    f = INST_SLOT(obj, s);
    return !(is_runtime(f->source) && is_maybe_null(f->source));
}

/* del o.name of virtual instance 'o', set in slot s: it leaves the order,
   as a key deleted from its dict */
static bool
instance_delete(PsycoObject *po, vinfo_t *o, int s)
{
    int slots[INST_SLOTS_MAX], i, n, k;
    n = instance_order(o, slots);
    for (i = k = 0; i < n; i++)
        if (slots[i] != s)
            slots[k++] = slots[i];
    vinfo_setitem(po, o, iINST_SLOTS + s, psyco_vi_Zero());
    instance_set_order(po, o, slots, k);
    return true;
}

static int
compact_check(PsycoObject *po, vinfo_t *obj, le_layout_t **pl);

DEFINEFN
int
PsycoInstance_AttrNames(PsycoObject *po, vinfo_t *v, PyObject **names)
{
    int slots[INST_SLOTS_MAX], n = 0, s, r;
    PyTypeObject *tp;
    if (PsycoInstance_IsVirtual(v)) {
        tp = instance_type(v);
        for (s = 0; s < instance_nslots(v); s++)
            if (!instance_unset(v, s) && instance_present(po, v, s) < 0)
                return -1;
        n = instance_order(v, slots);
    }
    else if (PsycoInstance_IsCompact(v)) {
        le_layout_t *l;
        r = compact_check(po, v, &l);
        if (r <= 0)
            return r;
        /* which maybe-unset slots are set is known only where it runs */
        if (l->keys != NULL ||
            memchr(l->kinds, LE_SLOT_MAYBE_UNSET, (size_t)l->nslots) != NULL)
            return 0;
        tp = l->tp;
        n = layout_order(l, slots);
    }
    else
        return 0;
    /* those in its dict: not members */
    if (instance_has_dict(tp)) {
        PyMemberDef *const *defs;
        int k = 0, m = layout_members(tp, &defs);
        for (s = 0; s < n; s++)
            if (slots[s] >= m)
                slots[k++] = slots[s];
        n = k;
    }
    *names = PyTuple_New(n);
    if (*names == NULL)
        OUT_OF_MEMORY();
    for (s = 0; s < n; s++) {
        PyObject *name = layout_name(tp, slots[s]);
        Py_INCREF(name);
        PyTuple_SET_ITEM(*names, s, name);
    }
    return 1;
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
   name's hash computed now. slot_tp_setattro's __setattr__ or
   __delattr__, a Python function, is called directly, with the instance
   and the value as they are, behind a guard of the method.
   Respawns: the kind and the type's attribute are read through the log,
   so a replay compiles what the compile did, with a guard of its own, as
   generic_getattr's. */
static bool
heap_setattr(PsycoObject *po, vinfo_t *obj, PyTypeObject *tp, PyObject *name,
             vinfo_t *v, bool generic_only)
{
    static attr_guard_t respawn_guard; /* never valid */
    struct {
        void *kind; /* store_kind's */
        PyObject *descr;
        long bypass;
    } seen;
    void *kind;
    PyObject *descr;
    attr_guard_t *guard;
    vinfo_t *vd, *vv, *r;
    condition_code_t cc;
    int slot = -1;   /* a virtual instance's, where it takes the value */
    int member = -1; /* the slot of a member the store is into, or -1 */
    bool own;  /* into the instance's own storage: its dict or a member */
    bool hook; /* __setattr__ or __delattr__, called with them as they are */
    enable_version_tag(tp);
    seen.kind = store_kind(tp, name, generic_only);
    seen.descr = _PyType_Lookup(tp, name); /* borrowed */
    seen.bypass = store_bypasses(tp, generic_only);
    LE_LOG_READ(po, seen, type_witness(tp));
    kind = seen.kind;
    descr = seen.descr;
    hook = !generic_only && psyco_slot_tp_setattro != NULL &&
           kind == (void *)psyco_slot_tp_setattro;
    /* a member __slots__ gave the class is the instance's slot, as a name
       in its dict would be */
    if (kind == SLOT_KIND(descr) &&
        (PsycoInstance_IsVirtual(obj) || PsycoInstance_IsCompact(obj)))
        member = member_slot(tp, descr);
    own = kind == (void *)cimpl_instance_dict_set || member >= 0;
    /* a compact instance's slot stores a constant tuple in its form */
    if (v != NULL && own && PsycoInstance_IsCompact(obj)) {
        vinfo_t *form = PsycoTuple_StoredForm(v);
        bool ok = true;
        if (form != v)
            ok = heap_setattr(po, obj, tp, name, form, generic_only);
        vinfo_decref(form, po);
        if (form != v)
            return ok;
    }
    /* an instance a call shares is the same object in every frame of it:
       a store into an attribute it has on every path is kept in this
       frame's fields, for its return to give back; any other makes it
       compact through its word first */
    if (PsycoInstance_IsShared(obj) &&
        !(v != NULL && own && !PsycoInstance_IsVirtual(v) &&
          shared_writes_at(po, obj, name)) &&
        !instance_compact(po, obj))
        return false;
    /* before the guard is chosen, as generic_getattr's: taken back; or,
       one whose home has no slot for the name, written back, to be stored
       into as a compact one is */
    if (v != NULL && own) {
        if (PsycoInstance_IsCompact(obj) && !take_back_at(po, obj, name))
            return false;
        if (PsycoInstance_IsVirtual(obj) && instance_home(obj) != NULL) {
            int s = layout_find(tp, name);
            LE_LOG_READ(po, s, 0);
            if ((s < 0 || s >= instance_room(obj)) &&
                !instance_compact(po, obj))
                return false;
        }
    }
    /* a store that closes a cycle makes the instance compact, and the
       value with it below: a virtual can't hold itself, and the cycle
       finder frees a dead cycle of blocks */
    if (v != NULL && own && PsycoInstance_IsVirtual(obj) &&
        vinfo_would_be_recursive(obj, v) && !instance_compact(po, obj))
        return false;
    /* a virtual instance takes the value where its dict would; a deletion
       of an attribute it has unsets it, and of one it hasn't is CPython's,
       for its error */
    if (PsycoInstance_IsVirtual(obj)) {
        if (!own)
            slot = -1;
        else if (member >= 0) {
            int present = v == NULL ? instance_present(po, obj, member) : 1;
            slot = present < 0 ? -2 : present == 0 ? -1 : member;
        }
        else if (v != NULL)
            slot = instance_takes(po, obj, name, v);
        else
            slot = instance_has(po, obj, name);
        if (slot == -2 || (slot == -1 && !hook && !compute_vinfo(obj, po)))
            return false;
        extra_assert(slot < 0 || instance_home(obj) == NULL ||
                     slot < instance_room(obj));
    }
    /* a compact instance's slot is written in place, where it has one for
       the name, which its class learns first: with a value that is compact
       or real */
    if (PsycoInstance_IsCompact(obj)) {
        le_layout_t *l;
        slot = -1;
        if (own) {
            int known = compact_layout(po, obj, &l);
            if (known < 0)
                return false;
            if (known > 0 && member >= 0)
                slot = member < l->nslots ? member : -1;
            else if (known > 0) {
                vinfo_t *vname, *vs;
                if (v != NULL)
                    compact_learns(po, l, name);
                vname = vinfo_new(CompileTime_New((long)name));
                vs = psyco_slot_of(po, obj, l, vname);
                vinfo_decref(vname, po);
                if (vs == NULL)
                    return false;
                slot = (int)CompileTime_Get(vs->source)->value;
                vinfo_decref(vs, po);
            }
            if (known > 0) {
                /* a deletion is of a slot set */
                if (v == NULL && slot >= 0 && !LE_SLOT_SET(l, slot))
                    slot = -1;
            }
        }
        if (slot < 0 && !hook && !compute_vinfo(obj, po))
            return false;
        if (v != NULL && slot >= 0 && PsycoInstance_IsVirtual(v) &&
            !instance_compact(po, v))
            return false;
        if (v != NULL && slot >= 0 && PsycoList_IsVirtual(v) &&
            !PsycoList_Compact(po, v))
            return false;
        if (v != NULL && slot >= 0 && PsycoTuple_IsPlain(v) &&
            !tuple_compact(po, v))
            return false;
    }
    /* making a virtual value can collect garbage and so run any code: do it
       before the guard, and before the inline store's checks. An int or a
       float, which a compact slot may take unboxed, is made later if at
       all: making one never collects, nor writing one over the value a
       real object's store replaces (PsycoObject_ComputeOver). */
    if (v != NULL && !hook && !PsycoInstance_IsVirtual(obj) &&
        !(PsycoInstance_IsCompact(obj) &&
          (PsycoInstance_IsCompact(v) || boxes_without_gc(v))) &&
        !PsycoObject_Reusable(v) && !compute_vinfo(v, po))
        return false;
    /* chosen after what may be a respawn point above, so that the branch
       a respawn compiles has the real guard; a replay's, as load guards'
       (replay_guard) */
    if (is_respawning(po)) {
        guard = &respawn_guard;
#if LE_CLASS_SPOTS
        if (le_class_watcher >= 0) {
            guard = store_guard(tp, name, kind, seen.bypass != 0, true);
            if (guard == NULL)
                OUT_OF_MEMORY();
            if (kind == SLOT_KIND(descr))
                le_piece_pin(descr);
        }
#endif
    }
    else {
        guard = store_guard(tp, name, kind, seen.bypass != 0, true);
        if (guard == NULL)
            OUT_OF_MEMORY();
        if (kind == SLOT_KIND(descr))
            /* held, so that its address names it while a guard of that
               kind can be repaired */
            le_piece_pin(descr);
        /* the guard takes the state store_kind saw */
        store_guard_set(guard, tp);
    }
    cc = type_changed(po, tp, guard);
    if (cc == CC_ERROR)
        return false;
    if (runtime_condition_f(po, cc)) {
        r = psyco_generic_call(po,
                               generic_only ? cimpl_generic_store_type_changed
                                            : cimpl_store_type_changed,
                               CfCommonIntZeroOk, v ? "vlv" : "vll", obj,
                               (long)name, v);
        return r != NULL;
    }
    if (hook) {
        PyObject *f;
        int found = hook_lookup(po, tp, (char *)&tp->tp_setattro + !v,
                                v != NULL ? s_setattr : s_delattr, &f);
        if (found < 0)
            return false;
        if (found > 0 && f != NULL && PyFunction_Check(f)) {
            vinfo_t *args[2];
            Py_INCREF(name);
            args[0] =
                vinfo_new(CompileTime_NewSk(sk_new((long)name, SkFlagPyObj)));
            args[1] = v;
            r = call_hook(po, f, obj, args, v ? 2 : 1, PsycoObject_SetAttr,
                          false);
            vinfo_decref(args[0], po);
            if (r == NULL)
                return false;
            vinfo_decref(r, po);
            return true;
        }
        /* object's, which slot_tp_setattro calls as Python code would */
        if (found > 0 && f != NULL && Py_TYPE(f) == &PyWrapperDescr_Type &&
            ((PyWrapperDescrObject *)f)->d_wrapped ==
                (void *)PyObject_GenericSetAttr)
            return heap_setattr(po, obj, tp, name, v, true);
        r = Psyco_META3(po, kind, CfCommonIntZeroOk, v ? "vlv" : "vll", obj,
                        (long)name, v);
        return r != NULL;
    }
    if (PsycoInstance_IsVirtual(obj)) {
        if (v == NULL)
            return instance_delete(po, obj, slot);
        if (!instance_set(po, obj, slot, v))
            return false;
        if (PsycoInstance_IsShared(obj))
            instance_written(po, obj, slot);
        return true;
    }
    if (PsycoInstance_IsCompact(obj))
        return (v != NULL ? compact_store(po, obj, name, slot, v)
                          : compact_delete(po, obj, name, slot)) == 0;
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
    /* a managed dict with no values (members first, 3.13+): CPython's */
    if (tp->tp_dictoffset < 0 && !no_members(tp))
        goto dict_set;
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

DEFINEFN bool
PsycoObject_Reusable(vinfo_t *v)
{
    if (v->source == VirtualTime_New(&psyco_computed_float))
        return is_runtime(v->array->items[iFLOAT_OB_FVAL]->source);
    if (v->source == VirtualTime_New(&psyco_computed_long))
        return is_runtime(v->array->items[iLONG_VALUE]->source);
    return false;
}

DEFINEFN bool
PsycoObject_ComputeOver(PsycoObject *po, vinfo_t *v, vinfo_t *old)
{
    if (old == NULL || !PsycoObject_Reusable(v))
        return compute_vinfo(v, po);
    if (v->source == VirtualTime_New(&psyco_computed_float))
        return PsycoFloat_ComputeOver(po, v, old);
    return PsycoLong_ComputeOver(po, v, old);
}

/*** Virtual instances (psyco_computed_instance) ***/

/* The facts about class tp that a virtual instance of it relies on
   (Psyco_TemplateGuard): its instances are laid out as a plain class's,
   or keep their attributes in the members __slots__ gave them alone
   (class_members), and are freed by its dealloc, as is every class in its
   MRO but object, so
   making one real is the allocation and its attributes, and dropping one
   unmade runs no other C; attribute access is the generic one, which
   compiled loads and stores do, or __getattr__, __getattribute__,
   __setattr__ or __delattr__ defined in Python, which they call; a __del__
   (tp_finalize) runs on the block it is made as when it dies
   (PsycoInstance_Dying, compact.c:final_free), and no C tp_del; its attributes
   live where heap_setattr stores them; and its instances can be made (not
   abstract); and LeJIT is told of its death (death_told). */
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
    /* where members come first, a __weakref__ slot may be left out, and
       their dict has no values in the object (3.13+) */
    const unsigned long optional = 0
#ifdef Py_TPFLAGS_MANAGED_WEAKREF
                                   | Py_TPFLAGS_MANAGED_WEAKREF
#endif
#ifdef Py_TPFLAGS_INLINE_VALUES
                                   | Py_TPFLAGS_INLINE_VALUES
#endif
        ;
    PyTypeObject *p = plain_class;
    PyMemberDef *const *defs;
    Py_ssize_t i;
    bool plain, members;
    if (p == NULL || !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        tp->tp_dealloc != p->tp_dealloc || !death_told(tp))
        return false;
    plain = instance_has_dict(tp) && no_members(tp);
    members = !plain && class_members(tp, &defs) >= 0;
    if ((tp->tp_flags & Py_TPFLAGS_IS_ABSTRACT) || tp->tp_itemsize != 0 ||
        (plain && (tp->tp_basicsize != p->tp_basicsize ||
                   tp->tp_dictoffset != p->tp_dictoffset ||
                   tp->tp_weaklistoffset != p->tp_weaklistoffset ||
                   (tp->tp_flags & layout) != (p->tp_flags & layout))) ||
        (!plain && !members) ||
        (members && !instance_has_dict(tp) &&
         (tp->tp_flags & layout & ~optional) != Py_TPFLAGS_HAVE_GC) ||
        /* members and a dict where a plain class has it */
        (members && instance_has_dict(tp) &&
         ((tp->tp_flags & layout & ~optional) !=
              (p->tp_flags & layout & ~optional) ||
          (tp->tp_dictoffset < 0) != (p->tp_dictoffset < 0))) ||
        tp->tp_alloc != p->tp_alloc || tp->tp_free != p->tp_free ||
        (tp->tp_getattro != PyObject_GenericGetAttr &&
         tp->tp_getattro != psyco_slot_tp_getattr_hook &&
         tp->tp_getattro != psyco_slot_tp_getattro) ||
        (tp->tp_setattro != PyObject_GenericSetAttr &&
         tp->tp_setattro != psyco_slot_tp_setattro) ||
        tp->tp_del != NULL ||
        !(members || tp->tp_dictoffset > 0 || has_managed_values(tp)) ||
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
    int r;
    bool full = class_full(tp);
    LE_LOG_READ(po, full, 0);
    if (full)
        return 0;
    r = Psyco_TemplateGuard(po, tp, t);
    if (r <= 0)
        return r;
    v = vinfo_new(VirtualTime_New(&psyco_computed_instance));
    v->array = array_new(iINST_SLOTS);
    Py_INCREF(tp);
    v->array->items[iOB_TYPE] = vinfo_new(
        CompileTime_NewSk(sk_new((long)tp, SkFlagPyObj | SkFlagFixed)));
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
instance_store_made(PsycoObject *po, vinfo_t *obj, PyTypeObject *tp, int s,
                    vinfo_t *v)
{
    PyMemberDef *const *defs;
    PyObject *name;
    if (s < layout_members(tp, &defs)) {
        /* its member, which holds nothing yet */
        if (!psyco_put_field_offset(po, obj, SLOT_object, defs[s]->offset, v))
            return false;
        consume_reference(po, v);
        return true;
    }
    name = layout_name(tp, s);
    if (has_managed_values(tp) ||
        ((tp->tp_dictoffset > 0 || no_members(tp)) && keys_inline(po, tp)))
        return inline_store(po, obj, tp, v, store_cache(tp, name), true);
    return psyco_generic_call(po, cimpl_instance_dict_set,
                              CfCommonIntZeroOk | CfNoPython, "vlv", obj,
                              (long)name, v) != NULL;
}

/* the store of a value that may be NULL: none then */
static int
cimpl_instance_store_present(PyObject *obj, long s, PyObject *value)
{
    if (value == NULL)
        return 0;
    Py_INCREF(value);
    return le_instance_fill(obj, s, value);
}

/* made real: the allocation type_call made, then the attributes in the
   order they were set; it then
   has the class as its known type, as a promoted one (forgotten after a
   call that may assign __class__) */
static bool
compute_instance(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = instance_type(v);
    int slots[INST_SLOTS_MAX], i, n = instance_order(v, slots);
    vinfo_t *newobj;
    /* a standin's is made real by its __real__, from a block; a shared
       one's is its word's */
    if (instance_home(v) != NULL || instance_word(v) != NULL ||
        le_standin_builtin((PyObject *)tp) != NULL)
        return instance_compact(po, v) &&
               (!PsycoInstance_IsCompact(v) || compact_real(po, v));
    le_piece_pin((PyObject *)tp);
    newobj =
        psyco_generic_call(po, psyco_object_new_checked,
                           CfCommonNewRefPyObject | CfNoPython, "l", (long)tp);
    if (newobj == NULL)
        return false;
    for (i = 0; i < n; i++) {
        vinfo_t *f = INST_SLOT(v, slots[i]);
        bool ok = compute_vinfo(f, po);
        if (ok && is_maybe_null(f->source))
            ok = psyco_generic_call(po, cimpl_instance_store_present,
                                    CfCommonIntZeroOk | CfNoPython, "vlv",
                                    newobj, (long)slots[i], f) != NULL;
        else if (ok)
            ok = instance_store_made(po, newobj, tp, slots[i], f);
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
    return true;
}

DEFINEVAR bool psyco_record_homes = false;

/* made real from a call's record, as a frame read finds it while a free
   runs Python (Python/frames.c:level_values): as compute_instance makes
   it, the attributes stored in the order they were set. One with a home
   is made in it (its face in the home's reservation, so its id is the one
   given out) only while psyco_record_homes says the frame is being handed to
   ceval, which goes on with that object; a home made real before is
   given as it is. Otherwise the frame goes on compiled and fills its home
   itself, so the reader is given a copy, marked finalised where its class
   has a finaliser, so that only the frame's own object runs it. A shared
   one (iINST_WORD) is its
   word's block where it has one, made real; else it is built from the
   innermost frame that holds it, which has every write made into it
   (Python/frames.c:le_shared_elsewhere), and, while the frame is handed
   to ceval, made in a new block its word takes, as a home is, so every
   frame of the call goes on with that object. */
static PyObject *
direct_compute_instance(vinfo_t *v, char *data)
{
    PyTypeObject *tp = instance_type(v);
    int slots[INST_SLOTS_MAX], i, n = instance_order(v, slots);
    vinfo_t *home = instance_home(v), *word = instance_word(v);
    PyObject *obj = NULL;
    if (word != NULL) {
        le_compact_t **w = (le_compact_t **)direct_read_vinfo(word, data);
        if (*w != NULL)
            return le_compact_real(*w);
        if (le_shared_elsewhere(w, v, data, &obj))
            return obj;
        if (psyco_record_homes) {
            unsigned char kinds[INST_ROOM];
            le_layout_t *empty;
            le_compact_t *c;
            memset(kinds, LE_SLOT_UNSET, sizeof kinds);
            empty = le_layout(tp, class_room(tp, 0), 0, kinds);
            c = empty != NULL ? LeBlock_New(empty) : NULL;
            if (c == NULL)
                return NULL;
            obj = le_compact_real(c);
            if (obj == NULL) {
                Le_DECREF((uintptr_t)c | LE_COMPACT_TAG);
                return NULL;
            }
            *w = c; /* the block's maker's count */
        }
    }
    if (home != NULL) {
        le_compact_t *c = (le_compact_t *)direct_read_vinfo(home, data);
        if ((c->head & LE_COMPACT_TAG) && LE_COMPACT_POINTER(c->head) != 0) {
            obj = (PyObject *)LE_COMPACT_POINTER(c->head);
            Py_INCREF(obj);
            return obj;
        }
    }
    if (obj == NULL) {
        if (home != NULL && psyco_record_homes)
            obj =
                le_compact_real((le_compact_t *)direct_read_vinfo(home, data));
        else if ((obj = psyco_object_new_checked(tp)) != NULL &&
                 PSYCO_TYPE_FINALISES(tp) && !psyco_record_homes)
            /* a copy: the frame goes on compiled with its own */
            le_compact_finalised(obj);
    }
    if (obj == NULL)
        return NULL;
    for (i = 0; i < n; i++) {
        vinfo_t *f = INST_SLOT(v, slots[i]);
        PyObject *value = direct_xobj_vinfo(f, data);
        if (value == NULL && is_runtime(f->source) && is_maybe_null(f->source))
            continue; /* not set on this path */
        if (value == NULL || le_instance_fill(obj, slots[i], value) < 0) {
            Py_DECREF(obj);
            return NULL;
        }
    }
    return obj;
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

DEFINEFN
void
PsycoInstance_Released(vinfo_t *v)
{
    int i, j;
    if (!PsycoInstance_IsVirtual(v))
        return;
    for (i = iINST_SLOTS, j = v->array->count - 1; i < j; i++, j--) {
        vinfo_t *a = v->array->items[i];
        v->array->items[i] = v->array->items[j];
        v->array->items[j] = a;
    }
}

DEFINEFN
bool
PsycoInstance_Finalises(vinfo_t *v)
{
    return PsycoInstance_IsVirtual(v) && finaliser_recorded(instance_type(v));
}

DEFINEFN
void
PsycoInstance_Dying(PsycoObject *po, vinfo_t *v)
{
    if (!PsycoInstance_Finalises(v))
        return;
    /* held while it is made, so nothing made lets go of it again */
    v->refcount = 1;
    (void)PsycoCompact_Ready(po, v);
    extra_assert(v->refcount == 1);
    v->refcount = 0;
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
    /* a block left compact keeps the frame unsure, as a replay would be */
    if (!instances_walk(po, &po->vlocals, 0, &made, &kept))
        return false;
    po->pr.instances = kept;
    return true;
}

/*** Compact instances (psyco_compact_instance) ***/

static void
block_word(vinfo_t *block);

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
#define COMPACT_ID offsetof(le_compact_t, id)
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

/* the count word of an object, read as compiled code reads it
   (x64/ipyencoding.h:INC_OB_REFCNT), never cached */
#define OB_refcnt_word                           \
    FMUT(FIELD_BUILD(LE_OFS_PyObject__ob_refcnt, \
                     FIELD_OF(PyObject, ob_refcnt), FIELD_RESERVED_INDEX, 0))

/* Moving back's test: whether run-time v, whose reference the frame
   owns, has no other holder at run time, its count 1. An immortal
   object's count never is. CC_ALWAYS_FALSE where the frame doesn't own
   v; CC_ERROR on an error. */
static condition_code_t
only_holder(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *count;
    condition_code_t cc;
    if (!is_runtime(v->source) || !has_rtref(v->source))
        return CC_ALWAYS_FALSE;
    count = psyco_get_field_offset(po, v, OB_refcnt_word, 0);
    if (count == NULL)
        return CC_ERROR;
    cc = integer_cmp_i(po, count, 1, Py_EQ);
    vinfo_decref(count, po);
    return cc;
}

/* A new block of 'layout', its slots filled from 'fields', borrowed, in
   compiled code: the slots in 'compact_mask' take compact blocks, tagged
   and counted, the other slots of kind LE_SLOT_OBJECT real objects, a
   reference each, the rest raw words or nothing (NULL: 0, for None, True
   and False). A block reused inline holds whatever it held: every word is
   written. NULL with an exception set. */
static bool
compact_fill(PsycoObject *po, vinfo_t *block, le_layout_t *layout,
             long compact_mask, vinfo_array_t *fields);

static vinfo_t *
compact_make(PsycoObject *po, le_layout_t *layout, long compact_mask,
             vinfo_array_t *fields)
{
    vinfo_t *block = psyco_compact_new(po, layout);
    if (runtime_condition_f(po, CC_E)) {
        vinfo_decref(block, po);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return NULL;
    }
    PsycoCompact_Owned(po, block);
    if (!compact_fill(po, block, layout, compact_mask, fields)) {
        vinfo_decref(block, po);
        return NULL;
    }
    return block;
}

/* compact_make's writes of every slot of 'block' */
static bool
compact_fill(PsycoObject *po, vinfo_t *block, le_layout_t *layout,
             long compact_mask, vinfo_array_t *fields)
{
    vinfo_t *w;
    long s;
    bool ok = true;
    for (s = 0; ok && s < layout->nslots; s++) {
        vinfo_t *f = fields->items[s];
        if (f == NULL)
            f = psyco_vi_Zero();
        if ((compact_mask >> s) & 1) {
            w = integer_add_i(po, f, LE_COMPACT_TAG, true);
            ok = w != NULL && PsycoCompact_Link(po, w) &&
                 psyco_put_field_offset(po, block, COMPACT_word,
                                        COMPACT_SLOT(s), w);
            vinfo_xdecref(w, po);
            continue;
        }
        if (LE_SLOT_ANY_OBJECT(layout->kinds[s]) && !psyco_knowntobe(f, 0)) {
            vinfo_incref(f);
            consume_reference(po, f);
            ok = psyco_put_field_offset(po, block, COMPACT_word,
                                        COMPACT_SLOT(s), f);
            vinfo_decref(f, po);
            continue;
        }
        ok = psyco_put_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s),
                                    f);
    }
    return ok;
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

/* whether double w is a NaN, -1 on an error */
static int
float_word_nan(PsycoObject *po, vinfo_t *w)
{
    condition_code_t cc;
    if (is_compiletime(w->source)) {
        long bits = CompileTime_Get(w->source)->value;
        double d;
        memcpy(&d, &bits, sizeof(d));
        return isnan(d);
    }
    cc = psyco_float_cmp(po, Py_NE, w, w);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}

DEFINEFN
vinfo_t *
PsycoCompact_StoredItem(PsycoObject *po, vinfo_t *v, int i)
{
    vinfo_t *f = v->array->items[i], *form = PsycoTuple_StoredForm(f);
    if (form != f)
        vinfo_setitem(po, v, i, form);
    else
        vinfo_decref(form, po);
    return v->array->items[i];
}

/* The format (LE_SLOT_...) value v is stored in, by itself, with the word
   that stores it, a new reference in *pw, for LE_SLOT_INT, _FLOAT and
   _BOOL: an int's word where it fits one (a run-time int's where it has
   one digit), a float's double, read from a run-time float (as the
   float's own slot is), or a virtual bool's word. A constant takes the
   same form: a read boxes it afresh, so it is not the constant object.
   None, True and False are formats of their own, with no word. Any other
   value is LE_SLOT_OBJECT, *pw NULL. -1 on an error. */
static int
slot_kind(PsycoObject *po, vinfo_t *v, vinfo_t **pw)
{
    *pw = NULL;
    /* a word is written for it: which it is is tested first */
    if (!PsycoCompact_LinkResolve(po, v))
        return -1;
    if (v->source == VirtualTime_New(&psyco_computed_long)) {
        *pw = vinfo_getitem(v, iLONG_VALUE);
        if (*pw == NULL)
            return LE_SLOT_OBJECT;
        vinfo_incref(*pw);
        return LE_SLOT_INT;
    }
    if (is_runtime(v->source) && Psyco_KnownType(v) == &PyLong_Type) {
        int r = PsycoLong_MediumValue(po, v, pw);
        if (r <= 0)
            *pw = NULL;
        return r < 0 ? -1 : r == 1 ? LE_SLOT_INT : LE_SLOT_OBJECT;
    }
    if (v->source == VirtualTime_New(&psyco_computed_bool)) {
        vinfo_t *w = vinfo_getitem(v, iLONG_VALUE);
        if (w == NULL)
            return LE_SLOT_OBJECT;
        if (!is_compiletime(w->source)) {
            vinfo_incref(w);
            *pw = w;
            return LE_SLOT_BOOL;
        }
        return CompileTime_Get(w->source)->value ? LE_SLOT_TRUE
                                                 : LE_SLOT_FALSE;
    }
    if (v->source == VirtualTime_New(&psyco_computed_float) ||
        (is_runtime(v->source) && Psyco_KnownType(v) == &PyFloat_Type) ||
        (is_compiletime(v->source) && CompileTime_Get(v->source)->value &&
         PyFloat_CheckExact((PyObject *)CompileTime_Get(v->source)->value))) {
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
            int overflow;
            long x = PyLong_AsLongAndOverflow(o, &overflow);
            if (overflow == 0) {
                *pw = vinfo_new(CompileTime_New(x));
                return LE_SLOT_INT;
            }
        }
    }
    return LE_SLOT_OBJECT;
}

DEFINEFN
bool
PsycoInstance_ReturnFields(PsycoObject *po, vinfo_t *v)
{
    int s;
    for (s = 0; s < instance_nslots(v); s++) {
        vinfo_t *f = INST_SLOT(v, s), *word;
        int kind;
        if (instance_unset(v, s) || !is_compiletime(f->source))
            continue;
        kind = slot_kind(po, f, &word);
        if (kind < 0)
            return false;
        if (word == NULL)
            continue;
        if (kind == LE_SLOT_INT)
            vinfo_setitem(po, v, iINST_SLOTS + s, PsycoLong_FROM_WORD(word));
        else if (kind == LE_SLOT_FLOAT)
            vinfo_setitem(po, v, iINST_SLOTS + s,
                          PsycoFloat_FROM_DOUBLE(word));
        else
            vinfo_decref(word, po);
    }
    return true;
}

/* le_class_format, which a store may change after this compile: a
   replay reads what the compile read (LE_LOG_READ) */
static int
class_format(PsycoObject *po, PyTypeObject *tp, PyObject *keys, int s)
{
    int format = le_class_format(tp, keys, s);
    LE_LOG_READ(po, format, 0);
    return format;
}

/* The word for value v, by itself of format 'kind' with word *pw (from
   slot_kind, consumed, or a compact's tagged block for LE_SLOT_LINK), in a
   slot of the wider format 'to': True or False as a raw bool's word, a
   link's block as an object's word, as it is (in a link or None, its
   block's where it isn't 0), an unset slot's 0 as it is, None in a link
   or None as 0, else v made real, its object the word. false on an
   error. */
static bool
word_widen(PsycoObject *po, vinfo_t *v, int kind, int to, vinfo_t **pw)
{
    if (kind == to || kind == LE_SLOT_UNSET || kind == LE_SLOT_LINK ||
        (kind == LE_SLOT_LINK_OR_NONE && !psyco_knowntobe(*pw, 0)))
        return true;
    if (to == LE_SLOT_LINK_OR_NONE) {
        vinfo_xdecref(*pw, po);
        *pw = psyco_vi_Zero();
        return true;
    }
    if (to == LE_SLOT_BOOL) {
        if (kind != LE_SLOT_BOOL) {
            vinfo_xdecref(*pw, po);
            *pw = vinfo_new(CompileTime_New(kind == LE_SLOT_TRUE));
        }
        return true;
    }
    vinfo_xdecref(*pw, po);
    *pw = NULL;
    if (!compute_vinfo(v, po))
        return false;
    vinfo_incref(v);
    *pw = v;
    return true;
}

/* The values in 'fields' of kind LE_SLOT_OBJECT, each made ready for a
   block (PsycoCompact_Ready) in turn, as a block stores them: a compact's
   block, its bit set in *mask and its kind LE_SLOT_LINK, or the real
   object. Read only once all are ready, because making one real may make
   real one before it. Then each set slot is given the format its class
   has (le_class_format of tp and keys; tp NULL for a tuple, which has
   none), widened to hold it, its value item 'first' + s of 'values'. */
static bool
fields_blocks(PsycoObject *po, vinfo_array_t *fields, unsigned char *kinds,
              long *mask, PyTypeObject *tp, PyObject *keys,
              vinfo_array_t *values, int first)
{
    int s;
    for (s = 0; s < fields->count; s++) {
        vinfo_t *f = fields->items[s];
        if (kinds[s] != LE_SLOT_OBJECT)
            continue;
        if (PsycoInstance_IsCompact(f)) {
            *mask |= 1L << s;
            kinds[s] = LE_SLOT_LINK;
            fields->items[s] = f->array->items[iCOMPACT_BLOCK];
            vinfo_incref(fields->items[s]);
            vinfo_decref(f, po);
        }
        else if (!compute_vinfo(f, po))
            return false;
    }
    if (tp == NULL)
        return true;
    for (s = 0; s < fields->count; s++) {
        int to;
        if (kinds[s] == LE_SLOT_UNSET)
            continue;
        to = le_format_join(class_format(po, tp, keys, s), kinds[s]);
        if (!word_widen(po, values->items[first + s], kinds[s], to,
                        &fields->items[s]))
            return false;
        kinds[s] = (unsigned char)to;
    }
    return true;
}

/* Code compiled for layout *pl, its class's current one then, tests at
   run time whether a widening has deprecated it since: on that branch,
   compiled where it is first taken, *pl is the class's current layout.
   1 on that branch, 0 on the other, -1 on an error. Not tested past the
   last place a replay can stop before a merge point: code there goes on
   making blocks of *pl, which reads move. */
static int
layout_deprecated(PsycoObject *po, le_layout_t **pl)
{
    vinfo_t *vl, *flag;
    condition_code_t cc;
    le_layout_t *to;
    if ((*pl)->formats == NULL || po->pr.no_replay)
        return 0;
    vl = vinfo_new(CompileTime_New((long)*pl));
    flag = psyco_get_field_offset(po, vl, FMUT(DEF_ARRAY(unsigned char, 0)),
                                  offsetof(le_layout_t, deprecated));
    vinfo_decref(vl, po);
    if (flag == NULL)
        return -1;
    cc = integer_cmp_i(po, flag, 0, Py_NE);
    vinfo_decref(flag, po);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_f(po, cc))
        return 0;
    to = le_layout_current(*pl);
    if (to == NULL)
        OUT_OF_MEMORY();
    LE_LOG_READ(po, to, 0);
    *pl = to;
    return 1;
}

/* A maker's layout *pl, of 'kinds', its words 'fields' (fields_blocks):
   where a widening has deprecated it, the class's current one, each
   word widened to it, so that code compiled before a widening makes no
   block of a deprecated layout. false on an error. */
static bool
fields_current(PsycoObject *po, le_layout_t **pl, vinfo_array_t *fields,
               unsigned char *kinds, vinfo_array_t *values, int first)
{
    int s, r = layout_deprecated(po, pl);
    if (r <= 0)
        return r == 0;
    for (s = 0; s < (*pl)->nslots; s++) {
        int to = (*pl)->kinds[s];
        if (to == kinds[s])
            continue;
        if (!word_widen(po, values->items[first + s], kinds[s], to,
                        &fields->items[s]))
            return false;
        kinds[s] = (unsigned char)to;
    }
    return true;
}

/* the block of identity word 'word', which becomes 'built' (and counts
   it) if it is still empty: NULL then, else the word's, uncounted */
static le_compact_t *
cimpl_word_share(le_compact_t **word, le_compact_t *built)
{
    if (*word == NULL) {
        le_compact_count((uintptr_t)built | LE_COMPACT_TAG);
        *word = built;
    }
    return *word == built ? NULL : *word;
}

/* the real object of the block of identity word 'word', a new reference */
static PyObject *
cimpl_word_real(le_compact_t **word)
{
    return le_compact_real(*word);
}

/* v, taken back after a call, has the class 'tp' it had before (a dict
   where 'dict'): assigning __class__ meanwhile hands the frame to ceval */
static void
class_kept(PsycoObject *po, vinfo_t *v, PyTypeObject *tp, bool dict)
{
    if (dict) {
        Psyco_AssertType(po, v, &PyDict_Type);
        return;
    }
    Py_INCREF(tp);
    vinfo_setitem(po, v, iOB_TYPE,
                  vinfo_new(CompileTime_NewSk(sk_new((long)tp, SkFlagPyObj))));
}

/* Shared virtual instance v made real from the block of its word, which
   another frame of the call made. Real, not the block, whose layout would
   be read past the call and so promoted, which starts the instruction,
   and the call in it, again; its class is the one it had. False on an
   error. */
static bool
word_real(PsycoObject *po, vinfo_t *v)
{
    bool dict = PsycoDict_IsShaped(v);
    PyTypeObject *tp = dict ? &PyDict_Type : instance_type(v);
    vinfo_t *w = psyco_generic_call(
        po, cimpl_word_real, CfCommonNewRefPyObject | CfNoPython | CfNoBlock,
        "v", shared_word(v));
    if (w == NULL)
        return false;
    /* v, in place, for every holder of it */
    vinfo_array_shrink(po, v, 0);
    vinfo_move(po, v, w);
    class_kept(po, v, tp, dict);
    return true;
}

static vinfo_t *
block_value(PsycoObject *po, vinfo_t *block, vinfo_t *lender, bool taken);

/* compact instance v marked taken back after a call in this instruction
   (iCOMPACT_TAKEN) */
static void
taken_mark(PsycoObject *po, vinfo_t *v)
{
    vinfo_array_grow(v, iCOMPACT_TAKEN + 1);
    v->array->items[iCOMPACT_TAKEN] = vinfo_new(CompileTime_New(1));
    po->pr.compact_taken = 1;
}

/* Shared virtual instance v, after the call, the block a frame of the
   call made through its word: compact, its layout and class read from
   the block's head, so that a slot access in a later instruction promotes
   the layout, and an instance dropped after the call costs no more than
   its block's count; in this instruction one that needs its layout is
   made real instead (iCOMPACT_TAKEN). Where this frame pushed the word at
   stack depth 'word', v takes the word's count; where it passed v on
   ('word' -1), the frame that pushed it keeps that, and v counts the
   block once more. Real where C code made the block real. Its class is
   the one it had, as word_real's. False on an error. */
static bool
word_compact(PsycoObject *po, vinfo_t *v, int word)
{
    vinfo_t *taken;
    if (word >= 0)
        taken = block_value(
            po, vinfo_new(RunTime_NewStack(word, false, false)), NULL, true);
    else {
        /* a count of its own, which block_value takes as the word's */
        vinfo_t *block =
            psyco_get_field_offset(po, shared_word(v), COMPACT_word, 0);
        if (block == NULL)
            return false;
        PsycoCompact_Count(po, block);
        block->source = remove_rtref(block->source);
        taken = block_value(po, block, NULL, true);
    }
    PyTypeObject *tp = instance_type(v);
    bool dict = PsycoDict_IsShaped(v);
    int i;
    if (taken == NULL)
        return false;
    vinfo_array_shrink(po, v, 0);
    if (!is_virtualtime(taken->source))
        vinfo_move(po, v, taken);
    else {
        /* v, in place, for every holder of it */
        vinfo_array_grow(v, taken->array->count);
        for (i = 0; i < taken->array->count; i++) {
            v->array->items[i] = taken->array->items[i];
            taken->array->items[i] = NULL;
        }
        v->source = taken->source;
        vinfo_decref(taken, po);
        taken_mark(po, v);
    }
    class_kept(po, v, tp, dict);
    return true;
}

/* whether compact instance v was taken back after a call in this
   instruction (iCOMPACT_TAKEN) */
static bool
compact_taken(vinfo_t *v)
{
    return v->array->count > iCOMPACT_TAKEN &&
           v->array->items[iCOMPACT_TAKEN] != NULL;
}

static void
taken_settle(PsycoObject *po, vinfo_array_t *a, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL || v->array == NullArray)
            continue;
        if (PsycoInstance_IsCompact(v) && compact_taken(v))
            vinfo_setitem(po, v, iCOMPACT_TAKEN, NULL);
        else if (depth < NESTED_WEIGHT_END)
            taken_settle(po, v->array, depth + 1);
    }
}

DEFINEFN
void
PsycoInstance_TakenSettle(PsycoObject *po)
{
    if (!po->pr.compact_taken)
        return;
    po->pr.compact_taken = 0;
    taken_settle(po, &po->vlocals, 0);
}

/* Shared virtual instance v (iINST_WORD) made compact as 'block', owned:
   its word takes the block where it is still empty, which it nearly
   always is, as no other frame of the call has needed the object; 1 then,
   for v to become the block. Else v is made real from the block the word
   holds, which another frame made first (a frame read while a free ran
   Python), and 'block' is dropped: 0. -1 on an error. */
static int
word_takes(PsycoObject *po, vinfo_t *v, vinfo_t *block)
{
    vinfo_t *other;
    condition_code_t cc;
    other = psyco_generic_call(po, cimpl_word_share,
                               CfReturnTypePtr | CfNoPython | CfNoBlock, "vv",
                               shared_word(v), block);
    if (other == NULL) {
        vinfo_decref(block, po);
        return -1;
    }
    cc = integer_non_null(po, other);
    if (cc == CC_ERROR) {
        vinfo_decref(other, po);
        vinfo_decref(block, po);
        return -1;
    }
    if (!runtime_condition_f(po, cc)) {
        vinfo_decref(other, po);
        return 1;
    }
    vinfo_decref(other, po);
    vinfo_decref(block, po);
    return word_real(po, v) ? 0 : -1;
}

/* Virtual instance v made compact, with every virtual instance it holds.
   An int, a float, None, True or False is kept in its slot's
   own kind (slot_kind); other virtual values are made real, boxed, for
   now: a virtual value of another kind could be stored as its parts. */
static bool
instance_compact(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = instance_type(v);
    int s, kind, nset = instance_nslots(v), n = nset;
    long mask = 0;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    vinfo_array_t *fields;
    vinfo_t *block, *home = instance_home(v);
    le_layout_t *layout;
    /* one with a home has the home's slots, never fewer than it has fields
       (heap_setattr) */
    if (home != NULL)
        n = instance_room(v);
    else {
        n = class_room(tp, nset);
        LE_LOG_READ(po, n, 0);
    }
    extra_assert(nset <= n);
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
        f = PsycoCompact_StoredItem(po, v, iINST_SLOTS + s);
        kind = slot_kind(po, f, &w);
        if (kind < 0)
            goto fail;
        kinds[s] = (unsigned char)kind;
        if (kinds[s] != LE_SLOT_OBJECT) {
            fields->items[s] = w; /* NULL for None, True and False */
            continue;
        }
        if (!PsycoCompact_Ready(po, f))
            goto fail;
        vinfo_incref(f);
        fields->items[s] = f;
    }
    if (!fields_blocks(po, fields, kinds, &mask, tp, NULL, v->array,
                       iINST_SLOTS))
        goto fail;
    layout = le_layout(
        tp, n, CompileTime_Get(v->array->items[iINST_ORDER]->source)->value,
        kinds);
    if (layout == NULL)
        OUT_OF_MEMORY();
    if (!fields_current(po, &layout, fields, kinds, v->array, iINST_SLOTS))
        goto fail;
    le_piece_pin((PyObject *)tp);
    if (home != NULL) {
        /* written back into its home, which held nothing: its head, kept
           in its high half, then names the layout */
        vinfo_t *vl = vinfo_new(CompileTime_New((long)layout));
        bool ok =
            compact_fill(po, home, layout, mask, fields) &&
            psyco_put_field_offset(po, home, COMPACT_dword, COMPACT_HEAD, vl);
        vinfo_decref(vl, po);
        array_delete(fields, po);
        if (!ok)
            return false;
        block = home;
        v->array->items[iINST_HOME] = NULL;
    }
    else {
        block = compact_make(po, layout, mask, fields);
        array_delete(fields, po);
        if (block == NULL)
            return false;
        if (instance_word(v) != NULL) {
            long written = instance_written_word(v);
            int r = word_takes(po, v, block);
            if (r >= 0)
                holder_drop(po, v, written);
            if (r <= 0)
                return r == 0;
        }
    }
    vinfo_array_shrink(po, v, iOB_TYPE + 1);
    vinfo_setitem(po, v, iCOMPACT_BLOCK, block);
    vinfo_setitem(
        po, v, iCOMPACT_LAYOUT,
        vinfo_new(CompileTime_NewSk(sk_new((long)layout, SkFlagFixed))));
    v->source = VirtualTime_New(&psyco_compact_instance);
    return true;
fail:
    array_delete(fields, po);
    return false;
}

/* Virtual tuple v made compact, a block of the layout of its length and
   item kinds, with every virtual instance, list or tuple it holds; real
   where its length has no layout. Items are kept as an instance's slots
   are (slot_kind), but for a NaN, which is kept as an object: a tuple
   compares its items by identity first, as a dict compares its values. A
   shaped dict (keys not
   NULL) is made compact the same way, its values from v's part 'first' on, in
   a block with room for 'room' keys. */
static bool
values_compact(PsycoObject *po, vinfo_t *v, int first, PyObject *keys,
               long made, int room)
{
    int s, n = v->array->count - first;
    long mask = 0;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    vinfo_array_t *fields;
    vinfo_t *block;
    le_layout_t *layout;
    if (n < 1 || n > LE_LAYOUT_SLOTS_MAX)
        return compute_vinfo(v, po);
    if (room < n)
        room = n;
    fields = array_new(room);
    for (s = n; s < room; s++) kinds[s] = LE_SLOT_UNSET;
    for (s = 0; s < n; s++) {
        vinfo_t *f = PsycoCompact_StoredItem(po, v, first + s), *w;
        int kind = slot_kind(po, f, &w);
        if (kind == LE_SLOT_FLOAT) {
            /* an object where it is a NaN: a tuple compares its items by
               identity first */
            int nan = float_word_nan(po, w);
            if (nan != 0) {
                vinfo_decref(w, po);
                w = NULL;
                kind = nan < 0 ? -1 : LE_SLOT_OBJECT;
            }
        }
        if (kind < 0)
            goto fail;
        kinds[s] = (unsigned char)kind;
        if (kinds[s] != LE_SLOT_OBJECT) {
            fields->items[s] = w; /* NULL for None, True and False */
            continue;
        }
        if (!PsycoCompact_Ready(po, f))
            goto fail;
        vinfo_incref(f);
        fields->items[s] = f;
    }
    if (!fields_blocks(po, fields, kinds, &mask,
                       keys != NULL ? &PyDict_Type : NULL, keys, v->array,
                       first))
        goto fail;
    layout = keys != NULL ? le_layout_dict(keys, (uintptr_t)made, kinds, room)
                          : le_layout(&PyTuple_Type, n, 0, kinds);
    if (layout == NULL)
        OUT_OF_MEMORY();
    if (!fields_current(po, &layout, fields, kinds, v->array, first))
        goto fail;
    block = compact_make(po, layout, mask, fields);
    array_delete(fields, po);
    if (block == NULL)
        return false;
    if (keys != NULL && PsycoDict_IsShared(v)) {
        int r = PsycoInstance_WordTakes(po, v, block);
        if (r <= 0)
            return r == 0;
    }
    PsycoCompact_Become(po, v, block, layout);
    return true;
fail:
    array_delete(fields, po);
    return false;
}

static bool
tuple_compact(PsycoObject *po, vinfo_t *v)
{
    return values_compact(po, v, iTUPLE_OB_ITEM, NULL, 0, 0);
}

/* Virtual function v made compact (compact.h:le_layout_function): its
   globals and qualified name, its defaults, keyword defaults and
   annotations, each made ready for a block, then its closure's cells.
   Real where its closure isn't a virtual tuple of a cell for each of its
   code's free variables, or has more than a layout's slots. */
static bool
function_compact(PsycoObject *po, vinfo_t *v)
{
    const int parts[LE_FUNC_CELLS] = {iFUNC_GLOBALS, iFUNC_QUALNAME,
                                      iFUNC_DEFAULTS, iFUNC_KWDEFAULTS,
                                      iFUNC_ANNOTATIONS};
    vinfo_t *vcode = v->array->items[iFUNC_CODE];
    vinfo_t *closure = v->array->items[iFUNC_CLOSURE];
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    vinfo_array_t *fields;
    vinfo_t *block;
    le_layout_t *layout;
    PyObject *co;
    long mask = 0;
    int s, n, ncells = 0;
    if (!is_compiletime(vcode->source))
        return compute_vinfo(v, po);
    co = (PyObject *)CompileTime_Get(vcode->source)->value;
    if (!psyco_known_NULL(closure))
        ncells = PsycoTuple_IsPlain(closure) ? PsycoTuple_Load(closure) : -1;
    n = LE_FUNC_CELLS + ncells;
    if (ncells != PyCode_GetNumFree((PyCodeObject *)co) ||
        n > LE_LAYOUT_SLOTS_MAX ||
        is_virtualtime(v->array->items[iFUNC_GLOBALS]->source) ||
        is_virtualtime(v->array->items[iFUNC_QUALNAME]->source))
        return compute_vinfo(v, po);
    fields = array_new(n);
    for (s = 0; s < n; s++) {
        vinfo_t *f = s < LE_FUNC_CELLS
                         ? v->array->items[parts[s]]
                         : PsycoTuple_GET_ITEM(closure, s - LE_FUNC_CELLS);
        if (psyco_known_NULL(f)) {
            kinds[s] = LE_SLOT_UNSET;
            fields->items[s] = psyco_vi_Zero();
            continue;
        }
        if (!PsycoCompact_Ready(po, f))
            goto fail;
        kinds[s] = LE_SLOT_OBJECT;
        vinfo_incref(f);
        fields->items[s] = f;
    }
    if (!fields_blocks(po, fields, kinds, &mask, NULL, NULL, v->array, 0))
        goto fail;
    layout = le_layout_function(co, n, kinds);
    if (layout == NULL)
        OUT_OF_MEMORY();
    block = compact_make(po, layout, mask, fields);
    array_delete(fields, po);
    if (block == NULL)
        return false;
    PsycoCompact_Become(po, v, block, layout);
    return true;
fail:
    array_delete(fields, po);
    return false;
}

/* Shaped dict v made compact, as a tuple of its values is, with room for
   as many keys as CPython's table for the keys it was made with takes
   before it grows (USABLE_FRACTION of the size _PyDict_NewPresized gives,
   at least 8 slots), at most a layout's slots: a key added past them
   makes it real. */
static bool
dict_compact(PsycoObject *po, vinfo_t *v)
{
    PyObject *keys;
    long made, size = 8;
    int first = PsycoDict_ShapedParts(v, &keys, &made);
    /* no keys yet: CPython's empty dict, its keys to be given at run time */
    if (PyTuple_GET_SIZE(keys) == 0)
        return PsycoDict_TableNew(po, v);
    while (size < (made * 3 + 1) / 2) size *= 2;
    return values_compact(
        po, v, first, keys, made,
        (int)(2 * size / 3 < LE_LAYOUT_SLOTS_MAX ? 2 * size / 3
                                                 : LE_LAYOUT_SLOTS_MAX));
}

DEFINEFN
bool
PsycoCompact_Settle(PsycoObject *po, vinfo_t *v)
{
    return PsycoTuple_IsPlain(v) ? tuple_compact(po, v) : compute_vinfo(v, po);
}

/* Made real (compact.c:le_compact_real); a known class stays known, as
   the builtin for a standin's (ptypeobject.h), whose real object is the
   builtin's. The
   real object is a new reference; the block's, where the frame owned
   one, goes as the block's word is let go. Making it real lets go of the
   links of every block made real with it, so borrowed blocks are owned
   first. The frame's other values of a standin's class are then checked
   (standin_holders_check). */
static bool
compact_real(PsycoObject *po, vinfo_t *v);

static bool
gens_walk(PsycoObject *po, vinfo_array_t *a, int depth);

static bool
standin_holders_check(PsycoObject *po, vinfo_array_t *a, int depth,
                      vinfo_array_t **seen);

/* compact_real without that check, for walks that check every holder */
static bool
compact_made_real(PsycoObject *po, vinfo_t *v);

static bool
compact_real(PsycoObject *po, vinfo_t *v)
{
    vinfo_array_t *seen = NullArray;
    bool ok = compact_made_real(po, v) &&
              standin_holders_check(po, &po->vlocals, 0, &seen);
    array_release(seen);
    return ok;
}

static bool
compact_made_real(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp = compact_type(v);
    vinfo_t *r;
    /* a standin is made real as its builtin's object, or as its own where
       its __init__ hadn't run (compact.c:standin_real) */
    if (tp != NULL && le_standin_builtin((PyObject *)tp) != NULL)
        tp = NULL;
    if (!PsycoCompact_OwnBorrowed(po, NULL))
        return false;
    /* noted, as it may run a standin's __real__ (its own or a part's),
       whose return walks the frames */
    r = psyco_generic_call(po, le_compact_real_held,
                           CfCommonNewRefPyObject | CfNoPython | CfWalks, "v",
                           v->array->items[iCOMPACT_BLOCK]);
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
    /* a generator's block it reached was made real with it, or the block
       itself held in another place, which nothing tests for at the
       generator's steps; nor is this frame handed off for it as a holder
       (genreal.c:le_compact_real_held) */
    return gens_walk(po, &po->vlocals, 0);
}

static bool
compute_compact(PsycoObject *po, vinfo_t *v)
{
    return compact_real(po, v);
}

static condition_code_t
compact_head_tagged(PsycoObject *po, vinfo_t *obj);

#define CELL_ADDRESS \
    (offsetof(le_compact_t, slots) + LE_CELL_ADDRESS * sizeof(uintptr_t))

/* le_compact_cell's making of a cell for 'block', of layout l, with no
   id, inline: its reservation and its cell taken from their classes'
   lists, or from C where empty, and written as le_compact_id_set writes
   them; the cell, or NULL on an error. Where there is no memory for the
   reservation, le_compact_cell is called, as without this. */
static vinfo_t *
cell_made(PsycoObject *po, vinfo_t *block, le_layout_t *l)
{
    le_layout_t *cl = le_cell_layout();
    vinfo_t *res, *cell, *w;
    bool ok;
    if (cl == NULL)
        return NULL;
    res = psyco_reserve_take(po, l->rcls);
    if (runtime_condition_f(po, CC_E)) {
        vinfo_decref(res, po);
        return psyco_generic_call(po, le_compact_cell,
                                  CfReturnTypePtr | CfNoPython, "v", block);
    }
    cell = psyco_compact_new(po, cl);
    if (runtime_condition_f(po, CC_E)) {
        psyco_generic_call(po, le_reserve_free, CfNoReturnValue, "v", res);
        vinfo_decref(res, po);
        vinfo_decref(cell, po);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        return NULL;
    }
    w = vinfo_new(CompileTime_New((long)l->rcls));
    ok = psyco_put_field_offset(po, res, COMPACT_word, 0, w);
    vinfo_decref(w, po);
    w = ok ? integer_add_i(po, res, (long)l->presize, false) : NULL;
    vinfo_decref(res, po);
    ok = w != NULL &&
         psyco_put_field_offset(po, cell, COMPACT_word,
                                COMPACT_SLOT(LE_CELL_ADDRESS), w) &&
         psyco_put_field_offset(po, cell, COMPACT_word,
                                COMPACT_SLOT(LE_CELL_TARGET), block) &&
         psyco_put_field_offset(po, cell, COMPACT_word,
                                COMPACT_SLOT(LE_CELL_REFS), psyco_vi_Zero()) &&
         psyco_put_field_offset(po, block, COMPACT_word, COMPACT_ID, cell);
    vinfo_xdecref(w, po);
    if (!ok) {
        vinfo_decref(cell, po);
        return NULL;
    }
    return cell;
}

/* the block's id word where it is set and C code hasn't made the block
   real; else a new cell, made inline where its layout is known */
DEFINEFN
int
PsycoInstance_CompactCell(PsycoObject *po, vinfo_t *v, vinfo_t **pcell)
{
    vinfo_t *block = v->array->items[iCOMPACT_BLOCK], *a;
    vinfo_t *vl = v->array->items[iCOMPACT_LAYOUT];
    le_layout_t *l = NULL;
    condition_code_t cc = compact_head_tagged(po, v);
    if (cc == CC_ERROR)
        return -1;
    if (!runtime_condition_f(po, cc)) {
        if (vl != NULL && is_compiletime(vl->source))
            l = (le_layout_t *)CompileTime_Get(vl->source)->value;
        a = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_ID);
        cc = a == NULL ? CC_ERROR : integer_non_null(po, a);
        if (cc == CC_ERROR) {
            vinfo_xdecref(a, po);
            return -1;
        }
        if (runtime_condition_t(po, cc)) {
            *pcell = a;
            return 1;
        }
        vinfo_decref(a, po);
    }
    a = l != NULL && l->rsize != 0
            ? cell_made(po, block, l)
            : psyco_generic_call(po, le_compact_cell,
                                 CfReturnTypePtr | CfNoPython, "v", block);
    if (a == NULL)
        return -1;
    cc = integer_non_null(po, a);
    if (cc == CC_ERROR) {
        vinfo_decref(a, po);
        return -1;
    }
    if (runtime_condition_t(po, cc)) {
        *pcell = a;
        return 1;
    }
    vinfo_decref(a, po);
    return compute_vinfo(v, po) ? 0 : -1;
}

DEFINEFN
vinfo_t *
PsycoCompact_CellAddress(PsycoObject *po, vinfo_t *cell)
{
    return psyco_get_field_offset(po, cell, COMPACT_word, CELL_ADDRESS);
}

DEFINEFN
vinfo_t *
PsycoInstance_CompactAddress(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *cell, *a;
    switch (PsycoInstance_CompactCell(po, v, &cell)) {
        case -1:
            return NULL;
        case 0:
            vinfo_incref(v);
            return v;
    }
    a = PsycoCompact_CellAddress(po, cell);
    vinfo_decref(cell, po);
    return a;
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
    /* a link or None is tested here: each path then knows which it is */
    if (!PsycoCompact_LinkResolve(po, a) || !PsycoCompact_LinkResolve(po, b))
        return CC_ERROR;
    if (read_raw(b) && !read_raw(a)) {
        vinfo_t *t = a;
        a = b;
        b = t;
    }
    /* a constant stored raw is read back raw: compared with the constant,
       by value too, whether the slot was made compact yet or not */
    if (read_raw(a) && is_compiletime(b->source) && !psyco_known_NULL(b)) {
        PyObject *k = (PyObject *)CompileTime_Get(b->source)->value;
        if (a->source == VirtualTime_New(&psyco_computed_long) &&
            Py_TYPE(k) == &PyLong_Type) {
            int overflow;
            long value = PyLong_AsLongAndOverflow(k, &overflow);
            if (overflow) {
                PyErr_Clear();
                return CC_ALWAYS_FALSE;
            }
            return integer_cmp_i(po, a->array->items[iLONG_VALUE], value,
                                 Py_EQ);
        }
        if (a->source == VirtualTime_New(&psyco_computed_float) &&
            Py_TYPE(k) == &PyFloat_Type) {
            double d = PyFloat_AS_DOUBLE(k);
            long bits;
            vinfo_t *vk;
            memcpy(&bits, &d, sizeof(bits));
            vk = vinfo_new(CompileTime_New(bits));
            r = psyco_generic_call(po, cimpl_same_double,
                                   CfPure | CfReturnTypeInt | CfNoPython, "dd",
                                   a->array->items[iFLOAT_OB_FVAL], vk);
            vinfo_decref(vk, po);
            if (r == NULL)
                return CC_ERROR;
            cc = integer_non_null(po, r);
            vinfo_decref(r, po);
            return cc;
        }
    }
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
       compact tuple's tuple, a compact dict's dict: None, or any other
       constant not of that type, is never it */
    if (is_compiletime(b->source)) {
        PyObject *o = (PyObject *)CompileTime_Get(b->source)->value;
        PyTypeObject *tp = compact_type(a);
        if (o == NULL ||
            (tp != NULL ? Py_TYPE(o) != tp
                        : !(Py_TYPE(o)->tp_flags & Py_TPFLAGS_HEAPTYPE) &&
                              Py_TYPE(o) != &PyList_Type &&
                              Py_TYPE(o) != &PyTuple_Type &&
                              Py_TYPE(o) != &PyDict_Type))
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

/* made real from a call's record, as a frame read finds it while the
   frame is in a compiled call (Python/frames.c:record_locals) */
static PyObject *
direct_compute_compact(vinfo_t *v, char *data)
{
    return le_compact_real((le_compact_t *)direct_read_vinfo(
        v->array->items[iCOMPACT_BLOCK], data));
}

/* whether v is one of the n in 'spared' */
static bool
is_spared(vinfo_t *const *spared, int n, vinfo_t *v)
{
    while (n--)
        if (spared[n] == v)
            return true;
    return false;
}

/* every virtual instance in 'a' made compact (instance_compact), but the
   nspared in 'spared', which are looked into; *held is set where a
   compact instance is left in it */
static bool
compact_walk(PsycoObject *po, vinfo_array_t *a, int depth, bool *held,
             vinfo_t *const *spared, int nspared)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (PsycoInstance_IsVirtual(v) && !is_spared(spared, nspared, v) &&
            !instance_compact(po, v))
            return false;
        if (PsycoDict_IsShaped(v) && !is_spared(spared, nspared, v) &&
            !dict_compact(po, v))
            return false;
        if (PsycoInstance_IsCompact(v))
            *held = true;
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END &&
                 !compact_walk(po, v->array, depth + 1, held, spared, nspared))
            return false;
    }
    return true;
}

DEFINEFN
int
PsycoInstance_MakeCompactBut(PsycoObject *po, vinfo_array_t *a,
                             vinfo_t *const *spared, int nspared)
{
    bool held = false;
    /* walked even where no instance is thought live: 'a' may be values
       outside the locals, which PsycoInstance_MakeReal didn't reach */
    if (!compact_walk(po, a, 0, &held, spared, nspared))
        return -1;
    if (held)
        po->pr.instances = 1;
    return held;
}

DEFINEFN
int
PsycoInstance_MakeCompact(PsycoObject *po, vinfo_array_t *a)
{
    return PsycoInstance_MakeCompactBut(po, a, NULL, 0);
}

/* PsycoInstance_Crossing's walk of 'a': what it holds, in *found */
static void
crossing_walk(vinfo_array_t *a, int depth, int *found)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (PsycoInstance_IsVirtual(v) || PsycoDict_IsShaped(v))
            *found |= LE_CROSSING_VIRTUAL;
        if (PsycoInstance_IsCompact(v))
            *found |= LE_CROSSING_COMPACT;
        else if (v->array != NullArray && depth < NESTED_WEIGHT_END)
            crossing_walk(v->array, depth + 1, found);
    }
}

DEFINEFN
int
PsycoInstance_Crossing(PsycoObject *po, vinfo_array_t *a)
{
    int found = 0;
    crossing_walk(a, 0, &found);
    if (found)
        po->pr.instances = 1;
    return found;
}

DEFINEFN
bool
PsycoInstance_Shareable(vinfo_t *v)
{
    return PsycoInstance_IsVirtual(v) && instance_word(v) == NULL &&
           instance_home(v) == NULL &&
           le_standin_builtin((PyObject *)instance_type(v)) == NULL;
}

DEFINEFN
int
PsycoInstance_SharedIndex(vinfo_t *v)
{
    long w;
    if (!PsycoInstance_IsShared(v))
        return -1;
    w = instance_written_word(v);
    return w < 0 ? -1 : (int)(w >> WRITTEN_INDEX);
}

/* the class keys are learnt again, as after a call (PsycoInstance_Take) */
DEFINEFN
int
PsycoInstance_ReturnedItem(int i)
{
    if (i == iOB_TYPE || i == iINST_ORDER)
        return LE_INSTANCE_ITEM_KNOWN;
    return i < iINST_SLOTS ? LE_INSTANCE_ITEM_NONE : LE_INSTANCE_ITEM_FIELD;
}

DEFINEFN
int
PsycoInstance_WordTakes(PsycoObject *po, vinfo_t *v, vinfo_t *block)
{
    long written = instance_written_word(v);
    int r = word_takes(po, v, block);
    if (r >= 0)
        holder_drop(po, v, written);
    return r;
}

DEFINEFN
void
PsycoInstance_Share(vinfo_t *v, vinfo_t *vaddr)
{
    int first;
    v->array->items[shared_parts(v, &first)] = vaddr;
}

DEFINEFN
void
PsycoInstance_Unshare(PsycoObject *po, vinfo_t *v)
{
    int first, word = shared_parts(v, &first);
    vinfo_setitem(po, v, word, NULL);
    vinfo_setitem(po, v, word + 1, NULL);
}

DEFINEFN
long
PsycoInstance_ShareWritten(PsycoObject *po, vinfo_t *v, int index)
{
    long word = instance_written_word(v);
    instance_set_written(po, v, (long)index << WRITTEN_INDEX);
    return word;
}

DEFINEFN
bool
PsycoInstance_WritesCompact(PsycoObject *po, vinfo_t *holder)
{
    int i;
    if (holder == NULL)
        return true;
    for (i = 0; i < holder->array->count; i++) {
        vinfo_t *v = holder->array->items[i];
        if (v != NULL && PsycoInstance_IsShared(v) &&
            instance_written_mask(v) != 0 && !PsycoCompact_Ready(po, v))
            return false;
    }
    return true;
}

DEFINEFN
int
PsycoInstance_Writes(PsycoObject *po, vinfo_t *holder, vinfo_t **out)
{
    vinfo_t *ws = NULL;
    int i, s;
    *out = NULL;
    if (holder == NULL)
        return 0;
    for (i = 0; i < holder->array->count; i++) {
        vinfo_t *v = holder->array->items[i], *fs;
        int mask;
        vinfo_array_t *values;
        if (v == NULL || !PsycoInstance_IsShared(v) ||
            (mask = instance_written_mask(v)) == 0)
            continue;
        /* values that hold virtual instances go compact, as a returned
           value's do (PsycoInstance_ReturnCompact) */
        values = array_new(shared_nfields(v));
        for (s = 0; s < values->count; s++)
            if (mask & (1 << s)) {
                vinfo_incref(shared_field(v, s));
                values->items[s] = shared_field(v, s);
            }
        if (PsycoInstance_MakeCompact(po, values) < 0) {
            array_delete(values, po);
            vinfo_xdecref(ws, po);
            return -1;
        }
        /* still shared and written: a value may have held it */
        if (!PsycoInstance_IsShared(v) || instance_written_mask(v) == 0) {
            array_delete(values, po);
            continue;
        }
        fs = vinfo_new(SOURCE_NOT_IMPORTANT);
        fs->array = values;
        if (ws == NULL) {
            ws = vinfo_new(SOURCE_NOT_IMPORTANT);
            ws->array = array_new(holder->array->count);
        }
        ws->array->items[i] = fs;
    }
    *out = ws;
    return ws != NULL;
}

DEFINEFN
vinfo_t *
PsycoInstance_WordOwned(int word)
{
    vinfo_t *w = vinfo_new(RunTime_NewStack(word, false, false));
    PsycoCompact_Owned(NULL, w);
    return w;
}

DEFINEFN
bool
PsycoInstance_Take(PsycoObject *po, vinfo_t *v, int word, long saved,
                   vinfo_t *written)
{
    int s, mask = 0;
    vinfo_t *w;
    condition_code_t cc;
    if (!PsycoInstance_IsShared(v)) {
        /* made compact through the word before the call (it was held by
           an instance the frame kept), so the frame holds the block: the
           word's count goes */
        if (word >= 0) {
            w = vinfo_new(RunTime_NewStack(word, true, false) |
                          RunTime_MaybeNull);
            block_word(w);
            vinfo_decref(w, po);
        }
        return true;
    }
    w = word >= 0
            ? vinfo_new(RunTime_NewStack(word, false, false))
            : psyco_get_field_offset(po, shared_word(v), COMPACT_word, 0);
    if (w == NULL)
        return false;
    cc = integer_non_null(po, w);
    if (cc == CC_ERROR) {
        vinfo_decref(w, po);
        return false;
    }
    vinfo_decref(w, po);
    if (runtime_condition_f(po, cc)) {
        /* a frame of the call made it compact: v takes the block */
        if (word < 0)
            holder_drop(po, v, saved);
        return word_compact(po, v, word);
    }
    /* the fields the call wrote, as they were when it returned */
    for (s = 0; written != NULL && s < written->array->count; s++) {
        vinfo_t *f = written->array->items[s];
        int first;
        if (f == NULL)
            continue;
        psyco_assert(s < shared_nfields(v) &&
                     (PsycoDict_IsShaped(v) || !instance_unset(v, s)));
        vinfo_incref(f);
        shared_parts(v, &first);
        vinfo_setitem(po, v, first + s, f);
        mask |= 1 << s;
    }
    if (word >= 0)
        PsycoInstance_Unshare(po, v);
    else {
        /* passed on: shared still with the frame that pushed the word */
        instance_set_written(po, v, saved | mask);
        if ((saved | mask) & WRITTEN_MASK)
            holder_keep(po, v);
    }
    /* the callee may have grown or replaced the class keys */
    if (PsycoInstance_IsVirtual(v)) {
        vinfo_setitem(po, v, iINST_KEYS, NULL);
        vinfo_setitem(po, v, iINST_KEYS_AT, NULL);
    }
    return true;
}

DEFINEFN
bool
PsycoInstance_HasCompact(vinfo_t *v)
{
    return has_compact(v, 0, false);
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

/* the condition that obj's head is tagged, as C code made the block real,
   its layout left as known */
static condition_code_t
compact_head_tagged(PsycoObject *po, vinfo_t *obj)
{
    vinfo_t *head = psyco_get_field_offset(
        po, obj->array->items[iCOMPACT_BLOCK], COMPACT_dword, COMPACT_HEAD);
    condition_code_t cc;
    if (head == NULL)
        return CC_ERROR;
    cc = compact_tagged(po, head);
    vinfo_decref(head, po);
    return cc;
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

/* a generator's block 'v' that has been made real made real here too:
   its words moved into the real object (genreal.c), which is stepped from
   then on */
static bool
gen_made_real(PsycoObject *po, vinfo_t *v)
{
    /* its own layout, which only being made real changes, compared in
       place where known */
    condition_code_t cc =
        is_compiletime(v->array->items[iCOMPACT_LAYOUT]->source)
            ? compact_moved(po, v)
            : compact_head_tagged(po, v);
    if (cc == CC_ERROR)
        return false;
    return !runtime_condition_f(po, cc) || compact_made_real(po, v);
}

/* gen_made_real for each generator's block in 'a' */
static bool
gens_walk(PsycoObject *po, vinfo_array_t *a, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL)
            continue;
        if (!PsycoInstance_IsCompact(v)) {
            if (v->array != NullArray && depth < NESTED_WEIGHT_END &&
                !gens_walk(po, v->array, depth + 1))
                return false;
        }
        else if (compact_own_layout(v) && !gen_made_real(po, v))
            return false;
    }
    return true;
}

/* whether 'v' is in 'seen', which it is added to if not */
static bool
seen_before(vinfo_array_t **seen, vinfo_t *v)
{
    int i, n = (*seen)->count;
    for (i = 0; i < n; i++)
        if ((*seen)->items[i] == v)
            return true;
    *seen = array_grow1(*seen, n + 1);
    (*seen)->items[n] = v; /* borrowed: the walk's alone */
    return false;
}

/* After a call that may run Python, each compact instance in 'a' whose
   block the callee, or C code it called, made real is made real here too,
   its class kept: assigning __class__ hands the frame to ceval. Each is
   checked once, however many places hold it ('seen').
   A generator's block only where 'gens': making one real switches the
   frames that hold it to code compiled for that (Python/frames.c, "The
   holder switch"), which checks them. */
static bool
after_call_walk(PsycoObject *po, vinfo_array_t *a, int depth,
                vinfo_array_t **seen, bool gens)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        condition_code_t cc;
        if (v == NULL)
            continue;
        if (!PsycoInstance_IsCompact(v)) {
            if (v->array != NullArray && depth < NESTED_WEIGHT_END &&
                !after_call_walk(po, v->array, depth + 1, seen, gens))
                return false;
            continue;
        }
        if (seen_before(seen, v))
            continue;
        if (compact_own_layout(v)) {
            if (gens && !gen_made_real(po, v))
                return false;
            continue;
        }
        cc = compact_moved(po, v);
        if (cc == CC_ERROR)
            return false;
        if (!runtime_condition_f(po, cc))
            continue;
        cc = compact_reread(po, v);
        if (cc == CC_ERROR)
            return false;
        if (runtime_condition_f(po, cc) && !compact_made_real(po, v))
            return false;
    }
    return true;
}

/* the class of compact instance v as its layout, last checked, says, or
   as known; NULL where neither is known */
static PyTypeObject *
compact_class(vinfo_t *v)
{
    vinfo_t *vl = v->array->items[iCOMPACT_LAYOUT];
    if (is_compiletime(vl->source))
        return ((le_layout_t *)CompileTime_Get(vl->source)->value)->tp;
    return compact_type(v);
}

/* After a block is made real here, each other compact instance of a
   standin's class in 'a' has its head checked, and is made real if its
   block was: a standin's block is made real as the builtin's object, so
   its class doesn't stay. The block made real may be one of them, held
   through a value of its own where a merge point's state didn't share
   them, or hold one. Others keep their class made real and are checked at
   their next slot access (compact_check_head). */
static bool
standin_holders_check(PsycoObject *po, vinfo_array_t *a, int depth,
                      vinfo_array_t **seen)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        PyTypeObject *tp;
        condition_code_t cc;
        if (v == NULL)
            continue;
        if (!PsycoInstance_IsCompact(v)) {
            if (v->array != NullArray && depth < NESTED_WEIGHT_END &&
                !standin_holders_check(po, v->array, depth + 1, seen))
                return false;
            continue;
        }
        tp = compact_class(v);
        if (tp == NULL || le_standin_builtin((PyObject *)tp) == NULL ||
            seen_before(seen, v))
            continue;
        cc = compact_moved(po, v);
        if (cc == CC_ERROR)
            return false;
        if (!runtime_condition_f(po, cc))
            continue;
        cc = compact_reread(po, v);
        if (cc == CC_ERROR)
            return false;
        if (runtime_condition_f(po, cc) && !compact_made_real(po, v))
            return false;
    }
    return true;
}

static bool
after_call(PsycoObject *po, vinfo_array_t *args, bool gens)
{
    vinfo_array_t *seen = NullArray;
    bool ok = after_call_walk(po, &po->vlocals, 0, &seen, gens) &&
              (args == NULL || after_call_walk(po, args, 0, &seen, gens));
    array_release(seen);
    return ok;
}

DEFINEFN
bool
PsycoInstance_AfterCall(PsycoObject *po, vinfo_array_t *args)
{
    return after_call(po, args, po->pr.handing_off != 0);
}

DEFINEFN
bool
PsycoInstance_AfterPause(PsycoObject *po)
{
    return after_call(po, NULL, true);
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
        if (compact_taken(obj)) {
            /* real, its class a guarded hint (word_compact) */
            if (!compute_vinfo(obj, po))
                return -1;
            return 0;
        }
        if (is_megamorphic(vl->source))
            return 0;
        LE_STAT(psyco_stat_layout_promotions++);
        PycException_Promote(po, vl, &psyco_layout_promotion);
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

static int
compact_check_head(PsycoObject *po, vinfo_t *obj, le_layout_t **pl);

/* compact instance obj's block given layout l, in its head */
static bool
layout_put(PsycoObject *po, vinfo_t *obj, le_layout_t *l)
{
    vinfo_t *vl = vinfo_new(CompileTime_New((long)l));
    bool ok = psyco_put_field_offset(po, obj->array->items[iCOMPACT_BLOCK],
                                     COMPACT_dword, COMPACT_HEAD, vl);
    vinfo_decref(vl, po);
    if (ok)
        vinfo_setitem(
            po, obj, iCOMPACT_LAYOUT,
            vinfo_new(CompileTime_NewSk(sk_new((long)l, SkFlagFixed))));
    return ok;
}

/* whether a block of layout a moves to layout b by its head alone: each
   slot of the same format, or unset made maybe unset, whose word is 0
   either way */
static bool
head_moves(le_layout_t *a, le_layout_t *b)
{
    Py_ssize_t s;
    /* a shared dict's entries change format too */
    if (a->shared != NULL)
        return false;
    for (s = 0; s < a->nslots; s++)
        if (a->kinds[s] != b->kinds[s] &&
            !(a->kinds[s] == LE_SLOT_UNSET &&
              b->kinds[s] == LE_SLOT_MAYBE_UNSET))
            return false;
    return true;
}

/* obj, checked to be of layout *pl, 1: where that is deprecated, its block
   is moved to its class's current layout (le_block_move), *pl then; -1 on
   an error */
static int
compact_current(PsycoObject *po, vinfo_t *obj, le_layout_t **pl)
{
    /* a store may deprecate it after this compile: a replay reads what the
       compile read. Only a class's layouts are ever deprecated. */
    le_layout_t *to;
    if ((*pl)->formats == NULL && (*pl)->shared == NULL)
        return 1;
    to = (*pl)->deprecated ? le_layout_current(*pl) : *pl;
    if (to == NULL)
        OUT_OF_MEMORY();
    LE_LOG_READ(po, to, 0);
    if (to == *pl)
        return 1;
    if (head_moves(*pl, to)) {
        *pl = to;
        return layout_put(po, obj, to) ? 1 : -1;
    }
    if (psyco_generic_call(
            po, le_block_move, CfCommonIntZeroOk | CfNoPython | CfWalks, "vl",
            obj->array->items[iCOMPACT_BLOCK], (long)to) == NULL)
        return -1;
    vinfo_setitem(po, obj, iCOMPACT_LAYOUT,
                  vinfo_new(CompileTime_NewSk(sk_new((long)to, SkFlagFixed))));
    *pl = to;
    return 1;
}

DEFINEFN
le_layout_t *
PsycoCompact_KnownLayout(vinfo_t *v)
{
    vinfo_t *vl;
    le_layout_t *l;
    if (v == NULL || !PsycoInstance_IsCompact(v) ||
        v->array->count <= iCOMPACT_LAYOUT)
        return NULL;
    vl = v->array->items[iCOMPACT_LAYOUT];
    if (vl == NULL || !is_compiletime(vl->source))
        return NULL;
    l = (le_layout_t *)CompileTime_Get(vl->source)->value;
    if (l->formats == NULL && l->shared == NULL)
        return NULL;
    l = le_layout_current(l);
    if (l == NULL)
        OUT_OF_MEMORY();
    return l;
}

DEFINEFN
bool
PsycoCompact_Current(PsycoObject *po, vinfo_t *v)
{
    /* the block's head may have changed since it was last checked: the
       move reads it where the code runs, and the next access checks it */
    le_layout_t *l = PsycoCompact_KnownLayout(v);
    vinfo_t *vl = v->array->items[iCOMPACT_LAYOUT];
    if (l == NULL)
        return true;
    LE_LOG_READ(po, l, 0);
    if (l == (le_layout_t *)CompileTime_Get(vl->source)->value)
        return true;
    if (psyco_generic_call(po, le_block_current,
                           CfCommonIntZeroOk | CfNoPython | CfWalks, "v",
                           v->array->items[iCOMPACT_BLOCK]) == NULL)
        return false;
    vinfo_setitem(po, v, iCOMPACT_LAYOUT,
                  vinfo_new(CompileTime_NewSk(sk_new((long)l, SkFlagFixed))));
    return true;
}

/* Before a slot access: whether obj's head is the layout last checked,
   compared, and, where it is not, read again and promoted. 1 (*pl the
   layout, a class's current one: a block of a deprecated one is moved
   first), 0 where C code made the block real, or the layout seen is one
   of too many, and obj is now real, or -1 to promote or on an error. */
static int
compact_check(PsycoObject *po, vinfo_t *obj, le_layout_t **pl)
{
    int r = compact_check_head(po, obj, pl);
    return r == 1 ? compact_current(po, obj, pl) : r;
}

static int
compact_check_head(PsycoObject *po, vinfo_t *obj, le_layout_t **pl)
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
        if (runtime_condition_f(po, cc)) {
            /* C code made it real: its class is still the block's, as
               assigning __class__ hands the frame to ceval */
            if (!compute_vinfo(obj, po))
                return -1;
            return 0;
        }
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
   real object, a new reference, or a compact instance, borrowed from the
   block word 'lender' (PsycoCompact_Lend), which is made real if C code
   made its block real. */
static vinfo_t *
compact_value_of(PsycoObject *po, vinfo_t *w, vinfo_t *lender, bool taken,
                 bool link);

static vinfo_t *
compact_value(PsycoObject *po, vinfo_t *w, vinfo_t *lender)
{
    return compact_value_of(po, w, lender, false, false);
}

/* The value of run-time 'block', a block's address (consumed): the
   compact instance, or its real object where C code made it real; as
   compact_value_of gives it */
static vinfo_t *
block_value(PsycoObject *po, vinfo_t *block, vinfo_t *lender, bool taken);

/* the same where the frame takes the slot's reference from a block it
   frees without letting go of its words (psyco_take_back): a real
   object's or a block's reference becomes the frame's, uncounted again;
   and where the word is a link's (LE_SLOT_LINK), a block, with no test */
static vinfo_t *
compact_value_of(PsycoObject *po, vinfo_t *w, vinfo_t *lender, bool taken,
                 bool link)
{
    vinfo_t *block;
    condition_code_t cc = link ? CC_ALWAYS_TRUE : compact_tagged(po, w);
    if (cc == CC_ERROR)
        return NULL;
    if (!runtime_condition_f(po, cc)) {
        vinfo_incref(w);
        if (taken)
            w->source = add_rtref(w->source);
        else
            own_reference(po, w);
        return w;
    }
    block = integer_add_i(po, w, -LE_COMPACT_TAG, true);
    if (block == NULL)
        return NULL;
    return block_value(po, block, lender, taken);
}

static vinfo_t *
block_value(PsycoObject *po, vinfo_t *block, vinfo_t *lender, bool taken)
{
    vinfo_t *head, *v;
    condition_code_t cc;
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
        if (full == NULL) {
            vinfo_decref(block, po);
            return NULL;
        }
        mask = vinfo_new(CompileTime_New(
            (long)((((uintptr_t)1 << 48) - 1) & ~(uintptr_t)15)));
        v = integer_and(po, full, mask);
        vinfo_decref(mask, po);
        vinfo_decref(full, po);
        if (v == NULL) {
            vinfo_decref(block, po);
            return NULL;
        }
        own_reference(po, v);
        /* the slot's link to the block, which holds the real object, let
           go once the frame holds the object */
        if (taken && psyco_generic_call(po, le_compact_drop,
                                        CfNoReturnValue | CfNoPython, "v",
                                        block) == NULL) {
            vinfo_decref(block, po);
            vinfo_decref(v, po);
            return NULL;
        }
        vinfo_decref(block, po);
        return v;
    }
    /* the head's low half is the layout */
    v = vinfo_new(VirtualTime_New(&psyco_compact_instance));
    v->array = array_new(iCOMPACT_LENDER + 1);
    block_word(block);
    v->array->items[iCOMPACT_BLOCK] = block;
    v->array->items[iCOMPACT_LAYOUT] = head;
    if (taken)
        PsycoCompact_Owned(po, block);
    else
        PsycoCompact_Lend(v, lender);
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
PsycoCompact_LenderOf(vinfo_t *holder)
{
    vinfo_t *lender = holder->array->count > iCOMPACT_LENDER
                          ? holder->array->items[iCOMPACT_LENDER]
                          : NULL;
    return lender != NULL ? lender : holder->array->items[iCOMPACT_BLOCK];
}

DEFINEFN
vinfo_t *
PsycoCompact_Value(PsycoObject *po, vinfo_t *w, vinfo_t *lender)
{
    return compact_value(po, w, lender);
}

DEFINEFN
vinfo_t *
PsycoCompact_OfBlock(PsycoObject *po, vinfo_t *block)
{
    PsycoCompact_Count(po, block);
    return block_value(po, block, NULL, true);
}

DEFINEFN
vinfo_t *
PsycoCompact_Returned(PsycoObject *po, vinfo_t *block)
{
    vinfo_t *v = block_value(po, block, NULL, true);
    if (v != NULL && is_virtualtime(v->source))
        taken_mark(po, v);
    return v;
}

DEFINEFN
vinfo_t *
PsycoCompact_ValueTaken(PsycoObject *po, vinfo_t *w)
{
    return compact_value_of(po, w, NULL, true, false);
}

DEFINEFN
bool
PsycoCompact_ReadyKey(PsycoObject *po, vinfo_t *v)
{
    PyTypeObject *tp;
    /* a str made for a key is made real, never a block first */
    if (PsycoStr_Keepable(v))
        return compute_vinfo(v, po);
    if (!PsycoCompact_Ready(po, v))
        return false;
    if (!PsycoInstance_IsCompact(v))
        return true;
    if ((tp = Psyco_NeedType(po, v)) == NULL)
        return false;
    return tp != &PyUnicode_Type || compute_vinfo(v, po);
}

DEFINEFN
vinfo_t *
PsycoStr_Face(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *face;
    if (!PsycoInstance_IsCompact(v) || Psyco_KnownType(v) != &PyUnicode_Type) {
        vinfo_incref(v);
        return v;
    }
    face = integer_add_i(po, v->array->items[iCOMPACT_BLOCK],
                         (long)offsetof(le_compact_t, slots), false);
    if (face != NULL)
        Psyco_AssertType(po, face, &PyUnicode_Type);
    return face;
}

DEFINEFN
bool
PsycoCompact_BecomeWord(PsycoObject *po, vinfo_t *v, vinfo_t *w,
                        PyTypeObject *tp)
{
    vinfo_t *r = compact_value_of(po, w, NULL, true, false);
    vinfo_array_t *a;
    int i;
    vinfo_decref(w, po);
    if (r == NULL)
        return false;
    vinfo_array_shrink(po, v, 0);
    if (!is_virtualtime(r->source)) {
        vinfo_move(po, v, r);
        Psyco_AssertType(po, v, tp);
        return true;
    }
    a = r->array;
    v->array = array_new(a->count);
    for (i = 0; i < a->count; i++) {
        v->array->items[i] = a->items[i];
        a->items[i] = NULL;
    }
    v->source = r->source;
    vinfo_decref(r, po);
    /* its type known, not read from its layout: a promotion now would run
       the call that made w again; nor is its layout promoted in this
       instruction */
    vinfo_setitem(po, v, iOB_TYPE, vinfo_new(CompileTime_New((long)tp)));
    taken_mark(po, v);
    return true;
}

DEFINEFN
vinfo_t *
PsycoCompact_WordReturned(PsycoObject *po, vinfo_t *w)
{
    vinfo_t *v = compact_value_of(po, w, NULL, true, false);
    if (v != NULL && is_virtualtime(v->source))
        taken_mark(po, v);
    return v;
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
    PsycoCompact_Owned(po, block);
    vinfo_setitem(po, v, iCOMPACT_BLOCK, block);
    vinfo_setitem(
        po, v, iCOMPACT_LAYOUT,
        vinfo_new(CompileTime_NewSk(sk_new((long)layout, SkFlagFixed))));
    v->source = VirtualTime_New(&psyco_compact_instance);
    po->pr.instances = 1;
}

DEFINEFN
bool
PsycoCompact_Ready(PsycoObject *po, vinfo_t *v)
{
    if (!PsycoCompact_LinkResolve(po, v))
        return false;
    if (PsycoInstance_IsVirtual(v))
        return instance_compact(po, v);
    if (PsycoList_IsVirtual(v))
        return PsycoList_Compact(po, v);
    if (PsycoTuple_IsPlain(v))
        return tuple_compact(po, v);
    if (PsycoDict_IsShaped(v))
        return dict_compact(po, v);
    if (PsycoFunction_IsVirtual(v))
        return function_compact(po, v);
    if (PsycoGenexpr_Check(v)) {
        int r = psyco_gen_make_compact(po, v);
        if (r != 0)
            return r > 0;
    }
    if (PsycoStr_Keepable(v))
        return PsycoStr_Keep(po, v);
    return PsycoInstance_IsCompact(v) || compute_vinfo(v, po);
}

DEFINEFN
vinfo_t *
PsycoCompact_New(PsycoObject *po, vinfo_t *block, le_layout_t *layout)
{
    vinfo_t *v = vinfo_new(VirtualTime_New(&psyco_compact_instance));
    v->array = array_new(iCOMPACT_LENDER + 1);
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
        vinfo_t *block = v->array->items[iCOMPACT_BLOCK], *w;
        /* a word in memory that a store may drop: what is borrowed is
           owned first */
        if (!PsycoCompact_OwnBorrowed(po, NULL))
            return NULL;
        w = integer_add_i(po, block, LE_COMPACT_TAG, true);
        if (w != NULL)
            w->source = remove_rtref(w->source);
        return w;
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
    kind = slot_kind(po, v, pw);
    if (kind == LE_SLOT_FLOAT) {
        /* a NaN is kept as an object: it is found by identity in a
           container */
        int nan = float_word_nan(po, *pw);
        if (nan != 0) {
            vinfo_decref(*pw, po);
            *pw = NULL;
            return nan < 0 ? -1 : LE_SLOT_OBJECT;
        }
    }
    else if (kind >= 0 && kind != LE_SLOT_INT) {
        if (*pw != NULL)
            vinfo_decref(*pw, po);
        *pw = NULL;
        return LE_SLOT_OBJECT;
    }
    return kind;
}

DEFINEFN
int
PsycoCompact_DictFormat(PsycoObject *po, vinfo_t *v, vinfo_t **pw)
{
    int kind = slot_kind(po, v, pw);
    if (kind == LE_SLOT_FLOAT) {
        int nan = float_word_nan(po, *pw);
        if (nan != 0) {
            vinfo_decref(*pw, po);
            *pw = NULL;
            return nan < 0 ? -1 : LE_SLOT_OBJECT;
        }
    }
    return kind;
}

DEFINEFN
bool
PsycoCompact_LayoutChanged(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *head = psyco_get_field_offset(po, v->array->items[iCOMPACT_BLOCK],
                                           COMPACT_dword, COMPACT_HEAD);
    if (head == NULL)
        return false;
    vinfo_setitem(po, v, iCOMPACT_LAYOUT, head);
    return true;
}

DEFINEFN
int
PsycoCompact_HeadNow(PsycoObject *po, vinfo_t *v, vinfo_t **phead)
{
    vinfo_t *head = psyco_get_field_offset(po, v->array->items[iCOMPACT_BLOCK],
                                           COMPACT_dword, COMPACT_HEAD);
    condition_code_t cc = head == NULL ? CC_ERROR : compact_tagged(po, head);
    if (cc == CC_ERROR) {
        vinfo_xdecref(head, po);
        return -1;
    }
    if (runtime_condition_f(po, cc)) {
        /* C code made it real */
        vinfo_decref(head, po);
        return compute_vinfo(v, po) ? 0 : -1;
    }
    *phead = head;
    return 1;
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

static vinfo_t *
link_value(PsycoObject *po, vinfo_t *w, vinfo_t *lender, bool taken);

DEFINEFN
vinfo_t *
PsycoCompact_KindValue(PsycoObject *po, vinfo_t *holder, int kind, vinfo_t *w)
{
    vinfo_t *v;
    switch (kind) {
        case LE_SLOT_NONE:
            vinfo_xdecref(w, po);
            return psyco_vi_None();
        case LE_SLOT_TRUE:
            vinfo_xdecref(w, po);
            return psyco_vi_Py_True();
        case LE_SLOT_FALSE:
            vinfo_xdecref(w, po);
            return psyco_vi_Py_False();
        case LE_SLOT_BOOL:
            return PsycoBool_FROM_WORD(w);
        case LE_SLOT_INT:
        case LE_SLOT_FLOAT:
            return PsycoCompact_RawValue(w, kind);
        case LE_SLOT_LINK_OR_NONE:
            v = link_value(po, w, PsycoCompact_LenderOf(holder), false);
            vinfo_decref(w, po);
            return v;
    }
    v = compact_value_of(po, w, PsycoCompact_LenderOf(holder), false,
                         kind == LE_SLOT_LINK);
    vinfo_decref(w, po);
    return v;
}

/*** A link or None (pobject.h:psyco_link_or_none) ***/

DEFINEFN
bool
PsycoCompact_IsLink(vinfo_t *v)
{
    return v->source == VirtualTime_New(&psyco_link_or_none);
}

DEFINEFN
vinfo_t *
psyco_block_word(vinfo_t *v)
{
    return PsycoInstance_IsCompact(v) || PsycoCompact_IsLink(v)
               ? v->array->items[iCOMPACT_BLOCK]
               : NULL;
}

/* The link or None of word w (tagged, or 0 for None) of a slot of format
   LE_SLOT_LINK_OR_NONE: its block word the word untagged, borrowed from
   'lender' as compact_value_of's is, or holding the slot's reference
   where 'taken' */
static vinfo_t *
link_value(PsycoObject *po, vinfo_t *w, vinfo_t *lender, bool taken)
{
    vinfo_t *mask = vinfo_new(CompileTime_New(~(long)LE_COMPACT_TAG));
    vinfo_t *block = integer_and(po, w, mask), *v;
    vinfo_decref(mask, po);
    if (block == NULL)
        return NULL;
    extra_assert(is_runtime(block->source));
    block_word(block);
    block->source =
        (taken ? add_rtref(block->source) : remove_rtref(block->source)) |
        RunTime_MaybeNull;
    v = vinfo_new(VirtualTime_New(&psyco_link_or_none));
    v->array = array_new(iCOMPACT_LENDER + 1);
    v->array->items[iCOMPACT_BLOCK] = block;
    if (!taken && lender != NULL) {
        vinfo_incref(lender);
        v->array->items[iCOMPACT_LENDER] = lender;
    }
    po->pr.instances = 1;
    return v;
}

DEFINEFN
bool
PsycoCompact_LinkResolve(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *block, *lender, *r;
    condition_code_t cc;
    bool owned;
    if (!PsycoCompact_IsLink(v))
        return true;
    block = v->array->items[iCOMPACT_BLOCK];
    cc = integer_non_null(po, block);
    if (cc == CC_ERROR)
        return false;
    owned = has_rtref(block->source);
    if (!runtime_condition_t(po, cc)) {
        /* None: the word is NULL and holds nothing */
        block->source = remove_rtref(block->source);
        vinfo_array_shrink(po, v, 0);
        vinfo_move(po, v, psyco_vi_None());
        return true;
    }
    /* a block: its reference, where the frame owns it, goes with it */
    block->source = remove_rtref(block->source) & ~RunTime_MaybeNull;
    lender = v->array->items[iCOMPACT_LENDER];
    vinfo_incref(block);
    r = block_value(po, block, lender, owned);
    if (r == NULL)
        return false;
    vinfo_array_shrink(po, v, 0);
    if (is_virtualtime(r->source)) {
        v->source = r->source;
        v->array = r->array;
        r->array = NullArray;
        r->source = CompileTime_New(0);
        vinfo_decref(r, po);
    }
    else
        vinfo_move(po, v, r);
    return true;
}

/* made real: None where its word is NULL, else its block's real object
   (compact.c:le_compact_real), a new reference */
static PyObject *
cimpl_link_real(le_compact_t *c)
{
    if (c == NULL) {
        Py_INCREF(Py_None);
        return Py_None;
    }
    return le_compact_real(c);
}

static bool
compute_link(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *r;
    if (!PsycoCompact_OwnBorrowed(po, NULL))
        return false;
    r = psyco_generic_call(po, cimpl_link_real,
                           CfCommonNewRefPyObject | CfNoPython | CfWalks, "v",
                           v->array->items[iCOMPACT_BLOCK]);
    if (r == NULL)
        return false;
    vinfo_array_shrink(po, v, 0);
    vinfo_move(po, v, r);
    return true;
}

/* made real from a call's record (Python/frames.c:record_locals) */
static PyObject *
direct_compute_link(vinfo_t *v, char *data)
{
    return cimpl_link_real((le_compact_t *)direct_read_vinfo(
        v->array->items[iCOMPACT_BLOCK], data));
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
/*** The storage engine in compiled code (pobject.h:psyco_form) ***/

DEFINEFN
psyco_form_t
psyco_form(vinfo_t *v)
{
    if (PsycoInstance_IsCompact(v))
        return PSYCO_COMPACT;
    return is_virtualtime(v->source) ? PSYCO_VIRTUAL : PSYCO_REAL;
}

DEFINEFN
long
le_shape_find(PyObject *keys, PyObject *key)
{
    Py_ssize_t i, n = PyTuple_GET_SIZE(keys);
    if (PyLong_CheckExact(key)) {
        for (i = 0; i < n; i++) {
            PyObject *k = PyTuple_GET_ITEM(keys, i);
            if (k == key || (PyLong_CheckExact(k) &&
                             PyObject_RichCompareBool(k, key, Py_EQ) == 1))
                return (long)i;
        }
        return -1;
    }
    if (!PyUnicode_CheckExact(key))
        return -2;
    for (i = 0; i < n; i++)
        if (PyTuple_GET_ITEM(keys, i) == key)
            return (long)i;
#ifdef PyUnicode_READY
    if (PyUnicode_READY(key) < 0) {
        PyErr_Clear();
        return -2;
    }
#endif
    for (i = 0; i < n; i++)
        if (PyUnicode_CheckExact(PyTuple_GET_ITEM(keys, i)) &&
            le_unicode_eq(PyTuple_GET_ITEM(keys, i), key))
            return (long)i;
    return -1;
}

DEFINEFN
vinfo_t *
psyco_slot_of(PsycoObject *po, vinfo_t *holder, le_layout_t *l, vinfo_t *key)
{
    PyObject *keys = NULL, *k = NULL;
    Py_ssize_t n = INST_SLOTS_MAX;
    long made, s;
    if (is_compiletime(key->source))
        k = (PyObject *)CompileTime_Get(key->source)->value;
    if (l != NULL)
        keys = l->keys, n = l->nslots;
    else if (PsycoDict_IsShaped(holder))
        PsycoDict_ShapedParts(holder, &keys, &made);
    if (keys == NULL) {
        /* an instance's attribute, its name a constant. The class keys
           grow as instances gain names: a replay compiles for the slot
           the compile found. */
        extra_assert(k != NULL && PyUnicode_CheckExact(k));
        s = layout_find(l != NULL ? l->tp : instance_type(holder), k);
        LE_LOG_READ(po, s, 0);
    }
    else if (k != NULL)
        s = le_shape_find(keys, k);
    else
        return psyco_generic_call(po, le_shape_find,
                                  CfReturnTypeLong | CfNoPython, "lv",
                                  (long)keys, key);
    return vinfo_new(CompileTime_New(s >= 0 && s < n ? s : -1));
}

/* What object slot s of compact instance 'holder' holds, its word w
   (consumed): a real object found there is made compact in its place where
   compiled code alone holds it (le_slot_take_back), so a structure compiled
   code walks becomes blocks as it is walked */
static vinfo_t *
slot_taken_back(PsycoObject *po, vinfo_t *holder, vinfo_t *block, int s,
                vinfo_t *w)
{
    vinfo_t *v;
    bool tagged = true;
    condition_code_t cc = compact_tagged(po, w);
    if (cc == CC_ERROR) {
        vinfo_decref(w, po);
        return NULL;
    }
    if (!runtime_condition_f(po, cc)) {
        vinfo_t *read = w;
        w = psyco_slot_take_back(po, block, COMPACT_SLOT(s), read);
        vinfo_decref(read, po);
        tagged = false;
    }
    v = compact_value_of(po, w, PsycoCompact_LenderOf(holder), false, tagged);
    vinfo_decref(w, po);
    return v;
}

DEFINEFN
vinfo_t *
PsycoBlock_GetSlot(PsycoObject *po, vinfo_t *holder, le_layout_t *l, int s)
{
    vinfo_t *block = holder->array->items[iCOMPACT_BLOCK], *w = NULL;
    int kind = l->kinds[s];
#if ALL_CHECKS
    if (kind != LE_SLOT_UNSET && !verify_slot(po, block, s, "slot read"))
        return NULL;
#endif
    switch (kind) {
        case LE_SLOT_UNSET:
            return COMPACT_UNSET;
        case LE_SLOT_NONE:
        case LE_SLOT_TRUE:
        case LE_SLOT_FALSE:
            break;
        case LE_SLOT_FLOAT:
            w = psyco_double_in(po, block, COMPACT_SLOT(s));
            break;
        default:
            w = psyco_get_field_offset(po, block, COMPACT_word,
                                       COMPACT_SLOT(s));
            if (w == NULL)
                return NULL;
    }
    if (kind == LE_SLOT_MAYBE_UNSET) {
        condition_code_t cc = integer_non_null(po, w);
        if (cc == CC_ERROR) {
            vinfo_decref(w, po);
            return NULL;
        }
        if (runtime_condition_f(po, INVERT_CC(cc))) {
            vinfo_decref(w, po);
            return COMPACT_UNSET;
        }
        kind = LE_SLOT_OBJECT;
    }
    if (kind == LE_SLOT_OBJECT && (l->tp->tp_flags & Py_TPFLAGS_HEAPTYPE))
        return slot_taken_back(po, holder, block, s, w);
    return PsycoCompact_KindValue(po, holder, kind, w);
}

/* a field of a compact list's block, a word */
static vinfo_t *
clist_field(PsycoObject *po, vinfo_t *holder, long offset)
{
    return psyco_get_field_offset(po, holder->array->items[iCOMPACT_BLOCK],
                                  CLIST_word, offset);
}

DEFINEFN
vinfo_t *
PsycoBlock_Size(PsycoObject *po, vinfo_t *holder, le_layout_t *l)
{
    vinfo_t *size;
    if (l->keys != NULL)
        return vinfo_new(CompileTime_New(PyTuple_GET_SIZE(l->keys)));
    if (l->storage->slots)
        return vinfo_new(CompileTime_New(l->nslots));
    size = clist_field(po, holder, CLIST_SIZE);
    if (size != NULL)
        assert_nonneg(size);
    return size;
}

/* the one kind of every slot of layout l, or -1 where they differ */
static int
slots_kind(le_layout_t *l)
{
    /* a dict's: its keys' slots */
    Py_ssize_t s, n = l->keys != NULL ? PyTuple_GET_SIZE(l->keys) : l->nslots;
    for (s = 1; s < n; s++)
        if (l->kinds[s] != l->kinds[0])
            return -1;
    return n > 0 ? l->kinds[0] : -1;
}

DEFINEFN
vinfo_t *
PsycoBlock_GetItem(PsycoObject *po, vinfo_t *holder, le_layout_t *l,
                   vinfo_t *i)
{
    vinfo_t *block = holder->array->items[iCOMPACT_BLOCK], *w, *items;
    int kind, repeated;
    if (l->storage->slots) {
        /* a tuple: its fixed part; a dict's values, i one of its
           entries */
        if (is_compiletime(i->source))
            return PsycoBlock_GetSlot(po, holder, l,
                                      (int)CompileTime_Get(i->source)->value);
        kind = slots_kind(l);
        switch (kind) {
            case LE_SLOT_NONE:
            case LE_SLOT_TRUE:
            case LE_SLOT_FALSE:
                return PsycoCompact_KindValue(po, holder, kind, NULL);
            case LE_SLOT_OBJECT:
            case LE_SLOT_LINK:
            case LE_SLOT_LINK_OR_NONE:
            case LE_SLOT_INT:
            case LE_SLOT_BOOL:
                w = psyco_get_field_array(
                    po, block,
                    FMUT(DEF_ARRAY(long, offsetof(le_compact_t, slots))), i);
                return w == NULL ? NULL
                                 : PsycoCompact_KindValue(po, holder, kind, w);
        }
        /* items of several kinds: each boxed as C code would; a
           generator's block made real walks the frames (Python/frames.c,
           "The holder switch") */
        return psyco_generic_call(
            po, le_compact_item, CfCommonNewRefPyObject | CfNoPython | CfWalks,
            "vv", block, i);
    }
    /* a list: its variable part */
    kind = LE_LIST_KIND(l);
    repeated = LE_LIST_REPEATED(kind);
    switch (repeated) {
        case LE_SLOT_NONE:
        case LE_SLOT_TRUE:
        case LE_SLOT_FALSE:
            return PsycoCompact_KindValue(po, holder, repeated, NULL);
    }
#if ALL_CHECKS
    /* checked builds: the item checked as compiled code reads it
       (compact.h:le_verify_item) */
    if (psyco_generic_call(po, le_verify_item, CfNoReturnValue | CfNoPython,
                           "vvl", block, i, (long)"list item read") == NULL)
        return NULL;
#endif
    if (repeated >= 0) {
        kind = repeated;
        w = clist_field(po, holder, CLIST_ITEMS);
    }
    else {
        items = clist_field(po, holder, CLIST_ITEMS);
        if (items == NULL)
            return NULL;
        w = psyco_get_field_array(po, items, CLIST_word, i);
        vinfo_decref(items, po);
    }
    if (w == NULL)
        return NULL;
    /* an empty list's, compiled where the bounds are tested at run time,
       is never read */
    return PsycoCompact_KindValue(
        po, holder, kind == LE_LIST_EMPTY ? LE_LIST_OBJECT : kind, w);
}

DEFINEFN
vinfo_t *
psyco_item(PsycoObject *po, vinfo_t *holder, vinfo_t *i, const char *range)
{
    le_layout_t *l;
    condition_code_t cc;
    vinfo_t *size;
    int r = compact_check(po, holder, &l);
    if (r <= 0)
        return r < 0 ? NULL : PSYCO_ITEM_REAL;
    size = PsycoBlock_Size(po, holder, l);
    if (size == NULL)
        return NULL;
    cc = integer_cmp(po, i, size, Py_GE | COMPARE_UNSIGNED);
    vinfo_decref(size, po);
    if (cc == CC_ERROR)
        return NULL;
    if (runtime_condition_f(po, cc)) {
        PycException_SetString(po, PyExc_IndexError, range);
        return NULL;
    }
    assert_nonneg(i);
    return PsycoBlock_GetItem(po, holder, l, i);
}

/* obj.name = v into slot s of compact instance obj, in place
   (PsycoBlock_SetSlot). Where the block has no slot s or C code made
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
    vinfo_t *r;
    le_layout_t *l;
    int known = compact_check(po, obj, &l);
    if (known < 0)
        return -1;
    if (known == 0 || s >= l->nslots) {
        /* made real: v is made too; the value it replaces may be let go
           of last */
        if ((known != 0 && !compute_vinfo(obj, po)) || !compute_vinfo(v, po))
            return -1;
        r = psyco_generic_call(po, cimpl_instance_dict_set, CfCommonIntZeroOk,
                               "vlv", obj, (long)name, v);
        return r == NULL ? -1 : 0;
    }
    return PsycoBlock_SetSlot(po, obj, l, s, v) ? 0 : -1;
}

/* whether slot s of compact instance obj, of layout l, is set: one maybe
   unset tested where the code runs. 1 or 0, or -1 on an error. */
static int
slot_set(PsycoObject *po, vinfo_t *obj, le_layout_t *l, int s)
{
    vinfo_t *w;
    condition_code_t cc;
    if (l->kinds[s] != LE_SLOT_MAYBE_UNSET)
        return LE_SLOT_SET(l, s);
    w = psyco_get_field_offset(po, obj->array->items[iCOMPACT_BLOCK],
                               COMPACT_word, COMPACT_SLOT(s));
    if (w == NULL)
        return -1;
    cc = integer_non_null(po, w);
    vinfo_decref(w, po);
    if (cc == CC_ERROR)
        return -1;
    return !runtime_condition_f(po, INVERT_CC(cc));
}

/* del obj.name of compact instance obj, whose slot s it is, in place: the
   slot unset and its value dropped. Where C code made it real, or the
   slot isn't set now, CPython's deletion. 0, or -1 on an error. */
static int
compact_delete(PsycoObject *po, vinfo_t *obj, PyObject *name, int s)
{
    vinfo_t *block, *old = NULL, *w, *r;
    le_layout_t *l, *next;
    bool ok;
    int set, known = compact_check(po, obj, &l);
    if (known < 0)
        return -1;
    set = known != 0 && s < l->nslots ? slot_set(po, obj, l, s) : 0;
    if (set < 0)
        return -1;
    if (!set) {
        if (known != 0 && !compute_vinfo(obj, po))
            return -1;
        r = psyco_generic_call(po, cimpl_instance_dict_set, CfCommonIntZeroOk,
                               "vll", obj, (long)name, 0L);
        return r == NULL ? -1 : 0;
    }
    next = le_layout_unset(l, s);
    if (next == NULL)
        OUT_OF_MEMORY();
    block = obj->array->items[iCOMPACT_BLOCK];
    if (LE_SLOT_HOLDS(l->kinds[s])) {
        /* the old word's block may be freed, and what it alone held */
        if (!PsycoCompact_OwnBorrowed(po, NULL))
            return -1;
        old = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s));
        if (old == NULL)
            return -1;
    }
    w = psyco_vi_Zero();
    ok = psyco_put_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s), w);
    vinfo_decref(w, po);
    ok = ok && layout_put(po, obj, next);
    if (old != NULL) {
        if (ok)
            psyco_word_xdecref_rt(po, old);
        vinfo_decref(old, po);
    }
    return ok ? 0 : -1;
}

/* whether a slot after s in the order of block 'holder', of layout l, is
   set: 1 or 0, the maybe-unset ones tested where the code runs; -1 on an
   error */
static int
set_after(PsycoObject *po, vinfo_t *holder, le_layout_t *l, int s)
{
    vinfo_t *block = holder->array->items[iCOMPACT_BLOCK];
    vinfo_t *any = psyco_vi_Zero(), *w, *both;
    int slots[INST_SLOTS_MAX], i = layout_order(l, slots);
    condition_code_t cc;
    while (slots[--i] != s) {
        if (l->kinds[slots[i]] != LE_SLOT_MAYBE_UNSET) {
            vinfo_decref(any, po);
            return 1;
        }
        w = psyco_get_field_offset(po, block, COMPACT_word,
                                   COMPACT_SLOT(slots[i]));
        both = w == NULL ? NULL : integer_or(po, any, w);
        vinfo_xdecref(w, po);
        vinfo_decref(any, po);
        if (both == NULL)
            return -1;
        any = both;
    }
    cc = integer_non_null(po, any);
    vinfo_decref(any, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc);
}

/* Before a store into maybe-unset slot s of 'holder', of layout *pl: where
   s is unset the name is new to the block, which a dict adds after those
   it has, so where a slot after s in the order is set the block takes the
   layout with s last (le_layout_last), *pl then. false on an error. */
static bool
maybe_unset_store(PsycoObject *po, vinfo_t *holder, le_layout_t **pl, int s)
{
    le_layout_t *last = le_layout_last(*pl, s);
    int set, after;
    if (last == NULL)
        OUT_OF_MEMORY();
    LE_LOG_READ(po, last, 0);
    if (last == *pl)
        return true;
    set = slot_set(po, holder, *pl, s);
    after = set == 0 ? set_after(po, holder, *pl, s) : 0;
    if (set < 0 || after < 0)
        return false;
    if (set || !after)
        return true;
    *pl = last;
    return layout_put(po, holder, last);
}

DEFINEFN
bool
PsycoBlock_SetSlot(PsycoObject *po, vinfo_t *holder, le_layout_t *l, int s,
                   vinfo_t *v)
{
    vinfo_t *block = holder->array->items[iCOMPACT_BLOCK];
    vinfo_t *word = NULL, *old = NULL;
    bool compact, ok;
    int kind = l->kinds[s], vkind, to, moved;
    le_layout_t *next = NULL;
    if (!PsycoCompact_LinkResolve(po, v))
        return false;
    compact = PsycoInstance_IsCompact(v);
    if (compact) {
        vkind = LE_SLOT_LINK;
        word = integer_add_i(po, v->array->items[iCOMPACT_BLOCK],
                             LE_COMPACT_TAG, true);
        if (word == NULL)
            return false;
    }
    else {
        vkind = slot_kind(po, v, &word);
        if (vkind < 0)
            return false;
        if (vkind == LE_SLOT_OBJECT) {
            if (!compute_vinfo(v, po))
                return false;
            vinfo_incref(v);
            word = v;
        }
    }
    /* the slot's own format where it holds v; else, as a store widens the
       class (compact.h:le_layout_t), the class's widened to hold v */
    to = le_format_join(kind, vkind);
    if (to != kind) {
        to = le_format_join(
            le_format_join(class_format(po, l->tp, l->keys, s), kind), vkind);
        /* the layout is known here, so the new one is a constant */
        next = le_layout_store(l, s, to);
        if (next == NULL)
            OUT_OF_MEMORY();
        moved = layout_deprecated(po, &next);
        if (moved < 0) {
            vinfo_xdecref(word, po);
            return false;
        }
        if (moved) {
            /* widened since this was compiled: the block moved to its
               class's current layout first where it is behind, and the
               store made in the current formats */
            le_layout_t *now = le_layout_current(l);
            if (now == NULL)
                OUT_OF_MEMORY();
            LE_LOG_READ(po, now, 0);
            if (now != l) {
                if (psyco_generic_call(
                        po, le_block_move,
                        CfCommonIntZeroOk | CfNoPython | CfWalks, "vl", block,
                        (long)now) == NULL) {
                    vinfo_xdecref(word, po);
                    return false;
                }
                l = now;
                kind = l->kinds[s];
                vinfo_setitem(po, holder, iCOMPACT_LAYOUT,
                              vinfo_new(CompileTime_NewSk(
                                  sk_new((long)l, SkFlagFixed))));
            }
            to = le_format_join(
                le_format_join(class_format(po, l->tp, l->keys, s), kind),
                vkind);
            next = to != kind ? le_layout_store(l, s, to) : NULL;
            if (to != kind && next == NULL)
                OUT_OF_MEMORY();
        }
    }
    if (!word_widen(po, v, vkind, to, &word)) {
        vinfo_xdecref(word, po);
        return false;
    }
    if (to == LE_SLOT_MAYBE_UNSET && to == kind &&
        !maybe_unset_store(po, holder, &l, s)) {
        vinfo_xdecref(word, po);
        return false;
    }
    if (LE_SLOT_HOLDS(to) &&
        !(to == LE_SLOT_LINK_OR_NONE && vkind == LE_SLOT_NONE))
        /* the slot's reference: the frame's own where this is v's last
           use (None in a link or None holds none) */
        consume_reference(po, v);
    if (LE_SLOT_HOLDS(kind)) {
        /* the old word's block may be freed, and what it alone held */
        if (!PsycoCompact_OwnBorrowed(po, NULL)) {
            vinfo_xdecref(word, po);
            return false;
        }
        old = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s));
        if (old == NULL) {
            vinfo_xdecref(word, po);
            return false;
        }
    }
    ok = word == NULL || psyco_put_field_offset(po, block, COMPACT_word,
                                                COMPACT_SLOT(s), word);
    vinfo_xdecref(word, po);
    if (ok && to != kind)
        ok = layout_put(po, holder, next);
    if (old != NULL) {
        if (ok)
            psyco_word_xdecref_rt(po, old);
        vinfo_decref(old, po);
    }
    return ok;
}

/* Before the check of a compact list, what a store of v into it writes:
   v's raw word, of *pkind, or its object word (LE_LIST_OBJECT), as making
   it compact or real may run code; NULL on an error. */
static vinfo_t *
item_prepare(PsycoObject *po, vinfo_t *v, int *pkind)
{
    vinfo_t *w;
    *pkind = PsycoCompact_RawKind(po, v, &w);
    if (*pkind < 0)
        return NULL;
    return *pkind == LE_LIST_OBJECT ? PsycoCompact_Word(po, v) : w;
}

/* After the check of list 'holder', of layout *pl: the word to store for
   v, of 'kind', from item_prepare (consumed): the list widened first where
   its items are of another kind, *pl then the wider layout, and v boxed
   where they are objects, which runs no code. NULL on an error. */
static vinfo_t *
item_word(PsycoObject *po, vinfo_t *holder, le_layout_t **pl, vinfo_t *v,
          int kind, vinfo_t *word)
{
    int now = LE_LIST_KIND(*pl), repeated = LE_LIST_REPEATED(now);
    int to = now == kind || now == LE_LIST_EMPTY          ? kind
             : repeated == kind && kind != LE_LIST_OBJECT ? kind
                                                          : LE_LIST_OBJECT;
    if (to != now) {
        le_layout_t *wider = le_list_layouts[to];
        if (psyco_generic_call(
                po, le_list_widen,
                CfCommonIntZeroOk | CfNoPython | CfWalks | CfNoBlock, "vl",
                holder->array->items[iCOMPACT_BLOCK], (long)wider) == NULL) {
            vinfo_decref(word, po);
            return NULL;
        }
        vinfo_setitem(
            po, holder, iCOMPACT_LAYOUT,
            vinfo_new(CompileTime_NewSk(sk_new((long)wider, SkFlagFixed))));
        *pl = wider;
    }
    if (to == LE_LIST_OBJECT && kind != LE_LIST_OBJECT) {
        vinfo_decref(word, po);
        word = PsycoCompact_Word(po, v);
    }
    return word;
}

/* item i of list 'holder', of layout l, in its bounds = v, its word and
   kind from item_prepare (consumed) */
static bool
item_store(PsycoObject *po, vinfo_t *holder, le_layout_t *l, vinfo_t *i,
           vinfo_t *v, int kind, vinfo_t *word)
{
    vinfo_t *items, *old = NULL;
    bool objects, ok;
    word = item_word(po, holder, &l, v, kind, word);
    if (word == NULL)
        return false;
    objects = LE_LIST_KIND(l) == LE_LIST_OBJECT;
    /* the old item may be freed, with what it alone held */
    if (objects && !PsycoCompact_OwnBorrowed(po, NULL)) {
        vinfo_decref(word, po);
        return false;
    }
    items = clist_field(po, holder, CLIST_ITEMS);
    if (items != NULL && objects)
        old = psyco_get_field_array(po, items, CLIST_word, i);
    ok = items != NULL && (old != NULL || !objects) &&
         psyco_put_field_array(po, items, CLIST_word, i, word);
    vinfo_xdecref(items, po);
    if (ok && objects) {
        /* the item's reference, then the old one's let go */
        consume_reference(po, v);
        psyco_word_xdecref_rt(po, old);
    }
    vinfo_xdecref(old, po);
#if ALL_CHECKS
    ok = ok &&
         psyco_generic_call(po, le_verify_item, CfNoReturnValue | CfNoPython,
                            "vvl", holder->array->items[iCOMPACT_BLOCK], i,
                            (long)"list item store") != NULL;
#endif
    vinfo_decref(word, po);
    return ok;
}

/* v appended to list 'holder', of layout l, its word and kind from
   item_prepare (consumed), after a resize as CPython's where it has no
   room */
static bool
item_append(PsycoObject *po, vinfo_t *holder, le_layout_t *l, vinfo_t *v,
            int kind, vinfo_t *word)
{
    vinfo_t *block = holder->array->items[iCOMPACT_BLOCK];
    vinfo_t *size, *allocated, *items, *more;
    condition_code_t cc;
    bool ok;
    word = item_word(po, holder, &l, v, kind, word);
    if (word == NULL)
        return false;
    size = clist_field(po, holder, CLIST_SIZE);
    if (size == NULL) {
        vinfo_decref(word, po);
        return false;
    }
    allocated = clist_field(po, holder, CLIST_ALLOCATED);
    if (allocated == NULL) {
        vinfo_decref(size, po);
        vinfo_decref(word, po);
        return false;
    }
    cc = integer_cmp(po, size, allocated, Py_GE);
    vinfo_decref(allocated, po);
    more = cc == CC_ERROR ? NULL : integer_add_i(po, size, 1, false);
    if (more == NULL) {
        vinfo_decref(size, po);
        vinfo_decref(word, po);
        return false;
    }
    if (runtime_condition_f(po, cc) &&
        psyco_generic_call(po, le_list_resize,
                           CfCommonIntZeroOk | CfNoPython | CfNoBlock, "vv",
                           block, more) == NULL) {
        vinfo_decref(more, po);
        vinfo_decref(size, po);
        vinfo_decref(word, po);
        return false;
    }
    items = clist_field(po, holder, CLIST_ITEMS);
    ok = items != NULL &&
         psyco_put_field_array(po, items, CLIST_word, size, word) &&
         psyco_put_field_offset(po, block, CLIST_word, CLIST_SIZE, more);
    if (ok && LE_LIST_KIND(l) == LE_LIST_OBJECT)
        consume_reference(po, v);
    vinfo_xdecref(items, po);
    vinfo_decref(more, po);
    vinfo_decref(size, po);
    vinfo_decref(word, po);
    return ok;
}

static vinfo_t *
block_set_item(PsycoObject *po, vinfo_t *holder, vinfo_t *i, vinfo_t *v,
               const char *range)
{
    le_layout_t *l;
    condition_code_t cc;
    vinfo_t *size;
    int kind, r;
    /* making v compact or real may run code: before the check */
    vinfo_t *word = item_prepare(po, v, &kind);
    if (word == NULL)
        return NULL;
    /* v made real makes what it holds real, the holder among them */
    if (!PsycoInstance_IsCompact(holder)) {
        vinfo_decref(word, po);
        return PSYCO_ITEM_REAL;
    }
    r = compact_check(po, holder, &l);
    if (r <= 0) {
        vinfo_decref(word, po);
        return r < 0 ? NULL : PSYCO_ITEM_REAL;
    }
    if (i == NULL)
        return item_append(po, holder, l, v, kind, word) ? VINFO_OK : NULL;
    size = PsycoBlock_Size(po, holder, l);
    cc = size == NULL ? CC_ERROR
                      : integer_cmp(po, i, size, Py_GE | COMPARE_UNSIGNED);
    vinfo_xdecref(size, po);
    if (cc == CC_ERROR) {
        vinfo_decref(word, po);
        return NULL;
    }
    if (runtime_condition_f(po, cc)) {
        vinfo_decref(word, po);
        PycException_SetString(po, PyExc_IndexError, range);
        return NULL;
    }
    assert_nonneg(i);
    return item_store(po, holder, l, i, v, kind, word) ? VINFO_OK : NULL;
}

/* a constant tuple stored in its form (PsycoTuple_StoredForm) */
DEFINEFN
vinfo_t *
PsycoBlock_SetItem(PsycoObject *po, vinfo_t *holder, vinfo_t *i, vinfo_t *v,
                   const char *range)
{
    vinfo_t *form = PsycoTuple_StoredForm(v);
    vinfo_t *r = block_set_item(po, holder, i, form, range);
    vinfo_decref(form, po);
    return r;
}

#define COMPACT_META offsetof(le_compact_t, meta)

/* Moving back (psyco_take_back). The size of tuple v where the compiler
   knows it and has its items, else -1. */
static int
tuple_known_size(vinfo_t *v)
{
    vinfo_t *size = vinfo_getitem(v, iFIX_SIZE);
    int i, n;
    if (size == NULL || !is_compiletime(size->source))
        return -1;
    n = (int)CompileTime_Get(size->source)->value;
    if (n <= 0 || v->array->count < iTUPLE_OB_ITEM + n)
        return -1;
    for (i = 0; i < n; i++)
        if (PsycoTuple_GET_ITEM(v, i) == NULL)
            return -1;
    return n;
}

/* a tuple's item, as a word, at the offset given */
#define TUPLE_item_word FMUT(DEF_ARRAY(long, offsetof(PyTupleObject, ob_item)))

/* real tuple t of n items, which the frame alone holds: each item's
   reference taken from it, its slot emptied, and the tuple freed, so
   that it frees only itself; a virtual tuple of the items */
static vinfo_t *
real_tuple_back(PsycoObject *po, vinfo_t *t, int n)
{
    vinfo_t *zero = psyco_vi_Zero();
    int i;
    for (i = 0; i < n; i++) {
        vinfo_t *w = PsycoTuple_GET_ITEM(t, i);
        /* an item known as a constant, or owned already, keeps the
           tuple's reference, which tuple_dealloc drops */
        if (!is_runtime(w->source) || has_rtref(w->source))
            continue;
        if (!psyco_put_field_offset(po, t, TUPLE_item_word,
                                    i * (long)sizeof(PyObject *), zero)) {
            vinfo_decref(zero, po);
            return NULL;
        }
        w->source = add_rtref(w->source);
    }
    vinfo_decref(zero, po);
    psyco_decref_rt(po, t);
    t->source = remove_rtref(t->source);
    return PsycoTuple_New(n, &PsycoTuple_GET_ITEM(t, 0));
}

/* slot s, set, of compact v of layout l, which the frame alone holds,
   with the reference the block held: the frame's now */
static vinfo_t *
slot_taken(PsycoObject *po, vinfo_t *v, le_layout_t *l, int s)
{
    vinfo_t *block = v->array->items[iCOMPACT_BLOCK], *w, *item;
    int kind = l->kinds[s];
    switch (kind) {
        case LE_SLOT_NONE:
        case LE_SLOT_TRUE:
        case LE_SLOT_FALSE:
            return PsycoCompact_KindValue(po, v, kind, NULL);
        case LE_SLOT_FLOAT:
            w = psyco_double_in(po, block, COMPACT_SLOT(s));
            return w == NULL ? NULL : PsycoCompact_RawValue(w, kind);
        case LE_SLOT_INT:
        case LE_SLOT_BOOL:
            w = psyco_get_field_offset(po, block, COMPACT_word,
                                       COMPACT_SLOT(s));
            return w == NULL ? NULL : PsycoCompact_KindValue(po, v, kind, w);
    }
    w = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_SLOT(s));
    if (w == NULL)
        return NULL;
    item = kind == LE_SLOT_LINK_OR_NONE
               ? link_value(po, w, NULL, true)
               : compact_value_of(po, w, NULL, true, kind == LE_SLOT_LINK);
    vinfo_decref(w, po);
    return item;
}

/* compact tuple v of layout l, which the frame alone holds: each item
   with the reference the block held, and the block freed without letting
   go of them; a virtual tuple of the items */
static vinfo_t *
compact_tuple_back(PsycoObject *po, vinfo_t *v, le_layout_t *l)
{
    vinfo_t *block = v->array->items[iCOMPACT_BLOCK], *t;
    int s, n = (int)l->nslots;
    t = PsycoTuple_New(n, NULL);
    for (s = 0; s < n; s++) {
        vinfo_t *item = slot_taken(po, v, l, s);
        if (item == NULL) {
            vinfo_decref(t, po);
            return NULL;
        }
        PsycoTuple_SET_ITEM(t, s, item);
    }
    /* the block's words are the frame's now: it goes back to the heap as
       it is, and v, which nothing else holds, is dropped with no count */
    if (psyco_generic_call(po, le_compact_release,
                           CfNoReturnValue | CfNoPython | CfNoBlock, "v",
                           block) == NULL) {
        vinfo_decref(t, po);
        return NULL;
    }
    block->source = remove_rtref(block->source);
    return t;
}

/* compact instance v of layout l, which the frame alone holds, made
   virtual in place: each set slot a field with the reference the block
   held, and the block kept as its home (iINST_HOME), its head an empty
   layout of as many slots and each word 0, as an unset slot's is, so
   that it holds nothing while v is virtual */
static psyco_template_t taken_back = {PsycoInstance_TemplateOk};

static bool
instance_back(PsycoObject *po, vinfo_t *v, le_layout_t *l)
{
    PyTypeObject *tp = l->tp;
    int s, n = (int)l->nslots, nfields = n;
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    vinfo_array_t *fields = array_new(n);
    vinfo_t *block, *vl;
    le_layout_t *empty;
    bool ok;
    /* a block borrowed from one of v's slots is lent by the slot, whose
       reference becomes a field's */
    if (!PsycoCompact_OwnBorrowed(po, NULL))
        goto fail;
    block = v->array->items[iCOMPACT_BLOCK];
    for (s = 0; s < n; s++) {
        kinds[s] = LE_SLOT_UNSET;
        fields->items[s] =
            LE_SLOT_SET(l, s) ? slot_taken(po, v, l, s) : psyco_vi_Zero();
        if (fields->items[s] == NULL)
            goto fail;
    }
    empty = le_layout(tp, n, 0, kinds);
    if (empty == NULL)
        OUT_OF_MEMORY();
    vl = psyco_vi_Zero();
    for (s = 0, ok = true; ok && s < n; s++)
        if (LE_SLOT_SET(l, s))
            ok = psyco_put_field_offset(po, block, COMPACT_word,
                                        COMPACT_SLOT(s), vl);
    vinfo_decref(vl, po);
    vl = vinfo_new(CompileTime_New((long)empty));
    ok = ok &&
         psyco_put_field_offset(po, block, COMPACT_dword, COMPACT_HEAD, vl);
    vinfo_decref(vl, po);
    if (!ok)
        goto fail;
    v->array->items[iCOMPACT_BLOCK] = NULL;
    /* fields up to the last slot set, as a virtual instance has, so that
       none is for a name the class hasn't got; a store grows them */
    while (nfields > 0 && !LE_SLOT_SET(l, nfields - 1)) nfields--;
    vinfo_array_shrink(po, v, 0);
    vinfo_array_grow(v, iINST_SLOTS + nfields);
    Py_INCREF(tp);
    v->array->items[iOB_TYPE] = vinfo_new(
        CompileTime_NewSk(sk_new((long)tp, SkFlagPyObj | SkFlagFixed)));
    v->array->items[iINST_ORDER] =
        vinfo_new(CompileTime_NewSk(sk_new((long)l->order, SkFlagFixed)));
    v->array->items[iINST_HOME] = block;
    v->array->items[iINST_ROOM] =
        vinfo_new(CompileTime_NewSk(sk_new(n, SkFlagFixed)));
    for (s = 0; s < nfields; s++) {
        INST_SLOT(v, s) = fields->items[s];
        fields->items[s] = NULL;
    }
    array_delete(fields, po);
    v->source = VirtualTime_New(&psyco_computed_instance);
    po->pr.instances = 1;
    return true;
fail:
    array_delete(fields, po);
    return false;
}

/* whether the block 'block' has no compact weakrefs: no cell, or an
   empty list in it; 1, 0, or -1 on an error */
static int
no_weakrefs(PsycoObject *po, vinfo_t *block)
{
    vinfo_t *cell, *refs;
    condition_code_t cc;
    cell = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_ID);
    if (cell == NULL)
        return -1;
    cc = integer_non_null(po, cell);
    if (cc == CC_ERROR) {
        vinfo_decref(cell, po);
        return -1;
    }
    if (!runtime_condition_f(po, cc)) {
        vinfo_decref(cell, po);
        return 1;
    }
    refs = psyco_get_field_offset(po, cell, COMPACT_word,
                                  COMPACT_SLOT(LE_CELL_REFS));
    vinfo_decref(cell, po);
    if (refs == NULL)
        return -1;
    cc = integer_non_null(po, refs);
    vinfo_decref(refs, po);
    if (cc == CC_ERROR)
        return -1;
    return runtime_condition_f(po, cc) ? 0 : 1;
}

DEFINEFN
vinfo_t *
psyco_take_back(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *block, *meta;
    PyTypeObject *tp;
    le_layout_t *l;
    condition_code_t cc;
    bool instance;
    int s, n;
    if (is_runtime(v->source)) {
        /* a real tuple of known items, dying here */
        if (v->refcount != 1 || Psyco_KnownType(v) != &PyTuple_Type ||
            (n = tuple_known_size(v)) < 0)
            goto unchanged;
        cc = only_holder(po, v);
        if (cc == CC_ERROR)
            return NULL;
        if (!runtime_condition_t(po, cc))
            goto unchanged;
        return real_tuple_back(po, v, n);
    }
    if (!PsycoInstance_IsCompact(v))
        goto unchanged;
    /* a compact tuple dying here, or an instance, kept in its block */
    tp = Psyco_KnownType(v);
    instance = tp != NULL && (tp->tp_flags & Py_TPFLAGS_HEAPTYPE);
    if (!instance && (tp != &PyTuple_Type || v->refcount != 1))
        goto unchanged;
    block = v->array->items[iCOMPACT_BLOCK];
    if (!is_runtime(block->source) || !has_rtref(block->source) ||
        is_megamorphic(block->source))
        goto unchanged;
    s = compact_check(po, v, &l);
    if (s < 0)
        return NULL;
    /* nor one with a maybe-unset slot, whose word slot_taken can't give
       as a field that may be NULL */
    if (s == 0 || !l->storage->slots || l->ops != NULL || l->keys != NULL ||
        l->tp != tp ||
        memchr(l->kinds, LE_SLOT_MAYBE_UNSET, (size_t)l->nslots) != NULL)
        goto unchanged;
    for (s = 0; !instance && s < l->nslots; s++)
        if (l->kinds[s] == LE_SLOT_UNSET)
            goto unchanged;
    meta = psyco_get_field_offset(po, block, COMPACT_word, COMPACT_META);
    if (meta == NULL)
        return NULL;
    cc = integer_cmp_i(po, meta, 1, Py_EQ);
    vinfo_decref(meta, po);
    if (cc == CC_ERROR)
        return NULL;
    if (!runtime_condition_t(po, cc)) {
        /* held elsewhere: not tested again on this path */
        if (instance)
            block->source |= RunTime_Megamorphic;
        goto unchanged;
    }
    if (!instance)
        return compact_tuple_back(po, v, l);
    /* nor one with weakrefs, which find it through its cell (compact.h:
       LE_CELL_REFS) */
    switch (no_weakrefs(po, block)) {
        case -1:
            return NULL;
        case 0:
            block->source |= RunTime_Megamorphic;
            goto unchanged;
    }
    /* its free is compiled for its class's finaliser as recorded: the
       class's guard holds while it has that one */
    switch (Psyco_TemplateGuard(po, tp, &taken_back)) {
        case -1:
            return NULL;
        case 0:
            goto unchanged;
    }
    if (!instance_back(po, v, l))
        return NULL;

unchanged:
    vinfo_incref(v);
    return v;
}

/*** Real to compact ***/

/* the slots of the class's layout real instance o of tp has (borrowed),
   in the order it set them, into slots and values: how many, or -1 where
   one has none, or its dict is held by more than o */
static int
taken_attributes(PyObject *o, PyTypeObject *tp, int *slots, PyObject **values)
{
    PyObject **dictptr = NULL, *name, *value;
    PyMemberDef *const *defs;
    Py_ssize_t pos = 0;
    int n = 0, m, nmembers = layout_members(tp, &defs);
    for (m = 0; m < nmembers; m++) {
        value = *(PyObject **)((char *)o + defs[m]->offset);
        if (value != NULL) {
            slots[n] = m;
            values[n++] = value;
        }
    }
    if (!instance_has_dict(tp))
        return n;
#if LE_MANAGED_VALUES
    PyObject **vals = has_managed_values(tp) ? instance_values(o) : NULL;
    if (vals != NULL) {
        int k, size;
        uint8_t *order;
#if LE_HAS_INLINE_VALUES
        uint8_t *head = (uint8_t *)vals - LE_VALUES_ARRAY;
        PyObject *dict = *(PyObject **)((char *)o + LE_MANAGED_DICT_OFFSET);
        if (dict != NULL && Py_REFCNT(dict) != 1)
            return -1;
        size = head[LE_VALUES_SIZE];
        order = (uint8_t *)(vals + head[LE_VALUES_CAPACITY]);
#else
        size = ((uint8_t *)vals)[-2];
        order = (uint8_t *)vals - 3;
#endif
        for (k = 0; k < size; k++) {
#if LE_HAS_INLINE_VALUES
            int ix = order[k];
#else
            int ix = order[-k];
#endif
            if (vals[ix] == NULL)
                continue;
            if (ix + nmembers >= LE_LAYOUT_SLOTS_MAX)
                return -1;
            slots[n] = ix + nmembers;
            values[n++] = vals[ix];
        }
        return n;
    }
#endif
#ifdef Py_TPFLAGS_MANAGED_DICT
    if (tp->tp_flags & Py_TPFLAGS_MANAGED_DICT)
        dictptr = (PyObject **)((char *)o + LE_MANAGED_DICT_OFFSET);
    else
#endif
        if (tp->tp_dictoffset > 0)
        dictptr = (PyObject **)((char *)o + tp->tp_dictoffset);
    if (dictptr == NULL || *dictptr == NULL)
        return 0;
    if (!PyDict_CheckExact(*dictptr) || Py_REFCNT(*dictptr) != 1)
        return -1;
    while (PyDict_Next(*dictptr, &pos, &name, &value)) {
        if (n == LE_LAYOUT_SLOTS_MAX || !PyUnicode_CheckExact(name) ||
            (slots[n] = layout_find(tp, name)) < 0 ||
            slots[n] >= LE_LAYOUT_SLOTS_MAX)
            return -1;
        values[n++] = value;
    }
    return n;
}

/* the format a real value is stored in by itself: an int raw only where
   CPython caches it, so that boxing its word again gives the same object,
   and so never a float, which CPython doesn't cache */
static int
real_kind(PyObject *v)
{
    if (v == Py_None)
        return LE_SLOT_NONE;
    if (v == Py_True)
        return LE_SLOT_TRUE;
    if (v == Py_False)
        return LE_SLOT_FALSE;
    if (PyLong_CheckExact(v)) {
        int overflow;
        long x = PyLong_AsLongAndOverflow(v, &overflow);
        if (overflow == 0 && x >= -5 && x <= 256) {
            PyObject *box = PyLong_FromLong(x);
            Py_XDECREF(box);
            if (box == v)
                return LE_SLOT_INT;
        }
        PyErr_Clear();
    }
    return LE_SLOT_OBJECT;
}

/* real value v's word in a slot of format 'kind', which holds it: a new
   reference for an object */
static uintptr_t
real_word(int kind, PyObject *v)
{
    switch (kind) {
        case LE_SLOT_OBJECT:
        case LE_SLOT_MAYBE_UNSET:
            Py_INCREF(v);
            return (uintptr_t)v;
        case LE_SLOT_INT:
            return (uintptr_t)PyLong_AsLong(v);
        case LE_SLOT_BOOL:
            return v == Py_True;
    }
    return 0;
}

/* Real instance o made compact: a block of its class's formats, its
   attributes copied in, and o freed, its memory kept as the block's
   reservation (blockmem.h:le_keep_arm), so that its id stays; NULL, o
   unchanged, where compiled code can't take it: held by more than one
   reference (its holder's), weakly referenced, of a class that isn't a
   plain one or is full, an attribute with no slot (where LeJIT keeps the
   class's names, one it hasn't seen), a dict held by more than o, or no
   memory. No Python runs. */
static le_compact_t *
instance_take(PyObject *o)
{
    PyTypeObject *tp = Py_TYPE(o);
    int slots[LE_LAYOUT_SLOTS_MAX], n, i;
    PyObject *values[LE_LAYOUT_SLOTS_MAX];
    unsigned char kinds[LE_LAYOUT_SLOTS_MAX];
    uintptr_t order = 0;
    bool ascending = true;
    int top = 0;
    le_layout_t *layout;
    le_compact_t *c;
    /* one with a finaliser stays real: it may have run already */
    if (Py_REFCNT(o) != 1 || !PsycoInstance_TemplateOk(tp) ||
        PSYCO_TYPE_FINALISES(tp) || class_full(tp) ||
        (tp->tp_weaklistoffset != 0 &&
         *(PyObject **)((char *)o + tp->tp_weaklistoffset) != NULL))
        return NULL;
    n = taken_attributes(o, tp, slots, values);
    if (n < 0)
        return NULL;
    memset(kinds, LE_SLOT_UNSET, sizeof(kinds));
    for (i = 0; i < n; i++) {
        int s = slots[i];
        if (kinds[s] != LE_SLOT_UNSET)
            return NULL;
        kinds[s] = (unsigned char)le_format_join(le_class_format(tp, NULL, s),
                                                 real_kind(values[i]));
        order |= (uintptr_t)s << (4 * i);
        ascending &= i == 0 || s > slots[i - 1];
        if (s >= top)
            top = s + 1;
    }
    layout = le_layout(tp, class_room(tp, top), ascending ? 0 : order, kinds);
    if (layout == NULL) {
        PyErr_Clear();
        return NULL;
    }
    if (layout->rsize == 0 || (c = LeBlock_New(layout)) == NULL) {
        PyErr_Clear();
        return NULL;
    }
    le_class_hold(tp);
    for (i = 0; i < n; i++)
        c->slots[slots[i]] = real_word(kinds[slots[i]], values[i]);
    /* its dealloc lets go of what the block now holds a reference of its
       own to; its memory stays, the block's id, where its free comes now
       (not where CPython puts the dealloc off to a shallower one) */
    le_keep_arm((char *)o - layout->presize);
    Py_DECREF(o);
    if (le_keep_disarm()) {
        /* its own memory, given back to the allocator */
        *(void **)((char *)o - layout->presize) = NULL;
        if (le_compact_id_set(c, (uintptr_t)o) < 0)
            le_reserve_free((char *)o - layout->presize);
    }
    return c;
}

DEFINEFN uintptr_t
le_slot_take_back(char *block, long offset)
{
    uintptr_t *slot = (uintptr_t *)(block + offset);
    le_compact_t *c;
    if (!(*slot & LE_COMPACT_TAG) &&
        (c = instance_take((PyObject *)*slot)) != NULL)
        *slot = (uintptr_t)c | LE_COMPACT_TAG;
    return *slot;
}

/* When to take back (psyco_take_back): at a load or store of attribute
   'name' of compact instance obj, where name is one of its class's slots
   and the frame owns obj's block. Taken back where the count shows the
   frame alone holds it; the rest of the frame then works on it virtual.
   False on an error. */
static bool
take_back_at(PsycoObject *po, vinfo_t *obj, PyObject *name)
{
    PyTypeObject *tp = Psyco_KnownType(obj);
    vinfo_t *block = obj->array->items[iCOMPACT_BLOCK], *x;
    int s;
    if (tp == NULL || !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        !is_runtime(block->source) || !has_rtref(block->source) ||
        is_megamorphic(block->source))
        return true;
    s = layout_find(tp, name);
    LE_LOG_READ(po, s, 0);
    if (s < 0)
        return true;
    x = psyco_take_back(po, obj);
    if (x == NULL)
        return false;
    vinfo_decref(x, po);
    return true;
}

/* le_instance_fill into obj's dict: kept apart, so that the common store
   into managed values saves no registers */
static int __attribute__((noinline))
instance_fill_dict(PyObject *obj, Py_ssize_t s, PyObject *value)
{
    int r =
        cimpl_instance_dict_set(obj, layout_name(Py_TYPE(obj), (int)s), value);
    Py_DECREF(value);
    return r;
}

DEFINEFN bool
le_instance_in_members(PyTypeObject *tp)
{
    return members_alone(tp);
}

DEFINEFN int
le_instance_members(PyTypeObject *tp)
{
    PyMemberDef *const *defs;
    return layout_members(tp, &defs);
}

DEFINEFN bool
le_instance_fills_dict(PyTypeObject *tp)
{
    if (!instance_has_dict(tp))
        return false;
#if LE_MANAGED_VALUES
    return !has_managed_values(tp);
#else
    (void)tp;
    return true;
#endif
}

/* le_instance_fill of slot s past the m members, which come first */
static inline int
instance_fill_rest(PyObject *obj, Py_ssize_t s, Py_ssize_t m, PyObject *value)
{
#if LE_MANAGED_VALUES
    if (has_managed_values(Py_TYPE(obj))) {
        PyObject **values = instance_values(obj);
        if (values != NULL) {
            values[s - m] = value;
            values_add_order(values, s - m);
            return 0;
        }
    }
#else
    (void)m;
#endif
    return instance_fill_dict(obj, s, value);
}

/* le_instance_fill where the class has members: apart, so that a plain
   class's fill stays small */
static int __attribute__((noinline, cold))
member_fill(PyObject *obj, Py_ssize_t s, PyObject *value)
{
    PyMemberDef *const *defs;
    int m = class_members(Py_TYPE(obj), &defs);
    if (m < 0)
        m = 0;
    if (s >= m)
        return instance_fill_rest(obj, s, m, value);
    *(PyObject **)((char *)obj + defs[s]->offset) = value;
    return 0;
}

DEFINEFN int
le_instance_fill(PyObject *obj, Py_ssize_t s, PyObject *value)
{
    if (!no_members(Py_TYPE(obj)))
        return member_fill(obj, s, value);
    return instance_fill_rest(obj, s, 0, value);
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
    if (!po->pr.instances)
        return true;
    return loop_head_walk(po, &po->vlocals, path, 0, 0);
}

DEFINEFN
bool
PsycoCompact_SettleAtHead(PsycoObject *po, vinfo_t *v)
{
    return PsycoCompact_Settle(po, v);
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

/* whether the witness has a tag, given it again, with this table and the
   members table emptied first, where every type's tag was taken */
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
    for (i = 0; i < MEMBERS_ENTRIES; i++) members_table[i].tp = NULL;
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
    kind = load_kind(tp, name, false);
    skind = store_kind(tp, name, false);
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
    if (KIND_TAG(kind) != 0 ||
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
    found = call_getter(po, obj, v);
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
        bool ok = heap_setattr(po, o, tp, name, v, false);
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
   finishes the comparison, default included. Where none answered, tps[0]
   and tps[1] are the types of v and w the slots were read from. */
static vinfo_t *
try_rich_compare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op,
                 PyTypeObject *tps[2])
{
    bool swap;
    PyTypeObject *vtp;
    PyTypeObject *wtp;
    richcmpfunc fv;
    richcmpfunc fw;
    vinfo_t *res;

    /* an operand of many types at this site is compared by CPython's call */
    switch (Psyco_NeedTypeMega(po, v, &vtp)) {
        case 1:
            break;
        case 0:
            goto changed;
        default:
            return NULL;
    }
    switch (Psyco_NeedTypeMega(po, w, &wtp)) {
        case 1:
            break;
        case 0:
            goto changed;
        default:
            return NULL;
    }
    tps[0] = vtp;
    tps[1] = wtp;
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

changed: /* a heap type's slot is not what was compiled, or may not be, or
            an operand is megamorphic */
    return psyco_generic_call(po, PyObject_RichCompare, CfCommonNewRefPyObject,
                              "vvl", v, w, (long)op);
}

DEFINEFN vinfo_t *
PsycoObject_RichCompareRest(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    return psyco_generic_call(po, cimpl_richcompare_rest,
                              CfCommonNewRefPyObject, "vvlll", v, w, (long)op,
                              1L, 0L);
}

/* object.c:do_richcompare. The slots have run; their default must not run
   them again. */
DEFINEFN vinfo_t *
PsycoObject_RichCompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op)
{
    condition_code_t cc;
    PyTypeObject *tps[2];
    vinfo_t *res = try_rich_compare(po, v, w, op, tps);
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
            PycException_SetTypeFormat(po, PyExc_TypeError,
                                       LE_MSG_COMPARE_NOT_SUPPORTED,
                                       opstrings[op], tps[0], tps[1]);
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
    /* a str block is hashed in place, its hash cached in its face */
    if (tp == &PyUnicode_Type && PsycoInstance_IsCompact(v)) {
        vinfo_t *face = PsycoStr_Face(po, v), *h;
        if (face == NULL)
            return NULL;
        h = psyco_generic_call(
            po, PyObject_Hash,
            CfReturnTypeLong | CfPyErrIfMinus1 | CfNoPython | CfNoBlock, "v",
            face);
        vinfo_decref(face, po);
        return h;
    }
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

DEFINEFN
vinfo_t *
PsycoObject_Type(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *vt = is_runtime(v->source) ? vinfo_getitem(v, iOB_TYPE) : NULL;
    /* a run-time type already loaded (a megamorphic site's) is not
       forgotten after a call that may assign __class__: read it again */
    if (vt != NULL && is_runtime(vt->source))
        return psyco_get_field(po, v, FMUT(OB_type));
    vt = psyco_get_field(po, v, OB_type);
    /* a standin's object is the builtin's, except in a standin's own
       code */
    if (vt != NULL && is_compiletime(vt->source) &&
        !le_standin_code(po->pr.co)) {
        PyObject *b =
            le_standin_builtin((PyObject *)CompileTime_Get(vt->source)->value);
        if (b != NULL) {
            vinfo_decref(vt, po);
            Py_INCREF(b);
            return vinfo_new(CompileTime_NewSk(sk_new((long)b, SkFlagPyObj)));
        }
    }
    return vt;
}

/* object.__class__'s getter, object_get_class: the type, as type(x) */
static vinfo_t *
pobject_get_class(PsycoObject *po, vinfo_t *self, long closure)
{
    return PsycoObject_Type(po, self);
}

/* A call of object.__getattribute__, __setattr__, __delattr__ or
   __init__ (wrapperdescr_call, then wrap_binaryfunc, wrap_setattr,
   wrap_delattr or wrap_init) with no keywords: the generic load or store,
   compiled, for a name known now, and __init__ with no other argument
   None (object_init's errors are for more), so that the instance stays as
   it is. A wrapper not known now (one from a closure's cell, as
   dataclasses' frozen __init__ has object's __setattr__) is checked at run
   time to be object's one for the number of arguments. Any other call of
   a wrapper is CPython's. */
static PyObject *object_wrapper_by_args[4];

static vinfo_t *
pwrapperdescr_call(PsycoObject *po, vinfo_t *func, vinfo_t *args, vinfo_t *kw)
{
    PyWrapperDescrObject *d;
    vinfo_t *self, *vname;
    PyObject *name;
    PyTypeObject *tp;
    int n = PsycoTuple_Load(args), r;
    bool del;
    if (n < 1 || !psyco_knowntobe(kw, 0))
        goto generic;
    if (is_compiletime(func->source))
        d = (PyWrapperDescrObject *)CompileTime_Get(func->source)->value;
    else if (is_runtime(func->source) && n <= 3 &&
             object_wrapper_by_args[n] != NULL) {
        condition_code_t cc =
            integer_cmp_i(po, func, (long)object_wrapper_by_args[n], Py_NE);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc))
            goto generic;
        d = (PyWrapperDescrObject *)object_wrapper_by_args[n];
    }
    else
        goto generic;
    if (object_method((PyObject *)d, NULL) == NULL)
        goto generic;
    if (d->d_wrapped == (void *)PyBaseObject_Type.tp_init) {
        if (n != 1)
            goto generic;
        return psyco_vi_None();
    }
    if (n < 2)
        goto generic;
    self = PsycoTuple_GET_ITEM(args, 0);
    vname = PsycoTuple_GET_ITEM(args, 1);
    if (!is_compiletime(vname->source))
        goto generic;
    name = (PyObject *)CompileTime_Get(vname->source)->value;
    if (!PyUnicode_CheckExact(name))
        goto generic;
    if (d->d_wrapped == (void *)PyObject_GenericGetAttr && n == 2)
        return generic_getattr(po, self, vname, PyObject_GenericGetAttr);
    del = strcmp(d->d_base->name, "__delattr__") == 0;
    if (n != (del ? 2 : 3))
        goto generic;
    r = Psyco_NeedTypeMega(po, self, &tp);
    if (r < 0)
        return NULL;
    if (r > 0 && (tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
        bool ok;
        Py_INCREF(name);
        PyUnicode_InternInPlace(&name);
        ok = heap_setattr(po, self, tp, name,
                          del ? NULL : PsycoTuple_GET_ITEM(args, 2), true);
        Py_DECREF(name);
        return ok ? psyco_vi_None() : NULL;
    }
generic:
    return psyco_residual_call(po, PyObject_Call, func, args, kw);
}

INITIALIZATIONFN
void
psy_object_init(void)
{
    /* associate the Python implementation of some functions with
       the one from Psyco */
    Psyco_DefineMeta(PyObject_GenericGetAttr, PsycoObject_GenericGetAttr);
    Psyco_DefineCallMeta(&PyWrapperDescr_Type, pwrapperdescr_call);
    {
        PyObject *od = le_type_dict(&PyBaseObject_Type);
        object_new_method = PyDict_GetItemString(od, "__new__");
        object_wrapper_by_args[1] =
            object_method(PyDict_GetItemString(od, "__init__"), NULL);
        object_wrapper_by_args[2] =
            object_method(PyDict_GetItemString(od, "__getattribute__"), NULL);
        object_wrapper_by_args[3] =
            object_method(PyDict_GetItemString(od, "__setattr__"), NULL);
        PyObject *d = PyDict_GetItemString(od, "__class__");
        if (d != NULL && Py_TYPE(d) == &PyGetSetDescr_Type)
            Psyco_DefineMeta(((PyGetSetDescrObject *)d)->d_getset->get,
                             pobject_get_class);
    }
    if (PyType_Ready(&MegaWitness_Type) < 0)
        OUT_OF_MEMORY();
    Psyco_DefineMeta(PyRangeIter_Type.tp_iter, PsycoObject_SelfIter);
    Psyco_DefineMeta(PySeqIter_Type.tp_iter, PsycoObject_SelfIter);
    INIT_SVIRTUAL(psyco_computed_instance, compute_instance,
                  direct_compute_instance, 0, NW_INSTANCES, NW_FORCE);
    psyco_computed_instance.direct_hands_off = true;
    INIT_SVIRTUAL(psyco_compact_instance, compute_compact,
                  direct_compute_compact, 0, 1, NW_FORCE);
    INIT_SVIRTUAL(psyco_link_or_none, compute_link, direct_compute_link, 0, 1,
                  NW_FORCE);
    template_name = PyUnicode_InternFromString("<lejit template>");
    s_getattr = PyUnicode_InternFromString("__getattr__");
    s_getattribute = PyUnicode_InternFromString("__getattribute__");
    s_setattr = PyUnicode_InternFromString("__setattr__");
    s_delattr = PyUnicode_InternFromString("__delattr__");
#if LE_HAS_GETATTR_SETS_ERROR_CONTEXT
    s_name = PyUnicode_InternFromString("name");
    s_obj = PyUnicode_InternFromString("obj");
    if (s_name == NULL || s_obj == NULL)
        OUT_OF_MEMORY();
#endif
    if (s_getattr == NULL || s_getattribute == NULL || s_setattr == NULL ||
        s_delattr == NULL)
        OUT_OF_MEMORY();
    plain_class = (PyTypeObject *)PyObject_CallFunction(
        (PyObject *)&PyType_Type, "s(O){}", "le_plain",
        (PyObject *)&PyBaseObject_Type);
    if (template_name == NULL || plain_class == NULL)
        OUT_OF_MEMORY();
    type_dealloc = PyType_Type.tp_dealloc;
    PyType_Type.tp_dealloc = class_dealloc;
    store_miss_glue = psyco_aligned_call_glue(cimpl_store_miss);
    load_miss_glue = psyco_aligned_call_glue(cimpl_load_miss);
#if LE_MANAGED_VALUES
    managed_load_miss_glue = psyco_aligned_call_glue(cimpl_managed_load_miss);
    managed_store_miss_glue =
        psyco_aligned_call_glue(cimpl_managed_store_miss);
#endif
}

/*** Counted blocks (compact.h) ***/

DEFINEVAR PyTypeObject le_block_type = {
    PyVarObject_HEAD_INIT(NULL, 0).tp_name = "lejit compact block",
    .tp_flags = Py_TPFLAGS_DEFAULT,
};

/* run-time 'block' known as a block's word (compact.h:le_block_type) */
static void
block_word(vinfo_t *block)
{
    extra_assert(is_runtime(block->source));
    if (vinfo_getitem(block, iOB_TYPE) != NULL)
        return;
    vinfo_array_grow(block, iOB_TYPE + 1);
    block->array->items[iOB_TYPE] = vinfo_new(
        CompileTime_NewSk(sk_new((long)&le_block_type, SkFlagFixed)));
}

DEFINEFN
void
PsycoCompact_Owned(PsycoObject *po, vinfo_t *block)
{
    block_word(block);
    block->source = add_rtref(block->source);
}

DEFINEFN
void
PsycoCompact_Count(PsycoObject *po, vinfo_t *block)
{
    block_word(block);
    need_reference(po, block);
}

DEFINEFN
void
PsycoCompact_Lend(vinfo_t *v, vinfo_t *lender)
{
    vinfo_t *block = v->array->items[iCOMPACT_BLOCK];
    block_word(block);
    block->source = remove_rtref(block->source);
    if (lender != NULL) {
        vinfo_array_grow(v, iCOMPACT_LENDER + 1);
        vinfo_incref(lender);
        vinfo_xdecref(v->array->items[iCOMPACT_LENDER], NULL);
        v->array->items[iCOMPACT_LENDER] = lender;
    }
}

DEFINEFN
vinfo_t *
psyco_compact_block(vinfo_t *v)
{
    return psyco_block_word(v);
}

DEFINEFN
void
psyco_compact_own(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *lender;
    if (psyco_block_word(v) == NULL)
        return;
    need_reference(po, v->array->items[iCOMPACT_BLOCK]);
    if (v->array->count > iCOMPACT_LENDER &&
        (lender = v->array->items[iCOMPACT_LENDER]) != NULL) {
        v->array->items[iCOMPACT_LENDER] = NULL;
        vinfo_decref(lender, po);
    }
}

/***************************************************************/
/***   Identity words (pobject.h:psyco_vshare)                ***/

DEFINEFN
PyObject *
psyco_vshare_object(PyObject **word, PyObject *built)
{
    if (*word == NULL) {
        Py_INCREF(built);
        *word = built;
    }
    Py_INCREF(*word);
    return *word;
}

/* each shared kind's 'make' and the items its real object keeps */
#define VSHARE_KINDS 8
static struct {
    source_virtual_t *shared;
    compute_fn_t make;
    int kept;
} vshare_kinds[VSHARE_KINDS];

static int
vshare_index(source_virtual_t *shared)
{
    int i;
    for (i = 0; vshare_kinds[i].shared != shared; i++)
        psyco_assert(i + 1 < VSHARE_KINDS);
    return i;
}

/* made as the plain value, then the word's object */
static bool
compute_vshared(PsycoObject *po, vinfo_t *v)
{
    source_virtual_t *sv = VirtualTime_Get(v->source);
    int n = psyco_virtual_items(v);
    vinfo_t *vaddr = v->array->items[n], *built, *result;
    vinfo_incref(vaddr);
    vinfo_array_shrink(po, v, n);
    built = vinfo_new(VirtualTime_New(sv->plain));
    built->array = v->array;
    v->array = NullArray;
    if (!vshare_kinds[vshare_index(sv)].make(po, built)) {
        vinfo_decref(built, po);
        vinfo_decref(vaddr, po);
        return false;
    }
    result = psyco_generic_call(
        po, psyco_vshare_object,
        CfCommonNewRefPyObject | CfNoPython | CfNoBlock, "vv", vaddr, built);
    vinfo_decref(vaddr, po);
    if (result == NULL) {
        vinfo_decref(built, po);
        return false;
    }
    /* the built object's known fields (a str's length) are the word's */
    v->array = built->array;
    built->array = NullArray;
    vinfo_decref(built, po);
    vinfo_move(po, v, result);
    return true;
}

static PyObject *
direct_compute_vshared(vinfo_t *v, char *data)
{
    source_virtual_t *sv = VirtualTime_Get(v->source);
    PyObject **word =
        (PyObject **)direct_read_vinfo(psyco_vshared_word(v), data);
    if (*word == NULL) {
        PyObject *o = sv->plain->direct_compute_fn(v, data);
        if (o == NULL)
            return NULL;
        *word = o;
    }
    Py_INCREF(*word);
    return *word;
}

DEFINEFN
void
psyco_vshare_kind(source_virtual_t *shared, source_virtual_t *plain,
                  compute_fn_t make, int kept)
{
    int i = vshare_index(NULL);
    if (shared->compute_fn == NULL) {
        *shared = *plain;
        shared->compute_fn = compute_vshared;
        shared->direct_compute_fn = direct_compute_vshared;
    }
    shared->plain = plain;
    shared->shared = NULL;
    plain->shared = shared;
    vshare_kinds[i].shared = shared;
    vshare_kinds[i].make = make != NULL ? make : plain->compute_fn;
    vshare_kinds[i].kept = kept;
}

DEFINEFN
bool
psyco_vshareable(vinfo_t *v)
{
    return is_virtualtime(v->source) &&
           VirtualTime_Get(v->source)->shared != NULL;
}

DEFINEFN
bool
psyco_vshared(vinfo_t *v)
{
    return is_virtualtime(v->source) &&
           VirtualTime_Get(v->source)->plain != NULL;
}

DEFINEFN
void
psyco_vshare(vinfo_t *v, vinfo_t *vaddr, int index)
{
    int n = v->array->count;
    v->array = array_grow1(v->array, n + 2);
    v->array->items[n] = vaddr;
    v->array->items[n + 1] =
        vinfo_new(CompileTime_NewSk(sk_new(index, SkFlagFixed)));
    v->source = VirtualTime_New(VirtualTime_Get(v->source)->shared);
}

DEFINEFN
int
psyco_virtual_items(vinfo_t *v)
{
    return v->array->count - (psyco_vshared(v) ? 2 : 0);
}

DEFINEFN
vinfo_t *
psyco_vshared_word(vinfo_t *v)
{
    return v->array->items[v->array->count - 2];
}

DEFINEFN
int
psyco_vshared_index(vinfo_t *v)
{
    vinfo_t *k = v->array->items[v->array->count - 1];
    return k != NULL && is_compiletime(k->source)
               ? (int)CompileTime_Get(k->source)->value
               : -1;
}

DEFINEFN
int
psyco_vshared_reindex(vinfo_t *v, int index)
{
    int was = psyco_vshared_index(v);
    vinfo_t **k = &v->array->items[v->array->count - 1];
    vinfo_xdecref(*k, NULL);
    *k = vinfo_new(CompileTime_NewSk(sk_new(index, SkFlagFixed)));
    return was;
}

DEFINEFN
void
psyco_vunshare(PsycoObject *po, vinfo_t *v, vinfo_t *vword)
{
    source_virtual_t *sv = VirtualTime_Get(v->source);
    int kept = vshare_kinds[vshare_index(sv)].kept;
    vinfo_array_shrink(po, v, psyco_virtual_items(v));
    if (vword == NULL)
        v->source = VirtualTime_New(sv->plain);
    else {
        if (kept >= 0)
            vinfo_array_shrink(po, v, kept);
        vinfo_move(po, v, vword);
    }
}

DEFINEFN
void
psyco_virtual_own(PsycoObject *po, vinfo_t *v)
{
    long mask = VirtualTime_Get(v->source)->pyobject_mask;
    int i, n = v->array->count;
    if (psyco_block_word(v) != NULL) {
        psyco_compact_own(po, v);
        return;
    }
    /* not a shared value's word address and index */
    n = psyco_virtual_items(v);
    for (i = 0; i < n; i++) {
        vinfo_t *part = v->array->items[i];
        if (part != NULL && (i < LONG_BIT - 1 ? (mask >> i) & 1 : mask < 0))
            need_reference(po, part);
    }
}

/* how deep own_walk looks into values, and into an inlined frame's
   parents' (LOC_INLINING) */
#define OWN_DEPTH 32

DEFINEFN
void
PsycoItem_Lend(PsycoObject *po, vinfo_t *item, vinfo_t *list)
{
    extra_assert(is_runtime(item->source) && !has_rtref(item->source));
    vinfo_array_grow(item, iBORROWED_FROM + 1);
    vinfo_incref(list);
    item->array->items[iBORROWED_FROM] = list;
    po->pr.instances = 1;
}

DEFINEFN
void
PsycoItem_Own(PsycoObject *po, vinfo_t *v)
{
    vinfo_t *list = v->array->items[iBORROWED_FROM];
    int n = iBORROWED_FROM;
    need_reference(po, v);
    v->array->items[iBORROWED_FROM] = NULL;
    while (n > 0 && v->array->items[n - 1] == NULL) n--;
    vinfo_array_shrink(po, v, n);
    vinfo_decref(list, po);
}

/* the borrowed list items in 'a' owned */
static void
items_own(PsycoObject *po, vinfo_array_t *a, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL || v->array == NullArray)
            continue;
        if (v->refcount != 0 && PsycoItem_Borrowed(v))
            PsycoItem_Own(po, v);
        if (depth < OWN_DEPTH)
            items_own(po, v->array, depth + 1);
    }
}

DEFINEFN
void
PsycoList_OwnItems(PsycoObject *po)
{
    if (!po->pr.instances)
        return;
    items_own(po, &po->vlocals, 0);
    if (po->pr.val != NULL && po->pr.val->array != NullArray) {
        if (PsycoItem_Borrowed(po->pr.val))
            PsycoItem_Own(po, po->pr.val);
        items_own(po, po->pr.val->array, 0);
    }
}

/* the compact instances in 'a' borrowed from a lender, each owned where
   'own', else only looked for: whether there is one */
static bool
own_walk(PsycoObject *po, vinfo_array_t *a, int depth, bool own)
{
    int i;
    bool found = false;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        if (v == NULL || v->array == NullArray)
            continue;
        if (psyco_block_word(v) != NULL && v->array->count > iCOMPACT_LENDER &&
            v->array->items[iCOMPACT_LENDER] != NULL) {
            if (!own)
                return true;
            psyco_compact_own(po, v);
            found = true;
        }
        /* one being released is no longer the frame's */
        if (v->refcount != 0 && PsycoItem_Borrowed(v)) {
            if (!own)
                return true;
            PsycoItem_Own(po, v);
            found = true;
        }
        if (depth < OWN_DEPTH && own_walk(po, v->array, depth + 1, own)) {
            if (!own)
                return true;
            found = true;
        }
    }
    return found;
}

static bool
own_frame(PsycoObject *po, bool own)
{
    bool found = own_walk(po, &po->vlocals, 0, own);
    if (po->pr.val != NULL && (own || !found)) {
        vinfo_array_t *one = array_new(1);
        vinfo_incref(po->pr.val);
        one->items[0] = po->pr.val;
        found |= own_walk(po, one, 0, own);
        array_delete(one, po);
    }
    return found;
}

static bool
any_borrowed(vinfo_array_t *a, int depth)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *v = a->items[i];
        /* one being released is no longer the frame's */
        if (v == NULL || v->refcount == 0 || v->array == NullArray)
            continue;
        if (psyco_block_word(v) != NULL && v->array->count > iCOMPACT_LENDER &&
            v->array->items[iCOMPACT_LENDER] != NULL)
            return true;
        if (PsycoItem_Borrowed(v))
            return true;
        if (depth < OWN_DEPTH && any_borrowed(v->array, depth + 1))
            return true;
    }
    return false;
}

DEFINEFN
bool
PsycoCompact_AnyBorrowed(PsycoObject *po)
{
    vinfo_t *val = po->pr.val;
    return any_borrowed(&po->vlocals, 0) ||
           (val != NULL && val->array != NullArray &&
            any_borrowed(val->array, 0)) ||
           (val != NULL && psyco_block_word(val) != NULL &&
            val->array->count > iCOMPACT_LENDER &&
            val->array->items[iCOMPACT_LENDER] != NULL) ||
           (val != NULL && PsycoItem_Borrowed(val));
}

DEFINEVAR vinfo_t *psyco_raw_block_word = NULL;

DEFINEFN
vinfo_t *
PsycoCompact_RawBlock(vinfo_t *v)
{
    vinfo_t *vl;
    le_layout_t *l;
    if (!PsycoInstance_IsCompact(v) || v->array->count <= iCOMPACT_LAYOUT)
        return NULL;
    vl = v->array->items[iCOMPACT_LAYOUT];
    if (vl == NULL || !is_compiletime(vl->source))
        return NULL;
    l = (le_layout_t *)CompileTime_Get(vl->source)->value;
    /* a block of a type that takes weakrefs may run their callbacks as
       it dies */
    if (l == NULL || ((uintptr_t)l & LE_COMPACT_TAG) || l->raw == 0 ||
        l->tp->tp_weaklistoffset != 0 || PSYCO_TYPE_FINALISES(l->tp))
        return NULL;
    return v->array->items[iCOMPACT_BLOCK];
}

DEFINEVAR vinfo_t *psyco_gen_block_word = NULL;
DEFINEVAR le_layout_t *psyco_gen_block_layout = NULL;

DEFINEFN
vinfo_t *
PsycoCompact_GenBlock(vinfo_t *v, le_layout_t **layout)
{
    vinfo_t *vl;
    le_layout_t *l;
    if (!PsycoInstance_IsCompact(v) || v->array->count <= iCOMPACT_LAYOUT)
        return NULL;
    vl = v->array->items[iCOMPACT_LAYOUT];
    if (vl == NULL || !is_compiletime(vl->source))
        return NULL;
    l = (le_layout_t *)CompileTime_Get(vl->source)->value;
    if (l == NULL || ((uintptr_t)l & LE_COMPACT_TAG) ||
        le_gen_layout_kind(l) < 0)
        return NULL;
    *layout = l;
    return v->array->items[iCOMPACT_BLOCK];
}

DEFINEFN
bool
PsycoCompact_OwnBorrowed(PsycoObject *po, vinfo_array_t *extra)
{
    if (extra != NULL)
        own_walk(po, extra, 0, true);
    own_frame(po, true);
    return true;
}

DEFINEFN
bool
PsycoCompact_Borrows(PsycoObject *po)
{
    return po->pr.instances && own_frame(po, false);
}

DEFINEFN
bool
PsycoCompact_Link(PsycoObject *po, vinfo_t *w)
{
    vinfo_t *c, *meta, *x;
    bool ok;
#if ALL_CHECKS
    if (!verify_word(po, le_verify_word, w, "link"))
        return false;
#endif
    c = integer_add_i(po, w, -LE_COMPACT_TAG, true);
    if (c == NULL)
        return false;
    meta = psyco_get_field_offset(po, c, FMUT(DEF_ARRAY(long, 0)),
                                  offsetof(le_compact_t, meta));
    x = meta == NULL ? NULL : integer_add_i(po, meta, 1, true);
    ok = x != NULL && psyco_put_field_offset(po, c, FMUT(DEF_ARRAY(long, 0)),
                                             offsetof(le_compact_t, meta), x);
    vinfo_xdecref(x, po);
    vinfo_xdecref(meta, po);
    vinfo_decref(c, po);
    return ok;
}
