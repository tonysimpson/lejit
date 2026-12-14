# Slices of compact lists (plistobject.c, pieces lists): slices of lists
# compiled code made, of ints, floats, objects and instances, their
# concatenations and their stores into slices, made only where they are
# used. Results, the order objects die in, lists changed after a slice was
# taken, lists stored into a slice of themselves, slices given to C code.
LOG = []


class Node:
    def __init__(self, v):
        self.v = v

    def __repr__(self):
        return 'Node(%r)' % (self.v,)


class Noisy:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append(self.name)

    def __repr__(self):
        return 'Noisy(%r)' % (self.name,)


BOUNDS = [None, -9, -5, -1, 0, 1, 3, 8, 9]
STEPS = [None, 1, 2, -1, -2, 3]


def ints(n):
    a = list(range(n))
    out = []
    for i in range(-2, n + 2):
        out.append((a[i:], a[:i], a[i:i + 1], a[::-1], a[i::-1], a[:i:2]))
    return out


def bounds_and_steps(n):
    a = list(range(n))
    f = [x * 0.5 for x in range(n)]
    o = [str(x) for x in range(n)]
    out = []
    for lo in BOUNDS:
        for hi in BOUNDS:
            for st in STEPS:
                out.append((a[lo:hi:st], f[lo:hi:st], o[lo:hi:st]))
    return out


def instances(n):
    # a list of compact instances: their slices hold the same instances
    a = [Node(i) for i in range(n)]
    s = a[1:] + a[:1]
    t = a[::-2]
    same = all(x is y for x, y in zip(s, a[1:] + a[:1]))
    s[0].v = 'changed'
    return [x.v for x in a], [x.v for x in s], [x.v for x in t], same


def concatenations(n):
    a = list(range(n))
    f = [x * 0.25 for x in range(n)]
    o = [str(x) for x in range(n)]
    nodes = [Node(i) for i in range(n)]
    e = []
    x = 'item'
    out = []
    out.append(a[1:] + a[:1])
    out.append(a[:2] + f[1:])
    out.append(f[1:] + f[:1] + [1.5])
    out.append(a[1:] + [7] + a[:1])
    out.append(a[1:] + [x])
    out.append(a[1:] + o[:2] + a[:1])
    out.append([x, 2] + a[2:])
    out.append(a[2:] + e + e[1:])
    out.append(e[:] + e)
    out.append(a[1:] + a)
    out.append(a + a[1:])
    out.append(a[:1] + nodes[1:3] + a[2:])
    out.append([y.v for y in nodes[2:] + nodes[:2]])
    out.append(a[::-1] + a[1::2] + f[::3] + o[:1])
    return out


def drop_one(n):
    # a[:i] + a[i+1:], as permutation and n-queens code makes them
    a = list(range(n))
    out = []
    for i in range(n):
        rest = a[:i] + a[i + 1:]
        out.append(rest)
    return out, a


def permutations(n):
    # nqueens' permutations
    pool = tuple(range(n))
    r = n
    indices = list(range(n))
    cycles = list(range(n - r + 1, n + 1))[::-1]
    out = [tuple(pool[i] for i in indices[:r])]
    while n:
        for i in reversed(range(r)):
            cycles[i] -= 1
            if cycles[i] == 0:
                indices[i:] = indices[i + 1:] + indices[i:i + 1]
                cycles[i] = n - i
            else:
                j = cycles[i]
                indices[i], indices[-j] = indices[-j], indices[i]
                out.append(tuple(pool[i] for i in indices[:r]))
                break
        else:
            return out


def stores(n):
    # into slices of other lengths, growing and shrinking the list
    out = []
    src = list(range(100, 100 + n))
    fsrc = [x + 0.5 for x in range(n)]
    for lo in BOUNDS:
        for hi in BOUNDS:
            t = list(range(n))
            t[lo:hi] = src[1:] + src[:1]
            u = list(range(n))
            u[lo:hi] = src[::-1]
            v = list(range(n))
            v[lo:hi] = fsrc[1:3]
            w = [str(x) for x in range(n)]
            w[lo:hi] = src[2:] + [None]
            out.append((t, u, v, w, len(t), len(u), len(v), len(w)))
    return out


def aliased(n):
    # a list stored into a slice of itself
    out = []
    a = list(range(n))
    a[:] = a
    out.append(list(a))
    a[:] = a[::-1]
    out.append(list(a))
    a[1:] = a[:-1] + a[-1:]
    out.append(list(a))
    a[2:] = a
    out.append(list(a))
    a[:3] = a[3:] + a[:3]
    out.append(list(a))
    b = [str(x) for x in range(n)]
    b[1:3] = b[::-1]
    out.append(b)
    return out


def chained(n):
    # the same value stored into two slices: the second sees the items the
    # first stored, not the source as the first store changed it
    a = list(range(n))
    c = list(range(10, 10 + n))
    a[0:1] = c[5:] = a[2:]
    b = [str(x) for x in range(n)]
    d = [str(x) for x in range(10, 10 + n)]
    b[0:1] = d[5:] = b[2:] + b[:1]
    return a, c, b, d


def changed_after(n):
    # slices taken before the list changes keep the items they had
    out = []
    a = list(range(n))
    s = a[1:]
    a[0] = 'changed'
    t = a[2:] + a[:1]
    a[1] = t
    a.append(9)
    u = a[3:]
    a[3:5] = [0.5]
    a.extend(u)
    out.append((s, t, u, a))
    f = [x * 0.5 for x in range(n)]
    g = f[:2] + f[-1:]
    f[0] = 'widened'
    out.append((g, f, f[:3] + g))
    return out


def deleted(n):
    out = []
    a = list(range(n))
    s = a[2:] + a[:2]
    del a[1:3]
    out.append((s, a, a[1:]))
    t = a[:]
    del a[:]
    out.append((t, a, a[:] + t[1:]))
    return out


def mutate(l):
    l.reverse()
    l.append('m')


def changed_by_call(n):
    a = list(range(n))
    s = a[1:] + a[:1]
    mutate(a)
    t = a[2:] + a[:2]
    return s, t, a


def across_branches(n):
    out = []
    a = list(range(n))
    for i in range(n):
        s = a[i:] + a[:i]
        if i % 2:
            a[0] = i
        out.append(s)
        out.append(a[:i] if i % 3 else a[i:][::-1])
    return out


def to_c(n):
    # slices given to C code, which gets real lists
    a = list(range(n))
    f = [x * 0.5 for x in range(n)]
    nodes = [Node(i) for i in range(n)]
    out = []
    out.append(sorted(a[1:] + a[:1], reverse=True))
    out.append(len(a[2:] + a[:1]))
    out.append(repr(a[::-1]))
    out.append(str(f[1:] + f[:1]))
    out.append(tuple(a[1:3] + [None]))
    out.append(sum(f[::2]))
    out.append(max(a[1:] + a[:2]))
    out.append(repr(nodes[1:] + nodes[:1]))
    out.append(type(a[1:]).__name__)
    out.append(list(map(str, a[:3] + a[-2:])))
    out.append(a[1:] == a[1:] + [])
    out.append(a[1:] < a[2:])
    out.append(3 in a[2:])
    out.append(a[1:].index(n - 1) if n > 1 else None)
    return out


def repeats(n):
    # [x] * n lists, whose items are one value
    a = [0] * n
    b = [None] * n
    out = [a[1:], b[:2] + b[3:], a[::-1] + a[:1]]
    a[1:3] = b[1:] + a[:1]
    out.append(a)
    return out


def death_order(n):
    del LOG[:]
    l = [Noisy(i) for i in range(n)]
    l[1:4] = l[0:1] + [Noisy('a'), Noisy('b')]
    LOG.append('same length')
    l[0:2] = l[3:4] + l[2:3] + [Noisy('c'), Noisy('d')]
    LOG.append('longer')
    l[:] = l[5:6] + l[0:1]
    LOG.append('shorter')
    s = l[1:] + l[:1]
    del l
    LOG.append('list gone')
    del s
    return list(LOG)


def errors(n):
    out = []
    a = list(range(n))
    for v in [a[1:] + a[:1], a[::-1]]:
        try:
            a[::2] = v
        except ValueError as e:
            out.append(str(e))
        try:
            v + (1,)
        except TypeError as e:
            out.append(str(e))
    try:
        a[1:'x'] + a
    except TypeError as e:
        out.append(str(e))
    return out


def rotate_loop(n):
    # warm: the rotation stores into the list it reads
    indices = list(range(6))
    s = 0
    for k in range(n):
        i = k % 5
        indices[i:] = indices[i + 1:] + indices[i:i + 1]
        indices[i], indices[-1] = indices[-1], indices[i]
        s += indices[0] * k
    return s, indices


CASES = [
    ('ints', [(0,), (1,), (6,)], {}),
    ('bounds_and_steps', [(0,), (8,)], {}),
    ('instances', [(1,), (5,)], {}),
    ('concatenations', [(0,), (5,)], {}),
    ('drop_one', [(1,), (5,)], {}),
    ('permutations', [(1,), (4,)], {}),
    ('stores', [(0,), (3,), (8,)], {}),
    ('aliased', [(0,), (1,), (6,)], {}),
    ('chained', [(0,), (6,)], {}),
    ('changed_after', [(5,)], {}),
    ('deleted', [(0,), (5,)], {}),
    ('changed_by_call', [(5,)], {}),
    ('across_branches', [(6,)], {}),
    ('to_c', [(1,), (5,)], {}),
    ('repeats', [(5,)], {}),
    ('death_order', [(8,)], {}),
    ('errors', [(5,)], {}),
    ('rotate_loop', [(1000,)], {}),
]
