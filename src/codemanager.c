#include "codemanager.h"
#include "platform.h"
#include <ipyencoding.h>

/*** Allocators for Large Executable Blocks of Memory ***/

#define BUFFER_SIGNATURE 0xE673B506 /* arbitrary */

typedef struct BigBuffer_s {
    long signature;
    char *position;
    bool inuse;
    struct BigBuffer_s *next;
} BigBuffer;

static BigBuffer *big_buffers = NULL;
static BigBuffer *completed_big_buffers = NULL;

static inline void
check_signature(BigBuffer *b)
{
    if (b->signature != BUFFER_SIGNATURE) {
        Py_FatalError("psyco: code buffer overwrite detected");
    }
}

static void
allocate_more_buffers(BigBuffer **bb)
{
    static char plat_ok = 0;
    char *p;
    long allocated;
    int num_bigblocks = 0;

    if (plat_ok != 'n') {
        /* try the platform-specific allocator */
        allocated = psyco_allocate_executable_buffer(BIG_BUFFER_SIZE, &p);
        num_bigblocks = allocated / BIG_BUFFER_SIZE;
        if (num_bigblocks <= 0) {
            /* failed */
            if (plat_ok == 0) {
                plat_ok = 'n'; /* doesn't work, don't try again */
            }
            else {
                OUT_OF_MEMORY();
            }
        }
        else {
            plat_ok = 'y'; /* works */
        }
    }
    if (num_bigblocks <= 0) {
        p = (char *)PyMem_MALLOC(BIG_BUFFER_SIZE);
        if (p == NULL) {
            OUT_OF_MEMORY();
        }
        num_bigblocks = 1;
    }
    while (--num_bigblocks >= 0) {
        /* the BigBuffer structure is put at the end of the buffer,
           with its signature to detect overflows (just in case) */
#define BUFFER_START_OFFSET (BIG_BUFFER_SIZE - sizeof(BigBuffer))
        BigBuffer *b;
        b = (BigBuffer *)(p + BUFFER_START_OFFSET);
        b->signature = BUFFER_SIGNATURE;
        b->position = p;
        b->next = NULL;
        /* insert 'b' at the end of the chained list */
        *bb = b;
        bb = &b->next;
        p += BIG_BUFFER_SIZE;
    }
}

static MachineCode *
get_next_buffer(MachineCode **limit)
{
    BigBuffer *b;
    BigBuffer **bb;
    for (b = big_buffers; b != NULL; b = b->next) {
        check_signature(b);
        if (!b->inuse) {
            break; /* returns the first (oldest) unlocked buffer */
        }
    }

    if (b == NULL) {
        /* no more free buffers, allocate one or a few new ones */
        for (bb = &big_buffers; *bb != NULL; bb = &(*bb)->next)
            ;
        allocate_more_buffers(bb);
        b = *bb;
    }
    b->inuse = true;
    *limit = ((MachineCode *)b) - GUARANTEED_MINIMUM;
    return (MachineCode *)b->position;
}

int
psyco_locked_buffers(void)
{
    BigBuffer *b;
    int count = 0;
    for (b = big_buffers; b != NULL; b = b->next) {
        if (b->inuse) {
            count++;
        }
    }
    return count;
}

static void
close_buffer_use(MachineCode *code)
{
    BigBuffer *b;
    for (b = big_buffers; b != NULL; b = b->next) {
        check_signature(b);
        if (b->position <= (char *)code && (char *)code <= (char *)b) {
            extra_assert(b->inuse);
            ALIGN_NO_FILL();
            /* unlock the buffer */
            b->position = (char *)code;
            b->inuse = false;

            if (code > ((MachineCode *)b) -
                           (BUFFER_MARGIN + 2 * GUARANTEED_MINIMUM)) {
                /* buffer nearly full, remove it from the chained list */
                BigBuffer **bb;
                for (bb = &big_buffers; *bb != b; bb = &(*bb)->next)
                    ;
                *bb = b->next;
                /* add it to the list of completed buffers */
                b->next = completed_big_buffers;
                completed_big_buffers = b;
            }
            return;
        }
    }
    Py_FatalError("psyco: code buffer allocator corruption");
}

static CodeBufferObject *
new_code_buffer(CompilerState *state, CompiledVersions *versions,
                MachineCode *proxy_to, MachineCode **plimit)
{
    CodeBufferObject *b;
    MachineCode *limit;
    psyco_trash_object(NULL);
    if (plimit == NULL) {
        plimit = &limit;
    }

    b = PyObject_New(CodeBufferObject, &CodeBuffer_Type);
    if (b == NULL) {
        OUT_OF_MEMORY();
    }
    if (proxy_to != NULL) {
        *plimit = NULL;
        b->codestart = proxy_to; /* points inside another code buffer */
        SET_CODEMODE(b, "proxy");
    }
    else {
        /* start a new code buffer */
        b->codestart = get_next_buffer(plimit);
        SET_CODEMODE(b, "(compiling)");
    }

    CompilerSnapshot_MarkNew(&b->snapshot);
    if (state == NULL) {
        CompilerSnapshot_MarkUnused(&b->snapshot);
    }
    else {
        if (is_respawning(state)) {
            Py_FatalError(
                "psyco: internal bug: respawning in new_code_buffer()");
        }
        CompilerSnapshot_Build(&b->snapshot, state);
        if (versions != NULL) {
            CompiledVersions_Add(versions, b);
        }
        state->respawn_cnt = 0;
        state->respawn_proxy = b;
    }
    return b;
}

CodeBufferObject *
psyco_new_code_buffer(CompilerState *state, CompiledVersions *versions,
                      MachineCode **plimit)
{
    return new_code_buffer(state, versions, NULL, plimit);
}

CodeBufferObject *
psyco_proxy_code_buffer(CompilerState *state, CompiledVersions *versions)
{
    return new_code_buffer(state, versions, state->code, NULL);
}

void
psyco_shrink_code_buffer(CodeBufferObject *obj, MachineCode *codeend)
{
    close_buffer_use(codeend);
    SET_CODEMODE(obj, "normal");
}

void
psyco_emergency_enlarge_buffer(MachineCode **pcode, MachineCode **pcodelimit)
{
    MachineCode *code = *pcode;
    MachineCode *nextcode;
    if (code - *pcodelimit > GUARANTEED_MINIMUM - MAXIMUM_SIZE_OF_FAR_JUMP) {
        Py_FatalError("psyco: code buffer overflowing");
    }

    nextcode = get_next_buffer(pcodelimit);

    le_trace_begin_simple_code(code);
    JUMP_TO(nextcode);
    le_trace_end_simple_code(code);
    close_buffer_use(code);

    *pcode = insn_code_label(nextcode);
}

/*****************************************************************/

static PyObject *trashed = NULL;

void
psyco_trash_object(PyObject *obj)
{
    Py_XDECREF(trashed);
    trashed = obj;
}

/*****************************************************************/

static PyObject *
codebuf_repr(CodeBufferObject *self)
{
    return PyUnicode_FromFormat("<code buffer ptr %p at %p>", self->codestart,
                                self);
}

static void
codebuf_dealloc(CodeBufferObject *self)
{
    CompilerSnapshot_Release(&self->snapshot);
    PyObject_Del(self);
}

PyTypeObject CodeBuffer_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "CodeBuffer",             /*tp_name*/
    sizeof(CodeBufferObject), /*tp_basicsize*/
    0,                        /*tp_itemsize*/
    /* methods */
    (destructor)codebuf_dealloc, /*tp_dealloc*/
    0,                           /*tp_print*/
    0,                           /*tp_getattr*/
    0,                           /*tp_setattr*/
    0,                           /*tp_compare*/
    (reprfunc)codebuf_repr,      /*tp_repr*/
    0,                           /*tp_as_number*/
    0,                           /*tp_as_sequence*/
    0,                           /*tp_as_mapping*/
    0,                           /*tp_hash*/
    0,                           /*tp_call*/
};

void
codemanager_init()
{
    PyType_Ready(&CodeBuffer_Type);
}