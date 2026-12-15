/* The private functions of lejit._core that tests use: the compiler's
   counters and what it made of a code object. Only checked builds
   (LEJIT_DEV_TRACE=1) have them, and the code size counts only codestats
   builds (LEJIT_DEV_CODESTATS=1). lejit.c adds them to the module. */
#include "blockmem.h"
#include "Python/frames.h"
#include "eval_hook.h"
#include "segments.h"
#include <pthread.h>
#include "generators.h"
#include "Python/pyruntime.h"
#include "Python/pycompiler.h"
#include "Objects/pmethodobject.h"
#include "Objects/pobject.h"
#include "Objects/pfloatdigits.h"
#include "codemanager.h"
#include "dispatcher.h"
#include "mergepoints.h"
#include "psyco.h"
#include "psyfunc.h"
#include "testing.h"
#include "Python/genreal.h"
#include <sched.h>

/* counters for tests and measurements, e.g. that a loop is not compiled
   afresh on every back-edge */
#if LE_CODESTATS
/* the code size counts (pycompiler.c), handed over and reset */
static PyObject *
le_codestats(PyObject *self, PyObject *unused)
{
    PyObject *r = psyco_codestats ? psyco_codestats : PyDict_New();
    PyObject *bufs =
        psyco_codestats_buffers ? psyco_codestats_buffers : PyDict_New();
    PyObject *states =
        psyco_codestats_states ? psyco_codestats_states : PyList_New(0);
    PyObject *t =
        Py_BuildValue("(NlNN)", r, psyco_codestats_lost, bufs, states);
    psyco_codestats_states = NULL;
    psyco_codestats = NULL;
    psyco_codestats_buffers = NULL;
    psyco_codestats_lost = 0;
    return t;
}
static PyObject *
le_promostats(PyObject *self, PyObject *unused)
{
    return psyco_cs_promo_stats();
}
#endif

#if ALL_CHECKS
/* calls to these functions while allocations are counted
   (le_allocs_begin): a case that asks them in its rounds does work a run
   without LeJIT doesn't */
static long allocs_asked;

/* lejit._core._stats(): each name's counter, or a tuple of counters
   ('n' of them), or a dict of them ('keys', the counters' names) */
typedef struct {
    const char *name;
    int n;
    long *v[8];
    const char *keys[8];
} le_stat_t;
static const le_stat_t le_stat_table[] = {
    {"code_buffers", 0, {&psyco_stat_code_buffers}},
    {"code_buffers_freed", 0, {&psyco_stat_code_buffers_freed}},
    {"code_bytes", 0, {&psyco_stat_code_bytes}},
    {"cfunc_fast", 0, {&psyco_stat_cfunc_fast}},
    {"cfunc_proxy", 0, {&psyco_stat_cfunc_proxy}},
    {"store_misses", 0, {&psyco_stat_store_misses}},
    {"store_refreshes", 0, {&psyco_stat_store_refreshes}},
    {"store_type_changes", 0, {&psyco_stat_store_type_changes}},
    {"load_type_changes", 0, {&psyco_stat_load_type_changes}},
    {"load_repairs", 0, {&psyco_stat_load_repairs}},
    {"fact_drops", 0, {&psyco_stat_fact_drops}},
    {"layout_promotions", 0, {&psyco_stat_layout_promotions}},
    /* blocks moved to a wider layout (compact.c:le_block_move) */
    {"block_moves", 0, {&le_stat_block_moves}},
    /* blocks made real (compact.c:le_compact_real) */
    {"blocks_real", 0, {&le_stat_blocks_real}},
    /* dicts made in the shared-keys form, moved from it to the table
       form, and branches made (compact.c:le_shared_new,
       le_shared_to_table, keys_branch) */
    {"shared_dicts",
     3,
     {&le_stat_shared_dicts[0], &le_stat_shared_dicts[1],
      &le_stat_shared_dicts[2]}},
    /* blocks C code made (compact.c:LeBlock_New), not compiled code */
    {"blocks_made", 0, {&le_stat_blocks_made}},
    /* strs kept (compact.c:le_str_kept): str blocks made, and those
       found in the str table instead */
    {"str_blocks",
     2,
     {&le_stat_str_blocks[0], &le_stat_str_blocks[1]},
     {"made", "found"}},
    /* machine code not freed yet, and references never to be dropped */
    {"code_live", 2, {&le_code_bytes_live, &psyco_stat_kept_for_good}},
    /* finalisers run on a dying block, and on the real object made of one
       (compact.c:final_free) */
    {"dels",
     2,
     {&le_stat_dels_on_block, &le_stat_dels_made_real},
     {"on_block", "made_real"}},
    /* generators made real (Python/genreal.c:le_gen_make_real) */
    {"gen_real", 0, {&le_stat_gen_real}},
    /* exceptions thrown into faces, raised compiled (eval_hook.c) */
    {"gen_throws", 0, {&le_stat_gen_throws}},
    /* code moved after its compile, code that stayed, and relocations kept
       (codemanager.c:psyco_code_move_made) */
    {"code_moved",
     3,
     {&psyco_stat_code_moved[0], &psyco_stat_code_moved[1],
      &psyco_stat_code_moved[2]}},
    /* compiles undone because another published the same first
       (codemanager.h:psyco_guard_undo) */
    {"compiles_dropped", 0, {&le_stat_compiles_dropped}},
    /* stubs with no room at the end of their code's extent
       (dispatcher.c:stub_room) */
    {"stubs_apart", 0, {&le_stat_stubs_apart}},
    /* compiler states kept for pauses and promotions (dispatcher.h) */
    {"parked", 2, {&le_parked_live, &psyco_stat_parked_frozen}},
#if LE_HAS_MONITORING
    /* compiled code's exact tracing tests (pyruntime.c) */
    {"tracing_rechecks", 0, {&le_stat_tracing_rechecks}},
#endif
    /* frame objects made (frames.c:le_pyframe_new,
       mechanisms/frames.h:le_frame_object) */
    {"frame_objects", 0, {&le_stat_frame_objects}},
    /* failed guards of cached globals (pycompiler.c:do_changed_global) */
    {"global_fails", 0, {&psyco_stat_global_fails}},
    /* scans run and the code objects they found dead; marks run, the
       pieces they freed, its bytes, the code objects whose code went
       cold, and the pieces freed unused in warm code; pieces made and
       live; records counted (codemanager.c) */
    {"scans", 2, {&le_stat_scans[0], &le_stat_scans[1]}},
    {"marks",
     5,
     {&le_stat_marks[0], &le_stat_marks[1], &le_stat_marks[2],
      &le_stat_marks[3], &le_stat_marks[4]}},
    {"pieces",
     3,
     {&le_stat_pieces_made, &le_pieces_live, &le_records_counted}},
#if LE_CODESTATS
    {"load_guards",
     8,
     {&psyco_cs_load[0], &psyco_stat_load_type_changes,
      &psyco_stat_load_repairs, &psyco_cs_load[3], &psyco_cs_load[4],
      &psyco_cs_load[5], &psyco_cs_load[6], &psyco_cs_load[7]}},
#endif
};

/* one entry's value: a new reference, or NULL */
static PyObject *
le_stat_value(const le_stat_t *s)
{
    PyObject *t;
    int i;
    if (s->n == 0)
        return PyLong_FromLong(*s->v[0]);
    t = s->keys[0] != NULL ? PyDict_New() : PyTuple_New(s->n);
    for (i = 0; t != NULL && i < s->n; i++) {
        PyObject *x = PyLong_FromLong(*s->v[i]);
        if (x == NULL)
            Py_CLEAR(t);
        else if (s->keys[0] == NULL)
            PyTuple_SET_ITEM(t, i, x);
        else {
            if (PyDict_SetItemString(t, s->keys[i], x) < 0)
                Py_CLEAR(t);
            Py_DECREF(x);
        }
    }
    return t;
}

static PyObject *
le_stats(PyObject *self, PyObject *unused)
{
    static const char *kinds[LE_ENTER_KINDS] = {"analyse", "call", "pause",
                                                "respawn", "promotion"};
    PyObject *d = PyDict_New();
    size_t i;
    allocs_asked++;
    for (i = 0;
         d != NULL && i < sizeof(le_stat_table) / sizeof(*le_stat_table);
         i++) {
        PyObject *t = le_stat_value(&le_stat_table[i]);
        if (t == NULL || PyDict_SetItemString(d, le_stat_table[i].name, t) < 0)
            Py_CLEAR(d);
        Py_XDECREF(t);
    }
    /* each kind of compile's count and seconds */
    for (i = 0; d != NULL && i < LE_ENTER_KINDS; i++) {
        PyObject *t = Py_BuildValue("(ld)", psyco_stat_compile_count[i],
                                    psyco_stat_compile_ns[i] * 1e-9);
        if (t == NULL || PyDict_SetItemString(d, kinds[i], t) < 0)
            Py_CLEAR(d);
        Py_XDECREF(t);
    }
#if !defined(__SANITIZE_ADDRESS__)
    if (d != NULL) {
        /* vinfos and source_knowns in use: made, less those on the free list
           (blockalloc.h; not counted under ASan, where each is malloc'd) */
        long nv = psyco_ll_items_vinfo, ns = psyco_ll_items_sk;
        void **p;
        for (p = psyco_linked_list_vinfo; p != NULL; p = (void **)*p) nv--;
        for (p = psyco_linked_list_sk; p != NULL; p = (void **)*p) ns--;
        PyObject *t = Py_BuildValue("(ll)", nv, ns);
        if (t == NULL || PyDict_SetItemString(d, "vinfos", t) < 0)
            Py_CLEAR(d);
        Py_XDECREF(t);
    }
#endif
    return d;
}

/* the analysis functions would run code that isn't set up before the
   first start, so they refuse */
static int
le_not_set_up(const char *fn)
{
    if (le_set_up)
        return 0;
    PyErr_Format(PyExc_RuntimeError, "%s(): lejit.start() has not been called",
                 fn);
    return 1;
}

/* for tests and tools: what the eval hook did with a code object */
static PyObject *
le_code_info(PyObject *self, PyObject *co)
{
    le_code_extra_t *e;
    allocs_asked++;
    if (!PyCode_Check(co)) {
        PyErr_SetString(PyExc_TypeError, "_code_info() needs a code object");
        return NULL;
    }
    e = le_code_extra_get((PyCodeObject *)co);
    if (e != NULL && e->unsupported)
        return PyUnicode_FromString("unsupported");
    if (e == NULL || e->merge_points == NULL)
        return PyUnicode_FromString("not seen");
    if (e->entry_point == NULL || e->entry_point == Py_None) {
        /* a generator's body: its entry, plain or thrown into */
        if ((e->body_entry[0] != NULL && e->body_entry[0] != Py_None) ||
            (e->body_entry[1] != NULL && e->body_entry[1] != Py_None))
            return PyUnicode_FromString("compiled");
        return PyUnicode_FromString("no entry point");
    }
    return PyUnicode_FromString("compiled");
}

/* for tests: {bytecode offset: [dead local names]} at each merge
   point, or None if the code isn't compiled */
static PyObject *
le_dead_locals(PyObject *self, PyObject *co)
{
    co_report_t *mps;
    PyObject *result;
    mergepoint_t *mp;
    allocs_asked++;
    if (!PyCode_Check(co)) {
        PyErr_SetString(PyExc_TypeError, "_dead_locals() needs a code object");
        return NULL;
    }
    if (le_not_set_up("_dead_locals"))
        return NULL;
    mps = psyco_get_merge_points((PyCodeObject *)co);
    if (mps == NULL)
        Py_RETURN_NONE;
    result = PyDict_New();
    if (result == NULL)
        return NULL;
    for (mp = psyco_first_merge_point(mps); mp->bytecode_position >= 0; mp++) {
        PyObject *names = PyList_New(0), *key;
        int i, ndead;
        const int *dead = mp_dead(mp, &ndead);
        if (names == NULL)
            goto fail;
        for (i = 0; i < ndead; i++) {
            bool either;
            if (PyList_Append(names, le_code_local_name(
                                         ((PyCodeObject *)co),
                                         psyco_dead_local(dead[i], &either))) <
                0) {
                Py_DECREF(names);
                goto fail;
            }
        }
        key = PyLong_FromLong(mp->bytecode_position);
        if (key == NULL || PyDict_SetItem(result, key, names) < 0) {
            Py_XDECREF(key);
            Py_DECREF(names);
            goto fail;
        }
        Py_DECREF(key);
        Py_DECREF(names);
    }
    return result;
fail:
    Py_DECREF(result);
    return NULL;
}

/* for tests: {bytecode offset: blocks compiled there} at each merge point
   that has any, or None if the code isn't compiled; with a second code
   object, the caller, the most at each over the call sites in the
   caller's code, at any depth, that inlined the first */
static PyObject *
le_merge_blocks(PyObject *self, PyObject *args)
{
    co_report_t *mps, *caller_mps = NULL;
    PyObject *co, *caller = NULL, *result;
    mergepoint_t *mp, *first;
    int *most = NULL, count = 0;
    allocs_asked++;
    if (!PyArg_ParseTuple(args, "O!|O!:_merge_blocks", &PyCode_Type, &co,
                          &PyCode_Type, &caller))
        return NULL;
    if (le_not_set_up("_merge_blocks"))
        return NULL;
    mps = psyco_get_merge_points((PyCodeObject *)co);
    if (caller != NULL)
        caller_mps = psyco_get_merge_points((PyCodeObject *)caller);
    if (mps == NULL || (caller != NULL && caller_mps == NULL))
        Py_RETURN_NONE;
    first = psyco_first_merge_point(mps);
    for (mp = first; mp->bytecode_position >= 0; mp++) count++;
    if (caller_mps != NULL) {
        most = PyMem_Calloc(count + 1, sizeof(int));
        if (most == NULL)
            return PyErr_NoMemory();
        psyco_site_blocks(caller_mps, (PyCodeObject *)co, most);
    }
    result = PyDict_New();
    for (mp = first; result != NULL && mp->bytecode_position >= 0; mp++) {
        PyObject *key, *n;
        int blocks = most != NULL ? most[mp - first] : mp->blocks;
        if (blocks == 0)
            continue;
        key = PyLong_FromLong(mp->bytecode_position);
        n = PyLong_FromLong(blocks);
        if (key == NULL || n == NULL || PyDict_SetItem(result, key, n) < 0)
            Py_CLEAR(result);
        Py_XDECREF(key);
        Py_XDECREF(n);
    }
    PyMem_Free(most);
    return result;
}

/* for tests: {bytecode offset: (blocks, bytes of machine code they wrote,
   whether the merge point is past its cap or budget)} at each merge point
   of 'co' that has blocks (vcompiler.c:mp_capped), or None if the code
   isn't compiled */
static PyObject *
le_merge_capped(PyObject *self, PyObject *co)
{
    co_report_t *mps;
    mergepoint_t *mp;
    PyObject *result;
    allocs_asked++;
    if (!PyCode_Check(co)) {
        PyErr_SetString(PyExc_TypeError,
                        "_merge_capped() needs a code object");
        return NULL;
    }
    if (le_not_set_up("_merge_capped"))
        return NULL;
    mps = psyco_get_merge_points((PyCodeObject *)co);
    if (mps == NULL)
        Py_RETURN_NONE;
    result = PyDict_New();
    for (mp = psyco_first_merge_point(mps);
         result != NULL && mp->bytecode_position >= 0; mp++) {
        PyObject *key, *v;
        if (mp->blocks == 0)
            continue;
        key = PyLong_FromLong(mp->bytecode_position);
        v = Py_BuildValue("(ilO)", mp->blocks, mp->code_bytes,
                          mp_capped(&le_tiers[0], mp) ? Py_True : Py_False);
        if (key == NULL || v == NULL || PyDict_SetItem(result, key, v) < 0)
            Py_CLEAR(result);
        Py_XDECREF(key);
        Py_XDECREF(v);
    }
    return result;
}

/* for tests: would calls to this code be inlined? */
static PyObject *
le_inlinable(PyObject *self, PyObject *co)
{
    co_report_t *mps;
    allocs_asked++;
    if (!PyCode_Check(co)) {
        PyErr_SetString(PyExc_TypeError, "_inlinable() needs a code object");
        return NULL;
    }
    if (le_not_set_up("_inlinable"))
        return NULL;
    mps = psyco_get_merge_points((PyCodeObject *)co);
    return PyBool_FromLong(mps != NULL && psyco_inlinable(&le_tiers[0], mps));
}

/* for tests: calls to a function are never inlined, so a test can call it
   compiled whatever its body */
static PyObject *
le_not_inlined(PyObject *self, PyObject *f)
{
    co_report_t *mps;
    allocs_asked++;
    if (!PyFunction_Check(f)) {
        PyErr_SetString(PyExc_TypeError, "_not_inlined() needs a function");
        return NULL;
    }
    if (le_not_set_up("_not_inlined"))
        return NULL;
    mps = psyco_get_merge_points((PyCodeObject *)PyFunction_GET_CODE(f));
    if (mps != NULL)
        psyco_mp_not_inlinable(mps);
    Py_INCREF(f);
    return f;
}

/* for tests: the metas Psyco_DefineModuleFn couldn't register */
static PyObject *
le_unregistered_metas(PyObject *self, PyObject *unused)
{
    allocs_asked++;
    if (Psyco_Unregistered_Metas == NULL)
        return PyList_New(0);
    return PyList_GetSlice(Psyco_Unregistered_Metas, 0, PY_SSIZE_T_MAX);
}

/* for tests: _fail_after(site, n) makes the n-th allocation at 'site' from
   now fail (psyco.h:LE_FAIL); 0 cancels. Returns what was left of the
   previous count, 0 once it fired. */
static PyObject *
le_fail_after(PyObject *self, PyObject *args)
{
    static const char *names[LE_FAIL_SITES] = {
        "psycoobject", "array",    "codebuf", "piece",
        "traceback",   "freelist", "pins"};
    const char *site;
    long n, left;
    int i;
    allocs_asked++;
    if (!PyArg_ParseTuple(args, "sl", &site, &n))
        return NULL;
    for (i = 0; i < LE_FAIL_SITES; i++)
        if (strcmp(site, names[i]) == 0) {
            left = psyco_fail_after[i];
            psyco_fail_after[i] = n;
            return PyLong_FromLong(left);
        }
    PyErr_SetString(PyExc_ValueError, "unknown site");
    return NULL;
}

/* For tests/jit, through ctypes as le_allocs_begin is: iterators of types
   that never go through PyType_Ready, as some extensions' don't, so their
   tp_dict and tp_mro stay NULL; one's ob_type is NULL as well, the other's
   is type. CPython reaches them only through their slots.
   le_unreadied_iter(n, typed) counts n down to 1. */
typedef struct {
    PyObject_HEAD long left;
} unreadied_iter_t;

static PyObject *
unreadied_iter_next(PyObject *self)
{
    unreadied_iter_t *it = (unreadied_iter_t *)self;
    return it->left > 0 ? PyLong_FromLong(it->left--) : NULL;
}

static void
unreadied_iter_dealloc(PyObject *self)
{
    PyObject_Free(self);
}

#define UNREADIED_ITER_TYPE(metatype, name)                \
    {                                                      \
        PyVarObject_HEAD_INIT(metatype, 0).tp_name = name, \
        .tp_basicsize = sizeof(unreadied_iter_t),          \
        .tp_dealloc = unreadied_iter_dealloc,              \
        .tp_flags = Py_TPFLAGS_DEFAULT,                    \
        .tp_iter = PyObject_SelfIter,                      \
        .tp_iternext = unreadied_iter_next,                \
    }
static PyTypeObject unreadied_iter_types[2] = {
    UNREADIED_ITER_TYPE(NULL, "unreadied_iter"),
    UNREADIED_ITER_TYPE(&PyType_Type, "unreadied_typed_iter"),
};

LE_EXPORTED PyObject *
le_unreadied_iter(long n, int typed)
{
    unreadied_iter_t *it =
        PyObject_New(unreadied_iter_t, &unreadied_iter_types[typed != 0]);
    if (it != NULL)
        it->left = n;
    return (PyObject *)it;
}

/* For tests/jit: counts the object allocator's allocations (PyObject_Malloc,
   _Calloc, and _Realloc of NULL) made outside compiles, from
   le_allocs_begin to le_allocs_end. They are plain C functions, called
   through ctypes, so a run without LeJIT counts the same way without
   importing lejit. */
static PyMemAllocatorEx allocs_under;
static long allocs_made;
static bool allocs_on = false;

static void *
allocs_malloc(void *ctx, size_t size)
{
    void *p = allocs_under.malloc(allocs_under.ctx, size);
    allocs_made += le_compiler()->depth == 0;
    return p;
}

static void *
allocs_calloc(void *ctx, size_t nelem, size_t elsize)
{
    allocs_made += le_compiler()->depth == 0;
    return allocs_under.calloc(allocs_under.ctx, nelem, elsize);
}

static void *
allocs_realloc(void *ctx, void *ptr, size_t size)
{
    allocs_made += ptr == NULL && le_compiler()->depth == 0;
    return allocs_under.realloc(allocs_under.ctx, ptr, size);
}

static void
allocs_free(void *ctx, void *ptr)
{
    allocs_under.free(allocs_under.ctx, ptr);
}

LE_EXPORTED void
le_allocs_begin(void)
{
    PyMemAllocatorEx hook = {NULL, allocs_malloc, allocs_calloc,
                             allocs_realloc, allocs_free};
    allocs_made = allocs_asked = 0;
    if (allocs_on)
        return;
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &allocs_under);
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hook);
    allocs_on = true;
}

/* the count, or -1 if another hook was put over this one meanwhile (a
   tracemalloc.start() not stopped): this one then stays, under it */
LE_EXPORTED long
le_allocs_end(void)
{
    PyMemAllocatorEx now;
    if (!allocs_on)
        return -1;
    PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &now);
    if (now.malloc != allocs_malloc)
        return -1;
    PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &allocs_under);
    allocs_on = false;
    return allocs_made;
}

/* the calls to lejit._core's test functions since le_allocs_begin */
LE_EXPORTED long
le_allocs_asked(void)
{
    return allocs_asked;
}
#endif

#if ALL_CHECKS
/* For tests: _yield_while_compiling(True) makes the thread whose compile
   is open let the GIL go, yield and take it back at each object allocation
   (PyObject_Malloc, _Calloc, _Realloc of NULL), so that other threads run
   inside compiles, as when a finaliser lets the GIL go part-way. Not at
   frees or other reallocations, nor where a dict's keys are allocated:
   CPython makes those part-way through changing an object (dictresize),
   where no Python code could run. False puts the allocator back; it stays
   under any hook put over it since. */
static PyMemAllocatorEx yields_under;
static bool yields_on = false;

/* The places that call the object allocator for a dict's keys, where
   CPython's dicts take them from it: found by noting the callers while
   dicts grow by keys made beforehand. PyObject_Malloc jumps on to the
   hook, so the hook's return address is in its caller. */
#define KEYS_SITES 8
static void *keys_sites[KEYS_SITES];
static int keys_sites_count = 0;
static bool keys_sites_noting = false;

static bool
keys_site(void *site)
{
    int i;
    for (i = 0; i < keys_sites_count; i++)
        if (keys_sites[i] == site)
            return true;
    if (keys_sites_noting) {
        psyco_assert(keys_sites_count < KEYS_SITES);
        keys_sites[keys_sites_count++] = site;
        return true;
    }
    return false;
}

static void
keys_sites_find(void)
{
    enum { ITEMS = 4096 };
    static PyObject *keys[2][ITEMS];
    PyObject *d;
    int kind, i;
    for (i = 0; i < ITEMS; i++) {
        keys[0][i] = PyLong_FromLong(i);
        keys[1][i] = PyUnicode_FromFormat("key%d", i);
        if (keys[0][i] == NULL || keys[1][i] == NULL ||
            PyObject_Hash(keys[1][i]) == -1)
            OUT_OF_MEMORY();
    }
    for (kind = 0; kind < 2; kind++) {
        if ((d = PyDict_New()) == NULL)
            OUT_OF_MEMORY();
        keys_sites_noting = true;
        for (i = 0; i < ITEMS; i++)
            if (PyDict_SetItem(d, keys[kind][i], Py_None) < 0)
                OUT_OF_MEMORY();
        keys_sites_noting = false;
        Py_DECREF(d);
    }
    for (i = 0; i < ITEMS; i++) {
        Py_DECREF(keys[0][i]);
        Py_DECREF(keys[1][i]);
    }
}

static void
yield_gil(void *site)
{
    PyThreadState *ts;
    if (keys_site(site) || le_compiler()->depth == 0)
        return;
    ts = PyEval_SaveThread();
    sched_yield();
    PyEval_RestoreThread(ts);
}

static void *
yields_malloc(void *ctx, size_t size)
{
    yield_gil(__builtin_return_address(0));
    return yields_under.malloc(yields_under.ctx, size);
}

static void *
yields_calloc(void *ctx, size_t nelem, size_t elsize)
{
    yield_gil(__builtin_return_address(0));
    return yields_under.calloc(yields_under.ctx, nelem, elsize);
}

static void *
yields_realloc(void *ctx, void *ptr, size_t size)
{
    if (ptr == NULL)
        yield_gil(__builtin_return_address(0));
    return yields_under.realloc(yields_under.ctx, ptr, size);
}

static void
yields_free(void *ctx, void *ptr)
{
    yields_under.free(yields_under.ctx, ptr);
}

static PyObject *
le_yield_while_compiling(PyObject *self, PyObject *on)
{
    PyMemAllocatorEx hook = {NULL, yields_malloc, yields_calloc,
                             yields_realloc, yields_free};
    PyMemAllocatorEx now;
    static bool keys_sites_found = false;
    int want = PyObject_IsTrue(on);
    allocs_asked++;
    if (want < 0)
        return NULL;
    if (want && !yields_on) {
        PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &yields_under);
        PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hook);
        yields_on = true;
        if (!keys_sites_found) {
            keys_sites_find();
            keys_sites_found = true;
        }
    }
    else if (!want && yields_on) {
        PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &now);
        if (now.malloc == yields_malloc) {
            PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &yields_under);
            yields_on = false;
        }
    }
    Py_RETURN_NONE;
}

/* f(*args) run with no real frame (eval_hook.c:le_run_frameless), for a
   function whose call can be: positional arguments, exactly as many as it
   takes, no cells or free variables, not a generator's */
static PyObject *
le_run_frameless_test(PyObject *self, PyObject *const *args, Py_ssize_t n)
{
    PyFunctionObject *func;
    PyCodeObject *co;
    PyObject *entry;
    allocs_asked++;
    if (n < 1 || !PyFunction_Check(args[0])) {
        PyErr_SetString(PyExc_TypeError, "_run_frameless() needs a function");
        return NULL;
    }
    func = (PyFunctionObject *)args[0];
    co = (PyCodeObject *)func->func_code;
    if (co->co_argcount + co->co_kwonlyargcount != n - 1 ||
        (co->co_flags & (CO_VARARGS | CO_VARKEYWORDS | CO_GENERATOR |
                         CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0 ||
        le_code_ncells(co) != 0 || le_code_nfrees(co) != 0) {
        PyErr_SetString(PyExc_ValueError,
                        "_run_frameless() can't run this call");
        return NULL;
    }
    if ((entry = le_function_entry(func)) == NULL) {
        if (!PyErr_Occurred())
            PyErr_SetString(PyExc_ValueError, "no compiled entry");
        return NULL;
    }
    return le_run_frameless(PyThreadState_GET(), entry, func, args + 1, n - 1);
}

/* the stack a C call runs on now: True if on the thread's own, not a
   generator's tiny stack */
static PyObject *
le_c_on_thread_stack(PyObject *self, PyObject *unused)
{
    char here;
    pthread_attr_t attr;
    void *addr;
    size_t size;
    bool on = true;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        if (pthread_attr_getstack(&attr, &addr, &size) == 0)
            on = &here >= (char *)addr && &here < (char *)addr + size;
        pthread_attr_destroy(&attr);
    }
    return PyBool_FromLong(on);
}
#endif

#if ALL_CHECKS
static PyObject *
le_collect(PyObject *self, PyObject *unused)
{
    allocs_asked++;
    return PyBool_FromLong(le_collect_now());
}
#endif

#if ALL_CHECKS
static void
stacks_count(char *stack, void *arg)
{
    (void)stack;
    ++*(long *)arg;
}

/* The pool of generators' stacks (generators.c): stacks of several sizes
   handed out, listed, given back and handed out again from their thread's
   free lists. None, or an AssertionError naming what went wrong. */
static PyObject *
le_gen_stacks_check(PyObject *self, PyObject *unused)
{
    static const size_t sizes[] = {0, 100, 400, 1000, 5000, 60000};
    enum { N = sizeof(sizes) / sizeof(sizes[0]) };
    char *stacks[N];
    long before = 0, during = 0, after = 0;
    const char *wrong = NULL;
    int i;
    le_gen_stacks_each(stacks_count, &before);
    for (i = 0; i < N; i++) {
        if ((stacks[i] = le_gen_stack_new(sizes[i])) == NULL)
            return NULL;
        if ((uintptr_t)stacks[i] & 15)
            wrong = "a stack's top is not 16-byte aligned";
        if (LE_GEN_TOP(stacks[i])->size < sizes[i] + sizeof(le_gen_top_t))
            wrong = "a stack is smaller than asked";
        memset(stacks[i] - LE_GEN_TOP(stacks[i])->size + 64, 0x5a, sizes[i]);
    }
    le_gen_stacks_each(stacks_count, &during);
    for (i = N - 1; i >= 0; i--) le_gen_stack_free(stacks[i]);
    le_gen_stacks_each(stacks_count, &after);
    if (during != before + N || after != before)
        wrong = "the stacks handed out are not all listed";
    for (i = 0; i < N && wrong == NULL; i++) {
        char *again = le_gen_stack_new(sizes[i]);
        int j, found = 0;
        if (again == NULL)
            return NULL;
        for (j = 0; j < N; j++) found |= again == stacks[j];
        if (!found)
            wrong = "a stack given back is not handed out again";
        le_gen_stack_free(again);
    }
    if (wrong != NULL) {
        PyErr_SetString(PyExc_AssertionError, wrong);
        return NULL;
    }
    Py_RETURN_NONE;
}

/* lejit._core._float_repr_check(kind, start, count): le_double_repr of
   'count' doubles against PyOS_double_to_string(x, 'r', 0,
   Py_DTSF_ADD_DOT_0, NULL), which a legacy repr makes differ. Kind 0: the
   bit patterns from 'start' up; 1: random bit patterns, 'start' the seed;
   2: the whole numbers from 'start' up; 3: random whole numbers below
   2**53, 'start' the seed; 4: random subnormals, of either sign. None, or an
   AssertionError naming the first that differs. */
static PyObject *
le_float_repr_check(PyObject *self, PyObject *args)
{
    int kind;
    unsigned long long start, count, i, bits = 0, seed;
    char mine[LE_DOUBLE_REPR_MAX + 1], *theirs;
    double x;
    int n;
    if (!PyArg_ParseTuple(args, "iKK", &kind, &start, &count))
        return NULL;
    seed = start | 1;
    for (i = 0; i < count; i++) {
        if (kind != 0 && kind != 2) {
            /* xorshift64* */
            seed ^= seed >> 12;
            seed ^= seed << 25;
            seed ^= seed >> 27;
            bits = seed * 0x2545F4914F6CDD1Dull;
        }
        switch (kind) {
            case 0:
                bits = start + i;
                memcpy(&x, &bits, sizeof(x));
                break;
            case 1:
                memcpy(&x, &bits, sizeof(x));
                break;
            case 2:
                x = (double)(start + i);
                break;
            case 4:
                bits &= 0x800fffffffffffffull;
                memcpy(&x, &bits, sizeof(x));
                break;
            default:
                x = (double)(bits >> 11);
                break;
        }
        n = le_double_repr(x, mine);
        mine[n] = '\0';
        theirs = PyOS_double_to_string(x, 'r', 0, Py_DTSF_ADD_DOT_0, NULL);
        if (theirs == NULL)
            return NULL;
        if (strcmp(mine, theirs) != 0) {
            memcpy(&bits, &x, sizeof(bits));
            PyErr_Format(PyExc_AssertionError, "0x%016llx: %s, not %s",
                         (unsigned long long)bits, mine, theirs);
            PyMem_Free(theirs);
            return NULL;
        }
        PyMem_Free(theirs);
    }
    Py_RETURN_NONE;
}
#endif

DEFINEVAR PyMethodDef le_testing_methods[] = {
#if LE_CODESTATS
    {"_codestats", le_codestats, METH_NOARGS, "Code size per instruction."},
    {"_promostats", le_promostats, METH_NOARGS, "Promotion sites."},
#endif
#if ALL_CHECKS
    {"_fail_after", le_fail_after, METH_VARARGS,
     "Make the n-th allocation at a site fail."},
    {"_stats", le_stats, METH_NOARGS, "Internal counters."},
    {"_collect", le_collect, METH_NOARGS,
     "Find garbage code and free it now; False if a compile runs."},
    {"_yield_while_compiling", le_yield_while_compiling, METH_O,
     "Let the GIL go at each allocation a compile makes."},
    {"_run_frameless", (PyCFunction)(void (*)(void))le_run_frameless_test,
     METH_FASTCALL, "f(*args), run with no real frame."},
    {"_c_on_thread_stack", le_c_on_thread_stack, METH_NOARGS,
     "True if C runs on the thread's own stack here."},
    {"_code_info", le_code_info, METH_O,
     "'not seen', 'unsupported', 'no entry point' or 'compiled'."},
    {"_dead_locals", le_dead_locals, METH_O,
     "{offset: [dead local names]} at each merge point, or None."},
    {"_merge_blocks", le_merge_blocks, METH_VARARGS,
     "{offset: blocks compiled} at each merge point with any, or None;\n"
     "with a caller, the most at its call sites that inlined the code."},
    {"_merge_capped", le_merge_capped, METH_O,
     "Blocks, their code bytes and whether past the cap, per merge point."},
    {"_inlinable", le_inlinable, METH_O,
     "True if calls to this code object are inlined."},
    {"_not_inlined", le_not_inlined, METH_O,
     "The function, its calls never inlined from now on."},
    {"_gen_stacks_check", le_gen_stacks_check, METH_NOARGS,
     "None if generators' stack pool behaves, else AssertionError."},
    {"_unregistered_metas", le_unregistered_metas, METH_NOARGS,
     "['module.name: why'] for each meta that wasn't registered."},
    {"_float_repr_check", le_float_repr_check, METH_VARARGS,
     "None if float repr's digits are CPython's, else AssertionError."},
#endif
    {NULL, NULL, 0, NULL}};
