#include "pycompiler.h"
#include "../codemanager.h"
#include "../dispatcher.h"
#include "../mergepoints.h"
#include "../processor.h"
#include "../psyfunc.h"
#include "../pycodegen.h"

#include "../Objects/pabstract.h"
#include "../Objects/pdictobject.h"
#include "../Objects/pfuncobject.h"
#include "../Objects/plistobject.h"
#include "../Objects/plongobject.h"
#include "../Objects/pboolobject.h"
#include "../Objects/ptupleobject.h"

#include "pycinternal.h"
#include <ipyencoding.h>

#define KNOWN_VAR(type, varname, loc)                                          \
  type varname = (type)(CompileTime_Get(loc->source)->value)

/*****************************************************************/
/***   Meta functions                                          ***/

DEFINEVAR PyObject *Psyco_Meta_Dict = NULL;

DEFINEFN
void Psyco_DefineMeta(void *c_function, void *psyco_function) {
  PyObject *key;
  PyObject *value;
  if (Psyco_Meta_Dict == NULL) {
    Psyco_Meta_Dict = PyDict_New();
    if (Psyco_Meta_Dict == NULL)
      return;
  }
  if (c_function == NULL) {
    /* should not occur */
    return;
  }
  key = PyLong_FromLong((long)c_function);
  if (key != NULL) {
    value = PyLong_FromLong((long)psyco_function);
    if (value != NULL) {
      PyDict_SetItem(Psyco_Meta_Dict, key, value);
      Py_DECREF(value);
    }
    Py_DECREF(key);
  }
}

DEFINEFN
PyObject *Psyco_DefineMetaModule(char *modulename) {
  PyObject *module = PyImport_ImportModule(modulename);
  if (module == NULL) {
    PyErr_Clear();
  }
  return module;
}

DEFINEFN
PyObject *Psyco_GetModuleObject(PyObject *module, char *name,
                                PyTypeObject *expected_type) {
  PyObject *fobj;
  if (module == NULL)
    return NULL;

  fobj = PyObject_GetAttrString(module, name);
  if (fobj == NULL) {
    PyErr_Clear();
    return NULL;
  }
  if (expected_type != NULL && !PyObject_TypeCheck(fobj, expected_type)) {
    Py_DECREF(fobj);
    fobj = NULL;
  }
  return fobj;
}

DEFINEFN
PyCFunction Psyco_DefineModuleFn(PyObject *module, char *meth_name,
                                 int meth_flags, void *meta_fn) {
  PyCFunction f;
  PyObject *fobj = Psyco_GetModuleObject(module, meth_name, &PyCFunction_Type);
  if (fobj == NULL)
    return NULL;

  if (PyCFunction_GET_FLAGS(fobj) != meth_flags) {
    f = NULL;
  } else {
    f = PyCFunction_GET_FUNCTION(fobj);
    Psyco_DefineMeta(f, meta_fn);
  }
  Py_DECREF(fobj);
  return f;
}

DEFINEFN
PyCFunction Psyco_DefineModuleC(PyObject *module, char *meth_name,
                                int meth_flags, void *meta_fn,
                                void *meta_type_new) {
  PyObject *o = Psyco_GetModuleObject(module, meth_name, NULL);
  if (o == NULL)
    return NULL;
  if (PyType_Check(o) && ((PyTypeObject *)o)->tp_new != NULL) {
    /* maps a callable type */
    Psyco_DefineMeta(((PyTypeObject *)o)->tp_new, meta_type_new);
    return NULL;
  } else
    return Psyco_DefineModuleFn(module, meth_name, meth_flags, meta_fn);
}

DEFINEFN
vinfo_t *Psyco_Meta1x(PsycoObject *po, void *c_function, int flags,
                      const char *arguments, long a1) {
  void *psyco_fn = Psyco_Lookup(c_function);
  if (psyco_fn == NULL) {
    return psyco_generic_call(po, c_function, flags, arguments, a1);
  } else
    return ((vinfo_t * (*)(PsycoObject *, long))(psyco_fn))(po, a1);
}

DEFINEFN
vinfo_t *Psyco_Meta2x(PsycoObject *po, void *c_function, int flags,
                      const char *arguments, long a1, long a2) {
  void *psyco_fn = Psyco_Lookup(c_function);
  if (psyco_fn == NULL)
    return psyco_generic_call(po, c_function, flags, arguments, a1, a2);
  else
    return ((vinfo_t * (*)(PsycoObject *, long, long))(psyco_fn))(po, a1, a2);
}

DEFINEFN
vinfo_t *Psyco_Meta3x(PsycoObject *po, void *c_function, int flags,
                      const char *arguments, long a1, long a2, long a3) {
  void *psyco_fn = Psyco_Lookup(c_function);
  if (psyco_fn == NULL)
    return psyco_generic_call(po, c_function, flags, arguments, a1, a2, a3);
  else
    return ((vinfo_t * (*)(PsycoObject *, long, long, long))(psyco_fn))(po, a1,
                                                                        a2, a3);
}

DEFINEFN
int psyco_pyobj_atcompiletime_mega(PsycoObject *po, vinfo_t *vi,
                                   PyObject **out) {
  if (!compute_vinfo(vi, po))
    return -1;
  if (is_runtime(vi->source)) {
    if (vi->source & RunTime_Megamorphic)
      return 0;
    PycException_Promote(po, vi, &psyco_nonfixed_pyobj_promotion_mega);
    return -1;
  } else {
    source_known_t *sk = CompileTime_Get(vi->source);
    sk->refcount1_flags |= SkFlagFixed;
    *out = (PyObject *)sk->value;
    return 1;
  }
}

/***************************************************************/
/***   pyc_data_t                                            ***/

DEFINEFN
void pyc_data_build(PsycoObject *po, PyObject *merge_points) {
  /* rebuild the data in the pyc_data_t */
  int i;
  PyCodeObject *co = po->pr.co;
  int stack_base = po->vlocals.count - co->co_stacksize;
  for (i = stack_base; i < po->vlocals.count; i++)
    if (po->vlocals.items[i] == NULL)
      break;
  po->pr.stack_base = stack_base;
  po->pr.stack_level = i - stack_base;
  po->pr.merge_points = merge_points;
}

/*****************************************************************/
/***   Compile-time Pseudo exceptions                          ***/

DEFINEVAR source_virtual_t ERtPython; /* Exception raised by Python */
DEFINEVAR source_virtual_t EReturn;   /* 'return' statement */
DEFINEVAR source_virtual_t EInline;   /* request to inline a function */

DEFINEFN
void PycException_SetString(PsycoObject *po, PyObject *e, const char *text) {
  PyObject *s = PyUnicode_FromString(text);
  if (s == NULL)
    OUT_OF_MEMORY();
  PycException_SetObject(po, e, s);
}

DEFINEFN
void PycException_SetObject(PsycoObject *po, PyObject *e, PyObject *v) {
  PycException_Raise(
      po, vinfo_new(CompileTime_New((long)e)),
      vinfo_new(CompileTime_NewSk(sk_new((long)v, SkFlagPyObj))));
}

DEFINEFN
void PycException_SetVInfo(PsycoObject *po, PyObject *e, vinfo_t *v) {
  PycException_Raise(po, vinfo_new(CompileTime_New((long)e)), v);
}

DEFINEFN
void PycException_Promote(PsycoObject *po, vinfo_t *vi,
                          c_promotion_t *promotion) {
  vinfo_incref(vi);
  PycException_Raise(po, vinfo_new(VirtualTime_New(&promotion->header)), vi);
}

DEFINEFN
void PycException_SetFormat(PsycoObject *po, PyObject *e, const char *fmt,
                            ...) {
  PyObject *s;
  va_list vargs;

  va_start(vargs, fmt);
  s = PyUnicode_FromFormatV(fmt, vargs);
  va_end(vargs);

  if (s == NULL)
    OUT_OF_MEMORY();
  PycException_SetObject(po, e, s);
}

DEFINEFN
vinfo_t *PycException_Matches(PsycoObject *po, PyObject *e) {
  vinfo_t *result;
  if (PycException_Is(po, &ERtPython)) {
    /* Exception raised by Python, emit a call to
       PyErr_ExceptionMatches() */
    result = psyco_generic_call(po, PyErr_ExceptionMatches, CfReturnTypeInt,
                                "l", (long)e);
  } else if (PycException_IsPython(po)) {
    /* Exception virtually set, that is, present in the PsycoObject
       but not actually set at run-time by Python's PyErr_SetXxx */
    result =
        psyco_generic_call(po, PyErr_GivenExceptionMatches,
                           CfPure | CfReturnTypeInt, "vl", po->pr.exc, (long)e);
  } else { /* pseudo exceptions don't match real Python ones */
    result = psyco_vi_Zero();
  }
  return result;
}

PSY_INLINE void clear_pseudo_exception(PsycoObject *po) {
  extra_assert(PycException_Occurred(po));
  if (po->pr.tb != NULL) {
    vinfo_decref(po->pr.tb, po);
    po->pr.tb = NULL;
  }
  if (po->pr.val != NULL) {
    vinfo_decref(po->pr.val, po);
    po->pr.val = NULL;
  }
  vinfo_decref(po->pr.exc, po);
  po->pr.exc = NULL;
}

DEFINEFN
void PycException_Clear(PsycoObject *po) {
  if (PycException_Is(po, &ERtPython)) {
    /* Clear the Python exception set at run-time */
    psyco_generic_call(po, PyErr_Clear, CfNoReturnValue, "");
  }
  clear_pseudo_exception(po);
}

DEFINEFN
void psyco_virtualize_exception(PsycoObject *po) {
  /* fetch a Python exception set at compile-time (that is, now)
     and turn into a pseudo-exception (typically to be re-raised
     at run-time). Only its class and arguments are kept, so that
     a new exception object is made each time it is raised. */
  PyObject *raised = PyErr_GetRaisedException();
  PyObject *args;
  extra_assert(raised != NULL);

  args = PyException_GetArgs(raised);
  PycException_SetObject(po, (PyObject *)Py_TYPE(raised), args);
  Py_DECREF(raised);
}

static PyFrameObject *cimpl_new_frame(PyThreadState *tstate, PyCodeObject *code,
                                      PyObject *globals, int lasti,
                                      int lineno) {
  /* Make a minimalistic frame object, working around the specific
     expectations of PyFrame_New(), which is the only reasonable way
     to create frame objects (because of free lists etc) */
  PyFrameObject *result;
  PyFrameObject *back = tstate->frame;
  tstate->frame = NULL; /* frame objects are not created in stack order
                           with Psyco, so it's probably better not to
                           create plain wrong chained lists */
  result = PyFrame_New(tstate, code, globals, NULL);
  tstate->frame = back;
  if (result != NULL) {
    result->f_lasti = lasti;
    result->f_lineno = lineno;
  }
  return result;
}

static void cimpl_rt_traceback(PyCodeObject *code, PyObject *globals, int lasti,
                               int lineno) {
  PyThreadState *tstate = PyThreadState_GET();
  PyFrameObject *f = cimpl_new_frame(tstate, code, globals, lasti, lineno);
  /* an out-of-memory error just replaces the current exception */
  if (f != NULL) {
    PyTraceBack_Here(f);
    Py_DECREF(f);
  }
}

static PyObject *cimpl_vt_traceback(PyCodeObject *code, PyObject *globals,
                                    int lasti, int lineno) {
  /* This is a hack around the limited interface to tracebacks.
     PyTraceBack_Here() seems to be the only clean way to create new
     traceback objects. */
  PyObject *oldtb;
  PyObject *newtb;
  PyThreadState *tstate = PyThreadState_GET();
  PyFrameObject *f = cimpl_new_frame(tstate, code, globals, lasti, lineno);
  if (f == NULL) {
    /* out-of-memory error */
    Py_INCREF(Py_None);
    return Py_None;
  }
  oldtb = tstate->curexc_traceback; /* might be NULL */
  Py_XINCREF(oldtb);
  if (PyTraceBack_Here(f)) {
    /* out-of-memory error */
    Py_XDECREF(oldtb);
    Py_DECREF(f);
    Py_INCREF(Py_None);
    return Py_None;
  }
  /* the new traceback is now in curexc_traceback */
  newtb = tstate->curexc_traceback; /* extracts the reference */
  tstate->curexc_traceback = oldtb; /* consumes the reference */
  Py_DECREF(f);
  return newtb;
}

/* record a traceback entry for the current virtual Python exception */
PSY_INLINE void PsycoTraceBack_Here(PsycoObject *po, int lasti) {
  int lineno = PyCode_Addr2Line(po->pr.co, lasti);

  if (PycException_Is(po, &ERtPython)) {
    /* Python exception is actually set at run-time */
    psyco_generic_call(po, cimpl_rt_traceback, CfNoReturnValue, "lvll",
                       (long)po->pr.co, LOC_GLOBALS, lasti, lineno);
  } else {
    /* We only have a virtual-time exception (not set in Python),
       so we build po->pr.tb without actually setting it either */
    vinfo_t *tb = psyco_generic_call(
        po, cimpl_vt_traceback, CfCommonNewRefPyObjectNoError, "lvll",
        (long)po->pr.co, LOC_GLOBALS, lasti, lineno);
    vinfo_xdecref(po->pr.tb, po);
    po->pr.tb = tb;
  }
}

/***************************************************************/
/***                      Initialization                       ***/
/***************************************************************/

DEFINEVAR source_known_t psyco_skZero;     /* known value 0 */
DEFINEVAR source_known_t psyco_skOne;      /* known value 1 */
DEFINEVAR source_known_t psyco_skNone;     /* known value 'Py_None' */
DEFINEVAR source_known_t psyco_skPy_False; /* known value 'Py_False' */
DEFINEVAR source_known_t psyco_skPy_True;  /* known value 'Py_True' */
DEFINEVAR source_known_t psyco_skNotImplemented;

static PyObject *s_builtin_object; /* intern string '__builtins__' */

INITIALIZATIONFN
void psyco_pycompiler_init(void) {
  s_builtin_object = PyUnicode_InternFromString("__builtins__");

  psyco_skZero.refcount1_flags = SkFlagFixed;
  psyco_skZero.value = (long)0;
  psyco_skOne.refcount1_flags = SkFlagFixed;
  psyco_skOne.value = (long)1;
  psyco_skNone.refcount1_flags = SkFlagFixed;
  psyco_skNone.value = (long)Py_None;
  psyco_skPy_False.refcount1_flags = SkFlagFixed;
  psyco_skPy_False.value = (long)Py_False;
  psyco_skPy_True.refcount1_flags = SkFlagFixed;
  psyco_skPy_True.value = (long)Py_True;
  psyco_skNotImplemented.refcount1_flags = SkFlagFixed;
  psyco_skNotImplemented.value = (long)Py_NotImplemented;

  ERtPython = psyco_vsource_not_important;
  EReturn = psyco_vsource_not_important;
  EInline = psyco_vsource_not_important;
}

/***************************************************************/
/***                          Compiler                         ***/
/***************************************************************/

#define CHKSTACK(n)                                                            \
  extra_assert(0 <= po->pr.stack_level + (n) &&                                \
               po->pr.stack_base + po->pr.stack_level + (n) <                  \
                   po->vlocals.count)

#define PUSH(v) (CHKSTACK(0), stack_a[po->pr.stack_level++] = v)
#define POP(targ) do {                                          \
  CHKSTACK(-1);                                                 \
  targ = stack_a[--po->pr.stack_level];                         \
  stack_a[po->pr.stack_level] = NULL;                           \
} while(0)
#define NTOP(n) (CHKSTACK(-(n)), stack_a[po->pr.stack_level - (n)])
#define TOP() NTOP(1)
#define POP_DECREF()                                                           \
  do {                                                                         \
    vinfo_t *v1;                                                               \
    POP(v1);                                                                   \
    vinfo_decref(v1, po);                                                      \
  } while (0)

/*#define GETCODEOBJ()    ((PyCodeObject*)(KNOWN_SOURCE(LOC_CODE)->value))*/
#define GETCONST(i) (PyTuple_GET_ITEM(co->co_consts, i))
#define GETNAMEV(i) (PyTuple_GET_ITEM(co->co_names, i))

#define GETLOCAL(i) (LOC_LOCALS_PLUS[i])
#define SETLOCAL(i, v)                                                         \
  do {                                                                         \
    vinfo_decref(GETLOCAL(i), po);                                             \
    GETLOCAL(i) = v;                                                           \
  } while (0)

#define STACK_POINTER() (stack_a + po->pr.stack_level)
#define INSTR_OFFSET() (next_instr)
#define STACK_LEVEL() (po->pr.stack_level)
#define JUMPBY(offset) (next_instr += (offset))
#define JUMPTO(target) (next_instr = (target))

#define SAVE_NEXT_INSTR(nextinstr1) (po->pr.next_instr = (nextinstr1))

/***************************************************************/
 /***   LOAD_GLOBAL tricks                                    ***/


static void mark_varying(PsycoObject* po, PyObject* key)
{
        if (po->pr.changing_globals == NULL) {
                po->pr.changing_globals = PyDict_New();
                if (po->pr.changing_globals == NULL)
                        OUT_OF_MEMORY();
        }
        if (PyDict_SetItem(po->pr.changing_globals, key, Py_True))
                OUT_OF_MEMORY();
}

PyObject *psy_get_builtins(PyObject *globals) {
  static PyObject *minimal_builtins = NULL;
  PyObject *builtins;
  /* code copied from frameobject.c */
  builtins = PyDict_GetItem((PyObject *)globals, s_builtin_object);
  if (builtins) {
    if (PyDict_Check(builtins))
      goto done;
    if (PyModule_Check(builtins)) {
      builtins = PyModule_GetDict(builtins);
      if (builtins) {
        psyco_assert(PyDict_Check(builtins));
        goto done;
      }
    }
  }
  /* No builtins!  Make up a minimal one
     Give them 'None', at least. */
  if (minimal_builtins == NULL) {
    minimal_builtins = PyDict_New();
    if (minimal_builtins == NULL ||
        PyDict_SetItemString(minimal_builtins, "None", Py_None) < 0)
      OUT_OF_MEMORY();
  }
  builtins = minimal_builtins;
done:
  return builtins;
}

static int cimpl_pydict_setitem_new(PyObject *mp, PyObject *key,
                                    PyObject *item) {
  if (PyDict_GetItem(mp, key) != NULL) {
    const char *argname;
    if (PyUnicode_Check(key))
      argname = PyUnicode_AsUTF8(key);
    else
      argname = "?";
    PyErr_Format(PyExc_TypeError,
                 "got multiple values for keyword argument '%s'", argname);
    return -1;
  }
  return PyDict_SetItem(mp, key, item);
}

#define CALL_FLAG_VAR 1
#define CALL_FLAG_KW 2
static vinfo_t *psyco_ext_do_calls(PsycoObject *po, int opcode, int oparg,
                                   vinfo_t **stack_top, int *stack_to_pop) {
  int na = oparg & 0xff;
  int nk = (oparg >> 8) & 0xff;
  int flags = (opcode - CALL_FUNCTION) & 3;
  int n = na + 2 * nk;
  vinfo_t **args;
  vinfo_t *vargs = NULL;
  vinfo_t *wdict = NULL;
  vinfo_t *result = NULL;

  if (flags & CALL_FLAG_VAR)
    n++;
  if (flags & CALL_FLAG_KW)
    n++;
  args = stack_top - n;
  *stack_to_pop = n + 1;

  /* reminder: the stack layout, top-to-bottom, is:

     - keyword dictionary (for '**kw' call syntax)
     - arguments tuple    (for '*args' call syntax)
     - kw value (nk-1)
     - kw key   (nk-1)
     ...
     - kw value (0)
     - kw key   (0)
     - argument value (na-1)
     ...
     - argument value (0)
     - callable object

     We use 'n' as the current stack depth (not including
     the callable object) while processing arguments.
  */

  /* keyword arguments */
  if (nk == 0 && !(flags & CALL_FLAG_KW))
    wdict = psyco_vi_Zero(); /* no keyword arguments */
  else {
    int i;
    int (*setter)(PyObject *, PyObject *, PyObject *);
    setter = PyDict_SetItem;
    if (flags & CALL_FLAG_KW) { /*  '**kw' call syntax */
      vinfo_t *w = args[--n];   /* pop keyword dictionary */
      /* check that it is a dictionary */
      switch (Psyco_VerifyType(po, w, &PyDict_Type)) {
      case true: /* fine */
        break;
      case false: /* not a dict */
        /* don't bother displaying the function name
           which might not be known yet */
        PycException_SetString(po, PyExc_TypeError,
                               "argument after ** "
                               "must be a dictionary");
      default: /* fall through */
        goto fail;
      }
      if (nk != 0) {
        /* make a copy of the dictionary;
           the original one must not be modified */
        wdict = PsycoDict_Copy(po, w);
        setter = cimpl_pydict_setitem_new;
      } else {
        wdict = w;
        vinfo_incref(wdict);
      }
    } else
      wdict = PsycoDict_NewPresized(po, nk);

    if (wdict == NULL)
      goto fail;

    /* update 'wdict' with the explicit keyword arguments */
    /* XXX do something closer to
       update_keyword_args() in ceval.c, e.g.
       check for duplicate keywords */
    for (i = na + 2 * nk; i > na;) {
      i -= 2;
      if (!psyco_generic_call(po, setter, CfCommonIntZeroOk, "vvv", wdict,
                              args[i], args[i + 1]))
        goto fail;
    }
  }

  /* non-keyword arguments */
  vargs = PsycoTuple_New(na, args); /* virtual tuple */

  if (flags & CALL_FLAG_VAR) {
    vinfo_t *vtotal;
    vinfo_t *v = args[--n]; /* pop argument tuple */
    PyTypeObject *vt = Psyco_NeedType(po, v);
    if (vt == NULL)
      goto fail;
    if (!PyType_TypeCheck(vt, &PyTuple_Type)) {
      /* 'v' is not a tuple */
      v = PsycoSequence_Tuple(po, v);
      if (v == NULL) {
        /* catch PyExc_TypeError */
        v = PycException_Matches(po, PyExc_TypeError);
        if (runtime_NON_NULL_t(po, v) != true)
          goto fail;

        PycException_SetString(po, PyExc_TypeError,
                               "argument after * "
                               "must be a sequence");
        goto fail;
      }
    } else
      vinfo_incref(v);

    vtotal = PsycoTuple_Concat(po, vargs, v);
    vinfo_decref(v, po);
    vinfo_decref(vargs, po);
    vargs = vtotal;
    if (vargs == NULL)
      goto fail;
  }

  result = PsycoObject_Call(po, args[-1], vargs, wdict);
  /* fall through */
fail:
  vinfo_xdecref(vargs, po);
  vinfo_xdecref(wdict, po);
  return result;
}

/***************************************************************/
/***   Run-time implementation of various opcodes            ***/

/* the code of the following functions is "copy-pasted" from ceval.c */

#define GLOBAL_NAME_ERROR_MSG "global name '%.200s' is not defined"
#define UNBOUNDLOCAL_ERROR_MSG                                                 \
  "local variable '%.200s' referenced before assignment"

static PyObject *cimpl_load_global(PyObject *globals, PyObject *w) {
  PyObject *x;
  x = PyDict_GetItem(globals, w);
  if (x == NULL) {
    x = PyDict_GetItem(psy_get_builtins(globals), w);
    if (x == NULL) {
      const char *obj_str = PyUnicode_AsUTF8(w);
      if (obj_str)
        PyErr_Format(PyExc_NameError, GLOBAL_NAME_ERROR_MSG, obj_str);
      return NULL;
    }
  }
  Py_INCREF(x);
  return x;
}

static int cimpl_unpack_iterable(PyObject *v, int argcnt, PyObject **sp) {
  int i = 0;
  PyObject *it; /* iter(v) */
  PyObject *w;

  extra_assert(v != NULL);

  it = PyObject_GetIter(v);
  if (it == NULL)
    goto Error;

  for (; i < argcnt; i++) {
    w = PyIter_Next(it);
    if (w == NULL) {
      /* Iterator done, via error or exhaustion. */
      if (!PyErr_Occurred()) {
        PyErr_Format(PyExc_ValueError, "need more than %d value%s to unpack", i,
                     i == 1 ? "" : "s");
      }
      goto Error;
    }
    *sp++ = w;
  }

  /* We better have exhausted the iterator now. */
  w = PyIter_Next(it);
  if (w == NULL) {
    if (PyErr_Occurred())
      goto Error;
    Py_DECREF(it);
    return 0;
  }
  PyErr_SetString(PyExc_ValueError, "too many values to unpack");
  Py_DECREF(w);
  /* fall through */
Error:
  for (; i > 0; i--) {
    --sp;
    Py_DECREF(*sp);
  }
  Py_XDECREF(it);
  return -1;
}

static int cimpl_unpack_list(PyObject *listobject, int argcnt, PyObject **sp) {
  int i;
  extra_assert(PyList_Check(listobject));

  if (PyList_GET_SIZE(listobject) != argcnt) {
    PyErr_SetString(PyExc_ValueError, "unpack list of wrong size");
    return -1;
  }
  for (i = argcnt; i--;) {
    PyObject *v = sp[i] = PyList_GET_ITEM(listobject, i);
    Py_INCREF(v);
  }
  return 0;
}

/* A new reference to 'exc', or to a new instance if it is a class */
static PyObject *raised_instance(PyObject *exc, const char *error) {
  PyObject *value;
  if (PyExceptionInstance_Check(exc)) {
    Py_INCREF(exc);
    return exc;
  }
  if (!PyExceptionClass_Check(exc)) {
    PyErr_SetString(PyExc_TypeError, error);
    return NULL;
  }
  value = PyObject_CallNoArgs(exc);
  if (value != NULL && !PyExceptionInstance_Check(value)) {
    PyErr_Format(PyExc_TypeError,
                 "calling %R should have returned an instance of "
                 "BaseException, not %R",
                 exc, Py_TYPE(value));
    Py_CLEAR(value);
  }
  return value;
}

/* raise */
static void cimpl_reraise(void) {
  PyObject *value = PyErr_GetHandledException();
  if (value == NULL)
    PyErr_SetString(PyExc_RuntimeError, "No active exception to reraise");
  else
    PyErr_SetRaisedException(value);
}

/* raise exc
   raise exc from cause */
static void cimpl_raise(PyObject *exc, PyObject *cause) {
  PyObject *value =
      raised_instance(exc, "exceptions must derive from BaseException");
  if (value == NULL)
    return;

  if (cause != NULL) {
    PyObject *cause_value = NULL;
    if (cause != Py_None) {
      cause_value = raised_instance(
          cause, "exception causes must derive from BaseException");
      if (cause_value == NULL) {
        Py_DECREF(value);
        return;
      }
    }
    PyException_SetCause(value, cause_value);
  }

  PyErr_SetObject(PyExceptionClass_Check(exc) ? exc : (PyObject *)Py_TYPE(value),
                  value);
  Py_DECREF(value);
}

static PyObject *cimpl_import_name(PyObject *globals, PyObject *name,
                                   PyObject *fromlist
#if VERYCONVOLUTED_IMPORT_NAME
                                   ,
                                   PyObject *fitharg
#endif
) {
  PyObject *w;
  PyObject *x = PyDict_GetItemString(psy_get_builtins(globals), "__import__");
  if (x == NULL) {
    PyErr_SetString(PyExc_ImportError, "__import__ not found");
    return NULL;
  }
#if VERYCONVOLUTED_IMPORT_NAME
  if (PyLong_AsLong(fitharg) != -1 || PyErr_Occurred())
    w = PyTuple_Pack(5, name, globals, Py_None, fromlist, fitharg);
  else
#endif
    w = Py_BuildValue("(OOOO)", name, globals, Py_None, fromlist);
  if (w == NULL)
    return NULL;
  x = PyObject_CallObject(x, w);
  Py_DECREF(w);
  return x;
}

static int cimpl_import_all_from(PyObject *locals, PyObject *v) {
  PyObject *all = PyObject_GetAttrString(v, "__all__");
  PyObject *dict, *name, *value;
  int skip_leading_underscores = 0;
  int pos, err;

  if (all == NULL) {
    if (!PyErr_ExceptionMatches(PyExc_AttributeError))
      return -1; /* Unexpected error */
    PyErr_Clear();
    dict = PyObject_GetAttrString(v, "__dict__");
    if (dict == NULL) {
      if (!PyErr_ExceptionMatches(PyExc_AttributeError))
        return -1;
      PyErr_SetString(PyExc_ImportError,
                      "from-import-* object has no __dict__ and no __all__");
      return -1;
    }
    all = PyMapping_Keys(dict);
    Py_DECREF(dict);
    if (all == NULL)
      return -1;
    skip_leading_underscores = 1;
  }

  for (pos = 0, err = 0;; pos++) {
    name = PySequence_GetItem(all, pos);
    if (name == NULL) {
      if (!PyErr_ExceptionMatches(PyExc_IndexError))
        err = -1;
      else
        PyErr_Clear();
      break;
    }
    if (skip_leading_underscores && PyUnicode_Check(name) &&
        PyUnicode_AsUTF8(name)[0] == '_') {
      Py_DECREF(name);
      continue;
    }
    value = PyObject_GetAttr(v, name);
    if (value == NULL)
      err = -1;
    else
      err = PyDict_SetItem(locals, name, value);
    Py_DECREF(name);
    Py_XDECREF(value);
    if (err != 0)
      break;
  }
  Py_DECREF(all);
  return err;
}

/***************************************************************/
/***                         Main loop                         ***/
/***************************************************************/

static void cimpl_raise_virtual(PyObject *exc, PyObject *val, PyObject *tb) {
  PyErr_SetObject(exc, val);
  if (tb != NULL) {
    PyObject *raised = PyErr_GetRaisedException();
    PyException_SetTraceback(raised, tb);
    PyErr_SetRaisedException(raised);
  }
}

static bool compute_and_raise_exception(PsycoObject *po) {
  /* &ERtPython is the case where the code that raised
     the Python exception is already written, e.g. when
     we called a function in the Python interpreter which
     raised an exception. */
  if (!PycException_Is(po, &ERtPython)) {
    /* In the other cases (virtual exception),
       compute and raise the exception now. */
    char args[] = "vvv";
    if (po->pr.val == NULL)
      args[1] = 'l';
    if (po->pr.tb == NULL)
      args[2] = 'l';
    return psyco_generic_call(po, cimpl_raise_virtual, CfNoReturnValue, args,
                              po->pr.exc, po->pr.val, po->pr.tb) != NULL;
  } else
    return true;
}

static code_t *exit_function(PsycoObject *po) {
  vinfo_t **locals_plus;
  vinfo_t **pp;
  Source retsource;
  extra_assert(!po->pr.is_inlining);

  /* clear the stack and the locals */
  locals_plus = LOC_LOCALS_PLUS;
  for (pp = po->vlocals.items + po->vlocals.count; --pp >= locals_plus;)
    if (*pp != NULL) {
      vinfo_decref(*pp, po);
      *pp = NULL;
    }

  if (PycException_Is(po, &EReturn)) {
    /* load the return value */
    vinfo_t *retval = po->pr.val;
    extra_assert(retval != NULL);
    if (!compute_vinfo(retval, po))
      return NULL;
    /* return a new reference */
    consume_reference(po, retval);
    if (retval->array->count > 0) {
      array_delete(retval->array, po);
      retval->array = NullArray;
    }
    retsource = retval->source;
  } else {
    if (!compute_and_raise_exception(po))
      return NULL;
    clear_pseudo_exception(po);
    sk_incref(&psyco_skZero);
    retsource = CompileTime_NewSk(&psyco_skZero); /*to return NULL */
  }

  return psyco_finish_return(po, retsource);
}

/***************************************************************/
/***   the main loop of the interpreter/compiler.            ***/

/* psyco_pycompiler_mainloop() compiles the function,
   writing function entry and exit points if needed, and destroys 'po' when
   it is done */
DEFINEFN
code_t *psyco_pycompiler_mainloop(PsycoObject *po) {
  /* 'stack_a' is the Python stack base pointer */
  vinfo_t **stack_a = po->vlocals.items + po->pr.stack_base;
  int opcode = 0; /* Current opcode */
  int oparg = 0;  /* Current opcode argument, if any */
  code_t *code1;
  int saved_rec_limit;

  /* save and restore the current Python exception throughout compilation */
  PyObject *old_py_exc = PyErr_GetRaisedException();

  /* hack: protection against obscure failures during compilation caused by
     the CPython recursion depth being very close to the limit */
  saved_rec_limit = Py_GetRecursionLimit();
  Py_SetRecursionLimit(saved_rec_limit + 50);

#if HAVE_NEXT_INSTR_POP
  if (po->pr.next_instr < -1) {
    /* there is a pending POP operation to be done */
    POP_DECREF();
    po->pr.next_instr &= ~NEXT_INSTR_POP;
  }
#endif

  while (1) {
    /* 'co' is the code object we are interpreting/compiling */
    PyCodeObject *co = po->pr.co;
    unsigned char *bytecode = (unsigned char *)PyBytes_AS_STRING(co->co_code);
    vinfo_t *u, *v, /* temporary objects    */
        *w, *x;     /* popped off the stack */
    condition_code_t cc;
    /* 'next_instr' is the position in the byte-code of the next instr */
    int next_instr = po->pr.next_instr;
    mergepoint_t *mp =
        psyco_next_merge_point(po->pr.merge_points, next_instr + 1);

    /* main loop */
    while (1) {

      extra_assert(!PycException_Occurred(po));
      psyco_assert_coherent(po); /* this test is expensive */

      /* are we potentially running out of stack space? */
      CHECK_STACK_SPACE();

      /* save 'next_instr' and 'respawn_cnt' */
      SAVE_NEXT_INSTR(next_instr); /* could be optimized, not needed in the
                                      case of an opcode that cannot set
                                      run-time conditions */


      opcode = bytecode[next_instr++];
      oparg = bytecode[next_instr++];
    dispatch_opcode:

      /* Main switch on opcode */

      /* !!IMPORTANT!!
         No operation with side-effects must be performed before we are
         sure the compilation of the current instruction succeeded!
         Indeed, if the compilation is interrupted by a C++ exception,
         it will be restarted by re-running psyco_pycompiler_mainloop()
         and this will restart the compilation of the instruction from
         the beginning. In particular, use POP() with care. Better use
         TOP() to get the arguments off the stack and call POP() at the
         end when you are sure everything when fine. */

      /* All opcodes found here must also be listed in mergepoints.c.
         Python code objects using a bytecode instruction not listed
         in mergepoints.c are never Psyco-ified. */

      switch (opcode) {

        /* case STOP_CODE: this is an error! */

      case POP_TOP:
        POP_DECREF();
        goto fine;

      case ROT_TWO:
        POP(v);
        POP(w);
        PUSH(v);
        PUSH(w);
        goto fine;

      case ROT_THREE:
        POP(v);
        POP(w);
        POP(x);
        PUSH(v);
        PUSH(x);
        PUSH(w);
        goto fine;

      case DUP_TOP:
        v = TOP();
        vinfo_incref(v);
        PUSH(v);
        goto fine;

      case UNARY_POSITIVE:
        x = PsycoNumber_Positive(po, TOP());
        if (x == NULL)
          break;
        POP_DECREF();
        PUSH(x);
        goto fine;

      case UNARY_NEGATIVE:
        x = PsycoNumber_Negative(po, TOP());
        if (x == NULL)
          break;
        POP_DECREF();
        PUSH(x);
        goto fine;

      case UNARY_NOT:
        v = PsycoObject_IsTrue(po, TOP());
        cc = integer_NON_NULL(po, v);
        if (cc == CC_ERROR)
          break;

        cc = INVERT_CC(cc);
        /* turns 'cc' into a virtual Python boolean object */
        x = PsycoBool_FromCondition(po, cc);
        POP_DECREF();
        PUSH(x); /* consumes ref on 'x' */
        goto fine;

      case UNARY_INVERT:
        x = PsycoNumber_Invert(po, TOP());
        if (x == NULL)
          break;
        POP_DECREF();
        PUSH(x);
        goto fine;

      case BINARY_POWER:
        u = psyco_vi_None();
        x = PsycoNumber_Power(po, NTOP(2), NTOP(1), u);
        vinfo_decref(u, po);
        if (x == NULL)
          break;
        POP_DECREF();
        POP_DECREF();
        PUSH(x);
        goto fine;

#define BINARY_OPCODE(opcode, psycofn)                                         \
  case opcode:                                                                 \
    x = psycofn(po, NTOP(2), NTOP(1));                                         \
    if (x == NULL)                                                             \
      break;                                                                   \
    POP_DECREF();                                                              \
    POP_DECREF();                                                              \
    PUSH(x);                                                                   \
    goto fine

      BINARY_OPCODE(BINARY_MULTIPLY, PsycoNumber_Multiply);
      BINARY_OPCODE(BINARY_MODULO, PsycoNumber_Remainder);
      BINARY_OPCODE(BINARY_ADD, PsycoNumber_Add);
      BINARY_OPCODE(BINARY_SUBTRACT, PsycoNumber_Subtract);
      BINARY_OPCODE(BINARY_SUBSCR, PsycoObject_GetItem);
      BINARY_OPCODE(BINARY_LSHIFT, PsycoNumber_Lshift);
      BINARY_OPCODE(BINARY_RSHIFT, PsycoNumber_Rshift);
      BINARY_OPCODE(BINARY_AND, PsycoNumber_And);
      BINARY_OPCODE(BINARY_XOR, PsycoNumber_Xor);
      BINARY_OPCODE(BINARY_OR, PsycoNumber_Or);
      BINARY_OPCODE(BINARY_TRUE_DIVIDE, PsycoNumber_TrueDivide);
      BINARY_OPCODE(BINARY_FLOOR_DIVIDE, PsycoNumber_FloorDivide);
      BINARY_OPCODE(INPLACE_TRUE_DIVIDE, PsycoNumber_InPlaceTrueDivide);
      BINARY_OPCODE(INPLACE_FLOOR_DIVIDE, PsycoNumber_InPlaceFloorDivide);

      case LIST_APPEND:
        w = NTOP(1);
        v = NTOP(oparg + 1);
        if (!PsycoList_Append(po, v, w))
          break;
        POP_DECREF();
        goto fine;

      case INPLACE_POWER:
        u = psyco_vi_None();
        x = PsycoNumber_InPlacePower(po, NTOP(2), NTOP(1), u);
        vinfo_decref(u, po);
        if (x == NULL)
          break;
        POP_DECREF();
        POP_DECREF();
        PUSH(x);
        goto fine;

      BINARY_OPCODE(INPLACE_MULTIPLY, PsycoNumber_InPlaceMultiply);
      BINARY_OPCODE(INPLACE_MODULO, PsycoNumber_InPlaceRemainder);
      BINARY_OPCODE(INPLACE_ADD, PsycoNumber_InPlaceAdd);
      BINARY_OPCODE(INPLACE_SUBTRACT, PsycoNumber_InPlaceSubtract);
      BINARY_OPCODE(INPLACE_LSHIFT, PsycoNumber_InPlaceLshift);
      BINARY_OPCODE(INPLACE_RSHIFT, PsycoNumber_InPlaceRshift);
      BINARY_OPCODE(INPLACE_AND, PsycoNumber_InPlaceAnd);
      BINARY_OPCODE(INPLACE_XOR, PsycoNumber_InPlaceXor);
      BINARY_OPCODE(INPLACE_OR, PsycoNumber_InPlaceOr);

      case STORE_SUBSCR:
        w = NTOP(1);
        v = NTOP(2);
        u = NTOP(3);
        /* v[w] = u */
        if (!PsycoObject_SetItem(po, v, w, u))
          break;
        POP_DECREF();
        POP_DECREF();
        POP_DECREF();
        goto fine;

      case DELETE_SUBSCR:
        w = NTOP(1);
        v = NTOP(2);
        /* del v[w] */
        if (!PsycoObject_SetItem(po, v, w, NULL))
          break;
        POP_DECREF();
        POP_DECREF();
        goto fine;

      case RAISE_VARARGS:
        switch (oparg) {
        case 0:
          psyco_generic_call(po, cimpl_reraise, CfPyErrAlways, "");
          break;
        case 1:
          psyco_generic_call(po, cimpl_raise, CfPyErrAlways, "vl", NTOP(1),
                             NULL);
          break;
        case 2:
          psyco_generic_call(po, cimpl_raise, CfPyErrAlways, "vv", NTOP(2),
                             NTOP(1));
          break;
        default:
          PycException_SetString(po, PyExc_SystemError,
                                 "bad RAISE_VARARGS oparg");
        }
        break;

        /*MISSING_OPCODE(LOAD_LOCALS);*/

      case RETURN_VALUE:
        POP(v);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&EReturn)), v);
        break;

#ifdef RETURN_NONE
        /* This opcode was temporarily added to the Python 2.3 CVS.
           Now it is gone again, so the following will probably
           never be compiled into Psyco anyway. */
      case RETURN_NONE:
        v = psyco_vi_None();
        PycException_Raise(po, vinfo_new(VirtualTime_New(&EReturn)), v);
        break;
#endif

#ifdef NOP
      case NOP:
        goto fine;
#endif

        /*MISSING_OPCODE(YIELD_VALUE);*/
        /*MISSING_OPCODE(EXEC_STMT);*/

      case UNPACK_SEQUENCE: {
        int i;
        void *cimpl_unpack;
        PyTypeObject *vtp;

        v = TOP();
        vtp = Psyco_NeedType(po, v);
        if (vtp == NULL)
          break;

        if (PyType_TypeCheck(vtp, &PyTuple_Type)) {
          /* shortcut: is this a virtual tuple?
                       of the correct length? */
          if (PsycoTuple_Load(v) != oparg) {

            /* No, fall back to the default path:
               load the size, compare it with oparg,
               and if they match proceed by loading the
               tuple item by item into the stack. */
            vinfo_t *vsize;
            vsize = psyco_get_const(po, v, FIX_size);
            if (vsize == NULL)
              break;

            /* check the size */
            cc = integer_cmp_i(po, vsize, oparg, Py_NE);
            if (cc == CC_ERROR)
              break;
            if (runtime_condition_f(po, cc)) {
              PycException_SetString(po, PyExc_ValueError,
                                     "unpack tuple of wrong size");
              break;
            }

            /* make sure the tuple data is loaded */
            for (i = oparg; i--;) {
              w = psyco_get_nth_const(po, v, TUPLE_ob_item, i);
              if (w == NULL)
                break;
            }
            if (i >= 0)
              break;
          }
          /* copy the tuple items into the stack */
          POP(v);
          for (i = oparg; i--;) {
            w = PsycoTuple_GET_ITEM(v, i);
            vinfo_incref(w);
            PUSH(w);
            /* in case the tuple is freed while its items
               are still in use: */
            need_reference(po, w);
          }
          vinfo_decref(v, po);
          goto fine;
        }

        if (PyType_TypeCheck(vtp, &PyList_Type))
          cimpl_unpack = cimpl_unpack_list;
        else
          cimpl_unpack = cimpl_unpack_iterable;

        {
          vinfo_array_t *array = array_new(oparg);
          if (!psyco_generic_call(po, cimpl_unpack, CfCommonIntZeroOk, "vlA", v,
                                  oparg, array)) {
            array_release(array);
            break;
          }
          POP_DECREF();
          for (i = oparg; i--;)
            PUSH(array->items[i]);
          array_release(array);
          goto fine;
        }
      }

      case STORE_ATTR: {
        bool ok;
        w = vinfo_new(CompileTime_New(((long)GETNAMEV(oparg))));
        ok = PsycoObject_SetAttr(po, TOP(), w, NTOP(2)); /* v.w = u */
        vinfo_decref(w, po);
        if (!ok)
          break;
        POP_DECREF();
        POP_DECREF();
        goto fine;
      }

      case DELETE_ATTR: {
        bool ok;
        w = vinfo_new(CompileTime_New(((long)GETNAMEV(oparg))));
        ok = PsycoObject_SetAttr(po, TOP(), w, NULL); /* del v.w */
        vinfo_decref(w, po);
        if (!ok)
          break;
        POP_DECREF();
        goto fine;
      }

      case STORE_NAME:
        /* only for modules: we can only reach this point
           for code objects compiled from frames where
           f_locals == f_globals */
        /* fall through */
      case STORE_GLOBAL: {
        PyObject *w = GETNAMEV(oparg);
        mark_varying(po, w);
        if (!psyco_generic_call(po, PyDict_SetItem, CfCommonIntZeroOk, "vlv",
                                LOC_GLOBALS, w, TOP()))
          break;
        POP_DECREF();
        goto fine;
      }

      case DELETE_NAME:
        /* only for modules: we can only reach this point
           for code objects compiled from frames where
           f_locals == f_globals */
        /* fall through */
      case DELETE_GLOBAL: {
        PyObject *w = GETNAMEV(oparg);
        mark_varying(po, w);
        if (runtime_NON_NULL_f(po, psyco_generic_call(po, PyDict_DelItem,
                                                      CfReturnTypeInt, "vl",
                                                      LOC_GLOBALS, w))) {
          PycException_SetFormat(po, PyExc_NameError, GLOBAL_NAME_ERROR_MSG,
                                 PyUnicode_AsUTF8(w));
          break;
        }
        goto fine;
      }

      case LOAD_CONST:
        /* reference borrowed from the code object */
        v = vinfo_new(CompileTime_New((long)GETCONST(oparg)));
        PUSH(v);
        goto fine;

      case LOAD_NAME:
        /* only for modules: we can only reach this point
           for code objects compiled from frames where
           f_locals == f_globals */
        /* fall through */
      case LOAD_GLOBAL: {
        PyObject *namev = GETNAMEV(oparg);
        /* XXX tony: Add back a fast implementation of this for the case when
          globals is known at compile-time.

          This could use PyDictObject's ma_version_tag to test that the
          globals dict hasn't changed. The found value would be cached
          in the compiled code.

          It would need to respaswn if it changes to recompile with a different
          value, and it would need to deoptimise if it changed a lot.

          To be correct there would also need to be a way to detect
          shadowing of global variables, I think? */

        /* else { Globals dict is unknown at compile-time } */
        v = psyco_generic_call(po, cimpl_load_global, CfCommonNewRefPyObject,
                               "vl", LOC_GLOBALS, namev);
        if (v == NULL)
          break;
        PUSH(v);
        goto fine;
      }

      case LOAD_FAST:
        x = GETLOCAL(oparg);
        /* a local variable can only be unbound if its
           value is known to be (PyObject*)NULL. A run-time
           or virtual value is always non-NULL. */
        if (psyco_knowntobe(x, 0)) {
          PyObject *namev;
          namev = PyTuple_GetItem(co->co_varnames, oparg);
          PycException_SetFormat(po, PyExc_UnboundLocalError,
                                 UNBOUNDLOCAL_ERROR_MSG,
                                 PyUnicode_AsUTF8(namev));
          break;
        }
        vinfo_incref(x);
        PUSH(x);
        goto fine;

      case STORE_FAST:
        POP(v);
        SETLOCAL(oparg, v);
        goto fine;

      case DELETE_FAST:
        x = GETLOCAL(oparg);
        /* a local variable can only be unbound if its
           value is known to be (PyObject*)NULL. A run-time
           or virtual value is always non-NULL. */
        if (psyco_knowntobe(x, 0)) {
          PyObject *namev;
          namev = PyTuple_GetItem(co->co_varnames, oparg);
          PycException_SetFormat(po, PyExc_UnboundLocalError,
                                 UNBOUNDLOCAL_ERROR_MSG,
                                 PyUnicode_AsUTF8(namev));
          break;
        }

        u = psyco_vi_Zero();
        SETLOCAL(oparg, u);
        goto fine;

        /*MISSING_OPCODE(LOAD_CLOSURE);
          MISSING_OPCODE(LOAD_DEREF);
          MISSING_OPCODE(STORE_DEREF);*/

      case BUILD_TUPLE:
        v = PsycoTuple_New(oparg, STACK_POINTER() - oparg);
        while (oparg--)
          POP_DECREF();
        PUSH(v);
        goto fine;

      case BUILD_LIST:
        v = PsycoList_New(po, oparg, STACK_POINTER() - oparg);
        if (v == NULL)
          break;
        while (oparg--)
          POP_DECREF();
        PUSH(v);
        goto fine;

      case BUILD_MAP:
        v = PsycoDict_NewPresized(po, oparg);
        if (v == NULL)
          break;
        PUSH(v);
        goto fine;

#ifdef STORE_MAP
      case STORE_MAP:
        w = NTOP(1);                         /* key */
        u = NTOP(2);                         /* value */
        v = NTOP(3);                         /* dict */
        if (!PsycoDict_SetItem(po, v, w, u)) /* v[w] = u */
          break;
        POP_DECREF();
        POP_DECREF();
        goto fine;
#endif

#ifdef MAP_ADD
      case MAP_ADD:
        w = NTOP(1);                         /* key */
        u = NTOP(2);                         /* value */
        v = NTOP(2 + oparg);                 /* dict */
        if (!PsycoDict_SetItem(po, v, w, u)) /* v[w] = u */
          break;
        POP_DECREF();
        POP_DECREF();
        goto fine;
#endif

        /*MISSING_OPCODE(BUILD_SET);
          MISSING_OPCODE(SET_ADD);*/

      case LOAD_ATTR:
        w = vinfo_new(CompileTime_New(((long)GETNAMEV(oparg))));
        x = PsycoObject_GetAttr(po, TOP(), w); /* v.w */
        vinfo_decref(w, po);
        if (x == NULL)
          break;
        POP_DECREF();
        PUSH(x);
        goto fine;

      case COMPARE_OP: {
        condition_code_t cc = CC_ERROR;
        w = TOP();
        v = NTOP(2);
        switch (oparg) {

        case PyCmp_IS: /* pointer comparison */
          cc = integer_cmp(po, v, w, Py_EQ);
          break;

        case PyCmp_IS_NOT: /* pointer comparison */
          cc = integer_cmp(po, v, w, Py_NE);
          break;

        case PyCmp_IN:
        case PyCmp_NOT_IN:
          x = PsycoSequence_Contains(po, w, v);
          cc = integer_NON_NULL(po, x);
          if (oparg == PyCmp_NOT_IN && cc != CC_ERROR)
            cc = INVERT_CC(cc);
          break;

        case PyCmp_EXC_MATCH:
          x = psyco_generic_call(po, PyErr_GivenExceptionMatches,
                                 CfPure | CfReturnTypeInt, "vv", v, w);
          cc = integer_NON_NULL(po, x);
          break;

        default:
          x = PsycoObject_RichCompare(po, v, w, oparg);
          goto compare_done;
        }

        if (cc == CC_ERROR)
          break;

        /* turns 'cc' into a virtual Python boolean object */
        x = PsycoBool_FromCondition(po, cc);

      compare_done:
        if (x == NULL)
          break;
        POP_DECREF();
        POP_DECREF();
        PUSH(x); /* consumes ref on x */
        goto fine;
      }

      case IMPORT_NAME: {
        PyObject *w = GETNAMEV(oparg);
#if !VERYCONVOLUTED_IMPORT_NAME /* Python < 2.5 */
        x = psyco_generic_call(po, cimpl_import_name, CfCommonNewRefPyObject,
                               "vlv", LOC_GLOBALS, w, TOP());
        if (x == NULL)
          break;
        POP_DECREF();
#else
        v = TOP();
        u = NTOP(2);
        x = psyco_generic_call(po, cimpl_import_name, CfCommonNewRefPyObject,
                               "vlvv", LOC_GLOBALS, w, v, u);
        if (x == NULL)
          break;
        POP_DECREF();
        POP_DECREF();
#endif
        PUSH(x);
        goto fine;
      }

      case IMPORT_STAR: {
        /* only for modules: we can only reach this point
           for code objects compiled from frames where
           f_locals == f_globals */
        x = psyco_generic_call(po, cimpl_import_all_from,
                               CfReturnTypeInt | CfPyErrIfNonNull, "vv",
                               LOC_GLOBALS, TOP());
        if (x == NULL)
          break;
        vinfo_decref(x, po);
        POP_DECREF();
        goto fine;
      }

      case IMPORT_FROM: {
        PyObject *name = GETNAMEV(oparg);
        w = vinfo_new(CompileTime_New(((long)name)));
        v = TOP();
        x = PsycoObject_GetAttr(po, v, w);
        vinfo_decref(w, po);
        if (x == NULL) {
          extra_assert(PycException_Occurred(po));

          /* catch PyExc_AttributeError */
          v = PycException_Matches(po, PyExc_AttributeError);
          if (runtime_NON_NULL_t(po, v) == true) {
            PycException_SetFormat(po, PyExc_ImportError,
                                   "cannot import name %.230s",
                                   PyUnicode_AsUTF8(name));
          }
          break;
        }
        PUSH(x);
        goto fine;
      }

      case JUMP_FORWARD:
        JUMPBY(oparg);
        mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
        goto fine;

#if HAVE_NEXT_INSTR_POP /* Python >= 2.7 */
      case JUMP_IF_TRUE_OR_POP:
      case JUMP_IF_FALSE_OR_POP:
      case POP_JUMP_IF_FALSE:
      case POP_JUMP_IF_TRUE:
#else
      case JUMP_IF_TRUE:
      case JUMP_IF_FALSE:
#endif
        /* This code is very different from the original
           interpreter's, because we generally do not know the
           outcome of PyObject_IsTrue(). In the case of JUMP_IF_xxx
           we must be prepared to have to compile the two possible
           paths. */
        cc = integer_NON_NULL(po, PsycoObject_IsTrue(po, TOP()));
        if (cc == CC_ERROR)
          break;
#if HAVE_NEXT_INSTR_POP
        if (opcode == JUMP_IF_FALSE_OR_POP || opcode == POP_JUMP_IF_FALSE)
#else
        if (opcode == JUMP_IF_FALSE)
#endif
          cc = INVERT_CC(cc);
        if ((int)cc < CC_TOTAL) {
          /* compile the beginning of the "if true" path */
          int current_instr = next_instr;
#if HAVE_NEXT_INSTR_POP
          JUMPTO(oparg);
          /* this is the case where we jump */
          if (opcode == POP_JUMP_IF_FALSE || opcode == POP_JUMP_IF_TRUE)
            next_instr |= NEXT_INSTR_POP;
#else
          JUMPBY(oparg);
#endif
          SAVE_NEXT_INSTR(next_instr);
          psyco_compile_cond(
              po, psyco_exact_merge_point(po->pr.merge_points, next_instr), cc);
          next_instr = current_instr;
        } else if (cc == CC_ALWAYS_TRUE) {
#if HAVE_NEXT_INSTR_POP
          JUMPTO(oparg); /* always jump */
          /* this is the case where we jump */
          if (opcode == POP_JUMP_IF_FALSE || opcode == POP_JUMP_IF_TRUE)
            POP_DECREF();
#else
          JUMPBY(oparg); /* always jump */
#endif
          mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
          goto fine;
        } else
          ; /* never jump */
#if HAVE_NEXT_INSTR_POP
        /* this is the case where we don't jump */
        POP_DECREF();
#endif
        goto fine;

      case JUMP_ABSOLUTE:
        JUMPTO(oparg);
        mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
        goto fine;

      case GET_ITER:
        x = PsycoObject_GetIter(po, TOP());
        if (x == NULL)
          break;
        POP_DECREF();
        PUSH(x);
        goto fine;

      case FOR_ITER:
        v = PsycoIter_Next(po, TOP());
        if (v != NULL) {
          /* iterator not exhausted */
          PUSH(v);
        } else {
          extra_assert(PycException_Occurred(po));

          /* catch PyExc_StopIteration */
          v = PycException_Matches(po, PyExc_StopIteration);
          if (runtime_NON_NULL_t(po, v) == true) {
            /* iterator ended normally */
            PycException_Clear(po);
            POP_DECREF();
            JUMPBY(oparg);
            mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
          } else
            break; /* any other exception, or error in
                      runtime_NON_NULL_t() */
        }
        goto fine;

      case CALL_FUNCTION:
      case CALL_FUNCTION_KW: {
        int i, stack_to_pop;
        x = psyco_ext_do_calls(po, opcode, oparg, STACK_POINTER(),
                               &stack_to_pop);
        if (x == NULL)
          break;

        /* clean up the stack (remove args and func) */
        for (i = stack_to_pop; i--;)
          POP_DECREF();
        PUSH(x);
        goto fine;
      }

        /*MISSING_OPCODE(MAKE_CLOSURE);*/

      case MAKE_FUNCTION:
        x = PsycoFunction_NewWithQualName(po, NTOP(2), LOC_GLOBALS, NTOP(1));
        POP_DECREF();
        POP_DECREF();
        if (x == NULL)
          break;
        if (oparg & 0x08) {
          POP(x->array->items[iFUNC_CLOSURE]);
          if(!psyco_forking(po, x->array->items[iFUNC_CLOSURE]->array)) 
            break;
        }
        if (oparg & 0x04) {
          POP(x->array->items[iFUNC_ANNOTATIONS]);
          if(!psyco_forking(po, x->array->items[iFUNC_ANNOTATIONS]->array)) 
            break;
        }
        if (oparg & 0x02) {
          POP(x->array->items[iFUNC_KWDEFAULTS]);
          if(!psyco_forking(po, x->array->items[iFUNC_KWDEFAULTS]->array)) 
            break;
        }
        if (oparg & 0x01) {
          POP(x->array->items[iFUNC_DEFAULTS]);
          if(!psyco_forking(po, x->array->items[iFUNC_DEFAULTS]->array)) 
            break;
        }

        PUSH(x);
        goto fine;

      case BUILD_SLICE:
        if (oparg == 3) {
          w = NTOP(1);
          v = NTOP(2);
          u = NTOP(3);
        } else {
          w = psyco_vi_Zero();
          v = NTOP(1);
          u = NTOP(2);
        }
        x = psyco_generic_call(po, PySlice_New, CfCommonNewRefPyObject, "vvv",
                               u, v, w);
        if (oparg != 3)
          vinfo_decref(w, po);
        if (x == NULL)
          break;
        Psyco_AssertType(po, x, &PySlice_Type);
        if (oparg == 3)
          POP_DECREF(); /* w */
        POP_DECREF();   /* v */
        POP_DECREF();   /* u */
        PUSH(x);
        goto fine;

      case EXTENDED_ARG:
        opcode = bytecode[next_instr++];
        oparg = oparg << 8 | bytecode[next_instr++];;
        goto dispatch_opcode;

      default:
        fprintf(stderr, "XXX opcode: %d\n", opcode);
        Py_FatalError("unknown opcode");

      } /* switch (opcode) */

      /* Exit if an error occurred */
      if (PycException_Occurred(po))
        break;

    fine:
      extra_assert(!PycException_Occurred(po));
      extra_assert(mp ==
                   psyco_next_merge_point(po->pr.merge_points, next_instr));

      /* are we running out of space in the current code buffer? */
      if ((po->codelimit - po->code) < BUFFER_MARGIN) {
        if (is_respawning(po)) {
          /* when respawning, just forget everything we
             wrote so far and come back to the beginning
             again */
          PsycoObject_EmergencyCodeRoom(po);
        } else {
          /* normal case: save the current position, and
             stop compilation. When this point is reached
             at run-time, compilation will go on in a
             new buffer. */
          SAVE_NEXT_INSTR(next_instr);
          if (mp->bytecode_position != next_instr)
            mp = NULL;
          code1 = psyco_compile(po, mp, false);
          goto finished;
        }
      }

      /* mark merge points via a call to psyco_compile() */
      if (mp->bytecode_position == next_instr) {
        extra_assert(!is_respawning(po));
        SAVE_NEXT_INSTR(next_instr);
        /* simplify the po->vlocals array */
        if (!psyco_limit_nested_weight(po, &po->vlocals, NWI_NORMAL,
                                       NESTED_WEIGHT_END))
          break;
        psyco_delete_unused_vars(po, &mp->entries);
        code1 = psyco_compile(po, mp, true);
        if (code1 != NULL)
          goto finished;
        mp++;
      }
    } /* end of the main loop, exit if pseudo-exception */

    psyco_assert_coherent(po);

    /* check for the 'promotion' pseudo-exception.
       This is the only case in which the instruction
       causing the exception is restarted. */
    if (is_virtualtime(po->pr.exc->source) &&
        psyco_vsource_is_promotion(po->pr.exc->source)) {
      c_promotion_t *promotion =
          (c_promotion_t *)VirtualTime_Get(po->pr.exc->source);
      vinfo_t *promote_me = po->pr.val;
      /* NOTE: we assume that 'promote_me' is a member of the
         'po->vlocals' arrays, so that we can safely DECREF it
         now without actually releasing it. If this assumption
         is false, the psyco_finish_xxx() calls below will give
         unexpected results. */
      assert_array_contains_nonct(&po->vlocals, promote_me);
      clear_pseudo_exception(po);
      code1 = psyco_finish_promotion(po, promote_me, promotion->pflags);
      goto finished;
    }

    /* check for the 'inline' pseudo-exception. */
    if (PycException_Is(po, &EInline)) {
      vinfo_t *v;

      /* po->pr.val->array contains the new sub-frame that we
         should now start to compile, inlined into the parent frame */
      extra_assert(!po->pr.is_inlining);
      /* store po->vlocals away */
      v = psyco_save_inline_po(po);
      /* copy po->pr.val->array to po->vlocals */
      po = psyco_restore_inline_po(po, &po->pr.val->array);
      stack_a = po->vlocals.items + po->pr.stack_base;
      /* save the copy of the previous po->vlocals to LOC_INLINING */
      extra_assert(LOC_INLINING == NULL);
      LOC_INLINING = v;
      po->pr.is_inlining = true;
      /* go on with compilation */
      clear_pseudo_exception(po);
      continue;
    }

    /* At this point, we got a real pseudo-exception. */

    if (PycException_IsPython(po)) {
      /* log traceback info for real Python exceptions */
      PsycoTraceBack_Here(po, po->pr.next_instr);
    }

    /* All exceptions raised inside an inlined frame are passed to the
       parent (neither exception handlers nor loops are allowed in
       inlinable code objects). */
    if (po->pr.is_inlining) {
      /* unwind the inlined frame by restoring the parent one */
      vinfo_t *v = LOC_INLINING;
      LOC_INLINING = NULL;
      po = psyco_restore_inline_po(po, &v->array);
      stack_a = po->vlocals.items + po->pr.stack_base;
      vinfo_decref(v, po);
      po->pr.is_inlining = false;

      if (PycException_Is(po, &EReturn)) {
        /* caught EReturn from the inlined frame */

        /* 'po' is now in the parent frame, pointing to the instruction
           (typically CALL_FUNCTION) which triggered the inline
           compilation in the first place.  We restart this instruction
           entierely.  With almost no code emitted we should reach the
           psyco_call_pyfunc() again, which will at that point return
           the expected result.  To this end we save the result in
           LOC_INLINING.  It might be exceptionally possible that the
           restarting CALL_FUNCTION does not reach psyco_call_pyfunc()
           again in some cases; this hopefully corresponds to cases
           that can never occur at run-time.  The waste of code is
           minimal. */
        LOC_INLINING = po->pr.val;
        po->pr.val = NULL;
        clear_pseudo_exception(po);
        need_reference(po, LOC_INLINING); /* see test5.makeSelection() */
        continue;
      }

      if (PycException_IsPython(po) && compute_and_raise_exception(po)) {
        /* force the exception to be recorded on inner frame
           before we can record its traceback on the parent frame */
        clear_pseudo_exception(po);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
        PsycoTraceBack_Here(po, po->pr.next_instr);
      }
    }

    /* End the function */
    break;
  }

  /* function return (either by RETURN or by exception). */
  while ((code1 = exit_function(po)) == NULL) {
    /* If LOC_EXCEPTION is still set after exit_function(), it
       means an exception was raised while handling the function
       return... In this case, we do a function return again,
       this time with the newly raised exception. XXX make sure
       this loop cannot be endless */
  }

finished:
#if ALL_CHECKS
  if (PyErr_Occurred()) {
    fprintf(stderr, "psyco: unexpected Python exception during compilation:\n");
    PyErr_WriteUnraisable(Py_None);
  }
#endif

  Py_SetRecursionLimit(saved_rec_limit);

  PyErr_SetRaisedException(old_py_exc);
  return code1;
}
