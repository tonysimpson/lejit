# map(), filter(), zip(), enumerate(), min(), max(), any() and all()
# compiled from LeJIT's Python standins
# (lejit/_standins.py), by position and by keyword: results, errors and
# their messages and contexts, tracebacks,
# the frame a callee sees as its caller, the order of the calls into
# Python CPython makes, and the object such a map or filter is to code that
# isn't compiled (its type, repr, __reduce__, pickling, interpreted steps).
import pickle
import sys

LOG = []


def tb_names(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append(tb.tb_frame.f_code.co_name)
        tb = tb.tb_next
    return out


def run(f):
    try:
        return f()
    except Exception as e:
        return ('raised', type(e).__name__, str(e), tb_names(e)[1:])


class It:
    def __init__(self, items, fail_at=None):
        self.items = list(items)
        self.i = 0
        self.fail_at = fail_at

    def __iter__(self):
        LOG.append(('iter', self.i))
        return self

    def __next__(self):
        LOG.append(('next', self.i))
        if self.i == self.fail_at:
            raise KeyError('boom')
        if self.i >= len(self.items):
            raise StopIteration
        self.i += 1
        return self.items[self.i - 1]


class Truth:
    def __init__(self, v):
        self.v = v

    def __bool__(self):
        LOG.append(('bool', self.v))
        return bool(self.v)


def double(x):
    LOG.append(('double', x, sys._getframe(1).f_code.co_name))
    return x * 2


def add(x, y):
    LOG.append(('add', x, y))
    return x + y


def odd(x):
    LOG.append(('odd', x))
    return x % 2


def fails(x):
    if x == 2:
        raise ValueError(x)
    return x


def results(n):
    out = []
    for i in range(n):
        out.append([list(map(double, It([i, 1, 2]))),
                    list(map(add, [i, 2, 3], It([4, 5]))),
                    list(map(add, It([i]), It([1, 2]))),
                    list(filter(odd, It([i, 1, 2, 3]))),
                    [t.v for t in filter(None, [Truth(0), Truth(i), Truth(2)])],
                    list(filter(bool, [0, i, '', 'a'])),
                    sum(map(double, filter(odd, range(i + 4)))),
                    [x for x in map(double, filter(None, [0, i, 3]))]])
    out.append(LOG[:])
    LOG.clear()
    return out


def errors(n):
    out = []
    for i in range(n):
        out.append([run(lambda: map(double)),
                    run(lambda: map()),
                    run(lambda: filter(odd)),
                    run(lambda: filter(odd, [1], [2])),
                    run(lambda: map(double, 5)),
                    run(lambda: filter(odd, 5)),
                    run(lambda: list(map(double, It([1, 2], fail_at=1)))),
                    run(lambda: list(filter(odd, It([1, 2], fail_at=1)))),
                    run(lambda: list(map(fails, [i, 1, 2]))),
                    run(lambda: list(filter(fails, [i, 1, 2]))),
                    run(lambda: map(func=double)),
                    run(lambda: filter(odd, iterable=[1]))])
    out.append(LOG[:])
    LOG.clear()
    return out


G = []


def escapes(n):
    out = []
    for i in range(n):
        m = map(double, It([i, 1, 2, 3]))
        out.append(next(m))
        out.append([type(m).__name__, m.__class__.__name__,
                    isinstance(m, map), repr(m).split(' at ')[0]])
        out.append(type(m.__reduce__()[1][1]).__name__)
        out.append(list(pickle.loads(pickle.dumps(m))))
        f = filter(odd, It([i, 1, 2, 3, 5]))
        out.append(next(f))
        G.append(f)
        out.append([type(f).__name__, repr(f).split(' at ')[0],
                    type(f.__reduce__()[1][1]).__name__])
    # stepped where nothing is compiled
    out.append([list(g) for g in G])
    del G[:]
    out.append(LOG[:])
    LOG.clear()
    return out


class Num:
    def __init__(self, v):
        self.v = v

    def __lt__(self, o):
        LOG.append(('lt', self.v, o.v))
        return self.v < o.v

    def __gt__(self, o):
        LOG.append(('gt', self.v, o.v))
        return self.v > o.v

    def __repr__(self):
        return 'Num(%r)' % self.v


class Index:
    def __init__(self, v):
        self.v = v

    def __index__(self):
        LOG.append(('index', self.v))
        return self.v


class Sub(int):
    pass


def key(x):
    LOG.append(('key', x))
    return -x


def more_results(n):
    out = []
    for i in range(n):
        out.append([list(zip(It([i, 1, 2]), It('ab'))),
                    list(zip(It('ab'), [i, 1, 2])),
                    list(zip([i], 'a', (5, 6))),
                    list(zip()),
                    list(enumerate(It('abc'))),
                    list(enumerate(It('ab'), i)),
                    list(enumerate('ab', Index(i))),
                    [type(k).__name__ for k, _ in enumerate('ab', Sub(i))],
                    list(enumerate('ab', 2 ** 70 + i)),
                    max(It([3, i, 2])), min(It([3, i, 2])),
                    max(i, 2), min(i, 2), max(3, i, 2), min(3, i, 2),
                    max([Num(1), Num(i), Num(3), Num(3)]).v,
                    min([Num(3), Num(i), Num(1), Num(1)]).v,
                    max(Num(i), Num(1)).v, min(Num(i), Num(1)).v,
                    max([1, i, 3], key=key), min([1, i, 3], key=key),
                    max([], default=i), min(It([]), default=None),
                    max([i], key=None), max(i, 3, key=key),
                    any(It([0, '', i, 3])), all(It([1, 'a', i, 0])),
                    any([Truth(0), Truth(i)]), all([Truth(1), Truth(i)]),
                    any([]), all([]),
                    sum(x * y for x, y in zip(range(i + 3), range(5))),
                    sum(k for k, v in enumerate('abcd') if v > 'a'),
                    any(x > i for x in range(5)), all(x < i for x in range(5)),
                    max(x for x in range(i + 1)), min(x * 2 for x in range(1, i + 2))])
    out.append(LOG[:])
    LOG.clear()
    return out


def more_errors(n):
    out = []
    for i in range(n):
        out.append([run(lambda: list(zip([1], 5))),
                    run(lambda: list(zip(It([1, 2], fail_at=1), 'abc'))),
                    run(lambda: enumerate()),
                    run(lambda: enumerate('a', 1.5)),
                    run(lambda: enumerate('a', 1, 2)),
                    run(lambda: enumerate(5, Index(i))),
                    run(lambda: list(enumerate(It([1], fail_at=0)))),
                    run(lambda: max()), run(lambda: min()),
                    run(lambda: max([])), run(lambda: min(It([]))),
                    run(lambda: max(5)), run(lambda: max(1, 'a')),
                    run(lambda: max(1, 2, default=0)),
                    run(lambda: max([1], foo=1)), run(lambda: min([1], key=1)),
                    run(lambda: max(It([1, 2], fail_at=1))),
                    run(lambda: any()), run(lambda: all(5)),
                    run(lambda: any(iterable=[1])), run(lambda: all([1], [2])),
                    run(lambda: any(It([0, 0], fail_at=1))),
                    run(lambda: list(zip('a', strict=True)))])
    out.append(LOG[:])
    LOG.clear()
    return out


def more_escapes(n):
    out = []
    for i in range(n):
        z = zip(It([i, 1, 2]), It('abc'))
        out.append(next(z))
        out.append([type(z).__name__, repr(z).split(' at ')[0],
                    [type(x).__name__ for x in z.__reduce__()[1]]])
        out.append(list(pickle.loads(pickle.dumps(z))))
        e = enumerate(It('abcd'), i)
        out.append(next(e))
        G.append(e)
        out.append([type(e).__name__, e.__reduce__()[1][1],
                    type(e.__reduce__()[1][0]).__name__])
    out.append([list(g) for g in G])
    del G[:]
    out.append(LOG[:])
    LOG.clear()
    return out


def run_context(f):
    # the exception and whether CPython's code left it a context
    try:
        return f()
    except Exception as e:
        return ('raised', type(e).__name__, str(e), e.__context__ is None)


def keywords(n):
    out = []
    for i in range(n):
        out.append([list(zip(It([i, 1]), [2, 3], strict=True)),
                    list(zip([i], It('a'), strict=Truth(i))),
                    run_context(lambda: list(zip([i, 1], It('a'), strict=True))),
                    run_context(lambda: list(zip([i], [1], It('ab'), strict=True))),
                    run_context(lambda: list(zip(It([]), [1], strict=True))),
                    run_context(lambda: list(zip([1], [2], [], strict=True))),
                    run_context(lambda: zip([1], strict=True, x=1)),
                    run_context(lambda: zip([1], stric=True)),
                    list(map(add, It([i, 1]), [2, 3], strict=False)),
                    run_context(lambda: list(map(add, [i, 1], It([2]), strict=True))),
                    run_context(lambda: list(map(add, [i], It([2, 3]), strict=True))),
                    run_context(lambda: map(add, strict=True)),
                    list(enumerate(iterable=It('ab'), start=i)),
                    list(enumerate(It('ab'), start=Index(i))),
                    list(enumerate(start=i, iterable='ab')),
                    run_context(lambda: enumerate(start=1)),
                    run_context(lambda: enumerate('a', start=1, x=2)),
                    run_context(lambda: enumerate('a', 1, start=2)),
                    max(It([1, i, 3]), key=key, default=i),
                    min(It([]), key=key, default=i),
                    run_context(lambda: max([Num(1), Num(i)], key=None).v),
                    run_context(lambda: max(It([]), key=key)),
                    run_context(lambda: min(1, 2, key=key, default=0)),
                    run_context(lambda: any([1], x=1)),
                    run_context(lambda: filter(None, [1], x=1))])
    out.append(LOG[:])
    LOG.clear()
    return out


def keyword_escapes(n):
    out = []
    for i in range(n):
        z = zip(It([i, 1, 2]), It('ab'), strict=True)
        out.append(next(z))
        out.append(z.__reduce__()[2:])
        G.append(z)
    out.append([run_context(lambda: list(g)) for g in G])
    del G[:]
    out.append(LOG[:])
    LOG.clear()
    return out


def kinds(i):
    return (range(i, i + 3), [0, i], (0, 0, i), iter([0, 0, i]), range(0))


def held_twice(n):
    """any() and all() of a map or filter over iterables of several
    kinds: past its loop head's cap, the standin's dead argument tuple is
    made real, which makes the map real as the builtin's object while the
    loop still holds it through a value of its own"""
    out = []
    for i in range(n):
        for s in kinds(i):
            out.append(any(map(abs, s)))
        for s in kinds(i):
            out.append(all(map(abs, s)))
        for s in kinds(i):
            out.append(any(filter(None, s)))
    return out


CASES = [
    ('results', [(30,)], {}),
    ('errors', [(30,)], {}),
    ('escapes', [(30,)], {}),
    ('more_results', [(30,)], {}),
    ('more_errors', [(30,)], {}),
    ('more_escapes', [(30,)], {}),
    ('keywords', [(30,)], {}),
    ('keyword_escapes', [(30,)], {}),
    ('held_twice', [(30,)], {}),
]
