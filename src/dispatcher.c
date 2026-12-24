#include "dispatcher.h"
#include "Objects/pobject.h"   /* for Psyco_SafelyDeleteVar() */
#include "Python/pycompiler.h" /* for CompilerFrame_xxx() */
#include "blockalloc.h"
#include "codegen.h"
#include "codemanager.h"
#include "mergepoints.h"
#include "psyco.h"
#include "pycodegen.h" /* need_reference */
#include <idispatcher.h>
#include <ipyencoding.h> /* psyco_decref_c */

/***************************************************************/
/***                       Snapshots                           ***/
/***************************************************************/

struct vcilink_s {
    int time;
    union {
        Value *preva;
        Value **fix;
        void *data;
    } v;
    struct vcilink_s *next;
};

BLOCKALLOC_STATIC(vci, struct vcilink_s, 128)

typedef struct {
    /* pointers to an internal buffer for the creation of the pseudo-code
       copies, as well as for lookups */
    signed char *buf_begin;
    signed char *buf_end;
    signed char *buf_opc;      /* current opcode position */
    Source *buf_args;          /* current opargs position */
    long tmp_counter;          /* for links */
    struct vcilink_s *vcilink; /* pending links during decompression */
    struct vcilink_s sentinel;
} SnapshotBuffer;

/* XXX Argh, a global variable -- this is (just) tolerable because the
   algorithms depending on it are not re-entrent anyway. This lets us
   share a global all-purpose buffer between the pseudo-code creation
   and the lookups. */
static SnapshotBuffer cmpinternal = {NULL, NULL};

static signed char *
copy_buffer(SnapshotBuffer *current, int nsize)
{
    int opc_size = current->buf_end - current->buf_opc;
    signed char *buf = (signed char *)PyMem_MALLOC(nsize);
    if (buf == NULL) {
        OUT_OF_MEMORY();
    }
    memcpy(buf, current->buf_begin,
           ((signed char *)current->buf_args) - current->buf_begin);
    memcpy(buf + nsize - opc_size, current->buf_opc, opc_size);
    return buf;
}

static void
expand_buffer(void)
{
    signed char *nbuf;
    int opc_size = cmpinternal.buf_end - cmpinternal.buf_opc;
    int arg_size =
        ((signed char *)cmpinternal.buf_args) - cmpinternal.buf_begin;
    int nsize = (cmpinternal.buf_end - cmpinternal.buf_begin) * 3 / 2;
    if (nsize < 64) {
        nsize = 64;
    }
    nbuf = copy_buffer(&cmpinternal, nsize);
    if (cmpinternal.buf_begin != cmpinternal.buf_end) {
        PyMem_FREE(cmpinternal.buf_begin);
    }
    cmpinternal.buf_begin = nbuf;
    cmpinternal.buf_end = nbuf + nsize;
    cmpinternal.buf_opc = cmpinternal.buf_end - opc_size;
    cmpinternal.buf_args = (Source *)(nbuf + arg_size);
}

#define OPC_EXT (-1)
#define OPC_NULL (-2)
#define OPC_LINK (-3) /* and the following negative numbers */

/* Note: the pseudo-code is built in left-to-right array order,
   but it is intended to be read backwards, thus uncompression creates
   the arrays right-to-left. */
static inline void
put_arg(Source arg)
{
    if (cmpinternal.buf_opc < (signed char *)(cmpinternal.buf_args + 1)) {
        expand_buffer();
    }
    *cmpinternal.buf_args++ = arg;
}

static inline void
put_opc(int opc)
{
    if (!(-128 <= opc && opc < 128)) {
        put_arg((Source)opc);
        opc = OPC_EXT;
    }
    if (cmpinternal.buf_opc == (signed char *)cmpinternal.buf_args) {
        expand_buffer();
    }
    *--cmpinternal.buf_opc = opc;
}

static void
compress_array(ValueArray *aa)
{
    int i;
    int length = aa->count;
    /*while (length > 0 && aa->items[length-1] == NULL)
      length--;  ---- invalid optimization ---- */
    for (i = 0; i < length; i++) {
        Value *a = aa->items[i];
        if (a == NULL) {
            put_opc(OPC_NULL); /* emit OPC_NULL */
        }
        else if (a->tmp != NULL) {
            long prevcounter = (long)a->tmp; /* already seen, emit a link */
            put_opc(OPC_LINK - (cmpinternal.tmp_counter - prevcounter));
        }
        else {
            int length;
            Source arg;
            a->tmp = (Value *)(++cmpinternal.tmp_counter);
            arg = a->source;
            if (is_compiletime(arg)) {
                sk_incref(CompileTime_Get(arg));
                length = 0;
            }
            else {
                length = a->array->count;
                if (length) { /* avoid recursive call if unneeded */
                    compress_array(a->array); /* store the subarray */
                }
            }
            put_arg(a->source); /* store the 'source' field */
            put_opc(length);    /* store the length of the subarray */
        }
    }
}
/* Compression note: if we implement sharing of common initial segments
   (which could save another 50% memory) we get better results by storing
   the 'source' field *before* its sub-array. This will complicate
   compatible_array() a bit. */

static inline Source
get_arg(void)
{
    return *--cmpinternal.buf_args;
}

static inline int
get_opc(void)
{
    int result = *cmpinternal.buf_opc++;
    if (result == OPC_EXT) {
        result = (int)get_arg();
    }
    return result;
}

static void
push_link(int opc, void *ndata)
{
    int ntime = cmpinternal.tmp_counter + (OPC_LINK - opc);
    struct vcilink_s **q;
    struct vcilink_s *p = psyco_llalloc_vci();
    p->time = ntime;
    p->v.data = ndata;

    /* Record the pending link by inserting it inon the vcilink linked list.
       'ntime' is the value that tmp_counter will have when the pending
       item is found, so currently 'ntime >= tmp_counter'.
       This linked list is sorted against the time, smallest time first. */
    q = &cmpinternal.vcilink;
    while ((*q)->time < ntime) {
        q = &(*q)->next;
    }
    p->next = *q; /* insert new item at the correct position */
    *q = p;
}

static void
uncompress_array(ValueArray *result)
{
    int i = result->count;
    while (i--) {
        Value *a;
        int opc = get_opc();
        if (opc >= 0) { /* new item, potentially with its sub-array */
            a = Value_NewSkRef(get_arg());
            if (opc != 0) { /* test to make the common path (opc==0) faster */
                a->array = ValueArray_New(opc);
                uncompress_array(a->array);
            }
        }
        else if (opc == OPC_NULL) { /* NULL */
            continue; /* there is already NULL in result->items[i] */
        }
        else { /* link to an item not built yet */
            push_link(opc, &result->items[i]);
            continue;
        }

        /* At this point we have a real item to store into the array */
        while (cmpinternal.tmp_counter == cmpinternal.vcilink->time) {
            struct vcilink_s *p = cmpinternal.vcilink;
            cmpinternal.vcilink = p->next;
            /* resolve link */
            Value_Incref(a);
            *p->v.fix = a;
            psyco_llfree_vci(p);
        }
        cmpinternal.tmp_counter++;
        result->items[i] = a;
    }
}

static void
parse_array(int length, bool clear)
{ /* highly simplified version of
     uncompress_array() that does nothing */
    extra_assert(length >= 0);
    while (length--) {
        int opc = get_opc();
        if (opc >= 0) {
            Source arg = get_arg();
            parse_array(opc, clear);
            if (clear && is_compiletime(arg)) {
                sk_decref(CompileTime_Get(arg));
            }
        }
    }
}

static void
find_runtimes_in_array(ValueArray *aa, int length, find_runtime_func callback,
                       void *extra)
{ /* simplified version of uncompress_array()
     that does not build anything */
    extra_assert(length >= 0);
    while (length--) {
        int opc = get_opc();
        if (opc >= 0) {
            Value *a;
            Source source = get_arg();
            if (is_compiletime(source)) {
                /* no run-time value should exist under a compile-time one */
                extra_assert(aa == NULL || length < aa->count);
                if (opc > 0) {
                    find_runtimes_in_array(NULL, opc, NULL, NULL);
                }
            }
            else {
                extra_assert(aa != NULL && length < aa->count);
                a = aa->items[length];
                if (is_runtime(source)) {
                    (*callback)(a, source, extra);
                }
                if (opc > 0) {
                    find_runtimes_in_array(a->array, opc, callback, extra);
                }
            }
        }
    }
}

static inline void
load_snapshot(CompilerSnapshot *snapshot)
{
    cmpinternal.buf_opc = (signed char *)snapshot->values;
    cmpinternal.buf_args = snapshot->values;
}

void
CompilerSnapshot_FindRuntimes(CompilerSnapshot *snapshot, ValueArray *aa,
                              find_runtime_func callback, void *extra)
{
    load_snapshot(snapshot);
    find_runtimes_in_array(aa, get_opc(), callback, extra);
}

static inline void
compress_values(CompilerSnapshot *snapshot, ValueArray *aa)
{
    int opc_size, arg_size;
    signed char *nbuf;
    cmpinternal.buf_opc = cmpinternal.buf_end;
    cmpinternal.buf_args = (Source *)cmpinternal.buf_begin;
    cmpinternal.tmp_counter = 0;
    clear_tmp_marks(aa);
    compress_array(aa);
    put_opc(aa->count);
    opc_size = cmpinternal.buf_end - cmpinternal.buf_opc;
    arg_size = ((signed char *)cmpinternal.buf_args) - cmpinternal.buf_begin;
    nbuf = copy_buffer(&cmpinternal, arg_size + opc_size);
    snapshot->values = (Source *)(nbuf + arg_size);
}

static inline void
load_snapshot_and_links(CompilerSnapshot *snapshot)
{
    load_snapshot(snapshot);
    cmpinternal.tmp_counter = 0;
    cmpinternal.vcilink = &cmpinternal.sentinel;
    cmpinternal.sentinel.time = INT_MAX; /* sentinel */
}

static inline int
values_count(CompilerSnapshot *snapshot)
{
    int result;
    if (snapshot->values == NULL) {
        return 0;
    }
    load_snapshot(snapshot);
    result = get_opc();
    extra_assert(result >= 0);
    return result;
}

static inline void
uncompress_values(ValueArray *aa, CompilerSnapshot *snapshot)
{
    load_snapshot_and_links(snapshot);
    aa->count = get_opc();
    uncompress_array(aa);
    /* no more pending link should be left */
    extra_assert(cmpinternal.vcilink == &cmpinternal.sentinel);
}

static inline void
release_values(CompilerSnapshot *snapshot)
{
    if (snapshot->values != NULL) {
        load_snapshot(snapshot);
        parse_array(get_opc(),
                    true); /* find the beginning of the pseudo-code */
        PyMem_FREE(cmpinternal.buf_args);
    }
}

/***************************************************************/

void
CompilerSnapshot_Build(CompilerSnapshot *snapshot, CompilerState *state)
{
    psyco_assert_coherent1(state, false);
    clear_tmp_marks(&state->values);
    compress_values(snapshot, &state->values);
    snapshot->stack_depth = state->stack_depth;
    SAVE_PROCESSOR_SNAPSHOT(snapshot, state);
    snapshot->frame = CompilerFrame_NewSnapshot(&state->frame);
}

void
CompilerSnapshot_Release(CompilerSnapshot *snapshot)
{
    if (snapshot->frame != NULL) {
        CompilerFrame_DeleteSnapshot(snapshot->frame);
    }
    release_values(snapshot);
}

static void
find_regs_array(ValueArray *source, CompilerState *state)
{
#if HAVE_CCREG
    Condition condition;
#endif
    int i = source->count;
    while (i--) {
        Value *a = source->items[i];
        if (a != NULL) {
            Source src = a->source;
#if REG_TOTAL > 0
            if (is_runtime(src) && !is_reg_none(src)) {
                REG_NUMBER(state, getreg(src)) = a;
            }
            else
#endif
#if HAVE_CCREG
                if ((condition = psyco_vsource_cc(src)) != CC_ALWAYS_FALSE)
                state->ccregs[INDEX_CC(condition)] = a;
            else
#endif
                /* nothing */;
            if (a->array != NullArray) {
                find_regs_array(a->array, state);
            }
        }
    }
}

CompilerState *
CompilerSnapshot_Unfreeze(CompilerSnapshot *snapshot)
{
    /* rebuild a CompilerState from 'this' */
    CompilerState *state = CompilerState_New(values_count(snapshot));
    state->stack_depth = get_stack_depth(snapshot);
    RESTORE_PROCESSOR_SNAPSHOT(snapshot, state);
    uncompress_values(&state->values, snapshot);
    find_regs_array(&state->values, state);
    copy_snapshot_fields(&state->frame, snapshot->frame);
    CompilerFrame_Build(state, psyco_get_merge_points(state->frame.co, -1));
    psyco_assert_coherent(state);
    return state;
}

/*****************************************************************
 * Respawning is restoring a frozen compiler state into a live
 * CompilerState and restarting the compilation. It will produce
 * exactly the same code up to a given point. This point was
 * a jump in the run-time code, pointing to code that we did
 * not compile yet. The purpose of 'replaying' the compilation
 * is to rebuild exactly the same state as the compiler had when
 * it emitted the jump instruction in the first place. At this
 * point we can go on with the real compilation of the missing
 * code.
 *
 * This is all based on the idea that we want to avoid tons
 * of copies of CompilerStates all around for all pending
 * compilation branches, and there are a lot of them -- e.g. all
 * instructions that could trigger an exception have such a
 * (generally uncompiled) branch.
 *****/

typedef struct Respawn_s {
    CodeBufferObject *self;
    void *write_jmp;
    int respawn_cnt;
    CodeBufferObject *respawn_from;
} Respawn;

static MachineCode *
do_respawn(Respawn *rs)
{
    /* called when entering a not-compiled branch requiring a respawn */
    MachineCode *code;
    CodeBufferObject *firstcodebuf;
    CodeBufferObject *codebuf;
    CompilerState *state;

    /* we might have a chain of code buffers, each containing a conditional
       jump to the next one. It ends with a proxy (not-yet-compiled) calling
       the function do_respawn().

       +----------+
       |  ...     |
       |  Jcond ----------->  +----------+
       |  ...     |           |  ...     |
       +----------+           |  Jcond ----------->   +-----------------+
                              |  ...     |            | CALL do_respawn |
                              +----------+            +-----------------+

       The structure 'rs' is stored in the last block (the proxy).
       'rs->respawn_from' is the previous code buffer.
       'rs->respawn_from->snapshot.respawned_from' is the previous one.
       etc.
    */
    int respawn_cnt = rs->respawn_cnt;
    /* find the first code buffer in the chain */
    for (firstcodebuf = rs->respawn_from;
         firstcodebuf->snapshot.respawned_from != NULL;
         firstcodebuf = firstcodebuf->snapshot.respawned_from) {
        respawn_cnt = firstcodebuf->snapshot.respawned_cnt;
    }
    /* respawn there */
    state = CompilerSnapshot_Unfreeze(&firstcodebuf->snapshot);

    codebuf = psyco_new_code_buffer(NULL, NULL, &state->codelimit);
    codebuf->snapshot.respawning = rs;
    codebuf->snapshot.respawned_cnt = rs->respawn_cnt;
    codebuf->snapshot.respawned_from = firstcodebuf;
    state->code = insn_code_label(codebuf->codestart);
    /* respawn by restarting the Python compiler at the beginning of the
       instruction where it left. It will probably re-emit a few machine
       instructions -- not needed, they will be trashed, but this has
       rebuilt the correct CompilerState state. This occurs when eventually
       a positive detect_respawn() is issued. */
    state->respawn_cnt = -respawn_cnt;
    state->respawn_proxy = codebuf;

    code = GLOBAL_ENTRY_POINT(state);

    SHRINK_CODE_BUFFER(codebuf, code, "respawned");
    /* make sure detect_respawn() succeeded */
    psyco_assert(codebuf->snapshot.respawned_from == rs->respawn_from);

    /* fix the jump to point to 'codebuf->codestart' */
    change_cond_jump_target(rs->write_jmp, (MachineCode *)codebuf->codestart);

    /* cannot Py_DECREF(cp->self) because the current function is returning
       into that code now, but any time later is fine: use the trash of
       codemanager.c
     */
    psyco_trash_object((PyObject *)rs->self);
    /* XXX don't know what to do with this reference to codebuf */
    return codebuf->codestart;
}

void
psyco_respawn_detected(CompilerState *state)
{
    /* this is called when detect_respawn() succeeds. We can now proceed
       to the next code block in the picture above. When we reach the
       last one, it means we are about to compile the 'special' branch of
       a conditional jump -- the one that is not compiled yet.
    */
    CodeBufferObject *codebuf = state->respawn_proxy;
    CodeBufferObject *current = codebuf->snapshot.respawned_from;
    Respawn *rs = codebuf->snapshot.respawning;

    /* 'codebuf' is the new block we are writing.
       'current' is the block we are currently respawning.
       'rs->respawn_from' is the last block before the proxy calling
          do_respawn(). */
    if (current == rs->respawn_from) {
        /* respawn finished */
        extra_assert(values_count(&codebuf->snapshot) == 0);
        CompilerSnapshot_Build(&codebuf->snapshot, state);
    }
    else {
        /* proceed to the next block */
        CodeBufferObject *nextblock;
        int respawn_cnt = rs->respawn_cnt;
        for (nextblock = rs->respawn_from;
             nextblock->snapshot.respawned_from != current;
             nextblock = nextblock->snapshot.respawned_from) {
            respawn_cnt = nextblock->snapshot.respawned_cnt;
        }
        codebuf->snapshot.respawned_from = nextblock;
        state->respawn_cnt = -respawn_cnt;
    }
    /* restart at the beginning of the buffer, overriding the code written
       so far. XXX when implementing freeing of code, be careful that this
       lost code does not looses references to other objects as well.
       Use is_respawning() to bypass the creation of all references when
       compiling during respawn. */
    state->code = (MachineCode *)codebuf->codestart;
    INIT_CODE_EMISSION(state->code);
}

void *
psyco_prepare_respawn_ex(CompilerState *state, Condition jmpcondition,
                         void *fn, size_t extrasize)
{
    /* ignore calls to psyco_prepare_respawn() while currently respawning */
    if (!is_respawning(state)) {
        char *closure;
        Respawn *rs;
        MachineCode *calling_code;
        MachineCode *calling_limit;
        MachineCode *limit;
        CodeBufferObject *codebuf = psyco_new_code_buffer(NULL, NULL, &limit);

        extra_assert((int)jmpcondition < CC_TOTAL);

        /* the proxy contains only a jump to do_respawn,
           followed by a Respawn structure */
        calling_code = state->code;
        calling_limit = state->codelimit;
        state->code = insn_code_label(codebuf->codestart);
        state->codelimit = limit;
        closure = (char *)psyco_call_code_builder(
            state, fn, true, SOURCE_DUMMY, extrasize + sizeof(Respawn));
        rs = (Respawn *)(closure + extrasize);
        SHRINK_CODE_BUFFER(codebuf, state->code, "respawn");
        /* fill in the Respawn structure */
        extra_assert(state->respawn_proxy != NULL);
        rs->self = codebuf;
        rs->respawn_cnt = state->respawn_cnt;
        rs->respawn_from = state->respawn_proxy;

        /* write the jump to the proxy */
        state->code = calling_code;
        state->codelimit = calling_limit;
        psyco_resolved_cc(state,
                          INVERT_CC(jmpcondition)); /* no jump => cond false */
        rs->write_jmp = conditional_jump_to(
            state, (MachineCode *)codebuf->codestart, jmpcondition);
        return closure;
    }
    else {
        /* respawning: come back at the beginning of the trash memory for
           the next instructions, knowing the cond false as above, so the
           state is the same as the first time */
        state->code = (MachineCode *)state->respawn_proxy->codestart;
        INIT_CODE_EMISSION(state->code);
        psyco_resolved_cc(state, INVERT_CC(jmpcondition));
        return NULL;
    }
}

bool
psyco_prepare_respawn(CompilerState *state, Condition jmpcondition)
{
    if (detect_respawn(state)) {
        /* the jump was taken, and the flags are lost on the way through
           do_respawn(), so values made from them are known instead */
        psyco_resolved_cc(state, jmpcondition);
        return true;
    }
    psyco_prepare_respawn_ex(state, jmpcondition, &do_respawn, 0);
    return false;
}

MachineCode *
psyco_do_respawn(void *arg, int extrasize)
{
    Respawn *rs = (Respawn *)(((char *)arg) + extrasize);
    return do_respawn(rs);
}

MachineCode *
psyco_dont_respawn(void *arg, int extrasize)
{
    Respawn *rs = (Respawn *)(((char *)arg) + extrasize);
    return resume_after_cond_jump(rs->write_jmp);
}

int
runtime_NON_NULL_f(CompilerState *state, Value *value)
{
    Condition condition = integer_NON_NULL(state, value);
    return condition == CC_ERROR ? -1 : runtime_condition_f(state, condition);
}

int
runtime_NON_NULL_t(CompilerState *state, Value *value)
{
    Condition condition = integer_NON_NULL(state, value);
    return condition == CC_ERROR ? -1 : runtime_condition_t(state, condition);
}

int
runtime_in_bounds(CompilerState *state, Value *value, long lowbound,
                  long highbound)
{
    Condition condition;
    if (highbound == LONG_MAX) {
        if (lowbound == LONG_MIN) {
            return 1;
        }
        condition = integer_cmp_i(state, value, lowbound, Py_GE);
    }
    else if (lowbound == 0) {
        condition =
            integer_cmp_i(state, value, highbound, Py_LE | COMPARE_UNSIGNED);
    }
    else {
        if (lowbound != LONG_MIN) {
            condition = integer_cmp_i(state, value, lowbound, Py_GE);
            if (condition == CC_ERROR) {
                return -1;
            }
            if (!runtime_condition_t(state, condition)) {
                return 0;
            }
        }
        condition = integer_cmp_i(state, value, highbound, Py_LE);
    }
    return condition == CC_ERROR ? -1 : runtime_condition_t(state, condition);
}

void
CompilerState_EmergencyCodeRoom(CompilerState *state)
{
    if (!is_respawning(state)) {
        /* non-respawning case: start a new buffer, and code a JMP at
           the end of the current buffer. Note that it is exceptional
           to reach this point. Normally, pycompiler.c regularly checks
           that we are not reaching the end of the buffer, and if so,
           pauses compilation. */
        psyco_emergency_enlarge_buffer(&state->code, &state->codelimit);
    }
    else {
        /* respawning case: trash everything written so far */
        state->code = (MachineCode *)state->respawn_proxy->codestart;
        INIT_CODE_EMISSION(state->code);
    }
}

/*****************************************************************/

/* forward */
static bool compatible_array(ValueArray *aa, int count, ValueArray **result,
                             ValueArray *reference, int recdepth);

static bool
compatible_value(Value *a, Source bsource, int bcount, ValueArray **result,
                 Value *aref, int recdepth)
{
    /* Check if 'a' matches 'bsource'. */
    long diff;

    /* If 'aref!=a' then 'aref' is a Value* that already passed the test
       against the same 'bsource'. In this case there is an extra test:
       as the two nodes 'a' and 'aref' are not shared in 'aa', but shared
       in 'bb', then they must not be run-time sources, because the
       compiler could have used this fact when compiling from 'bb'
       (typically, this single value was in a single register).  Nor can
       they be mutable virtual-time values, for identity reasons. */
    if (a != aref) {
        switch (gettime(bsource)) {
        case RunTime:
            return false;

        case VirtualTime:
            if (SVIRTUAL_MUTABLE(VirtualTime_Get(bsource))) {
                return false;
            }
            break;

        default:;
        }
    }

    /* invariant */
    extra_assert(cmpinternal.tmp_counter <= cmpinternal.vcilink->time);

    if (a == NULL) {
        return false; /* NULL not compatible with non-NULL */
    }
    diff = ((long)a->source) ^ ((long)bsource);
    if (diff != 0) {
        if ((diff & TimeMask) != 0) {
            return false; /* not the same TIME_MASK */
        }

        switch (gettime(a->source)) {
        case RunTime:
            if ((diff & (RunTime_NoRef | RunTime_NonNeg |
                         RunTime_Megamorphic)) != 0) {
                /* from 'with ref' to 'without ref' or vice-versa:
                   a source in 'a' with reference cannot pass for
                   a source in 'b' without reference */
                if ((a->source & RunTime_NoRef) == 0 &&
                    (bsource & RunTime_NoRef) != 0) {
                    return false;
                }
                /* from 'non-negative' to 'possibly negative' or vice-versa:
                   a source in 'a' which may be negative cannot pass for
                   a source in 'b' which cannot */
                if ((a->source & RunTime_NonNeg) == 0 &&
                    (bsource & RunTime_NonNeg) != 0) {
                    return false;
                }
                /* a source in 'a' which is flagged as megamorphic should
                   not fall back to a source in 'b' which is not */
                if ((a->source & RunTime_Megamorphic) != 0 &&
                    (bsource & RunTime_Megamorphic) == 0) {
                    return false;
                }
            }
            break;

        case CompileTime:
            /* code compiled for a class that was freed is never used
               again: a new object at its address is something else */
            if ((CompileTime_Get(bsource)->refcount1_flags & SkFlagFreed) !=
                0) {
                return false;
            }
            if (CompileTime_Get(a->source)->value !=
                CompileTime_Get(bsource)->value) {
                if ((CompileTime_Get(bsource)->refcount1_flags &
                     SkFlagFixed) != 0) {
                    return false; /* b's value is fixed */
                }
                /* 'a' is fixed too. It was probably just promoted, and making
                   it run-time again would jump back to the code before the
                   promotion, in an infinite loop. It may also be the NULL of
                   an undefined local variable, which must never become a
                   run-time value. */
                if ((CompileTime_Get(a->source)->refcount1_flags &
                     SkFlagFixed) != 0) {
                    return false;
                }
                else {
                    /* approximative match, might un-promote 'a' from
                       compile-time to run-time. */
                    int i, ocount = (*result)->count;
                    /* do not add several time the same value to the array */
                    for (i = 0; i < ocount; i++) {
                        if ((*result)->items[i] == a) {
                            break;
                        }
                    }
                    if (i == ocount) {
                        *result = ValueArray_Grow(*result, ocount + 1);
                        (*result)->items[ocount] = a;
                    }
                }
            }
            break;

        default:          /* case VirtualTime */
            return false; /* different virtual sources */
        }
    }

    if (bcount == 0 && a->array == NullArray) {
        return true; /* shortcut */
    }

    if (is_compiletime(bsource)) {
        /* For compile-time values we don't bother comparing
           subarrays, because they only have a caching role
           in this case; they should never contain information
           different from what psyco_get_field() can load or
           reload from immutable data. */
        extra_assert(bcount == 0);
        return true;
    }

    return compatible_array(a->array, bcount, result, aref->array,
                            recdepth + 1);
}

/* Test for compatibility. 'aa' is the array from the live CompilerState, 'bb'
   is from the snapshot. It must be allowable for the living state 'aa' to jump
   back to the code already produced for the state 'bb'. There might be more
   information in 'aa' than in 'bb' (which will then just be discarded), but
   the converse is not allowable. Moreover, if two slots in the arrays point to
   the same Value in 'bb', they must also do so in 'aa' because the code
   compiled from 'bb' might have used this fact. Conversely, shared pointers in
   'aa' need *not* be shared any more in 'bb'.

   The sharing rule only applies to run-time values: for compile-time and
   virtual-time values, being shared or not is irrelevant to the compilation
   process.

   Returns false if incompatible, otherwise fills the 'result' array with the
   variables to un-promote.

   'bb' is never built: this reads the pseudo-code directly, as
   uncompress_array() does. */
static bool
compatible_array(ValueArray *aa, int count, ValueArray **result,
                 ValueArray *reference, int recdepth)
{
    /* 'reference' is a either 'aa', or another array of items that already
       passed the test against the same pseudo-code. This lets us check
       shared structures. */

    /* special-case test. See comments below. */
#define CHECK_FOR_NULL(a)                                                     \
    if (a != NULL) {                                                          \
        /* if there is no proved progress, and 'a'                            \
           might just have been promoted,                                     \
           then we have to let compilation go on */                           \
        if (*result == NullArray && is_compiletime(a->source) &&              \
            ((CompileTime_Get(a->source)->refcount1_flags & SkFlagFixed) !=   \
             0))                                                              \
            return false;                                                     \
        /* if we are not too deep in the array, then we might as              \
           well try compiling with this extra information */                  \
        if (recdepth <= 2)                                                    \
            return false;                                                     \
    }

    int i;
    /* count = bb->count; */
    extra_assert(count >= 0);
    if (aa->count != count) {
        if (aa->count <
            count) /* array too short; ok only if the extra items */
        {          /*   in 'bb' are all NULL.                     */
            do {
                if (get_opc() != OPC_NULL) {
                    return false; /* differs */
                }
            } while (aa->count < --count);
        }
        else /* array too long */
        {
            /* the extra items in 'aa' must all be NULL. This is not strictly
               necessary for a compatibility (the above condition is more
               precise) but I guess that you get better results this way,
               because you have more information for a recompilation.
               XXX This assumption should be tested. */

            /* This potentially allows for unbounded array depth,
               so we disable it after a given depth and revert to the
               old behavior: all extra items are matched against b == NULL
               life below. */
            for (i = aa->count; i > count;) {
                Value *a = aa->items[--i];
                CHECK_FOR_NULL(a)
            }
        }
    }
    for (i = count; i--;) {
        int opc = get_opc();
        Value *a = aa->items[i];

        /* invariant */
        extra_assert(cmpinternal.tmp_counter <= cmpinternal.vcilink->time);

        if (opc == OPC_NULL) /* 'b' is NULL */
        {
            /* if b == NULL, any value in 'a' is ok --
               with the exception of a fixed compile-time value, as
               created by a promotion. Without the following test,
               Psyco sometimes emits an infinite loop because the
               CompilerState after promotion is found to be compatible
               with itself just before promotion. */
            CHECK_FOR_NULL(a)
        }
        else if (opc < 0) /* 'b' is a link to another 'b'. */
        {
            /* We cannot compare right now the 'a' with the corresponding 'b'
               because we do not know it yet. We record the comparison as
               "to be done later" in the linked list. */
            if (a == NULL) {
                return false; /* shortcut: cannot match later */
            }
            push_link(opc, a);
        }
        else /* 'b' is a Value */
        {
            Source bsource = get_arg();

            /* Save the current position (resolving links require
               backtracking) */
            signed char *saved_buf_opc = cmpinternal.buf_opc;
            Source *saved_buf_args = cmpinternal.buf_args;
            int saved_tmp_counter = cmpinternal.tmp_counter;

            /* Compare 'a' and 'bsource'. */
            extra_assert(i < reference->count);
            if (!compatible_value(a, bsource, opc, result, reference->items[i],
                                  recdepth)) {
                return false;
            }

            /* Only after the above call we know if any link previously pending
               link just resolved into the current 'b'. */
            if (cmpinternal.tmp_counter == cmpinternal.vcilink->time) {
                bool ok = true;
                struct vcilink_s *pending =
                    NULL; /* links that resolve to 'b' */
                struct vcilink_s *p;
                Value *preva;

                while (1) {
                    /* Move all links with the current time to 'pending' */
                    while (cmpinternal.tmp_counter ==
                           cmpinternal.vcilink->time) {
                        p = cmpinternal.vcilink;
                        cmpinternal.vcilink = p->next;
                        p->next = pending;
                        pending = p;
                    }
                    extra_assert(cmpinternal.tmp_counter <
                                 cmpinternal.vcilink->time);
                    if (!pending) {
                        break; /* done */
                    }

                    /* Resolve the next link */
                shortcut1:
                    p = pending;
                    pending = p->next;
                    preva = p->v.preva;
                    psyco_llfree_vci(p);

                    /* First check if the same link is found later in the
                       linked list, and ignore it if so (optimization). */
                    for (p = pending; p; p = p->next) {
                        if (p->v.preva == preva) {
                            goto shortcut1;
                        }
                    }

                    if (ok && preva != a) {
                        /* the two Values shared in 'bb' are not shared in
                           'aa', i.e. two nodes are shared in 'bb' but not in
                           'aa'. We must compare the second node in 'aa' again
                           with the same single node of 'bb'. */
                        /* Backtracking */
#if ALL_CHECKS
                        signed char *buf_opc1 = cmpinternal.buf_opc;
                        Source *buf_args1 = cmpinternal.buf_args;
                        int tmp_counter1 = cmpinternal.tmp_counter;
#endif
                        cmpinternal.tmp_counter = saved_tmp_counter;
                        cmpinternal.buf_args = saved_buf_args;
                        cmpinternal.buf_opc = saved_buf_opc;
                        ok = compatible_value(preva, bsource, opc, result, a,
                                              recdepth);
#if ALL_CHECKS
                        if (ok) {
                            extra_assert(buf_opc1 == cmpinternal.buf_opc);
                            extra_assert(buf_args1 == cmpinternal.buf_args);
                            extra_assert(tmp_counter1 ==
                                         cmpinternal.tmp_counter);
                        }
#endif
                    }

                    /* go on with the loop even if !ok, to free all items left
                       in [pbegin, pend[. They must be freed now because they
                       are no longer members of the main linked list -- the
                       members of the linked list are freed automatically by
                       compatible_snapshot() */
                }

                if (!ok) {
                    return false;
                }
            }

            cmpinternal.tmp_counter++;
            extra_assert(cmpinternal.tmp_counter <= cmpinternal.vcilink->time);
        }
    }
    return true;
#undef CHECK_FOR_NULL
}

static inline bool
compatible_snapshot(ValueArray *aa, CompilerSnapshot *snapshot, Match *result)
{
    bool ok;
    load_snapshot_and_links(snapshot);
    ok = compatible_array(aa, get_opc(), &result->diff, aa, 0);

    /* free the linked list (it should already be free if 'ok') */
    while (cmpinternal.vcilink != &cmpinternal.sentinel) {
        struct vcilink_s *p = cmpinternal.vcilink;
        cmpinternal.vcilink = p->next;
        psyco_llfree_vci(p);
    }

    return ok;
}

void
psyco_delete_unused_vars(CompilerState *state, CompiledVersions *versions)
{
    int i, limit;
    PyObject *plist = versions->fatlist;
    extra_assert(PyList_Check(plist));
    limit = PyList_GET_SIZE(plist);
    for (i = 0; i < limit; i++) {
        int num;
        Value *value;
        PyObject *o1 = PyList_GET_ITEM(plist, i);
        if (!PyLong_Check(o1)) {
            break;
        }
        num = PyLong_AS_LONG(o1);
        /* delete variable 'num' (it might already be unset) */
        /* note that if psyco_delete_unused_vars() is called by
           psyco_compile_code(), before any buffer is allocated,
           it may not emit any code. */
        value = LOCALS_ARRAY[num];
        LOCALS_ARRAY[num] = Psyco_SafelyDeleteVar(state, value);
        Value_Decref(value, state);
    }
}

/*
 XXX tony: Fix this
 This function is used to find the Value and frozen source corresponding to
 the return addess on the stack and compare there locations for 16 byte
 alignment

 CompilerSnapshot_FindRuntimes walks the arrays in reverse order so the return
 value is the last thing to be visited so its of to do this test and just
 overwrite the previous none-return address results.

 This is a kludge until I understand the freezing code and find a better way to
 handle call alignement
 */
static void
compare_return_address_in_a_stupid_way(Value *a, RunTimeSource bsource,
                                       int *alignment_match)
{
    *alignment_match = (getstack(a->source) % 16) == (getstack(bsource) % 16);
}

Match *
psyco_compatible(CompilerState *state, CompiledVersions *patterns)
{
    static Match
        result; /* argh, a global variable -- well, the rest of
                           the implementation is not re-entrant anyway */
    ValueArray *bestresult = NULL; /* best result so far */
    CodeBufferObject *bestbuf = NULL;
    int i;
    PyObject *plist = patterns->fatlist;
    extra_assert(PyList_Check(plist));
    i = PyList_GET_SIZE(plist);
    while (i--) /* the most dummy algorithm: step by step in the list, */
    {           /* checking for a match at each step.                  */
        CodeBufferObject *codebuf;
        PyObject *o1 = PyList_GET_ITEM(plist, i);
        codebuf = (CodeBufferObject *)o1;
        result.matching = codebuf;
        result.diff = NullArray;
        if (compatible_snapshot(&state->values, &codebuf->snapshot, &result)) {
            int alignment_match = -1;
            CompilerSnapshot_FindRuntimes(
                &codebuf->snapshot, &state->values,
                (find_runtime_func)&compare_return_address_in_a_stupid_way,
                &alignment_match);
            if (alignment_match != 1) {
                continue;
            }
            if (result.diff == NullArray) {
                /* Total match */
                if (bestresult != NULL) {
                    ValueArray_Release(bestresult);
                }
                return &result;
            }
            else {
                /* Partial match */
                if (bestresult != NULL) {
                    if (bestresult->count <= result.diff->count) {
                        ValueArray_Release(result.diff);
                        continue; /* not better than the previous partial
                                     match */
                    }
                    ValueArray_Release(bestresult);
                }
                /* Record the best partial match we found so far */
                bestresult = result.diff;
                bestbuf = codebuf;
            }
        }
    }
    if (bestresult == NULL) {
        return NULL;
    }
    else {
        result.matching = bestbuf;
        result.diff = bestresult;
        return &result;
    }
}

void
psyco_stabilize(Match *lastmatch)
{
    ValueArray_Release(lastmatch->diff);
}

/***************************************************************/
/***                         Unification                       ***/
/***************************************************************/

/* psyco_unify() is implemented in idispatcher.c */

CodeBufferObject *
psyco_unify_code(CompilerState *state, Match *lastmatch)
{
    /* simplified interface to psyco_unify() without using a previously
       existing code buffer. */

    CodeBufferObject *target;
    MachineCode localbuf[GUARANTEED_MINIMUM];
    /* relies on the fact that psyco_unify() has no room at all in localbuf.
       Anything but the final JMP will trigger the creation of a new code
       buffer. */
    state->code = localbuf;
    INIT_CODE_EMISSION(state->code);
    state->codelimit = NULL;
    psyco_unify(state, lastmatch, &target);
    return target;
}

#define KEEP_MARK ((Value *)1)

static int
mark_to_keep(ValueArray *array, bool virtual_parent)
{
    int i, total = 0;
    for (i = array->count; i--;) {
        Value *value = array->items[i];
        if (value != NULL) {
            if (is_runtime(value->source) && value->tmp == NULL) {
                if (!virtual_parent) {
                    continue;
                }
                /* mark this item to be kept */
                value->tmp = KEEP_MARK;
                total++;
            }
            if (value->array != NullArray) {
                total +=
                    mark_to_keep(value->array, is_virtualtime(value->source));
            }
        }
    }
    return total;
}

static void
remove_non_marked(ValueArray *array, CompilerState *state)
{
    int i;
    for (i = array->count; i--;) {
        Value *value = array->items[i];
        if (value != NULL) {
            if (is_runtime(value->source) && value->tmp == NULL) {
                /* remove this item */
                array->items[i] = NULL;
                Value_Decref(value, state);
            }
            else if (value->array != NullArray) {
                if (is_compiletime(value->source)) {
                    /* remove all sub-items */
                    ValueArray *array = value->array;
#if ALL_CHECKS
                    /* we just verify that there are only compile-time
                       subitems. */
                    int j;
                    for (j = 0; j < array->count; j++) {
                        extra_assert(array->items[j] == NULL ||
                                     is_compiletime(array->items[j]->source));
                    }
#endif
                    value->array = NullArray;
                    ValueArray_Delete(array, state);
                }
                else {
                    remove_non_marked(value->array, state);
                }
            }
        }
    }
}

int
psyco_simplify_array(ValueArray *array, CompilerState *state)
{
    /* We remove a run-time Value if it is not directly in 'array' and
       if it is not in the sub-ValueArray of any virtual-time source. */

    /* First mark with a non-NULL value all run-time sources that must
       be kept. */
    int total;
    assert_cleared_tmp_marks(array);
    total = mark_to_keep(array, true);

    /* Remove all non-marked run-time sources */
    remove_non_marked(array, state);

    /* Done */
    return total;
}

static void
remove_non_compiletime(Value *v, CompilerState *state)
{
    ValueArray *array = v->array;
    int j, length = array->count, newlength = 0;
    for (j = 0; j < length; j++) {
        Value *value = array->items[j];
        if (value != NULL) {
            if (!is_compiletime(value->source)) {
                array->items[j] = NULL;
                Value_Decref(value, state);
            }
            else {
                newlength = j + 1;
            }
        }
    }
    Value_ShrinkArray(state, v, newlength);
}

/*****************************************************************/
/***                Promotion and un-promotion                 ***/
/*****************************************************************/

/*****************************************************************/
/***   Promotion of a run-time variable into a fixed           ***/
/***   compile-time one                                        ***/
/*****************************************************************/

/* Implementation tactics */

/*
 There used to be 2 different promotion algorythems implemented here
 but I removed [0] in order to make the code simpler - see VC history
 if you want to reimplment it. [2] was not implemented but looks
 interesting. Original notes:

   0 -- use a plain Python dictionary whose keys
        are the value to promote and values the code objects.
   1 -- put code buffers in a chained list,
        with the most used items moving forward in the list.
   2 -- order the code buffers as a binary search tree,
        with the most used nodes moving up in the tree (not implemented)
*/

typedef struct PromotedValue_s {
    struct PromotedValue_s *next;
    long key;
} PromotedValue;

typedef struct { /* produced at compile time and read by the dispatcher */
    INTERNAL_PROMOTION_FIELDS

    CompilerState *state; /* state before promotion */
    Value *fix;           /* variable to promote */

    PromotedValue *local_chained_list;
} RuntimePromotion;

/* this macro might be redefined below */
#define QUICK_LOOKUP_PROMOTION_VALUE(fs, value, result)                       \
    result = lookup_old_promotion_values(fs, value)

#if PROMOTION_FAST_COMMON_CASE
static
#else
static inline
#endif
    MachineCode *
    lookup_old_promotion_values(RuntimePromotion *fs, long value)
{
    PromotedValue *prevbuf;
    if (fs->local_chained_list == NULL) {
        return NULL; /* not found (list is empty) */
    }

#if PROMOTION_FAST_COMMON_CASE
    /* 'fs->local_chained_list' points to the current head
       of the list, which we know is not what we are looking
       for because otherwise the CMP/JE instructions
       would have found it and we would not be here */
    /* XXX However, I've actually seen this failing once.  I couldn't make
       sense of the failure except by assuming that the CPU instruction
       cache was somehow out of date.  To cope for that case, see
       the XXX below... */
    /*extra_assert(fs->local_chained_list->key != value);*/
#else
    if (fs->local_chained_list->key == value) {
        return (MachineCode *)(fs->local_chained_list +
                               1); /* it is the head of the list */
    }
#endif

    prevbuf = fs->local_chained_list;
    while (1) {
        PromotedValue *buf = prevbuf->next;
        if (buf == NULL) {
            break; /* not found (list exhausted) */
        }
        if (buf->key == value) {
            /* found inside the list, put it at the head */
            prevbuf->next = buf->next;
            buf->next = fs->local_chained_list;
            fs->local_chained_list = buf;
            return (MachineCode *)(buf + 1);
        }
        prevbuf = buf;
    }
#if PROMOTION_FAST_COMMON_CASE
    /* XXX the following condition is normally impossible,
       but see the XXX above. */
    if (fs->local_chained_list->key == value) {
        return (MachineCode *)(fs->local_chained_list + 1);
    }
#endif
    return NULL;
}

#if PROMOTION_FAST_COMMON_CASE
static int quick_lookup_counter = 0;
#undef QUICK_LOOKUP_PROMOTION_VALUE
#define QUICK_LOOKUP_PROMOTION_VALUE(fs, value, res)                          \
    do {                                                                      \
        PromotedValue *buf = (fs)->local_chained_list;                        \
        if (buf == NULL) {                                                    \
            res = NULL; /* not found (list is empty) */                       \
        }                                                                     \
        else if ((quick_lookup_counter -= 13) >= 0) {                         \
            for (buf = buf->next; buf != NULL; buf = buf->next) {             \
                if (buf->key == (value))                                      \
                    return (MachineCode *)(buf + 1);                          \
            }                                                                 \
            /* XXX workaround, see notes above about CPU cache */             \
            if ((fs)->local_chained_list->key == (value))                     \
                return (MachineCode *)((fs)->local_chained_list + 1);         \
            res = NULL; /* not found */                                       \
        }                                                                     \
        else {                                                                \
            /* approximately once every 23 times, go through */               \
            /* the slower path that will move the item to    */               \
            /* the head of the search list if it is found.   */               \
            quick_lookup_counter += 307;                                      \
            res = lookup_old_promotion_values(fs, value);                     \
        }                                                                     \
    } while (0)
#endif

static inline int
lookup_count_previous_values(RuntimePromotion *fs, PromotedValue **megabuf)
{
    int result = 0;
    PromotedValue *buf = fs->local_chained_list;
    while (buf) {
        if (buf->key == -1) { /* use (PyObject*)(-1) as a marker */
            *megabuf = buf;
        }
        result++;
        buf = buf->next;
    }
    return result;
}

static MachineCode *
do_promotion_internal(RuntimePromotion *fs, long key, KnownSource *sk)
{
    CodeBufferObject *codebuf;
    MachineCode *result;
    Value *v;
    CompilerState *new_state;
    CompilerState *state = fs->state;
    MergePoint *mp;
    bool had_reference;

    /* get a copy of the compiler state */
    new_state = CompilerState_Duplicate(state);
    if (new_state == NULL) {
        OUT_OF_MEMORY();
    }
    /* store the copy back into 'fs' and use the old 'state' to compile.
       We do so because in 'new_state' all 'tmp' fields are now NULL,
       but no longer in 'state'. */
    fs->state = new_state;
    v = fs->fix;      /* get the variable we will promote to compile-time... */
    fs->fix = v->tmp; /*     ...and update 'fs' with its copy in 'new_state' */

    /* fix the value of 'v' */
    CHKTIME(v->source, RunTime); /* from run-time to compile-time */
    had_reference = (v->source & RunTime_NoRef) == 0;
#if REG_TOTAL > 0
    if (!RSOURCE_REG_IS_NONE(v->source)) {
        /* remove this value from 'state->regarray' */
        REG_NUMBER(state, RSOURCE_REG(v->source)) = NULL;
        SET_RUNTIME_REG_TO_NONE(v);
    }
#endif
    v->source = CompileTime_NewSk(sk);
    /* compile from this new state, in which 'v' has been promoted to
       compile-time. */
    mp = psyco_exact_merge_point(state->frame.merge_points,
                                 state->frame.next_instr);

    codebuf = psyco_new_code_buffer(NULL, NULL, &state->codelimit);
    {
        MachineCode *codeend;
        PromotedValue *buf = (PromotedValue *)codebuf->codestart;
        MachineCode *code = (MachineCode *)(buf + 1);
        ALIGN_NO_FILL();
        result = code;
        buf = ((PromotedValue *)code) - 1;

        buf->next = fs->local_chained_list;
        buf->key = key;
        fs->local_chained_list = buf;

        state->code = insn_code_label(result);
        if (had_reference) {
            /* the reference the run-time value held, which isn't the
               last: the promotion holds its own, except of a class, which
               what it was read from still holds */
            psyco_decref_c(state, (PyObject *)key);
        }
        codeend = psyco_compile(state, mp, false);
        psyco_shrink_code_buffer(codebuf, codeend);
        /* XXX don't know what to do with reference to 'codebuf' */
    }

    return result;
}

static MachineCode *
detected_megamorphic_pyobj_site(RuntimePromotion *fs)
{
    CodeBufferObject *codebuf;
    MachineCode *result;
    Value *v;
    CompilerState *new_state;
    CompilerState *state = fs->state;
    MergePoint *mp;

    /* get a copy of the compiler state */
    new_state = CompilerState_Duplicate(state);
    if (new_state == NULL) {
        OUT_OF_MEMORY();
    }
    /* store the copy back into 'fs' and use the old 'state' to compile.
       We do so because in 'new_state' all 'tmp' fields are now NULL,
       but no longer in 'state'. */
    fs->state = new_state;
    v = fs->fix;      /* get the variable we will mark as megamorphic... */
    fs->fix = v->tmp; /*     ...and update 'fs' with its copy in 'new_state' */

    /* mark 'v' as megamorphic */
    CHKTIME(v->source, RunTime);
    v->source |= RunTime_Megamorphic;
    /* compile from this new state, in which 'v' has been flagged */
    mp = psyco_exact_merge_point(state->frame.merge_points,
                                 state->frame.next_instr);

    codebuf = psyco_new_code_buffer(NULL, NULL, &state->codelimit);
    {
        MachineCode *codeend;
        PromotedValue *buf = (PromotedValue *)codebuf->codestart;
        MachineCode *code = (MachineCode *)(buf + 1);
        ALIGN_NO_FILL();
        result = code;
        buf = ((PromotedValue *)code) - 1;

        buf->next = fs->local_chained_list;
        buf->key = -1; /* use (PyObject*)(-1) as a marker */
        fs->local_chained_list = buf;

        state->code = insn_code_label(result);
        /* the value stays run-time, so it holds a reference from here:
           what it was read from could let it go while it is used */
        need_reference(state, v);
        codeend = psyco_compile(state, mp, false);
        psyco_shrink_code_buffer(codebuf, codeend);
        /* XXX don't know what to do with reference to 'codebuf' */
    }

    return result;
}

/* NOTE: the following two functions must be as fast as possible, because
   they are called from the run-time code even during normal (non-compiling)
   execution. */
static MachineCode *
do_promotion_long(RuntimePromotion *fs, long value)
{
    /* need a PyObject* key for the local cache dictionary */
    MachineCode *result;
    long key1 = value;

    /* have we already seen this value? */
    QUICK_LOOKUP_PROMOTION_VALUE(fs, key1, result);
    if (result == NULL) {
        /* no -> we must build new code */
        result = do_promotion_internal(fs, key1, sk_new(value, SkFlagFixed));
    }
    /* done -> jump to the codebuf */
    return fix_fast_common_case(fs, value, result);
}

/* A class written in Python that a promotion site compiled code for. The
   code holds no reference to it, so that it is freed as usual; when it is,
   the site forgets it (class_freed). */
typedef struct {
    RuntimePromotion *site;
    KnownSource *sk;   /* the class, as the code compiled for it knows it */
    PyObject *weakref; /* to the class, calling class_freed */
} PromotedClass;

/* takes the freed class's case out of its site, so that a new object at
   its address is compiled for afresh */
static void
forget_promoted_value(RuntimePromotion *fs, long key)
{
    PromotedValue **p = &fs->local_chained_list;
    while (*p != NULL && (*p)->key != key) {
        p = &(*p)->next;
    }
    if (*p == NULL) {
        return;
    }
    PromotedValue *forgotten = *p;
    *p = forgotten->next;
    /* the site's first compare may be for this key: make it compare with
       the next value, or with NULL, which never matches */
    if (fs->local_chained_list != NULL) {
        fix_fast_common_case(fs, fs->local_chained_list->key,
                             (MachineCode *)(fs->local_chained_list + 1));
    }
    else {
        fix_fast_common_case(fs, 0, (MachineCode *)(forgotten + 1));
    }
}

static PyObject *
class_freed(PyObject *capsule, PyObject *weakref)
{
    PromotedClass *c = PyCapsule_GetPointer(capsule, NULL);
    forget_promoted_value(c->site, c->sk->value);
    c->sk->refcount1_flags |= SkFlagFreed;
    sk_decref(c->sk);
    Py_DECREF(c->weakref);
    PyMem_Free(c);
    Py_RETURN_NONE;
}

static PyMethodDef class_freed_def = {"class_freed", class_freed, METH_O};

/* calls class_freed when 'tp' is freed; false if it can't */
static bool
forget_when_freed(RuntimePromotion *fs, PyObject *tp, KnownSource *sk)
{
    PromotedClass *c = PyMem_Malloc(sizeof(PromotedClass));
    if (c == NULL) {
        return false;
    }
    PyObject *capsule = PyCapsule_New(c, NULL, NULL);
    PyObject *callback =
        capsule == NULL ? NULL : PyCFunction_New(&class_freed_def, capsule);
    Py_XDECREF(capsule);
    c->weakref = callback == NULL ? NULL : PyWeakref_NewRef(tp, callback);
    Py_XDECREF(callback);
    if (c->weakref == NULL) {
        PyErr_Clear();
        PyMem_Free(c);
        return false;
    }
    c->site = fs;
    c->sk = sk;
    sk_incref(sk);
    return true;
}

/* the value to compile for a new object at a promotion site: a class
   written in Python isn't held, so that it can be freed; anything else is,
   so that its address stays its own */
static MachineCode *
promote_object(RuntimePromotion *fs, PyObject *key)
{
    MachineCode *result;
    if (PyType_Check(key) &&
        PyType_HasFeature((PyTypeObject *)key, Py_TPFLAGS_HEAPTYPE)) {
        KnownSource *sk = sk_new((long)key, SkFlagFixed);
        sk_incref(sk); /* until forget_when_freed takes it */
        result = do_promotion_internal(fs, (long)key, sk);
        if (!forget_when_freed(fs, key, sk)) {
            Py_INCREF(key); /* held for good, as anything else */
        }
        sk_decref(sk);
        return result;
    }
    Py_INCREF(key);
    return do_promotion_internal(fs, (long)key,
                                 sk_new((long)key, SkFlagFixed | SkFlagPyObj));
}

static MachineCode *
do_promotion_pyobj(RuntimePromotion *fs, PyObject *key)
{
    MachineCode *result;
    long key1 = (long)key;

    /* have we already seen this value? */
    QUICK_LOOKUP_PROMOTION_VALUE(fs, key1, result);
    if (result == NULL) {
        /* no -> we must build new code */
        result = promote_object(fs, key);
    }
    /* done -> jump to the codebuf */
    return fix_fast_common_case(fs, (long)key, result);
}

static MachineCode *
do_promotion_pyobj_mega(RuntimePromotion *fs, PyObject *key)
{
    MachineCode *result;
    long key1 = (long)key;

    /* have we already seen this value? */
    QUICK_LOOKUP_PROMOTION_VALUE(fs, key1, result);
    if (result == NULL) {
        /* no -> did we already promote many objects here? */
        PromotedValue *megabuf = NULL;
        if (lookup_count_previous_values(fs, &megabuf) >= MEGAMORPHIC_MAX) {
            /* yes -> stop specializing */
            if (megabuf == NULL) {
                return detected_megamorphic_pyobj_site(fs);
            }
            else {
                return (MachineCode *)(megabuf +
                                       1); /* mega version already compiled */
            }
        }
        /* no -> we must build new code */
        result = promote_object(fs, key);
    }
    /* done -> jump to the codebuf */
    return fix_fast_common_case(fs, (long)key, result);
}

MachineCode *
psyco_finish_promotion(CompilerState *state, Value *fix, int pflags)
{
    RuntimePromotion *fs;
    void *do_promotion;

    /* we remove the non-compile-time array values from 'fix' */
    if (fix->array != NullArray) {
        remove_non_compiletime(fix, state);
    }
    /* write the code that calls the proxy 'do_promotion' */
    switch (pflags) {
    case 0:
        do_promotion = &do_promotion_long;
        break;
    case PFlagPyObj:
        do_promotion = &do_promotion_pyobj;
        break;
    /*case PFlagMegamorphic: ... */
    case PFlagPyObj | PFlagMegamorphic:
        do_promotion = &do_promotion_pyobj_mega;
        break;
    default:
        psyco_fatal_msg("bad pflags");
        return NULL;
    }
    fs = (RuntimePromotion *)ipromotion_finish(state, fix, do_promotion,
                                               sizeof(RuntimePromotion));

    /* fill in the constant structure that 'do_promotion' will get as
       parameter */
    clear_tmp_marks(&state->values);
    psyco_assert_coherent(state);
    fs->state = state; /* don't release 'state' */
    fs->fix = fix;
    fs->local_chained_list = NULL;
    return state->code;
}

/*****************************************************************/
/***   Un-Promotion from non-fixed compile-time into run-time  ***/

static void
array_remove_value(ValueArray *array, Value *value)
{
    int i = array->count;
    while (i--) {
        Value *a = array->items[i];
        if (a != NULL) {
            if (a == value) {
                extra_assert(a->refcount > 1);
                Value_Decref(a, NULL); /* other references expected */
                array->items[i] = NULL;
            }
            else if (a->array != NullArray) {
                array_remove_value(a->array, value);
            }
        }
    }
}

static void
array_remove_inside_ct(ValueArray *array, Value *value)
{
    int i = array->count;
    while (i--) {
        Value *a = array->items[i];
        if (a != NULL && a->array != NullArray) {
            if (is_compiletime(a->source)) {
                array_remove_value(a->array, value);
            }
            else {
                array_remove_inside_ct(a->array, value);
            }
        }
    }
}

void
psyco_unfix(CompilerState *state, Value *value)
{
    /* Convert 'value' from compile-time to run-time variable. */
    Value *new_value;
    CHKTIME(value->source, CompileTime);

    /* forget all sub-items of the compile-time 'value',
       which should all be compile-time */
    if (value->array != NullArray) {
        ValueArray_Delete(value->array, state);
        value->array = NullArray;
    }

    /* A particular case that *does* occur:
       'value' was always selected as a compile-time Value not within
       another compile-time Value's subarray; but it could
       actually appear more than once in state->values, and another
       occurrence could be inside another compile-time Value.
       As compile-time Values are not allowed to contain anything
       but compile-time Values, unfixing 'value' would break it.
       In this situation we remove the faulty occurrences. */
    if (value->refcount > 1) {
        array_remove_inside_ct(&state->values, value);
    }
    assert_array_contains_nonct(&state->values, value);

    new_value = make_runtime_copy(state, value);
    /* make_runtime_copy() never fails for compile-time sources */
    extra_assert(new_value != NULL);

    /* release 'value->source' and move 'new_value->source' into it */
    sk_decref(CompileTime_Get(value->source));
    Value_Move(state, value, new_value);
}
