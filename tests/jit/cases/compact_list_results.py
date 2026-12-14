# What list operations make from compact lists stays compact: list(range),
# slices of any step, concatenation, repetition, sorted(), list() and
# slice stores and deletes. Whatever looks from outside compiled code
# finds what CPython would have made: identity, aliases, weak references
# and finalisers of the items, their counts, frames and C functions.
import gc, sys, weakref


class Node:
    def __init__(self, k):
        self.k = k

    def __repr__(self):
        return 'Node(%r)' % self.k


class Noisy:
    log = []

    def __init__(self, k):
        self.k = k

    def __del__(self):
        Noisy.log.append(self.k)


def ranged(n):
    a = list(range(n))
    b = list(range(2, n, 3))
    c = list(range(n, -n, -2))
    d = list(range(5, 5))
    a.append(-1)
    d.append(1.5)
    c[0] = 'x'
    return a, b, c, d, len(a), a is not b, type(a)


def ranged_in_loop(n):
    t = 0
    for k in range(n):
        a = list(range(k))
        if a:
            a[0] = k
            t += a[0] + a[-1] + len(a)
    return t


def ranged_seen(n):
    a = list(range(n))
    a.append(n)
    return sys.getsizeof(a) > 0, gc.is_tracked(a), a[n // 2:], sorted(a)[-1]


def stepped(n):
    a = [Node(i) for i in range(n)]
    b = a[::-1]
    c = a[::2]
    d = a[n:0:-3]
    e = a[1::-1]
    same = all(x is y for x, y in zip(b, reversed(a)))
    return ([x.k for x in b], [x.k for x in c], [x.k for x in d],
            [x.k for x in e], same, b is not a)


def stepped_raw(n):
    a = list(range(n))
    f = [i / 2 for i in range(n)]
    return a[::-1], a[::3], a[-2::-2], f[::-1], a[100::-1], a[::-1][::-1]


def stepped_counts(n):
    x = Node(-1)
    a = [x] * 2 + [Node(i) for i in range(n)]
    before = sys.getrefcount(x)
    b = a[::-1]
    c = a[::2]
    after = sys.getrefcount(x)
    del b, c
    return after - before, sys.getrefcount(x) - before


def concat_slices(n):
    a = list(range(n))
    t = 0
    for i in range(n):
        b = a[i + 1:] + a[i:i + 1]
        b[0] = -i
        t += b[0] + b[-1] + len(b)
    return t, a


def slice_store(n):
    a = list(range(n))
    for i in range(n):
        a[i:] = a[i + 1:] + a[i:i + 1]
    b = list(range(n))
    b[1:3] = [7.5, 8.5]
    c = list(range(n))
    c[2:2] = c
    d = []
    d[0:0] = list(range(3))
    e = list(range(n))
    e[1:] = []
    return a, b, c, d, e


def slice_store_objects(n):
    a = [Node(i) for i in range(n)]
    keep = a[0]
    r = weakref.ref(a[1]) if n > 1 else None
    a[0:2] = [Node(-1)]
    alive = r() is not None if r is not None else None
    a[1:1] = list(range(3))
    return [getattr(x, 'k', x) for x in a], keep.k, alive


def slice_store_frees_in_order(n):
    del Noisy.log[:]
    a = [Noisy(i) for i in range(n)]
    a[1:n - 1] = [Noisy(-1)]
    log = list(Noisy.log)
    del a
    # the list's finalisers run in no promised order
    return log, sorted(Noisy.log[len(log):])


def slice_delete(n):
    del Noisy.log[:]
    a = [Noisy(i) for i in range(n)]
    del a[::1][1:3]
    b = list(range(n))
    del b[2:]
    del a[1:3]
    log = list(Noisy.log)
    a = None
    return log, sorted(Noisy.log[len(log):]), b


def slice_store_aliased(n):
    a = list(range(n))
    b = a
    a[1:2] = list(range(10, 13))
    return a is b, b, len(b)


def slice_store_seen(n):
    a = [Node(i) for i in range(n)]
    a[1:] = a[:1]
    frame = sys._getframe()
    return [x.k for x in frame.f_locals['a']], len(gc.get_referents(a))


def repeated_and_sorted(n):
    a = list(range(n, 0, -1))
    b = a * 2
    c = sorted(a)
    d = list(a)
    b[0] = 'b'
    c[0] = 'c'
    d[0] = 'd'
    return a, b, c, d


def ids_of_items(n):
    a = [Node(i) for i in range(n)]
    b = a[::-1] + a[:1]
    return ([id(x) for x in b] == [id(x) for x in a[::-1] + a[:1]],
            b[0] is a[-1] if a else None)


def touch(xs):
    return len(xs)


def pieces_forced(n):
    # slices of real lists (made by C code), made before Python code runs
    objs = list(map(Node, range(n)))
    b = objs[1:] + objs[:1]
    c = objs[::-1]
    touch(objs)
    objs.append(Node(99))
    b[0] = 'z'
    same = [x is y for x, y in zip(c, reversed(objs[:n]))]
    r = weakref.ref(objs[0]) if n else None
    del objs[:]
    alive = r() is not None if r is not None else None
    return [getattr(x, 'k', x) for x in b], same, alive, len(c)


def unpack_pair(k):
    return k, Node(k)


def unpack_triple(k):
    return k, k / 3, (k, k)


def unpacked_returns(n):
    t = 0
    nodes = []
    for k in range(n):
        a, b = unpack_pair(k)
        x, y, z = unpack_triple(k)
        t += a + b.k + x + int(y) + z[0]
        if k % 7 == 0:
            nodes.append(b)
    return t, [b.k for b in nodes]


def unpacked_counts(n):
    keep = Node(-1)

    def pair(k):
        return keep, k

    before = sys.getrefcount(keep)
    for k in range(n):
        a, b = pair(k)
    after = sys.getrefcount(keep)
    return after - before, a is keep


def unpacked_weakref(n):
    del Noisy.log[:]

    def pair(k):
        return Noisy(k), Noisy(-k)

    refs = []
    for k in range(1, n + 1):
        a, b = pair(k)
        refs.append(weakref.ref(b))
        a = b = None
    return list(Noisy.log), [r() is None for r in refs]


def unpacked_kept_tuple(n):
    def pair(k):
        return (k, Node(k))

    out = []
    for k in range(n):
        t = pair(k)
        a, b = t
        out.append((t[0], a, b is t[1]))
    return out


def taken(pairs, i):
    t = pairs[i]
    pairs[i] = None
    return t


def taken_far(pairs, i, depth):
    if depth > 0:
        return taken_far(pairs, i, depth - 1)
    t = pairs[i]
    pairs[i] = None
    return t


class Kept:
    # never compact (its class has a __del__), so that sys.getrefcount
    # counts each reference as CPython's does: a compact object made real
    # is held once by its block for all the block's links
    def __del__(self):
        pass


def taken_apart(n):
    # a compact tuple only the frame holds, unpacked: its items are the
    # frame's, and the tuple is gone
    keep = Kept()
    del Noisy.log[:]
    pairs = [(i, Node(i), i / 2, keep, Noisy(i)) for i in range(n)]
    before = sys.getrefcount(keep)
    t = 0
    refs = []
    for i in range(n):
        a, b, c, d, e = taken(pairs, i)
        refs.append(weakref.ref(b))
        t += a + b.k + c + (d is keep)
        e = None
        x, y, z, w, v = taken_far([(i, Node(i), 0.5, keep, Noisy(-i))], 0, 1)
        t += x + y.k + z
    after = sys.getrefcount(keep)
    b = y = None
    gc.collect()
    return t, after - before, [r() is None for r in refs], list(Noisy.log)


CASES = [
    ('ranged', "[(0,), (1,), (9,)]", {}),
    ('ranged_in_loop', "[(0,), (5,), (30,)]", {}),
    ('ranged_seen', "[(1,), (9,)]", {}),
    ('stepped', "[(0,), (1,), (5,), (20,)]", {}),
    ('stepped_raw', "[(0,), (1,), (9,)]", {}),
    ('stepped_counts', "[(0,), (5,)]", {}),
    ('concat_slices', "[(1,), (9,)]", {}),
    ('slice_store', "[(1,), (3,), (9,)]", {}),
    ('slice_store_objects', "[(2,), (6,)]", {}),
    ('slice_store_frees_in_order', "[(3,), (8,)]", {}),
    ('slice_delete', "[(4,), (8,)]", {}),
    ('slice_store_aliased', "[(3,), (9,)]", {}),
    ('slice_store_seen', "[(1,), (5,)]", {}),
    ('repeated_and_sorted', "[(0,), (1,), (9,)]", {}),
    ('pieces_forced', "[(0,), (1,), (6,)]", {}),
    ('ids_of_items', "[(1,), (6,)]", {}),
    ('unpacked_returns', "[(0,), (1,), (30,)]", {}),
    ('unpacked_counts', "[(1,), (20,)]", {}),
    ('unpacked_weakref', "[(1,), (6,)]", {}),
    ('unpacked_kept_tuple', "[(1,), (5,)]", {}),
    ('taken_apart', "[(1,), (6,)]", {}),
]
