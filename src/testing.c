/* Functions for the tests, which call them with ctypes. Each one generates a
   small piece of code, runs it and returns the result. */
#include "codegen.h"
#include "codemanager.h"
#include "mergepoints.h"
#include "Python/pyframe.h"
#include "processor.h"
#include "v_mem_mov.h"
#include "vcompiler.h"
#include <idispatcher.h>
#include <iinitialize.h>
#include <ipyencoding.h>
#include <iwalk.h>

/* A value, and where the generated code finds it */
typedef struct {
    enum { NO_VALUE, KNOWN_WHEN_COMPILING, IN_REGISTER } place;
    int reg;
    long value;
} TestValue;

typedef struct {
    CompilerState *state;
    CodeBufferObject *codebuf;
} TestCode;

static TestCode
begin_code(void)
{
    TestCode test;
    MachineCode *limit;
    test.state = CompilerState_New(0);
    INIT_PROCESSOR_STATE(test.state);
    test.state->stack_depth = sizeof(long); /* the return address */
    test.codebuf = psyco_new_code_buffer(test.state, NULL, &limit);
    test.state->code = test.codebuf->codestart;
    test.state->codelimit = limit;
    return test;
}

static Value *
new_value(CompilerState *state, TestValue value)
{
    Value *result;
    if (value.place == NO_VALUE) {
        return NULL;
    }
    if (value.place == KNOWN_WHEN_COMPILING) {
        return Value_New(CompileTime_New(value.value));
    }
    BEGIN_CODE
    LOAD_REG_FROM_IMMED(value.reg, value.value);
    END_CODE
    result = Value_New(RunTime_New(value.reg, false, false));
    REG_NUMBER(state, value.reg) = result;
    return result;
}

static long
run_code(TestCode test, Value *result)
{
    long returned;
    function_return(test.state, result ? result->source : SOURCE_DUMMY,
                    sizeof(long));
    psyco_shrink_code_buffer(test.codebuf, test.state->code);
    returned =
        (long)psyco_processor_run(PyThreadState_Get(), test.codebuf, NULL);
    PyMem_Free(test.state);
    Py_DECREF(test.codebuf);
    return returned;
}

Py_EXPORTED_SYMBOL Py_ssize_t
test_direct_call_site_count(void)
{
    return direct_call_site_count();
}

/* How many versions of compiled code 'co' has from 'position', or -1 if
   that isn't a merge point. Paths that join there share one version. */
Py_EXPORTED_SYMBOL Py_ssize_t
test_merge_point_versions(PyCodeObject *co, int position)
{
    MergePoint *mp =
        psyco_exact_merge_point(psyco_get_merge_points(co, 0), position);
    if (mp == NULL) {
        return -1;
    }
    Py_ssize_t versions = 0;
    PyObject *fatlist = mp->versions.fatlist;
    for (Py_ssize_t i = 0; i < PyList_GET_SIZE(fatlist); i++) {
        if (Py_IS_TYPE(PyList_GET_ITEM(fatlist, i), &CodeBuffer_Type)) {
            versions++;
        }
    }
    return versions;
}

Py_EXPORTED_SYMBOL void
test_init(void)
{
    codemanager_init();
    initialize_processor_files();
}

Py_EXPORTED_SYMBOL long
test_load(TestValue base, TestValue index, long offset, int scale,
          bool is_signed)
{
    TestCode test = begin_code();
    Value *vbase = new_value(test.state, base);
    Value *vindex = new_value(test.state, index);
    return run_code(test, v_mem_mov(test.state, NULL, vbase, vindex, offset,
                                    scale, is_signed));
}

Py_EXPORTED_SYMBOL void
test_store(TestValue value, TestValue base, TestValue index, long offset,
           int scale, bool is_signed)
{
    TestCode test = begin_code();
    Value *vvalue = new_value(test.state, value);
    Value *vbase = new_value(test.state, base);
    Value *vindex = new_value(test.state, index);
    v_mem_mov(test.state, vvalue, vbase, vindex, offset, scale, is_signed);
    run_code(test, NULL);
}

/* Returns whether 'value' is zero, by jumping back over 'distance' bytes if it
   is. The jump is written first and made conditional afterwards. */
Py_EXPORTED_SYMBOL bool
test_make_code_conditional(long value, int distance)
{
    TestCode test = begin_code();
    CompilerState *state = test.state;
    CompilerState jump = *state;
    Value *vvalue;
    MachineCode *is_zero = state->code;
    Condition condition;
    function_return(state, CompileTime_New(true), sizeof(long));

    test.codebuf->codestart = state->code = is_zero + distance;
    state->stack_depth = sizeof(long);
    vvalue = new_value(state, (TestValue){IN_REGISTER, 0, value});
    condition = integer_cmp_i(state, vvalue, 0, Py_EQ);
    setup_conditional_code_bounds(state, &jump, condition);
    conditional_jump_to(&jump, is_zero, CC_ALWAYS_TRUE);
    make_code_conditional(state, jump.code, condition, NULL);
    return run_code(test, Value_New(CompileTime_New(false)));
}

static bool
append_code(const CompiledCall *call, void *codes)
{
    PyObject *code = call->code ? (PyObject *)call->code : Py_None;
    return PyList_Append(codes, code) == 0;
}

/* The code of each compiled call running on this thread, innermost first */
Py_EXPORTED_SYMBOL PyObject *
test_compiled_codes(void)
{
    PyObject *codes = PyList_New(0);
    if (codes != NULL && !walk_compiled_calls(append_code, codes)) {
        Py_CLEAR(codes);
    }
    return codes;
}

/* Appends (code, position, locals, not known) for the call: a dict of the
   bound locals its record knows, and a list of the names of those it
   doesn't. Both are None if the record knows no locals. */
static bool
append_locals(const CompiledCall *call, void *found)
{
    PyObject *code = call->code ? (PyObject *)call->code : Py_None;
    if (call->code == NULL || !compiled_call_knows_locals(call)) {
        PyObject *item =
            Py_BuildValue("(OiOO)", code, call->position, Py_None, Py_None);
        bool appended = item != NULL && PyList_Append(found, item) == 0;
        Py_XDECREF(item);
        return appended;
    }
    PyObject *locals = PyDict_New();
    PyObject *not_known = PyList_New(0);
    bool ok = locals != NULL && not_known != NULL;
    for (int i = 0; ok && i < call->code->co_nlocalsplus; i++) {
        PyObject *value;
        PyObject *name = PyTuple_GET_ITEM(call->code->co_localsplusnames, i);
        int known = compiled_call_local(call, i, &value);
        if (known < 0) {
            ok = false;
        }
        else if (known == 0) {
            ok = PyList_Append(not_known, name) == 0;
        }
        else if (value != NULL) {
            ok = PyDict_SetItem(locals, name, value) == 0;
            Py_DECREF(value);
        }
    }
    PyObject *item =
        ok ? Py_BuildValue("(OiOO)", code, call->position, locals, not_known)
           : NULL;
    bool appended = item != NULL && PyList_Append(found, item) == 0;
    Py_XDECREF(item);
    Py_XDECREF(locals);
    Py_XDECREF(not_known);
    return appended;
}

/* Whether 'frame' is set up: in the thread's frame chain */
static bool
in_chain(_PyInterpreterFrame *frame)
{
    for (_PyInterpreterFrame *linked = PyThreadState_Get()->current_frame;
         linked != NULL; linked = linked->previous) {
        if (linked == frame) {
            return true;
        }
    }
    return false;
}

static bool
append_frame_code(const CompiledCall *call, void *codes)
{
    PyObject *code = call->frame != NULL && in_chain(call->frame)
                         ? (PyObject *)_PyFrame_GetCode(call->frame)
                         : Py_None;
    return PyList_Append(codes, code) == 0;
}

/* For each compiled call running on this thread, innermost first, the
   code of the CPython frame it runs in, or None if it has none set up */
Py_EXPORTED_SYMBOL PyObject *
test_compiled_frame_codes(void)
{
    PyObject *codes = PyList_New(0);
    if (codes != NULL && !walk_compiled_calls(append_frame_code, codes)) {
        Py_CLEAR(codes);
    }
    return codes;
}

/* (code, position, locals, not known) of each compiled call running on
   this thread, innermost first, as append_locals gives them */
Py_EXPORTED_SYMBOL PyObject *
test_compiled_locals(void)
{
    PyObject *found = PyList_New(0);
    if (found != NULL && !walk_compiled_calls(append_locals, found)) {
        Py_CLEAR(found);
    }
    return found;
}
