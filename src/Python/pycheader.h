/***************************************************************/
/***          Language-dependent structures                    ***/
/***************************************************************/

#ifndef _PYCHEADER_H
#define _PYCHEADER_H

#include "../psyco.h"
#include <compile.h>
#include <frameobject.h>

/* "Frames": the Python compiler may be interrupted between the
   compilation of two opcodes. Any local data it needs that should
   persist across such interruptions must be stored in the CompilerState
   driving compilation. The CompilerState plays the same role as the
   FrameObject in normal interpretation. The usual fields of
   FrameObjects are split into two groups:

   1) in the 'values' array, as 'Value' structures. This makes
      dynamically-staged variables, that is, whose value may be known
      at compile-time, run-time or virtual-time only. Use the
      macros below to access these variables.

   2) in the 'frame' field whose structure is defined below. For
      compile-time-only data.

   IMPORTANT: the dispatcher only looks at the 'values' to
   determine if the needed code has already be compiled. If two
   CompilerStates differ only by their 'frame' field, the code that
   the compiler would emit in each case must be interchangeable
   (but not necessary identical, as different optimizations
   could be done).
*/

/* what each of the 'values' is */
#define RETURN_ADDRESS_INDEX 0 /* where the machine code returns to */
#define GLOBALS_INDEX 1
#define INLINE_STATE_INDEX 2 /* see INLINE_STATE() */
#define LOCALS_INDEX 3       /* the local variables, then the stack */

#define RETURN_ADDRESS() (state->values.items[RETURN_ADDRESS_INDEX])
#define GLOBALS() (state->values.items[GLOBALS_INDEX])
#define LOCALS_ARRAY (state->values.items + LOCALS_INDEX)

/* While we compile an inlined call, this is the saved state of the caller.
   After that, it is the result of the call. */
#define INLINE_STATE() (state->values.items[INLINE_STATE_INDEX])

/* the items of a saved state */
#define INLINE_CODE_INDEX 0
#define INLINE_NEXT_INSTR_INDEX 1
#define INLINE_VALUES_INDEX 2 /* all of the 'values' */

/* set in next_instr when a value must be popped before that instruction */
#define NEXT_INSTR_POP (-INT_MAX - 1)

typedef struct {
    PyCodeObject *co;     /* code object we are compiling */
    PyObject *f_builtins; /* the builtins of its frame */
    int next_instr; /* next instruction to compile, maybe |NEXT_INSTR_POP */
    short auto_recursion; /* # levels to auto-compile calls to Python
                             functions */
    char is_inlining;     /* true when compiling a code inlined in a parent */

    /* the fields from here on are not saved in a CompilerSnapshot */
    int stack_base;  /* number of items before the stack in LOCALS_ARRAY */
    int stack_level; /* see note below */
    PyObject *merge_points; /* see mergepoints.h */
    Value *exc;             /* the exception set (pycompiler.h) */
    Value *val; /* with it: an exception object, the value returned or
                   promoted, or the frame to inline */
    PyObject *changing_globals; /* dict of names of globals that are detected
                                   to change */
    bool writing_exc_info;      /* in psyco_write_exc_info() */
} CompilerFrame;

#define AUTO_RECURSION_MAX 200
#define AUTO_RECURSION(r) ((r) > AUTO_RECURSION_MAX ? AUTO_RECURSION_MAX : (r))

/* Note.
   'stack_level' is stored in 'frame'. To do so we must assume that the level
   of the interpreter value stack is always the same when execution reaches
   the same position in the bytecode. This is normally the case in Python,
   with a few exceptions that need to be worked around ('finally:' clauses
   in the original interpreter are invoked with a variable number of objects
   pushed on the stack; the present interpreter always only pushes one,
   grouping objects in a tuple if necessary (remember that tuples are
   abstracted to virtual-time, so this doesn't mean we loose time building
   and deconstructing Python tuples)).

   The same assumption holds for the other fields of CompilerFrame but only
   'stack_level' needs special care.
*/

#include "../cf_flags.h"
#endif /* _PYCHEADER_H */
