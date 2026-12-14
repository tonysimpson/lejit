#ifndef _PSYFUNC_H
#define _PSYFUNC_H

#include "psyco.h"
#include "vcompiler.h"
#include "bytecode.h"
#include <compile.h> /* for PyCodeObject */

/* Encode a call to the given Python function, compiling it as needed. */
/* 'vfunc' is the function object itself (compile-time or virtual), called
   as such when the call can't be compiled; never inlined unless
   'allow_inline'. 'kw' is NULL, a known NULL, or the call's keyword
   arguments: pending keywords (pdictobject.c) bind, so does the dict of
   an f(*a, **d) call (psyco_dict_keywords), at run time; anything else is
   the real call. 'kwdefs', NULL or a dict of exact str keys whose values are
   held for as long as the code is, gives the keyword-only defaults the
   call is compiled with; with NULL, a call that needs one is the real
   call. */
EXTERNFN vinfo_t *
psyco_call_pyfunc(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
                  vinfo_t *vglobals, vinfo_t *vdefaults, vinfo_t *arg_tuple,
                  vinfo_t *kw, PyObject *kwdefs, int recursion,
                  bool allow_inline);
/* the tuples this instruction's direct calls shared, taken back at its end
   (pycompiler.c:psyco_pycompiler_mainloop) */
EXTERNFN void
psyco_take_shared_tuples(PsycoObject *po);
/* whether 'kw' is the run-time dict of the f(*a, **d) call being
   compiled (pycompiler.c:ex_call), an exact dict no code can reach before
   the call reads it; a function or method call may bind it */
EXTERNFN bool
psyco_dict_keywords(PsycoObject *po, vinfo_t *kw);
/* the same for a run-time function whose closure code 'co' is known */
EXTERNFN vinfo_t *
psyco_call_closure(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
                   vinfo_t *arg_tuple, vinfo_t *kw);
/* the same for a compact function of code 'co' (compact.h:
   le_layout_function), with 'kw' as pfuncobject.c's call has it */
EXTERNFN vinfo_t *
psyco_call_compact_function(PsycoObject *po, vinfo_t *vfunc, PyCodeObject *co,
                            vinfo_t *arg_tuple, vinfo_t *kw);

/* A step run on a special method's result 'r' (a new reference, which it
   takes), with its number and the values saved for it (borrowed). Run by
   the meta after a direct call ('inlined' false), its result going back to
   the layers that called the meta; or by the main loop after an inlined
   body returned ('inlined' true), when the step also does what those
   layers would have done, so that its result is the instruction's
   (pr.inline_op). The result is a new reference, or NULL with an
   exception set, which from the main loop may be EInline for another
   call of the instruction. A step never promotes: the instruction can't
   be compiled again once the method has run. */
typedef vinfo_t *(*inline_step_fn)(PsycoObject *po, vinfo_t *r, long no,
                                   vinfo_t **saved, bool inlined);
#define LE_CONT_MAX_SAVED 4
struct inline_step_s {
    inline_step_fn fn;
    long no;
    int nsaved;
    vinfo_t *saved[LE_CONT_MAX_SAVED];
};
/* the instruction being compiled at po's level */
static inline le_instr_t
le_instr_here(PsycoObject *po)
{
    return le_instr(le_code(po->pr.co), po->pr.next_instr);
}
/* Around an operation 'op' (the Psyco function that compiles it) on 'a'
   and 'b' (b NULL where it has one operand, or next()'s default): a
   special method it calls for them may have its body inlined, returning
   into the instruction, which pops 'tail' (pr.inline_tail, with what an
   exception leaving the body does) and does 'kind' with the result
   (bytecode.h:le_cont_kind, which a checked build compares with the
   instruction's). After it, le_inline_end puts back 'tail', the tail
   before le_inline_set (0 for an instruction's own operation), unless a
   call took it. */
static inline void
le_inline_set(PsycoObject *po, int kind, int tail, const void *op, vinfo_t *a,
              vinfo_t *b)
{
    extra_assert(le_cont_kind(le_instr_here(po).op) == kind);
    (void)kind;
    po->pr.inline_tail = LE_INLINE_CONT_RETURNS | tail;
    po->pr.inline_op = op;
    po->pr.inline_a = a;
    po->pr.inline_b = b;
}
static inline void
le_inline_end(PsycoObject *po, int tail)
{
    if (po->pr.inline_tail != 0)
        po->pr.inline_tail = tail;
    po->pr.inline_op = NULL;
}
/* whether a special method's meta may let its call take the tail: the
   instruction is the operation 'op' on 'a' (and 'b' where not NULL), and
   no call has taken the tail yet */
static inline bool
le_inline_for(PsycoObject *po, const void *op, vinfo_t *a, vinfo_t *b)
{
    return po->pr.inline_tail != 0 && po->pr.inline_op == op &&
           po->pr.inline_a == a && (b == NULL || po->pr.inline_b == b);
}
/* whether the instruction being compiled is a call whose tail no call has
   taken yet: a call made for it may return into it */
static inline bool
le_inline_call(PsycoObject *po)
{
    return po->pr.inline_tail != 0 &&
           le_cont_kind(le_instr_here(po).op) == LE_CONT_KIND_CALL;
}
/* The direct call f(self, *args) of a special method, compiled
   separately, with 'step' applied to its result; with 'inline_ok' (the
   meta has checked that the instruction's tail is for its operation) its
   body may be inlined instead, the step running when it returns (NULL
   with EInline). */
EXTERNFN vinfo_t *
psyco_call_with_step(PsycoObject *po, PyObject *f, vinfo_t *self,
                     vinfo_t **args, int n, struct inline_step_s *step,
                     bool inline_ok);
/* the main loop's end of an inlined call: the step of 'cont' (a
   LOC_INLINE_CONT) on the body's result 'r', which it takes; as
   inline_step_fn with 'inlined' */
EXTERNFN vinfo_t *
psyco_inline_continue(PsycoObject *po, vinfo_t *cont, vinfo_t *r);

/* emits the test of whether a trace or profile function is set in this
   thread; true on its rare path, -1 with an exception set in 'po' */
EXTERNFN int
psyco_tracing_on(PsycoObject *po);

/* a coroutine awaited as soon as it is made, run as a call
   (GENEXPR_DIRECT) */
EXTERNFN vinfo_t *
psyco_call_genexpr(PsycoObject *po, vinfo_t *vgen, vinfo_t *acc);
/* generators compiled into the for loop that steps them (GENEXPR_INLINED):
   FOR_ITER's step, the yield, and the end of the generator's frame by a
   return or an exception */
/* whether a generator stepped from level 'level', directly or through
   generator bodies compiled in there, is stepped by a standin, which
   tests no eval_breaker for it: its start or resume tests, as ceval's */
EXTERNFN bool
psyco_standin_steps(PsycoObject *po, int level);
EXTERNFN int
psyco_gen_inline_next(PsycoObject *po, vinfo_t *vgen, vinfo_t **out);
EXTERNFN PsycoObject *
psyco_gen_inline_yield(PsycoObject *po, vinfo_t *value);
EXTERNFN void
psyco_gen_inline_ended(PsycoObject *po, vinfo_t *result);
/* whether the instruction being compiled steps it as a loop does, and
   whether that loop restarts with the value it has just yielded */
EXTERNFN bool
psyco_gen_inline_by_loop(PsycoObject *po);
EXTERNFN bool
psyco_gen_inline_yielded(PsycoObject *po);
/* 'vgen', paused, made compact there: a compact generator
   paused at that yield, its words on its tiny stack, resuming in an entry
   compiled for that place (generators.h:le_gen_pause_inlined). False
   with an exception. */
EXTERNFN bool
psyco_gen_inline_compact(PsycoObject *po, vinfo_t *vgen);
/* the same, then made real, as a compact generator is */
EXTERNFN bool
psyco_gen_inline_compute(PsycoObject *po, vinfo_t *vgen);
EXTERNFN vinfo_t *
psyco_gen_inline_delegate(vinfo_t *vgen);
EXTERNFN vinfo_t *
psyco_gen_inline_stepped(PsycoObject *po);
EXTERNFN void
psyco_gen_inline_escape(PsycoObject *po, vinfo_t *vgen);
EXTERNFN int
psyco_gen_inline_yield_from_place(PsycoObject *po);
EXTERNFN int
psyco_gen_inline_send(PsycoObject *po, vinfo_t *vgen, vinfo_t **out);
EXTERNFN int
psyco_gen_inline_nlocals(vinfo_t *vgen);
EXTERNFN int
psyco_gen_inline_places_here(PsycoObject *po);
EXTERNFN vinfo_t **
psyco_gen_inline_local(vinfo_t *vgen, int k);
/* the paused generator 'vgen' compiled into its consumer's loop: what its
   frame item 'k' holds (INDEX_LOC_LOCALS_PLUS on, its locals then, past
   its GENEXPR_SLOTS, its stack), and how many stack items it paused with */
EXTERNFN vinfo_t *
psyco_gen_inline_frame_item(vinfo_t *vgen, int k);
EXTERNFN int
psyco_gen_inline_depth(vinfo_t *vgen);
/* A pending generator passed into a compiled call that isn't inlined
   crosses it as itself, its code and its arguments' values, with an
   identity word on the caller's stack (psyfunc.c:share_gen): two words,
   the block made of it, then whether it has ended. psyco_gen_word: the
   address of that word of a pending generator, or of one compiled into
   its loop, that a caller shares with this frame, or NULL. */
EXTERNFN vinfo_t *
psyco_gen_word(vinfo_t *v);
/* compiled code's step of the generator 'vgen', as a for loop's */
EXTERNFN vinfo_t *
psyco_gen_step(PsycoObject *po, vinfo_t *vgen);
/* the same as next(vgen) */
EXTERNFN vinfo_t *
psyco_gen_next(PsycoObject *po, vinfo_t *vgen);
/* the same as vgen.send(varg), whose C function is 'send' */
EXTERNFN vinfo_t *
psyco_gen_send(PsycoObject *po, vinfo_t *vgen, vinfo_t *varg,
               PyCFunction send);
/* yield from's SEND of 'v' into 'iter', as PyIter_Send: 1 with the value
   it yielded in out[0], 0 with the value it returned, -1 with its
   exception */
EXTERNFN int
le_iter_send(PyObject *iter, PyObject *v, PyObject *out[]);
/* the same, compiled, for the generator 'vgen': an int, with the value in
   out's item */
EXTERNFN vinfo_t *
psyco_gen_send_status(PsycoObject *po, vinfo_t *vgen, vinfo_t *varg,
                      vinfo_array_t *out);
/* GET_ANEXT of 'vaiter': 1 with what __anext__() gives in '*result',
   kept virtual, where 'vaiter' is an async generator of ours; 0 for
   CPython's GET_ANEXT; -1 */
EXTERNFN int
psyco_get_anext(PsycoObject *po, vinfo_t *vaiter, vinfo_t **result);
/* whether 'v' is what psyco_get_anext gives */
EXTERNFN bool
psyco_anext_check(vinfo_t *v);
/* SEND of 'varg' into 'vanext', which psyco_get_anext gave: the step of
   its async generator, compiled as __anext__()'s awaitable makes it, as
   psyco_gen_send_status gives it; its generator having ended,
   StopAsyncIteration */
EXTERNFN vinfo_t *
psyco_anext_send_status(PsycoObject *po, vinfo_t *vanext, vinfo_t *varg,
                        vinfo_array_t *out);
/* whether the await being compiled runs the body of the pending coroutine
   'v' as a call, emitting the tests: 1 to, 0 not to, -1 with an
   exception */
EXTERNFN int
psyco_coro_start(PsycoObject *po, vinfo_t *v);

/* The argument binding of ceval.c:_PyEval_EvalCodeWithName, translated
   into psyfunc.c: run while compiling a call, it binds the values in 'args',
   the keyword arguments named by 'kwnames' (a tuple constant, or NULL) in
   'kwargs', 'defs' and 'closure' into the frame's locals, 'f_localsplus'
   (all NULL on entry), taking a reference for each, and makes what 'make'
   says (enum bind_make). -1 where
   CPython's binding needs what the compiler can't do or raises (a wrong
   count, a keyword it doesn't take, **kwargs): the caller releases the
   locals and makes the real call, which raises CPython's own error; -2 on
   an error. The vinfo_t ** parameters are the values bound; the others are
   the compiler's own. A keyword-only parameter with no argument is left
   to the real call, which has the defaults. 'kwdict', if not NULL, is the
   callee's **kwargs, already made. */
/* what binding makes, besides the bound locals */
enum bind_make {
    /* the **kwargs dict but no cells, each argument left in its own slot:
       a generator's parameters, whose cells its start makes */
    BIND_PARAMS,
    /* the **kwargs dict and the cells (psyfunc.c:bind_cells) */
    BIND_ALL,
    /* for psyfunc.c:fncall_bind alone: the values are the parameters'
       already bound (psyfunc.c:bound_params), and only the cells are made */
    BIND_GIVEN
};
EXTERNFN int
_PsycoEval_EvalCodeWithName(PsycoObject *po, PyObject *_co,
                            vinfo_t **f_localsplus, vinfo_t **args,
                            Py_ssize_t argcount, PyObject *kwnames,
                            vinfo_t **kwargs, vinfo_t *kwdict, vinfo_t **defs,
                            Py_ssize_t defcount, PyObject *kwdefs,
                            vinfo_t **closure, enum bind_make make);

/* for pycompiler.c */
EXTERNFN vinfo_t *
psyco_save_inline_po(PsycoObject *po, vinfo_t *func, vinfo_t *cont);
/* po with the frame whose locals 'a' holds, at inlined depth 'depth';
   entering an inlined frame, 'inlining' is its LOC_INLINING
   (psyco_save_inline_po), else NULL */
EXTERNFN PsycoObject *
psyco_restore_inline_po(PsycoObject *po, vinfo_array_t **a, int depth,
                        vinfo_t *inlining);

EXTERNFN
void
psycofunction_init(void);

#endif /* _PSYFUNC_H */
