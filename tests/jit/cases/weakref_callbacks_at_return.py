# From the differential fuzzer. A compact list holding a local object is
# dropped at return: where CPython clears a frame's locals last to first,
# the list, and with it the object, goes before the earlier list of weak
# references, whose callbacks then run.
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

class K0:
    def __init__(s, v):
        s.v = v
    def __eq__(s, o):
        return type(o) is type(s) and s.v == o.v
    def __hash__(s):
        return hash(s.v)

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
    o0 = K0(0)
    o1 = K0(1)
    o2 = K0(2)
    g0 = iter(())
    for i in range(n):
        try:
            W.append(weakref.ref(o0, CB('w10')))
            del W[:-4]
        except TypeError as ex:
            T.append(('weak#10', type(ex).__name__))
        try:
            l1 = [o0 for j in range(i % 3)]
        except Exception as ex:
            T.append(('list#11', type(ex).__name__))
        pass
    return T

def weakref_callbacks_at_return():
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


CASES = [('weakref_callbacks_at_return', [()], {})]
