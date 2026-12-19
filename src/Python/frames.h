/***************************************************************/
/***            Python frames and virtual frames               ***/
/***************************************************************/

#ifndef _FRAMES_H
#define _FRAMES_H

#include "../psyco.h"
#include "pyver.h"
#include <compile.h>
#include <frameobject.h>
#include <idispatcher.h>

/* to keep a trace of the Psyco stack frames */
struct stack_frame_info_s {
  long link_stack_depth; /* -1 if there is an inline frame following */
  PyCodeObject *co;
  PyObject *globals; /* NULL if not compile-time */
};

PSY_INLINE stack_frame_info_t *finfo_last(stack_frame_info_t *finfo) {
  if (finfo->link_stack_depth < 0) {
    finfo -= finfo->link_stack_depth;
  }
  return finfo;
}

EXTERNFN stack_frame_info_t *psyco_finfo(PsycoObject *caller,
                                         PsycoObject *callee);

#endif /* _FRAMES_H */
