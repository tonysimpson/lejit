#include "psyfunc.h"
#include "Objects/ptupleobject.h"
#include "Python/pycompiler.h"
#include "codemanager.h"
#include "mergepoints.h"
#include "vcompiler.h"

/***************************************************************/
/***   Frame and arguments building                            ***/
/***************************************************************/

static void
fix_run_time_args(CompilerState *state, ValueArray *target, ValueArray *source,
                  RunTimeSource *sources)
{
    int i = target->count;
    extra_assert(target->count <= source->count);
    while (i--) {
        Value *a = source->items[i];
        if (a != NULL && a->tmp != NULL) {
            Value *b = a->tmp;
            if (is_runtime(a->source)) {
                if (target->items[i] == NULL) {
                    continue; /* item was removed by psyco_simplify_array() */
                }
                if (sources != NULL) {
                    int argc = state->stack_depth / sizeof(long);
                    sources[argc] = a->source;
                }
                state->stack_depth += sizeof(long);
                /* arguments get borrowed references */
                b->source = RunTime_NewStack(state->stack_depth, false, false);
            }
            extra_assert(b == target->items[i]);
            a->tmp = NULL;
            if (a->array != NullArray) {
                fix_run_time_args(state, b->array, a->array, sources);
            }
        }
    }
}

struct fncall_arg_s {
    PyCodeObject *co;
    PyObject *merge_points;
    ValueArray *input_values;
    int state_size;
};

static bool
fncall_init(struct fncall_arg_s *fncall, PyCodeObject *co)
{
    if (co->co_flags & CO_VARKEYWORDS) {
        return false;
    }
    if (co->co_ncellvars != 0 || co->co_nfreevars != 0) {
        return false;
    }
    /* inlined code has no exception handlers */
    if (PyBytes_GET_SIZE(co->co_exceptiontable) > 0) {
        return false;
    }
    fncall->co = co;
    fncall->merge_points = psyco_get_merge_points(co, 0);
    return fncall->merge_points != Py_None;
}

static bool
fncall_collect_arguments(struct fncall_arg_s *fncall, Value *vglobals,
                         Value **argarray, int argcount, Value **defarray,
                         int defcount)
{
    PyCodeObject *co = fncall->co;
    ValueArray *input_values;
    int i, minargcnt, inputargs, extras;

    minargcnt = co->co_argcount - defcount;
    inputargs = argcount;
    if (inputargs != co->co_argcount) {
        if (inputargs > co->co_argcount && (co->co_flags & CO_VARARGS))
            /* ok, extra args will be collected below */;
        else {
            if (inputargs < minargcnt || inputargs > co->co_argcount) {
                int n =
                    co->co_argcount < minargcnt ? minargcnt : co->co_argcount;
                PyErr_Format(PyExc_TypeError,
                             "%.200s() takes %s %d %sargument%s (%d given)",
                             PyCodeObject_NAME(co),
                             minargcnt == co->co_argcount
                                 ? "exactly"
                                 : (inputargs < n ? "at least" : "at most"),
                             n,
                             /*kwcount ? "non-keyword " :*/ "",
                             n == 1 ? "" : "s", inputargs);
                return false;
            }
            inputargs = co->co_argcount; /* add default arguments */
        }
    }

    /* Collect all input Value's (globals, arguments, needed default values)
       into a new array that mimics the CompilerState's values. */
    input_values = ValueArray_New(LOCALS_INDEX + inputargs);
    input_values->items[GLOBALS_INDEX] = vglobals;
    for (i = 0; i < argcount; i++) {
        input_values->items[LOCALS_INDEX + i] = argarray[i];
    }
    for (; i < inputargs; i++) {
        input_values->items[LOCALS_INDEX + i] = defarray[i - minargcnt];
    }

    extras = co->co_stacksize + co->co_nlocals; /*+ncells+nfrees, both 0 now */
    fncall->input_values = input_values;
    fncall->state_size = LOCALS_INDEX + extras;
    return true;
}

static inline void
fncall_finish_store(struct fncall_arg_s *fncall, CompilerState *state)
{
    ValueArray_Release(fncall->input_values);

    /* store the code object */
    state->frame.co = fncall->co;
    Py_INCREF(fncall->co); /* XXX never freed */
    CompilerFrame_Build(state, fncall->merge_points);
}

static void
fncall_store_arguments(struct fncall_arg_s *fncall, Value **values)
{
    PyCodeObject *co = fncall->co;
    ValueArray *arraycopy = fncall->input_values;
    Value **pp;
    int i;
    int inputargs = arraycopy->count - LOCALS_INDEX;

    /* initialize state->values */
    values[GLOBALS_INDEX] = arraycopy->items[GLOBALS_INDEX];

    /* move the arguments into their target place,
       excluding the ones that map to the '*' parameter */
    pp = arraycopy->items + LOCALS_INDEX;
    for (i = 0; i < co->co_argcount; i++) {
        values[LOCALS_INDEX + i] = *pp++;
    }
    if (co->co_flags & CO_VARARGS) {
        /* store the extra args in a virtual-time tuple */
        values[LOCALS_INDEX + i] = PsycoTuple_New(inputargs - i, pp);
        for (; inputargs > i; inputargs--) {
            Value_Decref(*pp++, NULL);
        }
        i++;
    }
    else {
        extra_assert(i == inputargs);
    }

    /* the rest of locals is uninitialized */
    for (; i < co->co_nlocals; i++) {
        values[LOCALS_INDEX + i] = Value_Zero();
    }
    /* the rest of the array is the currently empty stack,
       set to NULL by ValueArray_New(). */
}

/* Build a CompilerState "frame" corresponding to the call of a Python
   function.  If 'sources!=NULL', it is set to an array of the sources of
   the values that must be pushed to make the call. */
static CompilerState *
psyco_build_frame(struct fncall_arg_s *fncall, int recursion,
                  RunTimeSource **sources)
{
    /* build a "frame" in a CompilerState according to the given code
       object. */
    ValueArray *arraycopy;
    CompilerState *state;
    int rtcount;
    RunTimeSource *source1;

    state = CompilerState_New(fncall->state_size);
    state->values.count = fncall->state_size;
    INIT_PROCESSOR_STATE(state);
    state->frame.auto_recursion = AUTO_RECURSION(recursion);

    /* duplicate the input_values. If two arguments share some common part,
       they will also share it in the copy. */
    clear_tmp_marks(fncall->input_values);
    arraycopy = ValueArray_New(fncall->input_values->count);
    ValueArray_Duplicate(arraycopy, fncall->input_values);

    /* simplify arraycopy in the sense of psyco_simplify_array() */
    rtcount = psyco_simplify_array(arraycopy, NULL);

    /* all run-time arguments or argument parts must be corrected: in the
       input Value's they have arbitrary sources, but in the new frame's
       sources they will have to be fetched from the machine stack, where
       the caller will have pushed them. */
    if (sources != NULL) {
        source1 = PyMem_NEW(RunTimeSource, rtcount);
        if (source1 == NULL && rtcount > 0) {
            OUT_OF_MEMORY();
        }
        *sources = source1;
    }
    else {
        source1 = NULL;
    }
    fix_run_time_args(state, arraycopy, fncall->input_values, source1);
    ValueArray_Release(fncall->input_values);
    fncall->input_values = arraycopy;

    /* initialize state->values */
    fncall_store_arguments(fncall, state->values.items);
    fncall_finish_store(fncall, state);

    /* set up the CALL return address */
    state->stack_depth += sizeof(long);
    RETURN_ADDRESS() =
        Value_New(RunTime_NewStack(state->stack_depth, false, false));
    return state;
}

static Value *
call_with_inline_frame(CompilerState *state, struct fncall_arg_s *fncall,
                       int recursion)
{
    /* note: 'recursion' is ignored */
    Value *vresult;
    if (INLINE_STATE() != NULL) /* we have the result ready from the
                                 initial case below */
    {
        vresult = INLINE_STATE();
        INLINE_STATE() = NULL;
    }
    else {
        /* initial case: collect the arguments from the call into an
           EInline pseudo-exception */
        int i;
        Value **pp = fncall->input_values->items;
        Value *v = Value_New(SOURCE_NOT_IMPORTANT);
        v->array = ValueArray_New(INLINE_VALUES_INDEX + fncall->state_size);
        v->array->items[INLINE_CODE_INDEX] =
            Value_New(CompileTime_New((long)fncall->co));
        Py_INCREF(fncall->co); /* XXX never freed */
        for (i = fncall->input_values->count; i--;) {
            if (pp[i] != NULL) {
                Value_Incref(pp[i]);
            }
        }
        fncall_store_arguments(fncall, v->array->items + INLINE_VALUES_INDEX);
        PycException_Raise(state, Value_New(VirtualTime_New(&EInline)), v);
        vresult = NULL;
    }
    ValueArray_Release(fncall->input_values);
    return vresult;
}

Value *
psyco_save_inline_state(CompilerState *state)
{
    int i = state->values.count;
    Value **pp = state->values.items;
    Value *v = Value_New(VirtualTime_New(&EInline));
    v->array = ValueArray_New(INLINE_VALUES_INDEX + i);
    v->array->items[INLINE_CODE_INDEX] =
        Value_New(CompileTime_New((long)state->frame.co));
    v->array->items[INLINE_NEXT_INSTR_INDEX] =
        Value_New(CompileTime_New(state->frame.next_instr));
    while (i--) {
        v->array->items[INLINE_VALUES_INDEX + i] = pp[i];
        pp[i] = NULL;
    }
    return v;
}

CompilerState *
psyco_restore_inline_state(CompilerState *state, ValueArray **a)
{
    int i;
    Value *v;
    ValueArray *array = *a;
    *a = NullArray;

    for (i = state->values.count; i--;) {
        Value_XDecref(state->values.items[i], state);
    }
    i = array->count - INLINE_VALUES_INDEX;
    state = CompilerState_Resize(state, i);
    state->values.count =
        i; /* attention, values.count cannot be larger than i
            even if there is enough memory already allocated */
    while (i--) {
        state->values.items[i] = array->items[INLINE_VALUES_INDEX + i];
    }

    v = array->items[INLINE_CODE_INDEX];
    state->frame.co = (PyCodeObject *)CompileTime_Get(v->source)->value;
    Value_Decref(v, NULL);
    v = array->items[INLINE_NEXT_INSTR_INDEX];
    state->frame.next_instr = v ? CompileTime_Get(v->source)->value : 0;
    Value_XDecref(v, NULL);
    ValueArray_Release(array);

    CompilerFrame_Build(state, psyco_get_merge_points(state->frame.co, -1));
    state->frame.f_builtins =
        NULL; /* because the globals might have changed */
    return state;
}

static PyObject *
cimpl_call_pyfunc(PyCodeObject *co, PyObject *globals, PyObject *defaults,
                  PyObject *arg)
{
    /* simple wrapper around PyEval_EvalCodeEx, for the fail_to_default
       case of psyco_call_pyfunc() */
    int defcount = (defaults ? PyTuple_GET_SIZE(defaults) : 0);
    PyObject **defs = (defcount ? &PyTuple_GET_ITEM(defaults, 0) : NULL);
    return PyEval_EvalCodeEx((PyObject *)co, globals, (PyObject *)NULL,
                             &PyTuple_GET_ITEM(arg, 0), PyTuple_GET_SIZE(arg),
                             (PyObject **)NULL, 0, defs, defcount, NULL, NULL);
}

#define COMPUTE_DEFCOUNT()                                                    \
    do {                                                                      \
        /* is vdefaults!=NULL at run-time ? */                                \
        Condition condition = object_non_null(state, vdefaults);              \
        if (condition == CC_ERROR) /* error or more likely promotion */       \
            return NULL;                                                      \
        if (runtime_condition_t(state, condition))                            \
            defcount = PsycoTuple_Load(vdefaults);                            \
        else                                                                  \
            defcount = 0; /* vdefaults==NULL at run-time */                   \
    } while (0)

Value *
psyco_call_pyfunc(CompilerState *state, PyCodeObject *co, Value *vglobals,
                  Value *vdefaults, Value *arg_tuple, int recursion)
{
    CodeBufferObject *codebuf;
    CompilerState *callee_state;
    Source *sources;
    Value *result;
    int tuple_size, argcount, defcount = -2;
    struct fncall_arg_s fncall;

    if (--recursion < 0) {
        goto fail_to_default;
    }
    extra_assert(PyCode_GetNumFree(co) == 0);

    /* XXX tony: kw only args are a Py3 feature that we need to add support
       for */
    if (co->co_kwonlyargcount != 0) {
        goto fail_to_default;
    }

    tuple_size = PsycoTuple_Load(arg_tuple);
    if (tuple_size == -1) {
        goto fail_to_default;
    }
    /* XXX calling with an unknown-at-compile-time number of arguments
       is not implemented, revert to the default behaviour */

    COMPUTE_DEFCOUNT();
    if (defcount == -1) {
        goto fail_to_default;
    }
    /* calling with an unknown-at-compile-time number of default arguments
       is not implemented (but this is probably not useful to implement);
       revert to the default behaviour */

    /* the function called can see the exception being handled */
    if (!psyco_write_exc_info(state)) {
        return NULL;
    }
    /* Force mutable arguments out of virtual-time,
       including the processor condition codes */
    /* This is expected to have already been done on default arguments;
       see PsycoFunction_New() */
    if (!psyco_forking(state, arg_tuple->array)) {
        return NULL;
    }

    /* prepare a frame */
    if (!fncall_init(&fncall, co)) {
        goto fail_to_default; /* unsupported bytecode features */
    }
    if (!fncall_collect_arguments(
            &fncall, vglobals, &PsycoTuple_GET_ITEM(arg_tuple, 0), tuple_size,
            &PsycoTuple_GET_ITEM(vdefaults, 0), defcount)) {
        goto pyerr; /* Python exception (wrong # of arguments) */
    }

    /* try to inline the call */
    if (!state->frame.is_inlining &&
        (psyco_mp_flags(fncall.merge_points) & MP_FLAGS_INLINABLE)) {
        /* inlining call */
        result = call_with_inline_frame(state, &fncall, recursion);
    }
    else {
        /* non-inlining call */
        callee_state = psyco_build_frame(&fncall, recursion, &sources);
        if (callee_state == NULL) {
            goto pyerr;
        }
        argcount = get_arguments_count(&callee_state->values);

        /* compile the function (this frees callee_state) */
        codebuf = psyco_compile_code(callee_state,
                                     CompilerState_Ready(callee_state));

        /* get the run-time argument sources and push them on the stack
           and write the actual CALL */
        result = psyco_call_psyco(state, codebuf, sources, argcount);
        PyMem_FREE(sources);
    }
    return result;

fail_to_default:
    return psyco_generic_call(state, cimpl_call_pyfunc, CfCommonNewRefPyObject,
                              "lvvv", co, vglobals, vdefaults, arg_tuple);

pyerr:
    psyco_virtualize_exception(state);
    return NULL;
}
