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
   has a record too, or to the entry glue, where C entered compiled
   code. The glue saved the slots of the run before it, so the walk goes on
   there. */
#include "../codegen.h"
#include "../vcompiler.h"
#include "iencoding.h"   /* which includes iwalk.h */
#include "ipyencoding.h" /* TSTATE_OFFSET */

/* Where a local is at a call */
typedef enum {
    LOCAL_IN_SLOT,
    LOCAL_CONSTANT,
    LOCAL_VIRTUAL,
    LOCAL_NOT_KNOWN,
} LocalKind;

typedef struct {
    LocalKind kind;
    union {
        int slot; /* IN_SLOT: its offset from rsp at the call */
        /* CONSTANT: the object, a reference of the record's, or NULL if
           the local is unbound */
        PyObject *constant;
        /* VIRTUAL: a copy of the value, its run-time parts at their slots
           (frozen_copy), to make the object from */
        Value *frozen;
    };
} LocalPlace;

struct CallRecord {
    PyCodeObject *code; /* borrowed: the running function holds it */
    /* where the frame's own return address is, from rsp at the call, or
       negative where it isn't known */
    int return_address_at;
    int position; /* of the instruction, in bytes, or -1 if not known */
    /* for a direct call: the function it calls, borrowed from its site
       (pycompiler.c:DirectCallSite); else NULL */
    PyFunctionObject *callee;
    /* one for each of the code's co_nlocalsplus, or NULL where the record
       doesn't know the locals */
    LocalPlace *locals;
};
typedef struct CallRecord CallRecord;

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

MachineCode *entry_return;

void
walk_init(void)
{
    char *thread_pointer = __builtin_thread_pointer();
    innermost_call_at = (char *)&innermost.call - thread_pointer;
    innermost_entry_at = (char *)&innermost.entry - thread_pointer;
}

/* The code running at this point: an inlined call's caller, which has the
   frame */
static PyCodeObject *
running_code(CompilerState *state)
{
    if (is_inlining(state) && INLINE_STATE() != NULL) {
        Value *code = INLINE_STATE()->array->items[INLINE_CODE_INDEX];
        return (PyCodeObject *)CompileTime_Get(code->source)->value;
    }
    return state->frame.co;
}

/* The locals of the code being compiled, or 0 when there are none: code
   that isn't Python's */
static int
local_count(CompilerState *state)
{
    PyCodeObject *co = state->frame.co;
    if (co == NULL ||
        state->values.count < LOCALS_INDEX + co->co_nlocalsplus) {
        return 0;
    }
    return co->co_nlocalsplus;
}

/* Stores 'value' in a slot if it is only in a register, or each of its
   parts if it is virtual */
static MachineCode *
store_register_value(CompilerState *state, MachineCode *code, Value *value)
{
    if (value == NULL) {
        return code;
    }
    if (is_runtime(value->source)) {
        if (getstack(value->source) == RUNTIME_STACK_NONE &&
            getreg(value->source) != REG_NONE) {
            SAVE_REG_VALUE(value, getreg(value->source));
        }
    }
    else if (is_virtualtime(value->source)) {
        for (int i = 0; i < value->array->count; i++) {
            code = store_register_value(state, code, value->array->items[i]);
        }
    }
    return code;
}

MachineCode *
store_register_locals(CompilerState *state, MachineCode *code)
{
    int count = local_count(state);
    for (int i = 0; i < count; i++) {
        code = store_register_value(state, code, LOCALS_ARRAY[i]);
    }
    return code;
}

/* The slot of run-time 'value' at the call, as an offset from rsp, or -1
   if it has none */
static int
slot_of(CompilerState *state, Value *value, const RegisterCopies *copies)
{
    int at = (int)getstack(value->source);
    Register reg = getreg(value->source);
    if (at == RUNTIME_STACK_NONE && reg != REG_NONE && copies != NULL) {
        at = copies->at[reg];
    }
    return at == RUNTIME_STACK_NONE ? -1 : state->stack_depth - at;
}

/* A frozen copy's run-time parts are at their offset from rsp plus this,
   as stack position 0 means none. Its maker reads a part at 'data' plus
   its position (vcompiler.c:direct_read_value), so 'data' is rsp less
   this. */
#define FROZEN_SKEW ((int)sizeof(long))

/* A copy of virtual 'value' a reader can make the object from at run
   time: each run-time part at its slot, constants shared. NULL if a part
   has no slot, or a virtual part has no maker. */
static Value *
frozen_copy(CompilerState *state, Value *value, const RegisterCopies *copies)
{
    if (value == NULL) {
        return NULL;
    }
    switch (gettime(value->source)) {
    case RunTime: {
        int slot = slot_of(state, value, copies);
        if (slot < 0) {
            return NULL;
        }
        return Value_New(RunTime_NewStack(slot + FROZEN_SKEW, false, false));
    }
    case CompileTime:
        sk_incref(CompileTime_Get(value->source));
        return Value_New(value->source);
    default: {
        /* calls into C make comparison results values first (NEED_CC) */
        extra_assert(psyco_vsource_cc(value->source) == CC_ALWAYS_FALSE);
        /* a mutable kind isn't made for a reader until the frame can be
           handed to ceval with it */
        if (VirtualTime_Get(value->source)->direct_compute_fn == NULL) {
            return NULL;
        }
        Value *copy = Value_New(value->source);
        int count = value->array->count;
        if (count > 0) {
            copy->array = ValueArray_New(count);
        }
        for (int i = 0; i < count; i++) {
            Value *part = value->array->items[i];
            if (part == NULL) {
                continue;
            }
            copy->array->items[i] = frozen_copy(state, part, copies);
            if (copy->array->items[i] == NULL) {
                Value_Decref(copy, NULL);
                return NULL;
            }
        }
        return copy;
    }
    }
}

/* Whether a reader can make virtual 'value' from its parts at run time,
   as frozen_copy needs */
static bool
can_build(Value *value)
{
    if (value == NULL || !is_virtualtime(value->source)) {
        return true;
    }
    if (VirtualTime_Get(value->source)->direct_compute_fn == NULL) {
        return false;
    }
    for (int i = 0; i < value->array->count; i++) {
        if (!can_build(value->array->items[i])) {
            return false;
        }
    }
    return true;
}

bool
make_unbuildable_locals_real(CompilerState *state)
{
    int count = local_count(state);
    for (int i = 0; i < count; i++) {
        Value *local = LOCALS_ARRAY[i];
        if (!can_build(local) && !Value_Compute(local, state)) {
            return false;
        }
    }
    return true;
}

static LocalPlace
local_place(CompilerState *state, Value *local, const RegisterCopies *copies)
{
    if (local == NULL) {
        return (LocalPlace){LOCAL_CONSTANT, .constant = NULL};
    }
    if (is_compiletime(local->source)) {
        PyObject *object = (PyObject *)CompileTime_Get(local->source)->value;
        Py_XINCREF(object);
        return (LocalPlace){LOCAL_CONSTANT, .constant = object};
    }
    if (is_runtime(local->source)) {
        int slot = slot_of(state, local, copies);
        if (slot >= 0) {
            return (LocalPlace){LOCAL_IN_SLOT, .slot = slot};
        }
        return (LocalPlace){LOCAL_NOT_KNOWN};
    }
    Value *frozen = frozen_copy(state, local, copies);
    if (frozen != NULL) {
        return (LocalPlace){LOCAL_VIRTUAL, .frozen = frozen};
    }
    return (LocalPlace){LOCAL_NOT_KNOWN};
}

/* The instruction the call is made for, as ceval keeps it in instr_ptr.
   An inlined call's is the caller's, which isn't mapped yet. */
static int
position(CompilerState *state)
{
    if (state->frame.co == NULL || is_inlining(state)) {
        return -1;
    }
    return state->frame.next_instr & ~NEXT_INSTR_POP;
}

/* Where each local is at the call, or NULL. An inlined call's locals are
   the caller's, which aren't mapped yet. */
static LocalPlace *
local_places(CompilerState *state, const RegisterCopies *copies)
{
    int count = local_count(state);
    if (count == 0 || is_inlining(state)) {
        return NULL;
    }
    LocalPlace *places = PyMem_Malloc(count * sizeof(LocalPlace));
    if (places == NULL) {
        OUT_OF_MEMORY();
    }
    for (int i = 0; i < count; i++) {
        places[i] = local_place(state, LOCALS_ARRAY[i], copies);
    }
    return places;
}

MachineCode *
write_call_record(CompilerState *state, MachineCode *code,
                  int return_address_at, const RegisterCopies *copies,
                  PyFunctionObject *callee)
{
    /* nothing is inlined yet (mergepoints.c): an inlined call's record
       would need its caller's level too */
    extra_assert(!is_inlining(state) || INLINE_STATE() == NULL);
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
        (CallRecord){running_code(state), return_address_at, position(state),
                     callee, local_places(state, copies)};
    NOP_RIP(call_record_count);
    call_record_count++;
    return code;
}

/* The record of the call that returns to 'return_address' */
static CallRecord *
call_record_at(const MachineCode *return_address)
{
    int32_t index;
    extra_assert(return_address[0] == 0x0F && return_address[1] == 0x1F &&
                 return_address[2] == 0x05);
    memcpy(&index, return_address + 3, sizeof(index));
    extra_assert(index >= 0 && index < call_record_count);
    return &call_records[index];
}

bool
compiled_call_knows_locals(const CompiledCall *call)
{
    return call->record->locals != NULL;
}

int
compiled_call_local(const CompiledCall *call, int index, PyObject **value)
{
    LocalPlace place = call->record->locals[index];
    switch (place.kind) {
    case LOCAL_IN_SLOT:
        *value = Py_XNewRef(*(PyObject **)(call->rsp + place.slot));
        return 1;
    case LOCAL_CONSTANT:
        *value = Py_XNewRef(place.constant);
        return 1;
    case LOCAL_VIRTUAL:
        *value = direct_xobj_value(place.frozen, call->rsp - FROZEN_SKEW);
        return *value != NULL ? 1 : -1;
    case LOCAL_NOT_KNOWN:
        break;
    }
    *value = NULL;
    return 0;
}

/* The call of 'record', made at 'rsp', as the walk finds it. Its frame
   comes from what called its code. The entry glue gives the run's frame,
   and a direct call put the frame just above its arguments
   (push_direct_call_stack), with the function in that call's record. */
static CompiledCall
found_call(CallRecord *record, char *rsp,
           struct _PyInterpreterFrame *run_frame)
{
    CompiledCall found = {record->code, record->position, NULL,
                          NULL,         record,           rsp};
    if (record->return_address_at < 0) {
        return found; /* the frame isn't known */
    }
    MachineCode *return_address =
        *(MachineCode **)(rsp + record->return_address_at);
    if (return_address == entry_return) {
        found.frame = run_frame;
    }
    else if (record->code != NULL) {
        char *arguments = rsp + record->return_address_at + sizeof(long);
        found.frame =
            (struct _PyInterpreterFrame *)(arguments +
                                           record->code->co_argcount *
                                               sizeof(PyObject *));
        found.function = call_record_at(return_address)->callee;
    }
    return found;
}

struct _PyInterpreterFrame *
calling_frame(void)
{
    char *rsp = innermost.call;
    return found_call(call_record_at(((MachineCode **)rsp)[-1]), rsp,
                      *(struct _PyInterpreterFrame **)(innermost.entry +
                                                       ENTRY_SAVED_FRAME))
        .frame;
}

/* Visits the calls of one run, from its innermost 'call' out to its
   'entry' */
static bool
walk_run(char *call, char *entry, CallVisitor visit, void *data)
{
    char *rsp = call;
    struct _PyInterpreterFrame *run_frame =
        *(struct _PyInterpreterFrame **)(entry + ENTRY_SAVED_FRAME);
    for (;;) {
        MachineCode *return_address = ((MachineCode **)rsp)[-1];
        if (return_address == entry_return) {
            return true;
        }
        CallRecord *record = call_record_at(return_address);
        CompiledCall found = found_call(record, rsp, run_frame);
        if (!visit(&found, data)) {
            return false;
        }
        if (record->return_address_at < 0) {
            return true; /* where the frame's return address is isn't known */
        }
        rsp += record->return_address_at + sizeof(long);
    }
}

bool
walk_compiled_calls(CallVisitor visit, void *data)
{
    PyThreadState *tstate = PyThreadState_GetUnchecked();
    char *call = innermost.call;
    char *entry = innermost.entry;
    while (entry != NULL && call != NULL) {
        /* a run of another thread state on this thread, such as a
           subinterpreter's, isn't this one's to read */
        if (*(PyThreadState **)(entry + TSTATE_OFFSET) == tstate &&
            !walk_run(call, entry, visit, data)) {
            return false;
        }
        call = *(char **)(entry + ENTRY_SAVED_CALL);
        entry = *(char **)(entry + ENTRY_SAVED_ENTRY);
    }
    return true;
}
