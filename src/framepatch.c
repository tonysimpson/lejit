/* The CPython functions LeJIT replaces so that they see compiled calls.

   This file is the boundary: everything LeJIT patches in CPython for frames
   is in the table below. Each patch does the same thing: make the frames
   compiled calls left out, then run CPython's own function.

   What we'd want from CPython instead is one hook, called before anything
   reads the frame chain. Then this file goes away.

   Each patch first sets up the frames of compiled calls and brings them up
   to date from the calls' records (update_frames), then runs CPython's
   function.
   PyTraceBack_Here is the one exception: it reads only the frame it is
   given. */
#include "framepatch.h"
#include "Python/pyframe.h"
#include "bytecode.h"
#include "eval_hook.h"
#include <iencoding.h> /* and with it iwalk.h */
#include <ipatch.h>
#include <Python.h>
#include <stdbool.h>
#define Py_BUILD_CORE
#include <internal/pycore_genobject.h> /* _PyCoro_ComputeOrigin */
#include <internal/pycore_hashtable.h>
#undef Py_BUILD_CORE

/* Puts the locals and position the call's record knows in the frame it
   runs in. Locals the record doesn't know are left as they are. All the
   new values are taken before the old ones are released, which can run
   any code.

   The frame is given a frame object first. Compiled code keeps a frame
   with one up to date at each call (pycompiler.c:cimpl_call), so that the
   frame doesn't keep values the code has dropped since. */
static void
bring_up_to_date(const CompiledCall *call)
{
    _PyInterpreterFrame *frame = call->frame;
    extra_assert(call->code == _PyFrame_GetCode(frame));
    if (_PyFrame_GetFrameObject(frame) == NULL) {
        PyErr_Clear(); /* out of memory: the frame is left as it was */
        return;
    }
    if (call->position >= 0) {
        frame->instr_ptr =
            _PyFrame_GetBytecode(frame) + call->position / CODE_UNIT;
    }
    int count = call->code->co_nlocalsplus;
    if (count == 0 || !compiled_call_knows_locals(call)) {
        return;
    }
    _PyStackRef old[count];
    int changed = 0;
    for (int i = 0; i < count; i++) {
        PyObject *value;
        int known = compiled_call_local(call, i, &value);
        if (known < 0) {
            PyErr_Clear(); /* the local is left as it was */
        }
        if (known <= 0) {
            continue;
        }
        if (PyStackRef_AsPyObjectBorrow(frame->localsplus[i]) == value) {
            Py_XDECREF(value);
            continue;
        }
        old[changed++] = frame->localsplus[i];
        frame->localsplus[i] = value == NULL
                                   ? PyStackRef_NULL
                                   : PyStackRef_FromPyObjectSteal(value);
    }
    for (int i = 0; i < changed; i++) {
        PyStackRef_XCLOSE(old[i]);
    }
}

/* Brings the innermost call's frame up to date, if it is set up, which it
   is when it is the current one */
static bool
update_if_current(const CompiledCall *call, void *unused)
{
    if (call->frame == PyThreadState_Get()->current_frame &&
        call->code != NULL) {
        bring_up_to_date(call);
    }
    return false;
}

void
update_current_frame(void)
{
    walk_compiled_calls(update_if_current, NULL);
}

/* The compiled calls running on this thread, innermost first */
typedef struct {
    CompiledCall *items;
    int count;
    int room;
} CompiledCalls;

static bool
append_call(const CompiledCall *call, void *calls_)
{
    CompiledCalls *calls = calls_;
    if (calls->count == calls->room) {
        int room = calls->room ? 2 * calls->room : 64;
        CompiledCall *grown =
            PyMem_Realloc(calls->items, room * sizeof(CompiledCall));
        if (grown == NULL) {
            return false;
        }
        calls->items = grown;
        calls->room = room;
    }
    calls->items[calls->count++] = *call;
    return true;
}

/* The frames in the thread's frame chain, as a set */
static _Py_hashtable_t *
frames_in_chain(PyThreadState *tstate)
{
    _Py_hashtable_t *frames = _Py_hashtable_new(_Py_hashtable_hash_ptr,
                                                _Py_hashtable_compare_direct);
    if (frames == NULL) {
        return NULL;
    }
    for (_PyInterpreterFrame *frame = tstate->current_frame; frame != NULL;
         frame = frame->previous) {
        if (_Py_hashtable_set(frames, frame, frame) < 0) {
            _Py_hashtable_destroy(frames);
            return NULL;
        }
    }
    return frames;
}

/* Sets up the frame of a direct call and links it in where 'link' points.
   The frame starts with the function and the arguments it was called
   with, which are just below it in the stack (push_direct_call_stack). */
static void
splice_frame(PyThreadState *tstate, const CompiledCall *call,
             _PyInterpreterFrame **link)
{
    _PyInterpreterFrame *frame = call->frame;
    int count = call->code->co_argcount;
    PyObject **arguments = (PyObject **)frame - count;
    init_function_frame(tstate, frame, call->function, arguments, count);
    link_frame(frame, link);
}

/* Sets up and links in the frame of each call that hasn't got one, going
   through 'calls' innermost first.

   A new frame goes just inside the nearest call further out whose frame
   is set up. Every frame pushed since that call points at its frame, so
   the link pointing at it is the one to change. A call that can't be given
   a frame is left with 'frame' NULL. */
static void
splice_frames(PyThreadState *tstate, CompiledCalls *calls,
              _Py_hashtable_t *in_chain)
{
    _PyInterpreterFrame **link = &tstate->current_frame;
    int outer = 0; /* the next call further out with a frame set up */
    for (int i = 0; i < calls->count; i++) {
        CompiledCall *call = &calls->items[i];
        if (call->frame == NULL || call->code == NULL) {
            continue;
        }
        _PyInterpreterFrame *found = call->frame;
        if (_Py_hashtable_get(in_chain, call->frame) == NULL) {
            if (outer <= i) {
                outer = i + 1;
            }
            while (outer < calls->count &&
                   (calls->items[outer].frame == NULL ||
                    _Py_hashtable_get(in_chain, calls->items[outer].frame) ==
                        NULL)) {
                outer++;
            }
            if (outer == calls->count || call->function == NULL) {
                call->frame = NULL; /* no frame to give it */
                continue;
            }
            found = calls->items[outer].frame;
        }
        while (*link != NULL && *link != found) {
            link = &(*link)->previous;
        }
        if (*link == NULL) {
            call->frame = NULL; /* not in the chain: nothing to link to */
            continue;
        }
        if (found != call->frame) {
            splice_frame(tstate, call, link);
        }
        link = &call->frame->previous;
    }
}

void
update_frames(void)
{
    PyObject *raised = PyErr_GetRaisedException();
    PyThreadState *tstate = PyThreadState_Get();
    CompiledCalls calls = {NULL, 0, 0};
    _Py_hashtable_t *in_chain = NULL;
    if (walk_compiled_calls(append_call, &calls) &&
        (in_chain = frames_in_chain(tstate)) != NULL) {
        splice_frames(tstate, &calls, in_chain);
        for (int i = 0; i < calls.count; i++) {
            if (calls.items[i].frame != NULL && calls.items[i].code != NULL) {
                bring_up_to_date(&calls.items[i]);
            }
        }
    }
    if (in_chain != NULL) {
        _Py_hashtable_destroy(in_chain);
    }
    PyMem_Free(calls.items);
    PyErr_SetRaisedException(raised);
}

static PyFrameObject *(*cpython_eval_get_frame)(void);
static PyFrameObject *(*cpython_thread_state_get_frame)(PyThreadState *);
static PyObject *(*cpython_eval_get_globals)(void);
static PyObject *(*cpython_eval_get_builtins)(void);
static PyObject *(*cpython_eval_get_locals)(void);
static PyObject *(*cpython_eval_get_frame_globals)(void);
static PyObject *(*cpython_eval_get_frame_builtins)(void);
static PyObject *(*cpython_eval_get_frame_locals)(void);
static PyFrameObject *(*cpython_frame_get_back)(PyFrameObject *);
static PyObject *(*cpython_frame_get_locals)(PyFrameObject *);
static PyObject *(*cpython_frame_get_var)(PyFrameObject *, PyObject *);
static PyObject *(*cpython_frame_get_var_string)(PyFrameObject *,
                                                 const char *);
static int (*cpython_eval_merge_compiler_flags)(PyCompilerFlags *);
static PyObject *(*cpython_thread_current_frames)(void);
static PyObject *(*cpython_coro_compute_origin)(int, _PyInterpreterFrame *);
static int (*cpython_traceback_here)(PyFrameObject *);
static int (*cpython_frame_get_line_number)(PyFrameObject *);
static int (*cpython_frame_get_lasti)(PyFrameObject *);

static PyFrameObject *
LeEval_GetFrame(void)
{
    update_frames();
    return cpython_eval_get_frame();
}

static PyFrameObject *
LeThreadState_GetFrame(PyThreadState *tstate)
{
    update_frames();
    return cpython_thread_state_get_frame(tstate);
}

static PyObject *
LeEval_GetGlobals(void)
{
    update_frames();
    return cpython_eval_get_globals();
}

static PyObject *
LeEval_GetBuiltins(void)
{
    update_frames();
    return cpython_eval_get_builtins();
}

static PyObject *
LeEval_GetLocals(void)
{
    update_frames();
    return cpython_eval_get_locals();
}

static PyObject *
LeEval_GetFrameGlobals(void)
{
    update_frames();
    return cpython_eval_get_frame_globals();
}

static PyObject *
LeEval_GetFrameBuiltins(void)
{
    update_frames();
    return cpython_eval_get_frame_builtins();
}

static PyObject *
LeEval_GetFrameLocals(void)
{
    update_frames();
    return cpython_eval_get_frame_locals();
}

static PyFrameObject *
LeFrame_GetBack(PyFrameObject *frame)
{
    update_frames();
    return cpython_frame_get_back(frame);
}

static PyObject *
LeFrame_GetLocals(PyFrameObject *frame)
{
    update_frames();
    return cpython_frame_get_locals(frame);
}

static PyObject *
LeFrame_GetVar(PyFrameObject *frame, PyObject *name)
{
    update_frames();
    return cpython_frame_get_var(frame, name);
}

static PyObject *
LeFrame_GetVarString(PyFrameObject *frame, const char *name)
{
    update_frames();
    return cpython_frame_get_var_string(frame, name);
}

static int
LeEval_MergeCompilerFlags(PyCompilerFlags *flags)
{
    update_frames();
    return cpython_eval_merge_compiler_flags(flags);
}

static PyObject *
LeThread_CurrentFrames(void)
{
    update_frames();
    return cpython_thread_current_frames();
}

static PyObject *
LeCoro_ComputeOrigin(int origin_depth, _PyInterpreterFrame *current_frame)
{
    update_frames();
    return cpython_coro_compute_origin(origin_depth, current_frame);
}

/* The one patch that doesn't update the frames: compiled code calls it with
   its frame up to date already, at the line it raised on
   (pycompiler.c:cimpl_add_frame_traceback) */
static int
LeTraceBack_Here(PyFrameObject *frame)
{
    return cpython_traceback_here(frame);
}

static int
LeFrame_GetLineNumber(PyFrameObject *frame)
{
    update_frames();
    return cpython_frame_get_line_number(frame);
}

static int
LeFrame_GetLasti(PyFrameObject *frame)
{
    update_frames();
    return cpython_frame_get_lasti(frame);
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
    /* The current frame's globals, builtins and locals, for C code */
    {PyEval_GetGlobals, LeEval_GetGlobals, (void **)&cpython_eval_get_globals},
    {PyEval_GetBuiltins, LeEval_GetBuiltins,
     (void **)&cpython_eval_get_builtins},
    {PyEval_GetLocals, LeEval_GetLocals, (void **)&cpython_eval_get_locals},
    /* The same, as new references (3.13's versions) */
    {PyEval_GetFrameGlobals, LeEval_GetFrameGlobals,
     (void **)&cpython_eval_get_frame_globals},
    {PyEval_GetFrameBuiltins, LeEval_GetFrameBuiltins,
     (void **)&cpython_eval_get_frame_builtins},
    {PyEval_GetFrameLocals, LeEval_GetFrameLocals,
     (void **)&cpython_eval_get_frame_locals},
    /* A frame's caller and locals, for C code holding a frame object */
    {PyFrame_GetBack, LeFrame_GetBack, (void **)&cpython_frame_get_back},
    {PyFrame_GetLocals, LeFrame_GetLocals, (void **)&cpython_frame_get_locals},
    {PyFrame_GetVar, LeFrame_GetVar, (void **)&cpython_frame_get_var},
    {PyFrame_GetVarString, LeFrame_GetVarString,
     (void **)&cpython_frame_get_var_string},
    /* compile(), exec() and eval() take the caller's __future__ flags */
    {PyEval_MergeCompilerFlags, LeEval_MergeCompilerFlags,
     (void **)&cpython_eval_merge_compiler_flags},
    /* sys._current_frames */
    {_PyThread_CurrentFrames, LeThread_CurrentFrames,
     (void **)&cpython_thread_current_frames},
    /* cr_origin, when sys.set_coroutine_origin_tracking_depth is on */
    {_PyCoro_ComputeOrigin, LeCoro_ComputeOrigin,
     (void **)&cpython_coro_compute_origin},
    /* An exception's traceback gets a line for each frame it leaves */
    {PyTraceBack_Here, LeTraceBack_Here, (void **)&cpython_traceback_here},
    /* A frame's line and instruction, for C code holding a frame object */
    {PyFrame_GetLineNumber, LeFrame_GetLineNumber,
     (void **)&cpython_frame_get_line_number},
    {PyFrame_GetLasti, LeFrame_GetLasti, (void **)&cpython_frame_get_lasti},
    /* Not patched: PyFrame_FastToLocals, PyFrame_FastToLocalsWithError and
       PyFrame_LocalsToFast do nothing since 3.13, as f_locals is a proxy */
};

/* Functions CPython doesn't export are replaced one level up: in their
   module, by a function of ours with the same name. */

static PyObject *cpython_sys_getframe;
static PyObject *cpython_sys_getframemodulename;
static PyObject *cpython_builtin_eval;
static PyObject *cpython_builtin_exec;
static PyObject *cpython_builtin_globals;
static PyObject *cpython_builtin_locals;
static PyObject *cpython_builtin_vars;
static PyObject *cpython_builtin_dir;

/* Ours take keywords even where CPython's don't, so CPython's give the
   error. */

static PyObject *
LeSys_GetFrame(PyObject *module, PyObject *const *args, Py_ssize_t count,
               PyObject *keywords)
{
    update_frames();
    return PyObject_Vectorcall(cpython_sys_getframe, args, count, keywords);
}

static PyObject *
LeSys_GetFrameModuleName(PyObject *module, PyObject *const *args,
                         Py_ssize_t count, PyObject *keywords)
{
    update_frames();
    return PyObject_Vectorcall(cpython_sys_getframemodulename, args, count,
                               keywords);
}

static PyObject *
LeBuiltin_Eval(PyObject *module, PyObject *const *args, Py_ssize_t count,
               PyObject *keywords)
{
    update_frames();
    return PyObject_Vectorcall(cpython_builtin_eval, args, count, keywords);
}

static PyObject *
LeBuiltin_Exec(PyObject *module, PyObject *const *args, Py_ssize_t count,
               PyObject *keywords)
{
    update_frames();
    return PyObject_Vectorcall(cpython_builtin_exec, args, count, keywords);
}

static PyObject *
LeBuiltin_Globals(PyObject *module, PyObject *const *args, Py_ssize_t count,
                  PyObject *keywords)
{
    update_frames();
    return PyObject_Vectorcall(cpython_builtin_globals, args, count, keywords);
}

static PyObject *
LeBuiltin_Locals(PyObject *module, PyObject *const *args, Py_ssize_t count,
                 PyObject *keywords)
{
    update_frames();
    return PyObject_Vectorcall(cpython_builtin_locals, args, count, keywords);
}

static PyObject *
LeBuiltin_Vars(PyObject *module, PyObject *const *args, Py_ssize_t count,
               PyObject *keywords)
{
    update_frames();
    return PyObject_Vectorcall(cpython_builtin_vars, args, count, keywords);
}

static PyObject *
LeBuiltin_Dir(PyObject *module, PyObject *const *args, Py_ssize_t count,
              PyObject *keywords)
{
    update_frames();
    return PyObject_Vectorcall(cpython_builtin_dir, args, count, keywords);
}

#define FASTCALL_PATCH(name, function)                                        \
    {name, (PyCFunction)(void (*)(void))function,                             \
     METH_FASTCALL | METH_KEYWORDS}

static PyMethodDef builtin_eval = FASTCALL_PATCH("eval", LeBuiltin_Eval);
static PyMethodDef builtin_exec = FASTCALL_PATCH("exec", LeBuiltin_Exec);
static PyMethodDef builtin_globals =
    FASTCALL_PATCH("globals", LeBuiltin_Globals);
static PyMethodDef builtin_locals = FASTCALL_PATCH("locals", LeBuiltin_Locals);
static PyMethodDef builtin_vars = FASTCALL_PATCH("vars", LeBuiltin_Vars);
static PyMethodDef builtin_dir = FASTCALL_PATCH("dir", LeBuiltin_Dir);

static PyMethodDef sys_getframe = {"_getframe",
                                   (PyCFunction)(void (*)(void))LeSys_GetFrame,
                                   METH_FASTCALL | METH_KEYWORDS};
static PyMethodDef sys_getframemodulename = {
    "_getframemodulename",
    (PyCFunction)(void (*)(void))LeSys_GetFrameModuleName,
    METH_FASTCALL | METH_KEYWORDS};

typedef struct {
    const char *module;
    PyMethodDef *ours;
    /* where to keep CPython's own function */
    PyObject **original;
} ModulePatch;

static const ModulePatch module_patches[] = {
    /* sys._getframe, which inspect.currentframe, logging, warnings and
       traceback use */
    {"sys", &sys_getframe, &cpython_sys_getframe},
    /* The module of a frame's function, which enum, typing and
       namedtuple use to set __module__ */
    {"sys", &sys_getframemodulename, &cpython_sys_getframemodulename},
    /* They read the frame through _PyEval_GetFrame, which isn't exported
       (bltinmodule.c; dir through object.c:_dir_locals) */
    {"builtins", &builtin_eval, &cpython_builtin_eval},
    {"builtins", &builtin_exec, &cpython_builtin_exec},
    {"builtins", &builtin_globals, &cpython_builtin_globals},
    {"builtins", &builtin_locals, &cpython_builtin_locals},
    {"builtins", &builtin_vars, &cpython_builtin_vars},
    {"builtins", &builtin_dir, &cpython_builtin_dir},
};

/* Ours is bound as CPython's is, and takes its docstring, and with it the
   signature that inspect reads. */
static bool
replace_in_module(const ModulePatch *patch)
{
    PyObject *module = PyImport_ImportModule(patch->module);
    if (module == NULL) {
        return false;
    }
    PyObject *original = PyObject_GetAttrString(module, patch->ours->ml_name);
    if (original == NULL || !PyCFunction_Check(original)) {
        Py_XDECREF(original);
        Py_DECREF(module);
        return false;
    }
    PyCFunctionObject *cpython = (PyCFunctionObject *)original;
    patch->ours->ml_doc = cpython->m_ml->ml_doc;
    PyObject *ours =
        PyCFunction_NewEx(patch->ours, cpython->m_self, cpython->m_module);
    bool replaced =
        ours != NULL &&
        PyObject_SetAttrString(module, patch->ours->ml_name, ours) == 0;
    Py_XDECREF(ours);
    Py_DECREF(module);
    if (replaced) {
        *patch->original = original; /* kept for good */
    }
    else {
        Py_DECREF(original);
    }
    return replaced;
}

/* Types whose tp_new reads the frame for the module of the function making
   the object (caller() in typevarobject.c and sentinelobject.c). Ours
   replaces the type's tp_new pointer, which type calls and __new__ both
   read. */

static newfunc cpython_typevar_new;
static newfunc cpython_paramspec_new;
static newfunc cpython_typevartuple_new;
static newfunc cpython_typealiastype_new;
static newfunc cpython_sentinel_new;

static PyObject *
LeTypeVar_New(PyTypeObject *type, PyObject *args, PyObject *keywords)
{
    update_frames();
    return cpython_typevar_new(type, args, keywords);
}

static PyObject *
LeParamSpec_New(PyTypeObject *type, PyObject *args, PyObject *keywords)
{
    update_frames();
    return cpython_paramspec_new(type, args, keywords);
}

static PyObject *
LeTypeVarTuple_New(PyTypeObject *type, PyObject *args, PyObject *keywords)
{
    update_frames();
    return cpython_typevartuple_new(type, args, keywords);
}

static PyObject *
LeTypeAliasType_New(PyTypeObject *type, PyObject *args, PyObject *keywords)
{
    update_frames();
    return cpython_typealiastype_new(type, args, keywords);
}

static PyObject *
LeSentinel_New(PyTypeObject *type, PyObject *args, PyObject *keywords)
{
    update_frames();
    return cpython_sentinel_new(type, args, keywords);
}

typedef struct {
    const char *module;
    const char *name;
    newfunc ours;
    /* where to keep CPython's own tp_new */
    newfunc *original;
} TypePatch;

static const TypePatch type_patches[] = {
    {"_typing", "TypeVar", LeTypeVar_New, &cpython_typevar_new},
    {"_typing", "ParamSpec", LeParamSpec_New, &cpython_paramspec_new},
    {"_typing", "TypeVarTuple", LeTypeVarTuple_New, &cpython_typevartuple_new},
    {"_typing", "TypeAliasType", LeTypeAliasType_New,
     &cpython_typealiastype_new},
    {"builtins", "sentinel", LeSentinel_New, &cpython_sentinel_new},
};

static bool
replace_new(const TypePatch *patch)
{
    PyObject *module = PyImport_ImportModule(patch->module);
    if (module == NULL) {
        return false;
    }
    PyObject *type = PyObject_GetAttrString(module, patch->name);
    Py_DECREF(module);
    if (type == NULL) {
        return false;
    }
    bool replaced = PyType_Check(type);
    if (replaced) {
        *patch->original = ((PyTypeObject *)type)->tp_new;
        ((PyTypeObject *)type)->tp_new = patch->ours;
    }
    Py_DECREF(type); /* the module keeps it */
    return replaced;
}

/* super() with no arguments reads the frame for __class__ and self
   (super_init_impl in typeobject.c). It's reached three ways:
   - calling super goes through its tp_vectorcall;
   - type.__call__ and subclasses of super go through its tp_init;
   - super.__init__ is a slot wrapper in super's dict, holding its own
     copy of CPython's tp_init in d_wrapped. */

static vectorcallfunc cpython_super_vectorcall;
static initproc cpython_super_init;

static PyObject *
LeSuper_Vectorcall(PyObject *type, PyObject *const *args, size_t count,
                   PyObject *keywords)
{
    update_frames();
    return cpython_super_vectorcall(type, args, count, keywords);
}

static int
LeSuper_Init(PyObject *self, PyObject *args, PyObject *keywords)
{
    update_frames();
    return cpython_super_init(self, args, keywords);
}

static void
replace_super(void)
{
    cpython_super_vectorcall = PySuper_Type.tp_vectorcall;
    PySuper_Type.tp_vectorcall = LeSuper_Vectorcall;
    cpython_super_init = PySuper_Type.tp_init;
    PySuper_Type.tp_init = LeSuper_Init;
    /* tp_dict is NULL in static types; PyType_GetDict gives the dict */
    PyObject *dict = PyType_GetDict(&PySuper_Type);
    PyObject *init = PyDict_GetItemString(dict, "__init__");
    if (init != NULL && Py_IS_TYPE(init, &PyWrapperDescr_Type)) {
        ((PyWrapperDescrObject *)init)->d_wrapped = LeSuper_Init;
    }
    Py_DECREF(dict);
}

/* The frame object's attributes that read the running frame
   (frameobject.c:frame_getsetlist). Each is a getset descriptor in the
   frame type's dict, holding a pointer to CPython's PyGetSetDef: ours
   replaces that pointer, keeping CPython's setter and docstring. */

static getter cpython_frame_back;
static getter cpython_frame_locals;
static getter cpython_frame_lineno;
static getter cpython_frame_lasti;

static PyObject *
LeFrame_GetBackAttribute(PyObject *frame, void *closure)
{
    update_frames();
    return cpython_frame_back(frame, closure);
}

static PyObject *
LeFrame_GetLocalsAttribute(PyObject *frame, void *closure)
{
    update_frames();
    return cpython_frame_locals(frame, closure);
}

static PyObject *
LeFrame_GetLinenoAttribute(PyObject *frame, void *closure)
{
    update_frames();
    return cpython_frame_lineno(frame, closure);
}

static PyObject *
LeFrame_GetLastiAttribute(PyObject *frame, void *closure)
{
    update_frames();
    return cpython_frame_lasti(frame, closure);
}

typedef struct {
    const char *name;
    getter ours;
    /* where to keep CPython's own getter */
    getter *original;
} AttributePatch;

static const AttributePatch frame_attribute_patches[] = {
    {"f_back", LeFrame_GetBackAttribute, &cpython_frame_back},
    {"f_locals", LeFrame_GetLocalsAttribute, &cpython_frame_locals},
    {"f_lineno", LeFrame_GetLinenoAttribute, &cpython_frame_lineno},
    {"f_lasti", LeFrame_GetLastiAttribute, &cpython_frame_lasti},
};

/* the PyGetSetDefs ours point to, kept for good */
static PyGetSetDef
    frame_attributes[sizeof(frame_attribute_patches) / sizeof(AttributePatch)];

static void
replace_frame_attributes(void)
{
    PyObject *dict = PyType_GetDict(&PyFrame_Type);
    for (size_t i = 0; i < Py_ARRAY_LENGTH(frame_attribute_patches); i++) {
        const AttributePatch *patch = &frame_attribute_patches[i];
        PyObject *descriptor = PyDict_GetItemString(dict, patch->name);
        if (descriptor == NULL ||
            !Py_IS_TYPE(descriptor, &PyGetSetDescr_Type)) {
            continue;
        }
        PyGetSetDescrObject *getset = (PyGetSetDescrObject *)descriptor;
        frame_attributes[i] = *getset->d_getset;
        frame_attributes[i].get = patch->ours;
        *patch->original = getset->d_getset->get;
        getset->d_getset = &frame_attributes[i];
    }
    Py_DECREF(dict);
}

/* A patch that can't be made leaves CPython's function as it is. */
void
framepatch_init(void)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(frame_patches); i++) {
        const FramePatch *patch = &frame_patches[i];
        *patch->original = patch_entry(patch->cpython, patch->ours);
    }
    for (size_t i = 0; i < Py_ARRAY_LENGTH(module_patches); i++) {
        if (!replace_in_module(&module_patches[i])) {
            PyErr_Clear();
        }
    }
    for (size_t i = 0; i < Py_ARRAY_LENGTH(type_patches); i++) {
        if (!replace_new(&type_patches[i])) {
            PyErr_Clear();
        }
    }
    replace_super();
    replace_frame_attributes();
}
