/***************************************************************/
/***                 Global Psyco definitions                ***/
/***************************************************************/

#ifndef _PSYCO_H
#define _PSYCO_H

#include <Python.h>
#include <structmember.h> /* for offsetof() */
#include <stdint.h>
/* C's own bool, which CPython's internal headers give too: a function
   returning one must read the same in every file */
#include <stdbool.h>
/* the LE_HAS_ features of the CPython source built for */
#include "le_features_gen.h"
/* the messages (LE_MSG_) of the interpreter built for, from
   tools/features/strings.py */
#include "le_strings_gen.h"

/* a cyclic collection can run inside any allocation of a gc object,
   where CPython doesn't leave it for the eval breaker */
#define LE_GC_IN_ALLOCATION \
    (!LE_HAS_TSTATE_EVAL_BREAKER && !LE_HAS_EVAL_BREAKER_GC)

/* the offsets of the CPython fields that hand-written emitted code reads,
   LE_OFS_<struct>__<field>, each checked at compile time for the width
   and kind that code reads, and private structs of CPython's */
#include <stddef.h>

#if LE_HAS_REFCOUNT_32
#define LE_OFS_PyObject__ob_refcnt offsetof(PyObject, ob_refcnt)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyObject *)0)->ob_refcnt), uint32_t),
               "LeJIT: PyObject.ob_refcnt is not uint32_t");
_Static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 4,
               "LeJIT: PyObject.ob_refcnt: LeJIT reads 4 bytes");
_Static_assert(__builtin_classify_type(((PyObject *)0)->ob_refcnt) == 1,
               "LeJIT: PyObject.ob_refcnt: LeJIT reads it as an integer");
_Static_assert(((__typeof__(((PyObject *)0)->ob_refcnt))-1 < 0) == 0,
               "LeJIT: PyObject.ob_refcnt: LeJIT reads it as unsigned");
#else
#define LE_OFS_PyObject__ob_refcnt offsetof(PyObject, ob_refcnt)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyObject *)0)->ob_refcnt), Py_ssize_t),
               "LeJIT: PyObject.ob_refcnt is not Py_ssize_t");
_Static_assert(sizeof(((PyObject *)0)->ob_refcnt) == 8,
               "LeJIT: PyObject.ob_refcnt: LeJIT reads 8 bytes");
_Static_assert(__builtin_classify_type(((PyObject *)0)->ob_refcnt) == 1,
               "LeJIT: PyObject.ob_refcnt: LeJIT reads it as an integer");
_Static_assert(((__typeof__(((PyObject *)0)->ob_refcnt))-1 < 0) == 1,
               "LeJIT: PyObject.ob_refcnt: LeJIT reads it as signed");
#endif
#define LE_OFS_PyObject__ob_type offsetof(PyObject, ob_type)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyObject *)0)->ob_type), struct _typeobject *),
               "LeJIT: PyObject.ob_type is not struct _typeobject *");
_Static_assert(sizeof(((PyObject *)0)->ob_type) == 8,
               "LeJIT: PyObject.ob_type: LeJIT reads 8 bytes");
_Static_assert(__builtin_classify_type(((PyObject *)0)->ob_type) == 5,
               "LeJIT: PyObject.ob_type: LeJIT reads it as a pointer");

#define LE_OFS_PyTypeObject__tp_dealloc offsetof(PyTypeObject, tp_dealloc)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyTypeObject *)0)->tp_dealloc), destructor),
               "LeJIT: PyTypeObject.tp_dealloc is not destructor");
_Static_assert(sizeof(((PyTypeObject *)0)->tp_dealloc) == 8,
               "LeJIT: PyTypeObject.tp_dealloc: LeJIT reads 8 bytes");
_Static_assert(__builtin_classify_type(((PyTypeObject *)0)->tp_dealloc) == 5,
               "LeJIT: PyTypeObject.tp_dealloc: LeJIT reads it as a pointer");
#define LE_OFS_PyTypeObject__tp_flags offsetof(PyTypeObject, tp_flags)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyTypeObject *)0)->tp_flags), unsigned long),
               "LeJIT: PyTypeObject.tp_flags is not unsigned long");
_Static_assert(sizeof(((PyTypeObject *)0)->tp_flags) == 8,
               "LeJIT: PyTypeObject.tp_flags: LeJIT reads 8 bytes");
_Static_assert(__builtin_classify_type(((PyTypeObject *)0)->tp_flags) == 1,
               "LeJIT: PyTypeObject.tp_flags: LeJIT reads it as an integer");
_Static_assert(((__typeof__(((PyTypeObject *)0)->tp_flags))-1 < 0) == 0,
               "LeJIT: PyTypeObject.tp_flags: LeJIT reads it as unsigned");
#define LE_OFS_PyTypeObject__tp_version_tag \
    offsetof(PyTypeObject, tp_version_tag)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyTypeObject *)0)->tp_version_tag),
                   unsigned int),
               "LeJIT: PyTypeObject.tp_version_tag is not unsigned int");
_Static_assert(sizeof(((PyTypeObject *)0)->tp_version_tag) == 4,
               "LeJIT: PyTypeObject.tp_version_tag: LeJIT reads 4 bytes");
_Static_assert(
    __builtin_classify_type(((PyTypeObject *)0)->tp_version_tag) == 1,
    "LeJIT: PyTypeObject.tp_version_tag: LeJIT reads it as an integer");
_Static_assert(
    ((__typeof__(((PyTypeObject *)0)->tp_version_tag))-1 < 0) == 0,
    "LeJIT: PyTypeObject.tp_version_tag: LeJIT reads it as unsigned");

#if LE_HAS_LONG_VALUE
/* the digits are long_value's; its lv_tag, where ob_size was, holds the
   digit count and the sign as flags (plongobject.h:LONG_lv_tag) */
#define LE_PyLongObject_digits long_value.ob_digit
/* an int's signed digit count, as ob_size was */
static inline Py_ssize_t
le_long_size(PyObject *o)
{
    uintptr_t tag = ((PyLongObject *)o)->long_value.lv_tag;
    return (Py_ssize_t)(1 - (tag & 3)) * (Py_ssize_t)(tag >> 3);
}
#else
#define LE_PyLongObject_digits ob_digit
#define le_long_size(o) Py_SIZE(o)
#endif
#define LE_OFS_PyLongObject__ob_digit \
    offsetof(PyLongObject, LE_PyLongObject_digits)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyLongObject *)0)->LE_PyLongObject_digits),
                   digit[1]),
               "LeJIT: PyLongObject.ob_digit is not digit[1]");
_Static_assert(sizeof(((PyLongObject *)0)->LE_PyLongObject_digits[0]) == 4,
               "LeJIT: PyLongObject.ob_digit: LeJIT reads 4 bytes");
_Static_assert(__builtin_classify_type(
                   ((PyLongObject *)0)->LE_PyLongObject_digits[0]) == 1,
               "LeJIT: PyLongObject.ob_digit: LeJIT reads it as an integer");
_Static_assert(
    ((__typeof__(((PyLongObject *)0)->LE_PyLongObject_digits[0]))-1 < 0) == 0,
    "LeJIT: PyLongObject.ob_digit: LeJIT reads it as unsigned");

#define LE_OFS_PyDictObject__ma_used offsetof(PyDictObject, ma_used)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyDictObject *)0)->ma_used), Py_ssize_t),
               "LeJIT: PyDictObject.ma_used is not Py_ssize_t");
_Static_assert(sizeof(((PyDictObject *)0)->ma_used) == 8,
               "LeJIT: PyDictObject.ma_used: LeJIT reads 8 bytes");
/* a dict's version tag, whose low 8 bits say which watchers watch it where
   LE_HAS_DICT_WATCHER_BITS. A dict with no version tag has the watcher
   bits alone, in _ma_watcher_tag: nothing tells its changes, so no code
   is compiled (mergepoints.c:_build_merge_points). */
#if LE_HAS_DICT_VERSION_TAG
#define LE_DICT_TAG_FIELD ma_version_tag
#else
#define LE_DICT_TAG_FIELD _ma_watcher_tag
#endif
#define LE_OFS_PyDictObject__ma_version_tag \
    offsetof(PyDictObject, LE_DICT_TAG_FIELD)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyDictObject *)0)->LE_DICT_TAG_FIELD),
                   uint64_t),
               "LeJIT: PyDictObject.ma_version_tag is not uint64_t");
_Static_assert(sizeof(((PyDictObject *)0)->LE_DICT_TAG_FIELD) == 8,
               "LeJIT: PyDictObject.ma_version_tag: LeJIT reads 8 bytes");
_Static_assert(
    __builtin_classify_type(((PyDictObject *)0)->LE_DICT_TAG_FIELD) == 1,
    "LeJIT: PyDictObject.ma_version_tag: LeJIT reads it as an integer");
_Static_assert(
    ((__typeof__(((PyDictObject *)0)->LE_DICT_TAG_FIELD))-1 < 0) == 0,
    "LeJIT: PyDictObject.ma_version_tag: LeJIT reads it as unsigned");
#define LE_OFS_PyDictObject__ma_keys offsetof(PyDictObject, ma_keys)
_Static_assert(
    __builtin_types_compatible_p(__typeof__(((PyDictObject *)0)->ma_keys),
                                 PyDictKeysObject *),
    "LeJIT: PyDictObject.ma_keys is not PyDictKeysObject *");
_Static_assert(sizeof(((PyDictObject *)0)->ma_keys) == 8,
               "LeJIT: PyDictObject.ma_keys: LeJIT reads 8 bytes");
_Static_assert(__builtin_classify_type(((PyDictObject *)0)->ma_keys) == 5,
               "LeJIT: PyDictObject.ma_keys: LeJIT reads it as a pointer");
#define LE_OFS_PyDictObject__ma_values offsetof(PyDictObject, ma_values)
#if LE_HAS_DICT_VALUES_STRUCT
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyDictObject *)0)->ma_values), PyDictValues *),
               "LeJIT: PyDictObject.ma_values is not PyDictValues *");
/* a split dict's values: the PyDictValues' only field, its array */
#define le_dict_values(d) ((PyObject **)(d)->ma_values)
#else
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyDictObject *)0)->ma_values), PyObject **),
               "LeJIT: PyDictObject.ma_values is not PyObject **");
/* a split dict's values */
#define le_dict_values(d) ((d)->ma_values)
#endif
_Static_assert(sizeof(((PyDictObject *)0)->ma_values) == 8,
               "LeJIT: PyDictObject.ma_values: LeJIT reads 8 bytes");
_Static_assert(__builtin_classify_type(((PyDictObject *)0)->ma_values) == 5,
               "LeJIT: PyDictObject.ma_values: LeJIT reads it as a pointer");

#define LE_OFS_PyASCIIObject__hash offsetof(PyASCIIObject, hash)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyASCIIObject *)0)->hash), Py_hash_t),
               "LeJIT: PyASCIIObject.hash is not Py_hash_t");
_Static_assert(sizeof(((PyASCIIObject *)0)->hash) == 8,
               "LeJIT: PyASCIIObject.hash: LeJIT reads 8 bytes");
_Static_assert(__builtin_classify_type(((PyASCIIObject *)0)->hash) == 1,
               "LeJIT: PyASCIIObject.hash: LeJIT reads it as an integer");
_Static_assert(((__typeof__(((PyASCIIObject *)0)->hash))-1 < 0) == 1,
               "LeJIT: PyASCIIObject.hash: LeJIT reads it as signed");
#define LE_BIT_PyASCIIObject__state__interned 0x3
#define LE_BIT_PyASCIIObject__state__kind 0x1C
#define LE_BIT_PyASCIIObject__state__compact 0x20
#define LE_BIT_PyASCIIObject__state__ascii 0x40
#define LE_BIT_PyASCIIObject__state__ready 0x80

#define LE_OFS_PyFunctionObject__func_code \
    offsetof(PyFunctionObject, func_code)
_Static_assert(__builtin_types_compatible_p(
                   __typeof__(((PyFunctionObject *)0)->func_code), PyObject *),
               "LeJIT: PyFunctionObject.func_code is not PyObject *");
_Static_assert(sizeof(((PyFunctionObject *)0)->func_code) == 8,
               "LeJIT: PyFunctionObject.func_code: LeJIT reads 8 bytes");
_Static_assert(
    __builtin_classify_type(((PyFunctionObject *)0)->func_code) == 5,
    "LeJIT: PyFunctionObject.func_code: LeJIT reads it as a pointer");

typedef struct {
    PyObject_HEAD Py_ssize_t it_index;
    PyObject *it_seq;
} seqiterobject;

/* Objects/funcobject.c's classmethod and staticmethod */
typedef struct {
    PyObject_HEAD PyObject *callable;
    PyObject *dict;
} le_wrapped_callable;

typedef struct {
    PyObject_HEAD PyObject *start;
    PyObject *stop;
    PyObject *step;
    PyObject *length;
} rangeobject;

#if LE_HAS_RANGE_ITER_INDEX
typedef struct {
    PyObject_HEAD long index;
    long start;
    long step;
    long len;
} rangeiterobject;
#else
/* rangeiter_next moves start on and counts len down */
typedef struct {
    PyObject_HEAD long start;
    long step;
    long len;
} rangeiterobject;
#endif
#if LE_HAS_RANGE_ITER_INDEX
#endif

/* Objects/enumobject.c's reversedobject and Objects/listobject.c's
   listreviterobject: one layout */
typedef struct {
    PyObject_HEAD Py_ssize_t index;
    PyObject *seq; /* NULL once it has ended */
} reverseiterobject;

#if LE_HAS_DICT_KEYS_KIND
typedef enum {
    DICT_KEYS_GENERAL = 0,
    DICT_KEYS_UNICODE = 1,
    DICT_KEYS_SPLIT = 2
} DictKeysKind;
struct _dictkeysobject {
    Py_ssize_t dk_refcnt;
    uint8_t dk_log2_size;
    uint8_t dk_log2_index_bytes;
    uint8_t dk_kind;
    uint32_t dk_version;
    Py_ssize_t dk_usable;
    Py_ssize_t dk_nentries;
    char dk_indices[];
};
typedef struct _dictkeysobject le_dictkeys_t;
/* the entries of keys that aren't DICT_KEYS_GENERAL */
typedef struct {
    PyObject *me_key;
    PyObject *me_value;
} le_dictunicodeentry_t;
/* emitted code compares the two as one word (pobject.h:le_dict_shape) */
_Static_assert(offsetof(le_dictkeys_t, dk_kind) ==
                   offsetof(le_dictkeys_t, dk_log2_index_bytes) + 1,
               "LeJIT: PyDictKeysObject.dk_kind follows dk_log2_index_bytes");
#else
typedef Py_ssize_t (*dict_lookup_func)(PyDictObject *mp, PyObject *key,
                                       Py_hash_t hash, PyObject **value_addr);
struct _dictkeysobject {
    Py_ssize_t dk_refcnt;
    Py_ssize_t dk_size;
    dict_lookup_func dk_lookup;
    Py_ssize_t dk_usable;
    Py_ssize_t dk_nentries;
    char dk_indices[];
};
typedef struct _dictkeysobject le_dictkeys_t;

#endif

typedef struct {
    Py_hash_t me_hash;
    PyObject *me_key;
    PyObject *me_value;
} le_dictentry_t;
typedef le_dictentry_t PyDictKeyEntry;

typedef int8_t byte_t;
typedef int16_t word_t;
typedef int32_t dword_t;
typedef int64_t qword_t;
typedef qword_t stackitem_t;

/*****************************************************************/
/***   Various customizable parameters (use your compilers'    ***/
/***   option to override them, e.g. -DXXX=value in gcc)       ***/
/* set to 0 to disable all debugging checks and output */
#ifndef LE_TRACE
#define LE_TRACE 0
#endif

/* define to 1 to count code size per instruction */
#ifndef LE_CODESTATS
#define LE_CODESTATS 0
#endif

/* define to 1 for extra assert()'s */
#ifndef ALL_CHECKS
#define ALL_CHECKS 0
#endif

/* a counter only the tests read (lejit._core._stats): checked builds only */
#if ALL_CHECKS
#define LE_STAT(x) (x)
#else
#define LE_STAT(x) ((void)0)
#endif

/*****************************************************************/
/* Room in the code being written (codemanager.c). At each instruction a
   compile has at least BUFFER_MARGIN bytes before its limit, or it pauses
   there instead (pycompiler.c, vcompiler.c:psyco_compile): more than 128,
   because of how conditional jumps are emitted (pycompiler.c). Past the
   limit there are GUARANTEED_MINIMUM bytes more, for what is written
   before the next END_CODE, which then goes on in a new extent after a
   jump (codemanager.c:psyco_code_continue). So no block between
   BEGIN_CODE and END_CODE may write more than that, less the jump, from
   wherever it starts; checked builds assert it at every END_CODE, and a
   block that writes in a loop as long as its input makes room as it goes
   (CODE_ROOM_IN_BLOCK). */
#ifndef BUFFER_MARGIN
#define BUFFER_MARGIN 1024
#endif
#ifndef GUARANTEED_MINIMUM
#define GUARANTEED_MINIMUM 1024
#endif

#define EXTERNVAR extern
#define EXTERNFN
/* a function looked up by name from outside (setup.py builds with
   -fvisibility=hidden) */
#define LE_EXPORTED __attribute__((visibility("default")))
#define DEFINEVAR
#define DEFINEFN
#define INITIALIZATIONFN DEFINEFN

/* d[name], borrowed, or NULL; never leaves or reports an error. From 3.13
   PyDict_GetItemString and PySys_GetObject print a failure (running out of
   memory for the key) as unraisable, where plain CPython looks up nothing. */
EXTERNFN PyObject *
le_dict_item(PyObject *d, const char *name);
/* sys's dict, borrowed, or NULL if lejit._core couldn't take it */
EXTERNFN PyObject *
le_sys_dict(void);
/* sys.modules, borrowed, or NULL (with no exception) once finalisation has
   cleared it: PyImport_GetModuleDict is then a fatal error, and LeJIT
   compiles and collects while finalisers run */
EXTERNFN PyObject *
le_modules_dict(void);

#define psyco_assert(x) ((void)((x) || psyco_fatal_msg("assertion failed")))
#define psyco_fatal_msg(msg) psyco_fatal_error(msg, __FILE__, __LINE__)
EXTERNFN int
psyco_fatal_error(char *msg, char *filename, int lineno);

#if ALL_CHECKS
#define extra_assert(x) psyco_assert(x)
#else
#define extra_assert(x) (void)0 /* nothing */
#endif

/* Under AddressSanitizer, LeJIT's own allocators
   mark what they hold free as unaddressable, so that an access through a stale
   pointer is reported as malloc'd memory would be; and LeakSanitizer is
   told to scan executable memory, where stub and pause records point to
   what they hold (LE_LSAN_ROOT) */
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#include <sanitizer/lsan_interface.h>
#define LE_POISON(p, n) ASAN_POISON_MEMORY_REGION(p, n)
#define LE_UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION(p, n)
#define LE_LSAN_ROOT(p, n) __lsan_register_root_region(p, n)
#else
#define LE_POISON(p, n) ((void)0)
#define LE_UNPOISON(p, n) ((void)0)
#define LE_LSAN_ROOT(p, n) ((void)0)
#endif

#define PSY_INLINE __inline static

/* Room for 'need' items of 'elem' bytes in the array at '*items', which
   has room for '*cap': the room doubles, from 'first', until they fit.
   -1 if out of memory, leaving both as they were. */
PSY_INLINE int
le_grow_by(void *items, int *cap, long need, int first, size_t elem,
           void *(*realloc_fn)(void *, size_t))
{
    void *p;
    long n;
    if (need <= *cap)
        return 0;
    for (n = *cap ? *cap : first; n < need;) n *= 2;
    if (n > INT_MAX)
        return -1;
    memcpy(&p, items, sizeof p);
    p = realloc_fn(p, n * elem);
    if (p == NULL)
        return -1;
    memcpy(items, &p, sizeof p);
    *cap = (int)n;
    return 0;
}

PSY_INLINE int
le_grow(void *items, int *cap, long need, int first, size_t elem)
{
    return le_grow_by(items, cap, need, first, elem, PyMem_Realloc);
}

/* le_grow with the raw allocator, for memory freed without the GIL */
PSY_INLINE int
le_grow_raw(void *items, int *cap, long need, int first, size_t elem)
{
    return le_grow_by(items, cap, need, first, elem, PyMem_RawRealloc);
}

/* C API calls that some CPython versions lack: the function where
   libpython has it, else its public replacement */
#if LE_HAS_LOOKUP_ATTR_LINKABLE
#define le_lookup_attr _PyObject_LookupAttr
#else
#define le_lookup_attr PyObject_GetOptionalAttr
#endif
#if LE_HAS_PRIVATE_IS_FINALIZING_LINKABLE
#define le_is_finalizing _Py_IsFinalizing
#else
#define le_is_finalizing Py_IsFinalizing
#endif
#if LE_HAS_HASH_BYTES_LINKABLE
/* some versions declare it only in an internal header */
PyAPI_FUNC(Py_hash_t) _Py_HashBytes(const void *, Py_ssize_t);
#define le_hash_bytes _Py_HashBytes
#else
#define le_hash_bytes Py_HashBuffer
#endif
/* functions that every CPython LeJIT builds for exports, which some
   declare only in an internal header */
PyAPI_FUNC(int)
    _PyDict_SetItem_KnownHash(PyObject *, PyObject *, PyObject *, Py_hash_t);
PyAPI_FUNC(int) _PySet_Update(PyObject *, PyObject *);
PyAPI_FUNC(PyObject *) PyCFunction_Call(PyObject *, PyObject *, PyObject *);
PyAPI_FUNC(PyObject *) _PyList_Extend(PyListObject *, PyObject *);
PyAPI_FUNC(void) _PyErr_SetKeyError(PyObject *);
PyAPI_FUNC(PyObject *)
    _PyUnicode_JoinArray(PyObject *, PyObject *const *, Py_ssize_t);
#if LE_HAS_PRIVATE_NUMBER_INDEX
PyAPI_FUNC(PyObject *) _PyNumber_Index(PyObject *);
#endif
#if LE_HAS_CHECK_RESULT_TSTATE
PyAPI_FUNC(PyObject *) _Py_CheckFunctionResult(PyThreadState *, PyObject *,
                                               PyObject *, const char *);
#endif
/* a type's dict, borrowed (NULL if the type isn't ready): its tp_dict, or
   PyType_GetDict's, as a static builtin type keeps its dict in the
   interpreter, which holds it as long as the type */
#if LE_HAS_TYPE_GET_DICT
static inline PyObject *
le_type_dict(PyTypeObject *tp)
{
    PyObject *d = PyType_GetDict(tp);
    Py_XDECREF(d);
    return d;
}
#else
#define le_type_dict(tp) ((tp)->tp_dict)
#endif

/* PyType_Check, true as well of a static type that never went through
   PyType_Ready, as some extensions' don't: the only objects whose ob_type
   is NULL. CPython reaches such a type only through its slots. */
#define LE_TYPE_CHECK(o) (Py_TYPE(o) == NULL || PyType_Check(o))

typedef unsigned char code_t;

/* Relocations: every place that holds where compiled code is, noted as
   it is written while a compile runs. JUMP: the rel32 at 'at' of a jump
   or call, counted from at + end; DATA: a 32-bit distance counted from
   at + end that must stay in reach (RIP-relative data, a record's offset
   to its jump); WORD: the address of code, in code or in a record, or with
   'end' 1 the end of a piece of code. A checked build moves the code each
   compile entered from run time wrote as it ends, patching from the
   notes (codemanager.c:psyco_code_move_made), so that a place not noted traps
   in tests; the piece then keeps the relocations in its code. */
enum { LE_RELOC_JUMP, LE_RELOC_DATA, LE_RELOC_WORD };
#if ALL_CHECKS
/* notes 'at' once written */
EXTERNFN void
le_reloc_note(void *at, int kind, int end);
/* notes the rel32 'value' about to be written for a jump ending at 'end',
   and gives it back */
EXTERNFN long
le_reloc_jump(code_t *end, long value);
/* code written from 'start' up to 'end' is written again from 'start':
   the notes made in it since le_reloc_mark() gave 'mark' are dropped, as
   what is written there next may hold the noted bytes by chance */
EXTERNFN long
le_reloc_mark(void);
EXTERNFN void
le_reloc_forget(long mark, code_t *start, code_t *end);
/* where code that the compile just ended wrote at 'p' is now */
EXTERNFN code_t *
psyco_code_moved(code_t *p);
/* stops unless the 'size' bytes at 'at', about to be patched, are code
   and not an old copy of moved code (x64/iencoding.h:le_patch_rel32) */
EXTERNFN void
le_patch_check(void *at, size_t size);
/* the code in [start, end) is written again at run time: the
   relocations its piece kept there (le_reloc_note) are out of date */
EXTERNFN void
le_relocs_forget(code_t *start, code_t *end);
#else
#define le_reloc_note(at, kind, end) ((void)0)
#define le_reloc_jump(end, value) (value)
#define le_reloc_mark() 0L
#define le_reloc_forget(mark, start, end) ((void)(mark))
#define psyco_code_moved(p) (p)
#define le_patch_check(at, size) ((void)0)
#define le_relocs_forget(start, end) ((void)0)
#endif
#define LE_RELOC_SLOT(p) le_reloc_note((void *)(p), LE_RELOC_WORD, 0)
#define LE_RELOC_SLOT_END(p) le_reloc_note((void *)(p), LE_RELOC_WORD, 1)

typedef struct vinfo_s vinfo_t;             /* defined in compiler.h */
typedef struct vinfo_array_s vinfo_array_t; /* defined in compiler.h */
typedef struct PsycoObject_s PsycoObject;   /* defined in compiler.h */
typedef struct FrozenPsycoObject_s FrozenPsycoObject; /* def in dispatcher.h */
typedef struct CodeBufferObject_s CodeBufferObject; /* def in codemanager.h */
typedef struct global_entries_s global_entries_t;   /* def in dispatcher.h */
typedef struct mergepoint_s mergepoint_t;         /* defined in mergepoint.h */
typedef struct le_call_record_s le_call_record_t; /* def in frames.h */

/* A piece: what one compile makes (codemanager.c): its machine code, its
   blocks, stubs and constant slots, the records and references its code
   relies on, and the pieces its code can jump or call into (its edges).
   A piece lives while a root reaches it through edges; the mark frees the
   rest. */
struct le_code_extra_s;
typedef struct le_piece_s le_piece_t;
/* an edge to 'to', 'n' times; a case's (the code a promotion site compiled
   for a value) holds its piece only while that value lives. 'unused': of
   the 'n', those a touch stub stands in for while a mark runs */
typedef struct {
    le_piece_t *to;
    int n;
    int is_case;
    int unused;
} le_edge_t;
struct le_touch_s;      /* codemanager.c */
struct le_call_touch_s; /* codemanager.c */
struct le_piece_s {
    struct {
        code_t *start, *end;
    } *extents; /* its machine code */
    int nextents, extentscap;
    CodeBufferObject **bufs; /* every code buffer made for it */
    int nbufs, bufscap;
    PyObject **pins; /* a hash set of owned references */
    size_t npins, pinmask;
    struct {
        void (*fn)(void *);
        void *closure;
    } *releases;
    int nreleases, releasescap;  /* its records holding something */
    void *blocks;                /* records freed with the piece */
    char *arena, *arena_end;     /* the rest of its last arena block */
    code_t *consts, *consts_end; /* its constant slots (dispatcher.c) */
    size_t const_chunk;          /* the size of consts' chunk */
    le_edge_t *edges;            /* the pieces its code jumps or calls into */
    int nedges, edgescap;
    /* the jumps from its code patched by its stubs to code compiled since,
       each a touch stub's (codemanager.c, "Touch stubs") */
    struct le_touch_s *touches;
    int ntouches, touchescap;
    /* its direct calls into compiled entries (codemanager.c, "Touch
       stubs") */
    struct le_call_touch_s *calls;
    int narmed; /* cases of its promotion sites armed (below) */
    int nin;    /* edges into it from other pieces */
    /* the piece whose state it was compiled from, NULL once that is freed */
    le_piece_t *from;
    /* the promoted values (held in pins) it was compiled for, which only
       short-lived objects are (codemanager.c:looks_short_lived): its own
       and those of the piece it was compiled from */
    PyObject **keys;
    int nkeys;
    void *site;            /* the promotion site whose case it is, or NULL */
    long site_key;         /* the value it was compiled for there */
    le_piece_t *site_from; /* the piece the site is in */
    /* its code object's record, NULL once that died */
    struct le_code_extra_s *x;
    le_piece_t *x_next, *x_prev;     /* in x's list */
    le_piece_t *all_next, *all_prev; /* in the list of every piece */
    char entry;   /* an entry of its code object: a root while that is warm */
    char open;    /* its compile runs */
    char marked;  /* reached by the mark running */
    char running; /* a frame runs its code, found by the mark running */
    char alive;   /* found alive by the scan (codemanager.c) */
    char armed;   /* a case gone from its site's cache until next used */
    unsigned int touch_idle; /* marks it stayed armed so (codemanager.c) */
#if ALL_CHECKS
    struct le_reloc_s *relocs; /* the relocations in its code */
    int nrelocs, relocscap;
#endif
};

/* What LeJIT keeps per code object, on its weak references (lejit.c): found by
   identity, not by value as a dict keyed by code objects would be (equal
   code objects compare co_consts recursively). */
/* CPython runs a Python-to-Python call in the caller's C frame, where its
   frames are interpreter frames: compiled calls switch to a stack segment
   when the stack is low (segments.c) */
#define LE_STACK_SEGMENTS LE_HAS_INTERPRETER_FRAME
/* a frame with more words (locals plus stack) resumes interpreted */
#define LE_FRAME_WORDS_MAX 1024

/* A call of a Python function from C (_PyFunction_Vectorcall) may run
   its compiled code with no frame (eval_hook.c:le_frameless_vectorcall) */
#define LE_ENTERS_FUNCTIONS_FRAMELESS LE_HAS_FUNCTION_VECTORCALL

/* a code object's merge points and what they say of it (mergepoints.h) */
typedef struct co_report_s co_report_t;

/* an entry point compiled for globals other than those of a code
   object's first entry (le_code_extra_t.more_entries) */
typedef struct le_more_entry_s {
    PyObject *globals, *builtins; /* borrowed, as entry_globals */
    PyObject *codebuf;            /* Py_None if compiling failed; owned */
    void *globals_held;           /* as entry_globals_held */
    struct le_more_entry_s *next;
} le_more_entry_t;

typedef struct le_code_extra_s {
    co_report_t *merge_points; /* NULL if not built yet; owned */
    PyObject *entry_point;     /* codebuf, Py_None if compiling failed, NULL if
                                  not tried; owned */
    PyObject *entry_globals;   /* the globals it was compiled for: borrowed;
                                  NULL once they are freed where dicts can
                                  be watched (le_code_globals_freed) */
    PyObject *entry_builtins;  /* and its f_builtins: borrowed,
                                  the compiled code owns it */
    void *entry_globals_held;  /* the globals' constant in its code
                                  (vcompiler.c:psyco_entry_globals_fix) */
    le_more_entry_t *more_entries; /* entries for other modules' globals,
                                      where dicts can be watched
                                      (eval_hook.c:more_entry) */
    long serial;                   /* never reused, unlike the code object's
                                      address (psyfunc.c:psyco_save_inline_po) */
    le_piece_t *pieces;            /* its compiled code (codemanager.c) */
    char counted;                  /* in the scan's count (codemanager.c) */
    unsigned int
        cold; /* ticks since its code was last entered (through the hook, or
                 frameless from C) or found running (codemanager.c) */
    unsigned char releases; /* times its code was freed for coldness */
    char entered;           /* its code ran since the last mark run as
                               code grew: entered as 'cold' says, found
                               running, or a touch stub of its code
                               used (codemanager.c) */
    char frameless;         /* the entry point may be run with no frame,
                               by a call from C (eval_hook.c) */
    char unsupported;       /* the code is never compiled: no report */
    char own_tools;         /* its code has a sys.monitoring tool of its
                               own on, as last seen (Python/settings.h:
                               le_own_tools_seen) */
    struct le_code_extra_s *prev, *next; /* in le_code_extras */
    /* its return contexts (returns.h), or NULL until it first returns;
       kept while the code object lives, its compiled code or not */
    struct le_returns_s *returns;
    /* A generator's body on its tiny stack (generators.h): its entries
       at the start, [0] plain and [1] thrown into, each a codebuf, Py_None
       where it can't be compiled, NULL until tried, for the globals and
       builtins they were compiled for (borrowed, as entry_globals); and
       the most stack any code compiled for the body uses, in bytes below
       the stack's address, which only grows. */
    PyObject *body_entry[2];
    /* the entries where a virtual coroutine paused, a dict from each's
       key (generators.h:le_gen_pause_t) to (codebuf, call address) */
    PyObject *body_pauses;
    /* body_pauses' own number, none other's since the process started */
    uint64_t body_pauses_epoch;
    PyObject *body_globals, *body_builtins;
    long body_stack;
    /* What the start stub reads to start a block's body with no C
       (x64/iprocessor.c:write_gen_stubs), set by a start in C: whether it
       can (the frame has no cells), the parameters, the slots after them
       that start empty, the free variables after those, the body's
       stack pointer at entry, below the stack's address, and where the
       block keeps the iterator a generator expression took at the call,
       counted from its words (generators.h:LE_GEN_START_DEPTH), 0 for
       none. Where builtins
       aren't the function's, the globals' version when their builtins
       were last found to be body_builtins. */
    long body_fast, body_nparams, body_nempty, body_nfrees, body_depth;
    long body_iter;
#if !LE_HAS_FRAME_BUILTINS_OF_FUNCTION
    uint64_t body_globals_version;
#endif
    /* the body_stack every paused body's stack was last made fit for
       (generators.c:le_gen_stack_fit) */
    long body_stack_fitted;
    /* A __del__'s entries for a dying compact block as 'self'
       (eval_hook.c:le_del_call): a dict from each block layout's address
       to its codebuf, Py_None where it can't be compiled, for the globals
       and builtins they were compiled for (borrowed, as entry_globals);
       the last layout run and its codebuf (borrowed from the dict). */
    PyObject *del_entries;
    PyObject *del_globals, *del_builtins;
    void *del_last_layout;
    PyObject *del_last_entry;
} le_code_extra_t;
/* 'x''s code was entered, or ran through a touch stub: not cold, and
   entered since the last mark */
#define LE_CODE_ENTERED(x) ((x)->cold = 0, (x)->entered = 1)
/* every record, newest first (lejit.c) */
EXTERNVAR le_code_extra_t *le_code_extras;
/* the record lives in a weak reference to its code object (lejit.c) */
typedef struct {
    PyWeakReference wr;
    char attached;
    le_code_extra_t x;
} code_record_t;
EXTERNVAR PyTypeObject CodeRecord_Type;
/* the record for 'co', made on first use; NULL with an exception set */
EXTERNFN le_code_extra_t *
le_code_extra(PyCodeObject *co);
/* the record for 'co' if it has one, never raising */
static inline le_code_extra_t *
le_code_extra_get(PyCodeObject *co)
{
    PyWeakReference *r = (PyWeakReference *)co->co_weakreflist;
    for (; r != NULL; r = r->wr_next)
        if (Py_TYPE(r) == &CodeRecord_Type)
            return &((code_record_t *)r)->x;
    return NULL;
}
/* the code object of an attached record */
static inline PyCodeObject *
le_code_extra_code(le_code_extra_t *x)
{
    code_record_t *r =
        (code_record_t *)((char *)x - offsetof(code_record_t, x));
    return (PyCodeObject *)r->wr.wr_object;
}
/* the piece 'p' of 'x''s code is being freed: what 'x' says of that
   code goes (its entry point and its generator body's entries, if in 'p', with
   what was compiled for them), so that it is compiled again
   when next entered there. What it says of the pieces that stay, and its
   report, which they compile with, stays. Its code object lives. */
EXTERNFN void
le_code_extra_freed(le_code_extra_t *x, le_piece_t *p);
/* the globals dict 'globals' is being freed: code compiled for it is
   never entered again, nor matched by a new compile, as another dict may
   come at its address (vcompiler.c:psyco_entry_globals_release) */
EXTERNFN void
le_code_globals_freed(PyObject *globals);
/* drops 'x''s more_entries compiled for 'globals' (dead), or in the
   piece 'p', or, with both NULL, all of them */
EXTERNFN void
le_more_entries_drop(le_code_extra_t *x, PyObject *globals, le_piece_t *p);
/* the compiler is set up: lejit._core's first _start did it (lejit.c) */
EXTERNVAR int le_set_up;
/* releases the record and its compiled code; its code object is dead.
   Gives back its report, which the caller frees (psyco_report_free) once
   no block listed in it is left to release. */
EXTERNFN co_report_t *
le_code_extra_free(le_code_extra_t *x);
/* takes the record off 'co', unfreed, and returns it */
EXTERNFN le_code_extra_t *
le_code_extra_detach(PyCodeObject *co);

/* moved here from vcompiler.h because needed by numerous header files.
   See vcompiler.h for comments */
typedef bool (*compute_fn_t)(PsycoObject *po, vinfo_t *vi);
typedef PyObject *(*direct_compute_fn_t)(vinfo_t *vi, char *data);
typedef struct source_virtual_s {
    compute_fn_t compute_fn;
    direct_compute_fn_t direct_compute_fn;
    long pyobject_mask;
    signed char nested_weight[2];
    bool direct_hands_off;
    struct source_virtual_s *shared, *plain;
} source_virtual_t;

#define psyco_inc_stackdepth(po)                \
    do {                                        \
        po->stack_depth += sizeof(stackitem_t); \
        psyco_stack_seen(po);                   \
    } while (0)
/* code compiled for a generator's body on its tiny stack: the stack
   depth now, if more than its body used so far, is what it uses
   (generators.h); nothing elsewhere */
EXTERNFN void
psyco_stack_seen(PsycoObject *po);

#define psyco_dec_stackdepth(po)                \
    do {                                        \
        po->stack_depth -= sizeof(stackitem_t); \
    } while (0)

/* defined in pycompiler.c */
#define GLOBAL_ENTRY_POINT psyco_pycompiler_mainloop
EXTERNFN code_t *
psyco_pycompiler_mainloop(PsycoObject *po);

/* Mid-compile this abandons the compile (codemanager.h, compile guards);
   anywhere else it aborts. It never returns. */
EXTERNFN void
psyco_out_of_memory(char *filename, int lineno);
#define OUT_OF_MEMORY() psyco_out_of_memory(__FILE__, __LINE__)

/* For tests: LE_FAIL(site) is true at the n-th time it is reached after
   lejit._core._fail_after(site, n), as if that allocation had failed. */
enum {
    LE_FAIL_PSYCOOBJECT,
    LE_FAIL_ARRAY,
    LE_FAIL_CODEBUF,
    LE_FAIL_PIECE,
    LE_FAIL_TRACEBACK,
    LE_FAIL_FREELIST,
    LE_FAIL_PINS,
    LE_FAIL_SITES
};
#if ALL_CHECKS
EXTERNVAR long psyco_fail_after[LE_FAIL_SITES];
#define LE_FAIL(site) \
    (psyco_fail_after[site] > 0 && --psyco_fail_after[site] == 0)
#else
#define LE_FAIL(site) 0
#endif

/* defined in dispatcher.c */
EXTERNFN void
PsycoObject_EmergencyCodeRoom(PsycoObject *po);

#if LE_TRACE
/* Calls hooked by analyser to collect compiler behaviour */
EXTERNFN void
le_trace_begin_simple_code(code_t *code);
EXTERNFN void
le_trace_end_simple_code(code_t *code);
EXTERNFN void
le_trace_begin_code(PsycoObject *po);
EXTERNFN void
le_trace_end_code(PsycoObject *po);
EXTERNFN void
le_trace_jump(code_t *location, code_t *target);
EXTERNFN void
le_trace_jump_reg(code_t *location, int reg_target);
EXTERNFN void
le_trace_jump_cond(code_t *location, code_t *not_taken, code_t *taken);
EXTERNFN void
le_trace_patch_rel32(code_t *end, code_t *target);
EXTERNFN void
le_trace_patch_word(void *at, long value);
EXTERNFN void
le_trace_call(code_t *location, code_t *call_target);
EXTERNFN void
le_trace_call_reg(code_t *location, int reg_call_target);
EXTERNFN void
le_trace_return(code_t *location, int stack_adjust);
EXTERNFN void
le_trace_unify(PsycoObject *po, CodeBufferObject *match);
#else
#define le_trace_begin_simple_code(code) \
    do {                                 \
    } while (0)
#define le_trace_end_simple_code(code) \
    do {                               \
    } while (0)
#define le_trace_begin_code(po) \
    do {                        \
    } while (0)
#define le_trace_end_code(po) \
    do {                      \
    } while (0)
#define le_trace_jump(location, target) \
    do {                                \
    } while (0)
#define le_trace_jump_reg(location, target) \
    do {                                    \
    } while (0)
#define le_trace_jump_cond(location, not_taken, taken) \
    do {                                               \
    } while (0)
#define le_trace_patch_rel32(end, target) \
    do {                                  \
    } while (0)
#define le_trace_patch_word(at, value) \
    do {                               \
    } while (0)
#define le_trace_call(location, call_target) \
    do {                                     \
    } while (0)
#define le_trace_call_reg(location, reg_call_target) \
    do {                                             \
    } while (0)
#define le_trace_return(location, stack_adjust) \
    do {                                        \
    } while (0)
#define le_trace_unify(po, match) \
    do {                          \
    } while (0)
#endif

#if ALL_CHECKS
/* where the block, or its part since CODE_ROOM_IN_BLOCK, began */
#define CODE_BLOCK_BEGIN code_t *code_block_start = code;
#define CODE_BLOCK_RESTART code_block_start = code;
#define CODE_BLOCK_CHECK                    \
    psyco_assert(code < code_block_start || \
                 code - code_block_start <= \
                     GUARANTEED_MINIMUM - MAXIMUM_SIZE_OF_FAR_JUMP);
#else
#define CODE_BLOCK_BEGIN
#define CODE_BLOCK_RESTART
#define CODE_BLOCK_CHECK
#endif

#define BEGIN_CODE               \
    do {                         \
        code_t *code = po->code; \
        CODE_BLOCK_BEGIN         \
        le_trace_begin_code(po);
#define END_CODE                           \
    po->code = code;                       \
    CODE_BLOCK_CHECK                       \
    le_trace_end_code(po);                 \
    if (code >= po->codelimit) {           \
        PsycoObject_EmergencyCodeRoom(po); \
    }                                      \
    }                                      \
    while (0);

/* inside a block, at a point where nothing written so far depends on where
   the code after it goes: go on in a new extent if past the limit, as
   END_CODE does */
#define CODE_ROOM_IN_BLOCK()                   \
    do {                                       \
        po->code = code;                       \
        CODE_BLOCK_CHECK                       \
        if (code >= po->codelimit) {           \
            PsycoObject_EmergencyCodeRoom(po); \
            code = po->code;                   \
        }                                      \
        CODE_BLOCK_RESTART                     \
    } while (0)

#endif /* _PSYCO_H */
