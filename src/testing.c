/* Functions for the tests, which call them with ctypes. Each one generates a
   small piece of code, runs it and returns the result. */
#include "codegen.h"
#include "codemanager.h"
#include "processor.h"
#include "v_mem_mov.h"
#include "vcompiler.h"
#include <iinitialize.h>
#include <ipyencoding.h>

/* A value, and where the generated code finds it */
typedef struct {
  enum { NO_VALUE, KNOWN_WHEN_COMPILING, IN_REGISTER } place;
  int reg;
  long value;
} test_value_t;

typedef struct {
  PsycoObject *po;
  CodeBufferObject *codebuf;
} test_code_t;

static test_code_t begin_code(void) {
  test_code_t test;
  code_t *limit;
  test.po = PsycoObject_New(0);
  INIT_PROCESSOR_PSYCOOBJECT(test.po);
  test.po->stack_depth = sizeof(long); /* the return address */
  test.codebuf = psyco_new_code_buffer(test.po, NULL, &limit);
  test.po->code = test.codebuf->codestart;
  test.po->codelimit = limit;
  return test;
}

static vinfo_t *new_value(PsycoObject *po, test_value_t value) {
  vinfo_t *result;
  if (value.place == NO_VALUE)
    return NULL;
  if (value.place == KNOWN_WHEN_COMPILING)
    return vinfo_new(CompileTime_New(value.value));
  BEGIN_CODE
  LOAD_REG_FROM_IMMED(value.reg, value.value);
  END_CODE
  result = vinfo_new(RunTime_New(value.reg, false, false));
  REG_NUMBER(po, value.reg) = result;
  return result;
}

static long run_code(test_code_t test, vinfo_t *result) {
  long returned;
  function_return(test.po, result ? result->source : SOURCE_DUMMY,
                  sizeof(long));
  psyco_shrink_code_buffer(test.codebuf, test.po->code);
  returned = (long)psyco_processor_run(test.codebuf, NULL);
  PyMem_Free(test.po);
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
  vinfo_t *vbase = new_value(test.po, base);
  vinfo_t *vindex = new_value(test.po, index);
  return run_code(test, v_mem_mov(test.po, NULL, vbase, vindex, offset, scale,
                                  is_signed));
}

Py_EXPORTED_SYMBOL void test_store(test_value_t value, test_value_t base,
                                   test_value_t index, long offset, int scale,
                                   bool is_signed) {
  test_code_t test = begin_code();
  vinfo_t *vvalue = new_value(test.po, value);
  vinfo_t *vbase = new_value(test.po, base);
  vinfo_t *vindex = new_value(test.po, index);
  v_mem_mov(test.po, vvalue, vbase, vindex, offset, scale, is_signed);
  run_code(test, NULL);
}
