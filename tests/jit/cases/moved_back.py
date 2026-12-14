# Values C code has just made, held by compiled code alone, taken back:
# a tuple unpacked gives its items' references to the unpacking, and a
# float int division made is kept as its double. Identity, id(), weak
# references to the items, finalisers' order and reference counts must be
# what CPython gives, and a tuple something else still holds is left alone.
# Counts are compared with an object one local holds, each in a statement
# of its own: CPython before 3.14 counts a C function's argument and what
# its value stack holds, which compiled code lends.
import operator, sys, weakref

ORDER = []


class Handle:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        ORDER.append(self.name)

    def __repr__(self):
        return 'Handle(%r)' % self.name


def popped_pairs(n):
    """dict.popitem's tuple, made for the result alone, unpacked"""
    del ORDER[:]
    d = {}
    for i in range(n):
        d['k%d' % i] = Handle('v%d' % i)
    got = []
    one = Handle('one')
    while d:
        k, v = d.popitem()
        rv = sys.getrefcount(v) - sys.getrefcount(one)
        rk = sys.getrefcount(k) - sys.getrefcount(one)
        got.append((k, v.name, rv, rk))
        r = weakref.ref(v)
        got.append(r() is v)
        k = v = None
        got.append(r() is None)
    got.append(ORDER[:])
    return got


def held_elsewhere(n):
    """a tuple a list still holds, fetched with a new reference by C
    code, unpacked: the list's tuple stays whole"""
    pairs = [(Handle('a%d' % i), Handle('b%d' % i)) for i in range(n)]
    first = operator.itemgetter(0)
    got = []
    one = Handle('one')
    for i in range(n):
        a, b = first(pairs[i:])
        p = pairs[i]
        rp = sys.getrefcount(p) - sys.getrefcount(one)
        got.append((a.name, b.name, a is p[0], b is p[1], rp))
        p = None
    del ORDER[:]
    pairs = a = b = None
    # the list's items are freed together, in no promised order
    got.append(sorted(ORDER[:-2]) + ORDER[-2:])
    return got


def finaliser_order(n):
    """the items die when the names unpacked into let go of them, in
    CPython's order"""
    del ORDER[:]
    d = {}
    for i in range(n):
        d[Handle('k%d' % i)] = Handle('v%d' % i)
    while d:
        k, v = d.popitem()
        ORDER.append('got ' + k.name)
        v = None
        ORDER.append('v dropped')
        k = None
        ORDER.append('k dropped')
    return ORDER[:]


def unpacked_once(n):
    """a tuple dropped by unpacking, the only use of its items"""
    del ORDER[:]
    d = {i: Handle('h%d' % i) for i in range(n)}
    total = 0
    while d:
        k, _ = d.popitem()
        total += k
    return total, ORDER[:]


def tuple_kept(n):
    """a tuple a local also holds is not taken apart: its id() and its
    items stay"""
    got = []
    one = Handle('one')
    d = {i: Handle('t%d' % i) for i in range(n)}
    while d:
        t = d.popitem()
        before = id(t)
        k, v = t
        rv = sys.getrefcount(v) - sys.getrefcount(one)
        rt = sys.getrefcount(t) - sys.getrefcount(one)
        got.append((id(t) == before, t[0] is k, t[1] is v, rv, rt))
    return got


def divided(n):
    """a float int division made: its value, identity and count"""
    got = []
    one = Handle('one')
    for i in range(1, n):
        x = (i * 7) // 3 / i
        rx = sys.getrefcount(x) - sys.getrefcount(one)
        got.append((x, rx, type(x).__name__, x * 2.0, repr(x)))
        y = x
        got.append((x is y, id(x) == id(y)))
    return got


def divided_kept(n):
    """floats int division made, kept in a list and compared by identity"""
    out = []
    for i in range(1, n):
        out.append(i / (i + 1))
    return out, [out[i] is out[i] for i in range(len(out))], sum(out)


def divided_errors(n):
    """int division's exceptions, with the division taken back around"""
    got = []
    for i in range(-2, n):
        try:
            got.append(10 / i)
        except ZeroDivisionError as e:
            got.append(str(e))
    try:
        got.append(10 ** 400 / 3)
    except OverflowError as e:
        got.append(str(e))
    return got


CASES = [
    ('popped_pairs', "[(5,)]", {}),
    ('held_elsewhere', "[(4,)]", {}),
    ('finaliser_order', "[(3,)]", {}),
    ('unpacked_once', "[(6,)]", {}),
    ('tuple_kept', "[(4,)]", {}),
    ('divided', "[(8,)]", {}),
    ('divided_kept', "[(8,)]", {}),
    ('divided_errors', "[(3,)]", {}),
]
