#include "Python/pycompiler.h"
#include "codemanager.h"
#include "dispatcher.h"
#include "entrypoint.h"
#include "mergepoints.h"
#include "psyco.h"
#include "psyfunc.h"

#define PSYCO_INITIALIZATION
#include "initialize.h"

void
psyco_out_of_memory(char *filename, int lineno)
{
    char *msg;
    if (PyErr_Occurred()) {
        PyErr_Print();
        msg = "psyco cannot recover from the error above";
    }
    else {
        msg = "psyco: out of memory";
    }
    fprintf(stderr, "%s:%d: ", filename, lineno);
    Py_FatalError(msg);
}

#if LE_TRACE
/**************************************************************
 * LeJIT Debug Trace hooks
 *************************************************************/
static MachineCode *code_begin;

/* tools/show_code.py stops here to read the arguments, so they are simple
   values. 'position' is the bytecode instruction the code is for. The names
   are NULL if the code isn't for one instruction. */
static void
le_trace_code(MachineCode *begin, MachineCode *end, const char *filename,
              const char *function, int line, int position)
{
}

void
le_trace_begin_simple_code(MachineCode *code)
{
    code_begin = code;
}

void
le_trace_end_simple_code(MachineCode *code)
{
    le_trace_code(code_begin, code, NULL, NULL, 0, 0);
}

void
le_trace_begin_code(CompilerState *state)
{
    code_begin = state->code;
}

void
le_trace_end_code(CompilerState *state)
{
    PyCodeObject *co = state->frame.co;
    if (co == NULL) {
        le_trace_end_simple_code(state->code);
    }
    else {
        int position = state->frame.next_instr & ~NEXT_INSTR_POP;
        le_trace_code(code_begin, state->code,
                      PyUnicode_AsUTF8(co->co_filename),
                      PyUnicode_AsUTF8(co->co_name),
                      PyCode_Addr2Line(co, position), position);
    }
}

void
le_trace_jump(MachineCode *location, MachineCode *target)
{
}

void
le_trace_jump_update(MachineCode *location, MachineCode *target)
{
}

void
le_trace_jump_reg(MachineCode *location, int reg_target)
{
}

void
le_trace_jump_cond(MachineCode *location, MachineCode *not_taken,
                   MachineCode *taken)
{
}

void
le_trace_jump_cond_update(MachineCode *location, MachineCode *not_taken,
                          MachineCode *taken)
{
}

void
le_trace_jump_cond_reg(MachineCode *location, MachineCode *not_taken,
                       int reg_taken)
{
}

void
le_trace_call(MachineCode *location, MachineCode *call_target)
{
}

void
le_trace_call_reg(MachineCode *location, int reg_call_target)
{
}

void
le_trace_return(MachineCode *location, int stack_adjust)
{
}

void
le_trace_unsupported_opcode(PyCodeObject *co, int bytecode_index)
{
}

void
le_trace_run_fail(PyCodeObject *co, char *reason)
{
}

void
le_trace_unify(CompilerState *state, CodeBufferObject *match)
{
}
#endif

int
psyco_fatal_error(char *msg, char *filename, int lineno)
{
    fprintf(stderr, "\n%s:%d: %s\n", filename, lineno, msg);
    Py_FatalError("Psyco assertion failed");
    return 0;
}

const static char MODULE_NAME[] = "lejit";

static PyObject *
is_compiled(PyObject *self, PyObject *function)
{
    EntryPoint *entry_point;
    if (!PyFunction_Check(function)) {
        PyErr_SetString(PyExc_TypeError,
                        "is_compiled() needs a Python function");
        return NULL;
    }
    entry_point =
        find_entry_point((PyCodeObject *)PyFunction_GET_CODE(function),
                         PyFunction_GET_GLOBALS(function),
                         ((PyFunctionObject *)function)->func_builtins);
    return PyBool_FromLong(entry_point != NULL &&
                           entry_point->codebuf != NULL);
}

static PyMethodDef module_methods[] = {
    {"is_compiled", is_compiled, METH_O,
     "Has LeJIT compiled this function? It does so on the first call."},
    {NULL, NULL, 0, NULL}};

static struct PyModuleDef le_module = {PyModuleDef_HEAD_INIT, MODULE_NAME,
                                       NULL, -1, module_methods};

PyMODINIT_FUNC
PyInit_lejit(void)
{
    PyObject *module = PyModule_Create(&le_module);
    if (module) {
        initialize_all_files();
    }
    return module;
}
