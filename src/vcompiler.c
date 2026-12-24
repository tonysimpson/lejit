#include "vcompiler.h"
#include "Python/pycompiler.h"
#include "codemanager.h"
#include "dispatcher.h"
#include "mergepoints.h"
#include "pycodegen.h"
#include "v_mem_mov.h"
#include <idispatcher.h>

const long psyco_zero = 0;
VirtualSource psyco_vsource_not_important;

/*****************************************************************/

BLOCKALLOC_IMPLEMENTATION(value, Value, 8192)
BLOCKALLOC_IMPLEMENTATION(sk, KnownSource, 4096)

/*****************************************************************/

ValueArray *
ValueArray_Grow(ValueArray *array, int ncount)
{
    int i = array->count;
    extra_assert(ncount > i);
    if (i == 0) {
        array = PyMem_MALLOC(offsetof(ValueArray, items) +
                             ncount * sizeof(Value *));
    }
    else {
        array = PyMem_REALLOC(
            array, offsetof(ValueArray, items) + ncount * sizeof(Value *));
    }
    if (array == NULL) {
        OUT_OF_MEMORY();
    }
    array->count = ncount;
    while (i < ncount) {
        array->items[i++] = NULL;
    }
    return array;
}

void
Value_ShrinkArray(CompilerState *state, Value *value, int ncount)
{
    ValueArray *array = value->array;
    int i = array->count;
    if (i <= ncount) {
        return;
    }

    while (i > ncount) {
        Value *v1 = array->items[--i];
        if (v1 != NULL) {
            array->items[i] = NULL;
            Value_Decref(v1, state);
        }
    }
    if (ncount == 0) {
        array = NullArray;
    }
    else {
        array = PyMem_REALLOC(
            array, offsetof(ValueArray, items) + ncount * sizeof(Value *));
        if (array == NULL) {
            OUT_OF_MEMORY();
        }
        array->count = ncount;
    }
    value->array = array;
}

/*****************************************************************/

void
sk_release(KnownSource *sk)
{
#if 0
  XXX --- XXX --- XXX --- XXX --- XXX --- XXX --- XXX --- XXX --- XXX
    The Python objects who get once in a KnownSource are never
    freed. This is so because we might have references to them left
    in the code buffers. This is tricky because the references can
    be indirect (to a sub-objects, to a field in the object structure,
                 etc...)
    So not freeing them at all is the easy way out. It is expected
    that not too many objects will get lost this way. This must be
    carefully worked out when implementing releasing of code
    buffers. It will probably require careful checks for all
    instructions that might emit an immediate value in the code,
    and for where this immediate value (indirectly or not) comes from.
  XXX --- XXX --- XXX --- XXX --- XXX --- XXX --- XXX --- XXX --- XXX
  if ((sk->refcount1_flags & SkFlagPyObj) != 0) {
    Py_XDECREF((PyObject*)(sk->value));
  }
#endif
    sk_delete(sk);
}

Value *
Value_Copy(Value *value)
{
    Value *result = Value_NewSkRef(value->source);
    result->array = value->array;
    if (result->array->count > 0) {
        result->array = ValueArray_New(result->array->count);
        ValueArray_Duplicate(result->array, value->array);
    }
    return result;
}

void
Value_Release(Value *value, CompilerState *state)
{
    switch (gettime(value->source)) {
    case RunTime:
        if (state != NULL) {
            if (has_rtref(value->source)) {
                /* write Py_DECREF() when releasing the last reference to
                   a run-time Value holding a reference to a Python object */
                psyco_decref_rt(state, value);
            }
            RUNTIME_VALUE_RELEASE(value->source);
        }
        break;

    case CompileTime:
        sk_decref(CompileTime_Get(value->source));
        break;

#if HAVE_CCREG
    case VirtualTime:
        if (state != NULL) {
            int i;
            for (i = 0; i < HAVE_CCREG; i++) {
                if (value == state->ccregs[i]) {
                    state->ccregs[i] = NULL;
                }
            }
        }
        break;
#endif
    }

    /* must be after the switch because psyco_decref_rt() did use the
       array to extract any available type information to speed up
       Py_DECREF(). */
    if (value->array != NullArray) {
        ValueArray_Delete(value->array, state);
    }

#if HAVE_CCREG && ALL_CHECKS
    /* only virtual-time Values are allowed in state->ccreg */
    if (state != NULL) {
        int i;
        for (i = 0; i < HAVE_CCREG; i++) {
            extra_assert(value != state->ccregs[i]);
        }
    }
#endif
    psyco_llfree_value(value);
}

void
Value_Move(CompilerState *state, Value *vtarget, Value *vsource)
{
    Source src = vsource->source;

#if ALL_CHECKS
    extra_assert(!is_virtualtime(src));
    if (is_compiletime(src)) {
        /* a compile-time value may only hold compile-time subitems */
        int j;
        for (j = 0; j < vtarget->array->count; j++) {
            extra_assert(vtarget->array->items[j] == NULL ||
                         is_compiletime(vtarget->array->items[j]->source));
        }
    }
#endif

    extra_assert(vsource->array == NullArray);
    vtarget->source = src;
    if (is_runtime(src)) {
        RUNTIME_VALUE_MOVE(src, vtarget);
    }
    extra_assert(vsource->refcount == 1);
    psyco_llfree_value(vsource);
    clear_tmp_marks(vtarget->array);
    psyco_simplify_array(vtarget->array, state);
}

bool
Value_WouldBeRecursive(Value *value, Value *newitem)
{
    ValueArray *array;
    int i;
    if (newitem == value) {
        return true;
    }
    array = newitem->array;
    i = array->count;
    while (i--) {
        if (array->items[i] != NULL) {
            if (Value_WouldBeRecursive(value, array->items[i])) {
                return true;
            }
        }
    }
    return false;
}

void
clear_tmp_marks(ValueArray *array)
{
    /* clear all 'tmp' fields in the array, recursively */
    int i = array->count;
    while (i--) {
        if (array->items[i] != NULL) {
            array->items[i]->tmp = NULL;
            if (array->items[i]->array != NullArray) {
                clear_tmp_marks(array->items[i]->array);
            }
        }
    }
}

#if ALL_CHECKS
void
assert_cleared_tmp_marks(ValueArray *array)
{
    /* assert that all 'tmp' fields are NULL */
    int i = array->count;
    while (i--) {
        if (array->items[i] != NULL) {
            extra_assert(array->items[i]->tmp == NULL);
            if (array->items[i]->array != NullArray) {
                assert_cleared_tmp_marks(array->items[i]->array);
            }
        }
    }
}

static bool
ValueArray_Contains(ValueArray *array, Value *value)
{
    bool result = false;
    int i = array->count;
    while (i--) {
        if (array->items[i] != NULL) {
            if (array->items[i] == value) {
                result = true;
            }
            if (array->items[i]->array != NullArray) {
                if (is_compiletime(array->items[i]->source)) {
                    extra_assert(
                        !ValueArray_Contains(array->items[i]->array, value));
                }
                else if (ValueArray_Contains(array->items[i]->array, value)) {
                    result = true;
                }
            }
        }
    }
    return result;
}

void
assert_array_contains_nonct(ValueArray *array, Value *value)
{
    /* check that 'value' appears at least once in 'array', and
       never appears as subitem of a compile-time Value */
    extra_assert(ValueArray_Contains(array, value));
}

static void
coherent_array(ValueArray *source, CompilerState *state, int found[],
               bool allow_any)
{
    int i = source->count;
    while (i--) {
        if (source->items[i] != NULL) {
            Source src = source->items[i]->source;
            extra_assert(allow_any || is_compiletime(src));
            switch (gettime(src)) {
            case RunTime:
                /* test that we don't have an unreasonably high value
                   although it might still be correct in limit cases */
                extra_assert(getstack(src) < RunTime_StackMax / 2);
                RUNTIME_VALUE_CHECK(state, source->items[i], found);
                break;
            case CompileTime:
            case VirtualTime:
                break;
            default:
                psyco_fatal_msg("gettime() corrupted");
            }
#if HAVE_CCREG
            if (psyco_vsource_cc(src) != CC_ALWAYS_FALSE) {
                int index = INDEX_CC(psyco_vsource_cc(src));
                extra_assert(state->ccregs[index] == source->items[i]);
                found[REG_TOTAL + index] = 1;
            }
#endif
            if (source->items[i]->array != NullArray) {
                coherent_array(source->items[i]->array, state, found,
                               !is_compiletime(src));
            }
        }
    }
}

static void
hack_refcounts(ValueArray *source, int delta, int mvalue)
{
    int i = source->count;
    while (i--) {
        if (source->items[i] != NULL) {
            long rc = source->items[i]->refcount;
            rc = ((rc + delta) & 0xFFFF) + (rc & 0x10000);
            source->items[i]->refcount = rc;
            if ((rc & 0x10000) == mvalue) {
                source->items[i]->refcount ^= 0x10000;
                if (source->items[i]->array != NullArray) {
                    hack_refcounts(source->items[i]->array, delta, mvalue);
                }
            }
        }
    }
}

static Value *
nonnull_refcount(ValueArray *source)
{
    int i = source->count;
    while (i--) {
        if (source->items[i] != NULL) {
            if (source->items[i]->refcount != 0x10000) {
                fprintf(stderr, "nonnull_refcount: item %d\n", i);
                return source->items[i];
            }
            if (source->items[i]->array != NullArray) {
                Value *result = nonnull_refcount(source->items[i]->array);
                if (result != NULL) {
                    fprintf(stderr, "nonnull_refcount: in array item %d\n", i);
                    return result;
                }
            }
        }
    }
    return NULL;
}

void
psyco_assert_coherent1(CompilerState *state, bool full)
{
    ValueArray *debug_extra_refs = ValueArray_New(2);
    int found[REG_TOTAL + HAVE_CCREG];
    int i;
    Value *err;
    for (i = 0; i < REG_TOTAL + HAVE_CCREG; i++) {
        found[i] = 0;
    }
    debug_extra_refs->items[0] =
        state->frame.exc; /* normally private to pycompiler.c,*/
    debug_extra_refs->items[1] =
        state->frame.val; /* but this is for debugging only */
    coherent_array(&state->values, state, found, true);
    coherent_array(debug_extra_refs, state, found, true);
    if (full) {
        RUNTIME_VALUE_CHECKED(state, found);
#if HAVE_CCREG
        for (i = 0; i < HAVE_CCREG; i++) {
            if (!found[REG_TOTAL + i]) {
                extra_assert(state->ccregs[i] == NULL);
            }
        }
#endif
        hack_refcounts(&state->values, -1, 0);
        hack_refcounts(debug_extra_refs, -1, 0);
        err = nonnull_refcount(&state->values);
        hack_refcounts(debug_extra_refs, +1, 0x10000);
        hack_refcounts(&state->values, +1, 0x10000);
        extra_assert(!err); /* see nonnull_refcounts() */
    }
    ValueArray_Release(debug_extra_refs);
}
#endif /* ALL_CHECKS */

void
ValueArray_Duplicate(ValueArray *target, ValueArray *source)
{
    /* make a depth copy of an array.
       Same requirements as psyco_duplicate().
       Do not use for arrays of length 0. */
    int i;
    for (i = 0; i < source->count; i++) {
        Value *source_value = source->items[i];
        if (source_value == NULL) {
            target->items[i] = NULL;
        }
        else if (source_value->tmp != NULL) {
            target->items[i] = source_value->tmp;
            target->items[i]->refcount++;
        }
        else {
            Value *target_value = Value_Copy(source_value);
            target_value->tmp = NULL;
            target->items[i] = source_value->tmp = target_value;
        }
    }
    target->count = source->count;

    /*return true;

   fail:
    while (i--)
      if (items[i] != NULL)
        {
          items[i]->tmp = NULL;
          target->items[i]->decref(NULL);
        }
        return false;*/
}

CompilerState *
psyco_duplicate(CompilerState *state)
{
    /* Requires that all 'tmp' marks in 'state' are cleared.
       In the new copy all 'tmp' marks will be cleared. */

    CompilerState *result = CompilerState_New(state->values.count);
    psyco_assert_coherent(state);
    assert_cleared_tmp_marks(&state->values);
    ValueArray_Duplicate(&result->values, &state->values);

    /* set the register pointers of 'result' to the new Value's */
    DUPLICATE_PROCESSOR(result, state);

    /* the rest of the data is copied with no change */
    result->respawn_cnt = state->respawn_cnt;
    result->respawn_proxy = state->respawn_proxy;
    result->code = state->code;
    result->codelimit = state->codelimit;
    CompilerFrame_Duplicate(&result->frame, &state->frame);

    assert_cleared_tmp_marks(&result->values);
    psyco_assert_coherent(result);
    return result;
}

void
CompilerState_Delete(CompilerState *state)
{
    CompilerFrame_Release(&state->frame);
    ValueArray_Deallocate(&state->values, NULL);
    PyMem_FREE(state);
}

bool
psyco_limit_nested_weight(CompilerState *state, ValueArray *array,
                          int nw_index, signed char nw_end)
{
    signed char nw;
    int i;
    for (i = array->count; i--;) {
        Value *value = array->items[i];
        if (value != NULL) {
            nw = nw_end;
            if (is_virtualtime(value->source)) {
                VirtualSource *sv = VirtualTime_Get(value->source);
                nw -= sv->nested_weight[nw_index];
                if (nw <= 0) {
                    /* maximum reached, force out of virtual-time */
                    if (!sv->compute_fn(state, value)) {
                        return false;
                    }
                    /* value->array may be modified by compute_fn() */
                    continue;
                }
            }
            if (value->array != NullArray) {
                if (!psyco_limit_nested_weight(state, value->array, nw_index,
                                               nw)) {
                    return false;
                }
            }
        }
    }
    return true;
}

long
direct_read_value(Value *value, char *data)
{
    int sindex;
    if (value == NULL) {
        PyErr_SetString(PyExc_SystemError, "undefined value");
        return -1;
    }
    switch (gettime(value->source)) {
    case RunTime:
        sindex = getstack(value->source);
        return *(long *)(data + sindex);

    case CompileTime:
        return CompileTime_Get(value->source)->value;

    default:
        Py_FatalError("Psyco: virtual-time direct_read_value");
        return 0;
    }
}

PyObject *
direct_xobj_value(Value *value, char *data)
{
    int sindex;
    PyObject *o = NULL;
    if (value != NULL) {
        switch (gettime(value->source)) {
        case RunTime:
            sindex = getstack(value->source);
            o = *(PyObject **)(data + sindex);
            break;

        case CompileTime:
            o = (PyObject *)CompileTime_Get(value->source)->value;
            break;

        case VirtualTime:
            if (VirtualTime_Get(value->source)->direct_compute_fn == NULL) {
                Py_FatalError("Psyco: value not directly computable");
            }
            return VirtualTime_Get(value->source)
                ->direct_compute_fn(value, data);
        }
        Py_XINCREF(o);
    }
    return o;
}

/*****************************************************************/

static inline Value *
field_read(CompilerState *state, Value *object, long offset, Value *vindex,
           Field field, bool newref)
{
    Value *result =
        v_mem_mov(state, NULL, object, vindex, offset, FIELD_SIZE2(field),
                  ((long)field & FIELD_UNSIGNED) == 0);
    if ((long)field & FIELD_NONNEG) {
        assert_nonneg(result);
    }
    if (newref && FIELD_HAS_REF(field)) {
        /* the container 'object' could be freed while the
           field 'result' is still in use */
        need_reference(state, result);
    }
    return result;
}

Value *
psyco_internal_getfld(CompilerState *state, int findex, Field field,
                      Value *object, long offset)
{
    bool newref = !((long)field & FIELD_INTL_NOREF);
    Value *field_value;
    if (is_virtualtime(object->source)) {
        field_value = Value_GetItem(object, findex);
        if (field_value != NULL) {
            goto done;
        }
        if (!Value_Compute(object, state)) {
            return NULL;
        }
    }
    if ((long)field & FIELD_MUTABLE) {
        extra_assert(newref);
        return field_read(state, object, offset, NULL, field, newref);
    }
    field_value = Value_GetItem(object, findex);
    if (field_value != NULL) {
        goto done;
    }

    if (is_runtime(object->source)) {
        field_value = field_read(state, object, offset, NULL, field, newref);
    }
    else {
        long result;
        long sk_flag = 0;
        char *ptr = (char *)(CompileTime_Get(object->source)->value);
        ptr += offset;
        switch (FIELD_SIZE2(field)) {
        case 0:
            if ((long)field & FIELD_UNSIGNED) {
                result = *((unsigned char *)ptr);
            }
            else {
                result = *((signed char *)ptr);
            }
            break;
        case 1:
            if ((long)field & FIELD_UNSIGNED) {
                result = *((unsigned short *)ptr);
            }
            else {
                result = *((signed short *)ptr);
            }
            break;
        case 2:
            if ((long)field & FIELD_UNSIGNED) {
                result = *((uint32_t *)ptr);
            }
            else {
                result = *((int32_t *)ptr);
            }
            break;
        default:
            result = *((long *)ptr);
            if ((long)field & FIELD_PYOBJ_REF) {
                extra_assert(result);
                extra_assert(newref);
                Py_INCREF((PyObject *)result);
                sk_flag = SkFlagPyObj;
            }
            break;
        }
        field_value = Value_New(CompileTime_NewSk(sk_new(result, sk_flag)));
    }

    if (((long)field & FIELD_ARRAY) && newref) {
        return field_value;
    }
    CHECK_FIELD_INDEX(findex);
    Value_SetItem(state, object, findex, field_value);

done:
    if (newref) {
        Value_Incref(field_value);
    }
    return field_value;
}

Value *
psyco_get_field_array(CompilerState *state, Value *object, Field field,
                      Value *vindex)
{
    long offset = FIELD_C_OFFSET(field);
    if (!Value_Compute(vindex, state)) {
        return NULL;
    }

    extra_assert((long)field & FIELD_ARRAY);
    if (is_compiletime(vindex->source)) {
        return psyco_get_nth_field(state, object, field,
                                   CompileTime_Get(vindex->source)->value);
    }
    else {
        if (!Value_Compute(object, state)) {
            return NULL;
        }
        return field_read(state, object, offset, vindex, field, true);
    }
}

bool
psyco_internal_putfld(CompilerState *state, int findex, Field field,
                      Value *object, long offset, Value *value)
{
    if (is_virtualtime(object->source)) {
        Value *field_value = Value_GetItem(object, findex);
        if (field_value != NULL) {
            /* can only set field virtually if a value was
               previously found */
            Value_Incref(value);
            Value_SetItem(state, object, findex, value);
            return true;
        }
        if (!Value_Compute(object, state)) {
            return false;
        }
    }
    extra_assert((long)field & FIELD_MUTABLE);
    if (v_mem_mov(state, value, object, NULL, offset, FIELD_SIZE2(field),
                  ((long)field & FIELD_UNSIGNED) == 0) == NULL) {
        return false;
    }
    if (FIELD_HAS_REF(field)) {
        /* 'value' is a PyObject* that wants to hold a reference */
        if (Value_GetItem(object, findex) == value) {
            /* special case: writing a value that is already
               virtually there.  This is common when promoting
               objects out of virtual-time.  In this case, we try
               to transfer the reference to the new memory
               location.  If this succeeds, the original 'value'
               must be removed from 'object', because it no longer
               holds the reference and might become invalid if
               its new no-longer-virtual container object is
               deleted too early.

               This causes the 'value' to be reloaded from the
               memory location the next time it is used, but in a
               lot of cases it avoids a Py_INCREF()/Py_DECREF()
               pair, which costs more. */
            if (decref_create_new_lastref(state, value)) {
                Value_SetItem(state, object, findex, NULL);
            }
        }
        else {
            /* common case */
            decref_create_new_ref(state, value);
        }
    }
    return true;
}

bool
psyco_put_field_array(CompilerState *state, Value *object, Field field,
                      Value *vindex, Value *value)
{
    long offset = FIELD_C_OFFSET(field);
    if (!Value_Compute(vindex, state)) {
        return false;
    }

    extra_assert((long)field & FIELD_ARRAY);
    if (is_compiletime(vindex->source)) {
        return psyco_put_nth_field(state, object, field,
                                   CompileTime_Get(vindex->source)->value,
                                   value);
    }
    else {
        if (!Value_Compute(object, state)) {
            return false;
        }
        if (v_mem_mov(state, value, object, vindex, offset, FIELD_SIZE2(field),
                      ((long)field & FIELD_UNSIGNED)) == NULL) {
            return false;
        }
        if (FIELD_HAS_REF(field)) {
            /* 'value' is a PyObject* that wants to
               hold a reference */
            decref_create_new_ref(state, value);
        }
        return true;
    }
}

void
psyco_assert_field(CompilerState *state, Value *object, Field field,
                   long value)
{
    long sk_flag = 0;
    extra_assert(!((long)field & FIELD_MUTABLE));

    if (is_compiletime(object->source)) {
#if ALL_CHECKS
        /* check assertion at compile-time */
        Value *field_value = psyco_get_field(state, object, field);
        extra_assert(CompileTime_Get(field_value->source)->value == value);
        Value_Decref(field_value, state);
#endif
    }
    else {
        if (FIELD_HAS_REF(field)) {
            Py_INCREF((PyObject *)value);
            sk_flag = SkFlagPyObj;
        }
        CHECK_FIELD_INDEX(field);
        Value_SetItem(state, object, FIELD_INDEX(field),
                      Value_New(CompileTime_NewSk(sk_new(value, sk_flag))));
    }
}

/*****************************************************************/

typedef struct {
    CodeBufferObject *self;
    CompilerState *state;
    resume_func resume_fn;
    void *jump_to_fix;
} CodingPause;

static MachineCode *
do_resume_coding(CodingPause *cp)
{
    /* called when entering a coding_pause (described by 'cp') */
    MachineCode *target =
        (cp->resume_fn)(cp->state, cp + 1); /* resume compilation work */

    /* then fix the jump to point to 'target' */
    change_cond_jump_target(cp->jump_to_fix, target);

    /* cannot Py_DECREF(cp->self) because the current function is returning
       into that code now, but any time later is fine: use the trash of
       codemanager.c
     */
    psyco_trash_object((PyObject *)cp->self);
    return target;
}

/* Prepare a 'coding pause', i.e. a short amount of code (proxy) that will be
   called only if the execution actually reaches it to go on with compilation.
   'state' is the CompilerState corresponding to the proxy.
   'jmpcondition' should not be CC_ALWAYS_FALSE.
   The (possibly conditional) jump to the proxy is encoded in 'calling_code'.
   When the execution reaches the proxy, 'resume_fn' is called and the proxy
   destroys itself and replaces the original jump to it by a jump to the newly
   compiled code. */
void
psyco_coding_pause(CompilerState *state, Condition jmpcondition,
                   resume_func resume_fn, void *extra, size_t extrasize)
{
    CodingPause *cp;
    MachineCode *calling_code;
    MachineCode *calling_limit;
    MachineCode *limit;
    CodeBufferObject *codebuf = psyco_new_code_buffer(NULL, NULL, &limit);

    /* the proxy contains only a jump to do_resume_coding,
       followed by a CodingPause structure, itself followed by the
       'extra' data. */
    calling_code = state->code;
    calling_limit = state->codelimit;
    state->code = insn_code_label(codebuf->codestart);
    state->codelimit = limit;
    cp = (CodingPause *)psyco_call_code_builder(
        state, &do_resume_coding, true, SOURCE_DUMMY,
        sizeof(CodingPause) + extrasize);
    SHRINK_CODE_BUFFER(codebuf, state->code, "coding_pause");
    /* fill in the CodingPause structure and the following 'extra' data */
    psyco_resolved_cc(state, jmpcondition); /* jmpcondition is true if we
                                            follow the branch */
    cp->self = codebuf;
    cp->state = state;
    cp->resume_fn = resume_fn;
    memcpy(cp + 1, extra, extrasize);

    /* write the jump to the proxy */
    state->code = calling_code;
    state->codelimit = calling_limit;
    cp->jump_to_fix = conditional_jump_to(
        state, (MachineCode *)codebuf->codestart, jmpcondition);
}

/* for psyco_coding_pause(): a resume function that simply resumes compilation.
 */
static MachineCode *
psyco_resume_compile(CompilerState *state, void *extra)
{
    MergePoint *mp = psyco_exact_merge_point(state->frame.merge_points,
                                             state->frame.next_instr);
    /* check that we are not compiling recursively, or at least not too
       deeply */
    extra_assert(psyco_locked_buffers() < WARN_TOO_MANY_BUFFERS - 1);
    return (MachineCode *)psyco_compile_code(state, mp)->codestart;
    /* XXX don't know what to do with the reference returned by
       XXX psyco_compile_code() */
}

/* Main compiling function. Emit machine code corresponding to the state
   'state'. The compiler produces its code into 'code' and the return value is
   the end of the written code. 'state' is freed. */
MachineCode *
psyco_compile(CompilerState *state, MergePoint *mp, bool continue_compilation)
{
    /* values in the flags go to registers first, because the code that moves
       values into place where code is shared changes the flags */
    BEGIN_CODE
    NEED_CC();
    END_CODE
    Match *cmp = mp == NULL ? NULL : psyco_compatible(state, &mp->versions);

    /*psyco_assert_cleared_tmp_marks(&state->values);  -- not needed -- */

    if (cmp != NULL && cmp->diff == NullArray) /* exact match, jump there */
    {
        CodeBufferObject *oldcodebuf;
        MachineCode *code2 = psyco_unify(state, cmp, &oldcodebuf);
        /* XXX store reference to oldcodebuf somewhere */
        return code2;
    }
    else {
        if (state->codelimit - state->code <= BUFFER_MARGIN && cmp == NULL) {
            /* Running out of space in this buffer. */

            /* Instead of going on we stop now and make ready to
               start the new buffer later, when the execution actually
               reaches this point. This forces the emission of code to
               pause at predicible intervals. Among other advantages it
               prevents long or infinite loops from exploding the memory
               while the user sees no progression in the execution of
               her program.
             */
            psyco_coding_pause(state, CC_ALWAYS_TRUE, &psyco_resume_compile,
                               NULL, 0);
            return state->code;
        }

        /* Enough space left, continue in the same buffer. */
        {
            CodeBufferObject *codebuf = psyco_proxy_code_buffer(
                state, mp != NULL ? &mp->versions : NULL);
            /*Py_DECREF(codebuf); XXX cannot loose reference if mp == NULL*/
            state->code = insn_code_label(codebuf->codestart);
        }

        if (cmp != NULL) /* partial match */
        {
            /* cmp->diff points to an array of Values: make them run-time */
            int i;
            for (i = cmp->diff->count; i--;) {
                psyco_unfix(state, cmp->diff->items[i]);
            }
            psyco_stabilize(cmp);
            /* start over (maybe we have already seen this new state) */
            return psyco_compile(state, mp, continue_compilation);
        }

        if (continue_compilation) {
            return NULL; /* I won't actually compile myself, let the caller
                            know */
        }

        /* call the entry point function which performs the actual
           compilation */
        return GLOBAL_ENTRY_POINT(state);
    }
}

void
psyco_compile_cond(CompilerState *state, MergePoint *mp, Condition condition)
{
    CompilerState *branch_state = CompilerState_Duplicate(state);
    Match *cmp;
    psyco_resolved_cc(branch_state, condition);
    psyco_resolved_cc(state, INVERT_CC(condition));
    cmp = mp == NULL ? NULL : psyco_compatible(branch_state, &mp->versions);

    extra_assert((int)condition < CC_TOTAL);

    if (cmp != NULL && cmp->diff == NullArray) /* exact match */
    {
        /* try to emit:
                             JNcond Label
                             <unification-and-jump>
                            Label:

           if <unification-and-jump> is only a JMP, recode the whole as a
           single Jcond <unification-jump-target>
        */
        CodeBufferObject *oldcodebuf;
        MachineCode *codeend;
        void *extra =
            setup_conditional_code_bounds(state, branch_state, condition);
        codeend = psyco_unify(branch_state, cmp, &oldcodebuf);
        make_code_conditional(state, codeend, condition, extra);
        /* XXX store reference to oldcodebuf somewhere */
    }
    else {
        /* Use the conditional-compiling abilities of
           coding_pause(); it will write a Jcond to a proxy
           which will perform the actual compilation later.
        */
        if (cmp != NULL) {
            psyco_stabilize(cmp);
        }
        psyco_coding_pause(branch_state, condition, &psyco_resume_compile,
                           NULL, 0);
        state->code = branch_state->code;
    }
}

/* Simplified interface to compile() without using a previously
   existing code buffer. Return a new code buffer. */
CodeBufferObject *
psyco_compile_code(CompilerState *state, MergePoint *mp)
{
    MachineCode *code1;
    CodeBufferObject *codebuf;
    bool compile_now;
    Match *cmp = mp == NULL ? NULL : psyco_compatible(state, &mp->versions);

    /*psyco_assert_cleared_tmp_marks(&state->values);  -- not needed -- */

    if (cmp != NULL && cmp->diff == NullArray) { /* exact match */
        return psyco_unify_code(state, cmp);
    }

    /* We compile the new code right now if we have a full mismatch and if
       there are not too many locked big buffers in codemanager.c */
    compile_now =
        cmp == NULL && psyco_locked_buffers() < WARN_TOO_MANY_BUFFERS - 1;
    if (cmp == NULL && !compile_now) {
        mp = NULL; /* we are about to write a coding pause,
                      don't register it in mp->versions */
    }

    /* Normal case. Start a new buffer */
    codebuf = psyco_new_code_buffer(state, mp == NULL ? NULL : &mp->versions,
                                    &state->codelimit);
    state->code = insn_code_label(codebuf->codestart);

    if (compile_now) {
        /* call the entry point function which performs the actual compilation
           (this is the usual case) */
        code1 = GLOBAL_ENTRY_POINT(state);
    }
    else if (cmp != NULL) /* partial match */
    {
        int i;
        for (i = cmp->diff->count; i--;) {
            psyco_unfix(state, cmp->diff->items[i]);
        }
        psyco_stabilize(cmp);
        /* start over (maybe we have already seen this new state) */
        code1 = psyco_compile(state, mp, false);
    }
    else {
        /* detected too many locked buffers. This occurs when compiling a
           function that calls a function that needs compiling, recursively.
           Delay compilation until run-time, when psyco_locked_buffers() will
           be much smaller. */
        psyco_coding_pause(state, CC_ALWAYS_TRUE, &psyco_resume_compile, NULL,
                           0);
        code1 = state->code;
    }

    /* we have written some code into a new codebuf, now shrink it to
       its actual size */
    psyco_shrink_code_buffer(codebuf, code1);
    return codebuf;
}

/*****************************************************************/

static bool
computed_do_not_use(CompilerState *state, Value *value)
{
    fprintf(stderr, "psyco: internal error (computed_do_not_use)\n");
    extra_assert(0); /* stop if debugging */
    value->source = SOURCE_DUMMY;
    return true;
}

static PyObject *
direct_computed_do_not_use(Value *value, char *data)
{
    PyErr_SetString(PyExc_SystemError,
                    "internal error (direct_computed_do_not_use)");
    extra_assert(0); /* stop if debugging */
    return NULL;
}

void
psyco_compiler_init(void)
{
    INIT_SVIRTUAL(psyco_vsource_not_important, computed_do_not_use,
                  direct_computed_do_not_use, 0, 0, 0);
}

MergePoint *
CompilerState_Ready(CompilerState *state)
{
    MergePoint *mp;
    psyco_assert_coherent(state);
    mp = psyco_first_merge_point(state->frame.merge_points);
    psyco_delete_unused_vars(state, &mp->versions);
    return mp;
}

CompilerState *
CompilerState_FromCode(PyCodeObject *co, PyObject *globals, PyObject *builtins,
                       PyObject *merge_points, int recursion)
{
    int i, argc, extras;
    CompilerState *state;
    Source rsrc;
    Value *v;

    extras = co->co_stacksize + co->co_nlocalsplus;

    state = CompilerState_New(LOCALS_INDEX + extras);
    state->values.count = LOCALS_INDEX + extras;
    INIT_PROCESSOR_STATE(state);
    state->frame.auto_recursion = AUTO_RECURSION(recursion);

    /* We borrow 'globals', 'builtins' and 'co'. The compiled code only runs in
       a frame of its function, which keeps them alive. */
    GLOBALS() = Value_New(CompileTime_New((long)globals));
    state->frame.f_builtins = builtins;

    argc = co->co_argcount;
    if (co->co_flags & CO_VARARGS) {
        argc++;
    }
    if (co->co_flags & CO_VARKEYWORDS) {
        argc++;
    }

    /* the local variables, cells and free variables start unbound: the code
       makes the cells (MAKE_CELL) and copies the free variables
       (COPY_FREE_VARS) */
    i = co->co_nlocalsplus;
    while (i > argc) {
        v = Value_Zero();
        LOCALS_ARRAY[--i] = v;
    }
    /* initialize the keyword arguments dict */
    if (co->co_flags & CO_VARKEYWORDS) {
        state->stack_depth += sizeof(long);
        rsrc = RunTime_NewStack(state->stack_depth, false, false);
        v = Value_New(rsrc);
        /* known to be a dict */
        /*Psyco_AssertType(NULL, v, &PyDict_Type);*/
        rsrc = CompileTime_New((long)&PyDict_Type);
        v->array = ValueArray_New(FIELDS_TOTAL(OB_type));
        v->array->items[iOB_TYPE] = Value_New(rsrc);
        LOCALS_ARRAY[--i] = v;
    }
    /* initialize the extra arguments tuple */
    if (co->co_flags & CO_VARARGS) {
        state->stack_depth += sizeof(long);
        rsrc = RunTime_NewStack(state->stack_depth, false, false);
        v = Value_New(rsrc);
        /* known to be a tuple */
        rsrc = CompileTime_New((long)&PyTuple_Type);
        v->array = ValueArray_New(iOB_TYPE + 1);
        v->array->items[iOB_TYPE] = Value_New(rsrc);
        LOCALS_ARRAY[--i] = v;
    }
    /* initialize the regular arguments */
    while (i > 0) {
        /* XXX do something more intelligent for cell and
               free vars */
        state->stack_depth += sizeof(long);
        /* arguments get borrowed references */
        rsrc = RunTime_NewStack(state->stack_depth, false, false);
        v = Value_New(rsrc);
        LOCALS_ARRAY[--i] = v;
    }
    /* the rest of the stack in LOCALS_ARRAY is
       initialized to NULL by CompilerState_New() */

    /* store the code object */
    state->frame.co = co;
    CompilerFrame_Build(state, merge_points);

    /* set up the CALL return address */
    state->stack_depth += sizeof(long);
    rsrc = RunTime_NewStack(state->stack_depth, false, false);
    RETURN_ADDRESS() = Value_New(rsrc);
    return state;
}
