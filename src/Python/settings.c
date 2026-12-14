/*
 * The settings compiled calls depend on (settings.h), and the recursion
 * limit, which moves each thread's depth_low (mechanisms/recursion.h:
 * le_depth_limit_seen).
 *
 * Every way a setting is turned on is replaced at its C entry
 * (x64/ipatch.h), with a function that runs the original and then
 * le_settings_changed: the C API's setters where they are exported, and
 * the C functions behind sys's and sys.monitoring's setters, found through
 * the functions' method definitions, so that callers holding them from
 * before LeJIT was imported are caught too. LeJIT's own (lejit.stop, a
 * frame's locals written) call le_settings_changed themselves.
 * sys.monitoring.register_callback is replaced too, to keep the callables
 * it registers behind a filter (standin_events_dropped). Where an
 * eval hook is installed by storing it into the interpreter, with no
 * setter to replace, compiled calls compare it themselves
 * (psyfunc.c:call_checked).
 */
#include "settings.h"
#include "threadstate.h"
#include "pyruntime.h"
#include "../vcompiler.h"
#include "../codegen.h"
#include "../codemanager.h"
#include "../dispatcher.h"
#include "frames.h"
#include "../mechanisms/tracing.h"
#include "../mechanisms/recursion.h"
#include "../x64/ipatch.h"
#include "../Objects/ptypeobject.h"
#include "../initialize.h"
#include <dlfcn.h>

DEFINEVAR uint64_t le_settings_version = 1;
/* a setter couldn't be replaced: a setting it turns on would go unseen,
   so every compiled call is checked, for good */
static bool setter_unseen = false;

/* whether a tool that sees running frames is on for thread 'ts':
   tracing, profiling or sys.monitoring, whose events only ceval gives a
   compiled frame already running */
static bool
tools_on(PyThreadState *ts)
{
#if LE_HAS_MONITORING
    return le_monitoring_on(ts);
#else
    return ts->c_tracefunc != NULL || ts->c_profilefunc != NULL;
#endif
}

/* the compiled frames running in thread 't' go on in ceval, as each
   call they wait in returns, if a tool is on for it: they would
   otherwise run on unseen, not all of them reaching a call that asks.
   -1 with MemoryError if there's no memory for it: 't' tries again at
   its next eval breaker. */
static int
hand_off_if_tools_on(le_thread_state *t)
{
    if (t->tstate != NULL && tools_on(t->tstate) && le_hand_off_thread(t) < 0)
        return -1;
    t->handoff_seen = le_settings_version;
    return 0;
}

DEFINEFN int
le_settings_changed(void)
{
    le_thread_state *ts, *here = le_thread_state_get();
    PyObject *t, *v, *tb;
    bool failed = false;
    le_settings_version++;
    here->c_stack_soft_limit = UINTPTR_MAX;
    PyErr_Fetch(&t, &v, &tb);
    for (ts = le_thread_state_next(NULL); ts != NULL;
         ts = le_thread_state_next(ts)) {
        ts->c_stack_soft_limit = UINTPTR_MAX;
        if (hand_off_if_tools_on(ts) < 0) {
            PyErr_Clear();
            failed |= ts == here;
        }
    }
    if (t != NULL || !failed) {
        PyErr_Restore(t, v, tb);
        return 0;
    }
    PyErr_NoMemory();
    return -1;
}

DEFINEFN int
le_eval_breaker_run(void)
{
    le_thread_state *ts = le_thread_state_get();
    int r = le_eval_breaker_handler();
    /* another thread can change a setting only while this one waits
       for the GIL, or the world is stopped, which happen here; an
       exception raised here is raised in the running frame, as a signal
       handler's is */
    if (r == 0 && ts->handoff_seen != le_settings_version &&
        ts->tstate == PyThreadState_GET())
        r = hand_off_if_tools_on(ts);
    return r;
}

#if LE_HAS_MONITORING
/* the code objects whose record (le_code_extra_t) says they have a tool
   of their own on */
static long own_tools_codes = 0;

DEFINEFN int
le_own_tools_seen(PyCodeObject *co, le_code_extra_t *x)
{
    bool on = le_code_monitored(co) != 0;
    if (on == (x->own_tools != 0))
        return 0;
    x->own_tools = on;
    own_tools_codes += on ? 1 : -1;
    return on ? le_settings_changed() : 0;
}

DEFINEFN void
le_own_tools_forget(le_code_extra_t *x)
{
    if (x->own_tools)
        own_tools_codes--;
    x->own_tools = 0;
}

/* code 'co' was given events of its own (set_local_events), in the
   current interpreter. Where its record can't be made, every compiled
   call is checked, for good. -1 as le_own_tools_seen gives. */
static int
local_events_set(PyObject *co)
{
    le_code_extra_t *x;
    if (!PyCode_Check(co))
        return 0;
    x = le_code_extra((PyCodeObject *)co);
    if (x == NULL) {
        PyErr_Clear(); /* out of memory */
        setter_unseen = true;
        return 0;
    }
    return le_own_tools_seen((PyCodeObject *)co, x);
}
#endif

/* Whether compiled code may call compiled code directly in thread 'ts'. A
   setting turned off needs no setter of LeJIT's: while one is on, every
   call asks. */
static bool
settings_quiet(PyThreadState *ts)
{
    if (le_interp_eval_frame() != le_eval_hook())
        return false;
#if LE_HAS_MONITORING
    /* a code's own tools too: they are the callee's at a direct call */
    if (le_monitoring_on(ts) || own_tools_codes != 0)
        return false;
#else
    /* the thread's functions, not use_tracing, which CPython sets only in
       the current C frame where it keeps one per frame */
    if (ts->c_tracefunc != NULL || ts->c_profilefunc != NULL)
        return false;
#endif
#ifdef PyFrameLocalsProxy_Check
    if (psyco_frames_exposed)
        return false;
#endif
    if (ts->coroutine_origin_tracking_depth != 0)
        return false;
#if LE_HAS_COROUTINE_WRAPPER
    if (ts->coroutine_wrapper != NULL)
        return false;
#endif
    return true;
}

DEFINEFN int
le_call_guard(int levels)
{
    le_thread_state *ts = le_thread_state_get();
    bool changed = ts->settings_seen != le_settings_version;
    PyThreadState *tstate = PyThreadState_GET();
    uintptr_t sp;
    ts->settings_seen = le_settings_version;
    le_depth_limit_seen(tstate);
    /* a thread not listed under its state is one no setter reaches */
    if (setter_unseen || ts->tstate != tstate || !settings_quiet(tstate)) {
        ts->c_stack_soft_limit = UINTPTR_MAX;
        return 1;
    }
    if (ts->c_stack_soft_limit == UINTPTR_MAX)
        ts->c_stack_soft_limit = le_thread_threshold(ts);
    if (changed)
        return 1;
    /* the call is just above the thread's current_frame (CfWalks), and
       compared its stack pointer (x64/iencoding.c:psyco_call_threshold):
       below c_stack_low the call is checked; below depth_low the mark
       moves on, or at the limit the call is checked, and its real call
       raises RecursionError (mechanisms/recursion.h:le_depth_move_on) */
    sp = ts->current_frame;
    if (sp < ts->c_stack_low)
        return 1;
    return sp < ts->depth_low &&
           !le_depth_move_on(tstate, le_depth_caller_top(ts), levels);
}

/***************************************************************/
/***   The setters replaced                                  ***/

/* Setters take at most four arguments, all words: (self, arg) for a
   METH_O, (self, args, nargs[, kwnames]) for a METH_FASTCALL, or a C
   setter's. One replacement each, which knows its original by its
   number. */
typedef long (*setter_fn)(long, long, long, long);
#define SETTERS_MAX 24
#define REPLACED_SETS 1     /* turns a setting on */
#define REPLACED_LOCAL 2    /* sys.monitoring.set_local_events */
#define REPLACED_METHOD 4   /* a method, which returns an object */
#define REPLACED_CALLBACK 8 /* sys.monitoring.register_callback */
static setter_fn originals[SETTERS_MAX];
static void *replaced[SETTERS_MAX];
static int replaced_how[SETTERS_MAX];
static int nreplaced;

#if LE_HAS_MONITORING
/* A standin's code (Objects/ptypeobject.h:le_standin_code) stands for C
   code, which gives no sys.monitoring events, but ceval gives them where
   it runs one, as a hand-off can make it. So each callable a tool
   registers is kept behind a filter, which drops an event in a standin's
   code: every event's first argument is the code it is in. Around
   register_callback's own call the filters are taken away, so that it,
   its audit hooks and the callable it returns see only the user's. */
static PyObject *
standin_events_dropped(PyObject *callable, PyObject *const *args,
                       Py_ssize_t nargs)
{
    if (nargs > 0 && PyCode_Check(args[0]) &&
        le_standin_code((PyCodeObject *)args[0]))
        Py_RETURN_NONE;
    return PyObject_Vectorcall(callable, args, nargs, NULL);
}

static PyMethodDef standin_events_def = {
    "callback", (PyCFunction)(void (*)(void))standin_events_dropped,
    METH_FASTCALL, NULL};

static bool
is_filter(PyObject *o)
{
    return o != NULL && PyCFunction_Check(o) &&
           ((PyCFunctionObject *)o)->m_ml == &standin_events_def;
}

/* 'o', a filter's callable for one, taken in its place */
static PyObject *
unfiltered(PyObject *o)
{
    PyObject *callable;
    if (!is_filter(o))
        return o;
    callable = Py_NewRef(((PyCFunctionObject *)o)->m_self);
    Py_DECREF(o);
    return callable;
}

static void
callables_unfiltered(void)
{
    int ntools, nevents, i;
    PyObject **c = le_monitoring_callables(&ntools, &nevents);
    for (i = 0; i < ntools * nevents; i++) c[i] = unfiltered(c[i]);
}

/* -1 with MemoryError if a filter couldn't be made: its callable is
   left as it is */
static int
callables_filtered(void)
{
    int ntools, nevents, i;
    PyObject **c = le_monitoring_callables(&ntools, &nevents);
    PyObject *filter;
    for (i = 0; i < ntools * nevents; i++) {
        if (c[i] == NULL || is_filter(c[i]))
            continue;
        filter = PyCFunction_New(&standin_events_def, c[i]);
        if (filter == NULL)
            return -1;
        Py_DECREF(c[i]);
        c[i] = filter;
    }
    return 0;
}
#endif

static long
setter_ran(int i, long a, long b, long c, long d)
{
    long r;
    bool failed = false;
#if LE_HAS_MONITORING
    if (replaced_how[i] & REPLACED_CALLBACK) {
        callables_unfiltered();
        r = (long)unfiltered((PyObject *)originals[i](a, b, c, d));
        failed = callables_filtered() < 0;
    }
    else
#endif
        r = originals[i](a, b, c, d);
#if LE_HAS_MONITORING
    /* (module, args, nargs): the code object is the second argument */
    if ((replaced_how[i] & REPLACED_LOCAL) && r != 0 && c == 3) {
        failed = local_events_set(((PyObject *const *)b)[1]) < 0;
        /* a frame running that code goes on in ceval as the call it waits
           in returns, where it can, as for a tool turned on: one
           inlined in another may reach no test of its own first */
        failed |= le_hand_off_all() < 0;
    }
#endif
    /* each keeps an exception set before it */
    if ((replaced_how[i] & REPLACED_SETS) && le_settings_changed() < 0)
        failed = true;
    if (!failed)
        return r;
    /* a method returns its MemoryError; a C function has no way to, and
       this thread tries again at its next eval breaker, as another does */
    if (replaced_how[i] & REPLACED_METHOD) {
        Py_XDECREF((PyObject *)r);
        return 0;
    }
    PyErr_Clear();
    le_thread_state_get()->handoff_seen = 0;
    return r;
}

#define SETTER(i)                                          \
    static long setter_##i(long a, long b, long c, long d) \
    {                                                      \
        return setter_ran(i, a, b, c, d);                  \
    }
SETTER(0)
SETTER(1)
SETTER(2)
SETTER(3)
SETTER(4)
SETTER(5)
SETTER(6)
SETTER(7)
SETTER(8)
SETTER(9)
SETTER(10)
SETTER(11)
SETTER(12)
SETTER(13)
SETTER(14)
SETTER(15)
SETTER(16)
SETTER(17)
SETTER(18)
SETTER(19)
SETTER(20)
SETTER(21)
SETTER(22)
SETTER(23)
#undef SETTER
static setter_fn const setters[SETTERS_MAX] = {
    setter_0,  setter_1,  setter_2,  setter_3,  setter_4,  setter_5,
    setter_6,  setter_7,  setter_8,  setter_9,  setter_10, setter_11,
    setter_12, setter_13, setter_14, setter_15, setter_16, setter_17,
    setter_18, setter_19, setter_20, setter_21, setter_22, setter_23};

/* the C function 'name' at 'fn' replaced, unless it is already, as 'how'
   says. Only setters that can turn a setting on are, and
   register_callback: one turned off is seen by the next call's
   le_call_guard, as every call asks while one is on. Whether it is
   now. */
static bool
replace(void *fn, const char *name, int how)
{
    void *original;
    int i;
    if (fn == NULL)
        return false;
    for (i = 0; i < nreplaced; i++)
        if (replaced[i] == fn)
            return true;
    if (nreplaced == SETTERS_MAX)
        Py_FatalError("LeJIT: more setters than SETTERS_MAX");
    original = le_patch_entry(fn, (void *)setters[nreplaced]);
    if (original == NULL) {
        if (how & REPLACED_SETS) {
#if ALL_CHECKS
            char msg[160];
            snprintf(msg, sizeof msg,
                     "%s can't be replaced: a setting it turns on would "
                     "go unseen",
                     name);
            psyco_fatal_msg(msg);
#endif
            setter_unseen = true;
        }
        return false;
    }
    originals[nreplaced] = (setter_fn)original;
    replaced[nreplaced] = fn;
    replaced_how[nreplaced] = how;
    nreplaced++;
    return true;
}

/* the C function behind the builtin 'name' of 'module', if it has it;
   whether it is replaced now */
static bool
replace_method(PyObject *module, const char *name, int how)
{
    PyObject *f = PyObject_GetAttrString(module, name);
    bool done = false;
    if (f == NULL) {
        PyErr_Clear();
        return false;
    }
    if (PyCFunction_Check(f))
        done = replace((void *)((PyCFunctionObject *)f)->m_ml->ml_meth, name,
                       how | REPLACED_METHOD);
    Py_DECREF(f);
    return done;
}

DEFINEFN void
le_settings_init(void)
{
    static const char *const c_setters[] = {
        "PyEval_SetTrace",
        "PyEval_SetProfile",
        "_PyEval_SetTrace",
        "_PyEval_SetProfile",
        "PyEval_SetTraceAllThreads",
        "PyEval_SetProfileAllThreads",
        "_PyEval_SetCoroutineOriginTrackingDepth",
        "_PyEval_SetCoroutineWrapper",
        "_PyInterpreterState_SetEvalFrameFunc",
        "Py_SetRecursionLimit",
        NULL};
    static const char *const sys_setters[] = {
        "settrace",
        "setprofile",
        "_settraceallthreads",
        "_setprofileallthreads",
        "set_coroutine_origin_tracking_depth",
        "set_coroutine_wrapper",
        NULL};
    const char *const *name;
    PyObject *sys, *monitoring;
    for (name = c_setters; *name != NULL; name++)
        replace(dlsym(RTLD_DEFAULT, *name), *name, REPLACED_SETS);
    sys = PyImport_ImportModule("sys");
    if (sys == NULL) {
        PyErr_Print();
        return;
    }
    for (name = sys_setters; *name != NULL; name++)
        replace_method(sys, *name, REPLACED_SETS);
    replace_method(sys, "setrecursionlimit", REPLACED_SETS);
    monitoring = PyObject_GetAttrString(sys, "monitoring");
    if (monitoring == NULL)
        PyErr_Clear();
    else {
        replace_method(monitoring, "set_events", REPLACED_SETS);
        replace_method(monitoring, "set_local_events",
                       REPLACED_SETS | REPLACED_LOCAL);
#if LE_HAS_MONITORING
        /* the callables registered before LeJIT was imported too */
        if (replace_method(monitoring, "register_callback",
                           REPLACED_CALLBACK) &&
            callables_filtered() < 0)
            PyErr_Clear();
#endif
        Py_DECREF(monitoring);
    }
    Py_DECREF(sys);
}
