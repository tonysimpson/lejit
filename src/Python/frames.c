#include "frames.h"
#include "../Objects/pobject.h"
#include "../codemanager.h"
#include "../vcompiler.h"
#include "pyver.h"

/***************************************************************/
#define FRAME_STACK_ALLOC_BY 83 /* about 1KB */

DEFINEFN
stack_frame_info_t *psyco_finfo(PsycoObject *caller, PsycoObject *callee) {
  static stack_frame_info_t *current = NULL;
  static stack_frame_info_t *end = NULL;

  Source sglobals;
  stack_frame_info_t *p;
  int inlining = caller != NULL && caller->pr.is_inlining;

  if (end - current <= inlining) {
    current = PyMem_NEW(stack_frame_info_t, FRAME_STACK_ALLOC_BY);
    if (current == NULL)
      OUT_OF_MEMORY();
    end = current + FRAME_STACK_ALLOC_BY;
  }
  p = current;
  current += inlining + 1;
  p->link_stack_depth = -inlining;
  p->co = callee->pr.co;
  sglobals = callee->vlocals.items[INDEX_LOC_GLOBALS]->source;
  if (is_compiletime(sglobals))
    p->globals = (PyObject *)CompileTime_Get(sglobals)->value;
  else
    p->globals = NULL; /* uncommon */
  if (inlining) {
    (p + 1)->co = caller->pr.co;
    sglobals = caller->vlocals.items[INDEX_LOC_GLOBALS]->source;
    if (is_compiletime(sglobals))
      (p + 1)->globals = (PyObject *)CompileTime_Get(sglobals)->value;
    else
      (p + 1)->globals = NULL; /* uncommon */
  }
  return p;
}
