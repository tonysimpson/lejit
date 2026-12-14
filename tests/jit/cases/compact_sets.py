# Sets that compiled code makes go compact, out of CPython's heap, while
# they hold only ints, or the id()s of instances, which then stay compact
# too. Whatever reaches them from outside compiled code finds the set
# CPython would have made: the same order, hashes and errors.
import gc, sys


class Node:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def added_tested(n):
    s = set()
    for i in range(n):
        s.add(i * 7 % 13)
        s.add(-i)
        s.add(i << 40)
    found = 0
    for i in range(-n, 3 * n):
        found += i in s
    return list(s), len(s), found, -1 in s, (1 << 40) in s


def hashes_and_order(n):
    # keys that collide, of both signs, and past the hash modulus
    s = set()
    for i in range(n):
        s.add(i * 8)
        s.add(-(i << 50))
        s.add((1 << 61) - 1 + i)
        s.add(-2 + i % 2)
    return list(s), [hash(k) for k in s]


def iterated(n):
    s = set()
    for i in range(n):
        s.add(i * 37 % 101)
    out = []
    for k in s:
        out.append(k)
    it = iter(s)
    first = next(it, None)
    return out, [k for k in s], first, list(it)


def changed_while_iterated(n):
    s = set()
    for i in range(n):
        s.add(i)
    seen = []
    try:
        for k in s:
            seen.append(k)
            s.add(k + 1000)
    except RuntimeError as e:
        return seen, str(e)
    return seen, None


def widened(n):
    # a key of another kind makes it the real set it would be
    s = set()
    for i in range(n):
        s.add(i)
    s.add('a')
    s.add(2.5)
    s.add(True)
    return sorted(map(repr, s)), 1.0 in s, 'a' in s


def other_methods(n):
    s = set()
    for i in range(n):
        s.add(i)
    s.discard(0)
    t = s | {100}
    s.remove(1) if 1 in s else None
    return list(s), sorted(t), s.pop() if s else None, len(s)


def displays(n):
    s = {1, 2, n}
    c = {i % 17 for i in range(n)}
    return list(s), list(c), len(c)


def frozen(n):
    s = set()
    for i in range(n):
        s.add(i * 11)
    f = frozenset(s)
    return (list(f), 33 in f, len(f), hash(f) == hash(frozenset(list(s))),
            type(f).__name__, frozenset(set()) == frozenset())


def ids(n):
    nodes = [Node(i, i) for i in range(n)]
    s = set()
    for node in nodes:
        s.add(id(node))
    counted = 0
    for node in nodes:
        counted += id(node) in s
    return (len(s), counted, sorted(s) == sorted(map(id, nodes)),
            list(s) == [k for k in s])


def ids_given_to_c(n):
    nodes = [Node(i, i) for i in range(n)]
    s = set()
    for node in nodes:
        s.add(id(node))
    real = sorted(s)
    return [k == id(node) for k, node in zip(real, sorted(nodes, key=id))]


def ids_iterated(n):
    nodes = [Node(i, i) for i in range(n)]
    s = set()
    for node in nodes:
        s.add(id(node))
    total = 0
    for k in s:
        total += k in s
    return total, len(s)


def returned(n):
    s = set()
    for i in range(n):
        s.add(i * 3)
    return s


def returned_used(n):
    s = returned(n)
    return list(s), n in s, len(s)


def passed_to_callee(n):
    s = set()
    for i in range(n):
        s.add(i)
    return count_in(s, n)


def count_in(s, n):
    c = 0
    for i in range(2 * n):
        c += i in s
    return c


def identity(n):
    s = set()
    for i in range(n):
        s.add(i)
    t = s
    t.add(-1)
    return s is t, len(s), -1 in s, s == t


def frame_sees(n):
    s = set()
    for i in range(n):
        s.add(i)
        if i == n // 2:
            seen = sys._getframe().f_locals['s']
            seen.add(-1)
    return list(s), seen == s


def referents(n):
    s = set()
    for i in range(n):
        s.add(i + 1000)
    return sorted(gc.get_referents(s))


def in_instance(n):
    node = Node(set(), None)
    for i in range(n):
        node.x.add(i * 5)
    return list(node.x), 5 in node.x


def in_list(n):
    sets = []
    for i in range(n):
        s = set()
        s.add(i)
        s.add(i + 1)
        sets.append(s)
    return [list(s) for s in sets]


def from_generators(n):
    # set() of a generator: its loop compiled, each item added inline
    cols = range(n)
    vec = [(i * 5) % (n or 1) for i in cols]
    a = len(set(vec[i] + i for i in cols))
    b = set(vec[i] - i for i in cols)
    c = {(i * 37) % 11 - 1 for i in range(3 * n)}
    return a, list(b), list(c), len(c)


def sizes(n):
    s = set()
    for i in range(n):
        s.add(i)
    return sys.getsizeof(s) > 0, len(s)


def cleared(n):
    # clear() in the block: the order after it is a new set's, grown or
    # not, with ids among the keys
    p = Node(1, 2)
    s = set()
    for i in range(n):
        s.add(i * 8)
    s.add(id(p))
    s.clear()
    out = [len(s), list(s)]
    for i in range(n, 0, -1):
        s.add(i * 9)
    out.append(list(s))
    s.clear()
    s.clear()
    s.add(3)
    return out, list(s), p.x


def real_wide_ints(xs):
    # real ints of one, two and more digits, as from id() of real objects
    s = set()
    for x in xs:
        if x not in s:
            s.add(x)
    return list(s), len(s), [x in s for x in xs[:5]], -(1 << 40) in s


class Gone:
    pass


def real_ids(n):
    # id()s of real objects: counted once, equal to id() made outside,
    # and holding nothing
    import weakref
    objs = [Gone() for i in range(n)]
    gc.collect()
    seen = set()
    for o in objs + objs[::2]:
        k = id(o)
        if k not in seen:
            seen.add(k)
    same = sorted(seen) == sorted(map(id, objs))
    o = Gone()
    r = weakref.ref(o)
    k = id(o)
    del o
    return len(seen), same, r() is None, k > 0


class S(str):
    def __eq__(self, o):
        return str.__eq__(self, o.lower() if isinstance(o, str) else o)

    __hash__ = str.__hash__


def equal_str_keys(n):
    # str keys equal to members but not the same objects, wide ones, and a
    # str subclass with its own __eq__
    out = []
    for i in range(n):
        s = {'node%d' % k for k in range(8)} | {'wé%d' % i}
        hits = [''.join(['node', str(k)]) in s for k in range(10)]
        s.discard(''.join(['wé', str(i)]))
        out.append((hits, len(s), S('node1') in s, 'node3' in {S('node3')}))
    return out


CASES = [
    ('equal_str_keys', [(5,)], {}),
    ('added_tested', "[(0,), (1,), (5,), (40,)]", {}),
    ('hashes_and_order', "[(1,), (30,)]", {}),
    ('iterated', "[(0,), (3,), (60,)]", {}),
    ('changed_while_iterated', "[(1,), (10,)]", {}),
    ('widened', "[(0,), (10,)]", {}),
    ('other_methods', "[(3,), (20,)]", {}),
    ('displays', "[(1,), (40,)]", {}),
    ('frozen', "[(0,), (1,), (30,)]", {}),
    ('ids', "[(0,), (3,), (30,)]", {}),
    ('ids_given_to_c', "[(1,), (20,)]", {}),
    ('ids_iterated', "[(1,), (20,)]", {}),
    ('returned_used', "[(0,), (20,)]", {}),
    ('passed_to_callee', "[(0,), (20,)]", {}),
    ('identity', "[(0,), (5,)]", {}),
    ('frame_sees', "[(2,), (20,)]", {}),
    ('referents', "[(1,), (20,)]", {}),
    ('in_instance', "[(1,), (20,)]", {}),
    ('in_list', "[(1,), (10,)]", {}),
    ('sizes', "[(1,), (20,)]", {}),
    ('cleared', "[(0,), (3,), (40,)]", {}),
    ('from_generators', "[(0,), (1,), (8,), (40,)]", {}),
    ('real_ids', "[(1,), (40,)]", {}),
    ('real_wide_ints', "[([(1 << 40) + i * 7 for i in range(30)] * 2,), "
     "([-(1 << 40), 5, (1 << 70), -(1 << 59), 1 << 40, 5, 1 << 70],)]", {}),
]
