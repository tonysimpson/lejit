#ifndef _PSYFUNC_H
#define _PSYFUNC_H

#include "psyco.h"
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
                   vinfo_t *arg_tuple);

/* whether the call instruction being compiled is restarting with its
   inlined body's result (pycompiler.c, at the body's return): the body
   has run, so the tests made before it, of the function's code, defaults
   and vectorcall, are not made again; they would see what the body
   changed and call the function a second time */
EXTERNFN bool
psyco_inlined_call_returned(PsycoObject *po);

/* emits the test of whether a trace or profile function is set in this
   thread; true on its rare path, -1 with an exception set in 'po' */
EXTERNFN int
psyco_tracing_on(PsycoObject *po);

/* generators fused with their consumer (pycheader.h GENEXPR_*) */
EXTERNFN bool
psyco_genexpr_fusable(PsycoObject *po, vinfo_t *v);
/* psyco_genexpr_fusable, and not while tracing nor once its fusing has
   stopped (emits those tests): 1 to fuse, 0 for the consumer's own call,
   -1 with an exception */
EXTERNFN int
psyco_genexpr_fuse(PsycoObject *po, vinfo_t *v);
/* 'comp' is sum()'s compensation where it compensates float sums
   (pbltinmodule.c:psyco_sum_step), or NULL */
EXTERNFN vinfo_t *
psyco_call_genexpr(PsycoObject *po, vinfo_t *vgen, int mode, vinfo_t *acc,
                   vinfo_t *comp);
/* generators compiled into the for loop that steps them (GENEXPR_INLINED):
   FOR_ITER's step, the yield, and the end of the generator's frame by a
   return or an exception */
EXTERNFN int
psyco_gen_inline_next(PsycoObject *po, vinfo_t *vgen, vinfo_t **out);
EXTERNFN PsycoObject *
psyco_gen_inline_yield(PsycoObject *po, vinfo_t *value);
EXTERNFN void
psyco_gen_inline_ended(PsycoObject *po);
/* The generator compiled into a loop of the frame being compiled that
   has just paused becomes 'g', the generator made with its frame while
   its body ran (frames.c:psyco_inline_frame_left), a run-time pointer
   it takes, given its frame. False with an exception. */
EXTERNFN bool
psyco_gen_inline_became_real(PsycoObject *po, vinfo_t *g);
/* 'vgen', paused, made real: the generator CPython has paused there */
EXTERNFN bool
psyco_gen_inline_compute(PsycoObject *po, vinfo_t *vgen);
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
/* the same for an await of 'vasend', of type psyco_async_gen_asend,
   sending None: the step of its async generator, compiled as asend()
   would make it, with what a yield gave unwrapped */
EXTERNFN vinfo_t *
psyco_asend_send_status(PsycoObject *po, vinfo_t *vasend, vinfo_array_t *out);
/* GET_ANEXT of 'vaiter': 1 with what __anext__() gives in '*result', kept
   virtual, where 'vaiter' is an exact async generator; 0 for CPython's
   GET_ANEXT; -1 */
EXTERNFN int
psyco_get_anext(PsycoObject *po, vinfo_t *vaiter, vinfo_t **result);
/* the await of 'v' (anything SEND sends into) ended with its value, as
   asend() then marks it */
EXTERNFN bool
psyco_asend_ended(PsycoObject *po, vinfo_t *v);
EXTERNVAR source_virtual_t psyco_virtual_asend;
EXTERNFN bool
psyco_compute_asend(PsycoObject *po, vinfo_t *v);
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
    /* nothing: the binding is only checked again; each cell and the
     **kwargs dict a known NULL */
    BIND_CHECK,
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
psyco_save_inline_po(PsycoObject *po, vinfo_t *func);
EXTERNFN PsycoObject *
psyco_restore_inline_po(PsycoObject *po, vinfo_array_t **a);

EXTERNFN
void
psycofunction_init(void);

#endif /* _PSYFUNC_H */
