#include "pycompiler.h"
#include "../bytecode.h"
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
#include "pyframe.h"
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

/* If the current Python exception is virtual, raise it for real */
static bool raise_virtual_exception(PsycoObject *po) {
  if (!PycException_Is(po, &ERtPython)) {
    if (psyco_generic_call(po, PyErr_SetObject, CfNoReturnValue,
                           po->pr.val == NULL ? "vl" : "vv", po->pr.exc,
                           po->pr.val) == NULL)
      return false;
    clear_pseudo_exception(po);
    PycException_Raise(po, vinfo_new(VirtualTime_New(&ERtPython)), NULL);
  }
  return true;
}

static void cimpl_add_traceback(PyCodeObject *code, PyObject *globals,
                                int lasti) {
  PyObject *raised = PyErr_GetRaisedException();
  PyFrameObject *f = PyFrame_New(PyThreadState_Get(), code, globals, NULL);
  if (f == NULL) {
    /* the new error replaces the exception */
    Py_DECREF(raised);
    return;
  }
  f->f_frame->instr_ptr = _PyCode_CODE(code) + lasti / CODE_UNIT;
  PyErr_SetRaisedException(raised);
  PyTraceBack_Here(f);
  Py_DECREF(f);
}

/* record a traceback entry for the current Python exception */
PSY_INLINE void PsycoTraceBack_Here(PsycoObject *po, int lasti) {
  if (raise_virtual_exception(po))
    psyco_generic_call(po, cimpl_add_traceback, CfNoReturnValue, "lvl",
                       (long)po->pr.co, LOC_GLOBALS, (long)lasti);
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

/* raise
   Reraising doesn't add this line to the traceback, but a new error does */
static void cimpl_reraise(PyCodeObject *code, PyObject *globals, int lasti) {
  PyObject *value = PyErr_GetHandledException();
  if (value == NULL) {
    PyErr_SetString(PyExc_RuntimeError, "No active exception to reraise");
    cimpl_add_traceback(code, globals, lasti);
  } else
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
                                   PyObject *fromlist, PyObject *fitharg) {
  PyObject *w;
  PyObject *x = PyDict_GetItemString(psy_get_builtins(globals), "__import__");
  if (x == NULL) {
    PyErr_SetString(PyExc_ImportError, "__import__ not found");
    return NULL;
  }
  if (PyLong_AsLong(fitharg) != -1 || PyErr_Occurred())
    w = PyTuple_Pack(5, name, globals, Py_None, fromlist, fitharg);
  else
    w = Py_BuildValue("(OOOO)", name, globals, Py_None, fromlist);
  if (w == NULL)
    return NULL;
  x = PyObject_CallObject(x, w);
  Py_DECREF(w);
  return x;
}

/***************************************************************/
/***                         Main loop                         ***/
/***************************************************************/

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
    if (!raise_virtual_exception(po))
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
  instruction_t instr;
  code_t *code1;
  int saved_rec_limit;

  /* save and restore the current Python exception throughout compilation */
  PyObject *old_py_exc = PyErr_GetRaisedException();

  /* hack: protection against obscure failures during compilation caused by
     the CPython recursion depth being very close to the limit */
  saved_rec_limit = Py_GetRecursionLimit();
  Py_SetRecursionLimit(saved_rec_limit + 50);

  if (po->pr.next_instr < -1) {
    /* there is a pending POP operation to be done */
    POP_DECREF();
    po->pr.next_instr &= ~NEXT_INSTR_POP;
  }

  while (1) {
    /* 'co' is the code object we are interpreting/compiling */
    PyCodeObject *co = po->pr.co;
    const unsigned char *bytecode = get_bytecode(co);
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

      instr = read_instruction(bytecode, next_instr);
      next_instr = instr.next;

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

      switch (instr.opcode) {

        /* case STOP_CODE: this is an error! */

      case POP_TOP:
        POP_DECREF();
        goto fine;

      case ROT_TWO: {
        vinfo_t *first, *second;
        POP(first);
        POP(second);
        PUSH(first);
        PUSH(second);
        goto fine;
      }

      case ROT_THREE: {
        vinfo_t *first, *second, *third;
        POP(first);
        POP(second);
        POP(third);
        PUSH(first);
        PUSH(third);
        PUSH(second);
        goto fine;
      }

      case DUP_TOP: {
        vinfo_t *value = TOP();
        vinfo_incref(value);
        PUSH(value);
        goto fine;
      }

      case UNARY_NEGATIVE: {
        vinfo_t *result = PsycoNumber_Negative(po, TOP());
        if (result == NULL)
          break;
        POP_DECREF();
        PUSH(result);
        goto fine;
      }

      case UNARY_NOT: {
        vinfo_t *result;
        cc = integer_NON_NULL(po, PsycoObject_IsTrue(po, TOP()));
        if (cc == CC_ERROR)
          break;

        cc = INVERT_CC(cc);
        /* turns 'cc' into a virtual Python boolean object */
        result = PsycoBool_FromCondition(po, cc);
        POP_DECREF();
        PUSH(result); /* consumes ref on 'result' */
        goto fine;
      }

      case UNARY_INVERT: {
        vinfo_t *result = PsycoNumber_Invert(po, TOP());
        if (result == NULL)
          break;
        POP_DECREF();
        PUSH(result);
        goto fine;
      }

      case BINARY_POWER: {
        vinfo_t *none = psyco_vi_None();
        vinfo_t *result = PsycoNumber_Power(po, NTOP(2), NTOP(1), none);
        vinfo_decref(none, po);
        if (result == NULL)
          break;
        POP_DECREF();
        POP_DECREF();
        PUSH(result);
        goto fine;
      }

#define BINARY_OPCODE(opcode, psycofn)                                         \
  case opcode: {                                                               \
    vinfo_t *result = psycofn(po, NTOP(2), NTOP(1));                           \
    if (result == NULL)                                                        \
      break;                                                                   \
    POP_DECREF();                                                              \
    POP_DECREF();                                                              \
    PUSH(result);                                                              \
    goto fine;                                                                 \
  }

      BINARY_OPCODE(BINARY_MULTIPLY, PsycoNumber_Multiply)
      BINARY_OPCODE(BINARY_MODULO, PsycoNumber_Remainder)
      BINARY_OPCODE(BINARY_ADD, PsycoNumber_Add)
      BINARY_OPCODE(BINARY_SUBTRACT, PsycoNumber_Subtract)
      BINARY_OPCODE(BINARY_SUBSCR, PsycoObject_GetItem)
      BINARY_OPCODE(BINARY_LSHIFT, PsycoNumber_Lshift)
      BINARY_OPCODE(BINARY_RSHIFT, PsycoNumber_Rshift)
      BINARY_OPCODE(BINARY_AND, PsycoNumber_And)
      BINARY_OPCODE(BINARY_XOR, PsycoNumber_Xor)
      BINARY_OPCODE(BINARY_OR, PsycoNumber_Or)
      BINARY_OPCODE(BINARY_TRUE_DIVIDE, PsycoNumber_TrueDivide)
      BINARY_OPCODE(BINARY_FLOOR_DIVIDE, PsycoNumber_FloorDivide)
      BINARY_OPCODE(INPLACE_TRUE_DIVIDE, PsycoNumber_InPlaceTrueDivide)
      BINARY_OPCODE(INPLACE_FLOOR_DIVIDE, PsycoNumber_InPlaceFloorDivide)

      case LIST_APPEND: {
        vinfo_t *item = NTOP(1);
        vinfo_t *list = NTOP(1 + instr.oparg);
        if (!PsycoList_Append(po, list, item))
          break;
        POP_DECREF();
        goto fine;
      }

      case INPLACE_POWER: {
        vinfo_t *none = psyco_vi_None();
        vinfo_t *result = PsycoNumber_InPlacePower(po, NTOP(2), NTOP(1), none);
        vinfo_decref(none, po);
        if (result == NULL)
          break;
        POP_DECREF();
        POP_DECREF();
        PUSH(result);
        goto fine;
      }

      BINARY_OPCODE(INPLACE_MULTIPLY, PsycoNumber_InPlaceMultiply)
      BINARY_OPCODE(INPLACE_MODULO, PsycoNumber_InPlaceRemainder)
      BINARY_OPCODE(INPLACE_ADD, PsycoNumber_InPlaceAdd)
      BINARY_OPCODE(INPLACE_SUBTRACT, PsycoNumber_InPlaceSubtract)
      BINARY_OPCODE(INPLACE_LSHIFT, PsycoNumber_InPlaceLshift)
      BINARY_OPCODE(INPLACE_RSHIFT, PsycoNumber_InPlaceRshift)
      BINARY_OPCODE(INPLACE_AND, PsycoNumber_InPlaceAnd)
      BINARY_OPCODE(INPLACE_XOR, PsycoNumber_InPlaceXor)
      BINARY_OPCODE(INPLACE_OR, PsycoNumber_InPlaceOr)

      case STORE_SUBSCR: {
        vinfo_t *key = NTOP(1);
        vinfo_t *container = NTOP(2);
        vinfo_t *value = NTOP(3);
        if (!PsycoObject_SetItem(po, container, key, value))
          break;
        POP_DECREF();
        POP_DECREF();
        POP_DECREF();
        goto fine;
      }

      case DELETE_SUBSCR: {
        vinfo_t *key = NTOP(1);
        vinfo_t *container = NTOP(2);
        if (!PsycoObject_SetItem(po, container, key, NULL))
          break;
        POP_DECREF();
        POP_DECREF();
        goto fine;
      }

      case RAISE_VARARGS:
        switch (instr.oparg) {
        case 0:
          psyco_generic_call(po, cimpl_reraise, CfPyErrAlways, "lvl", (long)co,
                             LOC_GLOBALS, (long)po->pr.next_instr);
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

      case RETURN_VALUE: {
        vinfo_t *value;
        POP(value);
        PycException_Raise(po, vinfo_new(VirtualTime_New(&EReturn)), value);
        break;
      }

      case NOP:
        goto fine;

      case UNPACK_SEQUENCE: {
        int i;
        void *cimpl_unpack;
        vinfo_t *sequence = TOP();
        PyTypeObject *type = Psyco_NeedType(po, sequence);
        if (type == NULL)
          break;

        if (PyType_TypeCheck(type, &PyTuple_Type)) {
          /* shortcut: is this a virtual tuple?
                       of the correct length? */
          if (PsycoTuple_Load(sequence) != instr.oparg) {

            /* No, fall back to the default path:
               load the size, compare it with oparg,
               and if they match proceed by loading the
               tuple item by item into the stack. */
            vinfo_t *size = psyco_get_const(po, sequence, FIX_size);
            if (size == NULL)
              break;

            /* check the size */
            cc = integer_cmp_i(po, size, instr.oparg, Py_NE);
            if (cc == CC_ERROR)
              break;
            if (runtime_condition_f(po, cc)) {
              PycException_SetString(po, PyExc_ValueError,
                                     "unpack tuple of wrong size");
              break;
            }

            /* make sure the tuple data is loaded */
            for (i = instr.oparg; i--;) {
              if (psyco_get_nth_const(po, sequence, TUPLE_ob_item, i) == NULL)
                break;
            }
            if (i >= 0)
              break;
          }
          /* copy the tuple items into the stack */
          POP(sequence);
          for (i = instr.oparg; i--;) {
            vinfo_t *item = PsycoTuple_GET_ITEM(sequence, i);
            vinfo_incref(item);
            PUSH(item);
            /* in case the tuple is freed while its items
               are still in use: */
            need_reference(po, item);
          }
          vinfo_decref(sequence, po);
          goto fine;
        }

        if (PyType_TypeCheck(type, &PyList_Type))
          cimpl_unpack = cimpl_unpack_list;
        else
          cimpl_unpack = cimpl_unpack_iterable;

        {
          vinfo_array_t *array = array_new(instr.oparg);
          if (!psyco_generic_call(po, cimpl_unpack, CfCommonIntZeroOk, "vlA",
                                  sequence, instr.oparg, array)) {
            array_release(array);
            break;
          }
          POP_DECREF();
          for (i = instr.oparg; i--;)
            PUSH(array->items[i]);
          array_release(array);
          goto fine;
        }
      }

      case STORE_ATTR: {
        vinfo_t *object = TOP();
        vinfo_t *value = NTOP(2);
        bool ok;
        vinfo_t *name =
            vinfo_new(CompileTime_New(((long)GETNAMEV(instr.oparg))));
        ok = PsycoObject_SetAttr(po, object, name, value);
        vinfo_decref(name, po);
        if (!ok)
          break;
        POP_DECREF();
        POP_DECREF();
        goto fine;
      }

      case DELETE_ATTR: {
        bool ok;
        vinfo_t *name =
            vinfo_new(CompileTime_New(((long)GETNAMEV(instr.oparg))));
        ok = PsycoObject_SetAttr(po, TOP(), name, NULL);
        vinfo_decref(name, po);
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
        PyObject *name = GETNAMEV(instr.oparg);
        mark_varying(po, name);
        if (!psyco_generic_call(po, PyDict_SetItem, CfCommonIntZeroOk, "vlv",
                                LOC_GLOBALS, name, TOP()))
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
        PyObject *name = GETNAMEV(instr.oparg);
        mark_varying(po, name);
        if (runtime_NON_NULL_f(po, psyco_generic_call(po, PyDict_DelItem,
                                                      CfReturnTypeInt, "vl",
                                                      LOC_GLOBALS, name))) {
          PycException_SetFormat(po, PyExc_NameError, GLOBAL_NAME_ERROR_MSG,
                                 PyUnicode_AsUTF8(name));
          break;
        }
        goto fine;
      }

      case LOAD_CONST: {
        /* reference borrowed from the code object */
        vinfo_t *value =
            vinfo_new(CompileTime_New((long)GETCONST(instr.oparg)));
        PUSH(value);
        goto fine;
      }

      case LOAD_NAME:
        /* only for modules: we can only reach this point
           for code objects compiled from frames where
           f_locals == f_globals */
        /* fall through */
      case LOAD_GLOBAL: {
        PyObject *name = GETNAMEV(instr.oparg);
        vinfo_t *value;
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
        value = psyco_generic_call(po, cimpl_load_global,
                                   CfCommonNewRefPyObject, "vl", LOC_GLOBALS,
                                   name);
        if (value == NULL)
          break;
        PUSH(value);
        goto fine;
      }

      case LOAD_FAST: {
        vinfo_t *value = GETLOCAL(instr.oparg);
        /* a local variable can only be unbound if its
           value is known to be (PyObject*)NULL. A run-time
           or virtual value is always non-NULL. */
        if (psyco_knowntobe(value, 0)) {
          PyObject *name =
              PyTuple_GET_ITEM(co->co_localsplusnames, instr.oparg);
          PycException_SetFormat(po, PyExc_UnboundLocalError,
                                 UNBOUNDLOCAL_ERROR_MSG,
                                 PyUnicode_AsUTF8(name));
          break;
        }
        vinfo_incref(value);
        PUSH(value);
        goto fine;
      }

      case STORE_FAST: {
        vinfo_t *value;
        POP(value);
        SETLOCAL(instr.oparg, value);
        goto fine;
      }

      case DELETE_FAST: {
        vinfo_t *value = GETLOCAL(instr.oparg);
        /* a local variable can only be unbound if its
           value is known to be (PyObject*)NULL. A run-time
           or virtual value is always non-NULL. */
        if (psyco_knowntobe(value, 0)) {
          PyObject *name =
              PyTuple_GET_ITEM(co->co_localsplusnames, instr.oparg);
          PycException_SetFormat(po, PyExc_UnboundLocalError,
                                 UNBOUNDLOCAL_ERROR_MSG,
                                 PyUnicode_AsUTF8(name));
          break;
        }

        SETLOCAL(instr.oparg, psyco_vi_Zero());
        goto fine;
      }

      case BUILD_TUPLE: {
        vinfo_t *tuple =
            PsycoTuple_New(instr.oparg, STACK_POINTER() - instr.oparg);
        while (instr.oparg--)
          POP_DECREF();
        PUSH(tuple);
        goto fine;
      }

      case BUILD_LIST: {
        vinfo_t *list =
            PsycoList_New(po, instr.oparg, STACK_POINTER() - instr.oparg);
        if (list == NULL)
          break;
        while (instr.oparg--)
          POP_DECREF();
        PUSH(list);
        goto fine;
      }

      case BUILD_MAP: {
        vinfo_t *dict = PsycoDict_NewPresized(po, instr.oparg);
        if (dict == NULL)
          break;
        PUSH(dict);
        goto fine;
      }

      case MAP_ADD: {
        vinfo_t *key = NTOP(1);
        vinfo_t *value = NTOP(2);
        vinfo_t *dict = NTOP(2 + instr.oparg);
        if (!PsycoDict_SetItem(po, dict, key, value))
          break;
        POP_DECREF();
        POP_DECREF();
        goto fine;
      }

      case LOAD_ATTR: {
        vinfo_t *name =
            vinfo_new(CompileTime_New(((long)GETNAMEV(instr.oparg))));
        vinfo_t *value = PsycoObject_GetAttr(po, TOP(), name);
        vinfo_decref(name, po);
        if (value == NULL)
          break;
        POP_DECREF();
        PUSH(value);
        goto fine;
      }

      case COMPARE_OP: {
        condition_code_t cc = CC_ERROR;
        vinfo_t *right = NTOP(1);
        vinfo_t *left = NTOP(2);
        vinfo_t *result;
        switch (instr.oparg) {

        case PyCmp_IS: /* pointer comparison */
          cc = integer_cmp(po, left, right, Py_EQ);
          break;

        case PyCmp_IS_NOT: /* pointer comparison */
          cc = integer_cmp(po, left, right, Py_NE);
          break;

        case PyCmp_IN:
        case PyCmp_NOT_IN:
          cc = integer_NON_NULL(po, PsycoSequence_Contains(po, right, left));
          if (instr.oparg == PyCmp_NOT_IN && cc != CC_ERROR)
            cc = INVERT_CC(cc);
          break;

        case PyCmp_EXC_MATCH:
          result = psyco_generic_call(po, PyErr_GivenExceptionMatches,
                                      CfPure | CfReturnTypeInt, "vv", left,
                                      right);
          cc = integer_NON_NULL(po, result);
          break;

        default:
          result = PsycoObject_RichCompare(po, left, right, instr.oparg);
          goto compare_done;
        }

        if (cc == CC_ERROR)
          break;

        /* turns 'cc' into a virtual Python boolean object */
        result = PsycoBool_FromCondition(po, cc);

      compare_done:
        if (result == NULL)
          break;
        POP_DECREF();
        POP_DECREF();
        PUSH(result); /* consumes ref on result */
        goto fine;
      }

      case IMPORT_NAME: {
        PyObject *name = GETNAMEV(instr.oparg);
        vinfo_t *fromlist = NTOP(1);
        vinfo_t *level = NTOP(2);
        vinfo_t *module = psyco_generic_call(
            po, cimpl_import_name, CfCommonNewRefPyObject, "vlvv", LOC_GLOBALS,
            name, fromlist, level);
        if (module == NULL)
          break;
        POP_DECREF();
        POP_DECREF();
        PUSH(module);
        goto fine;
      }

      case IMPORT_FROM: {
        PyObject *name = GETNAMEV(instr.oparg);
        vinfo_t *vname = vinfo_new(CompileTime_New(((long)name)));
        vinfo_t *value = PsycoObject_GetAttr(po, TOP(), vname);
        vinfo_decref(vname, po);
        if (value == NULL) {
          vinfo_t *matches;
          extra_assert(PycException_Occurred(po));

          /* catch PyExc_AttributeError */
          matches = PycException_Matches(po, PyExc_AttributeError);
          if (runtime_NON_NULL_t(po, matches) == true) {
            PycException_SetFormat(po, PyExc_ImportError,
                                   "cannot import name %.230s",
                                   PyUnicode_AsUTF8(name));
          }
          break;
        }
        PUSH(value);
        goto fine;
      }

      case JUMP_FORWARD:
        JUMPBY(instr.oparg);
        mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
        goto fine;

      case POP_JUMP_IF_FALSE:
      case POP_JUMP_IF_TRUE:
        /* This code is very different from the original
           interpreter's, because we generally do not know the
           outcome of PyObject_IsTrue(). So we must be prepared to
           have to compile the two possible paths. */
        cc = integer_NON_NULL(po, PsycoObject_IsTrue(po, TOP()));
        if (cc == CC_ERROR)
          break;
        if (instr.opcode == POP_JUMP_IF_FALSE)
          cc = INVERT_CC(cc);
        if ((int)cc < CC_TOTAL) {
          /* compile the beginning of the "if true" path */
          int current_instr = next_instr;
          JUMPTO(instr.oparg);
          /* this is the case where we jump */
          next_instr |= NEXT_INSTR_POP;
          SAVE_NEXT_INSTR(next_instr);
          psyco_compile_cond(
              po, psyco_exact_merge_point(po->pr.merge_points, next_instr), cc);
          next_instr = current_instr;
        } else if (cc == CC_ALWAYS_TRUE) {
          JUMPTO(instr.oparg); /* always jump */
          /* this is the case where we jump */
          POP_DECREF();
          mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
          goto fine;
        } else
          ; /* never jump */
        /* this is the case where we don't jump */
        POP_DECREF();
        goto fine;

      case JUMP_ABSOLUTE:
        JUMPTO(instr.oparg);
        mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
        goto fine;

      case GET_ITER: {
        vinfo_t *iterator = PsycoObject_GetIter(po, TOP());
        if (iterator == NULL)
          break;
        POP_DECREF();
        PUSH(iterator);
        goto fine;
      }

      case FOR_ITER: {
        vinfo_t *item = PsycoIter_Next(po, TOP());
        if (item != NULL) {
          /* iterator not exhausted */
          PUSH(item);
        } else {
          vinfo_t *matches;
          extra_assert(PycException_Occurred(po));

          /* catch PyExc_StopIteration */
          matches = PycException_Matches(po, PyExc_StopIteration);
          if (runtime_NON_NULL_t(po, matches) == true) {
            /* iterator ended normally */
            PycException_Clear(po);
            POP_DECREF();
            JUMPBY(instr.oparg);
            mp = psyco_next_merge_point(po->pr.merge_points, next_instr);
          } else
            break; /* any other exception, or error in
                      runtime_NON_NULL_t() */
        }
        goto fine;
      }

      case CALL_FUNCTION:
      case CALL_FUNCTION_KW: {
        int i, stack_to_pop;
        vinfo_t *result = psyco_ext_do_calls(
            po, instr.opcode, instr.oparg, STACK_POINTER(), &stack_to_pop);
        if (result == NULL)
          break;

        /* clean up the stack (remove args and func) */
        for (i = stack_to_pop; i--;)
          POP_DECREF();
        PUSH(result);
        goto fine;
      }

      case MAKE_FUNCTION: {
        vinfo_t *qualname = NTOP(1);
        vinfo_t *code = NTOP(2);
        vinfo_t *function =
            PsycoFunction_NewWithQualName(po, code, LOC_GLOBALS, qualname);
        POP_DECREF();
        POP_DECREF();
        if (function == NULL)
          break;
        if (instr.oparg & 0x08) {
          POP(function->array->items[iFUNC_CLOSURE]);
          if (!psyco_forking(po, function->array->items[iFUNC_CLOSURE]->array))
            break;
        }
        if (instr.oparg & 0x04) {
          POP(function->array->items[iFUNC_ANNOTATIONS]);
          if (!psyco_forking(po,
                             function->array->items[iFUNC_ANNOTATIONS]->array))
            break;
        }
        if (instr.oparg & 0x02) {
          POP(function->array->items[iFUNC_KWDEFAULTS]);
          if (!psyco_forking(po,
                             function->array->items[iFUNC_KWDEFAULTS]->array))
            break;
        }
        if (instr.oparg & 0x01) {
          POP(function->array->items[iFUNC_DEFAULTS]);
          if (!psyco_forking(po, function->array->items[iFUNC_DEFAULTS]->array))
            break;
        }

        PUSH(function);
        goto fine;
      }

      case BUILD_SLICE: {
        vinfo_t *start, *stop, *step, *slice;
        if (instr.oparg == 3) {
          step = NTOP(1);
          stop = NTOP(2);
          start = NTOP(3);
        } else {
          step = psyco_vi_Zero();
          stop = NTOP(1);
          start = NTOP(2);
        }
        slice = psyco_generic_call(po, PySlice_New, CfCommonNewRefPyObject,
                                   "vvv", start, stop, step);
        if (instr.oparg != 3)
          vinfo_decref(step, po);
        if (slice == NULL)
          break;
        Psyco_AssertType(po, slice, &PySlice_Type);
        if (instr.oparg == 3)
          POP_DECREF(); /* step */
        POP_DECREF();   /* stop */
        POP_DECREF();   /* start */
        PUSH(slice);
        goto fine;
      }

      default:
        fprintf(stderr, "XXX opcode: %d\n", instr.opcode);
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

    if (PycException_IsPython(po) &&
        !(instr.opcode == RAISE_VARARGS && instr.oparg == 0)) {
      /* log traceback info for real Python exceptions;
         cimpl_reraise() does its own */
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

      /* the exception goes on in the parent frame */
      if (PycException_IsPython(po))
        PsycoTraceBack_Here(po, po->pr.next_instr);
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
