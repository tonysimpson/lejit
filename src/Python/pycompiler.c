#include "pycompiler.h"
#include "../bytecode.h"
#include "../codemanager.h"
#include "../dispatcher.h"
#include "../eval_hook.h"
#include "../framepatch.h"
#include "../globalcells.h"
#include "../mergepoints.h"
#include "../processor.h"
#include "../psyfunc.h"
#include "../pycodegen.h"

#include "../Objects/pabstract.h"
#include "../Objects/pdictobject.h"
#include "../Objects/pfuncobject.h"
#include "../Objects/plistobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/pboolobject.h"
#include "../Objects/ptupleobject.h"

#include "pyframe.h"
#include <messages.h> /* made by setup.py */
#include <ipyencoding.h>
#define Py_BUILD_CORE
#include <internal/pycore_hashtable.h>  /* direct_call_sites */
#include <internal/pycore_intrinsics.h> /* _PyIntrinsics_UnaryFunctions */
#include <internal/pycore_lazyimportobject.h>
/* _PyObject_GetMethod */
#include <internal/pycore_object.h>
/* _PyUnicode_JoinArray */
#include <internal/pycore_unicodeobject.h>
/* MAKE_FUNCTION_DEFAULTS and the others */
#include <internal/pycore_opcode_utils.h>
/* _PyEval_CheckExceptTypeValid, _Py_SpecialMethods */
#include <internal/pycore_ceval.h>
#undef Py_BUILD_CORE

#define KNOWN_VAR(type, varname, loc)                                         \
    type varname = (type)(CompileTime_Get(loc->source)->value)

/*****************************************************************/
/***   Meta functions                                          ***/

/* the meta version of each C function, by its address, in a table that
   never calls Python, so a lookup gives the same answer even when the
   compiler runs at the C stack limit, where a dict's compare would fail */
static _Py_hashtable_t *metas;

void
Psyco_DefineMeta(void *c_function, void *psyco_function)
{
    if (metas == NULL) {
        metas = _Py_hashtable_new(_Py_hashtable_hash_ptr,
                                  _Py_hashtable_compare_direct);
        if (metas == NULL) {
            OUT_OF_MEMORY();
        }
    }
    if (c_function == NULL) {
        return; /* a slot the type doesn't have */
    }
    if (_Py_hashtable_set(metas, c_function, psyco_function) < 0) {
        OUT_OF_MEMORY();
    }
}

void *
Psyco_Lookup(void *c_function)
{
    return metas == NULL ? NULL : _Py_hashtable_get(metas, c_function);
}

PyObject *
Psyco_DefineMetaModule(char *modulename)
{
    PyObject *module = PyImport_ImportModule(modulename);
    if (module == NULL) {
        PyErr_Clear();
    }
    return module;
}

PyObject *
Psyco_GetModuleObject(PyObject *module, char *name,
                      PyTypeObject *expected_type)
{
    PyObject *fobj;
    if (module == NULL) {
        return NULL;
    }

    fobj = PyObject_GetAttrString(module, name);
    if (fobj == NULL) {
        PyErr_Clear();
        return NULL;
    }
    if (expected_type != NULL && !PyObject_TypeCheck(fobj, expected_type)) {
        Py_DECREF(fobj);
        fobj = NULL;
    }
    return fobj;
}

PyCFunction
Psyco_DefineModuleFn(PyObject *module, char *meth_name, int meth_flags,
                     void *meta_fn)
{
    PyCFunction f;
    PyObject *fobj =
        Psyco_GetModuleObject(module, meth_name, &PyCFunction_Type);
    if (fobj == NULL) {
        return NULL;
    }

    if (PyCFunction_GET_FLAGS(fobj) != meth_flags) {
        f = NULL;
    }
    else {
        f = PyCFunction_GET_FUNCTION(fobj);
        Psyco_DefineMeta(f, meta_fn);
    }
    Py_DECREF(fobj);
    return f;
}

PyCFunction
Psyco_DefineModuleC(PyObject *module, char *meth_name, int meth_flags,
                    void *meta_fn, void *meta_type_new)
{
    PyObject *o = Psyco_GetModuleObject(module, meth_name, NULL);
    if (o == NULL) {
        return NULL;
    }
    if (PyType_Check(o) && ((PyTypeObject *)o)->tp_new != NULL) {
        /* maps a callable type */
        Psyco_DefineMeta(((PyTypeObject *)o)->tp_new, meta_type_new);
        return NULL;
    }
    else {
        return Psyco_DefineModuleFn(module, meth_name, meth_flags, meta_fn);
    }
}

Value *
Psyco_Meta1x(CompilerState *state, void *c_function, int flags,
             const char *arguments, long a1)
{
    void *psyco_fn = Psyco_Lookup(c_function);
    if (psyco_fn == NULL) {
        return psyco_generic_call(state, c_function, flags, arguments, a1);
    }
    else {
        return ((Value *(*)(CompilerState *, long))(psyco_fn))(state, a1);
    }
}

Value *
Psyco_Meta2x(CompilerState *state, void *c_function, int flags,
             const char *arguments, long a1, long a2)
{
    void *psyco_fn = Psyco_Lookup(c_function);
    if (psyco_fn == NULL) {
        return psyco_generic_call(state, c_function, flags, arguments, a1, a2);
    }
    else {
        return ((Value *(*)(CompilerState *, long, long))(psyco_fn))(state, a1,
                                                                     a2);
    }
}

Value *
Psyco_Meta3x(CompilerState *state, void *c_function, int flags,
             const char *arguments, long a1, long a2, long a3)
{
    void *psyco_fn = Psyco_Lookup(c_function);
    if (psyco_fn == NULL) {
        return psyco_generic_call(state, c_function, flags, arguments, a1, a2,
                                  a3);
    }
    else {
        return ((Value *(*)(CompilerState *, long, long, long))(psyco_fn))(
            state, a1, a2, a3);
    }
}

int
psyco_pyobj_atcompiletime_mega(CompilerState *state, Value *value,
                               PyObject **out)
{
    if (!Value_Compute(value, state)) {
        return -1;
    }
    if (is_runtime(value->source)) {
        if (value->source & RunTime_Megamorphic) {
            return 0;
        }
        Exception_Promote(state, value, &psyco_nonfixed_pyobj_promotion_mega);
        return -1;
    }
    else {
        KnownSource *sk = CompileTime_Get(value->source);
        sk->refcount1_flags |= SkFlagFixed;
        *out = (PyObject *)sk->value;
        return 1;
    }
}

/***************************************************************/
/***   CompilerFrame                                            ***/

void
CompilerFrame_Build(CompilerState *state, PyObject *merge_points)
{
    /* rebuild the data in the CompilerFrame */
    int i;
    PyCodeObject *co = state->frame.co;
    int stack_base = state->values.count - co->co_stacksize;
    for (i = stack_base; i < state->values.count; i++) {
        if (state->values.items[i] == NULL) {
            break;
        }
    }
    state->frame.stack_base = stack_base;
    state->frame.stack_level = i - stack_base;
    state->frame.merge_points = merge_points;
}

/*****************************************************************/
/***   Exceptions of the path being compiled                 ***/

VirtualSource ERtPython; /* Exception raised by Python */
VirtualSource EReturn;   /* 'return' statement */
VirtualSource EInline;   /* request to inline a function */

void
Exception_SetString(CompilerState *state, PyObject *e, const char *text)
{
    PyObject *s = PyUnicode_FromString(text);
    if (s == NULL) {
        OUT_OF_MEMORY();
    }
    Exception_SetObject(state, e, s);
}

static Value *PsycoException_New(PyObject *type, Value *args);

/* the arguments for an exception raised with 'v', as PyErr_SetObject takes
   it: a tuple is the arguments, None is none, anything else the one
   argument. Takes the reference to 'v'. */
static Value *
exception_args(PyObject *v)
{
    Value *item;
    Value *args;
    if (PyTuple_Check(v)) {
        return Value_New(CompileTime_NewSk(sk_new((long)v, SkFlagPyObj)));
    }
    if (v == Py_None) {
        return PsycoTuple_New(0, NULL);
    }
    item = Value_New(CompileTime_NewSk(sk_new((long)v, SkFlagPyObj)));
    args = PsycoTuple_New(1, &item);
    Value_Decref(item, NULL);
    return args;
}

void
Exception_SetObject(CompilerState *state, PyObject *e, PyObject *v)
{
    Exception_SetArgs(state, e, exception_args(v));
}

void
Exception_SetArgs(CompilerState *state, PyObject *e, Value *args)
{
    Exception_Raise(state, Value_New(CompileTime_New((long)e)),
                    PsycoException_New(e, args));
}

void
Exception_Promote(CompilerState *state, Value *value, Promotion *promotion)
{
    Value_Incref(value);
    Exception_Raise(state, Value_New(VirtualTime_New(&promotion->header)),
                    value);
}

void
Exception_SetFormat(CompilerState *state, PyObject *e, const char *fmt, ...)
{
    PyObject *s;
    va_list vargs;

    va_start(vargs, fmt);
    s = PyUnicode_FromFormatV(fmt, vargs);
    va_end(vargs);

    if (s == NULL) {
        OUT_OF_MEMORY();
    }
    Exception_SetObject(state, e, s);
}

Value *
PsycoErr_ExceptionMatches(CompilerState *state, PyObject *e)
{
    Value *result;
    if (Exception_Is(state, &ERtPython)) {
        /* Exception raised by Python, emit a call to
           PyErr_ExceptionMatches() */
        result = psyco_generic_call(state, PyErr_ExceptionMatches,
                                    CfReturnTypeInt, "l", (long)e);
    }
    else if (Exception_IsPython(state)) {
        /* Exception virtually set, that is, present in the CompilerState
           but not actually set at run-time by Python's PyErr_SetXxx */
        result = psyco_generic_call(state, PyErr_GivenExceptionMatches,
                                    CfPure | CfReturnTypeInt, "vl",
                                    state->frame.exc, (long)e);
    }
    else { /* a return or a promotion matches no exception class */
        result = Value_Zero();
    }
    return result;
}

/* drops the exception, leaving one set at run time set */
static inline void
forget_exception(CompilerState *state)
{
    extra_assert(Exception_Occurred(state));
    if (state->frame.val != NULL) {
        Value_Decref(state->frame.val, state);
        state->frame.val = NULL;
    }
    Value_Decref(state->frame.exc, state);
    state->frame.exc = NULL;
}

void
Exception_Clear(CompilerState *state)
{
    if (Exception_Is(state, &ERtPython)) {
        /* Clear the Python exception set at run-time */
        psyco_generic_call(state, PyErr_Clear, CfNoReturnValue, "");
    }
    forget_exception(state);
}

void
psyco_virtualize_exception(CompilerState *state)
{
    /* fetch a Python exception set at compile-time (that is, now)
       and raise it in the code being compiled (typically to be raised
       at run-time). Only its class and arguments are kept, so that
       a new exception object is made each time it is raised. */
    PyObject *raised = PyErr_GetRaisedException();
    PyObject *args;
    extra_assert(raised != NULL);

    args = PyException_GetArgs(raised);
    Exception_SetObject(state, (PyObject *)Py_TYPE(raised), args);
    Py_DECREF(raised);
}

/* If the current Python exception is virtual, raise it for real: its
   value is the exception */
static bool
raise_virtual_exception(CompilerState *state)
{
    if (!Exception_Is(state, &ERtPython)) {
        if (psyco_generic_call(state, PyErr_SetObject, CfNoReturnValue, "vv",
                               state->frame.exc, state->frame.val) == NULL) {
            return false;
        }
        forget_exception(state);
        Exception_Raise(state, Value_New(VirtualTime_New(&ERtPython)), NULL);
    }
    return true;
}

static void
cimpl_add_traceback(PyCodeObject *code, PyObject *globals, int lasti)
{
    PyObject *raised = PyErr_GetRaisedException();
    PyFrameObject *f = PyFrame_New(PyThreadState_Get(), code, globals, NULL);
    if (f == NULL) {
        /* the new error replaces the exception */
        Py_DECREF(raised);
        return;
    }
    f->f_frame->instr_ptr = _PyCode_CODE(code) + lasti / CODE_UNIT;
    PyErr_SetRaisedException(raised);
    PyTraceBack_Here(f);
    Py_DECREF(f);
}

/* Puts the locals of compiled code in its frame, for whatever reads them
   there: a traceback, locals(), eval(), frame.f_locals. 'locals' has one
   item for each local, NULL if it is unbound. */
static void
store_locals(_PyInterpreterFrame *frame, PyObject **locals, int count)
{
    if (count == 0) {
        return;
    }
    _PyStackRef old[count];
    int changed = 0;
    /* all the new values are taken before the old ones are released, which
       can run any code. A slot that holds its value already is left. */
    for (int i = 0; i < count; i++) {
        if (PyStackRef_AsPyObjectBorrow(frame->localsplus[i]) != locals[i]) {
            old[changed++] = frame->localsplus[i];
            frame->localsplus[i] = locals[i] == NULL
                                       ? PyStackRef_NULL
                                       : PyStackRef_FromPyObjectNew(locals[i]);
        }
    }
    for (int i = 0; i < changed; i++) {
        PyStackRef_XCLOSE(old[i]);
    }
}

/* Whether the calling code's frame has a frame object, which someone could
   read with no patch between. A frame that isn't the current one isn't set
   up, so that is checked too. */
static bool
calling_frame_has_object(PyThreadState *tstate)
{
    _PyInterpreterFrame *current = tstate->current_frame;
    return current->frame_obj != NULL && calling_frame() == current;
}

/* The calling code's frame, set up first if it isn't already, as a reader
   would do it (framepatch.c:update_frames). Gives NULL if that failed. */
static _PyInterpreterFrame *
set_up_calling_frame(PyThreadState *tstate)
{
    _PyInterpreterFrame *frame = calling_frame();
    if (frame != tstate->current_frame) {
        update_frames();
    }
    return frame == tstate->current_frame ? frame : NULL;
}

/* Adds the frame of the compiled code to the traceback, after storing its
   locals in the frame, as ceval keeps them */
static void
cimpl_add_frame_traceback(PyObject **locals, int count, int lasti)
{
    PyObject *raised = PyErr_GetRaisedException();
    _PyInterpreterFrame *frame = set_up_calling_frame(PyThreadState_Get());
    PyFrameObject *f;
    if (frame == NULL) {
        /* the exception goes on without this frame's line */
        PyErr_SetRaisedException(raised);
        return;
    }
    store_locals(frame, locals, count);
    frame->instr_ptr = _PyFrame_GetBytecode(frame) + lasti / CODE_UNIT;
    f = _PyFrame_GetFrameObject(frame);
    if (f == NULL) {
        /* the new error replaces the exception */
        Py_DECREF(raised);
        return;
    }
    PyErr_SetRaisedException(raised);
    PyTraceBack_Here(f);
}

/* The locals, cells and free variables, for store_locals: an array to pass
   as 'i'. A local known to
   be unbound is known to be 0, which is NULL. */
static ValueArray *
frame_locals(CompilerState *state)
{
    int count = state->frame.co->co_nlocalsplus;
    ValueArray *locals = ValueArray_New(count);
    for (int i = 0; i < count; i++) {
        locals->items[i] = LOCALS_ARRAY[i];
    }
    return locals;
}

/* The locals to store in the frame for an exception at 'position': none
   if a handler in this function catches it. The frame goes on, and its
   locals are stored when something can read them: at a call, at return,
   or at the RERAISE where the exception leaves. */
static ValueArray *
locals_for_exception(CompilerState *state, int position)
{
    ExceptionHandler handler;
    if (find_exception_handler(state->frame.co, position, &handler)) {
        return ValueArray_New(0);
    }
    return frame_locals(state);
}

/* record a traceback entry for the current Python exception */
static inline void
PsycoTraceBack_Here(CompilerState *state, int lasti)
{
    if (!raise_virtual_exception(state)) {
        return;
    }
    if (is_inlining(state)) {
        /* inlined code has no frame of its own */
        psyco_generic_call(state, cimpl_add_traceback, CfNoReturnValue, "lvl",
                           (long)state->frame.co, GLOBALS(), (long)lasti);
    }
    else {
        ValueArray *locals = locals_for_exception(state, lasti);
        psyco_generic_call(state, cimpl_add_frame_traceback, CfNoReturnValue,
                           "ill", locals, (long)locals->count, (long)lasti);
        ValueArray_Release(locals);
    }
}

/***************************************************************/
/***   Virtual exceptions                                    ***/

/* A virtual exception: what calling its class with 'args' makes, laid out
   as BaseException is. One more item: the place it was raised at, when a
   handler in this function catches it. Made then, it is raised there, with
   its traceback entry and the exception handled then as its context, and
   caught again. Then, for the AttributeError of a missing attribute, which
   has no 'args': the object and the attribute's name, from which the
   message and its 'obj' and 'name' are made. */
#define EXC_args DEF_FIELD(PyBaseExceptionObject, PyObject *, args, OB_type)
#define iEXC_ARGS FIELD_INDEX(EXC_args)
#define iEXC_RAISED_AT FIELDS_TOTAL(EXC_args)
#define iEXC_ATTR_OBJ (iEXC_RAISED_AT + 1)
#define iEXC_ATTR_NAME (iEXC_RAISED_AT + 2)
#define EXC_TOTAL (iEXC_RAISED_AT + 3)

static VirtualSource psyco_computed_exception;

/* an exception of class 'type' made with 'args', a tuple (taking the
   reference), or with no 'args' for an AttributeError of a missing
   attribute */
static Value *
PsycoException_New(PyObject *type, Value *args)
{
    Value *v = Value_New(VirtualTime_New(&psyco_computed_exception));
    v->array = ValueArray_New(EXC_TOTAL);
    v->array->items[iOB_TYPE] = Value_New(CompileTime_New((long)type));
    v->array->items[iEXC_ARGS] = args;
    return v;
}

static bool
is_virtual_exception(Value *v)
{
    return v != NULL &&
           v->source == VirtualTime_New(&psyco_computed_exception);
}

/* type(*arguments), as _PyErr_SetKeyError makes a KeyError */
static PyObject *
cimpl_new_exception(PyObject *type, PyObject **arguments, int count)
{
    return PyObject_Vectorcall(type, arguments, count, NULL);
}

/* raises 'exception' as ceval would have at 'lasti' in this frame, and
   catches it again */
static PyObject *
cimpl_raise_caught(PyObject *exception, int lasti)
{
    PyErr_SetObject((PyObject *)Py_TYPE(exception), exception);
    /* a handler catches it, so the frame's locals aren't stored */
    cimpl_add_frame_traceback(NULL, 0, lasti);
    return PyErr_GetRaisedException();
}

/* the AttributeError PyObject_GetAttr raises where 'obj' has no attribute
   'name' */
static PyObject *
cimpl_new_attribute_error(PyObject *obj, PyObject *name)
{
    PyErr_Format(PyExc_AttributeError, MESSAGE_NO_ATTRIBUTE,
                 Py_TYPE(obj)->tp_name, name);
    _PyObject_SetAttributeErrorContext(obj, name);
    return PyErr_GetRaisedException();
}

void
Exception_SetAttributeError(CompilerState *state, Value *obj, Value *name)
{
    Value *v = PsycoException_New(PyExc_AttributeError, NULL);
    Value_Incref(obj);
    Value_Incref(name);
    v->array->items[iEXC_ATTR_OBJ] = obj;
    v->array->items[iEXC_ATTR_NAME] = name;
    Exception_Raise(state,
                    Value_New(CompileTime_New((long)PyExc_AttributeError)), v);
}

/* the exception object, from its class and arguments */
static Value *
new_exception(CompilerState *state, Value *v)
{
    Value *type = v->array->items[iOB_TYPE];
    Value *args = v->array->items[iEXC_ARGS];
    int count;
    ValueArray *arguments;
    Value *exception;
    if (args == NULL) {
        return psyco_generic_call(
            state, cimpl_new_attribute_error, CfCommonNewRefPyObject, "vv",
            v->array->items[iEXC_ATTR_OBJ], v->array->items[iEXC_ATTR_NAME]);
    }
    count = PsycoTuple_Load(args);
    if (count < 0) {
        /* a long tuple of constants */
        return psyco_generic_call(state, PyObject_Call, CfCommonNewRefPyObject,
                                  "vvl", type, args, 0L);
    }
    arguments = ValueArray_New(count);
    for (int i = 0; i < count; i++) {
        arguments->items[i] = PsycoTuple_GET_ITEM(args, i);
    }
    exception =
        psyco_generic_call(state, cimpl_new_exception, CfCommonNewRefPyObject,
                           "vil", type, arguments, (long)count);
    ValueArray_Release(arguments);
    return exception;
}

static bool
compute_exception(CompilerState *state, Value *v)
{
    Value *raised_at = v->array->items[iEXC_RAISED_AT];
    Value *exception;
    if (raised_at != NULL) {
        /* it is raised as the exception handled then is: the writes
           waiting are made first, which may make this exception too */
        if (!psyco_write_exc_info(state)) {
            return false;
        }
        if (!is_virtualtime(v->source)) {
            return true;
        }
    }
    exception = new_exception(state, v);
    if (exception == NULL) {
        return false;
    }
    if (raised_at != NULL) {
        Value *caught = psyco_generic_call(state, cimpl_raise_caught,
                                           CfCommonNewRefPyObjectNoError, "vv",
                                           exception, raised_at);
        Value_Decref(exception, state);
        if (caught == NULL) {
            return false;
        }
        exception = caught;
    }
    Value_Move(state, v, exception);
    return true;
}

/* Whether the exception can be caught as a virtual object: a
   handler in this function catches it, and its class is one of Python's
   own, which only runs C to make it */
static bool
catches_virtual_exception(CompilerState *state)
{
    ExceptionHandler handler;
    PyObject *type;
    if (is_inlining(state) || !is_virtual_exception(state->frame.val)) {
        return false;
    }
    type = (PyObject *)CompileTime_Get(state->frame.exc->source)->value;
    if (PyType_HasFeature((PyTypeObject *)type, Py_TPFLAGS_HEAPTYPE)) {
        return false;
    }
    return find_exception_handler(state->frame.co, state->frame.next_instr,
                                  &handler);
}

/* the exception raised, caught by a handler here: raised at
   'lasti' */
static Value *
caught_exception(CompilerState *state, int lasti)
{
    Value *v = state->frame.val;
    Value_Incref(v);
    v->array->items[iEXC_RAISED_AT] = Value_New(CompileTime_New(lasti));
    return v;
}

/***************************************************************/
/***   The exception being handled, written late             ***/

/* PUSH_EXC_INFO makes the exception caught the one being handled, in the
   thread's exc_info, and puts the one it replaces under it on the stack.
   For a virtual exception the write waits for a call, which could see it.
   Until then, the place on the stack holds a virtual value, the write still
   to do, whose one item is the exception caught. POP_EXCEPT then has
   nothing to undo. */
#define iWRITE_EXCEPTION 0

static VirtualSource psyco_computed_exc_info_write;

/* as ceval's PUSH_EXC_INFO: returns the exception handled before, or None */
static PyObject *
cimpl_push_exc_info(PyObject *exception)
{
    _PyErr_StackItem *exc_info = PyThreadState_Get()->exc_info;
    PyObject *previous = exc_info->exc_value;
    exc_info->exc_value = Py_NewRef(exception);
    return previous == NULL ? Py_None : previous;
}

static bool
is_exc_info_write(Value *v)
{
    return v != NULL &&
           v->source == VirtualTime_New(&psyco_computed_exc_info_write);
}

/* the write, which leaves the exception handled before in its place */
static bool
write_exc_info(CompilerState *state, Value *v)
{
    Value *exception = v->array->items[iWRITE_EXCEPTION];
    Value *previous;
    /* the exception is made first: its context is the one handled before */
    if (!Value_Compute(exception, state)) {
        return false;
    }
    previous =
        psyco_generic_call(state, cimpl_push_exc_info,
                           CfCommonNewRefPyObjectNoError, "v", exception);
    if (previous == NULL) {
        return false;
    }
    ValueArray_Delete(v->array, state);
    v->array = NullArray;
    Value_Move(state, v, previous);
    return true;
}

bool
psyco_write_exc_info(CompilerState *state)
{
    bool written = true;
    if (state->frame.writing_exc_info) {
        /* this is one of the calls the writes make */
        return true;
    }
    state->frame.writing_exc_info = true;
    /* in the order they were caught, so that each is made with the one
       caught before as its context */
    for (int i = 0; i < state->frame.stack_level && written; i++) {
        Value *v = state->values.items[state->frame.stack_base + i];
        if (is_exc_info_write(v)) {
            written = write_exc_info(state, v);
        }
    }
    state->frame.writing_exc_info = false;
    return written;
}

/* Whether 'array' holds a virtual exception, apart from in 'write' */
static bool
holds_virtual_exception(ValueArray *array, Value *write)
{
    for (int i = 0; i < array->count; i++) {
        Value *v = array->items[i];
        if (v == NULL || v == write) {
            continue;
        }
        if (v->source == VirtualTime_New(&psyco_computed_exception) ||
            holds_virtual_exception(v->array, write)) {
            return true;
        }
    }
    return false;
}

/* makes the virtual exceptions in 'array' */
static bool
make_virtual_exceptions(CompilerState *state, ValueArray *array)
{
    for (int i = 0; i < array->count; i++) {
        Value *v = array->items[i];
        if (v == NULL) {
            continue;
        }
        if (v->source == VirtualTime_New(&psyco_computed_exception) &&
            !Value_Compute(v, state)) {
            return false;
        }
        if (!make_virtual_exceptions(state, v->array)) {
            return false;
        }
    }
    return true;
}

/* POP_EXCEPT for a write never made, with no other virtual exception:
   there is nothing to put back. The write becomes None, so that no copy of
   it is made later. */
static void
drop_exc_info_write(CompilerState *state, Value *write)
{
    ValueArray_Delete(write->array, state);
    write->array = NullArray;
    Value_Move(state, write, Value_None());
}

/* whatever makes the write real makes all the writes waiting */
static bool
compute_exc_info_write(CompilerState *state, Value *v)
{
    if (state->frame.writing_exc_info) {
        return write_exc_info(state, v);
    }
    return psyco_write_exc_info(state);
}

/***************************************************************/
/***                      Initialization                       ***/
/***************************************************************/

KnownSource psyco_skZero;  /* known value 0 */
KnownSource psyco_skOne;   /* known value 1 */
KnownSource psyco_skNone;  /* known value 'Py_None' */
KnownSource psyco_skFalse; /* known value 'Py_False' */
KnownSource psyco_skTrue;  /* known value 'Py_True' */
KnownSource psyco_skNotImplemented;

static PyObject *s_builtin_object; /* intern string '__builtins__' */
static PyObject *empty_string;     /* "", which BUILD_STRING joins with */

void
psyco_pycompiler_init(void)
{
    s_builtin_object = PyUnicode_InternFromString("__builtins__");
    empty_string = PyUnicode_FromString("");

    psyco_skZero.refcount1_flags = SkFlagFixed;
    psyco_skZero.value = (long)0;
    psyco_skOne.refcount1_flags = SkFlagFixed;
    psyco_skOne.value = (long)1;
    psyco_skNone.refcount1_flags = SkFlagFixed;
    psyco_skNone.value = (long)Py_None;
    psyco_skFalse.refcount1_flags = SkFlagFixed;
    psyco_skFalse.value = (long)Py_False;
    psyco_skTrue.refcount1_flags = SkFlagFixed;
    psyco_skTrue.value = (long)Py_True;
    psyco_skNotImplemented.refcount1_flags = SkFlagFixed;
    psyco_skNotImplemented.value = (long)Py_NotImplemented;

    ERtPython = psyco_vsource_not_important;
    EReturn = psyco_vsource_not_important;
    EInline = psyco_vsource_not_important;

    /* an exception is mutable: it is made real before a call */
    INIT_SVIRTUAL_NOCALL(psyco_computed_exception, compute_exception, 1);
    INIT_SVIRTUAL_NOCALL(psyco_computed_exc_info_write, compute_exc_info_write,
                         1);
}

/***************************************************************/
/***                          Compiler                         ***/
/***************************************************************/

#define CHKSTACK(n)                                                           \
    extra_assert(0 <= state->frame.stack_level + (n) &&                       \
                 state->frame.stack_base + state->frame.stack_level + (n) <   \
                     state->values.count)

#define PUSH(v) (CHKSTACK(0), stack_a[state->frame.stack_level++] = v)
#define POP(targ)                                                             \
    do {                                                                      \
        CHKSTACK(-1);                                                         \
        targ = stack_a[--state->frame.stack_level];                           \
        stack_a[state->frame.stack_level] = NULL;                             \
    } while (0)
#define NTOP(n) (CHKSTACK(-(n)), stack_a[state->frame.stack_level - (n)])
#define TOP() NTOP(1)
#define POP_DECREF()                                                          \
    do {                                                                      \
        Value *v1;                                                            \
        POP(v1);                                                              \
        Value_Decref(v1, state);                                              \
    } while (0)

#define GETCONST(i) (PyTuple_GET_ITEM(co->co_consts, i))
#define GETNAMEV(i) (PyTuple_GET_ITEM(co->co_names, i))

#define GETLOCAL(i) (LOCALS_ARRAY[i])
/* the old value is released after the local is set, as in ceval: its free
   may run Python, which may read the local */
#define SETLOCAL(i, v)                                                        \
    do {                                                                      \
        Value *_old = GETLOCAL(i);                                            \
        GETLOCAL(i) = v;                                                      \
        Value_Decref(_old, state);                                            \
    } while (0)

#define STACK_POINTER() (stack_a + state->frame.stack_level)
#define INSTR_OFFSET() (next_instr)
#define STACK_LEVEL() (state->frame.stack_level)

#define SAVE_NEXT_INSTR(nextinstr1) (state->frame.next_instr = (nextinstr1))

/***************************************************************/
/***   LOAD_GLOBAL tricks                                    ***/

static void
mark_varying(CompilerState *state, PyObject *key)
{
    if (state->frame.changing_globals == NULL) {
        state->frame.changing_globals = PyDict_New();
        if (state->frame.changing_globals == NULL) {
            OUT_OF_MEMORY();
        }
    }
    if (PyDict_SetItem(state->frame.changing_globals, key, Py_True)) {
        OUT_OF_MEMORY();
    }
}

PyObject *
psy_get_builtins(PyObject *globals)
{
    static PyObject *minimal_builtins = NULL;
    PyObject *builtins;
    /* code copied from frameobject.c */
    builtins = PyDict_GetItem((PyObject *)globals, s_builtin_object);
    if (builtins) {
        if (PyDict_Check(builtins)) {
            goto done;
        }
        if (PyModule_Check(builtins)) {
            builtins = PyModule_GetDict(builtins);
            if (builtins) {
                psyco_assert(PyDict_Check(builtins));
                goto done;
            }
        }
    }
    /* No builtins!  Make up a minimal one
       Give them 'None', at least. */
    if (minimal_builtins == NULL) {
        minimal_builtins = PyDict_New();
        if (minimal_builtins == NULL ||
            PyDict_SetItemString(minimal_builtins, "None", Py_None) < 0) {
            OUT_OF_MEMORY();
        }
    }
    builtins = minimal_builtins;
done:
    return builtins;
}

/***************************************************************/
/***   Run-time implementation of various opcodes            ***/

/* the code of the following functions is "copy-pasted" from ceval.c */

#define NAME_ERROR_MSG "name '%.200s' is not defined"
#define UNBOUNDLOCAL_ERROR_MSG                                                \
    "local variable '%.200s' referenced before assignment"

/* The NameError keeps the name, for the "Did you mean" suggestions */
static void
name_error(PyObject *name)
{
    PyObject *exc;
    PyErr_Format(PyExc_NameError, NAME_ERROR_MSG, PyUnicode_AsUTF8(name));
    exc = PyErr_GetRaisedException();
    (void)PyObject_SetAttrString(exc, "name", name);
    PyErr_SetRaisedException(exc);
}

/* ceval.c's _PyEval_LoadGlobalStackRef for dicts. A lazy import (PEP 810)
   is replaced by its module, in the dict it was found in. */
static PyObject *
cimpl_load_global(PyObject *globals, PyObject *builtins, PyObject *name)
{
    PyObject *namespace = globals;
    PyObject *value;
    int found = PyDict_GetItemRef(globals, name, &value);
    if (found == 0) {
        namespace = builtins;
        found = PyDict_GetItemRef(builtins, name, &value);
        if (found == 0) {
            name_error(name);
        }
    }
    if (found > 0 && PyLazyImport_CheckExact(value)) {
        PyObject *module =
            _PyLazyImport_Reify(PyThreadState_GET(), value, name, namespace);
        Py_DECREF(value);
        value = module;
    }
    return value;
}

/* Runs signal handlers, lets other threads run, and so on */
static int
cimpl_handle_pending(void)
{
    return _Py_HandlePending(PyThreadState_Get());
}

/* CALL and CALL_KW, with their part of the stack as ceval has it: the
   callable, self or NULL, then 'count' arguments, the last of them keyword
   arguments named by 'kwnames', or NULL if there are none. As ceval, it
   lets the callee use the slot before the arguments
   (PY_VECTORCALL_ARGUMENTS_OFFSET), which is self's when there is none. */
static PyObject *
vectorcall(PyObject **stack, int count, PyObject *kwnames)
{
    PyObject **arguments = stack + 2;
    if (stack[1] != NULL) {
        arguments--;
        count++;
    }
    if (kwnames != NULL) {
        count -= PyTuple_GET_SIZE(kwnames);
    }
    return PyObject_Vectorcall(
        stack[0], arguments, count | PY_VECTORCALL_ARGUMENTS_OFFSET, kwnames);
}

/* CALL or CALL_KW. A frame with a frame object is brought up to date
   first. Whoever holds the object can read the frame with no patch
   between, and the frame mustn't keep values the code has dropped. Other
   frames are brought up to date by what reads them
   (framepatch.c:update_frames). */
static PyObject *
cimpl_call(PyThreadState *tstate, PyObject **stack, int count,
           PyObject *kwnames)
{
    if (calling_frame_has_object(tstate)) {
        update_current_frame();
    }
    return vectorcall(stack, count, kwnames);
}

/* RETURN_VALUE, when the frame has a frame object: it keeps the locals and
   the line the frame had when it returned */
static void
cimpl_store_frame(PyObject **locals, int count, int position)
{
    _PyInterpreterFrame *frame = calling_frame();
    /* only a frame set up has a frame object (frame_object_exists) */
    extra_assert(frame == PyThreadState_Get()->current_frame);
    store_locals(frame, locals, count);
    frame->instr_ptr = _PyFrame_GetBytecode(frame) + position / CODE_UNIT;
}

/* A call made at run time: 'stack' holds the callable, self or NULL, and
   the 'count' arguments, with the keywords' names in 'kwnames' */
static Value *
call_at_run_time(CompilerState *state, ValueArray *stack, int count,
                 Value *kwnames)
{
    if (!make_unbuildable_locals_real(state)) {
        return NULL;
    }
    Value *tstate = thread_state(state);
    Value *result =
        psyco_generic_call(state, cimpl_call, CfCommonNewRefPyObject, "vilv",
                           tstate, stack, (long)count, kwnames);
    Value_Decref(tstate, state);
    return result;
}

/* What a direct call of a Python function known while compiling needs.
   It holds the function and its code, so that the code's entry point stays
   while the site does. */
typedef struct {
    PyFunctionObject *function;
    PyCodeObject *code;      /* the function's code when the site was made */
    EntryPoint *entry_point; /* for the function's globals and builtins */
} DirectCallSite;

/* The sites made, by function: a C table, as a Python dict could raise
   RecursionError when the call is compiled near the limit */
static _Py_hashtable_t *direct_call_sites;

/* The site for calling 'function' while its code is 'co', made the first
   time. A call is compiled again in each compile of its code and of the
   branches that follow, and they all share the site. A site isn't freed,
   as compiled code isn't: one for an earlier code of the function stays
   for the code that uses it. */
static DirectCallSite *
direct_call_site(PyFunctionObject *function, PyCodeObject *co,
                 EntryPoint *entry_point)
{
    if (direct_call_sites == NULL) {
        direct_call_sites = _Py_hashtable_new(_Py_hashtable_hash_ptr,
                                              _Py_hashtable_compare_direct);
        if (direct_call_sites == NULL) {
            OUT_OF_MEMORY();
        }
    }
    DirectCallSite *site = _Py_hashtable_get(direct_call_sites, function);
    if (site != NULL && site->code == co) {
        return site;
    }
    site = PyMem_Calloc(1, sizeof(DirectCallSite));
    if (site == NULL) {
        OUT_OF_MEMORY();
    }
    site->function = (PyFunctionObject *)Py_NewRef(function);
    site->code = (PyCodeObject *)Py_NewRef(co);
    site->entry_point = entry_point;
    if (_Py_hashtable_set(direct_call_sites, function, site) < 0) {
        OUT_OF_MEMORY();
    }
    return site;
}

Py_ssize_t
direct_call_site_count(void)
{
    return direct_call_sites == NULL ? 0
                                     : _Py_hashtable_len(direct_call_sites);
}

/* The first half of a direct call of the function of 'site', with its
   'count' positional arguments 'args', when it isn't done inline
   (enter_direct_call).

   It counts the call towards the recursion limits, but leaves the frame
   for later. The frame's space is 'frame', in the caller's machine stack,
   and it is only set up when something needs it
   (framepatch.c:update_frames). A closure's frame is set up now, because
   COPY_FREE_VARS reads the function from it.

   Gives the compiled code to call with the arguments.
   Gives NULL to call it slowly instead (cimpl_call_slowly): the compiled
   code isn't there yet, or can't run now.
   Gives NULL with an exception where entering failed: no stack left.

   The caller's frame is brought up to date first, as in cimpl_call. */
static MachineCode *
cimpl_enter_direct(PyThreadState *tstate, DirectCallSite *site,
                   PyObject **args, int count, _PyInterpreterFrame *frame)
{
    if (calling_frame_has_object(tstate)) {
        update_current_frame();
    }
    CodeBufferObject *codebuf = site->entry_point->codebuf;
    if (codebuf == NULL ||
        site->function->func_code != (PyObject *)site->code ||
        !can_run_compiled(tstate, site->code)) {
        return NULL;
    }
    if (site->code->co_nfreevars == 0) {
        return enter_compiled_call(tstate) ? codebuf->codestart : NULL;
    }
    init_function_frame(tstate, frame, site->function, args, count);
    if (!enter_compiled_frame(tstate, frame)) {
        clear_machine_stack_frame(frame);
        return NULL;
    }
    return codebuf->codestart;
}

/* The first half of a direct call. The usual case is done inline
   (enter_compiled_inline): a function with no free variables, called from
   a frame with no frame object. Anything else, or anything the inline
   checks stop, is cimpl_enter_direct's. Gives the compiled code to call,
   or 0 to call it slowly, and sets 'entered' to when it isn't 0, which the
   inline path has tested already. */
static Value *
enter_direct_call(CompilerState *state, DirectCallSite *site, Value *tstate,
                  Value *args, int count, Value *frame, Condition *entered)
{
    if (site->code->co_nfreevars == 0 &&
        !runtime_condition_f(state, frame_object_exists(state))) {
        Value *target = enter_compiled_inline(state, site->function,
                                              site->code, site->entry_point);
        Condition inline_entered = integer_non_null(state, target);
        if (inline_entered == CC_ERROR) {
            Value_Decref(target, state);
            return NULL;
        }
        if (runtime_condition_t(state, inline_entered)) {
            *entered = CC_ALWAYS_TRUE;
            return target;
        }
        Value_Decref(target, state);
    }
    Value *target =
        psyco_generic_call(state, cimpl_enter_direct, CfReturnTypePtr, "vlrlr",
                           tstate, (long)site, args, (long)count, frame);
    if (target != NULL) {
        *entered = integer_non_null(state, target);
    }
    return target;
}

/* The second half of a direct call that has returned an error, or whose
   frame was set up, after the compiled code has returned 'result'. The
   call stops counting and, if its frame was set up, the frame is unlinked
   and cleared. A frame that was set up is the current one by now. Gives
   'result'. */
static PyObject *
cimpl_leave_direct(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   PyObject *result)
{
    if (tstate->current_frame != frame) {
        leave_compiled_call(tstate);
        return result;
    }
    if (frame->frame_obj != NULL && frame->previous != calling_frame()) {
        /* CPython copies the frame into its frame object, and the copy
           finds f_back from 'previous'. That has to be the caller's frame,
           so the caller's frame is set up first. */
        update_frames();
    }
    leave_compiled_frame(tstate, frame);
    clear_machine_stack_frame(frame);
    return result;
}

/* The second half of a direct call that entered, after its compiled code
   has returned 'returned': a new reference, or NULL with an exception set.
   The usual case is done inline: a result, and a frame that wasn't set up,
   which it is if it is the current one. Then only the call's count goes
   back. Anything else is cimpl_leave_direct's. Gives the call's result. */
static Value *
leave_direct_call(CompilerState *state, Value *tstate, Value *frame,
                  const DirectCallStack *call, Value *returned)
{
    Condition succeeded = integer_non_null(state, returned);
    if (succeeded == CC_ERROR) {
        Value_Decref(returned, state);
        return NULL;
    }
    if (runtime_condition_t(state, succeeded) &&
        !runtime_condition_f(state, frame_is_current(state, call->frame))) {
        count_call_returned(state);
        returned->source = add_rtref(returned->source);
        return returned;
    }
    Value *result =
        psyco_generic_call(state, cimpl_leave_direct, CfCommonNewRefPyObject,
                           "vrv", tstate, frame, returned);
    Value_Decref(returned, state);
    return result;
}

/* The call of 'site' when cimpl_enter_direct didn't enter it: the first
   call, which compiles the code, or the callee can't run compiled code
   now */
static PyObject *
cimpl_call_slowly(PyThreadState *tstate, DirectCallSite *site, PyObject **args,
                  int count)
{
    if (_PyErr_Occurred(tstate)) {
        /* entering failed (cimpl_enter_direct): its exception is the
           call's */
        return NULL;
    }
    if (site->function->func_code == (PyObject *)site->code &&
        can_run_compiled(tstate, site->code)) {
        CodeBufferObject *codebuf =
            compile_entry_point(site->code, site->entry_point);
        if (codebuf != NULL) {
            return LeFunction_Run(tstate, site->function, codebuf, args,
                                  count);
        }
    }
    return PyObject_Vectorcall((PyObject *)site->function, args, count, NULL);
}

/* CALL of the function of 'site' with its 'count' positional parameters,
   where 'stack' holds it, NULL and the arguments. While its code is the
   same, its compiled code is called directly, in a frame of its own,
   without vectorcall, the eval hook or the entry glue: enter_direct_call,
   the call, leave_direct_call. Else the call is cimpl_call_slowly.

   The frame is in this code's machine stack, just above the arguments,
   rather than CPython's frame stack. */
static Value *
direct_call(CompilerState *state, DirectCallSite *site, ValueArray *stack,
            int count)
{
    /* Anything the calls make is made before the stack for the call
       (push_direct_call_stack), which nothing may follow: the arguments as
       objects, and the exception being handled, for the callee to see */
    for (int i = 0; i < count; i++) {
        if (!Value_Compute(stack->items[2 + i], state)) {
            return NULL;
        }
    }
    if (!psyco_write_exc_info(state)) {
        return NULL;
    }
    Value *tstate = thread_state(state);
    Value *result = NULL;
    DirectCallStack call = push_direct_call_stack(
        state, stack->items + 2, count,
        site->code->co_framesize * (int)sizeof(PyObject *));
    /* passed by their addresses */
    Value *frame = Value_New(RunTime_NewStack(call.frame, false, false));
    Value *args = Value_New(RunTime_NewStack(call.arguments, false, false));
    Condition entered;
    Value *target =
        enter_direct_call(state, site, tstate, args, count, frame, &entered);
    if (target == NULL) {
        goto done;
    }
    if (entered == CC_ERROR) {
        goto done;
    }
    if (runtime_condition_t(state, entered)) {
        Value *returned =
            machine_call_compiled(state, target, &call, site->function);
        if (returned != NULL) {
            result = leave_direct_call(state, tstate, frame, &call, returned);
        }
    }
    else {
        result = psyco_generic_call(state, cimpl_call_slowly,
                                    CfCommonNewRefPyObject, "vlrl", tstate,
                                    (long)site, args, (long)count);
    }
done:
    Value_XDecref(target, state);
    Value_Decref(frame, state);
    Value_Decref(args, state);
    if (result != NULL) {
        pop_direct_call_stack(state, &call);
    }
    Value_Decref(tstate, state);
    return result;
}

/* A call with no keywords and no self of a Python function known while
   compiling, which takes exactly 'count' positional arguments, and whose
   code LeJIT can compile: a direct call (direct_call). Gives NULL
   with no exception set for any other call. */
static Value *
try_direct_call(CompilerState *state, ValueArray *stack, int count)
{
    Value *callable = stack->items[0];
    PyFunctionObject *function;
    PyCodeObject *co;
    EntryPoint *entry_point;
    DirectCallSite *site;
    if (is_inlining(state) || !is_compiletime(callable->source)) {
        return NULL;
    }
    function = (PyFunctionObject *)CompileTime_Get(callable->source)->value;
    if (!Py_IS_TYPE(function, &PyFunction_Type)) {
        return NULL;
    }
    co = (PyCodeObject *)function->func_code;
    /* a generator function or coroutine function makes an object when
       called, rather than running its code */
    if (co->co_argcount != count || co->co_kwonlyargcount != 0 ||
        (co->co_flags & (CO_VARARGS | CO_VARKEYWORDS | CO_GENERATOR |
                         CO_COROUTINE | CO_ASYNC_GENERATOR)) ||
        !(co->co_flags & CO_OPTIMIZED) ||
        !PyDict_CheckExact(function->func_globals) ||
        !PyDict_CheckExact(function->func_builtins)) {
        return NULL;
    }
    entry_point =
        get_entry_point(co, function->func_globals, function->func_builtins);
    if (entry_point == NULL || !make_unbuildable_locals_real(state)) {
        return NULL;
    }
    site = direct_call_site(function, co, entry_point);
    return direct_call(state, site, stack, count);
}

typedef Value *(*MetaO)(CompilerState *state, Value *self, Value *argument);
typedef Value *(*MetaFastCall)(CompilerState *state, Value *self, Value **args,
                               int count);

/* A call with no keywords of a C function known while compiling, by its
   meta version (Psyco_DefineModuleFn). Gives NULL with no exception set
   where it has none, or doesn't take these arguments: then the call is made
   as any other. The frame isn't stored first: a meta version that runs
   Python leaves it showing the last call's locals and place. */
static Value *
call_meta_version(CompilerState *state, Value *callable, Value **args,
                  int count)
{
    PyObject *function;
    PyMethodDef *method;
    void *meta;
    Value *self;
    Value *result = NULL;
    if (!is_compiletime(callable->source)) {
        return NULL;
    }
    function = (PyObject *)CompileTime_Get(callable->source)->value;
    if (!Py_IS_TYPE(function, &PyCFunction_Type)) {
        return NULL;
    }
    method = ((PyCFunctionObject *)function)->m_ml;
    meta = Psyco_Lookup(method->ml_meth);
    if (meta == NULL) {
        return NULL;
    }
    /* the function holds its self */
    self = Value_New(CompileTime_New((long)PyCFunction_GET_SELF(function)));
    if (method->ml_flags == METH_O && count == 1) {
        result = ((MetaO)meta)(state, self, args[0]);
    }
    else if (method->ml_flags == METH_FASTCALL) {
        result = ((MetaFastCall)meta)(state, self, args, count);
    }
    Value_Decref(self, state);
    return result;
}

/* FORMAT_SIMPLE, for an f-string's {value}: a str is itself */
static PyObject *
cimpl_format_simple(PyObject *value)
{
    if (PyUnicode_CheckExact(value)) {
        return Py_NewRef(value);
    }
    return PyObject_Format(value, NULL);
}

/* BUILD_STRING, which joins an f-string's 'count' pieces */
static PyObject *
cimpl_build_string(PyObject **pieces, int count)
{
    return _PyUnicode_JoinArray(empty_string, pieces, count);
}

/* the exception being handled, which PUSH_EXC_INFO and POP_EXCEPT read and
   write in place */
#define EXC_INFO_exc_value                                                    \
    DEF_FIELD(_PyErr_StackItem, PyObject *, exc_value, NO_PREV_FIELD)

/* CHECK_EXC_MATCH: whether 'exception' is of 'type', a class or a tuple of
   them */
static int
cimpl_check_exc_match(PyObject *exception, PyObject *type)
{
    if (_PyEval_CheckExceptTypeValid(PyThreadState_Get(), type) < 0) {
        return -1;
    }
    return PyErr_GivenExceptionMatches(exception, type);
}

/* RERAISE: raises 'exception' again. With a place 'lasti' (in code units),
   the frame shows the instruction that first raised it. When the exception
   leaves the function here, 'locals' are stored in the frame, which its
   traceback shows; otherwise 'count' is 0. */
static void
cimpl_reraise_exception(PyObject *exception, long lasti, PyObject **locals,
                        int count)
{
    if (count > 0 || lasti >= 0) {
        _PyInterpreterFrame *frame = set_up_calling_frame(PyThreadState_Get());
        if (frame != NULL) {
            store_locals(frame, locals, count);
            if (lasti >= 0) {
                frame->instr_ptr = _PyFrame_GetBytecode(frame) + lasti;
            }
        }
    }
    PyErr_SetRaisedException(Py_NewRef(exception));
}

/* the current value of a global name, which LOAD_GLOBAL reads in place */
#define GLOBALCELL_value                                                      \
    DEF_FIELD(GlobalCell, PyObject *, value, NO_PREV_FIELD)

/* the value in a cell, which LOAD_DEREF and STORE_DEREF read and write in
   place: it can change in any call, which can run code that shares the
   cell */
#define CELL_ob_ref DEF_FIELD(PyCellObject, PyObject *, ob_ref, OB_type)

/* COPY_FREE_VARS: new references to the cells of the running function's
   closure */
static int
cimpl_copy_free_vars(int count, PyObject **cells)
{
    _PyInterpreterFrame *frame = calling_frame();
    /* a closure's frame is set up at every call (cimpl_enter_direct) */
    extra_assert(frame == PyThreadState_Get()->current_frame);
    PyFunctionObject *function =
        (PyFunctionObject *)PyStackRef_AsPyObjectBorrow(frame->f_funcobj);
    for (int i = 0; i < count; i++) {
        cells[i] = Py_NewRef(PyTuple_GET_ITEM(function->func_closure, i));
    }
    return 0;
}

/* raises NameError for the empty cell in slot 'index' of the code */
static void
cimpl_unbound_cell(PyCodeObject *code, int index)
{
    _PyEval_FormatExcUnbound(PyThreadState_Get(), code, index);
}

/* DELETE_DEREF */
static int
cimpl_delete_deref(PyObject *cell, PyCodeObject *code, int index)
{
    if (PyCell_GET(cell) == NULL) {
        cimpl_unbound_cell(code, index);
        return -1;
    }
    return PyCell_Set(cell, NULL);
}

/* the field of a virtual function that SET_FUNCTION_ATTRIBUTE sets */
static int
function_attribute_index(int oparg)
{
    switch (oparg) {
    case MAKE_FUNCTION_DEFAULTS:
        return iFUNC_DEFAULTS;
    case MAKE_FUNCTION_KWDEFAULTS:
        return iFUNC_KWDEFAULTS;
    case MAKE_FUNCTION_ANNOTATIONS:
        return iFUNC_ANNOTATIONS;
    case MAKE_FUNCTION_ANNOTATE:
        return iFUNC_ANNOTATE;
    case MAKE_FUNCTION_CLOSURE:
        return iFUNC_CLOSURE;
    }
    psyco_fatal_msg("unknown function attribute");
    return 0;
}

/* LOAD_ATTR for a method call: 1 if 'name' is a method of the object's
   type, which goes in method[0] without being bound to the object, 0 if it
   is any other attribute, which goes in method[0], -1 with an exception */
static int
cimpl_load_method(PyObject *object, PyObject *name, PyObject **method)
{
    *method = NULL;
    if (_PyObject_GetMethod(object, name, method)) {
        return 1;
    }
    return *method == NULL ? -1 : 0;
}

/* LOAD_SPECIAL: the special method 'index' of _Py_SpecialMethods
   (__enter__ or __exit__), looked up on the object's type, as in ceval: 1
   if it is a method that takes the object as its self, which goes in
   method[0], 0 if it is already bound, which goes in method[0] too, -1 with
   an exception */
static int
cimpl_load_special(PyObject *object, int index, PyObject **method)
{
    _PyStackRef method_and_self[2] = {PyStackRef_NULL,
                                      PyStackRef_FromPyObjectNew(object)};
    int found = _PyObject_LookupSpecialMethod(_Py_SpecialMethods[index].name,
                                              method_and_self);
    *method = NULL;
    if (found <= 0) {
        PyStackRef_XCLOSE(method_and_self[1]);
        if (found == 0) {
            PyErr_Format(PyExc_TypeError,
                         _PyEval_SpecialMethodCanSuggest(object, index)
                             ? _Py_SpecialMethods[index].error_suggestion
                             : _Py_SpecialMethods[index].error,
                         object);
        }
        return -1;
    }
    *method = PyStackRef_AsPyObjectSteal(method_and_self[0]);
    if (PyStackRef_IsNull(method_and_self[1])) {
        return 0;
    }
    PyStackRef_CLOSE(method_and_self[1]);
    return 1;
}

/* WITH_EXCEPT_START: __exit__(type, exception, traceback), with 'self' its
   self, or NULL if it is already bound */
static PyObject *
cimpl_with_except_start(PyObject *exit, PyObject *self, PyObject *exception)
{
    PyObject *traceback = PyException_GetTraceback(exception);
    PyObject *stack[5] = {NULL, self, (PyObject *)Py_TYPE(exception),
                          exception, traceback == NULL ? Py_None : traceback};
    int has_self = self != NULL;
    PyObject *result = PyObject_Vectorcall(
        exit, stack + 2 - has_self,
        (3 + has_self) | PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
    Py_XDECREF(traceback);
    return result;
}

static int
cimpl_unpack_iterable(PyObject *iterable, int count, PyObject **items)
{
    _PyStackRef stack[count];
    /* Python puts the first item at the top of the stack, which is at the
       end */
    if (!_PyEval_UnpackIterableStackRef(PyThreadState_Get(), iterable, count,
                                        -1, stack + count)) {
        return -1;
    }
    for (int i = 0; i < count; i++) {
        items[i] = PyStackRef_AsPyObjectSteal(stack[count - 1 - i]);
    }
    return 0;
}

static int
cimpl_unpack_list(PyObject *list, int count, PyObject **items)
{
    if (PyList_GET_SIZE(list) != count) {
        return cimpl_unpack_iterable(list, count,
                                     items); /* raises the error */
    }
    for (int i = 0; i < count; i++) {
        items[i] = Py_NewRef(PyList_GET_ITEM(list, i));
    }
    return 0;
}

/* A new reference to 'exc', or to a new instance if it is a class */
static PyObject *
raised_instance(PyObject *exc, const char *error)
{
    PyObject *value;
    if (PyExceptionInstance_Check(exc)) {
        Py_INCREF(exc);
        return exc;
    }
    if (!PyExceptionClass_Check(exc)) {
        PyErr_SetString(PyExc_TypeError, error);
        return NULL;
    }
    value = PyObject_CallNoArgs(exc);
    if (value != NULL && !PyExceptionInstance_Check(value)) {
        PyErr_Format(PyExc_TypeError,
                     "calling %R should have returned an instance of "
                     "BaseException, not %R",
                     exc, Py_TYPE(value));
        Py_CLEAR(value);
    }
    return value;
}

/* raise
   Reraising doesn't add this line to the traceback, but a new error does */
static void
cimpl_reraise(PyCodeObject *code, PyObject *globals, int lasti)
{
    PyObject *value = PyErr_GetHandledException();
    if (value == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "No active exception to reraise");
        cimpl_add_traceback(code, globals, lasti);
    }
    else {
        PyErr_SetRaisedException(value);
    }
}

/* raise exc
   raise exc from cause */
static void
cimpl_raise(PyObject *exc, PyObject *cause)
{
    PyObject *value =
        raised_instance(exc, "exceptions must derive from BaseException");
    if (value == NULL) {
        return;
    }

    if (cause != NULL) {
        PyObject *cause_value = NULL;
        if (cause != Py_None) {
            cause_value = raised_instance(
                cause, "exception causes must derive from BaseException");
            if (cause_value == NULL) {
                Py_DECREF(value);
                return;
            }
        }
        PyException_SetCause(value, cause_value);
    }

    PyErr_SetObject(
        PyExceptionClass_Check(exc) ? exc : (PyObject *)Py_TYPE(value), value);
    Py_DECREF(value);
}

static PyObject *
cimpl_import_name(PyObject *globals, PyObject *name, PyObject *fromlist,
                  PyObject *fitharg)
{
    PyObject *w;
    PyObject *x =
        PyDict_GetItemString(psy_get_builtins(globals), "__import__");
    if (x == NULL) {
        PyErr_SetString(PyExc_ImportError, "__import__ not found");
        return NULL;
    }
    if (PyLong_AsLong(fitharg) != -1 || PyErr_Occurred()) {
        w = PyTuple_Pack(5, name, globals, Py_None, fromlist, fitharg);
    }
    else {
        w = Py_BuildValue("(OOOO)", name, globals, Py_None, fromlist);
    }
    if (w == NULL) {
        return NULL;
    }
    x = PyObject_CallObject(x, w);
    Py_DECREF(w);
    return x;
}

static Value *(*const binary_ops[])(CompilerState *, Value *, Value *) = {
    [NB_ADD] = PsycoNumber_Add,
    [NB_AND] = PsycoNumber_And,
    [NB_FLOOR_DIVIDE] = PsycoNumber_FloorDivide,
    [NB_LSHIFT] = PsycoNumber_Lshift,
    [NB_MATRIX_MULTIPLY] = PsycoNumber_MatrixMultiply,
    [NB_MULTIPLY] = PsycoNumber_Multiply,
    [NB_REMAINDER] = PsycoNumber_Remainder,
    [NB_OR] = PsycoNumber_Or,
    [NB_POWER] = PsycoNumber_PowerNoMod,
    [NB_RSHIFT] = PsycoNumber_Rshift,
    [NB_SUBTRACT] = PsycoNumber_Subtract,
    [NB_TRUE_DIVIDE] = PsycoNumber_TrueDivide,
    [NB_XOR] = PsycoNumber_Xor,
    [NB_INPLACE_ADD] = PsycoNumber_InPlaceAdd,
    [NB_INPLACE_AND] = PsycoNumber_InPlaceAnd,
    [NB_INPLACE_FLOOR_DIVIDE] = PsycoNumber_InPlaceFloorDivide,
    [NB_INPLACE_LSHIFT] = PsycoNumber_InPlaceLshift,
    [NB_INPLACE_MATRIX_MULTIPLY] = PsycoNumber_InPlaceMatrixMultiply,
    [NB_INPLACE_MULTIPLY] = PsycoNumber_InPlaceMultiply,
    [NB_INPLACE_REMAINDER] = PsycoNumber_InPlaceRemainder,
    [NB_INPLACE_OR] = PsycoNumber_InPlaceOr,
    [NB_INPLACE_POWER] = PsycoNumber_InPlacePowerNoMod,
    [NB_INPLACE_RSHIFT] = PsycoNumber_InPlaceRshift,
    [NB_INPLACE_SUBTRACT] = PsycoNumber_InPlaceSubtract,
    [NB_INPLACE_TRUE_DIVIDE] = PsycoNumber_InPlaceTrueDivide,
    [NB_INPLACE_XOR] = PsycoNumber_InPlaceXor,
    [NB_SUBSCR] = PsycoObject_GetItem,
};

/***************************************************************/
/***                         Main loop                         ***/
/***************************************************************/

static MachineCode *
exit_function(CompilerState *state)
{
    Value **locals_plus;
    Value **pp;
    Source retsource;
    extra_assert(!is_inlining(state));

    /* clear the stack and the locals */
    locals_plus = LOCALS_ARRAY;
    for (pp = state->values.items + state->values.count;
         --pp >= locals_plus;) {
        if (*pp != NULL) {
            Value_Decref(*pp, state);
            *pp = NULL;
        }
    }

    if (Exception_Is(state, &EReturn)) {
        /* load the return value */
        Value *retval = state->frame.val;
        extra_assert(retval != NULL);
        if (!Value_Compute(retval, state)) {
            return NULL;
        }
        /* return a new reference */
        consume_reference(state, retval);
        if (retval->array->count > 0) {
            ValueArray_Delete(retval->array, state);
            retval->array = NullArray;
        }
        retsource = retval->source;
    }
    else {
        if (!raise_virtual_exception(state)) {
            return NULL;
        }
        forget_exception(state);
        sk_incref(&psyco_skZero);
        retsource = CompileTime_NewSk(&psyco_skZero); /*to return NULL */
    }

    return psyco_finish_return(state, retsource);
}

/***************************************************************/
/***   the main loop of the interpreter/compiler.            ***/

/* psyco_pycompiler_mainloop() compiles the function,
   writing function entry and exit points if needed, and destroys 'state' when
   it is done */
/* When a conditional jump jumps. True and False are tested by pointer, as the
   value is always a bool. */
static Condition
jump_condition(CompilerState *state, int opcode, Value *value)
{
    Condition is_true;
    switch (opcode) {
    case POP_JUMP_IF_FALSE:
        is_true = PsycoBool_IsTrue(state, value);
        return is_true == CC_ERROR ? CC_ERROR : INVERT_CC(is_true);
    case POP_JUMP_IF_TRUE:
        return PsycoBool_IsTrue(state, value);
    case POP_JUMP_IF_NONE:
        return integer_cmp_i(state, value, (long)Py_None, Py_EQ);
    default: /* POP_JUMP_IF_NOT_NONE */
        return integer_cmp_i(state, value, (long)Py_None, Py_NE);
    }
}

/* At a merge point, share code with what is already compiled there, or
   record this state for what comes later. Returns the end of the code when
   compiling stops, as it does when a match is found; NULL to go on, which
   an error also does, with an exception set (Exception_Raise). */
static MachineCode *
compile_merge_point(CompilerState *state, MergePoint *mp)
{
    extra_assert(!is_respawning(state));
    SAVE_NEXT_INSTR(mp->bytecode_position);
    /* simplify the state->values array */
    if (!psyco_limit_nested_weight(state, &state->values, NWI_NORMAL,
                                   NESTED_WEIGHT_END)) {
        return NULL;
    }
    psyco_delete_unused_vars(state, &mp->versions);
    return psyco_compile(state, mp, true);
}

/* Compiling goes on at 'position', reached from elsewhere: the target of a
   jump taken, or a handler. If it is a merge point, the code is shared
   there. */
static MachineCode *
compile_reached(CompilerState *state, int position)
{
    MergePoint *mp =
        psyco_exact_merge_point(state->frame.merge_points, position);
    if (mp == NULL) {
        return NULL;
    }
    return compile_merge_point(state, mp);
}

MachineCode *
psyco_pycompiler_mainloop(CompilerState *state)
{
    /* 'stack_a' is the Python stack base pointer */
    Value **stack_a = state->values.items + state->frame.stack_base;
    Instruction instr;
    MachineCode *code1;
    int saved_rec_limit;
    /* where on the stack RERAISE found the place it gave the frame, which
       the next handler gets; -1 if none */
    int reraised_lasti_at = -1;
    /* whether compiling goes on at a place reached from elsewhere, where
       the code may join what is compiled there already */
    bool reached = false;

    /* save and restore the current Python exception throughout compilation */
    PyObject *old_py_exc = PyErr_GetRaisedException();

    /* hack: protection against obscure failures during compilation caused by
       the CPython recursion depth being very close to the limit */
    saved_rec_limit = Py_GetRecursionLimit();
    Py_SetRecursionLimit(saved_rec_limit + 50);

    if (state->frame.next_instr < -1) {
        /* there is a pending POP operation to be done: this is a jump
           taken */
        POP_DECREF();
        state->frame.next_instr &= ~NEXT_INSTR_POP;
        reached = true;
    }

    while (1) {
        /* 'co' is the code object we are interpreting/compiling */
        PyCodeObject *co = state->frame.co;
        const unsigned char *bytecode = get_bytecode(co);
        Condition condition;
        /* 'next_instr' is the position in the byte-code of the next instr */
        int next_instr = state->frame.next_instr;
        MergePoint *mp =
            psyco_next_merge_point(state->frame.merge_points, next_instr + 1);

        /* main loop */
        while (1) {
            if (reached) {
                reached = false;
                code1 = compile_reached(state, next_instr);
                if (code1 != NULL) {
                    goto finished;
                }
                if (Exception_Occurred(state)) {
                    /* raised by the instruction there */
                    instr = read_instruction(bytecode, next_instr);
                    break;
                }
            }
            extra_assert(!Exception_Occurred(state));
            psyco_assert_coherent(state); /* this test is expensive */

            /* are we potentially running out of stack space? */
            CHECK_STACK_SPACE();

            /* save 'next_instr' and 'respawn_cnt' */
            SAVE_NEXT_INSTR(next_instr); /* could be optimized, not needed in
                                            the case of an opcode that cannot
                                            set run-time conditions */

            instr = read_instruction(bytecode, next_instr);
            next_instr = instr.next;

            /* Main switch on opcode */

            /* !!IMPORTANT!!
               No operation with side-effects must be performed before we are
               sure the compilation of the current instruction succeeded!
               Indeed, if the compilation is interrupted by a C++ exception,
               it will be restarted by re-running psyco_pycompiler_mainloop()
               and this will restart the compilation of the instruction from
               the beginning. In particular, use POP() with care. Better use
               TOP() to get the arguments off the stack and call POP() at the
               end when you are sure everything when fine. */

            /* All opcodes found here must also be listed in mergepoints.c.
               Python code objects using a bytecode instruction not listed
               in mergepoints.c are never Psyco-ified. */

            switch (instr.opcode) {
                /* case STOP_CODE: this is an error! */

            case POP_TOP:
                POP_DECREF();
                goto fine;

            case COPY: {
                Value *value = NTOP(instr.oparg);
                Value_Incref(value);
                PUSH(value);
                goto fine;
            }

            case SWAP: {
                Value **top = STACK_POINTER() - 1;
                Value **other = STACK_POINTER() - instr.oparg;
                Value *value = *top;
                *top = *other;
                *other = value;
                goto fine;
            }

            case UNARY_NEGATIVE: {
                Value *result = PsycoNumber_Negative(state, TOP());
                if (result == NULL) {
                    break;
                }
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case TO_BOOL: {
                if (Psyco_NeedType(state, TOP()) == NULL) {
                    break;
                }
                Value *result = PsycoBool_FromObject(state, TOP());
                if (result == NULL) {
                    break;
                }
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case UNARY_NOT: {
                /* the value is always a bool */
                condition = PsycoBool_IsTrue(state, TOP());
                if (condition == CC_ERROR) {
                    break;
                }
                Value *result =
                    PsycoBool_FromCondition(state, INVERT_CC(condition));
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case UNARY_INVERT: {
                Value *result = PsycoNumber_Invert(state, TOP());
                if (result == NULL) {
                    break;
                }
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case CALL_INTRINSIC_1: {
                /* +x has metas; the others are rare enough to be called as
                   CPython calls them, with the thread state */
                Value *result;
                if (instr.oparg == INTRINSIC_UNARY_POSITIVE) {
                    result = PsycoNumber_Positive(state, TOP());
                }
                else {
                    Value *tstate = thread_state(state);
                    result = psyco_generic_call(
                        state, _PyIntrinsics_UnaryFunctions[instr.oparg].func,
                        CfCommonNewRefPyObject, "vv", tstate, TOP());
                    Value_Decref(tstate, state);
                }
                if (result == NULL) {
                    break;
                }
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case BINARY_OP: {
                Value *left = NTOP(2);
                Value *right = NTOP(1);
                Value *result = binary_ops[instr.oparg](state, left, right);
                if (result == NULL) {
                    break;
                }
                POP_DECREF();
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case LIST_APPEND: {
                Value *item = NTOP(1);
                Value *list = NTOP(1 + instr.oparg);
                if (!PsycoList_Append(state, list, item)) {
                    break;
                }
                POP_DECREF();
                goto fine;
            }

            case STORE_SUBSCR: {
                Value *key = NTOP(1);
                Value *container = NTOP(2);
                Value *value = NTOP(3);
                if (!PsycoObject_SetItem(state, container, key, value)) {
                    break;
                }
                POP_DECREF();
                POP_DECREF();
                POP_DECREF();
                goto fine;
            }

            case DELETE_SUBSCR: {
                Value *key = NTOP(1);
                Value *container = NTOP(2);
                if (!PsycoObject_SetItem(state, container, key, NULL)) {
                    break;
                }
                POP_DECREF();
                POP_DECREF();
                goto fine;
            }

            case RAISE_VARARGS:
                switch (instr.oparg) {
                case 0:
                    psyco_generic_call(state, cimpl_reraise, CfPyErrAlways,
                                       "lvl", (long)co, GLOBALS(),
                                       (long)state->frame.next_instr);
                    break;
                case 1:
                    psyco_generic_call(state, cimpl_raise, CfPyErrAlways, "vl",
                                       NTOP(1), NULL);
                    break;
                case 2:
                    psyco_generic_call(state, cimpl_raise, CfPyErrAlways, "vv",
                                       NTOP(2), NTOP(1));
                    break;
                default:
                    Exception_SetString(state, PyExc_SystemError,
                                        "bad RAISE_VARARGS oparg");
                }
                break;

            case RETURN_VALUE: {
                Value *value;
                if (!is_inlining(state) &&
                    runtime_condition_f(state, frame_object_exists(state))) {
                    ValueArray *locals = frame_locals(state);
                    bool stored =
                        psyco_generic_call(
                            state, cimpl_store_frame, CfNoReturnValue, "ill",
                            locals, (long)locals->count,
                            (long)state->frame.next_instr) != NULL;
                    ValueArray_Release(locals);
                    if (!stored) {
                        break;
                    }
                }
                POP(value);
                Exception_Raise(state, Value_New(VirtualTime_New(&EReturn)),
                                value);
                break;
            }

            case RESUME:
            case NOT_TAKEN:
            case NOP:
                goto fine;

            case UNPACK_SEQUENCE: {
                int i;
                void *cimpl_unpack;
                Value *sequence = TOP();
                PyTypeObject *type = Psyco_NeedType(state, sequence);
                if (type == NULL) {
                    break;
                }

                cimpl_unpack = cimpl_unpack_iterable;

                if (type == &PyTuple_Type) {
                    /* shortcut: is this a virtual tuple?
                                 of the correct length? */
                    if (PsycoTuple_Load(sequence) != instr.oparg) {
                        /* No, fall back to the default path:
                           load the size, compare it with oparg,
                           and if they match proceed by loading the
                           tuple item by item into the stack. */
                        Value *size =
                            psyco_get_const(state, sequence, FIX_size);
                        if (size == NULL) {
                            break;
                        }

                        /* check the size */
                        condition =
                            integer_cmp_i(state, size, instr.oparg, Py_NE);
                        if (condition == CC_ERROR) {
                            break;
                        }
                        if (runtime_condition_f(state, condition)) {
                            goto unpack; /* raises the error */
                        }

                        /* make sure the tuple data is loaded */
                        for (i = instr.oparg; i--;) {
                            if (psyco_get_nth_const(state, sequence,
                                                    TUPLE_ob_item,
                                                    i) == NULL) {
                                break;
                            }
                        }
                        if (i >= 0) {
                            break;
                        }
                    }
                    /* copy the tuple items into the stack */
                    POP(sequence);
                    for (i = instr.oparg; i--;) {
                        Value *item = PsycoTuple_GET_ITEM(sequence, i);
                        Value_Incref(item);
                        PUSH(item);
                        /* in case the tuple is freed while its items
                           are still in use: */
                        need_reference(state, item);
                    }
                    Value_Decref(sequence, state);
                    goto fine;
                }

                if (type == &PyList_Type) {
                    cimpl_unpack = cimpl_unpack_list;
                }

            unpack: {
                ValueArray *array = ValueArray_New(instr.oparg);
                if (!psyco_generic_call(state, cimpl_unpack, CfCommonIntZeroOk,
                                        "vlO", sequence, instr.oparg, array)) {
                    ValueArray_Release(array);
                    break;
                }
                POP_DECREF();
                for (i = instr.oparg; i--;) {
                    PUSH(array->items[i]);
                }
                ValueArray_Release(array);
                goto fine;
            }
            }

            case STORE_ATTR: {
                Value *object = TOP();
                Value *value = NTOP(2);
                bool ok;
                Value *name =
                    Value_New(CompileTime_New(((long)GETNAMEV(instr.oparg))));
                ok = PsycoObject_SetAttr(state, object, name, value);
                Value_Decref(name, state);
                if (!ok) {
                    break;
                }
                POP_DECREF();
                POP_DECREF();
                goto fine;
            }

            case DELETE_ATTR: {
                bool ok;
                Value *name =
                    Value_New(CompileTime_New(((long)GETNAMEV(instr.oparg))));
                ok = PsycoObject_SetAttr(state, TOP(), name, NULL);
                Value_Decref(name, state);
                if (!ok) {
                    break;
                }
                POP_DECREF();
                goto fine;
            }

            case STORE_NAME:
                /* only for modules: we can only reach this point
                   for code objects compiled from frames where
                   f_locals == f_globals */
                /* fall through */
            case STORE_GLOBAL: {
                PyObject *name = GETNAMEV(instr.oparg);
                mark_varying(state, name);
                if (!psyco_generic_call(state, PyDict_SetItem,
                                        CfCommonIntZeroOk, "vlv", GLOBALS(),
                                        name, TOP())) {
                    break;
                }
                POP_DECREF();
                goto fine;
            }

            case DELETE_NAME:
                /* only for modules: we can only reach this point
                   for code objects compiled from frames where
                   f_locals == f_globals */
                /* fall through */
            case DELETE_GLOBAL: {
                PyObject *name = GETNAMEV(instr.oparg);
                mark_varying(state, name);
                if (runtime_NON_NULL_f(
                        state, psyco_generic_call(state, PyDict_DelItem,
                                                  CfReturnTypeInt, "vl",
                                                  GLOBALS(), name))) {
                    Exception_SetFormat(state, PyExc_NameError, NAME_ERROR_MSG,
                                        PyUnicode_AsUTF8(name));
                    break;
                }
                goto fine;
            }

            case LOAD_CONST: {
                /* reference borrowed from the code object */
                Value *value =
                    Value_New(CompileTime_New((long)GETCONST(instr.oparg)));
                PUSH(value);
                goto fine;
            }

            case LOAD_SMALL_INT: {
                /* small ints are immortal */
                PyObject *number = PyLong_FromLong(instr.oparg);
                PUSH(Value_New(CompileTime_New((long)number)));
                goto fine;
            }

            case LOAD_COMMON_CONSTANT: {
                /* None, True, False and others, the interpreter keeps them
                 * alive */
                PyObject *constant =
                    PyInterpreterState_Get()->common_consts[instr.oparg];
                PUSH(Value_New(CompileTime_New((long)constant)));
                goto fine;
            }

            case LOAD_GLOBAL: {
                /* the low bit says to push a NULL too, for a call */
                PyObject *name = GETNAMEV(instr.oparg >> 1);
                GlobalCell *cell = NULL;
                Value *value;
                /* calls don't set the builtins of inlined code yet */
                psyco_assert(state->frame.f_builtins != NULL);
                if (is_compiletime(GLOBALS()->source)) {
                    cell = psyco_global_cell(
                        (PyObject *)CompileTime_Get(GLOBALS()->source)->value,
                        state->frame.f_builtins, name);
                }
                if (cell != NULL) {
                    /* The value is read from the cell and promoted, where
                       the next instruction starts: what follows is compiled
                       for the value the name has, and again for each new
                       one, until there are too many. A name missing is
                       loaded as ceval does. What is compiled can't depend
                       on the cell's value now, as a respawn compiles this
                       again later. */
                    Value *vcell = Value_New(CompileTime_New((long)cell));
                    value =
                        psyco_get_field(state, vcell, FMUT(GLOBALCELL_value));
                    Value_Decref(vcell, state);
                    if (value == NULL) {
                        break;
                    }
                    condition = integer_non_null(state, value);
                    if (condition == CC_ERROR) {
                        Value_Decref(value, state);
                        break;
                    }
                    if (runtime_condition_t(state, condition)) {
                        /* the promoted value is held by the code, and
                           takes a reference only if it stays run-time */
                        PUSH(value);
                        if (instr.oparg & 1) {
                            PUSH(Value_Zero());
                        }
                        SAVE_NEXT_INSTR(next_instr);
                        Exception_Promote(
                            state, value,
                            &psyco_nonfixed_pyobj_promotion_mega);
                        break;
                    }
                    Value_Decref(value, state);
                }
                value = psyco_generic_call(
                    state, cimpl_load_global, CfCommonNewRefPyObject, "vll",
                    GLOBALS(), state->frame.f_builtins, name);
                if (value == NULL) {
                    break;
                }
                PUSH(value);
                if (instr.oparg & 1) {
                    PUSH(Value_Zero());
                }
                goto fine;
            }

            case LOAD_FAST:
            case LOAD_FAST_BORROW:
            case LOAD_FAST_CHECK: {
                Value *value = GETLOCAL(instr.oparg);
                /* a local variable can only be unbound if its
                   value is known to be (PyObject*)NULL. A run-time
                   or virtual value is always non-NULL. */
                if (psyco_knowntobe(value, 0)) {
                    PyObject *name =
                        PyTuple_GET_ITEM(co->co_localsplusnames, instr.oparg);
                    Exception_SetFormat(state, PyExc_UnboundLocalError,
                                        UNBOUNDLOCAL_ERROR_MSG,
                                        PyUnicode_AsUTF8(name));
                    break;
                }
                Value_Incref(value);
                PUSH(value);
                goto fine;
            }

            case STORE_FAST: {
                Value *value;
                POP(value);
                SETLOCAL(instr.oparg, value);
                goto fine;
            }

            /* these do two instructions in one, with a local variable number
               in each half of oparg */
            case LOAD_FAST_LOAD_FAST:
            case LOAD_FAST_BORROW_LOAD_FAST_BORROW: {
                Value *first = GETLOCAL(instr.oparg >> 4);
                Value *second = GETLOCAL(instr.oparg & 15);
                Value_Incref(first);
                PUSH(first);
                Value_Incref(second);
                PUSH(second);
                goto fine;
            }

            case STORE_FAST_LOAD_FAST: {
                Value *stored, *loaded;
                POP(stored);
                SETLOCAL(instr.oparg >> 4, stored);
                loaded = GETLOCAL(instr.oparg & 15);
                Value_Incref(loaded);
                PUSH(loaded);
                goto fine;
            }

            case STORE_FAST_STORE_FAST: {
                Value *first, *second;
                POP(first);
                SETLOCAL(instr.oparg >> 4, first);
                POP(second);
                SETLOCAL(instr.oparg & 15, second);
                goto fine;
            }

            case DELETE_FAST: {
                Value *value = GETLOCAL(instr.oparg);
                /* a local variable can only be unbound if its
                   value is known to be (PyObject*)NULL. A run-time
                   or virtual value is always non-NULL. */
                if (psyco_knowntobe(value, 0)) {
                    PyObject *name =
                        PyTuple_GET_ITEM(co->co_localsplusnames, instr.oparg);
                    Exception_SetFormat(state, PyExc_UnboundLocalError,
                                        UNBOUNDLOCAL_ERROR_MSG,
                                        PyUnicode_AsUTF8(name));
                    break;
                }

                SETLOCAL(instr.oparg, Value_Zero());
                goto fine;
            }

            case BUILD_TUPLE: {
                Value *tuple =
                    PsycoTuple_New(instr.oparg, STACK_POINTER() - instr.oparg);
                while (instr.oparg--) {
                    POP_DECREF();
                }
                PUSH(tuple);
                goto fine;
            }

            case BUILD_LIST: {
                Value *list = PsycoList_New(state, instr.oparg,
                                            STACK_POINTER() - instr.oparg);
                if (list == NULL) {
                    break;
                }
                while (instr.oparg--) {
                    POP_DECREF();
                }
                PUSH(list);
                goto fine;
            }

            case FORMAT_SIMPLE: {
                Value *formatted;
                if (Psyco_KnownType(TOP()) == &PyUnicode_Type) {
                    goto fine; /* a str is itself */
                }
                formatted =
                    psyco_generic_call(state, cimpl_format_simple,
                                       CfCommonNewRefPyObject, "v", TOP());
                if (formatted == NULL) {
                    break;
                }
                POP_DECREF();
                PUSH(formatted);
                goto fine;
            }

            case FORMAT_WITH_SPEC: {
                Value *formatted = psyco_generic_call(state, PyObject_Format,
                                                      CfCommonNewRefPyObject,
                                                      "vv", NTOP(2), TOP());
                if (formatted == NULL) {
                    break;
                }
                POP_DECREF();
                POP_DECREF();
                PUSH(formatted);
                goto fine;
            }

            case CONVERT_VALUE: {
                /* str(), repr() or ascii(), for !s, !r or !a */
                Value *converted = psyco_generic_call(
                    state, _PyEval_ConversionFuncs[instr.oparg],
                    CfCommonNewRefPyObject, "v", TOP());
                if (converted == NULL) {
                    break;
                }
                POP_DECREF();
                PUSH(converted);
                goto fine;
            }

            case BUILD_STRING: {
                int i;
                ValueArray *pieces = ValueArray_New(instr.oparg);
                Value *joined;
                for (i = 0; i < instr.oparg; i++) {
                    pieces->items[i] = NTOP(instr.oparg - i);
                }
                joined = psyco_generic_call(state, cimpl_build_string,
                                            CfCommonNewRefPyObject, "il",
                                            pieces, (long)instr.oparg);
                ValueArray_Release(pieces);
                if (joined == NULL) {
                    break;
                }
                for (i = instr.oparg; i--;) {
                    POP_DECREF();
                }
                PUSH(joined);
                goto fine;
            }

            case BUILD_MAP: {
                int i;
                int stack_items = 2 * instr.oparg; /* keys and values */
                Value *dict = PsycoDict_FromPairs(
                    state, instr.oparg, STACK_POINTER() - stack_items);
                if (dict == NULL) {
                    break;
                }
                for (i = stack_items; i--;) {
                    POP_DECREF();
                }
                PUSH(dict);
                goto fine;
            }

            case MAP_ADD: {
                Value *key = NTOP(1);
                Value *value = NTOP(2);
                Value *dict = NTOP(2 + instr.oparg);
                if (!PsycoDict_SetItem(state, dict, key, value)) {
                    break;
                }
                POP_DECREF();
                POP_DECREF();
                goto fine;
            }

            case LOAD_ATTR: {
                Value *name = Value_New(
                    CompileTime_New(((long)GETNAMEV(instr.oparg >> 1))));
                Value *value;
                if (instr.oparg & 1) {
                    /* for a method call, as in ceval: a method and the
                       object as its self, without making a bound method,
                       or any other attribute and NULL */
                    ValueArray *method = ValueArray_New(1);
                    Value *found = psyco_generic_call(
                        state, cimpl_load_method, CfCommonIntBoolOrError,
                        "vvO", TOP(), name, method);
                    Value_Decref(name, state);
                    if (found == NULL) {
                        ValueArray_Release(method);
                        break;
                    }
                    condition = integer_non_null(state, found);
                    Value_Decref(found, state);
                    value = method->items[0];
                    ValueArray_Release(method);
                    if (condition == CC_ERROR) {
                        Value_Decref(value, state);
                        break;
                    }
                    if (runtime_condition_f(state, condition)) {
                        Value *self;
                        POP(self);
                        PUSH(value);
                        PUSH(self);
                    }
                    else {
                        POP_DECREF();
                        PUSH(value);
                        PUSH(Value_Zero());
                    }
                    goto fine;
                }
                value = PsycoObject_GetAttr(state, TOP(), name);
                Value_Decref(name, state);
                if (value == NULL) {
                    break;
                }
                POP_DECREF();
                PUSH(value);
                goto fine;
            }

            case COMPARE_OP: {
                int op = instr.oparg >> COMPARE_OP_SHIFT;
                Value *result =
                    PsycoObject_RichCompare(state, NTOP(2), NTOP(1), op);
                if (result == NULL) {
                    break;
                }
                if (instr.oparg & COMPARE_OP_TO_BOOL) {
                    Value *compared = result;
                    result = PsycoBool_FromObject(state, compared);
                    Value_Decref(compared, state);
                    if (result == NULL) {
                        break;
                    }
                }
                POP_DECREF();
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case IS_OP: {
                int op = instr.oparg ? Py_NE : Py_EQ;
                condition = integer_cmp(state, NTOP(2), NTOP(1), op);
                if (condition == CC_ERROR) {
                    break;
                }
                Value *result = PsycoBool_FromCondition(state, condition);
                POP_DECREF();
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case CONTAINS_OP: {
                condition = integer_NON_NULL(
                    state, PsycoSequence_Contains(state, NTOP(1), NTOP(2)));
                if (condition == CC_ERROR) {
                    break;
                }
                if (instr.oparg) { /* not in */
                    condition = INVERT_CC(condition);
                }
                Value *result = PsycoBool_FromCondition(state, condition);
                POP_DECREF();
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case IMPORT_NAME: {
                PyObject *name = GETNAMEV(instr.oparg);
                Value *fromlist = NTOP(1);
                Value *level = NTOP(2);
                Value *module = psyco_generic_call(
                    state, cimpl_import_name, CfCommonNewRefPyObject, "vlvv",
                    GLOBALS(), name, fromlist, level);
                if (module == NULL) {
                    break;
                }
                POP_DECREF();
                POP_DECREF();
                PUSH(module);
                goto fine;
            }

            case IMPORT_FROM: {
                PyObject *name = GETNAMEV(instr.oparg);
                Value *vname = Value_New(CompileTime_New(((long)name)));
                Value *value = PsycoObject_GetAttr(state, TOP(), vname);
                Value_Decref(vname, state);
                if (value == NULL) {
                    Value *matches;
                    extra_assert(Exception_Occurred(state));

                    /* catch PyExc_AttributeError */
                    matches =
                        PsycoErr_ExceptionMatches(state, PyExc_AttributeError);
                    if (runtime_NON_NULL_t(state, matches) == true) {
                        Exception_SetFormat(state, PyExc_ImportError,
                                            "cannot import name %.230s",
                                            PyUnicode_AsUTF8(name));
                    }
                    break;
                }
                PUSH(value);
                goto fine;
            }

            case JUMP_BACKWARD:
                if (runtime_condition_f(state, eval_breaker_is_set(state)) &&
                    psyco_generic_call(state, cimpl_handle_pending,
                                       CfCommonIntZeroOk, "") == NULL) {
                    break;
                }
                /* fall through */
            case JUMP_FORWARD:
            case JUMP_BACKWARD_NO_INTERRUPT:
                next_instr = jump_target(instr);
                mp = psyco_next_merge_point(state->frame.merge_points,
                                            next_instr);
                goto fine;

            case POP_JUMP_IF_FALSE:
            case POP_JUMP_IF_TRUE:
            case POP_JUMP_IF_NONE:
            case POP_JUMP_IF_NOT_NONE:
                /* This code is very different from the original
                   interpreter's, because we generally do not know the
                   value being tested. So we must be prepared to
                   have to compile the two possible paths. */
                condition = jump_condition(state, instr.opcode, TOP());
                if (condition == CC_ERROR) {
                    break;
                }
                if ((int)condition < CC_TOTAL) {
                    /* compile the beginning of the "if true" path */
                    int current_instr = next_instr;
                    next_instr = jump_target(instr);
                    /* this is the case where we jump */
                    next_instr |= NEXT_INSTR_POP;
                    SAVE_NEXT_INSTR(next_instr);
                    psyco_compile_cond(
                        state,
                        psyco_exact_merge_point(state->frame.merge_points,
                                                next_instr),
                        condition);
                    next_instr = current_instr;
                }
                else if (condition == CC_ALWAYS_TRUE) {
                    next_instr = jump_target(instr); /* always jump */
                    /* this is the case where we jump */
                    POP_DECREF();
                    mp = psyco_next_merge_point(state->frame.merge_points,
                                                next_instr);
                    goto fine;
                }
                else
                    ; /* never jump */
                /* this is the case where we don't jump */
                POP_DECREF();
                goto fine;

            case GET_ITER: {
                Value *iterator = PsycoObject_GetIter(state, TOP());
                if (iterator == NULL) {
                    break;
                }
                POP_DECREF();
                PUSH(iterator);
                /* Python can keep an index here instead of making an iterator
                   for a list or tuple. We always have an iterator. */
                PUSH(Value_Zero());
                goto fine;
            }

            case FOR_ITER: {
                Value *item = PsycoIter_Next(state, NTOP(2));
                if (item != NULL) {
                    /* iterator not exhausted */
                    PUSH(item);
                }
                else {
                    Value *matches;
                    extra_assert(Exception_Occurred(state));

                    /* catch PyExc_StopIteration */
                    matches =
                        PsycoErr_ExceptionMatches(state, PyExc_StopIteration);
                    if (runtime_NON_NULL_t(state, matches) == true) {
                        /* iterator ended normally */
                        Exception_Clear(state);
                        /* We jump to END_FOR, which pops the last item. There
                           isn't one, so go to the instruction after it. */
                        next_instr = jump_target(instr) + CODE_UNIT;
                        mp = psyco_next_merge_point(state->frame.merge_points,
                                                    next_instr);
                    }
                    else {
                        break; /* any other exception, or error in
                                  runtime_NON_NULL_t() */
                    }
                }
                goto fine;
            }

            case POP_ITER:
                POP_DECREF();
                POP_DECREF();
                goto fine;

            case PUSH_NULL:
                PUSH(Value_Zero());
                goto fine;

            case CALL:
            case CALL_KW: {
                int i;
                /* CALL_KW has the names of the keyword arguments on top */
                int on_top = instr.opcode == CALL_KW ? 1 : 0;
                Value *no_keywords = Value_Zero();
                Value *kwnames = on_top ? TOP() : no_keywords;
                /* the callable, self or NULL, and the arguments */
                ValueArray *stack = ValueArray_New(instr.oparg + 2);
                Value *result = NULL;
                for (i = 0; i < stack->count; i++) {
                    stack->items[i] = NTOP(stack->count - i + on_top);
                }
                if (!on_top && psyco_knowntobe(stack->items[1], 0)) {
                    /* no keywords, no self */
                    result = call_meta_version(state, stack->items[0],
                                               stack->items + 2, instr.oparg);
                    if (result == NULL && !Exception_Occurred(state)) {
                        result = try_direct_call(state, stack, instr.oparg);
                    }
                }
                if (result == NULL && !Exception_Occurred(state)) {
                    result =
                        call_at_run_time(state, stack, instr.oparg, kwnames);
                }
                ValueArray_Release(stack);
                Value_Decref(no_keywords, state);
                if (result == NULL) {
                    break;
                }

                /* pop the names, arguments, self_or_null and callable */
                for (i = on_top + instr.oparg + 2; i--;) {
                    POP_DECREF();
                }
                PUSH(result);
                /* as ceval does after a call, which may have taken a while,
                   but not after __enter__ (the call right after
                   LOAD_SPECIAL): an interrupt then comes inside the with,
                   where __exit__ runs */
                if (bytecode[state->frame.next_instr - CODE_UNIT] !=
                        LOAD_SPECIAL &&
                    runtime_condition_f(state, eval_breaker_is_set(state)) &&
                    psyco_generic_call(state, cimpl_handle_pending,
                                       CfCommonIntZeroOk, "") == NULL) {
                    break;
                }
                goto fine;
            }

            case LOAD_SPECIAL: {
                /* as LOAD_ATTR for a method call: the method and the
                   object as its self, or a bound method and NULL */
                Value *method;
                ValueArray *found_method = ValueArray_New(1);
                Value *found = psyco_generic_call(
                    state, cimpl_load_special, CfCommonIntBoolOrError, "vlO",
                    TOP(), (long)instr.oparg, found_method);
                if (found == NULL) {
                    ValueArray_Release(found_method);
                    break;
                }
                condition = integer_non_null(state, found);
                Value_Decref(found, state);
                method = found_method->items[0];
                ValueArray_Release(found_method);
                if (condition == CC_ERROR) {
                    Value_Decref(method, state);
                    break;
                }
                if (runtime_condition_t(state, condition)) {
                    Value *self;
                    POP(self);
                    PUSH(method);
                    PUSH(self);
                }
                else {
                    POP_DECREF();
                    PUSH(method);
                    PUSH(Value_Zero());
                }
                goto fine;
            }

            case WITH_EXCEPT_START: {
                /* under the exception: the one it replaced, the place, and
                   __exit__ with its self */
                Value *result = psyco_generic_call(
                    state, cimpl_with_except_start, CfCommonNewRefPyObject,
                    "vvv", NTOP(5), NTOP(4), TOP());
                if (result == NULL) {
                    break;
                }
                PUSH(result);
                goto fine;
            }

            case PUSH_EXC_INFO: {
                if (TOP()->source ==
                    VirtualTime_New(&psyco_computed_exception)) {
                    /* the write waits for a call */
                    Value *exception;
                    Value *write = Value_New(
                        VirtualTime_New(&psyco_computed_exc_info_write));
                    write->array = ValueArray_New(1);
                    Value_Incref(TOP());
                    write->array->items[iWRITE_EXCEPTION] = TOP();
                    POP(exception);
                    PUSH(write);
                    PUSH(exception);
                    goto fine;
                }
                /* as ceval: the exception caught becomes the one being
                   handled, and the one it replaces goes under it, or None.
                   That one keeps the reference that exc_info had. */
                Value *exception;
                Value *exc_info = thread_exc_info(state);
                Value *previous =
                    psyco_get_field(state, exc_info, FMUT(EXC_INFO_exc_value));
                if (previous == NULL) {
                    Value_Decref(exc_info, state);
                    break;
                }
                if (!psyco_put_field(state, exc_info,
                                     FMUT(FPYREF(EXC_INFO_exc_value)),
                                     TOP())) {
                    Value_Decref(previous, state);
                    Value_Decref(exc_info, state);
                    break;
                }
                Value_Decref(exc_info, state);
                condition = integer_non_null(state, previous);
                if (condition == CC_ERROR) {
                    Value_Decref(previous, state);
                    break;
                }
                if (runtime_condition_f(state, condition)) {
                    previous->source = add_rtref(previous->source);
                }
                else {
                    Value_Decref(previous, state);
                    previous = Value_None();
                }
                POP(exception);
                PUSH(previous);
                PUSH(exception);
                goto fine;
            }

            case POP_EXCEPT: {
                if (is_exc_info_write(TOP()) &&
                    !holds_virtual_exception(&state->values, TOP())) {
                    drop_exc_info_write(state, TOP());
                    POP_DECREF();
                    goto fine;
                }
                /* before the exception handled changes, the virtual
                   exceptions are made, each with the one it was raised in
                   as its context */
                if (!make_virtual_exceptions(state, &state->values)) {
                    break;
                }
                /* as ceval: the exception PUSH_EXC_INFO replaced is handled
                   again, taking the reference the stack had. None is put
                   back as NULL when it is known; a None found only at run
                   time is put back as None, which means the same. */
                Value *previous = TOP();
                Value *exc_info = thread_exc_info(state);
                Value *old =
                    psyco_get_field(state, exc_info, FMUT(EXC_INFO_exc_value));
                bool stored;
                if (old == NULL) {
                    Value_Decref(exc_info, state);
                    break;
                }
                if (is_compiletime(previous->source) &&
                    CompileTime_Get(previous->source)->value ==
                        (long)Py_None) {
                    Value *null = Value_Zero();
                    stored = psyco_put_field(state, exc_info,
                                             FMUT(EXC_INFO_exc_value), null);
                    Value_Decref(null, state);
                }
                else if (is_runtime(previous->source)) {
                    need_reference(state, previous);
                    stored = psyco_put_field(
                        state, exc_info, FMUT(EXC_INFO_exc_value), previous);
                    previous->source = remove_rtref(previous->source);
                }
                else {
                    stored = psyco_put_field(state, exc_info,
                                             FMUT(FPYREF(EXC_INFO_exc_value)),
                                             previous);
                }
                Value_Decref(exc_info, state);
                if (!stored) {
                    Value_Decref(old, state);
                    break;
                }
                psyco_xdecref_rt(state, old);
                Value_Decref(old, state);
                POP_DECREF();
                goto fine;
            }

            case CHECK_EXC_MATCH: {
                /* decided now for a class known here, caught by a class
                   given here: one of Python's own classes can't be given
                   new bases */
                PyTypeObject *caught = Psyco_KnownType(NTOP(2));
                if (caught != NULL && is_compiletime(TOP()->source) &&
                    !PyType_HasFeature(caught, Py_TPFLAGS_HEAPTYPE)) {
                    PyObject *type =
                        (PyObject *)CompileTime_Get(TOP()->source)->value;
                    if (PyExceptionClass_Check(type)) {
                        bool matches = PyErr_GivenExceptionMatches(
                            (PyObject *)caught, type);
                        POP_DECREF();
                        PUSH(matches ? Value_True() : Value_False());
                        goto fine;
                    }
                }
                Value *matches = psyco_generic_call(
                    state, cimpl_check_exc_match, CfCommonIntBoolOrError, "vv",
                    NTOP(2), TOP());
                if (matches == NULL) {
                    break;
                }
                condition = integer_non_null(state, matches);
                Value_Decref(matches, state);
                if (condition == CC_ERROR) {
                    break;
                }
                /* the bool is made before the type is released, which
                   can emit code that changes the flags */
                Value *result = PsycoBool_FromCondition(state, condition);
                POP_DECREF();
                PUSH(result);
                goto fine;
            }

            case RERAISE: {
                /* functions with exception handlers aren't inlined, so the
                   frame is this code's */
                ValueArray *locals =
                    locals_for_exception(state, state->frame.next_instr);
                psyco_assert(!is_inlining(state));
                if (instr.oparg) {
                    reraised_lasti_at = STACK_LEVEL() - instr.oparg - 1;
                    psyco_generic_call(state, cimpl_reraise_exception,
                                       CfPyErrAlways, "vvil", TOP(),
                                       NTOP(instr.oparg + 1), locals,
                                       (long)locals->count);
                }
                else {
                    psyco_generic_call(state, cimpl_reraise_exception,
                                       CfPyErrAlways, "vlil", TOP(), -1L,
                                       locals, (long)locals->count);
                }
                ValueArray_Release(locals);
                break;
            }

            case MAKE_CELL: {
                /* a new cell, holding the local's value if it is an
                   argument */
                Value *cell = psyco_generic_call(state, PyCell_New,
                                                 CfCommonNewRefPyObject, "v",
                                                 GETLOCAL(instr.oparg));
                if (cell == NULL) {
                    break;
                }
                SETLOCAL(instr.oparg, cell);
                goto fine;
            }

            case COPY_FREE_VARS: {
                int first = co->co_nlocalsplus - instr.oparg;
                ValueArray *cells = ValueArray_New(instr.oparg);
                /* inlined code has no frame of its own, and functions with
                   free variables aren't inlined */
                psyco_assert(!is_inlining(state));
                if (!psyco_generic_call(state, cimpl_copy_free_vars,
                                        CfCommonIntZeroOk, "lO",
                                        (long)instr.oparg, cells)) {
                    ValueArray_Release(cells);
                    break;
                }
                for (int i = 0; i < instr.oparg; i++) {
                    SETLOCAL(first + i, cells->items[i]);
                }
                ValueArray_Release(cells);
                goto fine;
            }

            case LOAD_DEREF: {
                Value *value = psyco_get_field(state, GETLOCAL(instr.oparg),
                                               FMUT(CELL_ob_ref));
                if (value == NULL) {
                    break;
                }
                condition = integer_non_null(state, value);
                if (condition == CC_ERROR) {
                    Value_Decref(value, state);
                    break;
                }
                if (!runtime_condition_t(state, condition)) {
                    Value_Decref(value, state);
                    psyco_generic_call(state, cimpl_unbound_cell,
                                       CfPyErrAlways, "ll", (long)co,
                                       (long)instr.oparg);
                    break;
                }
                need_reference(state, value);
                PUSH(value);
                goto fine;
            }

            case STORE_DEREF: {
                /* as PyCell_SetTakeRef: the old value is released after
                   the new one is in the cell */
                Value *cell = GETLOCAL(instr.oparg);
                Value *old = psyco_get_field(state, cell, FMUT(CELL_ob_ref));
                if (old == NULL) {
                    break;
                }
                if (!psyco_put_field(state, cell, FMUT(FPYREF(CELL_ob_ref)),
                                     TOP())) {
                    Value_Decref(old, state);
                    break;
                }
                psyco_xdecref_rt(state, old);
                Value_Decref(old, state);
                POP_DECREF();
                goto fine;
            }

            case DELETE_DEREF:
                if (!psyco_generic_call(
                        state, cimpl_delete_deref, CfCommonIntZeroOk, "vll",
                        GETLOCAL(instr.oparg), (long)co, (long)instr.oparg)) {
                    break;
                }
                goto fine;

            case MAKE_FUNCTION: {
                Value *function = PsycoFunction_New(TOP(), GLOBALS());
                POP_DECREF();
                PUSH(function);
                goto fine;
            }

            case SET_FUNCTION_ATTRIBUTE: {
                /* on the function that MAKE_FUNCTION just made, which is
                   still virtual */
                int index = function_attribute_index(instr.oparg);
                Value *function, *attribute;
                POP(function);
                POP(attribute);
                psyco_assert(is_virtualtime(function->source));
                Value_Decref(function->array->items[index], state);
                function->array->items[index] = attribute;
                PUSH(function);
                if (!psyco_forking(state, attribute->array)) {
                    break;
                }
                goto fine;
            }

            case BUILD_SLICE: {
                Value *start, *stop, *step, *slice;
                if (instr.oparg == 3) {
                    step = NTOP(1);
                    stop = NTOP(2);
                    start = NTOP(3);
                }
                else {
                    step = Value_Zero();
                    stop = NTOP(1);
                    start = NTOP(2);
                }
                slice = psyco_generic_call(state, PySlice_New,
                                           CfCommonNewRefPyObject, "vvv",
                                           start, stop, step);
                if (instr.oparg != 3) {
                    Value_Decref(step, state);
                }
                if (slice == NULL) {
                    break;
                }
                Psyco_AssertType(state, slice, &PySlice_Type);
                if (instr.oparg == 3) {
                    POP_DECREF(); /* step */
                }
                POP_DECREF(); /* stop */
                POP_DECREF(); /* start */
                PUSH(slice);
                goto fine;
            }

            default:
                fprintf(stderr, "XXX opcode: %d\n", instr.opcode);
                Py_FatalError("unknown opcode");

            } /* switch (opcode) */

            /* Exit if an error occurred */
            if (Exception_Occurred(state)) {
                break;
            }

        fine:
            extra_assert(!Exception_Occurred(state));
            extra_assert(mp == psyco_next_merge_point(
                                   state->frame.merge_points, next_instr));

            /* are we running out of space in the current code buffer? */
            if ((state->codelimit - state->code) < BUFFER_MARGIN) {
                if (is_respawning(state)) {
                    /* when respawning, just forget everything we
                       wrote so far and come back to the beginning
                       again */
                    CompilerState_EmergencyCodeRoom(state);
                }
                else {
                    /* normal case: save the current position, and
                       stop compilation. When this point is reached
                       at run-time, compilation will go on in a
                       new buffer. */
                    SAVE_NEXT_INSTR(next_instr);
                    if (mp->bytecode_position != next_instr) {
                        mp = NULL;
                    }
                    code1 = psyco_compile(state, mp, false);
                    goto finished;
                }
            }

            /* mark merge points via a call to psyco_compile() */
            if (mp->bytecode_position == next_instr) {
                code1 = compile_merge_point(state, mp);
                if (code1 != NULL) {
                    goto finished;
                }
                if (Exception_Occurred(state)) {
                    break;
                }
                mp++;
            }
        } /* end of the main loop, left when an exception is set */

        psyco_assert_coherent(state);

        /* check for a promotion raised.
           This is the only case in which the instruction
           causing the exception is restarted. */
        if (is_virtualtime(state->frame.exc->source) &&
            psyco_vsource_is_promotion(state->frame.exc->source)) {
            Promotion *promotion =
                (Promotion *)VirtualTime_Get(state->frame.exc->source);
            Value *promote_me = state->frame.val;
            /* NOTE: we assume that 'promote_me' is a member of the
               'state->values' arrays, so that we can safely DECREF it
               now without actually releasing it. If this assumption
               is false, the psyco_finish_xxx() calls below will give
               unexpected results. */
            assert_array_contains_nonct(&state->values, promote_me);
            forget_exception(state);
            code1 =
                psyco_finish_promotion(state, promote_me, promotion->pflags);
            goto finished;
        }

        /* check for an inline request raised. */
        if (Exception_Is(state, &EInline)) {
            Value *v;

            /* state->frame.val->array contains the new sub-frame that we
               should now start to compile, inlined into the parent frame */
            extra_assert(!is_inlining(state));
            /* store state->values away */
            v = psyco_save_inline_state(state);
            /* copy state->frame.val->array to state->values */
            state =
                psyco_restore_inline_state(state, &state->frame.val->array);
            stack_a = state->values.items + state->frame.stack_base;
            /* save the copy of the previous state->values to INLINE_STATE() */
            extra_assert(INLINE_STATE() == NULL);
            INLINE_STATE() = v;
            state->frame.is_inlining = true;
            /* go on with compilation */
            forget_exception(state);
            continue;
        }

        /* At this point, an exception or a return is raised. */

        /* caught as a virtual object, it gets its traceback entry when it
           is made */
        bool caught_virtually = catches_virtual_exception(state);

        if (Exception_IsPython(state) && !caught_virtually &&
            !(instr.opcode == RAISE_VARARGS && instr.oparg == 0) &&
            instr.opcode != RERAISE) {
            /* log traceback info for real Python exceptions; raising again
               adds none, as in ceval, and cimpl_reraise() does its own */
            PsycoTraceBack_Here(state, state->frame.next_instr);
        }

        /* All exceptions raised inside an inlined frame are passed to the
           parent (neither exception handlers nor loops are allowed in
           inlinable code objects). */
        if (is_inlining(state)) {
            /* unwind the inlined frame by restoring the parent one */
            Value *v = INLINE_STATE();
            INLINE_STATE() = NULL;
            state = psyco_restore_inline_state(state, &v->array);
            stack_a = state->values.items + state->frame.stack_base;
            Value_Decref(v, state);
            state->frame.is_inlining = false;

            if (Exception_Is(state, &EReturn)) {
                /* caught EReturn from the inlined frame */

                /* 'state' is now in the parent frame, pointing to the
                   instruction (typically CALL) which triggered the inline
                   compilation in the first place.  We restart this instruction
                   entierely.  With almost no code emitted we should reach the
                   psyco_call_pyfunc() again, which will at that point return
                   the expected result.  To this end we save the result in
                   INLINE_STATE().  It might be exceptionally possible that the
                   restarting CALL does not reach psyco_call_pyfunc()
                   again in some cases; this hopefully corresponds to cases
                   that can never occur at run-time.  The waste of code is
                   minimal. */
                INLINE_STATE() = state->frame.val;
                state->frame.val = NULL;
                forget_exception(state);
                need_reference(state,
                               INLINE_STATE()); /* see test5.makeSelection() */
                continue;
            }

            /* the exception goes on in the parent frame */
            if (Exception_IsPython(state)) {
                PsycoTraceBack_Here(state, state->frame.next_instr);
            }
        }

        /* the handler for the instruction that raised, as in ceval's
           exception_unwind: the stack cut to the handler's depth, the
           instruction's place pushed if the handler wants it, then the
           exception */
        if (Exception_IsPython(state)) {
            ExceptionHandler handler;
            if (find_exception_handler(state->frame.co,
                                       state->frame.next_instr, &handler)) {
                Value *exception = NULL;
                Value *lasti = NULL;
                int lasti_at = reraised_lasti_at;
                reraised_lasti_at = -1;
                if (caught_virtually) {
                    exception =
                        caught_exception(state, state->frame.next_instr);
                }
                else if (!raise_virtual_exception(state)) {
                    break;
                }
                /* the place the frame shows: the raising instruction, or
                   the one RERAISE put back */
                if (handler.lasti) {
                    if (lasti_at >= 0) {
                        lasti = stack_a[lasti_at];
                        Value_Incref(lasti);
                    }
                    else {
                        lasti = Value_New(CompileTime_New(
                            state->frame.next_instr / CODE_UNIT));
                    }
                }
                forget_exception(state);
                while (STACK_LEVEL() > handler.depth) {
                    POP_DECREF();
                }
                if (lasti != NULL) {
                    PUSH(lasti);
                }
                if (exception == NULL) {
                    exception =
                        psyco_generic_call(state, PyErr_GetRaisedException,
                                           CfCommonNewRefPyObjectNoError, "");
                    if (exception == NULL) {
                        break;
                    }
                }
                PUSH(exception);
                SAVE_NEXT_INSTR(handler.target);
                reached = true;
                continue;
            }
        }

        /* End the function */
        break;
    }

    /* function return (either by RETURN or by exception). */
    while ((code1 = exit_function(state)) == NULL) {
        /* If an exception is still set after exit_function(), it
           means an exception was raised while handling the function
           return... In this case, we do a function return again,
           this time with the newly raised exception. XXX make sure
           this loop cannot be endless */
    }

finished:
#if ALL_CHECKS
    if (PyErr_Occurred()) {
        fprintf(stderr,
                "psyco: unexpected Python exception during compilation:\n");
        PyErr_WriteUnraisable(Py_None);
    }
#endif

    Py_SetRecursionLimit(saved_rec_limit);

    PyErr_SetRaisedException(old_py_exc);
    return code1;
}
