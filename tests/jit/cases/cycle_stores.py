# A store that closes a cycle of instances made in compiled code: linked
# pairs, rings, parent links and self links built and dropped in loops.
# Their dead cycles must still be freed, and every finaliser and weakref
# callback run once. When finalisers run is allowed to differ from
# CPython's, so each case compares what ran by the end, sorted, and never
# gc.collect()'s count.
import gc
import weakref

LOG = []
SAVED = []


class N:
    def __init__(s, v, next):
        s.v = v
        s.next = next


class S:
    __slots__ = ('v', 'next')

    def __init__(s, v, next):
        s.v = v
        s.next = next


class D:
    def __init__(s, v, next):
        s.v = v
        s.next = next

    def __del__(s):
        LOG.append(('D', s.v))


class Res:
    def __init__(s, v):
        s.v = v

    def __del__(s):
        LOG.append(('del', s.v))


class Raiser:
    # brings back the node it holds, once
    def __init__(s, node):
        s.node = node

    def __del__(s):
        LOG.append(('back', s.node.v))
        SAVED.append(s.node)


def pairs(n):
    total = 0
    for i in range(n):
        a = N(i, None)
        b = N(i + 1, a)
        a.next = b
        total += a.next.v + b.next.v
    return total


def pairs_slots(n):
    total = 0
    for i in range(n):
        a = S(i, None)
        b = S(i + 1, a)
        a.next = b
        total += a.next.next.v + b.v
    return total


def self_linked(n):
    total = 0
    for i in range(n):
        a = N(i, None)
        a.next = a
        total += a.next.next.v
    return total


def ring(n):
    first = N(0, None)
    last = first
    for i in range(1, n):
        last = N(i, last)
    first.next = last
    return first


def rings(n):
    total = 0
    for i in range(n):
        r = ring(i % 5 + 1)
        total += r.next.v
    return total


def doubly_linked(n):
    head = N(-1, None)
    head.prev = None
    node = head
    for i in range(n):
        nxt = N(i, None)
        nxt.prev = node
        node.next = nxt
        node = nxt
    total = 0
    while node is not None:
        total += node.v
        node = node.prev
    return total


def parent_in_tuple(n):
    # the cycle closes through a tuple
    total = 0
    for i in range(n):
        a = N(i, None)
        b = N(i + 1, a)
        a.next = (b, i)
        total += a.next[0].next.v + a.next[1]
    return total


def parent_in_list(n):
    # the cycle closes through a list
    total = 0
    for i in range(n):
        a = N(i, None)
        b = N(i + 1, a)
        a.next = [b]
        total += a.next[0].next.v
    return total


def with_collect(n):
    # pairs dropped, collected every few rounds
    gc.collect()
    total = 0
    for i in range(n):
        a = N(i, None)
        a.next = N(i + 1, a)
        total += a.next.next.v
        if i % 3 == 2:
            gc.collect()
    gc.collect()
    return total


def finalisers(n):
    # each node of a dropped pair holds something with __del__
    gc.collect()
    del LOG[:]
    for i in range(n):
        a = N(Res(i), None)
        b = N(Res(-i), a)
        a.next = b
    a = b = None
    gc.collect()
    return sorted(LOG)


def finaliser_class(n):
    # the nodes' class has __del__
    gc.collect()
    del LOG[:]
    for i in range(n):
        a = D(i, None)
        b = D(-i, a)
        a.next = b
    a = b = None
    gc.collect()
    return sorted(LOG)


def callbacks(n):
    # a weak reference with a callback to each pair's second node
    gc.collect()
    del LOG[:]
    refs = []
    for i in range(n):
        a = N(i, None)
        a.next = N(-i, a)
        refs.append(weakref.ref(a.next, lambda w, i=i: LOG.append(('cb', i))))
    a = None
    gc.collect()
    return sorted(LOG), [w() is None for w in refs]


def weakref_kept(n):
    # a weak reference read while the pair lives
    gc.collect()
    got = []
    for i in range(n):
        a = N(i, None)
        a.next = N(-i, a)
        w = weakref.ref(a)
        got.append(w().next.v)
        a = None
        gc.collect()
        got.append(w())
    return got


def held_by_real(n):
    # pairs kept in a real list, then let go
    gc.collect()
    del LOG[:]
    keep = []
    for i in range(n):
        a = N(Res(i), None)
        a.next = N(i + 1, a)
        keep.append(a)
    total = 0
    for a in keep:
        total += a.next.next.next.v.v
    a = None
    del keep[:]
    gc.collect()
    return total, sorted(LOG)


def held_by_global(n):
    gc.collect()
    del LOG[:]
    for i in range(n):
        a = N(Res(i), None)
        a.next = N(i + 1, a)
        SAVED.append(a)
    total = sum([a.next.next.v.v for a in SAVED])
    del SAVED[:]
    gc.collect()
    return total, sorted(LOG)


def resurrected(n):
    # a finaliser brings a dead cycle back; it runs once, and the cycle
    # is freed when let go again
    gc.collect()
    del LOG[:]
    del SAVED[:]
    for i in range(n):
        a = N(i, None)
        a.next = N(-i, a)
        a.res = Raiser(a)
    a = None
    gc.collect()
    back = sorted([(a.v, a.next.next is a, a.next.v) for a in SAVED])
    del SAVED[:]
    gc.collect()
    return back, sorted(LOG)


def many_rounds(n):
    # memory stays flat over many dropped cycles
    total = 0
    for i in range(n):
        a = N(i, None)
        b = N(i, a)
        c = N(i, b)
        a.next = c
        total += a.next.next.next.v
    return total


CASES = [
    ('pairs', "[(1,), (100,)]", {}),
    ('pairs_slots', "[(1,), (100,)]", {}),
    ('self_linked', "[(1,), (100,)]", {}),
    ('rings', "[(1,), (50,)]", {}),
    ('doubly_linked', "[(0,), (1,), (50,)]", {}),
    ('parent_in_tuple', "[(1,), (100,)]", {}),
    ('parent_in_list', "[(1,), (100,)]", {}),
    ('with_collect', "[(10,)]", {}),
    ('finalisers', "[(1,), (5,)]", {}),
    ('finaliser_class', "[(1,), (5,)]", {}),
    ('callbacks', "[(1,), (5,)]", {}),
    ('weakref_kept', "[(3,)]", {}),
    ('held_by_real', "[(1,), (5,)]", {}),
    ('held_by_global', "[(1,), (5,)]", {}),
    ('resurrected', "[(1,), (3,)]", {}),
    ('many_rounds', "[(5000,)]", {}),
]
