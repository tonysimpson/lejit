# map() and filter() compiled from LeJIT's Python standins
# (lejit/_standins.py): results, errors and their messages, tracebacks,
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


CASES = [
    ('results', [(30,)], {}),
    ('errors', [(30,)], {}),
    ('escapes', [(30,)], {}),
]
