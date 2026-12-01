# Lists that compiled code makes go compact, out of CPython's heap, with
# the instances stored in them. Whatever reaches them from outside compiled
# code finds the lists CPython would have made: C functions, identity,
# aliases, the collector and its functions, and frames.
import gc, sys


class Node:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __repr__(self):
        return 'Node(%r, %r)' % (self.x, self.y)


def appended_walked(n):
    out = []
    for i in range(n):
        out.append(Node(i, -i))
    s = 0
    for node in out:
        s += node.x - node.y
    return s, len(out), out[-1] if out else None


def comprehension(n):
    out = [Node(i, i) for i in range(n)]
    return [node.x for node in out], out[1:3], len(out[2:])


def indexed(n):
    # a list goes compact only once it holds an instance
    xs = [Node(-1, -1)]
    for i in range(n):
        xs.append(i)
    for i in range(1, n + 1):
        xs[i] = xs[i] * 2 + xs[-1]
    xs[0] = xs[0].x
    try:
        xs[n + 1] = 0
    except IndexError as e:
        err = str(e)
    try:
        xs[n + 1]
    except IndexError as e:
        err += str(e)
    return xs, xs[-1], err


def contains(n):
    a, b = Node(1, 1), Node(2, 2)
    xs = [a]
    for i in range(n):
        xs.append(i)
    return (a in xs, b in xs, n - 1 in xs, n in xs, 1.0 in xs,
            Node(1, 1) in xs)


class Equal:
    seen = []

    def __init__(self, k):
        self.k = k

    def __eq__(self, other):
        Equal.seen.append(self.k)
        return False


def contains_calls_eq(n):
    del Equal.seen[:]
    xs = []
    for i in range(n):
        xs.append(Equal(i))
    found = Equal(-1) in xs
    return found, list(Equal.seen)


def unpacked(n):
    total = 0
    for i in range(n):
        xs = [i, i + 1, i + 2, i + 3, Node(i, i)]
        a, b, c, d, e = xs
        total += a + d + e.x
        xs.append(0)
        try:
            a, b, c, d, e = xs
        except ValueError as ex:
            err = str(ex)
    return total, err


def aliased(n):
    a = []
    b = a
    for i in range(n):
        a.append(Node(i, i))
    b.append(Node(-1, -1))
    c = b[:]
    c.append(0)
    return a is b, b is c, len(a), len(c), a[-1], b[0] is a[0]


def given_to_c(n):
    out = []
    for i in range(n):
        out.append(Node(i, str(i)))
    out.sort(key=lambda node: -node.x)
    return out, sorted(o.x for o in out), ','.join(o.y for o in out)


def grown_during_loop(n):
    xs = [Node(-1, -1)]
    for i in range(4):
        xs.append(i)
    seen = []
    for x in xs:
        if x.__class__ is Node:
            x = x.x
        seen.append(x)
        if len(seen) < n:
            xs.append(x + 10)
    return seen, xs


def nested(n):
    out = []
    for i in range(n):
        inner = [i, i]
        inner.append(Node(i, i))
        out.append(inner)
    return sum(l[2].x + l[0] for l in out), out


def displays(n):
    t = 0
    for i in range(n):
        consts = [1, 2, 3, 4, 5, 6]
        t += consts[i % 6]
        made = [i, i, i, i, Node(i, i)]
        t += made[4].x
    return t, consts, made


def in_instance(n):
    node = None
    for i in range(n):
        node = Node([i, i, i, i, Node(i, i)], node)
    out = []
    while node is not None:
        out.append(node.x[4].x + node.x[0])
        node = node.y
    return out


def appender(xs, x):
    xs.append(x)
    return xs


def passed_to_callee(n):
    xs = []
    for i in range(n):
        appender(xs, Node(i, i))
    ys = appender([1, 2], Node(0, 0))
    return [node.x for node in xs], ys


def made(n):
    return [Node(i, i) for i in range(n)]


def returned(n):
    t = 0
    for k in range(10):
        xs = made(n)
        t += len(xs) + (xs[-1].x if xs else 0)
    return t, made(n)


def identity(n):
    xs = [Node(i, i) for i in range(n)]
    xs.append(xs)
    return (xs[-1] is xs, xs[-1][-1] is xs, xs[0] is xs[0], xs == xs,
            id(xs) == id(xs[-1]), repr(xs[:2]))


def frame_sees(n):
    xs = []
    for i in range(n):
        xs.append(Node(i, i))
        if i == n // 2:
            seen = sys._getframe().f_locals['xs']
            seen.append(Node(-1, -1))
    return [node.x for node in xs], seen is xs


def referrers(n):
    xs = []
    for i in range(n):
        xs.append(Node(i, i))
    first = xs[0]
    found = [r for r in gc.get_referrers(first) if type(r) is list]
    return len(found), found[0] is xs if found else None


def sizes(n):
    xs = [Node(-1, -1)]
    for i in range(n):
        xs.append(i)
    real = list(xs)
    # a compact list says its own size; a real one CPython's
    return sys.getsizeof(xs) > 0, sys.getsizeof(real) == real.__sizeof__() + (
        sys.getsizeof([]) - [].__sizeof__())


DIED = []


class Finalised:
    def __init__(self, x):
        self.x = x

    def __del__(self):
        DIED.append(self.x)


def frees_at_return(n):
    xs = [Node(-1, -1)]
    for i in range(n):
        xs.append(Finalised(i))
    return len(xs)


def freed_items(n):
    del DIED[:]
    frees_at_return(n)
    return sorted(DIED)


CASES = [
    ('appended_walked', "[(0,), (1,), (3,), (4,), (5,), (50,)]", {}),
    ('comprehension', "[(0,), (3,), (20,)]", {}),
    ('indexed', "[(1,), (5,), (30,)]", {}),
    ('contains', "[(1,), (20,)]", {}),
    ('contains_calls_eq', "[(0,), (5,)]", {}),
    ('unpacked', "[(1,), (20,)]", {}),
    ('aliased', "[(0,), (20,)]", {}),
    ('given_to_c', "[(1,), (20,)]", {}),
    ('grown_during_loop', "[(1,), (6,), (30,)]", {}),
    ('nested', "[(1,), (20,)]", {}),
    ('displays', "[(1,), (20,)]", {}),
    ('in_instance', "[(1,), (20,)]", {}),
    ('passed_to_callee', "[(0,), (20,)]", {}),
    ('returned', "[(0,), (3,), (20,)]", {}),
    ('identity', "[(0,), (5,)]", {}),
    ('frame_sees', "[(2,), (20,)]", {}),
    ('referrers', "[(3,), (20,)]", {}),
    ('sizes', "[(3,), (20,)]", {}),
    ('freed_items', "[(3,), (20,)]", {}),
]
