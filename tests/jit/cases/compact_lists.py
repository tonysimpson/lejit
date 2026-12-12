# Lists that compiled code makes go compact, out of CPython's heap, with
# the instances stored in them. Whatever reaches them from outside compiled
# code finds the lists CPython would have made: C functions, identity,
# aliases, the collector and its functions, and frames.
import gc, marshal, sys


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


def read_twice_returned(n):
    # both reads of one item give the one object, made real once
    out = []
    for i in range(n):
        out.append(Node(i, -i))
        out.append((i, Node(i, i)))
    a, b = out[1], out[1]
    return (a is b, out[-1], out[-1], out[-1][1], out[-2] is out[-2], out[0],
            out[0])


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
    return [node.x for node in xs], seen == xs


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
    real.__sizeof__()  # a C method makes it real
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



# Lists of ints or floats only keep them raw, unboxed; a store of another
# kind widens that list alone.

def int_items(n):
    xs = []
    for i in range(n):
        xs.append(i * 3 - n)
    s = 0
    for x in xs:
        s += x
    xs[0] = xs[-1] + 1
    a = xs[:3]
    return s, len(xs), xs[0], xs[-1], a, n in xs, -n in xs, 1.0 in xs, xs


def float_items(n):
    xs = []
    for i in range(n):
        xs.append(i * 0.5)
    s = 0.0
    for x in xs:
        s += x
    xs[-1] = -0.0
    return (s, xs[0], repr(xs[-1]), str(xs[1:3]), 0 in xs, 0.5 in xs,
            sorted(xs)[:2], xs)


def big_ints(n):
    xs = [1]
    for i in range(n):
        xs.append(2 ** 62 + i)
        xs.append(2 ** 64 * i)
        xs.append(-2 ** 63)
    return xs, sum(xs), xs[-2] == 0 or xs[-2] > 2 ** 64


def bools_not_ints(n):
    xs = []
    for i in range(n):
        xs.append(i % 2 == 0)
        xs.append(i)
    return [type(x).__name__ for x in xs[:4]], xs, True in xs, xs[0] is True


def nans(n):
    nan = float('nan')
    xs = [0.5]
    for i in range(n):
        xs.append(nan * i)
    xs.append(nan)
    y = xs[-1]
    return (nan in xs, y is nan, xs == xs, xs[-1] is xs[-1],
            [x != x for x in xs][:3], len(xs))


def negative_zero(n):
    xs = []
    for i in range(n):
        xs.append(-0.0 * i)
    return [repr(x) for x in xs][:3], 0.0 in xs, xs.index(0.0) if xs else None


def widened(n):
    a, b, c, d, e = [], [], [], [], []
    for i in range(n):
        a.append(i)
        b.append(i * 1.5)
        c.append(i)
        d.append(i)
        e.append(i * 1.5)
    a.append(1.5)
    b.append(2)
    c.append('s')
    d[0] = Node(1, 2)
    e.append(None)
    b[0] = 7
    return a, b, c, d, [type(x).__name__ for x in e], a[-1] + a[0]


def widened_in_loop(n):
    xs = []
    for i in range(n):
        if i == n // 2:
            xs.append('half')
        elif i % 3 == 0:
            xs.append(i * 0.25)
        else:
            xs.append(i)
    return xs


def raw_aliased(n):
    a = []
    b = a
    for i in range(n):
        a.append(i)
    b.append(2.5)
    c = a[:]
    c.append(-1)
    return a is b, a, c, b[-1], len(c)


def raw_given_to_c(n):
    xs = []
    ys = []
    for i in range(n):
        xs.append(n - i)
        ys.append((n - i) / 4)
    xs.sort()
    return (xs, sorted(ys), max(ys), min(xs), sum(ys), repr(ys[:2]),
            list(reversed(xs))[:2], tuple(ys)[-1:])


def raw_identity(n):
    xs = []
    for i in range(n):
        xs.append(i + 1000)
        xs.append(i + 0.5)
    return (xs[0] is xs[0], xs[1] is xs[1], id(xs) == id(xs),
            [type(x).__name__ for x in xs[:2]], xs)


def raw_unpacked(n):
    t = 0
    for i in range(n):
        xs = [i, i + 1]
        xs.append(i + 2)
        a, b, c = xs
        ys = [0.5, i * 1.0]
        ys.append(1.5)
        d, e, f = ys
        t += a + b + c + d + e + f
    return t


def raw_sizes(n):
    xs = []
    ys = []
    for i in range(n):
        xs.append(i)
        ys.append(i * 2.0)
    # the room an item takes, the same in a compact list as in a real one
    return (sys.getsizeof(xs) - sys.getsizeof(xs[:0]),
            sys.getsizeof(ys) - sys.getsizeof(ys[:0]))


def raw_frame_sees(n):
    xs = []
    for i in range(n):
        xs.append(i)
        if i == n // 2:
            seen = sys._getframe().f_locals['xs']
            seen.append(-1)
    return xs, seen == xs


def raw_in_instance(n):
    node = None
    for i in range(n):
        xs = []
        xs.append(i)
        xs.append(i * 0.5)
        node = Node(xs, node)
    out = []
    while node is not None:
        out.append(node.x[0] + node.x[1])
        node = node.y
    return out


def empty_stored(n):
    node = Node([], [])
    for i in range(n):
        node.x.append(i * 1.5)
        node.y.append(i)
    return node.x, node.y


# [x] * n keeps x once, with the length, until a store of another value.

def repeated(n):
    a = [0] * n
    b = [None] * n
    c = [0.5] * n
    d = [False] * n
    s = 0
    for x in a:
        s += x
    t = 0.0
    for x in c:
        t += x
    return (s, t, len(b), b[-1] if b else 1, d[:2], a == [0] * n,
            None in b, 0 in a, 1 in a, a[1:3], c)


def repeated_stored(n):
    a = [0] * n
    b = [None] * n
    c = [0.0] * n
    e = [7] * n
    for i in range(n):
        a[i] = i * 2
        b[i] = Node(i, i)
        c[i] += i * 0.5
    e.append(8)
    e[0] = 'x'
    return a, [node.x for node in b], c, e


def repeated_objects(n):
    box = []
    xs = [box] * n
    nan = float('nan')
    ys = [nan] * n
    node = Node(1, 2)
    zs = [node] * n
    big = [2 ** 70] * n
    if n:
        xs[0].append(1)
    return (xs, xs[0] is xs[-1] if n else None, nan in ys,
            ys[0] is ys[-1] if n else None, [z.x for z in zs],
            zs[0] is zs[-1] if n else None, big[0] is big[-1] if n else None,
            len(zs))


def repeated_edges(n):
    a = [1] * -n
    b = [1] * 0
    c = n * [2.5]
    b.append(3)
    try:
        [0] * (2 ** 62)
    except MemoryError:
        err = 'MemoryError'
    try:
        [0] * 'x'
    except TypeError as e:
        err += str(e)
    return a, b, c, err, len(a)


def repeated_given(n):
    xs = [3] * n
    ys = [None] * n
    return sorted(xs), repr(ys[:2]), tuple(xs), sum(xs), xs.count(3)


def repeated_computed_float(n, m):
    # the float is computed into a register, not boxed
    return n * [float(m)], [m * 0.5] * n


def repeated_sizes(n):
    xs = [0] * n
    return sys.getsizeof(xs) > 0, sys.getsizeof(list(xs)) > 0, len(xs)

class Holder:
    def __init__(self, items):
        self.items = items


def made_real_read_again(n):
    # zip() makes the list in h's slot real; later reads find the real list
    h = Holder([Node(i, i) for i in range(n)])
    pairs = list(zip(h.items, h.items))
    s = 0
    for k in range(3):
        items = h.items
        items.append(Node(k, -k))
        s += len(items) + items[-1].y
    nested = [[Node(i, 0)] for i in range(n)]
    sorted(nested[0] + nested[-1], key=id)
    for inner in nested:
        s += len(inner)
    return s, len(pairs), h.items[-1], [len(x) for x in nested]


def as_tuple(n):
    # tuple() of a generator expression builds a list, then its tuple
    out = [Node(i, i) for i in range(n)]
    t = tuple(node for node in out)
    u = tuple(node.x * 1.5 for node in out)
    v = tuple(node.x for node in out)
    w = tuple(Node(node.x, 0) for node in out)
    return t == tuple(out), t is not out, u, v, w, [x.x for x in w]


def as_tuple_tracked(n):
    # tuple() of a compact list is tracked by the collector as CPython's
    # PyList_AsTuple leaves it: from 3.14 only when an item's type is tracked;
    # the collector is off meanwhile, since a collection untracks it anyway
    on = gc.isenabled()
    gc.disable()
    try:
        out = []
        for i in range(n):
            out.append((gc.is_tracked(tuple([i, 2])),
                        gc.is_tracked(tuple([i * 1.5])),
                        gc.is_tracked(tuple([Node(i, i)])),
                        gc.is_tracked(tuple([[i]]))))
        return out
    finally:
        if on:
            gc.enable()


def into_consumers(n):
    # a compact list given to generators run inside sum(), set(), sorted()
    out = [Node(i, -i) for i in range(n)]
    a = sum(node.x for node in out)
    b = set(node.y for node in out)
    c = sorted((node for node in out), key=lambda node: node.y)
    d = any(node.x > n for node in out)
    out.append(Node(n, n))
    return a, sorted(b), [x.x for x in c], d, len(out), out[-1]


# made real in one C call, more than a quarter of the blocks: freed at
# once, while the frame still has the deepest to look at
def deep_to_c(n):
    out = []
    for k in range(2):
        head = last = []
        for i in range(n):
            last.append([k])
            last = last[-1]
        out.append(len(marshal.dumps(head)))
    return out


class Collects:
    def __init__(self):
        self.ready = True


class Collector(Collects):
    # self goes compact for Collects.__init__, which isn't inlined: the
    # bound method's list is made real after the list went into a slot
    def __init__(self):
        self.events = []
        self.append = self.events.append
        Collects.__init__(self)


def bound_method_stored(n):
    out = []
    for i in range(n):
        c = Collector()
        c.append(i)
        out.append((c.events, c.ready))
    return out



# builtins given compact lists, which stay compact: raw items reduced and
# sorted by LeJIT, others by CPython's builtins over their items
class Ordered:
    def __init__(self, k):
        self.k = k

    def __lt__(self, other):
        return self.k < other.k

    def __gt__(self, other):
        return self.k > other.k

    def __repr__(self):
        return 'Ordered(%r)' % self.k


def reduced(n):
    xs, fs, os = [], [], []
    for i in range(n):
        xs.append((i * 7) % (n + 1) - 3)
        fs.append(i * 0.25 - 1.5)
        os.append(Ordered(n - i))
    out = [sum(xs), sum(fs), any(xs), all(xs), any(fs), all(fs)]
    for f in (min, max):
        for l in (xs, fs, os):
            try:
                out.append(f(l))
            except ValueError as e:
                out.append(str(e))
    try:
        out.append(sum(os))
    except TypeError as e:
        out.append(str(e))
    out.append((any(os), all(os), sum(xs, 10), sum(fs, 0.5)))
    xs.append(0)
    return out, xs[-1], len(os)


def reduced_edges(n):
    zs, big = [], []
    for i in range(n):
        zs.append(-0.0)
        big.append(2 ** 62)
    return (sum(zs), min(zs), max(zs), sum(big), sum([True] * n),
            sum([2.5] * n), any([None] * n), all([0.0] * n), all([1] * n),
            sum(zs[:0]), any(big[:0]), all(big[:0]), sum([0.1] * n),
            sum([1e308] * n), max([n] * n), min(big[1:]) if n > 1 else 0)


def sorted_lists(n):
    xs, fs, ss, os = [], [], [], []
    for i in range(n):
        xs.append((i * 7919) % (n + 3) - 2)
        fs.append(((i * 31) % 7) * -0.5)
        ss.append(str((i * 13) % 11))
        os.append(Ordered((i * 5) % 4))
    a, b, c, d = sorted(xs), sorted(fs), sorted(ss), sorted(os)
    e = sorted([n] * n)
    xs.sort()
    fs.sort()
    a.append(-1)
    return a, b, c, [o.k for o in d], e, xs, fs, sorted(fs) is fs


def sorted_objects(n):
    # sorted in the block where no comparison can run Python, else as the
    # real list: tuples alike at each index, of different lengths, ints
    # against bools, -0.0 against 0.0, strs, None, and tuples or items
    # that differ in kind, call __lt__, hold a NaN, or can't be compared
    out = []
    ts, ss, ws, ms, os, ns, bad = [], [], [], [], [], [], []
    for i in range(n):
        k = (i * 7) % 5
        ts.append((k, i % 2 == 0, -0.0 if i % 3 else 0.0, str(k), None,
                   2 ** 40 - i, 2 ** 70 * (i % 2), i))
        ss.append(str((i * 13) % 11))
        ws.append((k,) if i % 2 else (k, i))
        ms.append((k, 'x') if i % 4 else (k, 1.5))
        os.append((k % 2, Ordered(-i)))
        ns.append((k % 2, float('nan') if i == 1 else 0.5 * i))
        bad.append((k, 'x' if i % 2 else 1))
    a = sorted(ts)
    ts.sort()
    out.append((a == ts, [t[-1] for t in a], [t[2] for t in ts][:3]))
    big = [(2 ** 70 - i % 3, i) for i in range(n)]
    big.sort()
    out.append([t[1] for t in big])
    b = sorted(ss)
    ss.sort()
    out.append((b, ss == b))
    ws.sort()
    out.append(ws)
    try:
        ms.sort()
        out.append(ms)
    except TypeError as e:
        out.append(str(e))
    os.sort()
    out.append([(t[0], t[1].k) for t in os])
    out.append(sorted(ns))
    try:
        out.append(sorted(bad))
    except TypeError as e:
        out.append(str(e))
    try:
        bad.sort()
    except TypeError as e:
        out.append((str(e), len(bad)))
    a.append(None)
    return out, len(a), a[0] is ts[0] if n else None


def removed(n):
    # remove() of raw ints in the block: found, not found, a bool, a big
    # int, a float and an instance, which take CPython's own
    out = []
    xs, os = [], []
    for i in range(n):
        xs.append(i % 4)
        os.append(Ordered(i))
    for x in (2, True, 0, 5, 2 ** 70, 1.0, 3):
        try:
            xs.remove(x)
            out.append(len(xs))
        except ValueError as e:
            out.append(str(e))
    if n:
        os.remove(os[-1])
    try:
        os.remove(Ordered(-1))
    except (ValueError, AttributeError) as e:
        out.append(str(e))
    xs.append(-1)
    return out, xs, len(os)


def star_args(*args, **kw):
    return args, sorted(kw.items())


def star_called(n):
    # f(*xs) of a compact list: a tuple made from its block, the list left
    # as it was
    xs, os = [], []
    for i in range(n):
        xs.append(i * 3)
        os.append(Ordered(i))
    out = [star_args(*xs), star_args(*xs, k=1), max(*xs) if n > 1 else None,
           [o.k for o in star_args(*os)[0]], star_args(*xs[:0])]
    a = star_args(*os)[0]
    xs.append(-1)
    return out, xs[-1], a[0] is os[0] if n else None, len(os)


def extended(n):
    # xs.extend(ys) of two compact lists in the block, widened where their
    # items differ, itself included; a real list into one and one into a
    # real list are CPython's own
    xs, fs, os = [], [], []
    for i in range(n):
        xs.append(i)
        fs.append(i * 0.5)
        os.append(Ordered(i))
    a = xs[:]
    a.extend(xs)
    b = xs[:]
    b.extend(fs)
    c = os[:]
    c.extend(xs)
    d = xs[:0]
    d.extend(os)
    e = xs[:]
    e.extend(e)
    f = [None, 'x']
    f.extend(xs)
    g = xs[:]
    g.extend(list('ab'))
    xs.extend([])
    return a, b, [getattr(o, 'k', o) for o in c], [o.k for o in d], e, f, g, xs


class Index:
    def __init__(self, i):
        self.i = i

    def __index__(self):
        return self.i


class Wrapped:
    def __init__(self, items):
        self.items = items

    def __getitem__(self, index):
        return self.items[index]


def sliced_by_object(n):
    # xs[s] of a real slice object s, read from it: compact lists, and
    # real ones, of bounds that are None, negative, past the ends, bools,
    # or objects with __index__, of a step or none
    out = []
    os = []
    for i in range(n):
        os.append(Ordered(i))
    real = list(range(n))
    w, r = Wrapped(os), Wrapped(real)
    for s in (slice(1, 3), slice(None, -1), slice(-2, None), slice(5, 100),
              slice(True, None), slice(Index(1), Index(3)), slice(None),
              slice(None, None, 2), slice(3, 1), slice(1, 2, None)):
        a, b = w[s], r[s]
        out.append(([o.k for o in a], b))
        a.append(None)
    try:
        w[slice('a', 2)]
    except TypeError as e:
        out.append(str(e))
    return out, len(os)


def built_from(n):
    xs, os = [], []
    for i in range(n):
        xs.append(i % 4)
        os.append(Ordered(i))
    a, b, c, d = list(xs), tuple(xs), set(xs), frozenset(xs)
    e, f = list(os), tuple(os)
    a.append(-1)
    e.append(None)
    return (a, b, sorted(c), sorted(d), len(e), [o.k for o in f], a is xs,
            e[0] is os[0], f[-1] is os[-1] if n else None, len(xs))


def joined(n):
    ss, xs = [], []
    for i in range(n):
        ss.append(str(i))
        xs.append(i)
    one = ss[:1]
    out = [','.join(ss), ''.join(one), ''.join(one) is one[0] if n else None]
    try:
        out.append(','.join(xs))
    except TypeError as e:
        out.append(str(e))
    ss.append('end')
    return out, ss[-1]


def concatenated(n):
    xs, fs, os = [], [], []
    for i in range(n):
        xs.append(i)
        fs.append(i * 1.5)
        os.append(Ordered(i))
    a = xs + xs
    b = fs * 3
    c = os + os
    d = xs * 0
    e = os * -2
    f = [] + xs
    g = xs + os
    h = ([None] * 2) * n
    a.append(0)
    return a, b, [o.k for o in c], c[0] is c[n] if n else None, d, e, f, \
        len(g), h, len(xs), len(os)


def mutated_while_reduced(n):
    # CPython's builtin over the items sees the list change under it
    class Growing:
        def __init__(self, k, into):
            self.k = k
            self.into = into

        def __bool__(self):
            if len(self.into) < 2 * n:
                self.into.append(Growing(-self.k, self.into))
            return False

    xs = []
    for i in range(n):
        xs.append(Growing(i, xs))
    return any(xs), len(xs), [g.k for g in xs]

CASES = [
    ('appended_walked', "[(0,), (1,), (3,), (4,), (5,), (50,)]", {}),
    ('made_real_read_again', "[(1,), (20,)]", {}),
    ('as_tuple', "[(0,), (1,), (20,)]", {}),
    ('as_tuple_tracked', "[(1,), (20,)]", {}),
    ('into_consumers', "[(0,), (1,), (20,)]", {}),
    ('comprehension', "[(0,), (3,), (20,)]", {}),
    ('indexed', "[(1,), (5,), (30,)]", {}),
    ('contains', "[(1,), (20,)]", {}),
    ('contains_calls_eq', "[(0,), (5,)]", {}),
    ('unpacked', "[(1,), (20,)]", {}),
    ('aliased', "[(0,), (20,)]", {}),
    ('given_to_c', "[(1,), (20,)]", {}),
    ('grown_during_loop', "[(1,), (6,), (30,)]", {}),
    ('nested', "[(1,), (20,)]", {}),
    ('read_twice_returned', "[(1,), (20,)]", {}),
    ('displays', "[(1,), (20,)]", {}),
    ('in_instance', "[(1,), (20,)]", {}),
    ('passed_to_callee', "[(0,), (20,)]", {}),
    ('returned', "[(0,), (3,), (20,)]", {}),
    ('identity', "[(0,), (5,)]", {}),
    ('frame_sees', "[(2,), (20,)]", {}),
    ('referrers', "[(3,), (20,)]", {}),
    ('sizes', "[(3,), (20,)]", {}),
    ('freed_items', "[(3,), (20,)]", {}),
    ('int_items', "[(1,), (5,), (40,)]", {}),
    ('float_items', "[(2,), (40,)]", {}),
    ('big_ints', "[(0,), (3,), (20,)]", {}),
    ('bools_not_ints', "[(2,), (20,)]", {}),
    ('nans', "[(1,), (20,)]", {}),
    ('negative_zero', "[(0,), (3,), (20,)]", {}),
    ('widened', "[(1,), (20,)]", {}),
    ('widened_in_loop', "[(1,), (20,)]", {}),
    ('raw_aliased', "[(0,), (20,)]", {}),
    ('raw_given_to_c', "[(1,), (20,)]", {}),
    ('raw_identity', "[(1,), (20,)]", {}),
    ('raw_unpacked', "[(1,), (20,)]", {}),
    ('raw_sizes', "[(1,), (5,), (40,)]", {}),
    ('raw_frame_sees', "[(2,), (20,)]", {}),
    ('raw_in_instance', "[(1,), (20,)]", {}),
    ('empty_stored', "[(1,), (20,)]", {}),
    ('repeated', "[(0,), (1,), (20,)]", {}),
    ('repeated_stored', "[(0,), (1,), (20,)]", {}),
    ('repeated_objects', "[(0,), (1,), (20,)]", {}),
    ('repeated_edges', "[(0,), (3,)]", {}),
    ('repeated_given', "[(0,), (20,)]", {}),
    ('repeated_computed_float', "[(0, 1), (3, 5)]", {}),
    ('repeated_sizes', "[(0,), (20,)]", {}),
    ('deep_to_c', "[(3,), (1100,)]", {}),
    ('bound_method_stored', "[(1,), (20,)]", {}),
    ('reduced', "[(0,), (1,), (20,)]", {}),
    ('reduced_edges', "[(0,), (1,), (5,)]", {}),
    ('sorted_lists', "[(0,), (1,), (40,)]", {}),
    ('sorted_objects', "[(0,), (1,), (2,), (7,), (20,)]", {}),
    ('removed', "[(0,), (1,), (3,), (20,)]", {}),
    ('star_called', "[(0,), (1,), (2,), (20,)]", {}),
    ('extended', "[(0,), (1,), (3,), (20,)]", {}),
    ('sliced_by_object', "[(0,), (1,), (3,), (20,)]", {}),
    ('built_from', "[(0,), (1,), (20,)]", {}),
    ('joined', "[(0,), (1,), (20,)]", {}),
    ('concatenated', "[(0,), (1,), (20,)]", {}),
    ('mutated_while_reduced', "[(0,), (1,), (5,)]", {}),
]
