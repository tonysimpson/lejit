/* Functions for the tests, which call them with ctypes. Each one generates a
   small piece of code, runs it and returns the result. */
#include "codegen.h"
#include "codemanager.h"
#include "processor.h"
#include "v_mem_mov.h"
#include "vcompiler.h"
#include <idispatcher.h>
#include <iinitialize.h>
#include <ipyencoding.h>

/* A value, and where the generated code finds it */
typedef struct {
  enum { NO_VALUE, KNOWN_WHEN_COMPILING, IN_REGISTER } place;
  int reg;
  long value;
} test_value_t;

typedef struct {
  CompilerState *state;
  CodeBufferObject *codebuf;
} test_code_t;

static test_code_t begin_code(void) {
  test_code_t test;
  code_t *limit;
  test.state = CompilerState_New(0);
  INIT_PROCESSOR_STATE(test.state);
  test.state->stack_depth = sizeof(long); /* the return address */
  test.codebuf = psyco_new_code_buffer(test.state, NULL, &limit);
  test.state->code = test.codebuf->codestart;
  test.state->codelimit = limit;
  return test;
}

static vinfo_t *new_value(CompilerState *state, test_value_t value) {
  vinfo_t *result;
  if (value.place == NO_VALUE)
    return NULL;
  if (value.place == KNOWN_WHEN_COMPILING)
    return vinfo_new(CompileTime_New(value.value));
  BEGIN_CODE
  LOAD_REG_FROM_IMMED(value.reg, value.value);
  END_CODE
  result = vinfo_new(RunTime_New(value.reg, false, false));
  REG_NUMBER(state, value.reg) = result;
  return result;
}

static long run_code(test_code_t test, vinfo_t *result) {
  long returned;
  function_return(test.state, result ? result->source : SOURCE_DUMMY,
                  sizeof(long));
  psyco_shrink_code_buffer(test.codebuf, test.state->code);
  returned = (long)psyco_processor_run(PyThreadState_Get(),
                                       test.codebuf, NULL);
  PyMem_Free(test.state);
  Py_DECREF(test.codebuf);
  return returned;
}

Py_EXPORTED_SYMBOL void test_init(void) {
  codemanager_init();
  initialize_processor_files();
}

Py_EXPORTED_SYMBOL long test_load(test_value_t base, test_value_t index,
                                  long offset, int scale, bool is_signed) {
  test_code_t test = begin_code();
  vinfo_t *vbase = new_value(test.state, base);
  vinfo_t *vindex = new_value(test.state, index);
  return run_code(test, v_mem_mov(test.state, NULL, vbase, vindex, offset, scale,
                                  is_signed));
}

Py_EXPORTED_SYMBOL void test_store(test_value_t value, test_value_t base,
                                   test_value_t index, long offset, int scale,
                                   bool is_signed) {
  test_code_t test = begin_code();
  vinfo_t *vvalue = new_value(test.state, value);
  vinfo_t *vbase = new_value(test.state, base);
  vinfo_t *vindex = new_value(test.state, index);
  v_mem_mov(test.state, vvalue, vbase, vindex, offset, scale, is_signed);
  run_code(test, NULL);
}

/* Returns whether 'value' is zero, by jumping back over 'distance' bytes if it
   is. The jump is written first and made conditional afterwards. */
Py_EXPORTED_SYMBOL bool test_make_code_conditional(long value, int distance) {
  test_code_t test = begin_code();
  CompilerState *state = test.state;
  CompilerState jump = *state;
  vinfo_t *vvalue;
  code_t *is_zero = state->code;
  condition_code_t condition;
  function_return(state, CompileTime_New(true), sizeof(long));

  test.codebuf->codestart = state->code = is_zero + distance;
  state->stack_depth = sizeof(long);
  vvalue = new_value(state, (test_value_t){IN_REGISTER, 0, value});
  condition = integer_cmp_i(state, vvalue, 0, Py_EQ);
  setup_conditional_code_bounds(state, &jump, condition);
  conditional_jump_to(&jump, is_zero, CC_ALWAYS_TRUE);
  make_code_conditional(state, jump.code, condition, NULL);
  return run_code(test, vinfo_new(CompileTime_New(false)));
}
