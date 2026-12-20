/***************************************************************/
/***             Processor-specific execution                  ***/
/***************************************************************/

#ifndef _PROCESSOR_H
#define _PROCESSOR_H

#include "psyco.h"

/***************************************************************/
/*** Execution                                               ***/

/* executes a block of code. A new stack frame is created and
   the 'initial_stack' values are PUSHed into it. The number
   of values pushed are determined by the saved arguments_count of
   the 'codebuf'.
*/
EXTERNFN PyObject *psyco_processor_run(PyThreadState *tstate,
                                       CodeBufferObject *codebuf,
                                       long initial_stack[]);

#define RUN_ARGC(codebuf)                                                      \
  (\
   (int)((get_stack_depth(&((CodeBufferObject *)(codebuf))->snapshot) -        \
          sizeof(long)) /                                                      \
         sizeof(long)))

/* check for signed integer multiplication overflow */
EXTERNVAR char (*psyco_int_mul_ovf)(long a, long b);

#endif /* _PROCESSOR_H */
