/* Finding the compiled calls running on this thread (iwalk.c) */
#ifndef _IWALK_H
#define _IWALK_H

#include "../psyco.h"

/* Where this thread's two slots are, from the thread pointer (%fs). Each
   thread has its own, so compiled code reaches them with one move. */
extern long innermost_call_at;  /* rsp at the innermost call into C */
extern long innermost_entry_at; /* rbp of the innermost entry from C */

/* The entry glue saves the slots it replaces in its frame, here from its
   rbp (iprocessor.c:write_glue_run_code_fn) */
#define ENTRY_SAVED_CALL (-7 * (int)sizeof(long))
#define ENTRY_SAVED_ENTRY (-8 * (int)sizeof(long))
/* and the CPython frame the run is in */
#define ENTRY_SAVED_FRAME (-9 * (int)sizeof(long))

/* Where a call pushed each register's value for its record, as a stack
   position, or RUNTIME_STACK_NONE. A call on a path taken only at run time
   pushes them, as it can't change the compiler's state. */
typedef struct {
    int at[REG_TOTAL]; /* REG_TOTAL from iencoding.h, which includes this */
} RegisterCopies;

/* Before a call into C: each local held only in a register is stored in a
   stack slot of its own, so the call's record can find it */
MachineCode *store_register_locals(CompilerState *state, MachineCode *code);

/* Before a call: makes real each virtual local a reader couldn't make at
   run time (a mutable kind), so that the call's record knows it. False if
   that failed. */
bool make_unbuildable_locals_real(CompilerState *state);

/* Writes, right after a call, the no-op that finds the call's record. The
   frame's own return address is 'return_address_at' bytes above rsp at the
   call, or that is negative where it isn't known. 'copies' is where the call
   pushed its registers, or NULL. */
MachineCode *write_call_record(CompilerState *state, MachineCode *code,
                               int return_address_at,
                               const RegisterCopies *copies);

/* Where the entry glue's call returns to
   (iprocessor.c:write_glue_run_code_fn): a run ends there */
extern MachineCode *entry_return;

/* A compiled call the walk found */
typedef struct {
    PyCodeObject *code; /* NULL for code that isn't Python's */
    int position;       /* of the instruction, in bytes, or -1 */
    /* the CPython frame the call runs in, given by what called its code:
       the entry glue gives the run's frame, and a direct call the frame
       just above the arguments it pushed. NULL where that isn't known. */
    struct _PyInterpreterFrame *frame;
    const struct CallRecord *record;
    char *rsp; /* at the call */
} CompiledCall;

/* Whether the call's record knows its locals */
bool compiled_call_knows_locals(const CompiledCall *call);

/* Local 'index' of the call, from co_localsplusnames. Gives 1 with
   '*value' a new reference to it, or NULL if it is unbound; 0 if the
   record doesn't know it; -1 with an exception set if making a virtual
   value failed. */
int compiled_call_local(const CompiledCall *call, int index, PyObject **value);

/* The frame of the compiled code that has called into C: the code of the
   innermost compiled call on this thread. Only C functions that compiled
   code calls can ask. */
struct _PyInterpreterFrame *calling_frame(void);

/* Calls 'visit' for each compiled call running in this thread state,
   innermost first. Stops at the first that returns false, and returns false
   then. */
typedef bool (*CallVisitor)(const CompiledCall *call, void *data);
bool walk_compiled_calls(CallVisitor visit, void *data);

void walk_init(void);

#endif /* _IWALK_H */
