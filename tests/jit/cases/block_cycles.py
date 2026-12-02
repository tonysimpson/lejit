# Cycles of compact blocks nothing else holds: found by trial deletion on
# the blocks' counts, made real, and freed by CPython's collector, with
# finalisers and weakref callbacks run as for CPython's own cycles and
# counted in gc.collect()'s result.
import gc
import weakref

LOG = []


class Res:
    def __init__(s, v):
        s.v = v

    def __del__(s):
        LOG.append(('del', s.v))


class N:
    def __init__(s, v, next):
        s.v = v
        s.next = next


def pair(i):
    a = N(Res(i), None)
    b = N(Res(-i), a)
    a.next = b
    return i


def counted(n):
    gc.collect()
    del LOG[:]
    was = gc.isenabled()
    gc.disable()
    try:
        for i in range(n):
            pair(i)
        got = gc.collect()
    finally:
        if was:
            gc.enable()
    return got, sorted(LOG)


def ring(n):
    first = N(0, None)
    last = first
    for i in range(1, n):
        last = N(i, last)
    first.next = last
    return first


def rings_counted(n):
    gc.collect()
    was = gc.isenabled()
    gc.disable()
    try:
        for i in range(n):
            ring(i + 2)
        return gc.collect()
    finally:
        if was:
            gc.enable()


def callback_order(n):
    # weakref callbacks on what only cycles hold run in the collection
    gc.collect()
    del LOG[:]
    refs = []
    for i in range(n):
        r = Res(i)
        refs.append(weakref.ref(r, lambda w, i=i: LOG.append(('cb', i))))
        a = N(r, None)
        a.next = N(i, a)
        r = a = None
    LOG.append('collect')
    gc.collect()
    return sorted(LOG, key=repr), [w() for w in refs]


def old_cycle_dies(n):
    # a cycle that lived through a collection, dropped after it
    keep = []
    for i in range(n):
        a = N(Res(i), None)
        a.next = N(i, a)
        keep.append(a)
    gc.collect()
    del LOG[:]
    del keep[:]
    got = gc.collect()
    return got >= 2 * n, sorted(LOG)


def without_collect(n):
    # automatic collections free them, a collection or so after CPython's
    # would: only that most went is compared
    gc.collect()
    del LOG[:]
    for i in range(n):
        a = N(Res(i), None)
        a.next = N([i], a)
        a = None
    for i in range(3000):
        [i]
    gone = len(LOG)
    gc.collect()
    return gone > n // 2, len(LOG)


def held_by_frame(n):
    # a cycle a frame holds is kept through gc.collect()
    a = N(Res(n), None)
    a.next = N(n, a)
    gc.collect()
    v = a.next.next.v.v
    a = None
    gc.collect()
    return v


CASES = [
    ('counted', "[(1,), (5,)]", {}),
    ('rings_counted', "[(1,), (4,)]", {}),
    ('callback_order', "[(3,)]", {}),
    ('old_cycle_dies', "[(3,)]", {}),
    ('without_collect', "[(2000,)]", {}),
    ('held_by_frame', "[(4,)]", {}),
]
