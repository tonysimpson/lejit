# Cycles of compact blocks nothing else holds: found by trial deletion on
# the blocks' counts and freed directly, counted in gc.collect()'s result
# and gc.get_stats() as CPython counts its own; or, where something can see
# their deaths (a finaliser, weak references, gc.callbacks, a debug flag),
# made real and freed by CPython's collector, with finalisers and weakref
# callbacks run as for CPython's own cycles.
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
    # dead cycles with finalisers, freed by gc.collect() or before it: how
    # many it counts may differ (a finder run among the pairs frees them
    # uncounted), so only that none is left, and their finalisers, are
    # compared
    gc.collect()
    del LOG[:]
    was = gc.isenabled()
    gc.disable()
    try:
        for i in range(n):
            pair(i)
        gc.collect()
        left = sum(1 for o in gc.get_objects() if type(o) in (N, Res))
    finally:
        if was:
            gc.enable()
    return left, sorted(LOG)


def ring(n):
    first = N(0, None)
    last = first
    for i in range(1, n):
        last = N(i, last)
    first.next = last
    return first


def rings_counted(n):
    # how many a collection counts may differ, as the gc needn't see
    # blocks: only that none is left is compared
    gc.collect()
    was = gc.isenabled()
    gc.disable()
    try:
        for i in range(n):
            ring(i + 2)
        gc.collect()
        return sum(1 for o in gc.get_objects() if type(o) is N)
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


JUNK = []


def without_collect(n):
    # automatic collections free them, a collection or so after CPython's
    # would: only that most went is compared. CPython's collections come
    # from its own allocations: lists a real one holds
    gc.collect()
    del LOG[:]
    for i in range(n):
        a = N(Res(i), None)
        a.next = N([i], a)
        a = None
    for i in range(3000):
        JUNK.append([i])
    del JUNK[:]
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


def collected_stats():
    return [s['collected'] for s in gc.get_stats()]


def stats_counted(n, generation):
    # what gc.collect() counts, and what gc.get_stats() adds up
    gc.collect()
    was = gc.isenabled()
    gc.disable()
    try:
        before = collected_stats()
        for i in range(n):
            ring(i + 2)
        got = gc.collect(generation)
        after = collected_stats()
    finally:
        if was:
            gc.enable()
    return got, [a - b for a, b in zip(after, before)]


class Holder:
    pass


def shapes(i):
    # cycles through every kind of block, and blocks holding only raw
    # values, whose real dicts CPython may leave untracked
    a = Holder()
    b = Holder()
    a.other = b
    b.other = a
    b.items = [a, i, (i, i + 1), (a, i)]
    b.raw = Holder()
    b.raw.x = i
    b.raw.y = 1.5
    b.d = {'a': a, 'n': i}
    b.flat = {'n': i}
    b.t = (i, 'x')
    b.s = {i, i + 1}
    return i


def shapes_counted(n):
    gc.collect()
    was = gc.isenabled()
    gc.disable()
    try:
        before = collected_stats()
        for i in range(n):
            shapes(i)
        got = gc.collect()
        after = collected_stats()
    finally:
        if was:
            gc.enable()
    return got, [a - b for a, b in zip(after, before)]


class Late:
    def __init__(s, v):
        s.v = v
        s.next = None


def late_del(s):
    LOG.append(('late', s.v))


def del_added_later(n):
    # a class given __del__ once its instances are compact: their cycles
    # run it, in CPython's order
    gc.collect()
    del LOG[:]
    for i in range(n):
        a = Late(i)
        a.next = Late(-i)
        a.next.next = a
    Late.__del__ = late_del
    try:
        got = gc.collect()
    finally:
        del Late.__del__
    gc.collect()
    return got, LOG[:]


def del_cycle_order(n):
    # a cycle closed by storing its holder into the instance it holds:
    # finalised in the order the instances were made
    gc.collect()
    del LOG[:]
    for i in range(n):
        a = Late(i)
        b = Late(-i)
        a.next = b
        b.next = a
    a = b = None
    Late.__del__ = late_del
    try:
        got = gc.collect()
    finally:
        del Late.__del__
    return got, LOG[:]


def weakref_in_cycle(n):
    # a weak reference with a callback to a block of a cycle
    gc.collect()
    del LOG[:]
    refs = []
    for i in range(n):
        a = N(i, None)
        a.next = N(-i, a)
        refs.append(weakref.ref(a.next, lambda w, i=i: LOG.append(('cb', i))))
        a = None
    LOG.append('collect')
    got = gc.collect()
    return got, LOG[:], [w() for w in refs]


def with_callbacks(n):
    # gc.callbacks see each collection's counts
    gc.collect()
    seen = []

    def callback(phase, info):
        seen.append((phase, info['generation'], info['collected']))

    gc.callbacks.append(callback)
    try:
        for i in range(n):
            ring(i + 2)
        got = gc.collect()
    finally:
        gc.callbacks.remove(callback)
    return got, seen


def saveall(n):
    # gc.DEBUG_SAVEALL keeps what the collection finds in gc.garbage
    gc.collect()
    old = gc.get_debug()
    gc.set_debug(gc.DEBUG_SAVEALL)
    try:
        for i in range(n):
            ring(i + 2)
        got = gc.collect()
        kept = sorted(type(o).__name__ for o in gc.garbage)
        vs = sorted(o.v for o in gc.garbage if isinstance(o, N))
    finally:
        gc.set_debug(old)
        for o in gc.garbage:
            if isinstance(o, N):
                o.next = None
        del gc.garbage[:]
    return got, kept, vs


ENABLED_SRC = """
class R:
    def __del__(self):
        SEEN.append(gc.isenabled())
r = R()
def f():
    return r
"""


def enabled_ns(seen):
    ns = {'gc': gc, 'SEEN': seen}
    exec(ENABLED_SRC, ns)
    return ns


def enabled_in_finaliser(n):
    # a finaliser run while gc.collect() frees code and makes blocks real
    # sees the collector enabled, as it is
    seen = []
    ns = enabled_ns(seen)
    f = ns['f']
    for i in range(n):
        f()
    del ns['r']
    f = ns = None
    gc.collect()
    gc.collect()
    # where compiled code still holds r, its finaliser runs later
    return [s for s in seen if not s]


def enabled_in_thread(n):
    # another thread reading gc.isenabled() while this one lists objects
    import sys
    import threading
    seen = set()
    stop = []

    def watch():
        while not stop:
            seen.add(gc.isenabled())

    old = sys.getswitchinterval()
    sys.setswitchinterval(1e-5)
    t = threading.Thread(target=watch)
    t.start()
    try:
        for i in range(n):
            keep = [ring(5) for j in range(5)]
            gc.get_objects()
            keep = None
    finally:
        stop.append(1)
        t.join()
        sys.setswitchinterval(old)
    return sorted(seen)


def listed_before_collect(n):
    # a dead cycle gc.get_objects() may list is freed by a collection;
    # whether it is listed before may differ, as the gc needn't see blocks
    gc.collect()
    was = gc.isenabled()
    gc.disable()
    try:
        for i in range(n):
            ring(i + 2)
        listed = sum(1 for o in gc.get_objects() if type(o) is N)
        gc.collect()
        left = sum(1 for o in gc.get_objects() if type(o) is N)
    finally:
        if was:
            gc.enable()
    return listed <= 9, left

CASES = [
    ('counted', "[(1,), (5,)]", {}),
    ('rings_counted', "[(1,), (4,)]", {}),
    ('callback_order', "[(3,)]", {}),
    ('old_cycle_dies', "[(3,)]", {}),
    ('without_collect', "[(2000,)]", {}),
    ('held_by_frame', "[(4,)]", {}),
    ('closed_while_finding', "[(3, 0), (3, 1)]", {}),
    ('with_real_garbage', "[(5,), (5,)]", {}),
    ('stats_counted', "[(3, 2), (3, 1), (3, 0)]", {}),
    ('shapes_counted', "[(1,), (4,)]", {}),
    ('del_added_later', "[(3,)]",
     {'objects': 'giving a class __del__ makes more objects with LeJIT, '
                 'cycles or not'}),
    ('del_cycle_order', "[(3,)]",
     {'objects': 'giving a class __del__ makes more objects with LeJIT, '
                 'cycles or not'}),
    ('weakref_in_cycle', "[(3,)]", {}),
    ('with_callbacks', "[(3,)]", {}),
    ('saveall', "[(3,)]", {}),
    ('enabled_in_finaliser', "[(2000,)]",
     {'objects': 'compiles the code exec makes on each call'}),
    ('listed_before_collect', "[(3,)]", {}),
    ('enabled_in_thread', "[(3,)]",
     {'objects': 'threads allocate as they are scheduled',
      'leaks': 'compiles as threads switch at a 10 us interval'}),
]
