/* The CPython functions LeJIT replaces so that they see compiled calls.

   This file is the boundary: everything LeJIT patches in CPython for frames
   is in the table below. Each patch does the same thing: make the frames
   compiled calls left out, then run CPython's own function.

   What we'd want from CPython instead is one hook, called before anything
   reads the frame chain. Then this file goes away.

   Compiled calls still have frames for now, so each patch only runs
   CPython's function. */
#include <ipatch.h>
#include <Python.h>

static PyFrameObject *(*cpython_eval_get_frame)(void);
static PyFrameObject *(*cpython_thread_state_get_frame)(PyThreadState *);

static PyFrameObject *
LeEval_GetFrame(void)
{
    return cpython_eval_get_frame();
}

static PyFrameObject *
LeThreadState_GetFrame(PyThreadState *tstate)
{
    return cpython_thread_state_get_frame(tstate);
}

typedef struct {
    void *cpython;
    void *ours;
    /* where to keep what runs CPython's own function */
    void **original;
} FramePatch;

static const FramePatch frame_patches[] = {
    /* The C API's current frame; also used by C warnings and extensions */
    {PyEval_GetFrame, LeEval_GetFrame, (void **)&cpython_eval_get_frame},
    /* A thread's current frame; used by _warnings.c for the warning's
       module and line */
    {PyThreadState_GetFrame, LeThreadState_GetFrame,
     (void **)&cpython_thread_state_get_frame},
};

/* A patch that can't be made leaves CPython's function as it is. */
void
framepatch_init(void)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(frame_patches); i++) {
        const FramePatch *patch = &frame_patches[i];
        *patch->original = patch_entry(patch->cpython, patch->ours);
    }
}
