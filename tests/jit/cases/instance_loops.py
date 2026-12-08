# Instances iterated inside one instruction, as C code iterates them: the
# consumers of instance_consumers given an iterator class (__iter__
# returning self, a Python __next__), a class whose __iter__ returns a
# built-in iterator, or one iterated by __getitem__; `in` on a class with
# no __contains__; filter(); zip() of one instance twice; next() with a
# default. Results, errors, tracebacks, the frame a __next__ sees as its
# caller and the order of the calls CPython makes must be CPython's.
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


class Count:
    def __init__(self, a, n=3, fail=None):
        self.a = a
        self.n = n
        self.i = 0
        self.fail = fail

    def __iter__(self):
        LOG.append(('iter', self.a))
        return self

    def __next__(self):
        if self.i >= self.n:
            LOG.append(('stop', self.a))
            raise StopIteration
        if self.i == self.fail:
            raise KeyError(sys._getframe(1).f_code.co_name)
        self.i += 1
        LOG.append(('next', self.a, self.i))
        return self.a + self.i


class SizedCount(Count):
    def __len__(self):
        LOG.append(('len', self.a))
        return self.n


class LenError(Count):
    def __len__(self):
        LOG.append(('len', self.a))
        raise ValueError('len')


class Words(Count):
    def __next__(self):
        return str(Count.__next__(self))


class Builtin:
    def __init__(self, a):
        self.a = a

    def __iter__(self):
        LOG.append(('iter', self.a))
        return iter([self.a, self.a + 1])


class Other:
    def __init__(self, a):
        self.a = a

    def __iter__(self):
        return Count(self.a, 2)


class NotIterator:
    def __iter__(self):
        return 1


class Raises:
    def __init__(self, e):
        self.e = e

    def __iter__(self):
        raise self.e('own')


class Seq:
    def __init__(self, a, n=3, stop=IndexError):
        self.a = a
        self.n = n
        self.stop = stop

    def __getitem__(self, i):
        LOG.append(('item', self.a, i))
        if i >= self.n:
            raise self.stop(i)
        return self.a + i


class Gen:
    def __init__(self, a):
        self.a = a

    def __iter__(self):
        yield self.a
        yield self.a + 1


class Eq:
    def __init__(self, v):
        self.v = v

    def __eq__(self, other):
        LOG.append(('eq', self.v, getattr(other, 'v', other)))
        return self.v == getattr(other, 'v', other)

    __hash__ = None


def consumers(n):
    out = []
    for i in range(n):
        out.append([list(Count(i)), tuple(Count(i)), set(Count(i)),
                    sorted(frozenset(Count(i))), sum(Count(i)),
                    sum(Count(i), 10), min(Count(i)), max(Count(i)),
                    sorted(Count(i)), any(Count(i)), all(Count(i)),
                    ','.join(Words(i)), list(enumerate(Count(i))),
                    list(zip(Count(i), Count(i + 1, 2))),
                    list(map(str, Count(i))), [p for p in enumerate(Count(i))],
                    [p for p in zip(Count(i), Count(i, 2))],
                    list(SizedCount(i)), tuple(SizedCount(i)),
                    sorted(SizedCount(i)), min(Count(i), key=lambda v: -v),
                    list(Builtin(i)), sum(Builtin(i)), list(Other(i)),
                    list(Seq(i)), sum(Seq(i)), list(Seq(i, 2, StopIteration)),
                    [p for p in zip(Seq(i), Builtin(i))]])
    out.append(LOG[:])
    LOG.clear()
    return out


def contains(n):
    out = []
    for i in range(n):
        out.append([2 in Count(1), 9 in Count(1), 9 not in Count(1),
                    2 in Builtin(1), 3 in Builtin(1), i in Seq(i),
                    -1 in Seq(i), 0 in Seq(i, 3, StopIteration), 2 in Gen(1),
                    5 in Gen(1), Eq(2) in Gen(1), Eq(9) in Seq(0),
                    Eq(2) in Count(0)])
    out.append(LOG[:])
    LOG.clear()
    return out


def filters(n):
    out = []
    for i in range(n):
        out.append([list(filter(None, Count(-2, 4))),
                    list(filter(bool, Seq(-1))),
                    list(filter(lambda v: v % 2, Count(i, 4))),
                    [v for v in filter(None, Count(-2, 4))],
                    [v for v in filter(lambda v: v > 1, Gen(i))],
                    [v for v in filter(None, Seq(-1, 3))]])
    out.append(LOG[:])
    LOG.clear()
    return out


def same_twice(n):
    out = []
    for i in range(n):
        g = Gen(i)
        c = Count(i, 5)
        s = Seq(i, 4)
        out.append([[p for p in zip(g, g)], [p for p in zip(c, c)],
                    [p for p in zip(s, s)], list(zip(c, c))])
    out.append(LOG[:])
    LOG.clear()
    return out


def nexts(n):
    out = []
    for i in range(n):
        c = Count(i, 1)
        out.append([next(c, 'd'), next(c, 'd'), next(c, None),
                    next(Count(i, 0), i), run(lambda: next(Count(i, 0))),
                    run(lambda: next(Count(i, 3, 0), 'd'))])
    out.append(LOG[:])
    LOG.clear()
    return out


def errors(n):
    out = []
    for i in range(n):
        out.append([run(lambda: list(Count(i, 3, 1))),
                    run(lambda: sum(Count(i, 3, 2))),
                    run(lambda: 9 in Count(i, 3, 1)),
                    run(lambda: list(filter(None, Count(i, 3, 1)))),
                    run(lambda: [v for v in filter(None, Count(i, 3, 1))]),
                    run(lambda: list(Seq(i, 2, ValueError))),
                    run(lambda: 9 in Seq(i, 2, ValueError)),
                    run(lambda: list(NotIterator())),
                    run(lambda: 1 in NotIterator()),
                    run(lambda: 1 in Raises(KeyError)),
                    run(lambda: 1 in Raises(TypeError)),
                    run(lambda: list(Raises(KeyError))),
                    run(lambda: sum(Words(i))),
                    run(lambda: list(filter(lambda v: 1 / 0, Count(i)))),
                    run(lambda: Eq(1) in Seq(0, 2, KeyError)),
                    run(lambda: list(LenError(i))),
                    run(lambda: tuple(LenError(i)))])
    out.append(LOG[:])
    LOG.clear()
    return out


def escapes(n):
    # what CPython's objects hold: their iterators, never iter() of them
    out = []
    for i in range(n):
        c = Count(i)
        z = zip(c, Count(i, 2))
        out.append([next(z), type(z.__reduce__()[1][0]).__name__, list(z)])
        f = filter(None, Count(i))
        out.append([next(f), type(f.__reduce__()[1][1]).__name__, list(f)])
        e = enumerate(Count(i))
        out.append([next(e), list(e)])
        z = zip(Count(i), [1, 2], range(3))
        out.append([next(z), list(z)])
    out.append(LOG[:])
    LOG.clear()
    return out


CASES = [
    ('consumers', [(30,)], {}),
    ('contains', [(30,)], {}),
    ('filters', [(30,)], {}),
    ('same_twice', [(30,)], {}),
    ('nexts', [(30,)], {}),
    ('errors', [(30,)], {}),
    ('escapes', [(30,)], {}),
]
