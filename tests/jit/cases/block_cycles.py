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


# a generator dropped while paused closes as its last reference goes,
# running finalisers; the finder run meanwhile, from gc.collect() or as
# the pending call a collection queues, must see the closing generator as
# held, as CPython holds an object while its finaliser runs
class CollectsAtDel:
    def __init__(s, v, threshold):
        s.v = v
        s.threshold = threshold

    def __del__(s):
        if s.threshold:
            # each allocation a collection, which queues the finder for
            # the next eval breaker check: here, the entry of a function
            # called from C
            old = gc.get_threshold()
            gc.set_threshold(s.threshold)
            try:
                for i in range(3):
                    list(map(note_del, [s.v] * 3, range(3)))
            finally:
                gc.set_threshold(*old)
        else:
            gc.collect()
        LOG.append(('del', s.v))


def note_del(v, i):
    return [v, i]


def holding(n, v, threshold):
    x = CollectsAtDel(v, threshold)
    if n:
        yield from holding(n - 1, v, threshold)
    else:
        yield 1
        yield x.v


def closed_while_finding(n, threshold):
    del LOG[:]
    for i in range(n):
        for x in holding(2, i, threshold):
            if x == 1:
                break
        LOG.append('broken')
    return LOG[:]


HOLD = []


def with_real_garbage(n):
    # a cycle already real and dead when gc.collect() starts is counted by
    # it, though making the compact ones real allocates, which may start
    # one of CPython's own collections
    gc.collect()
    was = gc.get_threshold()
    gc.set_threshold(1)
    try:
        rings = [ring(20) for i in range(n)]
        HOLD.append(ring(20))
        del HOLD[:]
        rings = None
        return gc.collect()
    finally:
        gc.set_threshold(*was)


CASES = [
    ('counted', "[(1,), (5,)]", {}),
    ('rings_counted', "[(1,), (4,)]", {}),
    ('callback_order', "[(3,)]", {}),
    ('old_cycle_dies', "[(3,)]", {}),
    ('without_collect', "[(2000,)]", {}),
    ('held_by_frame', "[(4,)]", {}),
    ('closed_while_finding', "[(3, 0), (3, 1)]", {}),
    ('with_real_garbage', "[(5,), (5,)]", {}),
]
