# list(), tuple(), set(), frozenset(), dict(), sorted(), sum(),
# list.extend(), set.update(), dict.update(), str.join(), bytes.join() and
# `x in y`, compiled from LeJIT's Python standins (lejit/_standins.py)
# where they are given a generator or an instance of a class: results,
# errors with their messages, notes and contexts, and the order of the
# calls into Python CPython makes.

LOG = []


def run(f):
    try:
        return f()
    except Exception as e:
        return ('raised', type(e).__name__, str(e),
                getattr(e, '__notes__', None), e.__context__ is None)


class It:
    """An iterator class: iter() gives itself."""
    def __init__(self, items, fail_at=None, exc=KeyError):
        self.items = list(items)
        self.i = 0
        self.fail_at = fail_at
        self.exc = exc

    def __iter__(self):
        LOG.append(('iter', self.i))
        return self

    def __next__(self):
        LOG.append(('next', self.i))
        if self.i == self.fail_at:
            raise self.exc('boom')
        if self.i >= len(self.items):
            raise StopIteration
        self.i += 1
        return self.items[self.i - 1]


class Sized(It):
    def __len__(self):
        LOG.append(('len', self.i))
        return len(self.items)


class Hinted(It):
    def __length_hint__(self):
        LOG.append(('hint', self.i))
        return 2


class BadLen(It):
    def __len__(self):
        LOG.append(('badlen', self.i))
        raise TypeError('no length')


class Box:
    """An iterable whose iter() gives a new iterator."""
    def __init__(self, items):
        self.items = items

    def __iter__(self):
        LOG.append(('box', len(self.items)))
        return It(self.items)


class Seq:
    """Iterated by __getitem__."""
    def __init__(self, n):
        self.n = n

    def __getitem__(self, i):
        LOG.append(('getitem', i))
        if i >= self.n:
            raise IndexError(i)
        return i * 10


class Key:
    def __init__(self, v):
        self.v = v

    def __hash__(self):
        LOG.append(('hash', self.v))
        return hash(self.v)

    def __eq__(self, other):
        LOG.append(('eq', self.v))
        return isinstance(other, Key) and self.v == other.v

    def __repr__(self):
        return 'Key(%r)' % self.v


class SubList(list):
    def __iter__(self):
        LOG.append(('sublist',))
        return iter(list(list.__iter__(self)))


class SubSet(set):
    def __iter__(self):
        LOG.append(('subset',))
        return set.__iter__(self)


class Mapping:
    def __init__(self, d):
        self.d = d

    def keys(self):
        LOG.append(('keys',))
        return list(self.d)

    def __getitem__(self, k):
        LOG.append(('get', k))
        return self.d[k]

    def __iter__(self):
        LOG.append(('mapping iter',))
        return iter(self.d.items())


def gen(n, log='g'):
    for i in range(n):
        LOG.append((log, i))
        yield i


def pairs(n):
    for i in range(n):
        LOG.append(('pair', i))
        yield ('k%d' % i, i)


def results(n):
    out = []
    for i in range(n):
        out.append([list(gen(i % 4)), list(It([i, 1])), list(Sized([i])),
                    list(Hinted([i, 2])), list(BadLen([i])), list(Box([i])),
                    list(Seq(i % 3)), list(SubList([i, 2])),
                    list(map(abs, gen(2))), list(x * i for x in gen(3)),
                    tuple(gen(i % 3)), tuple(Sized([i, 1])), tuple(Hinted([i])),
                    sorted(set(gen(i % 5))), sorted(frozenset(It([i, 2, 2]))),
                    set(SubSet([i])) == {i}, sorted(gen(4), reverse=True),
                    sorted(It([3, i, 1]), key=lambda v: -v), sorted(Box([2, i])),
                    dict(pairs(i % 3)), dict(It([(i, 1), [2, 3]])),
                    dict(zip('ab', gen(2))), dict(Mapping({'x': i})),
                    dict(It(['ab', (i, 2)])),
                    dict([(i, 1), [2, i], 'cd', It([3, i])]),
                    dict([(i, j) for j in range(i % 4)]),
                    sum(gen(i % 5)), sum(It([1, 2.5, i])), sum(gen(3), 10),
                    sum(It([[i], [2]]), []), sum(Seq(3)),
                    ','.join(str(v) for v in gen(i % 4)), '-'.join(It('ab')),
                    ''.join(Box(['x', 'y'])), b'.'.join(It([b'a', b'b'])),
                    b''.join(x for x in [b'q', bytes([i])])])
        l = [i]
        l.extend(gen(2))
        l.extend(It([7]))
        l.extend(Hinted([8]))
        s = {i}
        s.update(gen(3))
        s.update(It([9]))
        d = {'a': i}
        d.update(pairs(2))
        d.update(It([('b', 2)]))
        d.update([('c', i), ['e', 0]])
        d.update(Mapping({'m': 1}))
        out.append([l, sorted(s), d])
        out.append([i in gen(3), 9 in gen(2), i in It([0, 1, i]),
                    5 in It([1, 2]), 20 in Seq(4), Key(i) in It([Key(0), Key(i)]),
                    None in It([None])])
    out.append(LOG[:])
    LOG.clear()
    return out


def errors(n):
    out = []
    for i in range(n):
        out.append([run(lambda: list(It([1, 2], fail_at=1))),
                    run(lambda: tuple(It([1], fail_at=0, exc=TypeError))),
                    run(lambda: dict(It([(1, 2), (1, 2, 3)]))),
                    run(lambda: dict(gen(3))),
                    run(lambda: dict(It([(1, 2)] * i + [5]))),
                    run(lambda: dict(It([(1, 2), It([1], fail_at=0,
                                                   exc=TypeError)]))),
                    run(lambda: {}.update(It([[1]]))),
                    run(lambda: dict([(1, 2), (1, 2, 3)])),
                    run(lambda: dict([(1, 2)] * i + [5])),
                    run(lambda: dict([It([1], fail_at=0, exc=TypeError)])),
                    run(lambda: {}.update([[[], 1]])),
                    run(lambda: dict([(Key(i), 1), (Key(i), 2)])),
                    run(lambda: ''.join(Seq(2))),
                    run(lambda: ''.join(It([1]))),
                    run(lambda: b''.join(gen(2))),
                    run(lambda: ''.join(Mapping({}))),
                    run(lambda: sum(gen(3), 'a')),
                    run(lambda: sum(It(['a']))),
                    run(lambda: 1 in Key(1)),
                    run(lambda: 1 in It([0], fail_at=0)),
                    run(lambda: set(It([[1]]))),
                    run(lambda: frozenset(gen(2), 1)),
                    run(lambda: sorted(gen(2), foo=1)),
                    run(lambda: list(gen(2), x=1)),
                    run(lambda: [].extend(It([1], fail_at=0))),
                    run(lambda: set().update(gen(1), It([1], fail_at=0)))])
    out.append(LOG[:])
    LOG.clear()
    return out


class Sub(int):
    def __radd__(self, other):
        LOG.append(('radd', int(self)))
        return 1000


class SubF(float):
    pass


def sums(n):
    out = []
    for i in range(n):
        out.append([sum(x / 10 for x in gen(i % 7 + 1)),
                    sum(It([0.1] * 10)), sum(It([1e100, 1.0, -1e100])),
                    sum(It([2 ** 62, 2 ** 62, 0.5, 0.25])),
                    sum(It([1, 2 ** 70, 0.1, 0.2])),
                    sum(It([0.1, True, 0.2])), sum(It([0.1, Sub(2), 0.2])),
                    sum(It([Sub(i), 1])), sum(It([1j, 0.1, 2, 0.2])),
                    sum(It([0.5, 1j, SubF(0.1), 2])),
                    run(lambda: sum(It([1.5, 'x']))),
                    sum(gen(3), 0.5), sum(gen(3), 1j), sum(It([-0.0])),
                    sum(It([-0.0]), -0.0), sum(It([float('inf'), 1.0])),
                    sum(It([1e308, 1e308, -1e308])),
                    run(lambda: sum(It([0.5, 2 ** 1100])))])
    out.append(LOG[:])
    LOG.clear()
    return out


CASES = [
    ('results', [(30,)], {}),
    ('errors', [(30,)], {}),
    ('sums', [(30,)], {}),
]
