# C functions that consume an iterable, given an instance whose class's
# __iter__ is a generator function: list(), tuple(), set(), frozenset(),
# sum(), min(), max(), sorted(), any(), all(), str.join(), enumerate(),
# zip() and map(). The instance's generator runs fused into the consumer;
# results, errors, tracebacks and the order of the calls CPython makes
# (__len__ for list(), tuple() and sorted()'s length hints) must be
# CPython's.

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


class Bag:
    def __init__(self, a, n=3):
        self.a = a
        self.n = n

    def __iter__(self):
        LOG.append(('iter', self.a))
        for i in range(self.n):
            LOG.append(('yield', self.a, i))
            yield self.a + i


class Sized(Bag):
    def __len__(self):
        LOG.append(('len', self.a))
        return self.n


class LenTypeError(Bag):
    def __len__(self):
        LOG.append(('len', self.a))
        raise TypeError('no len')


class LenValueError(Bag):
    def __len__(self):
        LOG.append(('len', self.a))
        raise ValueError('bad len')


class LenNegative(Bag):
    def __len__(self):
        return -1


class LenNotInt(Bag):
    def __len__(self):
        return 'x'


class Hinted(Bag):
    def __length_hint__(self):
        LOG.append(('hint', self.a))
        return 2


class Words:
    def __init__(self, a):
        self.a = a

    def __iter__(self):
        yield str(self.a)
        yield 'b'


class Mixed:
    def __iter__(self):
        yield 'a'
        yield 1


class Breaks:
    def __init__(self, at):
        self.at = at

    def __iter__(self):
        for i in range(5):
            if i == self.at:
                raise KeyError(i)
            yield i


class Guarded:
    def __iter__(self):
        try:
            yield 1
            yield 2
        finally:
            LOG.append('finally')


class Empty:
    def __iter__(self):
        return
        yield


class ListSub(list):
    def __iter__(self):
        yield 'own'


def consumers(n):
    out = []
    for i in range(n):
        out.append([list(Bag(i)), tuple(Bag(i)), set(Bag(i)),
                    sorted(frozenset(Bag(i))), sum(Bag(i)), sum(Bag(i), 10),
                    sum(Bag(i), 0.5), min(Bag(i)), max(Bag(i)),
                    sorted(Bag(i)), any(Bag(i)), all(Bag(i)),
                    ','.join(Words(i)), list(enumerate(Bag(i))),
                    list(enumerate(Bag(i), 5)), list(zip(Bag(i), Bag(i + 1))),
                    list(zip(Bag(i), [1, 2])), list(map(str, Bag(i))),
                    list(map(lambda a, b: a * b, Bag(i), Bag(i))),
                    [p for p in enumerate(Bag(i))],
                    [p for p in zip(Bag(i), Bag(i, 2))]])
    out.append(LOG[:])
    LOG.clear()
    return out


def keywords(n):
    out = []
    for i in range(n):
        out.append([min(Bag(i), key=lambda v: -v), max(Bag(i), key=str),
                    min(Empty(), default='d'), max(Bag(i), default='d'),
                    sorted(Bag(i), reverse=True),
                    sorted(Bag(i), key=lambda v: v % 2),
                    run(lambda: min(Empty())), run(lambda: max(Empty())),
                    run(lambda: min(Bag(i), foo=1)),
                    run(lambda: sorted(Bag(i), foo=1))])
    out.append(LOG[:])
    LOG.clear()
    return out


def lengths(n):
    out = []
    for i in range(n):
        out.append([list(Sized(i)), tuple(Sized(i)), sorted(Sized(i)),
                    set(Sized(i)), sum(Sized(i)), ','.join(map(str, Sized(i))),
                    list(LenTypeError(i)), tuple(LenTypeError(i)),
                    run(lambda: list(LenValueError(i))),
                    run(lambda: tuple(LenValueError(i))),
                    run(lambda: sorted(LenValueError(i))),
                    run(lambda: list(LenNegative(i))),
                    list(LenNotInt(i)), list(Hinted(i)), tuple(Hinted(i))])
    out.append(LOG[:])
    LOG.clear()
    return out


def errors(n):
    out = []
    for i in range(n):
        out.append([run(lambda: list(Breaks(i % 4))),
                    run(lambda: sum(Breaks(2))),
                    run(lambda: sum(Words(i))),
                    run(lambda: sum(Bag(i), 'x')),
                    run(lambda: max(Mixed())),
                    run(lambda: ','.join(Mixed())),
                    run(lambda: sorted(Mixed())),
                    run(lambda: list(zip(Bag(i), Breaks(1)))),
                    run(lambda: [p for p in enumerate(Breaks(1))])])
    return out


def early_stop(n):
    out = []
    for i in range(n):
        out.append([any(Guarded()), all(Bag(-1)), list(Guarded()),
                    min(Guarded()), list(LOG)])
        LOG.clear()
    return out


def not_iterated(n):
    # set() takes a set subclass's items, list() a list subclass's
    # __iter__
    out = []
    for i in range(n):
        s = ListSub([i])
        out.append([list(s), tuple(s), sorted(s), sum(Bag(0, i)),
                    list(Bag(i, 0))])
    return out


def replaced(n):
    out = []
    for i in range(n):
        if i == n // 2:
            Words.__iter__ = lambda self: iter(['x', str(self.a)])
        out.append([list(Words(i)), ','.join(Words(i)), sorted(Words(i))])
    Words.__iter__ = _words_iter
    return out


def _words_iter(self):
    yield str(self.a)
    yield 'b'


CASES = [
    ('consumers', [(30,)], {}),
    ('keywords', [(30,)], {}),
    ('lengths', [(30,)], {}),
    ('errors', [(30,)], {}),
    ('early_stop', [(30,)], {}),
    ('not_iterated', [(30,)], {}),
    ('replaced', [(30,)], {}),
]
