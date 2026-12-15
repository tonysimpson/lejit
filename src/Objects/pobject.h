/***************************************************************/
/***             Psyco equivalent of object.h                  ***/
/***************************************************************/

#ifndef _PSY_OBJECT_H
#define _PSY_OBJECT_H

#include "../Python/pycompiler.h"
#include "../compact.h"

/*#define OB_REFCOUNT         never directly manipulated*/
#define OB_type DEF_FIELD(PyObject, ob_type, NO_PREV_FIELD)
#define FIX_size NONNEG_FIELD(PyVarObject, ob_size, OB_type)
#define VAR_size FMUT(FIX_size)
#define FIX_signed_size DEF_FIELD(PyVarObject, ob_size, OB_type)

#define iOB_TYPE FIELD_INDEX(OB_type)
#define iFIX_SIZE FIELD_INDEX(FIX_size)
#define iVAR_SIZE FIELD_INDEX(VAR_size)

/* the field descriptors of the virtual types: TUPLE_ob_item, SLICE_*,
   METHOD_* */
#define TUPLE_ob_item FARRAY(DEF_ARRAY_FIELD(PyTupleObject, ob_item, FIX_size))
#define iTUPLE_OB_ITEM FIELD_INDEX(TUPLE_ob_item)

#define SLICE_start DEF_FIELD(PySliceObject, start, OB_type)
#define iSLICE_START FIELD_INDEX(SLICE_start)
#define SLICE_stop DEF_FIELD(PySliceObject, stop, SLICE_start)
#define iSLICE_STOP FIELD_INDEX(SLICE_stop)
#define SLICE_step DEF_FIELD(PySliceObject, step, SLICE_stop)
#define iSLICE_STEP FIELD_INDEX(SLICE_step)
#define SLICE_TOTAL FIELDS_TOTAL(SLICE_step)

#define METHOD_im_func DEF_FIELD(PyMethodObject, im_func, OB_type)
#define iMETHOD_IM_FUNC FIELD_INDEX(METHOD_im_func)
#define METHOD_im_self DEF_FIELD(PyMethodObject, im_self, METHOD_im_func)
#define iMETHOD_IM_SELF FIELD_INDEX(METHOD_im_self)
#define METHOD_TOTAL FIELDS_TOTAL(METHOD_im_self)

/* common type checkers, rewritten because in Psyco we manipulate type
   objects directly and Python's usual macros insist on taking a regular
   PyObject* whose type is checked. */
#define PyType_TypeCheck(tp1, tp) \
    ((tp1) == (tp) || PyType_IsSubtype((tp1), (tp)))

/* A type whose attributes type_setattro lets be set: a heap type, or where
   CPython has the flag, a type without Py_TPFLAGS_IMMUTABLETYPE (which
   PyType_Ready gives every static type, and an extension's heap type may
   ask for, as array's does). A static type not readied yet (3.11's
   line_iterator, readied when an attribute is first looked up on it; an
   extension's never readied) is immutable, as PyType_Ready would make it,
   so the answer can't change between a compile and its replay. */
PSY_INLINE bool
Psyco_TypeMutable(PyTypeObject *tp)
{
#if LE_HAS_IMMUTABLE_TYPE_FLAG
    if (!(tp->tp_flags & Py_TPFLAGS_READY))
        return (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0;
    return (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) == 0;
#else
    return (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0;
#endif
}

/* A mutable type's slots change whenever a class attribute that defines
   one is set or deleted. An immutable type's never change. */
PSY_INLINE bool
Psyco_SlotsMutable(PyTypeObject *tp)
{
    return Psyco_TypeMutable(tp);
}

/* object_set_class changes an object's type only between mutable types,
   or between subtypes of ModuleType (which is static): only such a known
   type can go stale. */
PSY_INLINE bool
Psyco_ClassMutable(PyTypeObject *tp)
{
    return Psyco_TypeMutable(tp) || PyType_IsSubtype(tp, &PyModule_Type);
}

/* Whether class tp's state is a fact of this path: its first check on it
   is watched (pobject.c:class_spot_or_check), so a change to the class
   from then on hands off the running frames (frames.c:class_changed).
   False without LeJIT's type watcher. */
EXTERNFN bool
Psyco_ClassStateWatched(PsycoObject *po, PyTypeObject *tp);

/* Whether what was read of a or b when compiling, earlier in this
   instruction, may have changed since: a mutable one's class, in a
   hand-off's replay (po->pr.class_unchecked); or, after a call that may
   have run Python code (po->pr.python_call), the slots of a mutable class
   whose state isn't watched on the path, as assigning a class's
   attributes then hands no frame to ceval. What is left of the
   instruction is then CPython's function, which reads them again. */
PSY_INLINE bool
Psyco_TypesStale(PsycoObject *po, PyTypeObject *a, PyTypeObject *b)
{
    if (po->pr.class_unchecked)
        return Psyco_ClassMutable(a) || Psyco_ClassMutable(b);
    return po->pr.python_call &&
           ((Psyco_ClassMutable(a) && !Psyco_ClassStateWatched(po, a)) ||
            (Psyco_ClassMutable(b) && !Psyco_ClassStateWatched(po, b)));
}

/* In a hand-off's replay (po->pr.class_unchecked), forgets the run-time
   values' known types that can change, and the constants'. Called
   between instructions and before a direct call. */
EXTERNFN void
Psyco_ForgetClasses(PsycoObject *po);

/* A constant object whose class can be assigned: its
   type is not read when compiling, but checked at run time
   (Psyco_ConstantType). */
PSY_INLINE bool
Psyco_ConstantClassMutable(vinfo_t *vi)
{
    PyObject *o = (PyObject *)CompileTime_Get(vi->source)->value;
    return o != NULL && Psyco_ClassMutable(Py_TYPE(o));
}

/* The type of such a constant, as psyco_get_field(OB_type) returns it:
   emits the run-time checks and sets *tp to the type they passed for.
   1, or -1 on error. */
EXTERNFN int
Psyco_ConstantType(PsycoObject *po, vinfo_t *vi, PyTypeObject **tp);

/* At the start of a block (dispatcher.c:fpo_build): a snapshot keeps no
   constant's known fields, so the constants' checked types are dropped
   from the state that compiles the block too. */
EXTERNFN void
Psyco_ForgetConstantClasses(PsycoObject *po);
/* the same for one constant 'v' with known fields, and what is under it
   (dispatcher.c:fz_compress meets every constant); psyco_stat_forgotten_types
   counts the types either drops, in checked builds */
EXTERNFN void
Psyco_ForgetConstantClass(PsycoObject *po, vinfo_t *v);
#if ALL_CHECKS
EXTERNVAR long psyco_stat_forgotten_types;
#endif

/* A slot of a heap type, at 'slot' (an address inside the type), for code
   specialised on it: *value is the slot as LeJIT first saw it, and compiled
   code checks that it still is. 1 on that path, 0 on the path where it
   changed (the caller then calls what CPython calls, which reads the slot
   at run time), -1 on error. */
EXTERNFN int
Psyco_HeapSlot(PsycoObject *po, void *slot, void **value);

/* the same for any type's slot: a static type's is read now */
PSY_INLINE int
Psyco_TypeSlot(PsycoObject *po, PyTypeObject *tp, void *slot, void **value)
{
    if (!Psyco_SlotsMutable(tp)) {
        *value = *(void **)slot;
        return 1;
    }
    return Psyco_HeapSlot(po, slot, value);
}

/* _PyType_Lookup(tp, name) on a heap type, as typeobject.c's slot
   functions find a special method: *descr (borrowed, NULL for none) is what
   LeJIT first saw for 'key' (an address of tp's, distinct per name), held by
   the record, so a respawn's replay decides as the compile did; compiled
   code checks the version tag behind a guard shared with the sites of
   (tp, name, *descr). 1 on the path where it passes, 0 on the path where
   the type changed: the caller then calls cimpl_type_lookup_changed (which
   re-arms the guard if the type gives *descr again) and the CPython
   function. -1 on error. */
EXTERNFN int
Psyco_TypeLookup(PsycoObject *po, PyTypeObject *tp, void *key, PyObject *name,
                 PyObject **descr);
EXTERNFN void
cimpl_type_lookup_changed(PyTypeObject *tp, PyObject *name, PyObject *descr);

/* super(class, self).name for the builtin super (LOAD_SUPER_ATTR, or a
   call of super and a load), resolved while compiling where CPython's
   lookup would find a Python function or one of object's own methods
   (pobject.c:object_method): a class, and self an instance of it whose
   type is known, or a subclass of it known now. 1 with *f the function (to
   call with self, or, a Python function, to bind to it); 2 with *f the
   attribute itself, which binds to nothing (object.__new__); under a
   guard of the start type, as Psyco_TypeLookup's, on the lookup in its MRO
   after class; 0 to load as CPython does; -1 on error. 'key' is an address
   of the site's. */
EXTERNFN int
PsycoObject_SuperMethod(PsycoObject *po, vinfo_t *vclass, vinfo_t *self,
                        PyObject *name, void *key, PyObject **f);

/* A guard for a message made now that names tp, a mutable type: a
   condition code, true where tp has been renamed since. */
EXTERNFN condition_code_t
Psyco_TypeNameChanged(PsycoObject *po, PyTypeObject *tp);

/* PyType_IsSubtype(a, b) as Psyco_TypeSlot reads a slot: a heap type's
   mro changes with a __bases__ assignment, so a's tp_mro is recorded as
   first seen (and held), *result comes from it, and compiled code checks
   that it is still a's: 1, 0 on the path where it changed, -1. */
EXTERNFN int
Psyco_TypeIsSubtype(PsycoObject *po, PyTypeObject *a, PyTypeObject *b,
                    bool *result);

/* Return the type of an object, or NULL in case of exception (typically
   a promotion exception). */
EXTERNFN PyTypeObject *
Psyco_NeedType(PsycoObject *po, vinfo_t *vi);

PSY_INLINE PyTypeObject *
Psyco_FastType(vinfo_t *vi)
{
    /* fast version.  Only call this when you know the type has
       already been loaded by a previous Psyco_NeedType() */
    vinfo_t *vtp = vinfo_getitem(vi, iOB_TYPE);
    if (vtp == NULL) {
        PyObject *o = (PyObject *)CompileTime_Get(vi->source)->value;
        extra_assert(!Psyco_ClassMutable(o->ob_type));
        return o->ob_type;
    }
    else {
        return (PyTypeObject *)CompileTime_Get(vtp->source)->value;
    }
}

/* Is the given object is of the given type (or a subtype of it) ?
   Returns -1 in case of error or if promotion is requested. */
PSY_INLINE int
Psyco_VerifyType(PsycoObject *po, vinfo_t *vi, PyTypeObject *tp)
{
    PyTypeObject *vtp = Psyco_NeedType(po, vi);
    if (vtp == NULL)
        return -1;
    return PyType_TypeCheck(vtp, tp);
}
/* The type of 'obj' promoted, or 0 at a site that has seen too many
   (pobject.c) */
EXTERNFN int
Psyco_NeedTypeMega(PsycoObject *po, vinfo_t *obj, PyTypeObject **tp);
/* The type of 'obj' in *tp if it is a static type, promoted: 1; 0 for
   any other, so a site that meets objects of many classes doesn't compile
   for each; -1 on error or promotion */
EXTERNFN int
Psyco_NeedStaticType(PsycoObject *po, vinfo_t *obj, PyTypeObject **tp);
/* Return the type that the object is known to be of, or NULL if unknown.
   Never fails. */
EXTERNFN PyTypeObject *
Psyco_KnownType(vinfo_t *vi);

/* Use this to assert the type of an object. Do not use unless you are
   sure about it! (e.g. don't use this for integer-computing functions
   if they might return a long in case of overflow) */
PSY_INLINE void
Psyco_AssertType(PsycoObject *po, vinfo_t *vi, PyTypeObject *tp)
{
    psyco_assert_field(po, vi, OB_type, (long)tp);
}

/* Same as integer_non_null() but assumes we are testing a PyObject* pointer,
   so that only compile-time NULLs or run-time pointers from which we have
   not read anything yet can be NULL. Virtual-time pointers are assumed never
   to be NULL. */
PSY_INLINE condition_code_t
object_non_null(PsycoObject *po, vinfo_t *v)
{
    if (is_virtualtime(v->source) || v->array != NullArray)
        return CC_ALWAYS_TRUE;
    else
        return integer_non_null(po, v);
}

/* The following functions are Psyco implementations of common functions
   of the standard interpreter. */
EXTERNFN vinfo_t *
PsycoObject_IsTrue(PsycoObject *po, vinfo_t *vi);

/* Note: DelAttr() is SetAttr() with 'v' set to NULL (and not some vinfo_t
   that would happend to contain zero). */
EXTERNFN vinfo_t *
PsycoObject_GetAttr(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name);
/* hasattr's lookup (CPython's _PyObject_LookupAttr): the attribute, or
   psyco_vi_Zero() where there is none and an AttributeError was
   suppressed; NULL on another error */
EXTERNFN vinfo_t *
PsycoObject_LookupAttr(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name);
/* ceval's method load, o.name for a call: 1 with *meth the function to
   call with o first, 0 with *meth the attribute to call as it is, -1 on an
   error */
EXTERNFN int
PsycoObject_GetMethod(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name,
                      vinfo_t **meth);
EXTERNFN bool
PsycoObject_SetAttr(PsycoObject *po, vinfo_t *o, vinfo_t *attr_name,
                    vinfo_t *v);
/* PyObject_GetAttr's AttributeError context, 'o' and 'attr_name', on
   the exception raised at run time (where CPython sets it); false on an
   error */
EXTERNFN bool
PsycoObject_AttributeErrorContext(PsycoObject *po, vinfo_t *o,
                                  vinfo_t *attr_name);
#if ALL_CHECKS
/* inline attribute stores that missed (called the C helper), and misses
   that changed their (class, name) cache: lejit._core._stats() */
EXTERNVAR long psyco_stat_store_misses;
EXTERNVAR long psyco_stat_store_type_changes;
EXTERNVAR long psyco_stat_store_refreshes;
/* failed load guards, and those that re-armed some sites */
EXTERNVAR long psyco_stat_load_type_changes;
EXTERNVAR long psyco_stat_load_repairs;
#endif
#if LE_CODESTATS
/* load guards: see pobject.c */
EXTERNVAR long psyco_cs_load[8];
EXTERNVAR bool psyco_cs_load_respawn;
#endif

EXTERNFN vinfo_t *
PsycoObject_RichCompare(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op);
/* object.c:do_richcompare after v's slot, which didn't swap, declined:
   the rest, as a run-time call */
EXTERNFN vinfo_t *
PsycoObject_RichCompareRest(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op);
/* type(v), and object.__class__'s getter: v's type */
EXTERNFN vinfo_t *
PsycoObject_Type(PsycoObject *po, vinfo_t *v);
/* Objects/object.c:PyObject_Hash; the result is a Py_hash_t word */
EXTERNFN vinfo_t *
PsycoObject_Hash(PsycoObject *po, vinfo_t *v);

EXTERNFN vinfo_t *
PsycoObject_RichCompareBool(PsycoObject *po, vinfo_t *v, vinfo_t *w, int op);

/* a quick way to specify the type of the object returned by an operation
   when it is known, without having to go into all the details of the
   operation itself (be careful, you must be *sure* of the return type): */

/* 'true' unless 'x' is exactly the special 'not implemented' value
   built by psyco_generic_call with CfPyErrNotImplemented */
#define IS_IMPLEMENTED(x) ((x) == NULL || !IS_NOTIMPLEMENTED(x))

/* is 'x' the special 'not implemented' value? */
#define IS_NOTIMPLEMENTED(x) \
    ((x)->source == CompileTime_NewSk(&psyco_skNotImplemented))

/* le_dictkeys_t and le_dictentry_t, the dict keys and entries that aren't
   in the installed headers, are copied from the source into psyco.h;
   the entries follow the indices. */

/* Instances that keep their attributes in values with no dict, indexed
   as their class's keys hold the names: behind a pointer four words before
   the object; behind the word three words before it, less one, while its
   low bit is set, and otherwise that word is the dict
   (LE_HAS_TAGGED_DICT_OR_VALUES); or in the object (LE_HAS_INLINE_VALUES),
   where a byte says whether they are still its attributes and a dict made
   for them is three words before it. */
#define LE_MANAGED_VALUES                                             \
    (LE_HAS_MANAGED_VALUES_POINTER || LE_HAS_TAGGED_DICT_OR_VALUES || \
     LE_HAS_INLINE_VALUES)
#define LE_MANAGED_DICT_OFFSET (-3 * (long)sizeof(PyObject *))
#if LE_HAS_INLINE_VALUES
/* in the values, at the class's basicsize: */
#define LE_VALUES_CAPACITY 0 /* the byte: the words of values */
#define LE_VALUES_SIZE 1     /* the byte: the insertion order's length */
#define LE_VALUES_VALID 3    /* the byte */
#define LE_VALUES_ARRAY 8    /* the array of values */
#endif

/* Inline attribute stores and loads: a cache per (class, name) says where
   the name sits in keys of one size; it holds no reference to any keys.
   The code emitted by x64/ipyencoding.c (psyco_inline_store_begin,
   psyco_inline_load) reads it at run time and checks it against the live
   keys of the dict it uses, so a wrong cache only costs a miss. */
typedef struct {
    Py_ssize_t shape;  /* of the keys this was computed for (le_dict_shape);
                          0: none */
    Py_ssize_t kword;  /* entries[ix].me_key in such keys, in words */
    Py_ssize_t ix;     /* the name's index in them */
    PyObject *name;    /* interned; held by the table's key */
    uint64_t *version; /* &le_dict_version */
    long refreshes;    /* misses that changed the cache */
#if LE_MANAGED_VALUES
    Py_ssize_t nentries; /* where the keys are a managed dict's class keys,
                            which only grow: their entry count when the
                            name was last found absent; -1: never */
#endif
} store_cache_t;

/* the slots of the keys' hash table */
PSY_INLINE Py_ssize_t
le_dict_size(le_dictkeys_t *k)
{
#if LE_HAS_DICT_KEYS_KIND
    return (Py_ssize_t)1 << k->dk_log2_size;
#else
    return k->dk_size;
#endif
}

/* the entries hold their key's hash (le_dictentry_t), or not
   (le_dictunicodeentry_t: every key is an exact str, which keeps its
   hash) */
PSY_INLINE bool
le_dict_hashed(le_dictkeys_t *k)
{
#if LE_HAS_DICT_KEYS_KIND
    return k->dk_kind == DICT_KEYS_GENERAL;
#else
    return true;
#endif
}

/* the entries of dict keys, after their indices (dictobject.c:DK_ENTRIES) */
PSY_INLINE char *
le_dict_entries(le_dictkeys_t *k)
{
#if LE_HAS_DICT_KEYS_KIND
    return k->dk_indices + ((size_t)1 << k->dk_log2_index_bytes);
#else
    Py_ssize_t ixsize = k->dk_size <= 0xff         ? 1
                        : k->dk_size <= 0xffff     ? 2
                        : k->dk_size <= 0xffffffff ? 4
                                                   : 8;
    return k->dk_indices + k->dk_size * ixsize;
#endif
}

/* entry ix's key, its value in the next word */
_Static_assert(offsetof(le_dictentry_t, me_value) ==
                   offsetof(le_dictentry_t, me_key) + sizeof(PyObject *),
               "an entry's value follows its key");
PSY_INLINE PyObject **
le_dict_key_slot(le_dictkeys_t *k, Py_ssize_t ix)
{
#if LE_HAS_DICT_KEYS_KIND
    _Static_assert(
        offsetof(le_dictunicodeentry_t, me_value) ==
            offsetof(le_dictunicodeentry_t, me_key) + sizeof(PyObject *),
        "an entry's value follows its key");
    if (!le_dict_hashed(k))
        return &((le_dictunicodeentry_t *)le_dict_entries(k))[ix].me_key;
#endif
    return &((le_dictentry_t *)le_dict_entries(k))[ix].me_key;
}

/* the hash of entry ix's key */
PSY_INLINE Py_hash_t
le_dict_hash(le_dictkeys_t *k, Py_ssize_t ix)
{
    if (!le_dict_hashed(k))
        return ((PyASCIIObject *)*le_dict_key_slot(k, ix))->hash;
    return ((le_dictentry_t *)le_dict_entries(k))[ix].me_hash;
}

/* What keys of the same shape share: the size, and so where the entries
   are, and their layout. Emitted code compares it (x64/ipyencoding.c,
   KEYS_SHAPE_CMP): dk_size, or dk_log2_index_bytes and dk_kind as one
   word, the index bytes growing with the size. Never -1. */
PSY_INLINE long
le_dict_shape(le_dictkeys_t *k)
{
#if LE_HAS_DICT_KEYS_KIND
    return k->dk_log2_index_bytes | (long)k->dk_kind << 8;
#else
    return k->dk_size;
#endif
}

/* ma_version_tag for the dict stores LeJIT makes itself: CPython's own
   counter never reaches 2^63, where this one starts, so tags from the two
   never meet. Where a tag's low 8 bits say which watchers watch the dict,
   LeJIT stores only into a dict none watch (le_dict_watched), and steps
   its counter as CPython does, past those bits. */
EXTERNVAR uint64_t le_dict_version;
#if LE_HAS_DICT_WATCHER_BITS
#define LE_DICT_WATCHER_MASK 0xff
#define LE_DICT_VERSION_STEP 0x100
#else
#define LE_DICT_WATCHER_MASK 0
#define LE_DICT_VERSION_STEP 1
#endif

#if LE_HAS_DICT_WATCHERS
/* LeJIT's one dict watcher, taken when first asked for, watches 'mp' from
   now on: false if no watcher could be had */
EXTERNFN bool
le_dict_watch(PyDictObject *mp);

/* Watched globals (Python/pycompiler.c:load_cached). A cached global or
   builtin load is a spot of 5 bytes in the code: a nop while it is listed
   under its dicts and name, which the watcher, told of a change to the
   name or of the dict cleared, replaced or freed, unlists and makes a jump
   to 'stub' (x64/ipyencoding.c:psyco_global_spot_trip). */
typedef struct le_spot_link_s {
    struct le_spot_link_s *next, **pprev; /* in its bucket; NULL unlisted */
    PyObject *dict;                       /* borrowed */
    struct le_global_spot_s *spot;
} le_spot_link_t;
typedef struct le_global_spot_s {
    le_spot_link_t link[2]; /* under globals, then builtins if any */
    PyObject *name;         /* an exact str, held by the piece */
    Py_hash_t hash;
    code_t *at, *stub;
    int holders; /* the pieces not yet freed of those below */
} le_global_spot_t;
/* a new spot at 'at', a jump to 'stub' as the respawn wrote it: armed and
   listed under 'globals' and, unless NULL, 'builtins', until the piece
   whose code it is or the piece whose memory holds that code (a call's
   room's owner) is freed */
EXTERNFN le_global_spot_t *
le_global_spot_new(code_t *at, code_t *stub, PyObject *name, PyObject *globals,
                   PyObject *builtins);
/* the spot, unlisted (tripped), armed and listed again; false if the
   dicts can't be watched (it stays a jump) */
EXTERNFN bool
le_global_spot_rearm(le_global_spot_t *s);
/* how often the name's spots in 'dict' were tripped by its changes:
   past LE_GLOBAL_SPOT_TRIPS, its loads guard inline instead */
EXTERNFN int
le_global_spot_trips(PyObject *dict, PyObject *name);
#define LE_GLOBAL_SPOT_TRIPS 4
#endif

/* Watched classes (pobject.c:type_changed). Where LeJIT's type watcher is
   told of each change to a class a path checked (frames.c:
   le_class_watch), the path's first check of the class is a spot of the
   same kind as a watched global's, listed under the class (name NULL),
   which the watcher makes a jump to 'stub' when the class changes. The
   piece holding the spot holds the class, so no other class takes its
   address while the spot is listed. */
#define LE_CLASS_SPOTS (LE_HAS_DICT_WATCHERS && LE_HAS_TYPE_WATCHERS)
#if LE_CLASS_SPOTS
EXTERNFN le_global_spot_t *
le_class_spot_new(code_t *at, code_t *stub, PyTypeObject *tp);
/* class tp changed: every spot of it made a jump, and the change
   counted. Whether there was a spot. */
EXTERNFN bool
le_class_spots_trip(PyTypeObject *tp);
/* how often class tp changed while watched: past LE_GLOBAL_SPOT_TRIPS, no
   path relies on its state (pobject.c:class_watched) */
EXTERNFN int
le_class_spot_trips(PyTypeObject *tp);
#endif

#if !LE_HAS_DICT_VERSION_TAG
/* Where dicts have no version tag, LeJIT's dict watcher counts the events
   of each dict it watches: the address of the count of 'mp', which is
   watched from now on (one count per dict address, never freed, so code
   may hold it; a new dict at the address has the same count, already
   moved), or NULL when no watcher could be had. */
EXTERNFN uint64_t *
le_dict_counter(PyDictObject *mp);
#endif

/* a watcher watches the dict: a store must go through CPython, which sends
   the watchers the event */
PSY_INLINE bool
le_dict_watched(PyDictObject *mp)
{
    return (mp->LE_DICT_TAG_FIELD & LE_DICT_WATCHER_MASK) != 0;
}

/* Facts about a class that compiled code relies on, behind one guard per
   class and template (pobject.c:Psyco_TemplateGuard): 1 on the path where
   they hold, 0 where they don't (never, or on the path where the class
   changed), -1. A template is a static object: its address names it. */
typedef struct {
    bool (*facts)(PyTypeObject *);
    le_addrmap_t seen; /* class -> whether the facts held, first seen */
} psyco_template_t;
EXTERNFN int
Psyco_TemplateGuard(PsycoObject *po, PyTypeObject *tp, psyco_template_t *t);

/* Virtual instances of plain classes (pobject.c:psyco_computed_instance).
   PsycoInstance_TemplateOk: the facts about a class its virtual instances
   rely on, part of a class call's template. PsycoInstance_New: behind the
   guard of template t, 1 with a new one of tp in *out, as object_new makes
   it, 0 where t's facts don't hold or the class needed more names than a
   block has slots, -1. PsycoInstance_Widen: at a merge
   point past its cap, whether its attributes known not set became ones
   that may be. PsycoInstance_MakeReal makes every one that may be live
   real, before a call that may run Python where no record can give
   them (a generator's). */
EXTERNFN bool
PsycoInstance_IsVirtual(vinfo_t *v);
EXTERNFN bool
PsycoInstance_TemplateOk(PyTypeObject *tp);
EXTERNFN int
PsycoInstance_New(PsycoObject *po, PyTypeObject *tp, psyco_template_t *t,
                  vinfo_t **out);
EXTERNFN bool
PsycoInstance_Widen(PsycoObject *po, vinfo_t *v);
EXTERNFN bool
PsycoInstance_MakeReal(PsycoObject *po);
/* psyco_record_homes: set while a frame read from a record is being
   handed to ceval, so a virtual instance with a home is made real in it,
   keeping its id; otherwise a read is given a copy */
EXTERNVAR bool psyco_record_homes;
/* PsycoInstance_Released: virtual instance v dying, its fields put in
   the order its parts are let go of, last to first, so that they go in
   slot order, as a compact block's do (compact.c:free_block), and its
   home after them */
EXTERNFN void
PsycoInstance_Released(vinfo_t *v);
/* PsycoInstance_Dying: v, at its last reference, made compact where it is
   a virtual instance whose class has a finaliser, so that its free is the
   block's, which runs it (compact.c:final_free), or real where it can't
   be (left virtual if that fails, po then with the error) */
EXTERNFN void
PsycoInstance_Dying(PsycoObject *po, vinfo_t *v);
/* whether v is a virtual instance of a class with a finaliser (as
   recorded for the class) */
EXTERNFN bool
PsycoInstance_Finalises(vinfo_t *v);
/* whether objects of type tp run a finaliser as they die */
#define PSYCO_TYPE_FINALISES(tp) \
    ((tp)->tp_finalize != NULL || (tp)->tp_del != NULL)

/* Compact instances (compact.h; pobject.c:psyco_compact_instance).
   PsycoInstance_IsCompact: whether v is one. PsycoInstance_LoopHead, at a
   loop head: the loop-head rule, false on an error. le_instance_fill: the
   store of 'value' (a reference, taken) as attribute slot s of the new
   instance obj that a compact one is made real as, in slot order; -1 with
   an exception. */
EXTERNVAR source_virtual_t psyco_compact_instance;
EXTERNFN bool
PsycoInstance_IsCompact(vinfo_t *v);
/* the class of compact instance v, from its layout, promoted where that
   is run-time: 1 (*tp set), 0 where too many layouts were seen there (the
   class is then promoted as any object's), -1 to promote or on an error */
EXTERNFN int
PsycoInstance_CompactType(PsycoObject *po, vinfo_t *v, PyTypeObject **tp);
/* PsycoInstance_CompactCell: compact instance v's weak cell (compact.h:
   LE_CELL_TARGET), made with its reservation where it has none: 1, *cell
   a new reference to its run-time word, which holds no count; 0 where it
   can have none, v then made real; -1 on an error.
   PsycoCompact_CellAddress: the address run-time cell 'cell' holds, a new
   reference. PsycoInstance_CompactAddress: the address compact instance v
   has, or will have once real, its id, a new reference; where it can have
   none, v made real and given back, a new reference; NULL on an error. */
EXTERNFN int
PsycoInstance_CompactCell(PsycoObject *po, vinfo_t *v, vinfo_t **cell);
EXTERNFN vinfo_t *
PsycoCompact_CellAddress(PsycoObject *po, vinfo_t *cell);
EXTERNFN vinfo_t *
PsycoInstance_CompactAddress(PsycoObject *po, vinfo_t *v);
EXTERNFN bool
PsycoInstance_LoopHead(PsycoObject *po);
/* Before a compiled call that isn't inlined, or a call to C, which may run
   Python: every virtual instance in 'a' made compact instead of real, so
   that the callee and the caller share its block (psyfunc.c:
   psyco_call_pyfunc), or the caller holds it across (codegen.c:
   generic_call).
   1 if a compact instance is left in 'a', 0 if none, -1 on an error. */
EXTERNFN int
PsycoInstance_MakeCompact(PsycoObject *po, vinfo_array_t *a);
/* the same, but for the nspared virtual instances in 'spared', which a
   compiled call shares (psyfunc.c:share_instances) */
EXTERNFN int
PsycoInstance_MakeCompactBut(PsycoObject *po, vinfo_array_t *a,
                             vinfo_t *const *spared, int nspared);
/* Before a call that may run Python: what 'a' holds, at any depth, its
   virtual instances and shaped dicts left as they are: LE_CROSSING_COMPACT
   if a compact instance, which the frame checks after the call
   (PsycoInstance_AfterCall), and LE_CROSSING_VIRTUAL if a virtual instance
   or shaped dict. A frame read gets those from the call's record
   (Python/frames.c:le_record_value), a shared one from the innermost frame
   holding it (le_shared_elsewhere), and anything that needs them real
   hands the frames holding them to ceval (psyco_frames_compact_real). */
#define LE_CROSSING_COMPACT 1
#define LE_CROSSING_VIRTUAL 2
EXTERNFN int
PsycoInstance_Crossing(PsycoObject *po, vinfo_array_t *a);
/* Virtual instances passed into a compiled call that isn't inlined, as
   their fields and an identity word (pobject.c:iINST_WORD); shaped dicts
   too, as their values and a word (pdictobject.c:iDICT_WORD), which
   every function here but PsycoInstance_Shareable takes as an instance.
   PsycoInstance_IsShared: whether v is one. PsycoInstance_Shareable:
   whether virtual instance v can be: not shared yet, with no home and not
   a standin's. PsycoInstance_Share: v shared, the address of its word
   'vaddr' (consumed). PsycoInstance_ShareWritten: what this frame knows
   of its writes into shared v (pobject.c:iINST_WRITTEN), -1 for none, for
   PsycoInstance_Take; the callee is given v as the call's 'index'-th,
   written in no slot. PsycoInstance_Unshare: v the frame's alone again,
   where no frame has seen the word. PsycoInstance_WordOwned: the word at
   stack depth 'word', with the count it owns, for the call's record (a
   hand-off lets go of it). PsycoInstance_Take, after the call, for v
   shared by it: v becomes the block the word holds, if a frame of the
   call made one (compact where this frame pushed the word, else real
   from it), else stays virtual with the fields the call wrote
   ('written': NULL, or one new value or NULL per slot), the frame's
   alone again where it pushed the word at stack depth 'word' (else
   'word' is -1, and v stays shared with the frame that did, written in
   the slots of 'saved', ShareWritten's, and those the call wrote); false
   on an error. */
EXTERNFN bool
PsycoInstance_IsShared(vinfo_t *v);
/* Identity words. A virtual value of a kind with a shared form
   (source_virtual_t.shared: a tuple, a str or bytes view) goes into a
   separately compiled callee as itself, sharing one identity word, a
   machine-stack word of the frame that made it, whose address 'vaddr'
   (run-time) and its index in the call's shared values (a fixed constant,
   which a return names it by: x64/iencoding.c:vr_walk) become its last two
   items (psyco_vshare). Any frame that forces
   it, or builds it from a record, uses the word's object, making it there
   first if the word is still NULL; the word owns a reference until the
   frame that made it tests it after the call and either makes the value
   plain again (psyco_vunshare with NULL) or takes the word's object and its
   reference ('vword'). psyco_vshare_kind sets up 'shared' as the shared
   form of 'plain': unless 'shared' has functions of its own, forced by
   'make' on the plain value (NULL: plain's own compute_fn) and built from
   a record by plain's direct_compute_fn, which must not read past the
   plain value's items; made real, it keeps its first 'kept' items (-1:
   all), its object's known fields. */
EXTERNFN void
psyco_vshare_kind(source_virtual_t *shared, source_virtual_t *plain,
                  compute_fn_t make, int kept);
/* v's kind has a shared form, or v is in one */
EXTERNFN bool
psyco_vshareable(vinfo_t *v);
EXTERNFN bool
psyco_vshared(vinfo_t *v);
EXTERNFN void
psyco_vshare(vinfo_t *v, vinfo_t *vaddr, int index);
/* shared v's word address; its index, or -1 if not known here; its index
   set to 'index' for a call it is passed on into, the old one given */
EXTERNFN vinfo_t *
psyco_vshared_word(vinfo_t *v);
EXTERNFN int
psyco_vshared_index(vinfo_t *v);
EXTERNFN int
psyco_vshared_reindex(vinfo_t *v, int index);
/* how many of virtual v's items are its own, not a shared value's word
   address and index */
EXTERNFN int
psyco_virtual_items(vinfo_t *v);
EXTERNFN void
psyco_vunshare(PsycoObject *po, vinfo_t *v, vinfo_t *vword);
/* the object of identity word 'word', which becomes 'built' if it is still
   empty; a new reference */
EXTERNFN PyObject *
psyco_vshare_object(PyObject **word, PyObject *built);
/* the address of shared v's identity word, or NULL for one not shared */
EXTERNFN vinfo_t *
PsycoInstance_SharedWord(vinfo_t *v);
EXTERNFN bool
PsycoInstance_Shareable(vinfo_t *v);
EXTERNFN void
PsycoInstance_Share(vinfo_t *v, vinfo_t *vaddr);
EXTERNFN long
PsycoInstance_ShareWritten(PsycoObject *po, vinfo_t *v, int index);
EXTERNFN void
PsycoInstance_Unshare(PsycoObject *po, vinfo_t *v);
EXTERNFN vinfo_t *
PsycoInstance_WordOwned(int word);
EXTERNFN bool
PsycoInstance_Take(PsycoObject *po, vinfo_t *v, int word, long saved,
                   vinfo_t *written);
/* entry s of shared shaped dict v written by this frame, kept in its
   values for the frame's return to give back, as a store into a slot of
   a shared instance is */
EXTERNFN void
PsycoInstance_FieldWritten(PsycoObject *po, vinfo_t *v, int s);
/* shared shaped dict v made compact as 'block', owned, as a shared
   instance is (pobject.c:word_takes): 1 where its word takes the block,
   for v to become it; 0 where v was made real from the block another
   frame of the call gave the word first, 'block' dropped; -1 on an
   error */
EXTERNFN int
PsycoInstance_WordTakes(PsycoObject *po, vinfo_t *v, vinfo_t *block);
/* at the end of an instruction, the instances it took back compact after
   a call may have their layouts promoted again (pobject.c:iCOMPACT_TAKEN) */
EXTERNFN void
PsycoInstance_TakenSettle(PsycoObject *po);
/* For the shared instances a frame wrote (pycheader.h:INDEX_LOC_SHARED's
   'holder', or NULL), at its return. PsycoInstance_Writes: what it wrote
   into them, for its return context, in *out: NULL if nothing, else a
   value whose item i is NULL where the holder's i-th has no writes, else
   one whose item s is the value written into slot s, or NULL; 1 if
   anything was written, 0 if not, -1 on an error. Values written that
   hold virtual instances are made compact first.
   PsycoInstance_WritesCompact: each written one made compact through its
   word instead, where the return can't carry the writes (an error, a
   return as an object); false on an error. */
EXTERNFN int
PsycoInstance_Writes(PsycoObject *po, vinfo_t *holder, vinfo_t **out);
/* A virtual instance returned from a compiled call that isn't inlined
   goes back in its parts (x64/iencoding.c:vr_walk). One the call shares
   goes back as itself: PsycoInstance_SharedIndex gives its index among
   the instances the call shares (psyfunc.c:share_instances), -1 for one
   not shared. Another, where PsycoInstance_Shareable, goes back as its
   item i says (PsycoInstance_ReturnedItem): dropped, as it is (a known
   constant), or as a field holding an object; the caller's copy is the
   instance, as nothing has seen it. */
#define LE_INSTANCE_ITEM_NONE 0
#define LE_INSTANCE_ITEM_KNOWN 1
#define LE_INSTANCE_ITEM_FIELD 2
EXTERNFN int
PsycoInstance_SharedIndex(vinfo_t *v);
EXTERNFN int
PsycoInstance_ReturnedItem(int i);
/* Before virtual instance v goes back in its parts: each field holding
   an int constant CPython caches, or a float constant, made a virtual
   one of its word, as a store into a slot keeps it (pobject.c:
   slot_kind), so that the caller's copy keeps it as a number; false on
   an error */
EXTERNFN bool
PsycoInstance_ReturnFields(PsycoObject *po, vinfo_t *v);
EXTERNFN bool
PsycoInstance_WritesCompact(PsycoObject *po, vinfo_t *holder);
/* the names of virtual or compact instance v's attributes, in the order
   its dict would hold them, a new tuple in *names: 1; 0 where v isn't one
   (or C code made it real); -1 on an error */
EXTERNFN int
PsycoInstance_AttrNames(PsycoObject *po, vinfo_t *v, PyObject **names);
/* PsycoInstance_HasCompact: whether v is or holds a compact instance */
EXTERNFN bool
PsycoInstance_HasCompact(vinfo_t *v);
/* PsycoInstance_AfterCall: after a call that may run Python, made with
   compact instances in the frame and in 'args' (or NULL), each that the
   call made real is made real in the frame, its class forgotten; false
   on an error. A generator's block is checked only in code a hand-off's
   replay compiled (pycheader.h: handing_off), as making one real hands
   its holders to ceval (Python/frames.c:le_holders_hand_off).
   PsycoInstance_AfterPause:
   the same after a body's resume, generators' blocks included. */
EXTERNFN bool
PsycoInstance_AfterCall(PsycoObject *po, vinfo_array_t *args);
EXTERNFN bool
PsycoInstance_AfterPause(PsycoObject *po);
EXTERNFN int
le_instance_fill(PyObject *obj, Py_ssize_t s, PyObject *value);
/* whether le_instance_fill puts an instance of tp's attributes into a
   dict, which CPython makes at the first, rather than into its values or
   members. le_instance_in_members: whether it puts them into the members
   __slots__ gave the class, which keep no order. le_instance_members: how
   many of its first slots are members __slots__ gave it, where it has a
   dict too. */
EXTERNFN bool
le_instance_fills_dict(PyTypeObject *tp);
EXTERNFN bool
le_instance_in_members(PyTypeObject *tp);
EXTERNFN int
le_instance_members(PyTypeObject *tp);
/* At a return of v: every virtual instance in v made compact, as a
   call's arguments are (PsycoInstance_MakeCompact), so that a compiled
   caller is given the blocks; 1, 0 or -1 likewise. */
EXTERNFN int
PsycoInstance_ReturnCompact(PsycoObject *po, vinfo_t *v);

/* whether the values in 'a' hold a compact or virtual instance: an
   inlined frame given one shares its caller's region */
EXTERNFN bool
PsycoInstance_Shared(vinfo_array_t *a);

/* Compact blocks of other types, made by their own files (plistobject.c)
   or here (tuples): held as compact instances are, with the type known or
   read from the layout. The parts below iCOMPACT_BLOCK are never set, so
   a field read of the type's own (a list's or a tuple's size) finds none
   and makes the block real. A tuple's item fields overlap the compact
   parts: they are read only past a read of its size, or by
   ptupleobject.c, which knows compact tuples.
   PsycoCompact_Become: virtual v becomes the compact one of the run-time
   'block' (taken), of 'layout', whose reference the frame owns.
   PsycoCompact_Check: before an access to compact v's block, the check that C
   code hasn't made it real, as for an instance's slot: 1 (*pl its layout,
   where pl isn't NULL), 0 where it has and v is now real, or -1 to promote or
   on an error. PsycoCompact_Layout: v's layout as last checked, promoted, with
   no check: 1, 0 where too many were seen there, -1 as above.
   PsycoCompact_Settle: virtual
   v made compact where it is a tuple of a length a layout has (a tuple
   of length 1 to LE_LAYOUT_SLOTS_MAX), else real; false on an error.
   PsycoCompact_RawKind: the raw kind v is kept in, LE_SLOT_INT (an int
   that fits a word, a real one of one digit) or LE_SLOT_FLOAT, its word a
   new reference in *pw, or LE_SLOT_OBJECT (*pw NULL) for any other value, a
   NaN included: a NaN is found by identity in a container, which only an
   object keeps; -1 on an error. PsycoCompact_RawValue: the virtual int or
   float of raw word w (consumed) of that kind, which `is` compares by value.
   PsycoCompact_Value: what a block's word w (never 0) holds: a real object,
   a new reference, or a compact block borrowed from the block word
   'lender' (PsycoCompact_Lend). PsycoCompact_LenderOf: the block word that
   lends what is read from compact instance 'holder': its own lender where
   it is borrowed, as only that keeps the holder alive, else its block
   word. PsycoCompact_Word: the word a block stores
   for v, v made ready first (PsycoCompact_Ready); a
   compact block's is tagged, and the store counts it (PsycoCompact_Link),
   a real object's is v, whose reference the store then
   takes (consume_reference); NULL on an error. PsycoCompact_Ready: v made
   compact where it is virtual, real where it can't be; false on an error.
   Making one value real may make real a compact one ready before it, so a
   block of several values reads their words once all are ready.
   PsycoCompact_Link: that count, in compiled code, of compact block word
   w (tagged); false on an error. */
#define iCOMPACT_BLOCK (iOB_TYPE + 3)
/* a compact list's block's words (compact.h:le_compact_list_t) */
#define CLIST_word FMUT(DEF_ARRAY(long, 0))
#define CLIST_SIZE offsetof(le_compact_list_t, size)
#define CLIST_ALLOCATED offsetof(le_compact_list_t, allocated)
#define CLIST_ITEMS offsetof(le_compact_list_t, items)
#define iCOMPACT_LAYOUT (iOB_TYPE + 4)
#define iCOMPACT_LENDER (iOB_TYPE + 5)
/* The storage engine in compiled code: the one way compiled code reads a
   compact value's parts, whatever its type (compact.h:le_storage_t).
   psyco_form: whether v is virtual, compact or real, as the compiler
   knows it now. For a compact 'holder' of layout l, just after its check
   (PsycoCompact_Check): PsycoBlock_GetSlot, slot s of its fixed part, in its
   kind (a raw int or float a virtual of its word), or COMPACT_UNSET
   ((vinfo_t *)1) where it isn't set; PsycoBlock_Size, how many items it has
   (a tuple's slots, a list's variable part), a new reference;
   PsycoBlock_GetItem, item i of them, i in their bounds. psyco_item: the
   check, the bounds (an IndexError of message 'range' outside them) and
   item i, or PSYCO_ITEM_REAL where C code made the holder real, which it
   now is, for the caller's real path. Each a new reference, NULL on an
   error. PsycoBlock_SetSlot: v stored into slot s of the fixed part of
   compact instance 'holder', of layout l, just after its check, in the
   slot's kind, else as its own kind into an unset slot, else as an object
   (each a move to the layout with the slot so), its old word let go;
   false on an error. PsycoBlock_SetItem: item i of compact list 'holder' =
   v, or v appended where i is NULL, the variable part grown by CPython's
   rule: v made ready (PsycoCompact_Ready) before the check, as that may
   run code; then the check and the bounds (an IndexError of message
   'range' outside them), the list widened to v's kind where its items
   are of another, and the old item let go. VINFO_OK, PSYCO_ITEM_REAL
   where C code made the holder real, which it now is, for the caller's
   real path, or NULL on an error. Each store takes v's reference as
   consume_reference does: the frame's own where this is v's last use. */
/* psyco_slot_of: the slot of attribute name or dict key 'key' in 'holder'
   from the keys of its layout l (a compact dict's), or its class's (a
   compact instance's), l as just checked, or, with l NULL, of virtual
   holder's (a shaped dict's keys, a virtual instance's class's): a
   compile-time int where key is a constant, an exact str or int, -1 where the
   layout has no slot for it; for a dict's key known only at run time, the
   lookup at run time (le_shape_find). NULL on an error. le_shape_find: the
   entry of 'key' in a dict's keys 'keys', -1 where they have none, or -2
   where key is no exact str or int, which only CPython's own lookup may
   compare. */
EXTERNFN vinfo_t *
psyco_slot_of(PsycoObject *po, vinfo_t *holder, le_layout_t *l, vinfo_t *key);
EXTERNFN long
le_shape_find(PyObject *keys, PyObject *key);
typedef enum { PSYCO_VIRTUAL, PSYCO_COMPACT, PSYCO_REAL } psyco_form_t;
#define PSYCO_ITEM_REAL ((vinfo_t *)2)
EXTERNFN psyco_form_t
psyco_form(vinfo_t *v);
EXTERNFN vinfo_t *
PsycoBlock_GetSlot(PsycoObject *po, vinfo_t *holder, le_layout_t *l, int s);
EXTERNFN vinfo_t *
PsycoBlock_Size(PsycoObject *po, vinfo_t *holder, le_layout_t *l);
EXTERNFN vinfo_t *
PsycoBlock_GetItem(PsycoObject *po, vinfo_t *holder, le_layout_t *l,
                   vinfo_t *i);
EXTERNFN vinfo_t *
psyco_item(PsycoObject *po, vinfo_t *holder, vinfo_t *i, const char *range);
EXTERNFN bool
PsycoBlock_SetSlot(PsycoObject *po, vinfo_t *holder, le_layout_t *l, int s,
                   vinfo_t *v);
EXTERNFN vinfo_t *
PsycoBlock_SetItem(PsycoObject *po, vinfo_t *holder, vinfo_t *i, vinfo_t *v,
                   const char *range);
/* psyco_take_back: moving back (plans' section 6) of v, which the caller
   knows dies at this instruction, or that nothing outside compiled code has
   seen: where the frame alone holds it (its own reference, and a count of
   one at run time), a virtual of its parts, each with the reference v held,
   and v's memory freed without letting go of them; else v unchanged. Taken
   back: a real tuple whose length and items the compiler knows, and a
   compact tuple. A compact instance of a heap class need not die here: it
   becomes a virtual instance in place, its block kept as its home, which
   it is written back into as it becomes compact again, so its id never
   changes, and which is freed after its fields where it dies virtual; a
   block found held elsewhere is not tested again on that path. A new
   reference; NULL on an error. */
EXTERNFN vinfo_t *
psyco_take_back(PsycoObject *po, vinfo_t *v);
/* le_slot_take_back: the word at 'offset' in block 'block', a real object
   made compact in its place first where compiled code alone holds it
   (its holder's reference its only one): the block's word, tagged, at
   the same id */
EXTERNFN uintptr_t
le_slot_take_back(char *block, long offset);
/* PsycoCompact_New: a new compact instance of the run-time 'block'
   (taken) of 'layout', made by the frame, as PsycoCompact_Become leaves
   one */
EXTERNFN vinfo_t *
PsycoCompact_New(PsycoObject *po, vinfo_t *block, le_layout_t *layout);
EXTERNFN void
PsycoCompact_Become(PsycoObject *po, vinfo_t *v, vinfo_t *block,
                    le_layout_t *layout);
EXTERNFN int
PsycoCompact_Check(PsycoObject *po, vinfo_t *v, le_layout_t **pl);
EXTERNFN int
PsycoCompact_Layout(PsycoObject *po, vinfo_t *v, le_layout_t **pl);
/* compact v, of a known layout its class has deprecated, moved to its
   class's current one (compact.h:le_block_current), its head not trusted;
   false on an error.
   PsycoCompact_KnownLayout: what compact v's known layout, one of a
   class's, is in its class's current formats; NULL where v isn't compact
   or has no such layout known. */
EXTERNFN bool
PsycoCompact_Current(PsycoObject *po, vinfo_t *v);
EXTERNFN le_layout_t *
PsycoCompact_KnownLayout(vinfo_t *v);
EXTERNFN bool
PsycoCompact_Settle(PsycoObject *po, vinfo_t *v);
/* PsycoCompact_Settle at a loop head, past the last place a replay can
   stop, where no run-time condition may be emitted */
EXTERNFN bool
PsycoCompact_SettleAtHead(PsycoObject *po, vinfo_t *v);
EXTERNFN int
PsycoCompact_RawKind(PsycoObject *po, vinfo_t *v, vinfo_t **pw);
EXTERNFN vinfo_t *
PsycoCompact_RawValue(vinfo_t *w, int kind);
/* PsycoCompact_DictFormat: the format (LE_SLOT_...) a compact dict keeps
   value v in, as a tuple keeps its items (a NaN an object), its word a
   new reference in *pw where it has one, else NULL; -1 on an error.
   PsycoCompact_LayoutChanged: compact v's head, which C code may have
   changed, read again where it is next checked; false on an error. */
/* PsycoCompact_HeadNow: compact v's head read now, for a site whose
   layout is run-time and not promoted (too many seen there): 1, *phead
   the layout (run-time, a new reference); 0 where C code made the block
   real, v now real; -1 on an error */
EXTERNFN int
PsycoCompact_HeadNow(PsycoObject *po, vinfo_t *v, vinfo_t **phead);
EXTERNFN int
PsycoCompact_DictFormat(PsycoObject *po, vinfo_t *v, vinfo_t **pw);
EXTERNFN bool
PsycoCompact_LayoutChanged(PsycoObject *po, vinfo_t *v);
/* the value of word w of kind 'kind' (LE_SLOT_..., set) read from compact
   'holder', w consumed (may be NULL for None, True and False, which use
   none):
   that constant, a raw int's, float's or bool's virtual, or an object word's
   value, lent by the holder's lender (PsycoCompact_Value), a link's
   (LE_SLOT_LINK) with no tag test, a link or None's (LE_SLOT_LINK_OR_NONE)
   as one (psyco_link_or_none) */
EXTERNFN vinfo_t *
PsycoCompact_KindValue(PsycoObject *po, vinfo_t *holder, int kind, vinfo_t *w);
EXTERNFN vinfo_t *
PsycoCompact_LenderOf(vinfo_t *holder);
/* whether compact instance 'v' is borrowed with no lender: given by the
   caller, which keeps it while the frame runs */
static inline bool
PsycoCompact_Given(vinfo_t *v)
{
    return PsycoInstance_IsCompact(v) &&
           (v->array->count <= iCOMPACT_LENDER ||
            v->array->items[iCOMPACT_LENDER] == NULL);
}
EXTERNFN vinfo_t *
PsycoCompact_Value(PsycoObject *po, vinfo_t *w, vinfo_t *lender);
/* the same for a word whose reference the frame takes over, w holding
   none of its own */
EXTERNFN vinfo_t *
PsycoCompact_ValueTaken(PsycoObject *po, vinfo_t *w);
/* PsycoCompact_BecomeWord: virtual v becomes the value of run-time word
   w (consumed), a real object or a block, tagged, of type tp, whose
   reference the frame takes, which a C call just gave: real, or compact;
   false on an error */
EXTERNFN bool
PsycoCompact_BecomeWord(PsycoObject *po, vinfo_t *v, vinfo_t *w,
                        PyTypeObject *tp);
/* PsycoStr_Face: where v is a str block (compact, of type str), its
   borrowed face (compact.h:LE_STR_FACE), a run-time str holding no
   reference, read in place while v lives and given only to code that
   keeps nothing; else v. A new reference; NULL on an error. */
EXTERNFN vinfo_t *
PsycoStr_Face(PsycoObject *po, vinfo_t *v);
/* PsycoCompact_ReadyKey: PsycoCompact_Ready for a key that C code
   compares and keeps (a compact dict's or set's): a str block made real
   too; false on an error */
EXTERNFN bool
PsycoCompact_ReadyKey(PsycoObject *po, vinfo_t *v);
/* PsycoCompact_WordReturned: the value of word w (borrowed), a new reference
   a C function returned: a real object, or a block, taken as
   PsycoCompact_Returned takes one */
EXTERNFN vinfo_t *
PsycoCompact_WordReturned(PsycoObject *po, vinfo_t *w);
/* PsycoCompact_OfBlock: the compact instance of run-time 'block' (consumed),
   a block's address, not made real, borrowed from a weak cell, given a
   count, and so a new reference, its layout read at run time */
EXTERNFN vinfo_t *
PsycoCompact_OfBlock(PsycoObject *po, vinfo_t *block);
/* PsycoCompact_Returned: the same for a block a compiled callee returned
   in its block context (returns.h), whose count the frame takes over, or
   its real object where C code made it real. Its layout and class are
   read at run time; until this instruction ends, a use that needs the
   layout makes it real instead (iCOMPACT_TAKEN), as promoting would run
   the call again. */
EXTERNFN vinfo_t *
PsycoCompact_Returned(PsycoObject *po, vinfo_t *block);
EXTERNFN bool
PsycoCompact_Ready(PsycoObject *po, vinfo_t *v);
/* item i of virtual v, about to be made compact, put in the form its
   block stores it (ptupleobject.h:PsycoTuple_StoredForm); borrowed */
EXTERNFN vinfo_t *
PsycoCompact_StoredItem(PsycoObject *po, vinfo_t *v, int i);
EXTERNFN vinfo_t *
PsycoCompact_Word(PsycoObject *po, vinfo_t *v);
EXTERNFN bool
PsycoCompact_Link(PsycoObject *po, vinfo_t *w);
/* Counts in compiled code (compact.h). PsycoCompact_Owned: run-time
   'block' is a block's word (le_block_type) whose reference the frame
   owns. PsycoCompact_Lend: compact instance v's block borrowed, from
   block word 'lender' (NULL: borrowed from a caller, which keeps it for
   the call), which is kept while v is. PsycoCompact_OwnBorrowed: every
   compact instance the frame and 'extra' (or NULL) hold borrowed from a
   lender owned, as anything that could drop the lender runs next: a call
   that may run Python, a store into a block, a block made real, a merge
   point; false on an error. */
EXTERNFN void
PsycoCompact_Owned(PsycoObject *po, vinfo_t *block);
/* run-time 'block', a block's word the frame borrows, given a count of the
   frame's own */
EXTERNFN void
PsycoCompact_Count(PsycoObject *po, vinfo_t *block);
/* What compiled code knows a block's word by: the type a run-time value
   holding a block's address has, so that Psyco's reference calls count
   the block (x64/ipyencoding.h:psyco_incref_rt). Never a real object's
   type. */
EXTERNVAR PyTypeObject le_block_type;
EXTERNFN void
PsycoCompact_Lend(vinfo_t *v, vinfo_t *lender);
EXTERNFN bool
PsycoCompact_OwnBorrowed(PsycoObject *po, vinfo_array_t *extra);
/* PsycoCompact_AnyBorrowed: whether the frame holds a compact instance
   borrowed from a lender, as PsycoCompact_OwnBorrowed would own.
   PsycoCompact_RawBlock: compact v's block word where its layout, as last
   checked, holds no reference (compact.h:le_layout_t 'raw'), else NULL:
   its free runs no Python. psyco_raw_block_word: the block word being
   released with such a value (vcompiler.c:vinfo_release), else NULL. */
EXTERNFN bool
PsycoCompact_AnyBorrowed(PsycoObject *po);
EXTERNFN vinfo_t *
PsycoCompact_RawBlock(vinfo_t *v);
EXTERNVAR vinfo_t *psyco_raw_block_word;
/* PsycoCompact_GenBlock: compact v's block word where it is a generator's
   of a layout known here, '*layout' then that layout, else NULL.
   psyco_gen_block_word: the block word being released with such a value
   (vcompiler.c:vinfo_release), else NULL, its layout
   psyco_gen_block_layout. */
EXTERNFN vinfo_t *
PsycoCompact_GenBlock(vinfo_t *v, le_layout_t **layout);
EXTERNVAR vinfo_t *psyco_gen_block_word;
EXTERNVAR le_layout_t *psyco_gen_block_layout;
/* whether the frame holds a compact instance borrowed from a lender, which
   PsycoCompact_OwnBorrowed would own */
EXTERNFN bool
PsycoCompact_Borrows(PsycoObject *po);

/* A number written over the one it replaces. PsycoObject_Reusable:
   whether v is a virtual exact float or int of a run-time value.
   PsycoObject_ComputeOver: v made real, as compute_vinfo does, to be
   stored where run-time 'old' is (NULL at run time where a slot is
   unset), whose reference the caller lets go of straight after; where v
   is reusable and old, at run time, an object of v's exact type that
   nothing else holds and that can take the value, the value is written
   into old, which is then v, its count one more (x64/ipyencoding.c:
   psyco_float_from_double, psyco_long_from_word), so id() stays old's.
   Everything the frame borrows that old could be must be owned first
   (PsycoList_OwnItems). */
EXTERNFN bool
PsycoObject_Reusable(vinfo_t *v);
EXTERNFN bool
PsycoObject_ComputeOver(PsycoObject *po, vinfo_t *v, vinfo_t *old);

/* A real list's item read borrowed (plistobject.c:plist_item): a run-time
   value with no reference of its own whose array holds, at
   iBORROWED_FROM, the list it was read from, which stays while the item
   is borrowed. It is owned wherever a compact instance borrowed from a
   lender is (PsycoCompact_OwnBorrowed), and before anything else that
   could change a real list: any C call (codegen.c:generic_call) and a
   store into a list (PsycoList_OwnItems). The index is past any field's:
   psyco_internal_getfld neither reads nor caches a run-time value's field
   there. PsycoItem_Lend: run-time 'item', read with no reference, made
   so, borrowed from 'list'. PsycoItem_Own: borrowed item v owned, its
   list let go and its array left as long as its other facts.
   PsycoList_OwnItems: every such item the frame holds owned. */
#define iBORROWED_FROM (FIELD_RESERVED_INDEX - 1)
static inline bool
PsycoItem_Borrowed(vinfo_t *v)
{
    return is_runtime(v->source) && v->array->count > iBORROWED_FROM &&
           v->array->items[iBORROWED_FROM] != NULL;
}
EXTERNFN void
PsycoItem_Lend(PsycoObject *po, vinfo_t *item, vinfo_t *list);
EXTERNFN void
PsycoItem_Own(PsycoObject *po, vinfo_t *v);
EXTERNFN void
PsycoList_OwnItems(PsycoObject *po);

/* A link or None (pobject.c:psyco_link_or_none): what a read of a slot of
   format LE_SLOT_LINK_OR_NONE gives, a compact block or None, not known
   until tested. Its part iCOMPACT_BLOCK is the block's word, NULL for None
   (le_block_type, RunTime_MaybeNull), borrowed from iCOMPACT_LENDER as a
   compact instance's is, or owned. Moved, stored in a local and joined at
   a merge point as it is; anything that needs more than that tests it
   (PsycoCompact_LinkResolve), and code that doesn't know it makes it real.
   PsycoCompact_IsLink: whether v is one. PsycoCompact_LinkResolve: v
   tested at run time and, on each path, made the compact instance or the
   constant None it is there, in place; nothing where v is no link or
   None; false on an error. psyco_block_word: the block word of a compact
   instance or of a link or None, else NULL. */
EXTERNVAR source_virtual_t psyco_link_or_none;
EXTERNFN bool
PsycoCompact_IsLink(vinfo_t *v);
EXTERNFN bool
PsycoCompact_LinkResolve(PsycoObject *po, vinfo_t *v);
EXTERNFN vinfo_t *
psyco_block_word(vinfo_t *v);

/* the condition that a is b, without making a virtual or compact instance
   real; CC_ERROR on an error */
EXTERNFN condition_code_t
PsycoObject_Is(PsycoObject *po, vinfo_t *a, vinfo_t *b);

#endif /* _PSY_OBJECT_H */
