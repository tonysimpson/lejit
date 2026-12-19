#include "mergepoints.h"
#include "bytecode.h"
#include <Python.h>
#include "Python/pycinternal.h"
#include "vcompiler.h"

typedef struct {
    int flags;
    Py_ssize_t mergepoint_count;
    /*
    NULL terminated.
    on allocation we extend this array to count(mergepoints) + 1.
    */
    mergepoint_t mergepoints[1];
} co_report_t;

static void
report_destructor(PyObject *capsule)
{
    PyMem_Free(PyCapsule_GetPointer(capsule, NULL));
}

/* count one more way of reaching 'pos' */
static void
add_entry(unsigned char *entry_count, int pos)
{
    if (entry_count[pos] < 8)
        entry_count[pos]++;
}

static co_report_t *
_find_merge_points(PyCodeObject *co)
{
    const unsigned char *bytecode = get_bytecode(co);
    int size = get_bytecode_size(co);
    int pos;
    instruction_t instr;
    Py_ssize_t mergepoint_count = 0;
    Py_ssize_t mergepoint_index = 0;
    co_report_t *report;
    unsigned char entry_count[size + 1]; /* by position */
    memset(entry_count, 0, sizeof(entry_count));

    entry_count[0] = 2; /* start of code is always a merge point */
    for (pos = 0; pos < size; pos = instr.next) {
        instr = read_instruction(bytecode, pos);
        switch (instr.opcode) {
            case RETURN_VALUE:
                break;
            case JUMP_ABSOLUTE:
                add_entry(entry_count, instr.oparg);
                break;
            case POP_JUMP_IF_FALSE:
                add_entry(entry_count, instr.oparg);
                add_entry(entry_count, instr.next);
                break;
            default:
                /* XXX tony: we only need MPs where we might
                   respawn/reenter need to tie this with pycompiler
                   and make effecient. Just making everything a
                   mergepoints works but I think it causes lots of
                   unnecessary reentry points to be written.
                 */
                entry_count[pos] = 8;
                add_entry(entry_count, instr.next);
        }
    }

    for (pos = 0; pos <= size; pos++) {
        if (entry_count[pos] > 1) {
            mergepoint_count++;
        }
    }

    report = (co_report_t *)PyMem_Malloc(
        sizeof(co_report_t) + (sizeof(mergepoint_t) * mergepoint_count));
    report->flags = mergepoint_count == 1 ? MP_FLAGS_INLINABLE : 0;
    report->mergepoint_count = mergepoint_count;
    for (pos = 0; pos <= size; pos++) {
        if (entry_count[pos] > 1) {
            report->mergepoints[mergepoint_index].bytecode_position = pos;
            report->mergepoints[mergepoint_index].entries.fatlist =
                PyList_New(0);
            mergepoint_index++;
        }
    }
    report->mergepoints[mergepoint_count].bytecode_position = INT_MAX;
    report->mergepoints[mergepoint_count].entries.fatlist = NULL;
    return report;
}

static PyObject *
_build_merge_points(PyCodeObject *co, int module)
{
    const unsigned char *bytecode = get_bytecode(co);
    int size = get_bytecode_size(co);
    int pos;
    instruction_t instr;
    co_report_t *report;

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

    for (pos = 0; pos < size; pos = instr.next) {
        instr = read_instruction(bytecode, pos);
        switch (instr.opcode) {
            case POP_TOP:
            case ROT_TWO:
            case ROT_THREE:
            case DUP_TOP:
            case UNARY_POSITIVE:
            case UNARY_NEGATIVE:
            case UNARY_NOT:
            case UNARY_INVERT:
            case BINARY_POWER:
            case LIST_APPEND:
            case INPLACE_POWER:
            case STORE_SUBSCR:
            case DELETE_SUBSCR:
            case RAISE_VARARGS:
            case RETURN_VALUE:
            case NOP:
            case UNPACK_SEQUENCE:
            case STORE_ATTR:
            case DELETE_ATTR:
            case STORE_GLOBAL:
            case DELETE_NAME:
            case DELETE_GLOBAL:
            case LOAD_CONST:
            /* XXX tony: add support for these; neede for class def and modules */
            /*
            case LOAD_NAME: 
            case STORE_NAME:
            */
            case LOAD_GLOBAL:
            case LOAD_FAST:
            case STORE_FAST:
            case DELETE_FAST:
            case BUILD_TUPLE:
            case BUILD_LIST:
            case BUILD_MAP:
            case MAP_ADD:
            case LOAD_ATTR:
            case COMPARE_OP:
            case IMPORT_NAME:
            case IMPORT_STAR:
            case IMPORT_FROM:
            case JUMP_FORWARD:
            case JUMP_IF_TRUE_OR_POP:
            case JUMP_IF_FALSE_OR_POP:
            case POP_JUMP_IF_FALSE:
            case POP_JUMP_IF_TRUE:
            case JUMP_ABSOLUTE:
            case GET_ITER:
            case FOR_ITER:
            case BINARY_MULTIPLY:
            case BINARY_MODULO:
            case BINARY_ADD:
            case BINARY_SUBTRACT:
            case BINARY_SUBSCR:
            case BINARY_LSHIFT:
            case BINARY_RSHIFT:
            case BINARY_AND:
            case BINARY_XOR:
            case BINARY_OR:
            case BINARY_TRUE_DIVIDE:
            case BINARY_FLOOR_DIVIDE:
            case INPLACE_TRUE_DIVIDE:
            case INPLACE_FLOOR_DIVIDE:
            case INPLACE_MULTIPLY:
            case INPLACE_MODULO:
            case INPLACE_ADD:
            case INPLACE_SUBTRACT:
            case INPLACE_LSHIFT:
            case INPLACE_RSHIFT:
            case INPLACE_AND:
            case INPLACE_XOR:
            case INPLACE_OR:
            case CALL_FUNCTION:
            case MAKE_FUNCTION:
            case BUILD_SLICE:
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

DEFINEFN PyObject *
psyco_get_merge_points(PyCodeObject *co, int module)
{
    PyObject *capsule_or_none;
    capsule_or_none = PyDict_GetItem(co_to_mp, (PyObject *)co);
    if (capsule_or_none == NULL) {
        capsule_or_none = _build_merge_points(co, module);
        PyDict_SetItem(co_to_mp, (PyObject *)co, capsule_or_none);
    }
    return capsule_or_none;
}

DEFINEFN mergepoint_t *
psyco_next_merge_point(PyObject *mergepoints, int position)
{
    mergepoint_t *mp = psyco_first_merge_point(mergepoints);
    while (mp->bytecode_position < position) {
        mp++;
    }
    return mp;
}

DEFINEFN mergepoint_t *
psyco_first_merge_point(PyObject *mergepoints)
{
    return &(((co_report_t *)PyCapsule_GetPointer(mergepoints, NULL))
                 ->mergepoints[0]);
}

DEFINEFN mergepoint_t *
psyco_exact_merge_point(PyObject *mergepoints, int position)
{
    mergepoint_t *mp = psyco_next_merge_point(mergepoints, position);
    if (mp->bytecode_position == position) {
        return mp;
    }
    return NULL;
}

DEFINEFN int
psyco_mp_flags(PyObject *mergepoints)
{
    co_report_t *report = PyCapsule_GetPointer(mergepoints, NULL);
    return report->flags;
}