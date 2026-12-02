# From the differential fuzzer. A frame's locals read through f_locals:
# on Pythons with PEP 667's proxy, a dict rebound after the read frees
# its object at once, whose finaliser runs then, not at return.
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

class K1:
    def __init__(s, v):
        s.v = v
    def __del__(s):
        LOG.append(('del', 'K1', tagv(s.v)))
        if len(KEEP) < 3:
            KEEP.append(s)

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
    o0 = K1(0)
    o1 = K1(1)
    o2 = K1(2)
    g0 = iter(())
    for i in range(n):
        T.append(('log#1', len(KEEP)))
        T.append(('frame#2', sorted(sys._getframe().f_locals)))
        d1 = {'a': (o0, -2.25), 'b': K1(float(i0))}
        try:
            W.append(weakref.ref(o2, CB('l4')))
        except TypeError as ex:
            T.append(('weak#4', type(ex).__name__))
        del W[:-4]
        pass
    return T

def frame_read_finalisers():
    was = gc.isenabled()
    gc.disable()
    # what came before isn't the case's to count
    gc.collect()
    res = []
    try:
        for r in range(1):
            for tag, v in body(3):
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


CASES = [('frame_read_finalisers', [()], {})]
