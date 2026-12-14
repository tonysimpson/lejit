/***************************************************************/
/***            Psyco equivalent of funcobject.h               ***/
/***************************************************************/

#ifndef _PSY_FUNCOBJECT_H
#define _PSY_FUNCOBJECT_H

#include "pabstract.h"
#include "pobject.h"

#define FUNC_code DEF_FIELD(PyFunctionObject, func_code, OB_type)
#define FUNC_globals DEF_FIELD(PyFunctionObject, func_globals, FUNC_code)
#define FUNC_defaults DEF_FIELD(PyFunctionObject, func_defaults, FUNC_globals)
#define FUNC_kwdefaults \
    DEF_FIELD(PyFunctionObject, func_kwdefaults, FUNC_defaults)
#define FUNC_closure DEF_FIELD(PyFunctionObject, func_closure, FUNC_kwdefaults)
#define FUNC_annotations \
    DEF_FIELD(PyFunctionObject, func_annotations, FUNC_closure)
#define FUNC_qualname \
    DEF_FIELD(PyFunctionObject, func_qualname, FUNC_annotations)

#define iFUNC_CODE FIELD_INDEX(FUNC_code)
#define iFUNC_GLOBALS FIELD_INDEX(FUNC_globals)
#define iFUNC_DEFAULTS FIELD_INDEX(FUNC_defaults)
#define iFUNC_KWDEFAULTS FIELD_INDEX(FUNC_kwdefaults)
#define iFUNC_CLOSURE FIELD_INDEX(FUNC_closure)
#define iFUNC_ANNOTATIONS FIELD_INDEX(FUNC_annotations)
#define iFUNC_QUALNAME FIELD_INDEX(FUNC_qualname)
#define FUNC_TOTAL FIELDS_TOTAL(FUNC_qualname)

/* PyFunction_Type's tp_call as compiled code calls it */
EXTERNFN ternaryfunc
le_function_tp_call(void);
/* The generator a call of the function 'func' makes whose parameters
   bind to 'params', laid out for its code (psyfunc.c:bound_params):
   CPython's own call, with the positional ones and *args' items as
   positional arguments and the keyword-only ones and **kwargs' items as
   keywords */
EXTERNFN PyObject *
le_call_with_params(PyObject *func, PyObject *params);
/* a new real generator of the function 'vfunc' called with the tuple of
   parameters 'vparams', and 'viter' the iterator its call took or NULL
   (generators.c:le_gen_new_real) */
EXTERNFN vinfo_t *
psyco_gen_new_real(PsycoObject *po, vinfo_t *vfunc, vinfo_t *vparams,
                   vinfo_t *viter);
#ifdef Py_TPFLAGS_HAVE_VECTORCALL
/* the vectorcall function a new function has (psy_funcobject_init) */
EXTERNVAR vectorcallfunc le_usual_vectorcall;
#endif
/* a call of the function 'f' (promoted, 'func' at compile time), with
   'kw' NULL or as psyfunc.c:psyco_call_pyfunc takes it */
/* the real call of a Python function, as compiled code makes it */
EXTERNFN vinfo_t *
PsycoFunction_RealCall(PsycoObject *po, vinfo_t *vfunc, vinfo_t *arg,
                       vinfo_t *kw, bool as_direct);
EXTERNFN vinfo_t *
pfunction_simple_call(PsycoObject *po, vinfo_t *func, PyObject *f,
                      vinfo_t *arg, vinfo_t *kw, bool allow_inline);

/***************************************************************/
/* virtual functions.                                          */
/* 'fdefaults' may be NULL.                                    */
EXTERNFN vinfo_t *
PsycoFunction_NewWithQualName(PsycoObject *po, vinfo_t *codeobj,
                              vinfo_t *globals, vinfo_t *qualname);

/* whether v is a virtual function (MAKE_FUNCTION's) */
EXTERNFN bool
PsycoFunction_IsVirtual(vinfo_t *v);

/* SET_FUNCTION_ATTRIBUTE: the field of func that 'which' names (0 the
   closure, 1 the annotations, 2 the keyword defaults, 3 the defaults, 4
   __annotate__) set to value (borrowed). func is MAKE_FUNCTION's, still
   virtual unless something made it real; __annotate__ makes it real. */
EXTERNFN bool
PsycoFunction_SetField(PsycoObject *po, vinfo_t *func, int which,
                       vinfo_t *value);

/* A generator called but not yet run (a generator expression, or a
   generator function psyfunc.c:psyco_call_pyfunc has bound the arguments
   of): the function, its parameters' values in their order
   (psyfunc.c:bound_params), the globals, the code (a fixed constant), and
   whether the call counted its frame without testing the recursion limit
   (a fixed constant: an f(*a, **kw) call, psyfunc.c:psyco_call_pyfunc), and
   the iterator CPython's call takes of a generator expression's argument
   before RETURN_GENERATOR (generators.h:le_gen_iter_start), taken at the
   call, or NULL. A for
   loop that steps it compiles its code into the loop
   (psyfunc.c:psyco_gen_inline_next); anything else makes the real
   generator from those values. Delaying is safe because creating a
   generator runs no code but that iter(). A coroutine awaited as soon as it is
   made is one too (psyfunc.c:psyco_coro_start). While it is passed into a
   compiled call that isn't inlined (psyfunc.c:share_gen), the address of
   its identity word on the caller's stack, run-time, else NULL
   (iGENEXPR_WORD): the callee compiles it into its loop, or makes it
   compact, and says which through the word (psyfunc.c:gen_word_put). */
#define iGENEXPR_FUNC (iOB_TYPE + 1)
#define iGENEXPR_ARGS (iOB_TYPE + 2)
#define iGENEXPR_GLOBALS (iOB_TYPE + 3)
#define iGENEXPR_CODE (iOB_TYPE + 4)
#define iGENEXPR_UNTESTED (iOB_TYPE + 5)
#define iGENEXPR_ITER (iOB_TYPE + 6)
#define iGENEXPR_WORD (iOB_TYPE + 7)
/* iGENEXPR_UNTESTED's value while the coroutine runs as its await's call
   (psyfunc.c:psyco_call_genexpr): the coroutine running is then the one
   its callee's record gives (Python/frames.c:psyco_coros_realise), never
   a new one made from these values */
#define GENEXPR_RUNS_AS_CALL 2
EXTERNFN vinfo_t *
PsycoGenexpr_New(vinfo_t *vfunc, vinfo_t *params, vinfo_t *vglobals,
                 PyCodeObject *co, bool untested, vinfo_t *viter);
EXTERNFN bool
PsycoGenexpr_Check(vinfo_t *v);
EXTERNFN bool
PsycoGenexpr_RunsAsCall(vinfo_t *v);
/* A generator compiled into the for loop that steps it
   (psyfunc.c:psyco_gen_inline_next), or into the body of one such that
   steps it by a yield from (psyco_gen_inline_send): its code (a fixed
   constant), where it is (a fixed constant: where it paused,
   INLGEN_RUNNING while its code is compiled into the loop, or
   INLGEN_ENDED), its function, how many stack items it paused with under
   the value yielded (a fixed constant), whether its next step makes it
   real first (a fixed constant, psyfunc.c:psyco_gen_inline_escape),
   the value it returned to a yield from (psyfunc.c:psyco_gen_inline_ended),
   or, just paused, the value it yielded, until the loop takes it
   (psyco_gen_inline_yield), the identity word it was given as a pending
   generator (iGENEXPR_WORD), then, while it is paused, its frame's values,
   laid out by psyfunc.c:inlgen_slot. Only the loop's stack, the body's
   stack, or what Python can't see holds it (psyfunc.c:gen_holders_hidden).
   Anything else makes it a compact generator paused there
   (psyfunc.c:psyco_gen_inline_compact), made real where it must be; ended,
   a real generator that has finished. A pending generator becomes one in
   place. */
#define iINLGEN_CODE (iOB_TYPE + 1)
#define iINLGEN_PLACE (iOB_TYPE + 2)
#define iINLGEN_FUNC (iOB_TYPE + 3)
#define iINLGEN_DEPTH (iOB_TYPE + 4)
#define iINLGEN_ESCAPES (iOB_TYPE + 5)
#define iINLGEN_RESULT (iOB_TYPE + 6)
#define iINLGEN_WORD (iOB_TYPE + 7)
#define iINLGEN_WORDS (iOB_TYPE + 8)
#define INLGEN_RUNNING (-1)
#define INLGEN_ENDED (-2)
EXTERNFN void
PsycoInlineGen_FromPending(PsycoObject *po, vinfo_t *v, int nwords);
/* pending generator 'v' run to its end elsewhere (psyfunc.c:take_gen_word):
   one compiled into a loop that has ended */
EXTERNFN void
PsycoInlineGen_Ended(PsycoObject *po, vinfo_t *v);
EXTERNFN bool
PsycoInlineGen_Check(vinfo_t *v);
EXTERNFN long
PsycoInlineGen_Place(vinfo_t *v);
EXTERNFN void
PsycoInlineGen_SetPlace(PsycoObject *po, vinfo_t *v, long place);

#endif /* _PSY_FUNCOBJECT_H */
