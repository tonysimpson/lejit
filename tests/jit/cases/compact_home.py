# A compact instance compiled code alone holds, here one a compiled callee
# returns, is taken back to a virtual one where its attributes are next
# read or stored, its block kept as its home: becoming compact again (a
# call, a store into a list, id(), a weak reference) writes it back into
# the same block, so its id never changes, and dying virtual it is freed
# then, with what it held, in CPython's order. One something else holds
# stays compact and shared.
import gc, sys, weakref

LOG = []


class Res:
    # a class with __del__ is never compact: the blocks hold it real
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append('del ' + self.k)


class Collects:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append('collect %s %s' % (self.k, gc.collect() >= 0))


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


# recursive, so not inlined: what it returns is compact
def make(i, n, y=None):
    if n > 0:
        return make(i, n - 1, y)
    return P(i, Res('r%d' % i) if y is None else y)


def kept(p, n):
    if n > 0:
        return kept(p, n - 1)
    return p


def read_and_dropped(n):
    """read and written virtual, then dropped: its slots' objects go when
    it does"""
    del LOG[:]
    out = []
    for i in range(n):
        p = make(i, 2)
        p.x += 1
        p.x += 2
        out.append((p.x, p.y.k))
        LOG.append('drop')
        p = None
        LOG.append('dropped')
    out.append(LOG[:])
    return out


def both_dropped(n):
    """dying virtual, it lets go of its slots in their order"""
    del LOG[:]
    for i in range(n):
        p = make(i, 2, Res('y%d' % i))
        p.x = Res('x%d' % i)
        LOG.append('drop')
        p = None
    return LOG[:]


def replaced(n):
    """a slot's object replaced while virtual goes at the store"""
    del LOG[:]
    for i in range(n):
        p = make(i, 2)
        p.y = Res('new%d' % i)
        LOG.append('stored')
        p.x = p.y.k
        LOG.append(p.x)
        p = None
    return LOG[:]


def id_kept(n):
    """id() before, while virtual, and after it is compact again"""
    out = []
    for i in range(n):
        p = make(i, 2)
        a = id(p)
        p.x += 1
        b = id(p)
        q = kept(p, 2)
        p.x += 1
        out.append((a == b, id(q) == a, q is p, p.x, hex(id(p)) in repr(p)))
    return out


def grown(n):
    """an attribute its block has no slot for: written back, then made
    real in its twin, so its id stays"""
    out = []
    for i in range(n):
        p = make(i, 2)
        a = id(p)
        p.x += 1
        p.z = i * 2
        out.append((p.x, p.z, id(p) == a, list(p.__dict__)))
    return out


def weak_self(n):
    """a weak reference to it makes it real in its twin; its callback runs
    when the last local goes"""
    del LOG[:]
    out = []
    for i in range(n):
        p = make(i, 2)
        a = id(p)
        p.x += 1
        r = weakref.ref(p, lambda r, i=i: LOG.append('callback %d' % i))
        out.append((r() is p, id(p) == a))
        LOG.append('drop')
        p = None
        LOG.append('dropped')
        out.append(r() is None)
    out.append(LOG[:])
    return out


def weak_slot(n):
    """a weak reference to a slot's object: its callback runs as the
    instance, dying virtual, lets go of it"""
    del LOG[:]
    out = []
    for i in range(n):
        p = make(i, 2)
        p.x = p.x * 2
        r = weakref.ref(p.y, lambda r, i=i: LOG.append('callback %d' % i))
        LOG.append('drop')
        p = None
        LOG.append('dropped')
        out.append(r() is None)
    out.append(LOG[:])
    return out


def collected_in_del(n):
    """gc.collect() run by a __del__ while the instance is virtual"""
    del LOG[:]
    out = []
    for i in range(n):
        p = make(i, 2)
        p.x = Collects('c%d' % i)
        p.x = 7
        out.append((p.x, p.y.k))
        p = None
    out.append(LOG[:])
    return out


def stored_in_list(n):
    """stored into a list, it is written back and shared"""
    out = []
    held = []
    for i in range(n):
        p = make(i, 2)
        p.x += 10
        held.append(p)
        p.x += 1
        out.append((held[-1].x, held[-1] is p))
    out.append([q.x for q in held])
    return out


def held_elsewhere(n):
    """one a list still holds stays compact, shared"""
    out = []
    held = []
    for i in range(n):
        p = kept(make(i, 2), 1)
        held.append(p)
        p = None
        p = kept(held[-1], 1)
        p.x += 5
        out.append((held[-1].x, held[-1] is p))
    return out


def in_loop(n):
    p = make(0, 2)
    for i in range(n):
        p.x += i
        if i % 3 == 0:
            p.y = Res('l%d' % i)
    return p


def looped(n):
    """taken back across a loop, returned compact, taken back again"""
    del LOG[:]
    p = in_loop(n)
    a = id(p)
    p.x += 1
    r = (p.x, p.y.k, id(p) == a)
    a = None
    p = None
    return r, LOG[:]


def self_stored(n):
    out = []
    for i in range(n):
        p = make(i, 2)
        p.x += 1
        p.me = p
        out.append((p.x, p.me is p))
        p.me = None
    return out


def raised(n):
    out = []
    for i in range(n):
        p = make(i, 2)
        p.x += 1
        try:
            p.x = p.x / 0
        except ZeroDivisionError:
            out.append(p.x)
    return out


def steps(n):
    for i in range(n):
        p = make(i, 2)
        p.x += 1
        yield p.x
        p.x += 1
        yield p.x, p.y.k


def generator(n):
    del LOG[:]
    return list(steps(n)), LOG[:]


def alias(n):
    out = []
    for i in range(n):
        p = make(i, 2)
        q = p
        p.x += 1
        out.append((q is p, q.x))
    return out


def order_kept(n):
    out = []
    for i in range(n):
        p = make(i, 2)
        p.z = 1
        q = make(i, 2)
        q.x += 1
        q.w = 2
        out.append((list(p.__dict__), list(q.__dict__)))
    return out


CASES = [
    ('read_and_dropped', "[(10,)]", {}),
    ('both_dropped', "[(10,)]", {}),
    ('replaced', "[(10,)]", {}),
    ('id_kept', "[(10,)]", {}),
    ('grown', "[(10,)]", {}),
    ('weak_self', "[(10,)]", {}),
    ('weak_slot', "[(10,)]", {}),
    ('collected_in_del', "[(4,)]", {}),
    ('stored_in_list', "[(10,)]", {}),
    ('held_elsewhere', "[(10,)]", {}),
    ('looped', "[(10,)]", {}),
    ('self_stored', "[(10,)]", {}),
    ('raised', "[(10,)]", {}),
    ('generator', "[(5,)]", {}),
    ('alias', "[(10,)]", {}),
    ('order_kept', "[(10,)]", {}),
]
