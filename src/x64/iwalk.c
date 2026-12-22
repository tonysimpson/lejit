/* Finding the compiled calls running on this thread.

   Only C can look at frames, so the walk starts where compiled code last
   called into C. Before every call into C, compiled code stores rsp in the
   thread's innermost_call. Calls from compiled code to compiled code store
   nothing: until the callee calls into C, nothing can walk.

   Right after every call it makes, compiled code has a no-op,
   'nop dword ptr [rip+n]'. It runs on the way back and does nothing, but n
   is the index of the call's record. From a return address on the stack,
   the walk reads the no-op and finds the record: the code that made the
   call, and where that frame's own return address is.

   A frame's own return address leads either to its caller's call, which
   has a record too, or to the entry glue, where C entered compiled code.
   The glue saved the slots of the run before it, so the walk goes on
   there. */
#include "iwalk.h"
#include "../vcompiler.h"
#include "iencoding.h"

typedef struct {
    PyCodeObject *code; /* borrowed: the running function holds it */
    /* where the frame's own return address is, from rsp at the call, or
       negative where it isn't known */
    int return_address_at;
} CallRecord;

typedef struct {
    char *call;
    char *entry;
} InnermostSlots;

static _Thread_local InnermostSlots innermost
    __attribute__((tls_model("initial-exec")));

long innermost_call_at;
long innermost_entry_at;

/* kept for good, as compiled code is */
static CallRecord *call_records;
static int call_record_count;
static int call_record_room;

#define NOP_RIP_SIZE 7

static char *
thread_pointer(void)
{
    char *pointer;
    __asm__("mov %%fs:0, %0" : "=r"(pointer));
    return pointer;
}

void
walk_init(void)
{
    innermost_call_at = (char *)&innermost.call - thread_pointer();
    innermost_entry_at = (char *)&innermost.entry - thread_pointer();
}

/* The code running at this point: an inlined call's caller, which has the
   frame */
static PyCodeObject *
running_code(CompilerState *state)
{
    if (state->frame.is_inlining && INLINE_STATE() != NULL) {
        Value *code = INLINE_STATE()->array->items[INLINE_CODE_INDEX];
        return (PyCodeObject *)CompileTime_Get(code->source)->value;
    }
    return state->frame.co;
}

MachineCode *
write_call_record(CompilerState *state, MachineCode *code,
                  int return_address_at)
{
    if (call_record_count == call_record_room) {
        int room = call_record_room ? 2 * call_record_room : 1024;
        CallRecord *grown =
            PyMem_Realloc(call_records, room * sizeof(CallRecord));
        if (grown == NULL) {
            OUT_OF_MEMORY();
        }
        call_records = grown;
        call_record_room = room;
    }
    call_records[call_record_count] =
        (CallRecord){running_code(state), return_address_at};
    NOP_RIP(call_record_count);
    call_record_count++;
    return code;
}

/* The record of the call that returns to 'return_address', or NULL */
static CallRecord *
call_record_at(const unsigned char *return_address)
{
    int32_t index;
    if (return_address[0] != 0x0F || return_address[1] != 0x1F ||
        return_address[2] != 0x05) {
        return NULL;
    }
    memcpy(&index, return_address + 3, sizeof(index));
    if (index < 0 || index >= call_record_count) {
        return NULL;
    }
    return &call_records[index];
}

PyObject *
walk_compiled_codes(void)
{
    PyObject *codes = PyList_New(0);
    if (codes == NULL) {
        return NULL;
    }
    char *call = innermost.call;
    char *entry = innermost.entry;
    while (entry != NULL && call != NULL) {
        /* the frames of one run, out to its entry */
        char *rsp = call;
        for (;;) {
            unsigned char *return_address = ((unsigned char **)rsp)[-1];
            CallRecord *record = call_record_at(return_address);
            if (record == NULL) {
                break; /* the entry glue */
            }
            PyObject *code = record->code ? (PyObject *)record->code : Py_None;
            if (PyList_Append(codes, code) < 0) {
                Py_DECREF(codes);
                return NULL;
            }
            if (record->return_address_at < 0) {
                break;
            }
            rsp += record->return_address_at + sizeof(long);
        }
        call = *(char **)(entry + ENTRY_SAVED_CALL);
        entry = *(char **)(entry + ENTRY_SAVED_ENTRY);
    }
    return codes;
}
