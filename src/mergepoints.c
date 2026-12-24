#include "mergepoints.h"
#include "bytecode.h"
#include "entrypoint.h"
#include <Python.h>
#include "vcompiler.h"

typedef struct {
    int flags;
    Py_ssize_t mergepoint_count;
    /*
    NULL terminated.
    on allocation we extend this array to count(mergepoints) + 1.
    */
    MergePoint mergepoints[1];
} MergePointReport;

static void
report_destructor(PyObject *capsule)
{
    MergePointReport *report = PyCapsule_GetPointer(capsule, NULL);
    for (Py_ssize_t i = 0; i < report->mergepoint_count; i++) {
        Py_DECREF(report->mergepoints[i].versions.fatlist);
    }
    PyMem_Free(report);
}

/* count one more way of reaching 'pos' */
static void
add_entry(unsigned char *entry_count, int pos)
{
    if (entry_count[pos] < 8) {
        entry_count[pos]++;
    }
}

static MergePointReport *
_find_merge_points(PyCodeObject *co)
{
    const unsigned char *bytecode = get_bytecode(co);
    int size = get_bytecode_size(co);
    int pos;
    Instruction instr;
    Py_ssize_t mergepoint_count = 0;
    Py_ssize_t mergepoint_index = 0;
    MergePointReport *report;
    unsigned char entry_count[size + 1]; /* by position */
    memset(entry_count, 0, sizeof(entry_count));

    entry_count[0] = 2; /* start of code is always a merge point */
    for (pos = 0; pos < size; pos = instr.next) {
        ExceptionHandler handler;
        instr = read_instruction(bytecode, pos);
        /* the error paths of every instruction it covers join there */
        if (find_exception_handler(co, pos, &handler)) {
            entry_count[handler.target] = 8;
        }
        /* count each place control goes next */
        switch (instr.opcode) {
        case RETURN_VALUE:
        case RERAISE:
        case RAISE_VARARGS:
        /* never run: FOR_ITER's exit jumps past it */
        case END_FOR:
            break;
        case JUMP_FORWARD:
        case JUMP_BACKWARD:
        case JUMP_BACKWARD_NO_INTERRUPT:
            add_entry(entry_count, jump_target(instr));
            break;
        case POP_JUMP_IF_FALSE:
        case POP_JUMP_IF_TRUE:
        case POP_JUMP_IF_NONE:
        case POP_JUMP_IF_NOT_NONE:
            add_entry(entry_count, jump_target(instr));
            add_entry(entry_count, instr.next);
            break;
        case FOR_ITER:
            add_entry(entry_count, jump_target(instr) + CODE_UNIT);
            add_entry(entry_count, instr.next);
            break;
        case CALL:
            /* a direct call has two ways out, into its callee's compiled
               code or the slow call (pycompiler.c:direct_call): they join
               here */
            add_entry(entry_count, instr.next);
            add_entry(entry_count, instr.next);
            break;
        default:
            add_entry(entry_count, instr.next);
        }
    }

    for (pos = 0; pos <= size; pos++) {
        if (entry_count[pos] > 1) {
            mergepoint_count++;
        }
    }

    report = (MergePointReport *)PyMem_Malloc(
        sizeof(MergePointReport) + (sizeof(MergePoint) * mergepoint_count));
    /* nothing is inlined yet: inlining is untried on 3.15. A function with
       only one merge point could be, but with one at every instruction, as
       before, there were none. */
    report->flags = 0;
    report->mergepoint_count = mergepoint_count;
    for (pos = 0; pos <= size; pos++) {
        if (entry_count[pos] > 1) {
            report->mergepoints[mergepoint_index].bytecode_position = pos;
            report->mergepoints[mergepoint_index].versions.fatlist =
                PyList_New(0);
            mergepoint_index++;
        }
    }
    report->mergepoints[mergepoint_count].bytecode_position = INT_MAX;
    report->mergepoints[mergepoint_count].versions.fatlist = NULL;
    return report;
}

/* The compiler snapshots all of a frame's locals and stack at each merge
   point and promotion, and there can be one at most instructions, so the
   memory it needs grows as their number times the number of instructions.
   Bigger code, such as a namedtuple's __new__ of thousands of fields,
   stays in ceval: 7 of the standard library's 21877 functions do. */
#define MAX_VALUES_TIMES_INSTRUCTIONS 100000

static PyObject *
_build_merge_points(PyCodeObject *co, int module)
{
    const unsigned char *bytecode = get_bytecode(co);
    int size = get_bytecode_size(co);
    int pos;
    Instruction instr;
    MergePointReport *report;

    /* XXX tony: all these not supported/buggy currently */
    if (module) {
        goto not_ok;
    }
    if (co->co_flags & (CO_COROUTINE | CO_GENERATOR)) {
        goto not_ok;
    }
    if (co->co_kwonlyargcount) {
        goto not_ok;
    }
    long values = co->co_nlocalsplus + co->co_stacksize;
    long instructions = 0;
    for (pos = 0; pos < size; pos = instr.next) {
        instr = read_instruction(bytecode, pos);
        if (++instructions * values > MAX_VALUES_TIMES_INSTRUCTIONS) {
            goto not_ok;
        }
        switch (instr.opcode) {
        case RESUME:
        case NOT_TAKEN:
        case POP_TOP:
        case COPY:
        case SWAP:
        case UNARY_NEGATIVE:
        case UNARY_NOT:
        case TO_BOOL:
        case UNARY_INVERT:
        case BINARY_OP:
        case CALL_INTRINSIC_1:
        case COMPARE_OP:
        case IS_OP:
        case CONTAINS_OP:
        case LIST_APPEND:
        case STORE_SUBSCR:
        case DELETE_SUBSCR:
        case RAISE_VARARGS:
        case RETURN_VALUE:
        case NOP:
        case UNPACK_SEQUENCE:
        case LOAD_ATTR:
        case STORE_ATTR:
        case DELETE_ATTR:
        case STORE_GLOBAL:
        case DELETE_GLOBAL:
        case LOAD_GLOBAL:
        case LOAD_CONST:
        case LOAD_SMALL_INT:
        case LOAD_COMMON_CONSTANT:
        /* XXX tony: add support for these; neede for class def and modules */
        /*
        case LOAD_NAME:
        case STORE_NAME:
        */
        case LOAD_FAST:
        case LOAD_FAST_BORROW:
        case LOAD_FAST_CHECK:
        case LOAD_FAST_LOAD_FAST:
        case LOAD_FAST_BORROW_LOAD_FAST_BORROW:
        case STORE_FAST:
        case STORE_FAST_LOAD_FAST:
        case STORE_FAST_STORE_FAST:
        case DELETE_FAST:
        case BUILD_TUPLE:
        case BUILD_LIST:
        case BUILD_MAP:
        case JUMP_FORWARD:
        case JUMP_BACKWARD:
        case POP_JUMP_IF_FALSE:
        case POP_JUMP_IF_TRUE:
        case POP_JUMP_IF_NONE:
        case POP_JUMP_IF_NOT_NONE:
        case GET_ITER:
        case FOR_ITER:
        case END_FOR:
        case POP_ITER:
        case PUSH_NULL:
        case CALL:
        case CALL_KW:
        case BUILD_SLICE:
        case FORMAT_SIMPLE:
        case FORMAT_WITH_SPEC:
        case CONVERT_VALUE:
        case BUILD_STRING:
        case MAKE_FUNCTION:
        case SET_FUNCTION_ATTRIBUTE:
        case JUMP_BACKWARD_NO_INTERRUPT:
        case PUSH_EXC_INFO:
        case POP_EXCEPT:
        case CHECK_EXC_MATCH:
        case RERAISE:
        case LOAD_SPECIAL:
        case WITH_EXCEPT_START:
        case MAKE_CELL:
        case COPY_FREE_VARS:
        case LOAD_DEREF:
        case STORE_DEREF:
        case DELETE_DEREF:
            continue;
        default:
            goto not_ok;
        }
    }

    report = _find_merge_points(co);

    return PyCapsule_New(report, NULL, report_destructor);
not_ok:
    Py_RETURN_NONE;
}

PyObject *
psyco_get_merge_points(PyCodeObject *co, int module)
{
    CodeRecord *code_record = get_code_record(co);
    if (code_record->merge_points == NULL) {
        code_record->merge_points = _build_merge_points(co, module);
    }
    return code_record->merge_points;
}

MergePoint *
psyco_next_merge_point(PyObject *mergepoints, int position)
{
    MergePoint *mp = psyco_first_merge_point(mergepoints);
    while (mp->bytecode_position < position) {
        mp++;
    }
    return mp;
}

MergePoint *
psyco_first_merge_point(PyObject *mergepoints)
{
    return &(((MergePointReport *)PyCapsule_GetPointer(mergepoints, NULL))
                 ->mergepoints[0]);
}

MergePoint *
psyco_exact_merge_point(PyObject *mergepoints, int position)
{
    MergePoint *mp = psyco_next_merge_point(mergepoints, position);
    if (mp->bytecode_position == position) {
        return mp;
    }
    return NULL;
}

int
psyco_mp_flags(PyObject *mergepoints)
{
    MergePointReport *report = PyCapsule_GetPointer(mergepoints, NULL);
    return report->flags;
}
