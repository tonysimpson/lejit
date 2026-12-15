# From the differential fuzzer. Reading a frame's locals through PEP 667's
# proxy keeps nothing alive: a value a compiled frame has dropped since a
# read goes when CPython's would, so weak references die, callbacks run
# and finalisers run when and in the order they do in CPython.
import gc, sys, weakref
LOG = []
KEEP = []


def show(x, seen=None):
    # a value LeJIT shows through a proxy answers __class__ as itself
    t = x.__class__
    if t in (int, float, bool, str, type(None)):
        return repr(x)
    if seen is None:
        seen = set()
    if id(x) in seen:
        return '...'
    seen.add(id(x))
    try:
        if t is list:
            return '[' + ', '.join([show(y, seen) for y in x]) + ']'
        if t is tuple:
            return '(' + ', '.join([show(y, seen) for y in x]) + ')'
        if t is dict:
            return '{' + ', '.join([show(k, seen) + ': ' + show(v, seen)
                                    for k, v in x.items()]) + '}'
        if t is set or t is frozenset:
            return '{' + ', '.join(sorted([show(y, seen) for y in x])) + '}'
        if t.__name__.startswith('K'):
            return '%s(%s, %s)' % (t.__name__, show(getattr(x, 'v', None), seen),
                                   show(getattr(x, 'r', None), seen))
        return '<' + t.__name__ + '>'
    finally:
        seen.discard(id(x))


def tagv(v):
    return v if type(v) in (int, float, str, bool) else type(v).__name__


def CB(tag):
    return lambda r: LOG.append(('cb', tag))


def PEEK():
    f = sys._getframe(1)
    return sorted([(k, show(v)) for k, v in f.f_locals.items()
                   if k not in ('T', 'W', 'ik')])


class KP:
    def __init__(s, v):
        s.v = v


class KS:
    __slots__ = ('v', 'r', '__weakref__')

    def __init__(s, v):
        s.v = v


class KD:
    def __init__(s, v):
        s.v = v

    def __del__(s):
        LOG.append(('del', 'KD', tagv(s.v)))
        if len(KEEP) < 3:
            KEEP.append(s)


def MAKE(a, b):
    return KS(a), [b, KS(b)]


# a weak reference to a local rebound since a read of its frame's locals
# from a callee dies at once
def weak_after_peek(n):
    T = []
    W = []
    ik = 0
    i0 = 1
    i1 = 7
    f0 = 0.5
    f1 = -2.25
    s0 = 'ab'
    s1 = 'k1'
    l0 = [1, 2.5, 'x']
    l1 = []
    l2 = [None]
    t0 = (1, 2)
    t1 = ()
    e0 = {1, 2}
    d0 = {'a': 1}
    d1 = {}
    o0 = KS(0)
    o1 = KS(1)
    o2 = KS(2)
    g0 = iter(())
    for i in range(n):
        T.append(('weak#3', sum([w() is not None for w in W])))
        try:
            W.append(weakref.ref(o2, CB('l11')))
        except TypeError as ex:
            T.append(('weak#11', type(ex).__name__))
        del W[:-4]
        T.append(('frame#14', PEEK()))
        o2, l0 = MAKE(i, 0.0)
        pass
    return T


# a finaliser of a value dropped since its frame's locals were listed
# runs at once
def del_after_keys(n):
    T = []
    W = []
    ik = 0
    i0 = 1
    i1 = 7
    f0 = 0.5
    f1 = -2.25
    s0 = 'ab'
    s1 = 'k1'
    l0 = [1, 2.5, 'x']
    l1 = []
    l2 = [None]
    t0 = (1, 2)
    t1 = ()
    e0 = {1, 2}
    d0 = {'a': 1}
    d1 = {}
    o0 = KD(0)
    o1 = KD(1)
    o2 = KD(2)
    g0 = iter(())
    for i in range(n):
        T.append(('log#1', len(KEEP)))
        T.append(('frame#2', sorted(sys._getframe().f_locals)))
        d1 = {'a': (o0, -2.25), 'b': KD(float(i0))}
        try:
            W.append(weakref.ref(o2, CB('l4')))
        except TypeError as ex:
            T.append(('weak#4', type(ex).__name__))
        del W[:-4]
        pass
    return T


# at return, a weak reference's callback runs before the finaliser of a
# later local the frame's locals were read with
def callback_before_del(n):
    T = []
    W = []
    ik = 0
    i0 = 1
    i1 = 7
    f0 = 0.5
    f1 = -2.25
    s0 = 'ab'
    s1 = 'k1'
    l0 = [1, 2.5, 'x']
    l1 = []
    l2 = [None]
    t0 = (1, 2)
    t1 = ()
    e0 = {1, 2}
    d0 = {'a': 1}
    d1 = {}
    o0 = KP(0)
    o1 = KP(1)
    o2 = KP(2)
    g0 = iter(())
    for i in range(n):
        try:
            W.append(weakref.ref(o1, CB('w1')))
            del W[:-4]
        except TypeError as ex:
            T.append(('weak#1', type(ex).__name__))
        T.append(('frame#2', show(sys._getframe().f_locals.get('e0'))))
        d1 = {'a': d1, 'b': KD(i)}
        pass
    return T


def run(body, n, unordered=False):
    # unordered: the finalisers' order isn't compared, as objects freed
    # together (a dict and its values) may be finalised in any order
    was = gc.isenabled()
    gc.disable()
    # what came before isn't the case's to count
    gc.collect()
    res = []
    try:
        for tag, v in body(n):
            res.append('%s %s' % (tag, show(v)))
        res.append('LOG %r' % (sorted(LOG) if unordered else LOG))
        del LOG[:]
        res.append('end gc %d' % gc.collect())
        res.append('end LOG %r %d' % (LOG, len(KEEP)))
    finally:
        del LOG[:], KEEP[:]
        if was:
            gc.enable()
    return res


def peeked():
    return run(weak_after_peek, 2)


def listed():
    return run(del_after_keys, 3, unordered=True)


def at_return():
    return run(callback_before_del, 1)


CASES = [
    ('peeked', [()], {}),
    ('listed', [()], {}),
    ('at_return', [()], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py): where a
# frame's f_locals is a dict kept on the frame object (no PEP 667 proxy),
# a new frame object per request drops the dict, and what it held, sooner
from snapshot_frames import marked, IDENTITY
if isinstance((lambda: sys._getframe().f_locals)(), dict):
    CASES = marked(CASES, {
        'peeked': IDENTITY,
    })
