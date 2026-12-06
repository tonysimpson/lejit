/*
 * The bridge between translated code and the backend.
 *  - psyco_generic_call is the residual call. Argument tags (v/l/d/r/a/A) say
 *    how each argument is passed, and Cf* flags (cf_flags.h) give the return
 *    type and error convention. With CfPure and every argument compile-time,
 *    the C function is called now (via libffi) and its result is a constant;
 *    a fresh object, which CPython would make on every run, is thrown away
 *    and the call emitted instead (vcompiler.h:psyco_shared_constant).
 *  - Condition codes are virtual values (cc_functions_table) until something
 *    needs them in a register.
 *  - The integer_* functions fold constants and otherwise call the x86-64 ALU
 *    emitters, so this file is part core and part backend.
 */
#include "codegen.h"
#include <iencoding.h>
#include "Python/frames.h"
#include "returns.h"
#include "Python/pycompiler.h"
#include "codemanager.h"
#include "pycodegen.h"
#include "Objects/plistobject.h"
#include "Objects/pobject.h"
#include "Objects/pfuncobject.h"
#include "initialize.h"
#include "psyfunc.h"

static void
psyco_note_call_site(PsycoObject *po, int lasti, bool store);

static vinfo_t *
integer_lshift_i(PsycoObject *po, vinfo_t *v1, long counter);

/*** The processor-independent part of the code generator. ***/

DEFINEFN
void
psyco_emit_header(PsycoObject *po, int nframelocal)
{
    int j = nframelocal;
    vinfo_array_t *array;
    extra_assert(LOC_CONTINUATION->array->count == 0);

    BEGIN_CODE
    INITIALIZE_FRAME_LOCALS(nframelocal);
    po->stack_depth += sizeof(long) * nframelocal;
    END_CODE

    array = LOC_CONTINUATION->array = array_new(nframelocal);
    while (j--)
        array->items[j] = vinfo_new(RunTime_NewStack(
            po->stack_depth - sizeof(long) * j, false, false));
}

DEFINEFN vinfo_t *
psyco_frame_obj_word(PsycoObject *po)
{
    vinfo_t *cont = po->pr.inline_depth
                        ? psyco_level_vlocals(po, 0)[INDEX_LOC_CONTINUATION]
                        : LOC_CONTINUATION;
    return cont->array->count == 0 ? NULL : cont->array->items[0];
}

DEFINEFN
code_t *
psyco_finish_return(PsycoObject *po, Source retval, int context)
{
    code_t *code;
    int nframelocal = LOC_CONTINUATION->array->count;
    int retpos = getstack(LOC_CONTINUATION->source);
    extra_assert(retpos != RunTime_StackNone);
    function_return(po, retval, nframelocal, retpos, context);
    code = po->code;
    PsycoObject_Delete(po);
    return code;
}

/***************************************************************/
/*** Condition Codes (a.k.a. the processor 'flags' register) ***/

static source_virtual_t cc_functions_table[CC_TOTAL];

DEFINEFN
condition_code_t
cc_from_vsource(Source source)
{
    source_virtual_t *sv = VirtualTime_Get(source);
    return (condition_code_t)(sv - cc_functions_table);
}

static bool
generic_computed_cc(PsycoObject *po, vinfo_t *v)
{
    /* also upon forking, because the condition codes cannot be
       sent as arguments (function calls typically require adds
       and subs to adjust the stack). */
    /* 'v' should be one of the po->ccregs[_] here */
    BEGIN_CODE
    code = psyco_compute_cc(po, code
#if REG_TOTAL > 0
                            ,
                            REG_NONE
#endif
    );
    END_CODE
    return true;
}

DEFINEFN
vinfo_t *
psyco_vinfo_condition(PsycoObject *po, condition_code_t cc)
{
    vinfo_t *result;
    if ((int)cc < CC_TOTAL) {
        int index = INDEX_CC(cc);
        if (po->ccregs[index] != NULL) {
            /* there is already a value in the processor flags register */
            condition_code_t prevcc =
                psyco_vsource_cc(po->ccregs[index]->source);
            extra_assert(prevcc != CC_ALWAYS_FALSE);

            if (prevcc == cc) {
                /* it is the same condition, so reuse it */
                result = po->ccregs[index];
                vinfo_incref(result);
                return result;
            }
            else {
                /* it is not the same condition at all, save the old one and
                   make a new one (should never occur with the ivm backend) */
                BEGIN_CODE
                NEED_CC();
                END_CODE
            }
        }
        extra_assert(po->ccregs[index] == NULL);
        result = vinfo_new(VirtualTime_New(cc_functions_table + (int)cc));
        po->ccregs[index] = result;
    }
    else
        result = vinfo_new(CompileTime_New(cc == CC_ALWAYS_TRUE));
    return result;
}

DEFINEFN
condition_code_t
psyco_vsource_cc(Source source)
{
    if (is_virtualtime(source)) {
        source_virtual_t *sv = VirtualTime_Get(source);
        if (cc_functions_table <= sv && sv < cc_functions_table + CC_TOTAL) {
            /* 'sv' points within the cc_functions_table */
            return (condition_code_t)(sv - cc_functions_table);
        }
    }
    return CC_ALWAYS_FALSE;
}

DEFINEFN
void
psyco_resolved_cc(PsycoObject *po, condition_code_t cc_known_true)
{
    if ((int)cc_known_true < CC_TOTAL) {
        vinfo_t *v;
        int index;

        index = INDEX_CC(cc_known_true);
        v = po->ccregs[index];
        if (v != NULL && psyco_vsource_cc(v->source) == cc_known_true) {
            sk_incref(&psyco_skOne);
            v->source = CompileTime_NewSk(&psyco_skOne);
            po->ccregs[index] = NULL;
        }

        index = INDEX_CC(INVERT_CC(cc_known_true));
        v = po->ccregs[index];
        if (v != NULL &&
            psyco_vsource_cc(v->source) == INVERT_CC(cc_known_true)) {
            sk_incref(&psyco_skZero);
            v->source = CompileTime_NewSk(&psyco_skZero);
            po->ccregs[index] = NULL;
        }
    }
}

/*****************************************************************/
/***   run-time switches                                       ***/

static bool
computed_promotion(PsycoObject *po, vinfo_t *v)
{
    /* uncomputable, but still use the address of computed_promotion() as a
       tag to figure out if a virtual source is a c_promotion_s structure. */
    return psyco_vsource_not_important.compute_fn(po, v);
}

DEFINEVAR c_promotion_t psyco_nonfixed_promotion;
DEFINEVAR c_promotion_t psyco_nonfixed_pyobj_promotion;
DEFINEVAR c_promotion_t psyco_nonfixed_promotion_mega;
DEFINEVAR c_promotion_t psyco_nonfixed_pyobj_promotion_mega;
DEFINEVAR c_promotion_t psyco_static_type_promotion;
DEFINEVAR c_promotion_t psyco_interp_pyobj_promotion;
DEFINEVAR c_promotion_t psyco_fused_pyobj_promotion;
DEFINEVAR c_promotion_t psyco_layout_promotion;

DEFINEFN
bool
psyco_vsource_is_promotion(VirtualTimeSource source)
{
    return VirtualTime_Get(source)->compute_fn == &computed_promotion;
}

/*****************************************************************/
/***   Calling C functions                                     ***/

#define MAX_ARGUMENTS_COUNT                          \
    8 /* as the psyco_generic_call macro (codegen.h) \
       */

/* a virtual argument made real: the calls that makes are not the
   instruction's own (psyco_resume_mark) */
static bool
compute_arg(vinfo_t *vi, PsycoObject *po)
{
    char main_call = po->pr.main_call;
    bool ok;
    po->pr.main_call = 0;
    ok = compute_vinfo(vi, po);
    po->pr.main_call = main_call;
    return ok;
}

DEFINEFN
static vinfo_t *
generic_call(PsycoObject *po, void *c_function, vinfo_t *vtarget, int flags,
             const char *arguments, va_list vargs)
{
    char argtags[MAX_ARGUMENTS_COUNT];
    long raw_args[MAX_ARGUMENTS_COUNT], args[MAX_ARGUMENTS_COUNT];
    int count, i, j, totalstackspace = 0;
    vinfo_t *vresult;
    bool has_refs = false, held_compact = false;

    extra_assert(c_function != NULL || vtarget != NULL);
    if (vtarget != NULL)
        flags &= ~CfPure;
    /* still so when the call is made at run time, without CfPure */
    if (flags & CfPure)
        flags |= CfNoPython;
    if (!(flags & CfNoPython) && vtarget == NULL) {
        va_list args_copy;
        int no_python;
        va_copy(args_copy, vargs);
        no_python = psyco_runs_no_python(c_function, arguments, args_copy);
        va_end(args_copy);
        if (no_python == NO_PYTHON_CHANGES_LIST && po->pr.pieces &&
            !PsycoList_ForcePieces(po, NULL))
            return NULL;
        if (no_python != NO_PYTHON_NOT)
            flags |= CfNoPython;
    }
    if (po->pr.pieces && !(flags & CfNoPython) &&
        !PsycoList_ForcePieces(po, NULL))
        return NULL;

    for (count = 0; arguments[count]; count++) {
        long arg;
        char tag;
        vinfo_t *vi;

        extra_assert(count < MAX_ARGUMENTS_COUNT);
        raw_args[count] = arg = va_arg(vargs, long);
        tag = arguments[count];

        switch (tag) {
            case 'l':
                break;
            case 'd':
                vi = (vinfo_t *)arg;
                if (!compute_arg(vi, po))
                    return NULL;
                if (!is_compiletime(vi->source)) {
                    flags &= ~CfPure;
                }
                else {
                    /* compile-time: get the value */
                    arg = CompileTime_Get(vi->source)->value;
                    tag = 'D';
                }
                break;
            case 'v':
                /* Compute all values first */
                vi = (vinfo_t *)arg;
                if (!compute_arg(vi, po))
                    return NULL;
                if (!is_compiletime(vi->source)) {
                    flags &= ~CfPure;
                }
                else {
                    /* compile-time: get the value */
                    arg = CompileTime_Get(vi->source)->value;
                    tag = 'l';
                }
                break;
            case 'r':
                /* Push by-reference values in the stack now */
                vi = (vinfo_t *)arg;
                extra_assert(is_runtime(vi->source));
                if (getstack(vi->source) == RunTime_StackNone) {
                    reg_t rg = getreg(vi->source);
                    if (rg == REG_NONE) {
                        /* for undefined sources, pushing
                           just any register will be fine */
                        rg = REG_TRANSIENT_1;
                    }
                    BEGIN_CODE
                    SAVE_REG_VINFO(vi, rg);
                    END_CODE
                }
                arg = RunTime_NewStack(getstack(vi->source), false, false);
                has_refs = true;
                flags &= ~CfPure;
                break;
            case 'a':
            case 'A':
                has_refs = true;
                totalstackspace +=
                    sizeof(long) * ((vinfo_array_t *)arg)->count;
                break;
            case 'i': {
                vinfo_array_t *array = (vinfo_array_t *)arg;
                for (i = 0; i < array->count; i++) {
                    if (array->items[i] == NULL)
                        continue;
                    if (!compute_vinfo(array->items[i], po))
                        return NULL;
                }
                flags &= ~CfPure;
                totalstackspace += INPUT_ARRAY_BYTES(array->count);
                break;
            }
            default:
                Py_FatalError(
                    "unknown character argument in"
                    " psyco_generic_call()");
        }
        args[count] = arg;
        argtags[count] = tag;
    }
    /* The arguments are made real above, with what they reach. The
       frame's other instances stay compact across the call, counted, as
       across a compiled call (PsycoInstance_MakeCompact): no real object
       refers to one, so the call can reach them only through the frame's
       locals map (pobject.c:direct_compute_compact), which makes them
       real, and the frame takes that up at its next head check. What the
       frame borrows is owned first, as the call may drop its lender. */
    if (po->pr.instances && !(flags & CfNoPython)) {
        int held = PsycoInstance_MakeCompact(po, &po->vlocals);
        if (held < 0 || !PsycoCompact_OwnBorrowed(po, NULL))
            return NULL;
        if (!held)
            po->pr.instances = 0;
        held_compact = held > 0;
    }
    vresult = VINFO_FRESH;
    if (flags & CfPure) {
        /* calling a pure function with no run-time argument now at compile
         * time */
        if (has_refs) {
            for (i = 0; i < count; i++) {
                if (argtags[i] == 'a' || argtags[i] == 'A') {
                    int cnt = ((vinfo_array_t *)args[i])->count;
                    args[i] = (long)malloc(cnt * sizeof(long));
                }
            }
        }
        vresult =
            compile_time_call(po, c_function, flags, count, argtags, args);
        if (has_refs) {
            if (vresult == NULL || vresult == VINFO_FRESH) {
                for (i = 0; i < count; i++) {
                    if (argtags[i] == 'a' || argtags[i] == 'A') {
                        free((void *)args[i]);
                        args[i] = raw_args[i];
                    }
                }
            }
            else {
                for (i = 0; i < count; i++) {
                    if (argtags[i] == 'a' || argtags[i] == 'A') {
                        vinfo_array_t *array = (vinfo_array_t *)raw_args[i];
                        long sk_flag = (argtags[i] == 'a') ? 0 : SkFlagPyObj;
                        for (j = 0; j < array->count; j++) {
                            array->items[j] = vinfo_new(CompileTime_NewSk(
                                sk_new(((long *)args[i])[j], sk_flag)));
                        }
                        free((void *)args[i]);
                    }
                }
            }
        }
        /* a fresh object is made at run time, by a call that cannot block */
        flags |= CfNoBlock;
    }
    if (vresult == VINFO_FRESH) {
        /* compile the run time call */
        if (!(flags & CfNoBlock) &&
            (vtarget != NULL || !psyco_cannot_block(c_function)))
            po->blocking_call = 1;
        /* the call clobbers the XMM registers: their values go to stack
           slots now, where the locals map finds them */
        BEGIN_CODE
        code = psyco_xmm_store(po, code);
        END_CODE
        if (!(flags & CfNoPython)) {
            po->pr.class_unchecked = 1; /* it may assign __class__ */
            po->pr.python_call = 1;
        }
        /* a call that runs no Python is noted only where it walks or a
           collection can run in it, and with no store: its return address
           finds it */
        if ((!(flags & CfNoPython) || (flags & CfWalks) ||
             LE_GC_IN_ALLOCATION) &&
            !po->pr.return_tagged)
            psyco_note_call_site(po,
                                 po->pr.call_site
                                     ? po->pr.call_site - 1
                                     : po->pr.next_instr & ~NEXT_INSTR_POP,
                                 !(flags & CfNoPython));
        vresult = run_time_call(po, c_function, vtarget, flags, count, argtags,
                                args, totalstackspace);
        po->pr.pending_map = NULL;
        po->call_record = NULL;
        /* on the error path too, which the compiler goes on with from
           here */
        if (held_compact && !PsycoInstance_AfterCall(po, NULL)) {
            if (vresult != NULL && vresult != VINFO_OK)
                vinfo_decref(vresult, po);
            vresult = NULL;
        }
        if (vresult == NULL && has_refs) {
            /* error - we should free the vinfo_ts we created */
            for (i = 0; i < count; i++) {
                if (argtags[i] == 'a' || argtags[i] == 'A') {
                    vinfo_array_t *array = (vinfo_array_t *)args[i];
                    int j = array->count;
                    while (j--) {
                        vinfo_t *v = array->items[j];
                        array->items[j] = NULL;
                        v->source = remove_rtref(v->source);
                        vinfo_decref(v, po);
                    }
                }
            }
        }
    }
    return vresult;
}

DEFINEFN
vinfo_t *(psyco_generic_call)(PsycoObject *po, void *c_function, int flags,
                              const char *arguments, ...)
{
    vinfo_t *r;
    va_list vargs;
    va_start(vargs, arguments);
    r = generic_call(po, c_function, NULL, flags, arguments, vargs);
    va_end(vargs);
    return r;
}

DEFINEFN
vinfo_t *
psyco_call_address(PsycoObject *po, vinfo_t *vtarget, int flags,
                   const char *arguments, ...)
{
    vinfo_t *r;
    va_list vargs;
    va_start(vargs, arguments);
    r = generic_call(po, NULL, vtarget, flags, arguments, vargs);
    va_end(vargs);
    return r;
}

DEFINEFN
void
psyco_inline_enter(PsycoObject *po)
{
    struct stack_frame_info_s *finfo = psyco_finfo(NULL, po);
    BEGIN_CODE
    ABOUT_TO_CALL_SUBFUNCTION((long)finfo);
    END_CODE
}

/* While the frame runs, its finfo slot holds an odd word: before a call
   that may go through C, (lasti << 1) | 1, for f_lineno of its emulated
   frame (frames.c:pvisitframes); a direct call to compiled code needs no
   note. An inlined frame's slot holds its record. */
/* every map a note names, by index: (index << 1) | 1 fits the 32-bit
   immediate of one store. The map belongs to the piece of the code making
   the call, which keeps the index and gives it back when it dies; only a
   frame running that code reads its notes, so no live note names a reused
   index. */
DEFINEVAR struct locals_map_s **psyco_locals_maps = NULL;
DEFINEVAR long le_notes_made = 0, le_notes_free = 0;
static int *free_notes = NULL;
static int free_notes_cap = 0;

static long
note_index(void)
{
    long i;
    le_piece_t *o = le_current_piece;
    if (o != NULL && le_grow(&o->notes, &o->notescap, o->nnotes + 1, 8,
                             sizeof *o->notes) < 0)
        OUT_OF_MEMORY();
    if (le_notes_free > 0)
        i = free_notes[--le_notes_free];
    else {
        i = le_notes_made;
        if ((i & (i - 1)) == 0) {
            void *p = PyMem_Realloc(psyco_locals_maps,
                                    2 * (i + 1) * sizeof(*psyco_locals_maps));
            if (p == NULL || i >= (1L << 30))
                OUT_OF_MEMORY();
            psyco_locals_maps = p;
        }
        le_notes_made++;
    }
    if (o != NULL)
        o->notes[o->nnotes++] = (int)i;
    return i;
}

DEFINEFN
void
psyco_release_notes(int *notes, int n)
{
    int k;
    if (le_grow(&free_notes, &free_notes_cap, le_notes_free + n, 64,
                sizeof *free_notes) < 0)
        return; /* those indices are not reused */
    for (k = 0; k < n; k++) {
        psyco_locals_maps[notes[k]] = NULL;
        free_notes[le_notes_free++] = notes[k];
    }
}

/* while a C call's map is made: whether the call can run Python, so
   that a frame walk reads its values, each from a stack slot: one in a
   callee-saved register is stored first. Else a walk can only come from a
   collection, which needs the objects the frame holds as far as they are
   known: such a value is not given. */
static bool lm_spills;

/* whether level 'level' of the frame being compiled can be handed to
   ceval at a call: not a generator's body, which runs on the generator's
   frame or segment, nor one with a generator compiled into its loop,
   which only compiled code can make real */
static bool
level_resumable(PsycoObject *po, int level)
{
    PyCodeObject *co = psyco_level_code(po, level);
    vinfo_t **locals = psyco_level_vlocals(po, level) + INDEX_LOC_LOCALS_PLUS;
    int count = psyco_level_vlocals_count(po, level) - INDEX_LOC_LOCALS_PLUS;
    int i, stack_base = count - co->co_stacksize;
    if (co->co_flags & LE_BODY_FLAGS)
        return false;
    if (stack_base < le_code_nlocalsplus(co))
        stack_base = le_code_nlocalsplus(co);
    for (i = stack_base; i < count && locals[i] != NULL; i++)
        if (PsycoInlineGen_Check(locals[i]) || PsycoGenexpr_Check(locals[i]) ||
            PsycoVgen_Check(locals[i]) || PsycoGenBlock_Check(locals[i]) ||
            (PsycoIterOver_Check(locals[i]) &&
             !psyco_iter_over_can_go_interpreted(locals[i])) ||
            is_pseudo_exception_tuple(locals[i]))
            return false;
    return true;
}

DEFINEFN bool
psyco_resumable(PsycoObject *po)
{
    return psyco_can_go_interpreted(po) &&
           level_resumable(po, po->pr.inline_depth);
}

/* level 'level''s blocks into 'map', for ceval to go on with */
static void
resume_blocks(PsycoObject *po, int level, struct locals_map_s *map)
{
#if !LE_HAS_EXCEPTION_TABLE
    int i, from = level == 0 ? 0 : po->pr.block_bases[level - 1];
    int to = level == po->pr.inline_depth ? po->pr.iblock
                                          : po->pr.block_bases[level];
    map->nblocks = to - from;
    if (map->nblocks <= 0) {
        map->nblocks = 0;
        return;
    }
    map->blocks = le_piece_alloc(3 * map->nblocks * sizeof(int));
    for (i = 0; i < map->nblocks; i++) {
        map->blocks[3 * i] = po->pr.blockstack[from + i].b_type;
        map->blocks[3 * i + 1] = po->pr.blockstack[from + i].b_handler;
        map->blocks[3 * i + 2] = po->pr.blockstack[from + i].b_level;
    }
#else
    (void)po;
    (void)level;
    (void)map;
#endif
}

struct owned_walk {
    vinfo_t **seen;
    int n, size;
    long *words;
    int nwords, wsize;
    const long *reg_pos; /* as psyco_locals_map's */
};

/* adds the references the frame owns in 'vi' and its fields to 'w';
   false if one isn't on the stack (where a call pushed its register,
   with reg_pos), or is a compact block's */
static bool
owned_walk(struct owned_walk *w, vinfo_t *vi)
{
    int i;
    if (vi == NULL)
        return true;
    for (i = 0; i < w->n; i++)
        if (w->seen[i] == vi)
            return true;
    if (le_grow(&w->seen, &w->size, w->n + 1, 32, sizeof *w->seen) < 0)
        return false;
    w->seen[w->n++] = vi;
    if (is_virtualtime(vi->source) &&
        VirtualTime_Get(vi->source) == &psyco_compact_instance)
        return false;
    if (is_runtime(vi->source) && has_rtref(vi->source)) {
        long pos = getstack(vi->source);
        if (pos == RUNTIME_STACK_NONE && w->reg_pos != NULL &&
            getreg(vi->source) != REG_NONE)
            pos = w->reg_pos[getreg(vi->source)];
        if (pos == RUNTIME_STACK_NONE ||
            le_grow(&w->words, &w->wsize, w->nwords + 1, 32,
                    sizeof *w->words) < 0)
            return false;
        w->words[w->nwords++] = LM_WORD(LM_STACK, pos) | LM_OWNED;
    }
    if (vi->array != NULL)
        for (i = 0; i < vi->array->count; i++)
            if (!owned_walk(w, vi->array->items[i]))
                return false;
    return true;
}

/* every reference the frame being compiled owns, into 'map'; false if
   one can't be found from the map */
static bool
resume_owned(PsycoObject *po, struct locals_map_s *map, const long *reg_pos)
{
    struct owned_walk w = {NULL, 0, 0, NULL, 0, 0, reg_pos};
    int i;
    bool ok = true;
    for (i = 0; i < po->vlocals.count && ok; i++)
        ok = owned_walk(&w, po->vlocals.items[i]);
    if (ok && w.nwords > 0) {
        map->owned = le_piece_alloc(w.nwords * sizeof(long));
        memcpy(map->owned, w.words, w.nwords * sizeof(long));
        map->nowned = w.nwords;
    }
    PyMem_Free(w.seen);
    PyMem_Free(w.words);
    return ok;
}

/* whether the map's words from '*p' give 'vi', as far as ceval needs */
static bool
lm_gives(long **p, vinfo_t *vi)
{
    long w = *(*p)++;
    int i, n;
    bool ok = true;
    switch (LM_KIND(w)) {
        case LM_STACK:
            return true;
        case LM_CONST:
            (*p)++;
            return true;
        case LM_VIRTUAL:
            (*p)++;
            n = (int)(w >> LM_SHIFT);
            for (i = 0; i < n; i++)
                if (!lm_gives(p, vi != NULL && vi->array != NULL &&
                                         i < vi->array->count
                                     ? vi->array->items[i]
                                     : NULL))
                    ok = false;
            return ok;
        default:
            return vi == NULL || vi->refcount == 0;
    }
}

/* whether 'map', of level 'level', gives every local and the first
   'kept' stack items that the level has */
static bool
lm_gives_all(PsycoObject *po, int level, struct locals_map_s *map, int kept)
{
    vinfo_t **locals = psyco_level_vlocals(po, level) + INDEX_LOC_LOCALS_PLUS;
    int count = psyco_level_vlocals_count(po, level) - INDEX_LOC_LOCALS_PLUS;
    int stack_base = count - psyco_level_code(po, level)->co_stacksize;
    long *p = map->items;
    int i, n = (int)map->nvalues;
    if (stack_base < n)
        stack_base = n;
    for (i = 0; i < n; i++)
        if (!lm_gives(&p, locals[i])) {
            return false;
        }
    if (map->func)
        lm_gives(&p, NULL);
    for (i = n; i < stack_base; i++) lm_gives(&p, locals[i]);
    for (i = 0; i < kept; i++)
        if (locals[stack_base + i] == NULL ||
            !lm_gives(&p, locals[stack_base + i]))
            return false;
    return true;
}

/* level 'level', below the innermost, waits in the call of the level
   inlined in it, which its instruction's own: ceval goes on after that
   instruction with the inlined frame's result, from 'map' */
static bool
resume_level_after(PsycoObject *po, int level, struct locals_map_s *map)
{
    vinfo_t **rec = psyco_level_record(po, level + 1);
    vinfo_t *cont = rec[LOC_INLINE_CONT];
    long tail, step;
    int kept;
    if (cont == NULL || !level_resumable(po, level)) {
        return false;
    }
    tail = CompileTime_Get(cont->array->items[LE_CONT_TAIL]->source)->value;
    step = CompileTime_Get(cont->array->items[LE_CONT_STEP]->source)->value;
    kept = map->nstack - (int)(tail & LE_INLINE_CONT_POPS);
    if (step != 0 || !(tail & (LE_INLINE_CONT_CALL | LE_INLINE_CONT_OP)) ||
        kept < 0 || !lm_gives_all(po, level, map, kept))
        return false;
    map->resume = LM_RESUME_AFTER;
    map->resume_kept = kept;
    map->resume_at = psyco_call_lasti(
        psyco_level_code(po, level),
        (int)CompileTime_Get(rec[LOC_INLINE_NEXT_INSTR]->source)->value);
    resume_blocks(po, level, map);
    return true;
}

/* the innermost level, from its map 'map': true if it can go on in
   ceval after the call (or before the eval breaker's), which is then
   the instruction's own */
static bool
resume_innermost(PsycoObject *po, struct locals_map_s *map)
{
    int d = po->pr.inline_depth;
    if (po->pr.breaker_at) {
        if (!psyco_resumable(po) || !lm_gives_all(po, d, map, map->nstack))
            return false;
        map->resume = LM_RESUME_BEFORE;
        map->resume_at = po->pr.breaker_at - 1;
        map->resume_kept = map->nstack;
        resume_blocks(po, d, map);
        return true;
    }
    if (po->pr.main_call != d + 1)
        return false;
    po->pr.main_call = 0;
    if (po->pr.main_call_kept < 0 || po->pr.main_call_kept > map->nstack ||
        !psyco_resumable(po) ||
        !lm_gives_all(po, d, map, po->pr.main_call_kept))
        return false;
    map->resume = LM_RESUME_AFTER;
    map->resume_kept = po->pr.main_call_kept;
    map->resume_at =
        psyco_call_lasti(po->pr.co, po->pr.next_instr & ~NEXT_INSTR_POP);
    resume_blocks(po, d, map);
    return true;
}

DEFINEFN void
psyco_resume_mark(PsycoObject *po, struct locals_map_s *map,
                  stack_frame_info_t *rec, const long *reg_pos)
{
    int k, d = po->pr.inline_depth;
    bool breaker = po->pr.breaker_at != 0;
    struct locals_map_s *inner =
        d == 0 ? map : (finfo_last(rec) + 1 - d)->own_locals;
    if (!resume_innermost(po, inner)) {
        return;
    }
    /* every level out from it waits in the call of the next in */
    for (k = d - 1; k >= 0; k--)
        if (!resume_level_after(
                po, k, k == 0 ? map : (finfo_last(rec) + 1 - k)->own_locals))
            break;
    if (k >= 0 || !resume_owned(po, map, reg_pos)) {
        for (k = 0; k <= d; k++)
            (k == 0 ? map : (finfo_last(rec) + 1 - k)->own_locals)->resume =
                LM_RESUME_NONE;
        return;
    }
    if (!breaker)
        po->pr.resume_marked = 1;
}

/* the map of the C call about to be emitted, at 'lasti'; where 'store',
   the word the frame's slot is to hold for it, which the caller stores,
   else 0. reg_pos as psyco_locals_map's. Nothing is emitted. */
static long
note_call_site(PsycoObject *po, int lasti, bool store, const long *reg_pos)
{
    struct locals_map_s *map;
    long i;
    if (lasti < 0)
        return 0;
    lm_spills = store;
    map = psyco_locals_map(po, lasti, reg_pos, 0, NULL);
    po->pr.pending_map = map;
    if (store && !po->pr.inline_depth) {
        psyco_resume_mark(po, map, NULL, reg_pos);
        /* a later call is the instruction's last */
        if (map->resume == LM_RESUME_NONE)
            po->pr.resume_marked = 0;
    }
    if (po->pr.inline_depth) {
        /* a record of the inlined frames, here with the innermost's
           place, each one's locals and the machine frame's, read as a
           note's (frames.c:slot_locals); the slot keeps it */
        stack_frame_info_t *rec = psyco_finfo(NULL, po);
        rec->own_lasti = lasti;
        rec->back_locals = map;
        psyco_inlined_maps(po, rec, lasti, reg_pos);
        map->inlined = rec;
        if (store) {
            psyco_resume_mark(po, map, rec, reg_pos);
            if (map->resume == LM_RESUME_NONE)
                po->pr.resume_marked = 0;
        }
        psyco_call_record_new(po, map, rec, false, lasti, reg_pos);
        if (store)
            return (long)rec;
    }
    else {
        map->ret_below = psyco_ret_below(po);
        psyco_call_record_new(po, map, NULL, false, lasti, reg_pos);
    }
    i = note_index();
    psyco_locals_maps[i] = map;
    return store ? (i << 1) | 1 : 0;
}

/* the map of the C call about to be emitted, at 'lasti', stored in the
   frame's slot where 'store' */
static void
psyco_note_call_site(PsycoObject *po, int lasti, bool store)
{
    long word = note_call_site(po, lasti, store, NULL);
    if (word != 0) {
        BEGIN_CODE
        SAVE_IMMED_TO_EBP_BASE(word, INITIAL_STACK_DEPTH);
        END_CODE
    }
}

DEFINEFN
struct locals_map_s *
psyco_note_at(code_t *ip)
{
    le_call_record_t *r = psyco_call_record_at(ip);
    return r != NULL && r->locals != NULL && r->locals->retaddr == ip
               ? r->locals
               : NULL;
}

DEFINEFN
long
psyco_note_free(PsycoObject *po, const long *reg_pos)
{
    /* what the frame borrowed is owned before the decref
       (x64/ipyencoding.h:decref_may_run_python): a reader making a block
       real lets go of what it links to */
    extra_assert(!PsycoCompact_AnyBorrowed(po));
    return psyco_note_glue_call(po, reg_pos);
}

DEFINEFN
long
psyco_note_glue_call(PsycoObject *po, const long *reg_pos)
{
    long word;
    char main_call;
    if (po->pr.return_tagged)
        return 0;
    /* a free's call is no instruction's own */
    main_call = po->pr.main_call;
    po->pr.main_call = 0;
    word =
        note_call_site(po,
                       po->pr.call_site ? po->pr.call_site - 1
                                        : po->pr.next_instr & ~NEXT_INSTR_POP,
                       true, reg_pos);
    po->pr.main_call = main_call;
    return word;
}

static __attribute__((noinline)) long
lm_spill(PsycoObject *po, vinfo_t *vi, reg_t rg);

/* The frozen form of po's vlocals for a record (frames.h:le_call_record_t):
   each run-time value's source is, for the freeze only, its offset from
   the stack pointer now ('depth' less its position), where it is: a
   register's where the call pushed it (reg_pos, as psyco_locals_map's)
   or stored now, its own slot otherwise; with none, no place at all. */
typedef struct {
    vinfo_t *vi;
    Source was;
    vinfo_t *tmp;
} record_moved_t;
typedef struct {
    record_moved_t *moved;
    int n, size;
    long depth;
    const long *reg_pos;
} record_freeze_t;

/* each value held only in a register is stored in its slot first, where
   the call pushes no registers itself */
static void
record_spill(PsycoObject *po, vinfo_array_t *a)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        reg_t rg;
        if (vi == NULL || vi->refcount == 0)
            continue;
        if (vi->array != NullArray)
            record_spill(po, vi->array);
        if (!is_runtime(vi->source))
            continue;
        rg = getreg(vi->source);
        if (getstack(vi->source) == RUNTIME_STACK_NONE && rg != REG_NONE &&
            !REG_IS_XMM(rg))
            lm_spill(po, vi, rg);
    }
}

/* a frozen run-time value's place is its offset up from the stack
   pointer at the record plus this: offset 0 would be RUNTIME_STACK_NONE,
   and the registers a call pushes after its record are below that stack
   pointer (frames.h:le_record_data) */
#define RECORD_SKEW LE_RECORD_SKEW

/* the generator's words still in its frame among the values frozen: each
   is read from the frame (pycompiler.c:direct_compute_frame_word), which
   is its one item while the record is frozen */
typedef struct {
    vinfo_t **v;
    int n, size;
} record_words_t;

static void
record_words_drop(PsycoObject *po, record_words_t *w)
{
    int i;
    for (i = 0; i < w->n; i++) {
        array_delete(w->v[i]->array, po);
        w->v[i]->array = NullArray;
    }
    w->n = 0;
}

static void
record_frame_words(PsycoObject *po, vinfo_array_t *a, record_words_t *w)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        if (vi == NULL)
            continue;
        if (vi->array != NullArray) {
            record_frame_words(po, vi->array, w);
            continue;
        }
        if (!is_virtualtime(vi->source) || psyco_frame_word_index(vi) < 0)
            continue;
        if (le_grow(&w->v, &w->size, w->n + 1, 16, sizeof *w->v) < 0)
            OUT_OF_MEMORY();
        w->v[w->n++] = vi;
        vi->array = array_new(1);
        vi->array->items[0] = psyco_frame_words_frame(po);
        vinfo_incref(vi->array->items[0]);
    }
}

static void
record_move_sources(record_freeze_t *f, vinfo_array_t *a)
{
    int i;
    for (i = 0; i < a->count; i++) {
        vinfo_t *vi = a->items[i];
        Source src;
        long pos;
        if (vi == NULL || vi->tmp == (vinfo_t *)&f->moved)
            continue;
        if (le_grow(&f->moved, &f->size, f->n + 1, 64, sizeof *f->moved) < 0)
            OUT_OF_MEMORY();
        f->moved[f->n].vi = vi;
        f->moved[f->n].was = vi->source;
        f->moved[f->n].tmp = vi->tmp;
        f->n++;
        vi->tmp = (vinfo_t *)&f->moved;
        if (vi->array != NullArray)
            record_move_sources(f, vi->array);
        if (!is_runtime(vi->source))
            continue;
        src = vi->source;
        pos = getstack(src);
        if (vi->refcount == 0)
            pos = RUNTIME_STACK_NONE;
        else if (pos == RUNTIME_STACK_NONE && getreg(src) != REG_NONE &&
                 f->reg_pos != NULL)
            pos = f->reg_pos[getreg(src)];
        vi->source =
            pos == RUNTIME_STACK_NONE
                ? RunTime_NewStack(RUNTIME_STACK_NONE, false, false)
                : RunTime_NewStack((int)(f->depth - pos + RECORD_SKEW),
                                   has_rtref(src), is_rtnonneg(src));
    }
}

/* with 'freeze' false, only what the freeze stores is stored, so that a
   respawn emits the same code; else the frozen form is made, to be put in
   place by psyco_freeze_end */
static void
record_freeze(PsycoObject *po, const long *reg_pos, bool freeze)
{
    static record_freeze_t f = {NULL, 0, 0, 0, NULL};
    static record_words_t words = {NULL, 0, 0};
    vinfo_array_t *a = &po->vlocals;
    int i;
    if (po->call_callee != NULL) {
        /* the values, then the callee's function */
        a = array_new(po->vlocals.count + 1);
        memcpy(a->items, po->vlocals.items,
               po->vlocals.count * sizeof(vinfo_t *));
        a->items[po->vlocals.count] = po->call_callee;
    }
    words.n = 0;
    record_frame_words(po, a, &words);
    if (reg_pos == NULL)
        record_spill(po, a);
    if (!freeze) {
        record_words_drop(po, &words);
        if (a != &po->vlocals)
            PyMem_FREE(a); /* its items are vlocals' */
        return;
    }
    f.n = 0;
    f.depth = po->stack_depth;
    f.reg_pos = reg_pos;
    record_move_sources(&f, a);
    /* the freeze marks each vinfo_t's 'tmp'; a call being built links
       its arguments' copies there (psyfunc.c:fix_run_time_args) */
    for (i = 0; i < f.n; i++) f.moved[i].vi->tmp = NULL;
    psyco_freeze_begin(a);
    for (i = 0; i < f.n; i++) {
        f.moved[i].vi->source = f.moved[i].was;
        f.moved[i].vi->tmp = f.moved[i].tmp;
    }
    record_words_drop(po, &words);
    if (a != &po->vlocals)
        PyMem_FREE(a); /* its items are vlocals' */
}

/* level 'k' of po (0 the machine frame) as a record's level, at 'lasti',
   ceval's way on from its map 'map' */
static void
record_level(PsycoObject *po, le_record_frame_t *l, int k, int lasti,
             struct locals_map_s *map)
{
    l->f_code = psyco_level_code(po, k);
    l->f_lasti = lasti;
    l->takeover = LE_TAKEOVER_NONE;
    if (map == NULL)
        return;
    l->stacktop = map->resume_kept;
    l->takeover = map->resume == LM_RESUME_AFTER    ? LE_TAKEOVER_AFTER
                  : map->resume == LM_RESUME_BEFORE ? LE_TAKEOVER_AGAIN
                                                    : LE_TAKEOVER_NONE;
    if (l->takeover != LE_TAKEOVER_NONE)
        l->f_lasti = map->resume_at;
#if !LE_HAS_EXCEPTION_TABLE
    l->nblocks = map->nblocks;
    l->blocks = map->blocks;
#endif
}

/* the record of po's frame now, as a call's (psyco_call_record_new); in
   the code with room for return slots before it if 'slots', or on the
   heap if 'on_heap' (a compile stub's, psyco_stub_record); NULL while
   respawning */
static le_call_record_t *
record_build(PsycoObject *po, struct locals_map_s *locals,
             stack_frame_info_t *inlined, bool slots, bool on_heap, int lasti,
             const long *reg_pos)
{
    le_call_record_t *r;
    char *at;
    int k, d = po->pr.inline_depth, newest = d - po->call_in_ceval;
    int count = po->pr.co != NULL ? newest + 1 : 0;
    size_t size = LE_RECORD_SIZE(count > 0 ? count : 1) +
                  (slots ? sizeof(le_return_slots_t) : 0);
    if (is_respawning(po)) {
        if (count > 0)
            record_freeze(po, reg_pos, false);
        return NULL;
    }
    if (count > 0)
        record_freeze(po, reg_pos, true);
    if (on_heap) {
        /* the frozen form's block is kept in the word before it */
        at = PyMem_Malloc(sizeof(void *) + size);
        if (at == NULL)
            OUT_OF_MEMORY();
        *(void **)at = NULL;
        at += sizeof(void *);
    }
    else {
        at = psyco_code_record(po->code, &po->codelimit, size);
        /* nothing is emitted: a call on a path taken only at run time is
           made inside its block */
        if (at == NULL)
            psyco_fatal_msg("no room for a call's record");
    }
    r = (le_call_record_t *)(at + (slots ? sizeof(le_return_slots_t) : 0));
    r->co = psyco_level_code(po, 0);
    r->lasti = inlined != NULL  ? finfo_last(inlined)->back_lasti
               : locals != NULL ? locals->lasti
                                : lasti;
    r->locals = locals;
    r->inlined = inlined;
    r->count = count;
    r->callee = false;
    r->slots = slots;
    r->coro = inlined != NULL && inlined->coro_func != NULL;
    if (count == 0)
        return r;
    /* newest first: level d at 'lasti', each out from it where it calls
       the next in */
    for (k = newest; k >= 0; k--) {
        struct locals_map_s *map =
            k == 0 ? locals
            : inlined != NULL && finfo_inlined_count(inlined) >= k
                ? (finfo_last(inlined) + 1 - k)->own_locals
                : NULL;
        int at_k =
            k == d
                ? lasti
                : psyco_call_lasti(
                      psyco_level_code(po, k),
                      (int)CompileTime_Get(
                          psyco_level_record(po, k + 1)[LOC_INLINE_NEXT_INSTR]
                              ->source)
                          ->value);
        record_level(po, &r->frame[newest - k], k, at_k, map);
    }
    r->frozen = on_heap ? psyco_freeze_end_heap((void **)r - 1)
                        : psyco_freeze_end(po->code);
    r->callee = po->call_callee != NULL;
    /* the stack pointer is f.depth's (record_freeze), and the frame base
       is above it */
    r->below = RECORD_SKEW + (int)FRAME_BASE_OFFSET();
    r->return_sp = (int)psyco_ret_below(po);
    return r;
}

DEFINEFN
void
psyco_call_record_new(PsycoObject *po, struct locals_map_s *locals,
                      stack_frame_info_t *inlined, bool slots, int lasti,
                      const long *reg_pos)
{
    po->call_record = NULL;
    po->call_record =
        record_build(po, locals, inlined, slots, false, lasti, reg_pos);
}

DEFINEFN le_call_record_t *
psyco_stub_record(PsycoObject *po)
{
    long reg_pos[REG_TOTAL];
    long depth = po->stack_depth;
    int i;
    if (po->pr.co == NULL)
        return NULL;
    for (i = 0; i < REG_TOTAL; i++) reg_pos[i] = RUNTIME_STACK_NONE;
    /* where the stub trampoline keeps them (x64/iprocessor.c) */
    for (i = 0; i < LE_STUB_SAVED_REGS; i++) {
        depth += sizeof(long);
        reg_pos[le_stub_saved_regs[i]] = depth;
    }
    depth += LE_STUB_XMM_AREA;
    for (i = REG_X64_XMM8; i <= REG_X64_XMM14; i++)
        reg_pos[i] = depth - (i - REG_X64_XMM8) * (long)sizeof(long);
    return record_build(po, NULL, NULL, false, true,
                        psyco_call_lasti(po->pr.co, po->pr.next_instr),
                        reg_pos);
}

DEFINEFN void
psyco_stub_record_free(le_call_record_t *r)
{
    void **at = (void **)r - 1;
    PyMem_Free(*at);
    PyMem_Free(at);
}

DEFINEFN
void
psyco_inlined_maps(PsycoObject *po, stack_frame_info_t *rec, int lasti,
                   const long *reg_pos)
{
    stack_frame_info_t *last = finfo_last(rec);
    int k;
    for (k = po->pr.inline_depth; k >= 1; k--) {
        /* level k's place: the innermost's, or where it calls level k+1 */
        int at = k == po->pr.inline_depth ? lasti : (last - k)->back_lasti;
        (last + 1 - k)->own_locals =
            psyco_locals_map(po, at, reg_pos, k, NULL);
    }
}

DEFINEFN
long
psyco_ret_below(PsycoObject *po)
{
    return po->stack_depth + sizeof(long) - STACK_DEPTH_SINCE_CALL() -
           INITIAL_STACK_DEPTH;
}

struct lm_build {
    long *items;
    int count, size;
    int room; /* the words made room for: count never passes it */
};

/* room for 'more' words, besides the room already made: each value takes
   at most two (frames.h:locals_map_s), so a value's room is made before
   it is written */
static void
lm_room(struct lm_build *b, int more)
{
    b->room += more;
    if (le_grow(&b->items, &b->size, b->room, 64, sizeof *b->items) < 0)
        OUT_OF_MEMORY();
}

static void
lm_value(PsycoObject *po, struct lm_build *b, vinfo_t *vi, const long *reg_pos,
         int level);

static __attribute__((noinline)) long
lm_spill(PsycoObject *po, vinfo_t *vi, reg_t rg);

/* the position of run-time 'vi', held only in register 'rg', where it is
   stored now: a caller-saved one the call will move (RAX, from a call
   just made), or a callee-saved one (lm_spills) */
static __attribute__((noinline)) long
lm_spill(PsycoObject *po, vinfo_t *vi, reg_t rg)
{
    BEGIN_CODE
    SAVE_REG_VINFO(vi, rg);
    END_CODE
    return getstack(vi->source);
}

/* Virtual values are kept only if they can be computed from their items
   at run time (direct_compute_fn), up to a few levels deep. */
static __attribute__((noinline)) void
lm_virtual(PsycoObject *po, struct lm_build *b, vinfo_t *vi,
           const long *reg_pos, int level)
{
    long *w = b->items + b->count;
    source_virtual_t *sv = VirtualTime_Get(vi->source);
    int i, n = vi->array->count;
    if (psyco_frame_word_index(vi) >= 0) {
        /* read from the frame (pycompiler.c:direct_compute_frame_word),
           its only item */
        w[0] = LM_WORD(LM_VIRTUAL, 1);
        w[1] = (long)sv;
        b->count += 2;
        lm_room(b, 2);
        lm_value(po, b, psyco_frame_words_frame(po), reg_pos, level + 1);
        return;
    }
    if (sv->direct_compute_fn == NULL || level > 3) {
        w[0] = LM_NONE;
        b->count++;
        return;
    }
    w[0] = LM_WORD(LM_VIRTUAL, n);
    w[1] = (long)sv;
    b->count += 2;
    lm_room(b, 2 * n);
    for (i = 0; i < n; i++)
        lm_value(po, b, vi->array->items[i], reg_pos, level + 1);
}

PSY_INLINE void
lm_value(PsycoObject *po, struct lm_build *b, vinfo_t *vi, const long *reg_pos,
         int level)
{
    long *w = b->items + b->count;
    /* none, or one being released, which a free it runs may find still
       in the frame */
    if (vi == NULL || vi->refcount == 0) {
        w[0] = LM_NONE;
        b->count++;
        return;
    }
    switch (gettime(vi->source)) {
        case RunTime: {
            long pos = getstack(vi->source);
            if (pos == RUNTIME_STACK_NONE) {
                reg_t rg = getreg(vi->source);
                /* a call stores XMM values first (psyco_xmm_store),
                   or gives where it saved them */
                extra_assert(rg == REG_NONE || !REG_IS_XMM(rg) ||
                             reg_pos != NULL);
                if (rg == REG_NONE) {
                    w[0] = LM_NONE;
                    b->count++;
                    return;
                }
                if (reg_pos != NULL) {
                    pos = reg_pos[rg];
                    if (pos == RUNTIME_STACK_NONE) {
                        w[0] = LM_NONE;
                        b->count++;
                        return;
                    }
                }
                else if (callee_saved_reg_table[rg] && !lm_spills) {
                    w[0] = LM_NONE;
                    b->count++;
                    return;
                }
                else
                    pos = lm_spill(po, vi, rg);
            }
            w[0] = LM_WORD(LM_STACK, pos) |
                   (has_rtref(vi->source) ? LM_OWNED : 0);
            b->count++;
            return;
        }
        case CompileTime: {
            source_known_t *sk = CompileTime_Get(vi->source);
            if (sk->refcount1_flags & SkFlagPyObj)
                le_piece_pin((PyObject *)sk->value);
            w[0] = LM_CONST;
            w[1] = sk->value;
            b->count += 2;
            return;
        }
        default:
            lm_virtual(po, b, vi, reg_pos, level);
    }
}

/* whether a map can give 'vi', as lm_value writes it */
DEFINEFN
bool
psyco_locals_map_reads(vinfo_t *vi, int level)
{
    int i;
    if (vi == NULL || !is_virtualtime(vi->source))
        return true;
    if (VirtualTime_Get(vi->source)->direct_compute_fn == NULL || level > 3)
        return false;
    for (i = 0; i < vi->array->count; i++)
        if (!psyco_locals_map_reads(vi->array->items[i], level + 1))
            return false;
    return true;
}

/* the function of inlined level 'level' where its parent holds it at run
   time (Python/pycheader.h:LOC_INLINE_FUNC), else NULL */
static vinfo_t *
inlined_func_vinfo(PsycoObject *po, int level)
{
    vinfo_t **rec, **parent;
    long f;
    if (level == 0)
        return NULL;
    rec = psyco_level_record(po, level);
    parent = psyco_level_vlocals(po, level - 1);
    f = CompileTime_Get(rec[LOC_INLINE_FUNC]->source)->value;
    if ((f & 1) == 0 || (f >> 1) >= psyco_level_vlocals_count(po, level - 1))
        return NULL;
    return parent[f >> 1];
}

/* whether run-time 'vi' can be mapped without emitting anything but a
   spill (lm_spills) */
static bool
lm_func_found(vinfo_t *vi, const long *reg_pos)
{
    reg_t rg;
    if (vi == NULL || !is_runtime(vi->source))
        return false;
    if (getstack(vi->source) != RUNTIME_STACK_NONE)
        return true;
    rg = getreg(vi->source);
    if (rg == REG_NONE || REG_IS_XMM(rg))
        return false;
    return reg_pos != NULL ? reg_pos[rg] != RUNTIME_STACK_NONE
                           : callee_saved_reg_table[rg] && lm_spills;
}

DEFINEFN
struct locals_map_s *
psyco_locals_map(PsycoObject *po, int lasti, const long *reg_pos, int level,
                 vinfo_t *func)
{
    PyCodeObject *co = psyco_level_code(po, level);
    vinfo_t **locals = psyco_level_vlocals(po, level) + INDEX_LOC_LOCALS_PLUS;
    int count = psyco_level_vlocals_count(po, level) - INDEX_LOC_LOCALS_PLUS;
    int i, n, stack_base, nextra, nstack;
    /* kept between maps, as there is one per call site */
    static struct lm_build b = {NULL, 0, 0, 0};
    struct locals_map_s *map;
    n = le_code_nlocalsplus(co);
    /* the value stack is the last co_stacksize words, its items up to the
       first NULL (pycompiler.c:pyc_data_build); the compiler's own words
       are between it and the locals */
    stack_base = count - co->co_stacksize;
    if (stack_base < n)
        stack_base = n;
    nextra = stack_base - n;
    for (nstack = 0; stack_base + nstack < count; nstack++)
        if (locals[stack_base + nstack] == NULL)
            break;
    b.count = b.room = 0;
    lm_room(&b, 2 * (n + 1 + nextra + nstack));
    for (i = 0; i < n; i++) lm_value(po, &b, locals[i], reg_pos, 0);
    if (level != 0)
        func = inlined_func_vinfo(po, level);
    if (func != NULL && !lm_func_found(func, reg_pos))
        func = NULL;
    if (func != NULL)
        lm_value(po, &b, func, reg_pos, 0);
    for (i = n; i < stack_base + nstack; i++)
        lm_value(po, &b, locals[i], reg_pos, 0);
    extra_assert(b.count <= b.room);
    map = le_piece_alloc(offsetof(struct locals_map_s, items) +
                         b.count * sizeof(long));
    map->lasti = lasti;
    map->nvalues = n;
    map->func = func != NULL;
    map->nextra = nextra;
    map->nstack = nstack;
    map->inlined = NULL;
    map->resume = LM_RESUME_NONE;
    map->resume_kept = map->resume_at = 0;
    map->nblocks = 0;
    map->blocks = NULL;
    map->nowned = 0;
    map->owned = NULL;
    /* the stack top after the pushes, which positions are read down from */
    map->below = po->stack_depth - INITIAL_STACK_DEPTH;
    map->word = -1;
    if (psyco_frame_obj_word(po) != NULL)
        map->word =
            po->stack_depth - getstack(psyco_frame_obj_word(po)->source);
    memcpy(map->items, b.items, b.count * sizeof(long));
    return map;
}

DEFINEFN
void
psyco_inline_exit(PsycoObject *po, int levels)
{
    struct stack_frame_info_s *finfo =
        levels > 0 ? psyco_finfo_inlined(po, levels) : NULL;
    BEGIN_CODE
    if (finfo != NULL)
        ABOUT_TO_CALL_SUBFUNCTION((long)finfo);
    else
        RETURNED_FROM_SUBFUNCTION();
    END_CODE
}

/*****************************************************************/
/***   Emit common instructions                                ***/

/* forward */
static condition_code_t
int_cmp_i(PsycoObject *po, vinfo_t *rt1, long immed2, int py_op);

DEFINEFN
condition_code_t
integer_non_null(PsycoObject *po, vinfo_t *vi)
{
    condition_code_t result;

    if (is_virtualtime(vi->source)) {
        result = psyco_vsource_cc(vi->source);
        if (result != CC_ALWAYS_FALSE)
            return result;
        if (!compute_vinfo(vi, po))
            return CC_ERROR;
    }
    if (is_compiletime(vi->source)) {
        if (CompileTime_Get(vi->source)->value != 0)
            return CC_ALWAYS_TRUE;
        else
            return CC_ALWAYS_FALSE;
    }
    BEGIN_CODE
    CHECK_NONZERO_FROM_RT(vi->source, result);
    END_CODE
    return result;
}

DEFINEFN
condition_code_t
integer_NON_NULL(PsycoObject *po, vinfo_t *vi)
{
    condition_code_t result;

    if (vi == NULL)
        return CC_ERROR;

    result = integer_non_null(po, vi);

    /* 'vi' cannot be a reference to a Python object if we are
       asking ourselves if it is NULL or not. So the following
       vinfo_decref() will not emit a Py_DECREF() that would
       clobber the condition code. We check all this. */
#if ALL_CHECKS
    extra_assert(!has_rtref(vi->source));
    {
        code_t *code1 = po->code;
#endif
        vinfo_decref(vi, po);
#if ALL_CHECKS
        extra_assert(po->code == code1);
    }
#endif
    return result;
}

#define GENERIC_BINARY_HEADER                             \
    if (!compute_vinfo(v2, po) || !compute_vinfo(v1, po)) \
    return NULL

#define GENERIC_BINARY_HEADER_i \
    if (!compute_vinfo(v1, po)) \
    return NULL

#define GENERIC_BINARY_CT_CT(c_code)                                \
    if (is_compiletime(v1->source) && is_compiletime(v2->source)) { \
        long a = CompileTime_Get(v1->source)->value;                \
        long b = CompileTime_Get(v2->source)->value;                \
        long c = (c_code);                                          \
        return vinfo_new(CompileTime_New(c));                       \
    }

DEFINEFN
vinfo_t *
integer_add(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, bool ovf)
{
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v1->source)) {
        long a = CompileTime_Get(v1->source)->value;
        if (a == 0) {
            /* adding zero to v2 */
            vinfo_incref(v2);
            return v2;
        }
        if (is_compiletime(v2->source)) {
            long b = CompileTime_Get(v2->source)->value;
            long c = a + b;
            if (ovf && (c ^ a) < 0 && (c ^ b) < 0)
                return NULL; /* overflow */
            return vinfo_new(CompileTime_New(c));
        }
        if (!ovf)
            return bint_add_i(po, v2, a, false);
    }
    else if (is_compiletime(v2->source)) {
        long b = CompileTime_Get(v2->source)->value;
        if (b == 0) {
            /* adding zero to v1 */
            vinfo_incref(v1);
            return v1;
        }
        if (!ovf)
            return bint_add_i(po, v1, b, false);
    }
    return BINARY_INSTR_ADD(
        ovf, ovf && is_nonneg(v1->source) && is_nonneg(v2->source));
}

DEFINEFN
vinfo_t *
integer_add_i(PsycoObject *po, vinfo_t *v1, long value2, bool unsafe)
{
    if (value2 == 0) {
        /* adding zero to v1 */
        vinfo_incref(v1);
        return v1;
    }
    else {
        GENERIC_BINARY_HEADER_i;
        if (is_compiletime(v1->source)) {
            long c = CompileTime_Get(v1->source)->value + value2;
            return vinfo_new(CompileTime_New(c));
        }
        return bint_add_i(po, v1, value2, unsafe);
    }
}

DEFINEFN
vinfo_t *
integer_sub(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, bool ovf)
{
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v1->source)) {
        long a = CompileTime_Get(v1->source)->value;
        if (is_compiletime(v2->source)) {
            long b = CompileTime_Get(v2->source)->value;
            long c = a - b;
            if (ovf && (c ^ a) < 0 && (c ^ ~b) < 0)
                return NULL; /* overflow */
            return vinfo_new(CompileTime_New(c));
        }
    }
    else if (is_compiletime(v2->source)) {
        long b = CompileTime_Get(v2->source)->value;
        if (b == 0) {
            /* subtracting zero from v1 */
            vinfo_incref(v1);
            return v1;
        }
        if (!ovf)
            return bint_add_i(po, v1, -b, false);
    }
    return BINARY_INSTR_SUB(ovf, false);
}

DEFINEFN
vinfo_t *
integer_or(PsycoObject *po, vinfo_t *v1, vinfo_t *v2)
{
    GENERIC_BINARY_HEADER;
    GENERIC_BINARY_CT_CT(a | b);
    return BINARY_INSTR_OR(false,
                           is_nonneg(v1->source) && is_nonneg(v2->source));
}

DEFINEFN
vinfo_t *
integer_xor(PsycoObject *po, vinfo_t *v1, vinfo_t *v2)
{
    GENERIC_BINARY_HEADER;
    GENERIC_BINARY_CT_CT(a ^ b);
    return BINARY_INSTR_XOR(false,
                            is_nonneg(v1->source) && is_nonneg(v2->source));
}

DEFINEFN
vinfo_t *
integer_and(PsycoObject *po, vinfo_t *v1, vinfo_t *v2)
{
    GENERIC_BINARY_HEADER;
    GENERIC_BINARY_CT_CT(a & b);
    return BINARY_INSTR_AND(false,
                            is_nonneg(v1->source) || is_nonneg(v2->source));
}

static vinfo_t *
int_mul_i(PsycoObject *po, vinfo_t *v1, long value2, bool ovf)
{
    switch (value2) {
        case 0:
            return vinfo_new(CompileTime_New(0));
        case 1:
            vinfo_incref(v1);
            return v1;
    }
    if (((value2 - 1) & value2) == 0 && value2 >= 0 && !ovf) {
        /* value2 is a power of two */
        return bint_lshift_i(po, v1, intlog2(value2));
    }
    else {
        return bint_mul_i(po, v1, value2, ovf);
    }
}

DEFINEFN
vinfo_t *
integer_mul(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, bool ovf)
{
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v1->source)) {
        long a = CompileTime_Get(v1->source)->value;
        if (is_compiletime(v2->source)) {
            long b = CompileTime_Get(v2->source)->value;
            /* unlike Python, we use a function written in assembly
               to perform the product overflow checking */
            if (ovf && psyco_int_mul_ovf(a, b))
                return NULL; /* overflow */
            return vinfo_new(CompileTime_New(a * b));
        }
        return int_mul_i(po, v2, a, ovf);
    }
    else if (is_compiletime(v2->source)) {
        long b = CompileTime_Get(v2->source)->value;
        return int_mul_i(po, v1, b, ovf);
    }
    return BINARY_INSTR_MUL(
        ovf, ovf && is_rtnonneg(v1->source) && is_rtnonneg(v2->source));
}

DEFINEFN
vinfo_t *
integer_lshift(PsycoObject *po, vinfo_t *v1, vinfo_t *v2)
{
    condition_code_t cc;
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v2->source))
        return integer_lshift_i(po, v1, CompileTime_Get(v2->source)->value);

    cc = int_cmp_i(po, v2, LONG_BIT, Py_GE | COMPARE_UNSIGNED);
    if (cc == CC_ERROR)
        return NULL;

    if (runtime_condition_f(po, cc)) {
        cc = int_cmp_i(po, v2, 0, Py_LT);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc)) {
            PycException_SetString(po, PyExc_ValueError,
                                   LE_MSG_NEGATIVE_SHIFT);
            return NULL;
        }
        return vinfo_new(CompileTime_New(0));
    }
    return BINARY_INSTR_LSHIFT(false);
}

static vinfo_t *
integer_lshift_i(PsycoObject *po, vinfo_t *v1, long counter)
{
    GENERIC_BINARY_HEADER_i;
    if (0 < counter && counter < LONG_BIT) {
        if (is_compiletime(v1->source)) {
            long c = CompileTime_Get(v1->source)->value << counter;
            return vinfo_new(CompileTime_New(c));
        }
        else
            return bint_lshift_i(po, v1, counter);
    }
    else if (counter == 0) {
        vinfo_incref(v1);
        return v1;
    }
    else if (counter >= LONG_BIT)
        return vinfo_new(CompileTime_New(0));
    else {
        PycException_SetString(po, PyExc_ValueError, LE_MSG_NEGATIVE_SHIFT);
        return NULL;
    }
}

/* signed */
DEFINEFN
vinfo_t *
integer_rshift(PsycoObject *po, vinfo_t *v1, vinfo_t *v2)
{
    condition_code_t cc;
    GENERIC_BINARY_HEADER;
    if (is_compiletime(v2->source))
        return integer_rshift_i(po, v1, CompileTime_Get(v2->source)->value);

    cc = int_cmp_i(po, v2, LONG_BIT, Py_GE | COMPARE_UNSIGNED);
    if (cc == CC_ERROR)
        return NULL;

    if (runtime_condition_f(po, cc)) {
        cc = int_cmp_i(po, v2, 0, Py_LT);
        if (cc == CC_ERROR)
            return NULL;
        if (runtime_condition_f(po, cc)) {
            PycException_SetString(po, PyExc_ValueError,
                                   LE_MSG_NEGATIVE_SHIFT);
            return NULL;
        }
        return integer_rshift_i(po, v1, LONG_BIT - 1);
    }
    return BINARY_INSTR_RSHIFT(is_nonneg(v1->source));
}

/* signed */
DEFINEFN
vinfo_t *
integer_rshift_i(PsycoObject *po, vinfo_t *v1, long counter)
{
    GENERIC_BINARY_HEADER_i;
    if (counter >= LONG_BIT - 1) {
        if (is_nonneg(v1->source))
            return vinfo_new(CompileTime_New(0));
        counter = LONG_BIT - 1;
    }
    if (counter > 0) {
        if (is_compiletime(v1->source)) {
            long c = ((long)(CompileTime_Get(v1->source)->value)) >> counter;
            return vinfo_new(CompileTime_New(c));
        }
        else
            return bint_rshift_i(po, v1, counter);
    }
    else if (counter == 0) {
        vinfo_incref(v1);
        return v1;
    }
    else {
        PycException_SetString(po, PyExc_ValueError, LE_MSG_NEGATIVE_SHIFT);
        return NULL;
    }
}

DEFINEFN
vinfo_t *
integer_urshift_i(PsycoObject *po, vinfo_t *v1, long counter)
{
    GENERIC_BINARY_HEADER_i;
    if (0 < counter && counter < LONG_BIT) {
        if (is_compiletime(v1->source)) {
            long c = ((unsigned long)(CompileTime_Get(v1->source)->value)) >>
                     counter;
            return vinfo_new(CompileTime_New(c));
        }
        else
            return bint_urshift_i(po, v1, counter);
    }
    else if (counter == 0) {
        vinfo_incref(v1);
        return v1;
    }
    else if (counter >= LONG_BIT)
        return vinfo_new(CompileTime_New(0));
    else {
        PycException_SetString(po, PyExc_ValueError, LE_MSG_NEGATIVE_SHIFT);
        return NULL;
    }
}

DEFINEFN
vinfo_t *
integer_extend(PsycoObject *po, vinfo_t *v, int size, bool is_signed)
{
    vinfo_t *t, *r;
    int shift = 64 - 8 * size;
    if (size == 8) {
        vinfo_incref(v);
        return v;
    }
    t = integer_lshift_i(po, v, shift);
    if (t == NULL)
        return NULL;
    r = is_signed ? integer_rshift_i(po, t, shift)
                  : integer_urshift_i(po, t, shift);
    vinfo_decref(t, po);
    return r;
}

#define GENERIC_UNARY_HEADER    \
    if (!compute_vinfo(v1, po)) \
        return NULL;

#define GENERIC_UNARY_CT(c_code, ovf, c_ovf)         \
    if (is_compiletime(v1->source)) {                \
        long a = CompileTime_Get(v1->source)->value; \
        long c = (c_code);                           \
        if ((ovf) && (c_ovf))                        \
            return NULL;                             \
        return vinfo_new(CompileTime_New(c));        \
    }

DEFINEFN
vinfo_t *
integer_neg(PsycoObject *po, vinfo_t *v1, bool ovf)
{
    GENERIC_UNARY_HEADER;
    GENERIC_UNARY_CT(-a, ovf, c == (-LONG_MAX - 1));
    return UNARY_INSTR_NEG(ovf, false);
}

static condition_code_t
immediate_compare(long a, long b, int base_py_op)
{
    switch (base_py_op) {
        case Py_LT:
            return a < b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
        case Py_LE:
            return a <= b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
        case Py_EQ | COMPARE_UNSIGNED:
        case Py_EQ:
            return a == b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
        case Py_NE | COMPARE_UNSIGNED:
        case Py_NE:
            return a != b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
        case Py_GT:
            return a > b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;
        case Py_GE:
            return a >= b ? CC_ALWAYS_TRUE : CC_ALWAYS_FALSE;

        case Py_LT | COMPARE_UNSIGNED:
            return ((unsigned long)a) < ((unsigned long)b) ? CC_ALWAYS_TRUE
                                                           : CC_ALWAYS_FALSE;
        case Py_LE | COMPARE_UNSIGNED:
            return ((unsigned long)a) <= ((unsigned long)b) ? CC_ALWAYS_TRUE
                                                            : CC_ALWAYS_FALSE;
        case Py_GT | COMPARE_UNSIGNED:
            return ((unsigned long)a) > ((unsigned long)b) ? CC_ALWAYS_TRUE
                                                           : CC_ALWAYS_FALSE;
        case Py_GE | COMPARE_UNSIGNED:
            return ((unsigned long)a) >= ((unsigned long)b) ? CC_ALWAYS_TRUE
                                                            : CC_ALWAYS_FALSE;
        default:
            Py_FatalError("immediate_compare(): bad py_op");
            return CC_ERROR;
    }
}

static condition_code_t
int_cmp_i(PsycoObject *po, vinfo_t *rt1, long immed2, int py_op)
{
    int base_py_op = py_op & COMPARE_OP_MASK;
    extra_assert(is_runtime(rt1->source));
    /* detect easy cases */
    if (immed2 == 0) {
        if (is_rtnonneg(rt1->source)) /* if we know that rt1>=0 */
            switch (base_py_op) {
                case Py_LT: /* rt1 < 0 */
                    return CC_ALWAYS_FALSE;
                case Py_GE: /* rt1 >= 0 */
                    return CC_ALWAYS_TRUE;
                default:; /* pass */
            }
        switch (base_py_op) {
            case Py_LT | COMPARE_UNSIGNED: /* (unsigned) rt1 < 0 */
                return CC_ALWAYS_FALSE;
            case Py_GE | COMPARE_UNSIGNED: /* (unsigned) rt1 >= 0 */
                return CC_ALWAYS_TRUE;
            default:; /* pass */
        }
    }
    else if (immed2 < 0) {
        if (is_rtnonneg(rt1->source)) /* rt1>=0 && immed2<0 */
        {
            switch (base_py_op) {
                case Py_EQ:                    /* rt1 == immed2 */
                case Py_LT:                    /* rt1 <  immed2 */
                case Py_LE:                    /* rt1 <= immed2 */
                case Py_GT | COMPARE_UNSIGNED: /* (unsigned) rt1 >  immed2 */
                case Py_GE | COMPARE_UNSIGNED: /* (unsigned) rt1 >= immed2 */
                    return CC_ALWAYS_FALSE;
                case Py_NE:                    /* rt1 != immed2 */
                case Py_GE:                    /* rt1 >= immed2 */
                case Py_GT:                    /* rt1 >  immed2 */
                case Py_LE | COMPARE_UNSIGNED: /* (unsigned) rt1 <= immed2 */
                case Py_LT | COMPARE_UNSIGNED: /* (unsigned) rt1 <  immed2 */
                    return CC_ALWAYS_TRUE;
                default:; /* pass */
            }
        }
        if (immed2 == LONG_MIN) {
            switch (base_py_op) {
                case Py_LT: /* rt1 <  LONG_MIN */
                    return CC_ALWAYS_FALSE;
                case Py_GE: /* rt1 >= LONG_MIN */
                    return CC_ALWAYS_TRUE;
                case Py_EQ: /* rt1 == LONG_MIN */
                case Py_LE: /* rt1 <= LONG_MIN */
                    if (py_op & CHEAT_MAXINT)
                        return CC_ALWAYS_FALSE;
                    break;
                case Py_NE: /* rt1 != LONG_MIN */
                case Py_GT: /* rt1 >  LONG_MIN */
                    if (py_op & CHEAT_MAXINT)
                        return CC_ALWAYS_TRUE;
                    break;
                default:; /* pass */
            }
        }
    }
    else if (immed2 == LONG_MAX) {
        if (is_rtnonneg(rt1->source)) /* if we know that rt1>=0 */
        {
            switch (base_py_op) {
                case Py_GT | COMPARE_UNSIGNED: /* (unsigned) rt1 >  LONG_MAX */
                    return CC_ALWAYS_FALSE;
                case Py_LE | COMPARE_UNSIGNED: /* (unsigned) rt1 <= LONG_MAX */
                    return CC_ALWAYS_TRUE;
                case Py_GE | COMPARE_UNSIGNED: /* (unsigned) rt1 >= LONG_MAX */
                    if (py_op & CHEAT_MAXINT)
                        return CC_ALWAYS_FALSE;
                    break;
                case Py_LT | COMPARE_UNSIGNED: /* (unsigned) rt1 <  LONG_MAX */
                    if (py_op & CHEAT_MAXINT)
                        return CC_ALWAYS_TRUE;
                    break;
                default:; /* pass */
            }
        }
        switch (base_py_op) {
            case Py_LE: /* rt1 <= LONG_MAX */
                return CC_ALWAYS_TRUE;
            case Py_GT: /* rt1 >  LONG_MAX */
                return CC_ALWAYS_FALSE;
            case Py_EQ: /* rt1 == LONG_MAX */
            case Py_GE: /* rt1 >= LONG_MAX */
                if (py_op & CHEAT_MAXINT)
                    return CC_ALWAYS_FALSE;
                break;
            case Py_NE: /* rt1 != LONG_MAX */
            case Py_LT: /* rt1 <  LONG_MAX */
                if (py_op & CHEAT_MAXINT)
                    return CC_ALWAYS_TRUE;
                break;
            default:; /* pass */
        }
    }
    /* end of easy cases */
    return bint_cmp_i(po, base_py_op, rt1, immed2);
}

static const int inverted_py_op[8] = {
    /* Py_LT: */ Py_GT,
    /* Py_LE: */ Py_GE,
    /* Py_EQ: */ Py_EQ,
    /* Py_NE: */ Py_NE,
    /* Py_GT: */ Py_LT,
    /* Py_GE: */ Py_LE,
    /* (6)    */ -1,
    /* (7)    */ -1};

DEFINEFN
condition_code_t
integer_cmp(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, int py_op)
{
    int base_py_op = py_op & COMPARE_OP_MASK;

    if (vinfo_known_equal(v1, v2))
        goto same_source;

    if (!compute_vinfo(v1, po) || !compute_vinfo(v2, po))
        return CC_ERROR;

    if (vinfo_known_equal(v1, v2)) {
    same_source:
        /* comparing equal sources, signed or unsigned */
        switch (py_op & COMPARE_BASE_MASK) {
            case Py_LE:
            case Py_EQ:
            case Py_GE:
                return CC_ALWAYS_TRUE;
            default:
                return CC_ALWAYS_FALSE;
        }
    }
    if (is_compiletime(v1->source))
        if (is_compiletime(v2->source)) {
            long a = CompileTime_Get(v1->source)->value;
            long b = CompileTime_Get(v2->source)->value;
            return immediate_compare(a, b, base_py_op);
        }
        else {
            /* invert the two operands because (assumedly) the processor has
               only CMP xxx,immed and not CMP immed,xxx */
            py_op = inverted_py_op[py_op & COMPARE_BASE_MASK] |
                    (py_op & ~COMPARE_BASE_MASK);
            return int_cmp_i(po, v2, CompileTime_Get(v1->source)->value,
                             py_op);
        }
    else if (is_compiletime(v2->source)) {
        return int_cmp_i(po, v1, CompileTime_Get(v2->source)->value, py_op);
    }
    else {
        return BINARY_INSTR_CMP(base_py_op);
    }
}

DEFINEFN
condition_code_t
integer_cmp_i(PsycoObject *po, vinfo_t *v1, long value2, int py_op)
{
    /* a condition still in the flags is 0 or 1: compared with 0 it is the
       condition itself, as in integer_non_null(). Without this, testing a
       bool made by a comparison (plong_bool) wrote the flags into a
       register with SETcc and compared that again. */
    if (value2 == 0 && (py_op == Py_NE || py_op == Py_EQ)) {
        condition_code_t cc = psyco_vsource_cc(v1->source);
        if (cc != CC_ALWAYS_FALSE)
            return py_op == Py_NE ? cc : INVERT_CC(cc);
    }
    if (!compute_vinfo(v1, po))
        return CC_ERROR;

    if (is_compiletime(v1->source)) {
        long a = CompileTime_Get(v1->source)->value;
        return immediate_compare(a, value2, py_op);
    }
    else
        return int_cmp_i(po, v1, value2, py_op);
}

INITIALIZATIONFN
void
psyco_codegen_init(void)
{
    int i;
    for (i = 0; i < CC_TOTAL; i++) {
        /* the condition codes cannot be passed across function calls */
        INIT_SVIRTUAL_NOCALL(cc_functions_table[i], generic_computed_cc, 0);
    }

    psyco_nonfixed_promotion.header.compute_fn = &computed_promotion;
    psyco_nonfixed_promotion.pflags = 0;

    psyco_nonfixed_pyobj_promotion.header.compute_fn = &computed_promotion;
    psyco_nonfixed_pyobj_promotion.pflags = PFlagPyObj;

    psyco_nonfixed_promotion_mega.header.compute_fn = &computed_promotion;
    psyco_nonfixed_promotion_mega.pflags = PFlagMegamorphic;

    psyco_nonfixed_pyobj_promotion_mega.header.compute_fn =
        &computed_promotion;
    psyco_nonfixed_pyobj_promotion_mega.pflags = PFlagPyObj | PFlagMegamorphic;

    psyco_static_type_promotion.header.compute_fn = &computed_promotion;
    psyco_static_type_promotion.pflags =
        PFlagPyObj | PFlagMegamorphic | PFlagStaticType;

    psyco_interp_pyobj_promotion.header.compute_fn = &computed_promotion;
    psyco_interp_pyobj_promotion.pflags =
        PFlagPyObj | PFlagMegamorphic | PFlagInterpret;

    psyco_fused_pyobj_promotion.header.compute_fn = &computed_promotion;
    psyco_fused_pyobj_promotion.pflags = PFlagPyObj | PFlagFused;

    psyco_layout_promotion.header.compute_fn = &computed_promotion;
    psyco_layout_promotion.pflags = PFlagMegamorphic | PFlagLayout;
}
