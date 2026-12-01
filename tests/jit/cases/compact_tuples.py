# Tuples that compiled code stores where they outlive its registers go
# compact, out of CPython's heap: into lists, instances' slots, other
# tuples, and loops that nest them. Whatever reaches them from outside
# compiled code finds the tuples CPython would have made: C functions,
# identity, id(), hashes, the collector's functions, and frames.
import gc, math, sys


class Node:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __repr__(self):
        return 'Node(%r, %r)' % (self.x, self.y)


def pairs_unpacked(n):
    out = []
    for i in range(n):
        out.append((i, Node(i, -i)))
    s = 0
    for i, node in out:
        s += i + node.x - node.y
    return s, len(out), out[-1] if out else None, [t[0] for t in out]


def items(n):
    out = []
    for i in range(n):
        out.append((i, i * 0.5, str(i), Node(i, i), None, True))
    got = []
    for t in out:
        got.append((len(t), t[0], t[1], t[-4], t[3].x, t[4], t[5], bool(t)))
        for k in range(len(t)):
            got.append(t[k] if k != 3 else t[k].y)
        for x in t:
            got.append(x if type(x) is not Node else x.x)
    try:
        out[0][6]
    except IndexError as e:
        got.append(str(e))
    try:
        out[0][-7]
    except IndexError as e:
        got.append(str(e))
    return got


def objects_iterated(n):
    out = []
    for i in range(n):
        out.append((str(i), Node(i, i), str(-i)))
    got = []
    for t in out:
        for x in t:
            got.append(x)
        k = len(got) % 3
        got.append(t[k])
    return got


CONST_PAIR = (0, None)


def identity(n):
    out = []
    for i in range(n):
        t = (i, Node(i, i))
        out.append(t)
        out.append(t)
    same = [out[k] is out[k + 1] for k in range(0, len(out), 2)]
    other = [out[k] is out[k + 2] for k in range(0, len(out) - 2, 2)]
    ids = [id(out[k]) == id(out[k + 1]) for k in range(0, len(out), 2)]
    return same, other, ids, out[0] is None, out[0] is CONST_PAIR


def ids_kept(n):
    out = [(i, i + 1) for i in range(n)]
    first = id(out[0]) if out else 0
    again = id(out[0]) if out else 0
    return first == again, out[0] if out else None


def hashed(n):
    out = []
    for i in range(n):
        out.append((i, i * 0.25, str(i)))
    d = {}
    for t in out:
        d[t] = t[0]
    return (sorted(d.values()), [hash(t) == hash((t[0], t[1], t[2]))
                                 for t in out], (1, 0.25, '1') in d)


def sizes(n):
    out = []
    for i in range(n):
        out.append((i, Node(i, i)))
    # a compact tuple says its own size; a real one CPython's
    return [sys.getsizeof(t) > 0 for t in out], sys.getsizeof((n, n)) > 0


def given_to_c(n):
    out = []
    for i in range(n):
        out.append((n - i, str(i), i * 1.5))
    return (repr(out), sorted(out), max(out), tuple(out[0]), list(out[-1]),
            '%s-%s-%s' % out[0], str(out[1]), ','.join(t[1] for t in out))


def nested(n):
    out = []
    for i in range(n):
        out.append(((i, i + 1), (Node(i, i), (i * 2,))))
    s = 0
    for (a, b), (node, (c,)) in out:
        s += a + b + node.x + c
    return s, out[-1][0], out[-1][1][1][0], out[-1][1][0].y, out


def nan_items(n):
    nan = float('nan')
    out = []
    for i in range(n):
        x = nan * i
        out.append((x,))
        out.append((x,))
        out.append((nan * i,))
        out.append((nan,))
    got = []
    for k in range(0, len(out), 4):
        got.append((out[k] == out[k + 1], out[k] == out[k + 2],
                    out[k + 3] == (nan,), out[k] != out[k + 1],
                    out[k][0] is out[k + 1][0], out[k][0] == out[k][0],
                    out[k][0] in out[k + 1], math.isnan(out[k + 2][0])))
    return got


def compared(n):
    out = []
    for i in range(n):
        out.append((i, i + 1))
        out.append((i, Node(i, i)))
    got = []
    for k in range(0, len(out), 2):
        t = out[k]
        got.append((t == (k // 2, k // 2 + 1), t != (k // 2, 0), t == (0,),
                    t == out[k], t == out[k + 1], t < (k, k), t in out,
                    k // 2 in t, -1 in t, (k // 2, k // 2 + 1) == t))
    return got


class Equal:
    seen = []

    def __init__(self, k):
        self.k = k

    def __eq__(self, other):
        Equal.seen.append(self.k)
        return self.k == getattr(other, 'k', None)

    __hash__ = None


def eq_calls(n):
    del Equal.seen[:]
    out = []
    for i in range(n):
        out.append((Equal(i), Equal(-i), i))
    got = []
    for t in out:
        got.append(t == (Equal(t[0].k), Equal(0), 0))
        got.append(Equal(-1) in t)
    return got, list(Equal.seen)


def unpack_errors(n):
    out = []
    for i in range(n):
        out.append((i, i, Node(i, i)))
    errs = []
    for t in out:
        try:
            a, b = t
        except ValueError as e:
            errs.append(str(e))
        try:
            a, b, c, d = t
        except ValueError as e:
            errs.append(str(e))
        a, *rest = t
        errs.append((a, len(rest)))
    return errs


def in_slots(n):
    node = None
    for i in range(n):
        node = Node((i, (i, -i)), node)
    out = []
    while node is not None:
        a, (b, c) = node.x
        out.append(a + b + c + node.x[1][1])
        node = node.y
    return out


def slot_stored(n):
    keep = Node(0, 0)
    s = 0
    for i in range(n):
        keep.x = (i, i + 1)
        keep.y = (keep.x, Node(i, i))
        a, b = keep.x
        s += a + b + keep.y[1].x + keep.y[0][1]
    return s, keep.x, keep.y[0] is keep.x


def grown(n):
    t = None
    for i in range(n):
        t = (i, t)
    out = []
    while t is not None:
        out.append(t[0])
        t = t[1]
    return out


def grown_nodes(n):
    t = ()
    for i in range(n):
        t = (Node(i, i), i * 0.5, t)
    out = []
    while t:
        node, f, t = t
        out.append(node.x + f)
    return out


def frame_sees(n):
    out = []
    for i in range(n):
        out.append((i, Node(i, i)))
    t = out[-1]
    seen = sys._getframe().f_locals['t']
    return seen is t, seen is out[-1], seen


def referrers(n):
    out = []
    for i in range(n):
        out.append((i, Node(i, i)))
    first = out[0][1]
    found = [r for r in gc.get_referrers(first) if type(r) is tuple]
    return len(found), found[0] is out[0] if found else None


def callee(t):
    a, b = t
    return a + b.x, t


def passed(n):
    out = []
    for i in range(n):
        out.append((i, Node(i, i)))
    got = []
    for t in out:
        s, back = callee(t)
        got.append((s, back is t))
    return got


def made(i):
    return [(i, Node(i, i)), (i + 1, Node(i, i))]


def returned(n):
    s = 0
    for i in range(n):
        xs = made(i)
        s += xs[0][0] + xs[1][1].x
    return s, made(n)


CASES = [
    ('pairs_unpacked', "[(0,), (1,), (3,), (50,)]", {}),
    ('items', "[(1,), (20,)]", {}),
    ('objects_iterated', "[(1,), (20,)]", {}),
    ('identity', "[(1,), (20,)]", {}),
    ('ids_kept', "[(1,), (20,)]", {}),
    ('hashed', "[(1,), (20,)]", {}),
    ('sizes', "[(1,), (20,)]", {}),
    ('given_to_c', "[(1,), (20,)]", {}),
    ('nested', "[(1,), (20,)]",
     {'xfail': 'two reads of one block in a value being returned: the '
               'first made real forgets the block '
               '(pobject.c:compute_compact looks for the other only in the '
               'frame), as for compact instances'}),
    ('nan_items', "[(1,), (20,)]", {}),
    ('compared', "[(1,), (20,)]", {}),
    ('eq_calls', "[(1,), (5,)]", {}),
    ('unpack_errors', "[(1,), (20,)]", {}),
    ('in_slots', "[(1,), (20,)]", {}),
    ('slot_stored', "[(1,), (20,)]", {}),
    ('grown', "[(0,), (3,), (30,)]", {}),
    ('grown_nodes', "[(0,), (3,), (30,)]", {}),
    ('frame_sees', "[(1,), (20,)]", {}),
    ('referrers', "[(3,), (20,)]", {}),
    ('passed', "[(1,), (20,)]", {}),
    ('returned', "[(1,), (20,)]", {}),
]
