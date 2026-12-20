#include "Python/pycompiler.h"
#include "codemanager.h"
#include "dispatcher.h"
#include "entrypoints.h"
#include "mergepoints.h"
#include "psyco.h"
#include "psyfunc.h"

#define PSYCO_INITIALIZATION
#include "initialize.h"

DEFINEFN
void psyco_out_of_memory(char *filename, int lineno) {
  char *msg;
  if (PyErr_Occurred()) {
    PyErr_Print();
    msg = "psyco cannot recover from the error above";
  } else
    msg = "psyco: out of memory";
  fprintf(stderr, "%s:%d: ", filename, lineno);
  Py_FatalError(msg);
}

#if LE_TRACE
/**************************************************************
 * LeJIT Debug Trace hooks
 *************************************************************/
DEFINEFN
void le_trace_begin_simple_code(code_t *code) {}

DEFINEFN
void le_trace_end_simple_code(code_t *code) {}

DEFINEFN
void le_trace_begin_code(CompilerState *state) {}

DEFINEFN
void le_trace_end_code(CompilerState *state) {}

DEFINEFN
void le_trace_jump(code_t *location, code_t *target) {}

DEFINEFN
void le_trace_jump_update(code_t *location, code_t *target) {}

DEFINEFN
void le_trace_jump_reg(code_t *location, int reg_target) {}

DEFINEFN
void le_trace_jump_cond(code_t *location, code_t *not_taken, code_t *taken) {}

DEFINEFN
void le_trace_jump_cond_update(code_t *location, code_t *not_taken,
                               code_t *taken) {}

DEFINEFN
void le_trace_jump_cond_reg(code_t *location, code_t *not_taken,
                            int reg_taken) {}

DEFINEFN
void le_trace_call(code_t *location, code_t *call_target) {}

DEFINEFN
void le_trace_call_reg(code_t *location, int reg_call_target) {}

DEFINEFN
void le_trace_return(code_t *location, int stack_adjust) {}

DEFINEFN
void le_trace_unsupported_opcode(PyCodeObject *co, int bytecode_index) {}

DEFINEFN
void le_trace_run_fail(PyCodeObject *co, char *reason) {}

DEFINEFN
void le_trace_unify(CompilerState *state, CodeBufferObject *match) {}
#endif

DEFINEFN
int psyco_fatal_error(char *msg, char *filename, int lineno) {
  fprintf(stderr, "\n%s:%d: %s\n", filename, lineno, msg);
  Py_FatalError("Psyco assertion failed");
  return 0;
}

const static char MODULE_NAME[] = "lejit";

static PyObject *is_compiled(PyObject *self, PyObject *function) {
  entry_points_t *entry_points;
  if (!PyFunction_Check(function)) {
    PyErr_SetString(PyExc_TypeError, "is_compiled() needs a Python function");
    return NULL;
  }
  entry_points =
      find_entry_points((PyCodeObject *)PyFunction_GET_CODE(function));
  return PyBool_FromLong(entry_points != NULL && entry_points->entry != NULL);
}

static PyMethodDef module_methods[] = {
    {"is_compiled", is_compiled, METH_O,
     "Has LeJIT compiled this function? It does so on the first call."},
    {NULL, NULL, 0, NULL}};

static struct PyModuleDef le_module = {PyModuleDef_HEAD_INIT, MODULE_NAME, NULL,
                                       -1, module_methods};

PyMODINIT_FUNC PyInit_lejit(void) {
  PyObject *module = PyModule_Create(&le_module);
  if (module)
    initialize_all_files();
  return module;
}
