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

/* Writes, right after a call, the no-op that finds the call's record. The
   frame's own return address is 'return_address_at' bytes above rsp at the
   call, or that is negative where it isn't known. */
MachineCode *write_call_record(CompilerState *state, MachineCode *code,
                               int return_address_at);

/* Where each entry glue's call returns to
   (iprocessor.c:write_glue_run_code_fn): a run ends there */
extern MachineCode *aligned_entry_return;
extern MachineCode *unaligned_entry_return;

/* Calls 'visit' for each compiled call running on this thread, innermost
   first, with its code (NULL for code that isn't Python's). Stops at the
   first that returns false, and returns false then. */
typedef bool (*CallVisitor)(PyCodeObject *code, void *data);
bool walk_compiled_calls(CallVisitor visit, void *data);

void walk_init(void);

#endif /* _IWALK_H */
