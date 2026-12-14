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
#include "bytecode.h"

static void
psyco_note_call_site(PsycoObject *po, int lasti, bool python);

static vinfo_t *
integer_lshift_i(PsycoObject *po, vinfo_t *v1, long counter);

/*** The processor-independent part of the code generator. ***/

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

static const int inverted_py_op[8];

/*****************************************************************/
/***   facts from comparisons                                  ***/

/* A run-time comparison of ints and the branch on it tell the path that
   goes on how the operands compare. They are part of the state: a block's
   snapshot keeps the facts about the values it holds, and a block compiled
   with facts is entered only by a state that has them all
   (dispatcher.c, "facts"). So 'while i < n: c = s[i]; ... i += 1' with
   n = len(s) needs no bounds check for s[i] and no overflow check for
   i + 1, also where the test is at the bottom of the loop. A fact names
   its values by address and serial and never reads them, as they may
   have died since. */

static void
fact_add(PsycoObject *po, int kind, vinfo_t *lo, unsigned int lo_serial,
         vinfo_t *hi, unsigned int hi_serial, long bound)
{
    struct le_fact_s *f = &po->facts[po->facts_next];
    po->facts_next = (po->facts_next + 1) % LE_FACTS;
    f->kind = (char)kind;
    f->lo = lo;
    f->lo_serial = lo_serial;
    f->hi = hi;
    f->hi_serial = hi_serial;
    f->bound = bound;
}

/* lo < hi says lo < LONG_MAX too */
DEFINEFN bool
psyco_fact_known(PsycoObject *po, int kind, vinfo_t *lo, vinfo_t *hi,
                 long bound)
{
    int i;
    for (i = 0; i < LE_FACTS; i++) {
        struct le_fact_s *f = &po->facts[i];
        if (f->kind == 0 || f->lo != lo || f->lo_serial != lo->serial)
            continue;
        if (kind == LE_FACT_LT ? f->kind == LE_FACT_LT && f->hi == hi &&
                                     f->hi_serial == hi->serial
            : kind == LE_FACT_BELOW
                ? (f->kind == LE_FACT_BELOW && f->bound <= bound) ||
                      (f->kind == LE_FACT_LT && bound == LONG_MAX)
                : f->kind == kind)
            return true;
    }
    return false;
}

static bool
fact_known(PsycoObject *po, int kind, vinfo_t *lo, vinfo_t *hi)
{
    return psyco_fact_known(po, kind, lo, hi, LONG_MAX);
}

/* the sign a fact gave the live run-time 'v', put in its source */
static void
fact_sign(PsycoObject *po, vinfo_t *v)
{
    if (is_runtime(v->source) && !is_rtnonneg(v->source) &&
        fact_known(po, LE_FACT_NONNEG, v, NULL))
        assert_nonneg(v);
}

/* the comparison just emitted, whose result is 'cc' */
static condition_code_t
compared_note(PsycoObject *po, vinfo_t *a, vinfo_t *b, long immed, int op,
              condition_code_t cc)
{
    struct le_compared_s *c = &po->compared;
    if ((int)cc >= CC_TOTAL) {
        c->at = NULL;
        return cc;
    }
    c->at = po->code;
    c->a = a;
    c->a_serial = a->serial;
    c->b = b;
    c->b_serial = b != NULL ? b->serial : 0;
    /* an unsigned comparison is a signed one where b is known >= 0 */
    c->immed = b == NULL || is_nonneg(b->source) ? immed : -1;
    c->op = op;
    c->cc = cc;
    return cc;
}

static const int negated_py_op[6] = {
    /* Py_LT: */ Py_GE,
    /* Py_LE: */ Py_GT,
    /* Py_EQ: */ Py_NE,
    /* Py_NE: */ Py_EQ,
    /* Py_GT: */ Py_LE,
    /* Py_GE: */ Py_LT};

/* 'cc_known_true' holds on this path: if the flags are still the last
   comparison's, what it showed */
static void
compared_learn(PsycoObject *po, condition_code_t cc_known_true)
{
    struct le_compared_s *c = &po->compared;
    int base;
    bool is_unsigned;
    if (c->at == NULL || c->at != po->code)
        return;
    c->at = NULL;
    base = c->op & COMPARE_BASE_MASK;
    if (base > Py_GE)
        return;
    if (cc_known_true == INVERT_CC(c->cc))
        base = negated_py_op[base];
    else if (cc_known_true != c->cc)
        return;
    is_unsigned = (c->op & COMPARE_UNSIGNED) != 0;
    if (c->b == NULL) {
        long k = c->immed;
        if (is_unsigned) {
            /* a <u k for k >= 0: 0 <= a < k */
            if (k > 0 && (base == Py_LT || (base == Py_LE && k < LONG_MAX))) {
                fact_add(po, LE_FACT_NONNEG, c->a, c->a_serial, NULL, 0, 0);
                fact_add(po, LE_FACT_BELOW, c->a, c->a_serial, NULL, 0,
                         base == Py_LT ? k : k + 1);
            }
            return;
        }
        if ((base == Py_GE && k >= 0) || (base == Py_GT && k >= -1))
            fact_add(po, LE_FACT_NONNEG, c->a, c->a_serial, NULL, 0, 0);
        else if (base == Py_LT || (base == Py_LE && k < LONG_MAX))
            fact_add(po, LE_FACT_BELOW, c->a, c->a_serial, NULL, 0,
                     base == Py_LT ? k : k + 1);
        return;
    }
    if (base == Py_LT) {
        /* unsigned, only where b >= 0: then 0 <= a too */
        if (is_unsigned && c->immed < 0)
            return;
        if (is_unsigned)
            fact_add(po, LE_FACT_NONNEG, c->a, c->a_serial, NULL, 0, 0);
        fact_add(po, LE_FACT_LT, c->a, c->a_serial, c->b, c->b_serial, 0);
    }
    else if (base == Py_GT && !is_unsigned)
        fact_add(po, LE_FACT_LT, c->b, c->b_serial, c->a, c->a_serial, 0);
}

/* v1 base_py_op v2 for run-time v1 and v2, where facts tell; else
   CC_ERROR */
static condition_code_t
facts_compare(PsycoObject *po, vinfo_t *v1, vinfo_t *v2, int base_py_op)
{
    bool lt12, lt21;
    fact_sign(po, v1);
    fact_sign(po, v2);
    lt12 = fact_known(po, LE_FACT_LT, v1, v2);
    lt21 = !lt12 && fact_known(po, LE_FACT_LT, v2, v1);
    /* unsigned, the smaller must be >= 0 */
    if ((base_py_op & COMPARE_UNSIGNED) &&
        ((lt12 && !is_nonneg(v1->source)) || (lt21 && !is_nonneg(v2->source))))
        return CC_ERROR;
    if (lt21)
        base_py_op = inverted_py_op[base_py_op & COMPARE_BASE_MASK];
    else if (!lt12)
        return CC_ERROR;
    switch (base_py_op & COMPARE_BASE_MASK) {
        case Py_LT:
        case Py_LE:
        case Py_NE:
            return CC_ALWAYS_TRUE;
        default:
            return CC_ALWAYS_FALSE;
    }
}

DEFINEFN
void
psyco_resolved_cc(PsycoObject *po, condition_code_t cc_known_true)
{
    compared_learn(po, cc_known_true);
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
    /* Python may read the thread's handled exception */
    if (po->pr.handled && !(flags & CfNoPython) &&
        !PsycoException_MakeHandled(po))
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
       frame's other instances stay as they are across the call, virtual or
       compact, as across a compiled call (PsycoInstance_Crossing): no real
       object refers to one, so the call can reach them only through the
       call's record (pobject.c:direct_compute_compact,
       direct_compute_instance); a block made real there is taken up at
       the frame's next head check. What the frame borrows is owned first,
       as the call may drop its lender. */
    /* a C call may change a real list a borrowed item was read from */
    if (flags & CfNoPython)
        PsycoList_OwnItems(po);
    if (po->pr.instances && !(flags & CfNoPython)) {
        int held = PsycoInstance_Crossing(po, &po->vlocals);
        if (!PsycoCompact_OwnBorrowed(po, NULL))
            return NULL;
        if (!held)
            po->pr.instances = 0;
        held_compact = (held & LE_CROSSING_COMPACT) != 0;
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
           slots now, where the call's record finds them */
        BEGIN_CODE
        code = psyco_xmm_store(po, code);
        END_CODE
        if (!(flags & CfNoPython))
            po->pr.python_call = 1;
        /* any call may change a class: some that run no Python code
           free objects, whose finalisers can, or start a collection */
        LE_TYPES_MAY_CHANGE(po);
        /* a call that runs no Python is noted only where it walks or a
           collection can run in it, and with no store: its return address
           finds it */
        if ((!(flags & CfNoPython) || (flags & CfWalks) ||
             LE_GC_IN_ALLOCATION) &&
            !po->pr.return_tagged) {
            /* what the frame owns only through the call's arguments (a
               tuple of arguments made for it) is in its record */
            po->call_nowned = 0;
            for (i = 0; i < count; i++)
                if (argtags[i] == 'v' &&
                    po->call_nowned < (int)(sizeof po->call_owned /
                                            sizeof po->call_owned[0]) &&
                    has_rtref(((vinfo_t *)raw_args[i])->source))
                    po->call_owned[(int)po->call_nowned++] =
                        (vinfo_t *)raw_args[i];
            psyco_note_call_site(po,
                                 po->pr.call_site
                                     ? po->pr.call_site - 1
                                     : po->pr.next_instr & ~NEXT_INSTR_POP,
                                 !(flags & CfNoPython));
            po->call_nowned = 0;
        }
        vresult = run_time_call(po, c_function, vtarget, flags, count, argtags,
                                args, totalstackspace);
        po->pr.call_noted = 0;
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

/* How ceval goes on with one level of the frame being compiled if a call
   hands it over (frames.c:le_hand_off_thread), for the record's level
   (le_record_frame_t): with LE_TAKEOVER_AFTER the call is the
   instruction's own, whose last unit is at 'at', and its result goes on
   the first 'stacktop' stack items; with LE_TAKEOVER_AGAIN ceval runs the
   instruction at 'at' with the whole stack; LE_TAKEOVER_NONE where it
   can't. */
typedef struct {
    int takeover, stacktop, at;
#if !LE_HAS_EXCEPTION_TABLE
    int nblocks;
    int *blocks;
#endif
} resume_level_t;

/* whether no item on level 'level''s stack is one only compiled code can
   make real (psyco_level_resumable): a pseudo-exception tuple */
static bool
level_stack_resumable(PsycoObject *po, int level)
{
    PyCodeObject *co = psyco_level_code(po, level);
    vinfo_t **locals = psyco_level_vlocals(po, level) + INDEX_LOC_LOCALS_PLUS;
    int count = psyco_level_vlocals_count(po, level) - INDEX_LOC_LOCALS_PLUS;
    int i, stack_base = count - co->co_stacksize;
    if (stack_base < le_code_nlocalsplus(co))
        stack_base = le_code_nlocalsplus(co);
    for (i = stack_base; i < count && locals[i] != NULL; i++)
        if (is_pseudo_exception_tuple(locals[i]))
            return false;
    return true;
}

static int
level_stack(PsycoObject *po, int level, int *nstack);

/* how level 'level' of the frame being compiled runs, if it is a
   generator's code: GENEXPR_BODY, GENEXPR_DIRECT or GENEXPR_INLINED */
static long
level_gen_mode(PsycoObject *po, int level)
{
    PyCodeObject *co = psyco_level_code(po, level);
    return CompileTime_Get(
               psyco_level_vlocals(po, level)[GENEXPR_SLOT_MODE(co)]->source)
        ->value;
}

/* whether level 'level' of the frame being compiled is a generator's
   code that can go on in ceval after a call in its generator, made real
   if it isn't yet (Python/frames.c:le_handoff_returned): a body on its
   tiny stack (generators.h) or a coroutine's body run as a call, the
   machine frame's own level, or one compiled into its consumer's loop,
   inlined; with no handler's lasti on its stack, where only an object
   can be */
static bool
body_resumable(PsycoObject *po, int level)
{
    long mode = level_gen_mode(po, level);
    if (level == 0 ? mode != GENEXPR_BODY && mode != GENEXPR_DIRECT
                   : mode != GENEXPR_INLINED)
        return false;
#if LE_HAS_TAGGED_LASTI
    {
        vinfo_t **locals =
            psyco_level_vlocals(po, level) + INDEX_LOC_LOCALS_PLUS;
        int i, nstack, base = level_stack(po, level, &nstack);
        for (i = 0; i < nstack; i++)
            if (psyco_is_offset_int(locals[base + i]))
                return false;
    }
#endif
    return true;
}

/* whether level 'level' + 1 of the frame being compiled is a generator
   compiled into the loop of level 'level', which steps it */
static bool
level_steps_gen(PsycoObject *po, int level)
{
    return level < po->pr.inline_depth &&
           (psyco_level_code(po, level + 1)->co_flags & LE_BODY_FLAGS) &&
           level_gen_mode(po, level + 1) == GENEXPR_INLINED;
}

/* whether level 'level' of the frame being compiled can be handed to
   ceval at a call: a generator's code only as body_resumable says, and
   not with a pseudo-exception tuple on its stack */
DEFINEFN bool
psyco_level_resumable(PsycoObject *po, int level)
{
    PyCodeObject *co = psyco_level_code(po, level);
    if ((co->co_flags & LE_BODY_FLAGS) && !body_resumable(po, level))
        return false;
    return level_stack_resumable(po, level);
}

DEFINEFN bool
psyco_resumable(PsycoObject *po)
{
    return psyco_level_resumable(po, po->pr.inline_depth);
}

/* level 'level''s blocks into 'l', for ceval to go on with */
static void
resume_blocks(PsycoObject *po, int level, resume_level_t *l)
{
#if !LE_HAS_EXCEPTION_TABLE
    int i, from = level == 0 ? 0 : po->pr.block_bases[level - 1];
    int to = level == po->pr.inline_depth ? po->pr.iblock
                                          : po->pr.block_bases[level];
    l->nblocks = to - from;
    if (l->nblocks <= 0) {
        l->nblocks = 0;
        return;
    }
    l->blocks = le_piece_alloc(3 * l->nblocks * sizeof(int));
    for (i = 0; i < l->nblocks; i++) {
        l->blocks[3 * i] = po->pr.blockstack[from + i].b_type;
        l->blocks[3 * i + 1] = po->pr.blockstack[from + i].b_handler;
        l->blocks[3 * i + 2] = po->pr.blockstack[from + i].b_level;
    }
#else
    (void)po;
    (void)level;
    (void)l;
#endif
}

struct owned_walk {
    vinfo_t **seen;
    int n, size;
    const long *reg_pos; /* as record_build's */
    /* those seen inside a compact instance or a link
       (frames.c:owned_collect) */
    vinfo_t **seen_inside;
    int n_inside, size_inside;
};

static bool
record_gives(vinfo_t *vi, const long *reg_pos, int level);

/* whether the record gives every reference the frame owns in 'vi' and
   its fields (record_gives); outside a compact instance ('inside' false),
   a compact instance's or a link's block owned, not borrowed (a block
   made real lets go of the blocks it links to) */
static bool
owned_walk(struct owned_walk *w, vinfo_t *vi, bool inside)
{
    vinfo_t ***seen = inside ? &w->seen_inside : &w->seen;
    int *n = inside ? &w->n_inside : &w->n;
    int i;
    vinfo_t *b = NULL;
    if (vi == NULL)
        return true;
    for (i = 0; i < *n; i++)
        if ((*seen)[i] == vi)
            return true;
    if (le_grow(seen, inside ? &w->size_inside : &w->size, *n + 1, 32,
                sizeof **seen) < 0)
        return false;
    (*seen)[(*n)++] = vi;
    /* a compact instance's or a link's block may be the word being
       dropped, already gone from it as it is made real */
    if (is_virtualtime(vi->source) &&
        (PsycoInstance_IsCompact(vi) || PsycoCompact_IsLink(vi))) {
        /* its block, which the hand-off reads as its real object */
        b = psyco_block_word(vi);
        if (b != NULL && has_rtref(b->source)) {
            if (!owned_walk(w, b, inside))
                return false;
        }
        /* or one its caller gave it, the caller's, which ceval's frame
           takes a reference to as it is made real */
        else if (!inside && !(b != NULL && is_runtime(b->source) &&
                              PsycoCompact_Given(vi)))
            return false;
        /* its fields may hold words read from its block that the frame
           owns */
        inside = true;
    }
    else if (is_runtime(vi->source) && has_rtref(vi->source) &&
             !record_gives(vi, w->reg_pos, 0))
        return false;
    if (vi->array != NULL)
        for (i = 0; i < vi->array->count; i++)
            if (vi->array->items[i] != b &&
                !owned_walk(w, vi->array->items[i], inside))
                return false;
    return true;
}

/* whether every reference the frame being compiled owns can be found
   from its record */
static bool
resume_owned(PsycoObject *po, const long *reg_pos)
{
    struct owned_walk w = {NULL, 0, 0, reg_pos, NULL, 0, 0};
    int i;
    bool ok = true;
    for (i = 0; i < po->vlocals.count && ok; i++)
        ok = owned_walk(&w, po->vlocals.items[i], false);
    PyMem_Free(w.seen);
    PyMem_Free(w.seen_inside);
    return ok;
}

/* whether a record gives 'vi' as far as ceval needs it: a run-time value
   from its stack slot, or its register where the call pushed it
   (reg_pos) or, with none, stored first (record_spill); a virtual one
   computed from its items (direct_compute_fn), up to a few levels deep */
static bool
record_gives(vinfo_t *vi, const long *reg_pos, int level)
{
    int i;
    reg_t rg;
    if (vi == NULL || vi->refcount == 0)
        return true;
    switch (gettime(vi->source)) {
        case RunTime:
            if (getstack(vi->source) != RUNTIME_STACK_NONE)
                return true;
            rg = getreg(vi->source);
            if (rg == REG_NONE)
                return false;
            return reg_pos != NULL ? reg_pos[rg] != RUNTIME_STACK_NONE
                                   : !REG_IS_XMM(rg);
        case CompileTime:
            return true;
        default:
            /* read from the frame (pycompiler.c:direct_compute_frame_word) */
            if (psyco_frame_word_index(vi) >= 0)
                return true;
            /* a generator, pending or compiled into its loop, is made from
               its items, and given to a caller that shares it through its
               word (frames.c:words_given); not a coroutine running as its
               await's call, nor one whose yielded value its loop hasn't
               taken yet */
            if ((PsycoGenexpr_Check(vi) && PsycoGenexpr_RunsAsCall(vi)) ||
                (PsycoInlineGen_Check(vi) &&
                 vi->array->items[iINLGEN_RESULT] != NULL))
                return false;
            if (VirtualTime_Get(vi->source)->direct_compute_fn == NULL ||
                level > 3)
                return false;
            /* generators compiled into each other nest no deeper than
               their frames are inlined: only what they hold counts */
            if (!PsycoInlineGen_Check(vi))
                level++;
            for (i = 0; i < vi->array->count; i++)
                if (!record_gives(vi->array->items[i], reg_pos, level))
                    return false;
            return true;
    }
}

DEFINEFN bool
psyco_record_gives(vinfo_t *vi)
{
    return record_gives(vi, NULL, 0);
}

/* where level 'level''s value stack starts in its locals, and in *nstack
   how many items it has */
static int
level_stack(PsycoObject *po, int level, int *nstack)
{
    PyCodeObject *co = psyco_level_code(po, level);
    vinfo_t **locals = psyco_level_vlocals(po, level) + INDEX_LOC_LOCALS_PLUS;
    int count = psyco_level_vlocals_count(po, level) - INDEX_LOC_LOCALS_PLUS;
    /* the value stack is the last co_stacksize words, its items up to the
       first NULL (pycompiler.c:pyc_data_build); the compiler's own words
       are between it and the locals */
    int stack_base = count - co->co_stacksize;
    if (stack_base < le_code_nlocalsplus(co))
        stack_base = le_code_nlocalsplus(co);
    for (*nstack = 0; stack_base + *nstack < count; (*nstack)++)
        if (locals[stack_base + *nstack] == NULL)
            break;
    return stack_base;
}

/* whether the record gives every local of level 'level' and the first
   'kept' items of its stack */
static bool
level_gives(PsycoObject *po, int level, const long *reg_pos, int kept)
{
    vinfo_t **locals = psyco_level_vlocals(po, level) + INDEX_LOC_LOCALS_PLUS;
    int i, nstack, n = le_code_nlocalsplus(psyco_level_code(po, level));
    int stack_base = level_stack(po, level, &nstack);
    for (i = 0; i < n; i++)
        if (!record_gives(locals[i], reg_pos, 0))
            return false;
    for (i = 0; i < kept; i++)
        if (locals[stack_base + i] == NULL ||
            !record_gives(locals[stack_base + i], reg_pos, 0))
            return false;
    return true;
}

/* level 'level', below the innermost, waits in the call of the level
   inlined in it, which its instruction's own: ceval goes on after that
   instruction with the inlined frame's result */
static bool
resume_level_after(PsycoObject *po, int level, const long *reg_pos,
                   resume_level_t *l)
{
    vinfo_t **rec = psyco_level_record(po, level + 1);
    vinfo_t *cont = rec[LOC_INLINE_CONT];
    long tail, step;
    int kept, nstack, at, kind;
    PyCodeObject *co;
    if (cont == NULL || !psyco_level_resumable(po, level))
        return false;
    if (level_steps_gen(po, level)) {
        /* it waits in the step of the generator inside, with its whole
           stack, the generator made real there among it */
        level_stack(po, level, &nstack);
        if (!level_gives(po, level, reg_pos, nstack))
            return false;
        l->takeover = LE_TAKEOVER_STEP;
        l->stacktop = nstack;
        l->at = psyco_call_lasti(
            psyco_level_code(po, level),
            (int)CompileTime_Get(rec[LOC_INLINE_NEXT_INSTR]->source)->value);
        resume_blocks(po, level, l);
        return true;
    }
    tail = CompileTime_Get(cont->array->items[LE_CONT_TAIL]->source)->value;
    step = CompileTime_Get(cont->array->items[LE_CONT_STEP]->source)->value;
    co = psyco_level_code(po, level);
    at = (int)CompileTime_Get(rec[LOC_INLINE_NEXT_INSTR]->source)->value;
    kind = le_cont_kind(le_instr(le_code(co), at).op);
    level_stack(po, level, &nstack);
    kept = nstack - (int)(tail & LE_INLINE_CONT_POPS);
    if (step != 0 || !(tail & LE_INLINE_CONT_RETURNS) ||
        kind == LE_CONT_KIND_ITER || kind == LE_CONT_KIND_AGAIN || kept < 0 ||
        !level_gives(po, level, reg_pos, kept))
        return false;
    l->takeover = LE_TAKEOVER_AFTER;
    l->stacktop = kept;
    l->at = psyco_call_lasti(co, at);
    resume_blocks(po, level, l);
    return true;
}

/* the innermost level: true if it can go on in ceval after the call (or
   before the eval breaker's), which is then the instruction's own, or
   after the free that ends the instruction */
static bool
resume_innermost(PsycoObject *po, const long *reg_pos, resume_level_t *l)
{
    int d = po->pr.inline_depth, nstack;
    level_stack(po, d, &nstack);
    if (po->pr.free_ends) {
        if (!psyco_resumable(po) || !level_gives(po, d, reg_pos, nstack))
            return false;
        l->takeover = LE_TAKEOVER_FREED;
        l->at = psyco_call_lasti(po->pr.co, po->pr.next_instr);
        l->stacktop = nstack;
        resume_blocks(po, d, l);
        return true;
    }
    if (po->pr.breaker_at) {
        if (!psyco_resumable(po) || !level_gives(po, d, reg_pos, nstack))
            return false;
        l->takeover = LE_TAKEOVER_AGAIN;
        l->at = po->pr.breaker_at - 1;
        l->stacktop = nstack;
        resume_blocks(po, d, l);
        return true;
    }
    if (po->pr.main_call != d + 1)
        return false;
    po->pr.main_call = 0;
    if (po->pr.main_call_kept < 0 || po->pr.main_call_kept > nstack ||
        !psyco_resumable(po) ||
        !level_gives(po, d, reg_pos, po->pr.main_call_kept))
        return false;
    l->takeover = LE_TAKEOVER_AFTER;
    l->stacktop = po->pr.main_call_kept;
    l->at = psyco_call_lasti(po->pr.co, po->pr.next_instr & ~NEXT_INSTR_POP);
    resume_blocks(po, d, l);
    return true;
}

/* How ceval goes on with each level (0 to inline_depth) if the call about
   to be emitted, which may run Python, hands the frame over: after the
   call instruction being compiled where this is its own call
   (pr.main_call), or before the instruction an eval_breaker test is for
   (pr.breaker_at), and every level out from the innermost after its call
   of the next in; or none does. reg_pos as record_build's. */
static void
resume_mark(PsycoObject *po, const long *reg_pos, resume_level_t *levels)
{
    int k, d = po->pr.inline_depth;
    if (!resume_innermost(po, reg_pos, &levels[d]))
        return;
    for (k = d - 1; k >= 0; k--)
        if (!resume_level_after(po, k, reg_pos, &levels[k]))
            break;
    if (k >= 0 || !resume_owned(po, reg_pos))
        for (k = 0; k <= d; k++) levels[k].takeover = LE_TAKEOVER_NONE;
}

/* the record of the C call about to be emitted, at 'lasti'; where
   'python', the call can run Python, and a hand-off is marked for it.
   reg_pos as record_build's. Nothing is emitted. */
static bool
call_record_new(PsycoObject *po, bool site, bool resume, int lasti,
                const long *reg_pos);

static void
note_call_site(PsycoObject *po, int lasti, bool python, const long *reg_pos)
{
    if (lasti < 0)
        return;
    po->pr.call_noted = 1;
    call_record_new(po, false, python, lasti, reg_pos);
}

/* the record of the C call about to be emitted, at 'lasti' */
static void
psyco_note_call_site(PsycoObject *po, int lasti, bool python)
{
    note_call_site(po, lasti, python, NULL);
}

/* the record of a glue's call, which may run Python and is no
   instruction's own */
static void
note_glue(PsycoObject *po, const long *reg_pos)
{
    char main_call;
    if (po->pr.return_tagged)
        return;
    main_call = po->pr.main_call;
    po->pr.main_call = 0;
    note_call_site(po,
                   po->pr.call_site ? po->pr.call_site - 1
                                    : po->pr.next_instr & ~NEXT_INSTR_POP,
                   true, reg_pos);
    po->pr.main_call = main_call;
}

DEFINEFN
void
psyco_note_free(PsycoObject *po, const long *reg_pos)
{
    /* what the frame borrowed is owned before the decref
       (x64/ipyencoding.h:decref_may_run_python): a reader making a block
       real lets go of what it links to */
    extra_assert(!PsycoCompact_AnyBorrowed(po));
    note_glue(po, reg_pos);
    /* the instruction's last thing is one free */
    po->pr.free_ends = 0;
}

DEFINEFN
void
psyco_note_glue_call(PsycoObject *po, const long *reg_pos)
{
    char free_ends = po->pr.free_ends;
    po->pr.free_ends = 0;
    note_glue(po, reg_pos);
    po->pr.free_ends = free_ends;
}

static __attribute__((noinline)) void
record_spill_reg(PsycoObject *po, vinfo_t *vi, reg_t rg)
{
    BEGIN_CODE
    SAVE_REG_VINFO(vi, rg);
    END_CODE
}

/* The frozen form of po's vlocals for a record (frames.h:le_call_record_t):
   each run-time value's source is, for the freeze only, its offset from
   the stack pointer now ('depth' less its position), where it is: a
   register's where the call pushed it (reg_pos, as record_build's)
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
            record_spill_reg(po, vi, rg);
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
    int i, n = po->vlocals.count;
    if (po->call_callee != NULL || po->call_nowned > 0) {
        /* the values, then the callee's function, then the arguments the
           frame owns */
        a = array_new(n + (po->call_callee != NULL) + po->call_nowned);
        memcpy(a->items, po->vlocals.items, n * sizeof(vinfo_t *));
        if (po->call_callee != NULL)
            a->items[n++] = po->call_callee;
        for (i = 0; i < po->call_nowned; i++)
            a->items[n++] = po->call_owned[i];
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
   ceval's way on from 'l' */
static void
record_level(PsycoObject *po, le_record_frame_t *rl, int k, int lasti,
             const resume_level_t *l)
{
    rl->f_code = psyco_level_code(po, k);
    rl->f_lasti = l->takeover != LE_TAKEOVER_NONE ? l->at : lasti;
    rl->stacktop = l->stacktop;
    rl->takeover = l->takeover;
#if !LE_HAS_EXCEPTION_TABLE
    rl->nblocks = l->nblocks;
    rl->blocks = l->blocks;
#endif
}

/* the record of po's frame now, as a call's (psyco_call_record_new); in
   the code with room for a return site before it if 'site', or on the
   heap if 'on_heap' (a compile stub's, psyco_stub_record); NULL while
   respawning. With 'levels', ceval's way on with each level if the call
   hands the frame over. A run-time value only in a register is found
   with reg_pos at the position its register is pushed at for this call
   (psyco_call_psyco); with none, stored now. */
static le_call_record_t *
record_build(PsycoObject *po, const resume_level_t *levels, bool site,
             bool on_heap, int lasti, const long *reg_pos)
{
    le_call_record_t *r;
    char *at;
    int k, d = po->pr.inline_depth;
    int count = po->pr.co != NULL ? d + 1 : 0;
    size_t before = site ? sizeof(le_return_site_t) : 0;
    size_t size = LE_RECORD_SIZE(count > 0 ? count : 1) + before;
    static const resume_level_t none = {LE_TAKEOVER_NONE};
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
    r = (le_call_record_t *)(at + before);
    r->co = psyco_level_code(po, 0);
    r->lasti = lasti;
    r->count = count;
    r->callee = false;
    r->owned = 0;
    r->body_above = 0;
    r->site = site;
    r->coro = po->call_coro;
    r->await_pause = false;
    r->yield_from = false;
    r->cont_from = NULL;
    r->cont_cnt = 0;
    r->cont_code = NULL;
    if (count == 0)
        return r;
    /* newest first: level d at 'lasti', each out from it where it calls
       the next in */
    for (k = d; k >= 0; k--) {
        int at_k =
            k == d
                ? lasti
                : psyco_call_lasti(
                      psyco_level_code(po, k),
                      (int)CompileTime_Get(
                          psyco_level_record(po, k + 1)[LOC_INLINE_NEXT_INSTR]
                              ->source)
                          ->value);
        record_level(po, &r->frame[d - k], k, at_k,
                     levels != NULL ? &levels[k] : &none);
        if (k == 0)
            r->lasti = at_k;
    }
    r->frozen = on_heap ? psyco_freeze_end_heap((void **)r - 1)
                        : psyco_freeze_end(po->code);
    r->callee = po->call_callee != NULL;
    r->owned = po->call_nowned;
    /* the stack pointer is f.depth's (record_freeze), and the frame base
       is above it */
    r->below = RECORD_SKEW + (int)FRAME_BASE_OFFSET();
    return r;
}

/* as psyco_call_record_new; true if, with 'resume', ceval can go on with
   the machine frame's level if the call hands it over */
static bool
call_record_new(PsycoObject *po, bool site, bool resume, int lasti,
                const long *reg_pos)
{
    resume_level_t levels[LE_INLINE_DEPTH + 1];
    int k;
    if (resume) {
        for (k = 0; k <= po->pr.inline_depth; k++) {
            memset(&levels[k], 0, sizeof levels[k]);
            levels[k].takeover = LE_TAKEOVER_NONE;
        }
        resume_mark(po, reg_pos, levels);
    }
    po->call_record = NULL;
    po->call_record =
        record_build(po, resume ? levels : NULL, site, false, lasti, reg_pos);
    return resume && levels[0].takeover != LE_TAKEOVER_NONE;
}

DEFINEFN bool
psyco_takes_over_at(PsycoObject *po, int at)
{
    resume_level_t levels[LE_INLINE_DEPTH + 1];
    /* every register given: the call's record keeps each it needs */
    long reg_pos[REG_TOTAL];
    int k, breaker_at = po->pr.breaker_at;
    for (k = 0; k < REG_TOTAL; k++) reg_pos[k] = RUNTIME_STACK_NONE + 1;
    for (k = 0; k <= po->pr.inline_depth; k++) {
        memset(&levels[k], 0, sizeof levels[k]);
        levels[k].takeover = LE_TAKEOVER_NONE;
    }
    po->pr.breaker_at = at + 1;
    resume_mark(po, reg_pos, levels);
    po->pr.breaker_at = breaker_at;
    return levels[0].takeover != LE_TAKEOVER_NONE;
}

DEFINEFN
void
psyco_call_record_new(PsycoObject *po, bool site, bool resume, int lasti,
                      const long *reg_pos)
{
    call_record_new(po, site, resume, lasti, reg_pos);
}

/* whether one of the first 'kept' stack items of the frame being
   compiled is a handler's lasti, which on a frame handed to ceval
   (Python/frames.c:handoff_values) only an object can be */
static bool
stack_holds_lasti(PsycoObject *po, int kept)
{
#if LE_HAS_TAGGED_LASTI
    vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
    int i;
    for (i = 0; i < kept; i++)
        if (psyco_is_offset_int(stack_a[i]))
            return true;
#else
    (void)po;
    (void)kept;
#endif
    return false;
}

DEFINEFN void
psyco_yield_record_new(PsycoObject *po, int lasti, const long *reg_pos)
{
    resume_level_t levels[LE_INLINE_DEPTH + 1];
    int k, nstack, d = po->pr.inline_depth;
    for (k = 0; k <= d; k++) {
        memset(&levels[k], 0, sizeof levels[k]);
        levels[k].takeover = LE_TAKEOVER_NONE;
    }
    level_stack(po, d, &nstack);
    extra_assert(nstack >= 1);
    levels[d].stacktop = nstack - 1;
#if LE_HAS_OPCODE_YIELD_FROM
    /* paused in a yield from, ceval runs the YIELD_FROM again: its place
       is the instruction before, as CPython's frame has it */
    if (le_instr(le_code(psyco_level_code(po, d)), lasti).op == YIELD_FROM)
        lasti -= LE_UNIT;
#endif
    /* a body's own yield can be handed to ceval (Python/frames.c:
       gen_hand_off), which goes on after it with the value sent pushed */
    if (d == 0 && (po->pr.co->co_flags & LE_BODY_FLAGS) &&
        psyco_generator_mode(po) == GENEXPR_BODY &&
        level_stack_resumable(po, 0) && !stack_holds_lasti(po, nstack - 1) &&
        level_gives(po, 0, reg_pos, nstack - 1) && resume_owned(po, reg_pos)) {
        levels[0].takeover = LE_TAKEOVER_AFTER;
        levels[0].at = lasti;
        resume_blocks(po, 0, &levels[0]);
    }
    po->call_record = NULL;
    po->call_record = record_build(po, levels, true, false, lasti, reg_pos);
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
    return record_build(po, NULL, false, true,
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

/* whether a record can give virtual 'vi' (frames.h) */
DEFINEFN
bool
psyco_record_reads(vinfo_t *vi, int level)
{
    int i;
    if (vi == NULL || !is_virtualtime(vi->source))
        return true;
    if (VirtualTime_Get(vi->source)->direct_compute_fn == NULL ||
        VirtualTime_Get(vi->source)->direct_hands_off || level > 3)
        return false;
    for (i = 0; i < vi->array->count; i++)
        if (!psyco_record_reads(vi->array->items[i], level + 1))
            return false;
    return true;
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
    /* a value below something plus 0 or 1 doesn't overflow */
    if (ovf && is_compiletime(v2->source) && is_runtime(v1->source) &&
        (unsigned long)CompileTime_Get(v2->source)->value <= 1 &&
        fact_known(po, LE_FACT_BELOW, v1, NULL)) {
        vinfo_t *r;
        fact_sign(po, v1);
        r = integer_add(po, v1, v2, false);
        if (r != NULL && is_runtime(r->source) && is_rtnonneg(v1->source))
            assert_nonneg(r);
        return r;
    }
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
            long c;
            if (__builtin_mul_overflow(a, b, &c) && ovf)
                return NULL; /* overflow */
            return vinfo_new(CompileTime_New(c));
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
    fact_sign(po, rt1);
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
    return compared_note(po, rt1, NULL, immed2, base_py_op,
                         bint_cmp_i(po, base_py_op, rt1, immed2));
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
        condition_code_t cc = facts_compare(po, v1, v2, base_py_op);
        if (cc != CC_ERROR)
            return cc;
        return compared_note(po, v1, v2, 0, base_py_op,
                             BINARY_INSTR_CMP(base_py_op));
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
