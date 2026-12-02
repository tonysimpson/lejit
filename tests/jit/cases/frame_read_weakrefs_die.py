# From the differential fuzzer. A frame's locals read through f_locals
# from a callee: on Pythons with PEP 667's proxy, an object rebound after
# the read dies at once, and its weak references with it.
import gc, sys, weakref, threading
LOG = []
KEEP = []


def show(x, seen=None):
    t = type(x)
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

class K2:
    __slots__ = ('v', 'r', '__weakref__')
    def __init__(s, v):
        s.v = v

def MAKE(a, b):
    return K2(a), [b, K2(b)]

def body(n):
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
    o0 = K2(0)
    o1 = K2(1)
    o2 = K2(2)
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

def frame_read_weakrefs_die():
    was = gc.isenabled()
    gc.disable()
    # what came before isn't the case's to count
    gc.collect()
    res = []
    try:
        for r in range(1):
            for tag, v in body(2):
                res.append('%d %s %s' % (r, tag, show(v)))
            res.append('%d LOG %r' % (r, LOG))
            del LOG[:]
        res.append('end gc %d' % gc.collect())
        res.append('end LOG %r %d' % (LOG, len(KEEP)))
    finally:
        del LOG[:], KEEP[:]
        if was:
            gc.enable()
    return res


CASES = [('frame_read_weakrefs_die', [()], {})]
