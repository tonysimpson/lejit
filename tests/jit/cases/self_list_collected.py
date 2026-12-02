# From the differential fuzzer. A list made compact that comes to hold
# itself and is made real: once rebound, gc.collect() finds it, as
# CPython's does, the next time round the loop. (The fuzzer's list held
# tuples, which CPython before 3.14 untracks at a collection, and LeJIT's,
# compact then, it doesn't.)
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
    o0 = None
    o1 = None
    o2 = None
    g0 = iter(())
    for i in range(n):
        l1 = [len(d1) for j in range(2)]
        T.append(('gc#13', gc.collect()))
        l1.append(l1)
        del l1[:-4]
        pass
    return T

def self_list_collected():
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


CASES = [('self_list_collected', [()], {})]
