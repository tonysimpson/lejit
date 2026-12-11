# Every kind of compiled frame read by every reader of frames, so a change
# to how frames are walked, entered or ended shows wherever it breaks one.
# A probe of each kind calls look(), which reads the probe's frame: its
# identity through sys._getframe and through C (PyEval_GetFrame and
# PyFrame_GetBack), its f_back chain, line and locals, what gc finds in
# it, where a warning from it is shown, and clear()'s refusal. Its
# traceback frame is checked by a probe that raises once look has kept
# its frame.
import ctypes
import gc
import sys
import warnings
from not_inlined import not_inlined


def _function(name, restype, *argtypes):
    f = getattr(ctypes.pythonapi, name, None)
    if f is not None:
        f.restype = restype
        f.argtypes = argtypes
    return f


# results as addresses (ctypes takes a py_object result as a new
# reference)
_GetFrame = _function('PyEval_GetFrame', ctypes.c_void_p)
_GetBack = _function('PyFrame_GetBack', ctypes.c_void_p, ctypes.py_object)
_DecRef = _function('Py_DecRef', None, ctypes.c_void_p)


def _borrowed(address):
    return ctypes.cast(address, ctypes.py_object).value


class Kept:
    frame = None


KEPT = Kept()


def names(f):
    out = []
    while f is not None and not f.f_code.co_name.startswith('kind_'):
        out.append(f.f_code.co_name)
        f = f.f_back
    return out + [f.f_code.co_name if f is not None else None]


def look(marker):
    f = sys._getframe(1)
    out = [f is sys._getframe(1), names(f),
           f.f_lineno - f.f_code.co_firstlineno,
           sorted((k, v) for k, v in f.f_locals.items()
                  if isinstance(v, (int, str)))]
    here = _borrowed(_GetFrame())
    out.append(here is sys._getframe())
    if _GetBack is not None:
        back = _GetBack(here)
        out.append(_borrowed(back) is f)
        _DecRef(back)
    out.append(any(r is marker for r in gc.get_referents(f)))
    with warnings.catch_warnings(record=True) as ws:
        warnings.simplefilter('always')
        warnings.warn('here', stacklevel=2)
    out.append([(w.filename == __file__, w.lineno - f.f_code.co_firstlineno)
                for w in ws])
    try:
        f.clear()
        out.append('cleared')
    except RuntimeError:
        out.append('refused')
    KEPT.frame = f
    return out


def raised_frame(probe, *args):
    # the probe's traceback frame, the innermost, is the one look kept
    try:
        probe(*args)
    except KeyError as e:
        tb = e.__traceback__
        while tb.tb_next is not None:
            tb = tb.tb_next
        same = tb.tb_frame is KEPT.frame
        line = tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno
        KEPT.frame = None
        return tb.tb_frame.f_code.co_name, same, line
    return None


# a compiled callee, not inlined
@not_inlined
def callee(a):
    marker = [a]
    s = 'c%d' % a
    return look(marker), s


def callee_raises(a):
    marker = [a]
    look(marker)
    raise KeyError(a)


def kind_callee(n):
    return ([callee(i) for i in range(n)],
            [raised_frame(callee_raises, i) for i in range(n)])


# inlined into its caller: no loop, join or global
def inlined(look, a):
    marker = [a]
    b = a + 1
    return look(marker), b


def inlined_raises(look, a):
    marker = [a]
    look(marker)
    raise KeyError(a)


def kind_inlined(n):
    out = []
    for i in range(n):
        out.append(inlined(look, i))
    return out, [raised_frame(inlined_raises, look, i) for i in range(n)]


# run where ceval calls it: the caller can call exec, so it is not compiled
def kind_from_ceval(n):
    if n < 0:
        exec('')
    return ([callee(i) for i in range(n)],
            [raised_frame(callee_raises, i) for i in range(n)])


# run with no real frame (eval_hook.c:le_run_frameless), through a checked
# build's test hook, which takes only a function of exactly its positional
# arguments
def frameless(f, *args):
    lejit = sys.modules.get('lejit')
    frameless = lejit is not None and lejit._started
    # one line for both, as a traceback shows it
    return lejit._core._run_frameless(f, *args) if frameless else f(*args)


def kind_frameless(n):
    return ([frameless(callee, i) for i in range(n)],
            [raised_frame(frameless, callee_raises, i) for i in range(n)])


def gen(a, raises=False):
    marker = [a]
    s = 'g%d' % a
    yield look(marker)
    yield s
    if raises:
        raise KeyError(a)


def one_yield(a):
    marker = [a]
    yield look(marker)


def drain(g):
    for x in g:
        pass


# a generator's body resumed from C
def kind_gen_from_c(n):
    return ([list(gen(i)) for i in range(n)],
            [raised_frame(lambda i: list(gen(i, True)), i) for i in range(n)])


# a generator only its compiled maker steps: its paused state is compact
def kind_gen_record(n):
    out = []
    for i in range(n):
        g = gen(i)
        out.append((next(g), next(g)))
    return out, [raised_frame(drain, gen(i, True)) for i in range(n)]


# a one-yield generator a compiled for steps: its body runs in the loop
def kind_gen_in_loop(n):
    out = []
    for i in range(n):
        for x in one_yield(i):
            out.append(x)
    return out


# a callee that catches: its traceback frame is its frame
def catches(a):
    marker = [a]
    try:
        raise KeyError(a)
    except KeyError:
        out = look(marker)
        tb = sys.exc_info()[2]
    return out, tb.tb_frame is KEPT.frame


def kind_catching(n):
    return [catches(i) for i in range(n)]


# tracing starts inside, so the callee goes on in ceval
def resumed(a, raises=False):
    marker = [a]
    sys.settrace(lambda *x: None)
    try:
        out = look(marker)
    finally:
        sys.settrace(None)
    if raises:
        raise KeyError(a)
    return out


def kind_resumed(n):
    return ([resumed(i) for i in range(n)],
            [raised_frame(resumed, i, True) for i in range(n)])


def _comprehensions_inlined():
    # a comprehension runs in its function's own frame (PEP 709), not in a
    # function of its own, so what it calls is inlined in that frame
    code = (lambda: [x for x in ()]).__code__
    return not any(hasattr(c, 'co_code') for c in code.co_consts)


COMPREHENSIONS_INLINED = _comprehensions_inlined()

GEN_SNAPSHOT_WHY = (
    'A frame of a generator compiled into its loop is a snapshot '
    'owned by no generator (accepted, Tony 9 Dec 2026)')

INLINED_SNAPSHOT_WHY = (
    'A frame of an inlined function is a fresh snapshot for each '
    'request, not updated once it returns (accepted, Tony 9 Dec 2026)')

CASES = [
    ('kind_callee', [(3,)],
     {} if COMPREHENSIONS_INLINED else {'xfail': INLINED_SNAPSHOT_WHY}),
    ('kind_inlined', [(3,)], {'xfail': INLINED_SNAPSHOT_WHY}),
    ('kind_from_ceval', [(3,)],
     {'interpreted': 'it can call exec',
      **({} if COMPREHENSIONS_INLINED else {'xfail': INLINED_SNAPSHOT_WHY})}),
    ('kind_frameless', [(3,)], {'checked': 'needs lejit._core._run_frameless'}),
    ('kind_gen_from_c', [(3,)], {}),
    ('kind_gen_record', [(3,)], {}),
    ('kind_gen_in_loop', [(3,)], {'xfail': GEN_SNAPSHOT_WHY}),
    ('kind_catching', [(3,)], {}),
    ('kind_resumed', [(3,)], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, IDENTITY, MADE_THEN, DEAD, ENDED, FUNCTION
CASES = marked(CASES, {
    'kind_callee': IDENTITY,
    'kind_catching': IDENTITY,
    'kind_frameless': IDENTITY,
    'kind_from_ceval': IDENTITY,
    'kind_gen_from_c': IDENTITY,
    'kind_gen_record': IDENTITY,
})
