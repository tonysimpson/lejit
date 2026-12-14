/*
 * LeJIT's state for each thread (threadstate.h). Each thread's is listed
 * by a capsule in its thread state's dict, under a key no one else has,
 * as a thread first enters compiled code (so threads that existed before
 * LeJIT was imported are listed too). The dict goes when the thread state
 * is cleared, before the thread ends, which takes the thread off the list.
 */
#include "threadstate.h"
#include "pyruntime.h"
#include <pthread.h>

/* a thread's calls ask le_call_guard until it is listed, where setters
   reach it */
DEFINEVAR _Thread_local le_thread_state le_thread_state_here __attribute__((
    tls_model("initial-exec"))) = {.c_stack_soft_limit = UINTPTR_MAX};
DEFINEVAR long le_current_frame_at, le_thread_entry_at,
    le_thread_soft_limit_at, le_thread_depth_low_at;
DEFINEVAR long le_thread_walked_base_at, le_thread_walked_ret_at;
DEFINEVAR long le_returned_at;

static PyObject *listed_key;

/* pyruntime.h */
void
le_thread_gil_released(void)
{
    uintptr_t *cf = (uintptr_t *)le_thread_state_here.current_frame;
    le_thread_state_here.released_call[0] = cf[-1];
    le_thread_state_here.released_call[1] = cf[0];
    le_thread_state_here.released_call[2] = le_thread_state_here.entry;
}

void
le_thread_gil_taken(void)
{
    le_thread_state_here.released_call[1] = 0;
}

static void __attribute__((constructor))
current_frame_find(void)
{
    char *tp;
    __asm__("mov %%fs:0, %0" : "=r"(tp));
    le_current_frame_at = (char *)&le_thread_state_here.current_frame - tp;
    le_thread_entry_at = (char *)&le_thread_state_here.entry - tp;
    le_returned_at = (char *)le_thread_state_here.returned - tp;
    le_thread_soft_limit_at =
        (char *)&le_thread_state_here.c_stack_soft_limit - tp;
    le_thread_depth_low_at = (char *)&le_thread_state_here.depth_low - tp;
    le_thread_walked_base_at = (char *)&le_thread_state_here.walked_base - tp;
    le_thread_walked_ret_at =
        (char *)&le_thread_state_here.walked_words[0] - tp;
}

/* CPython 3.14's soft limit (Python/ceval.c:_Py_InitializeRecursionLimits)
   for the thread's own stack */
static uintptr_t
stack_soft_limit(void)
{
    pthread_attr_t attr;
    void *addr;
    size_t size, guard;
    uintptr_t soft = 0;
    if (pthread_getattr_np(pthread_self(), &attr) != 0)
        return 0;
    if (pthread_attr_getstack(&attr, &addr, &size) == 0 &&
        pthread_attr_getguardsize(&attr, &guard) == 0 &&
        size > guard + 2 * LE_STACK_MARGIN)
        soft = (uintptr_t)addr + guard + 2 * LE_STACK_MARGIN;
    pthread_attr_destroy(&attr);
    return soft;
}

/* the thread state was cleared: on its own thread, this thread's is
   listed again at its next entry, under whatever state it has then */
static void
listed_ended(PyObject *capsule)
{
    le_thread_state *ts = PyCapsule_GetPointer(capsule, NULL);
    if (ts == &le_thread_state_here &&
        ts->tstate == PyCapsule_GetContext(capsule))
        ts->tstate = NULL;
}

DEFINEFN void
le_thread_state_list(PyThreadState *tstate)
{
    le_thread_state *ts = &le_thread_state_here;
    PyObject *t, *v, *tb, *d, *c = NULL;
    if (ts->c_stack_floor == 0)
        ts->c_stack_floor = stack_soft_limit();
#if !LE_STACK_SEGMENTS
    if (ts->c_stack_low == 0)
        ts->c_stack_low = ts->c_stack_floor;
#endif
    /* a setting may have changed while it was listed under another state,
       where no setter reached it: its next call asks */
    ts->c_stack_soft_limit = UINTPTR_MAX;
    PyErr_Fetch(&t, &v, &tb);
    if (listed_key == NULL)
        listed_key = PyCapsule_New(&listed_key, NULL, NULL);
    d = PyThreadState_GetDict();
    if (listed_key != NULL && d != NULL &&
        (c = PyCapsule_New(ts, NULL, listed_ended)) != NULL &&
        PyCapsule_SetContext(c, tstate) == 0 &&
        PyDict_SetItem(d, listed_key, c) == 0)
        ts->tstate = tstate;
    else
        PyErr_Clear(); /* not listed: tried again at the next entry */
    Py_XDECREF(c);
    PyErr_Restore(t, v, tb);
}

DEFINEFN le_thread_state *
le_thread_state_of(PyThreadState *tstate)
{
    PyObject *c;
    le_thread_state *ts;
    if (listed_key == NULL || tstate->dict == NULL)
        return NULL;
    c = PyDict_GetItem(tstate->dict, listed_key);
    if (c == NULL)
        return NULL;
    ts = PyCapsule_GetPointer(c, NULL);
    return ts->tstate == tstate ? ts : NULL;
}

DEFINEFN le_thread_state *
le_thread_state_next(le_thread_state *ts)
{
    PyThreadState *t;
    if (ts == NULL)
        t = PyInterpreterState_ThreadHead(PyInterpreterState_Main());
    else if (ts->tstate == NULL)
        return NULL;
    else
        t = PyThreadState_Next(ts->tstate);
    for (; t != NULL; t = PyThreadState_Next(t)) {
        le_thread_state *found = le_thread_state_of(t);
        if (found != NULL)
            return found;
    }
    return NULL;
}
