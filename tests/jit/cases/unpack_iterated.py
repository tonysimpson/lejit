# a, b, c = x where x is no tuple or list: iter(x), a step for each target
# and one that must find it ended, a generator's code compiled into them.
import sys


def msg(f, *a):
    try:
        return ('ok', f(*a))
    except Exception as e:
        return (type(e).__name__, str(e))


class Vec3:
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z

    def __iter__(self):
        yield self.x
        yield self.y
        yield self.z


class Counted:
    """yields n values, or raises after 'fail' of them"""

    def __init__(self, n, fail=-1):
        self.n = n
        self.fail = fail

    def __iter__(self):
        for i in range(self.n):
            if i == self.fail:
                raise KeyError(i)
            yield i * 10


class BadIter:
    def __iter__(self):
        raise RuntimeError('no iterator')


def gen_iter_unpack(n):
    total = 0
    for i in range(n):
        x, y, z = Vec3(i, i + 1, i + 2)
        total += x * 100 + y * 10 + z
    return total


def gen_unpack_local(n):
    pos = Vec3(1, 2, 3)
    out = []
    for i in range(n):
        x, y, z = pos
        out.append(x + y + z + i)
        pos = Vec3(y, z, x + i)
    return out, list(pos)


def two(x):
    a, b = x
    return [a, b]


def three(x):
    a, b, c = x
    return [a, b, c]


def gen_unpack_counts(n):
    return [msg(three, Counted(k)) for k in range(n)] + \
           [msg(two, Counted(k)) for k in range(n)]


def gen_unpack_raises(n):
    return [msg(three, Counted(4, k)) for k in range(n)] + \
           [msg(three, BadIter()), msg(three, 5), msg(three, None)]


def standins(n):
    xs = list(range(n))
    a, b, c = range(3)
    (i, p), (j, q) = enumerate('xy')
    (s, t), (u, v) = zip(xs, 'ab')
    d, e = map(str, xs[:2])
    f, g = iter(xs[:2])
    h, k = (w * 2 for w in xs[:2])
    m, o = reversed(xs[:2])
    r, w = {'a': 1, 'b': 2}.items()
    return [a, b, c, i, p, j, q, s, t, u, v, d, e, f, g, h, k, m, o, r, w]


def standin_errors(n):
    xs = list(range(n))
    return [msg(three, zip(xs, xs)), msg(three, enumerate(xs)),
            msg(three, map(str, xs)), msg(two, iter(xs)),
            msg(three, (w for w in xs)), msg(three, range(n)),
            msg(three, set(xs)), msg(three, 'abcd'[:n])]


log = []


class Noisy:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        log.append('del ' + self.name)


class Closing:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        try:
            for i in range(self.n):
                log.append('yield %d' % i)
                yield Noisy(str(i))
        finally:
            log.append('finally')


def gen_unpack_close_order(n):
    del log[:]
    out = []
    for k in range(n):
        try:
            a, b, c = Closing(k)
            out.append('ok')
            del a, b, c
        except ValueError as e:
            out.append(str(e))
        log.append('after')
    return out, list(log)


class Stepper:
    """an iterator of its own, its __next__ raising after 'fail' items"""

    def __init__(self, n, fail=-1):
        self.i = 0
        self.n = n
        self.fail = fail

    def __iter__(self):
        return self

    def __next__(self):
        i = self.i
        if i == self.fail:
            raise KeyError(i)
        if i == self.n:
            raise StopIteration
        self.i = i + 1
        return Noisy('s%d' % i)

    def __del__(self):
        log.append('del stepper')


def next_unpack_drop_order(n):
    del log[:]
    out = []
    for k in range(n):
        for fail in (-1, 1):
            try:
                a, b, c = Stepper(k, fail)
                out.append('ok')
                del a, b, c
            except (ValueError, KeyError) as e:
                out.append(repr(e))
            log.append('after')
    return out, list(log)


def where():
    f = sys._getframe(1)
    return f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno


class Seen:
    def __iter__(self):
        yield where()
        yield sys._getframe(1).f_code.co_name
        yield sys._getframe(0).f_back.f_back is not None


def gen_unpack_frames(n):
    out = []
    for i in range(n):
        a, b, c = Seen()
        out.append((a, b, c))
    return out


CASES = [
    ('gen_iter_unpack', [(5,), (50,)], {}),
    ('gen_unpack_local', [(4,), (30,)], {}),
    ('gen_unpack_counts', [(6,)], {}),
    ('gen_unpack_raises', [(5,)], {}),
    ('standins', [(2,), (5,)], {}),
    ('standin_errors', [(2,), (3,), (4,)], {}),
    ('gen_unpack_close_order', [(5,)], {}),
    ('gen_unpack_frames', [(3,)], {}),
    ('next_unpack_drop_order', [(5,)], {}),
]
