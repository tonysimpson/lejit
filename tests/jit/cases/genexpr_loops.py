# Generator expressions consumed by list(), set(), tuple(), any() and
# all(), which some CPythons compile into a loop in the caller over the
# generator (3.14 for tuple, any and all; 3.15 for list and set too),
# others into a call that LeJIT fuses. Where the generator expression takes
# the iterator of its argument before it is a generator (3.15), LeJIT takes
# it there too, and compiles the generator into its consumer with the
# iterator taken: what Python sees must be CPython's, errors and tracebacks
# from that iter() included, and its side effects once, in their order.
import sys

LOG = []


class Noted:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append(('del', self.name))


class PyIter:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        LOG.append('iter')
        return iter(range(self.n))


class Refuses:
    def __iter__(self):
        raise ValueError('no')


class ListKind(list):
    pass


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


def consumers(n):
    xs = list(range(n))
    d = {i: -i for i in xs}
    out = [list(x * 2 for x in xs), sorted(set(x % 3 for x in xs)),
           tuple(x + 1 for x in xs), any(x > 1 for x in xs),
           all(x < n for x in xs)]
    # each kind of iterable the consumer takes the iterator of
    out.append(list(x for x in tuple(xs)))
    out.append(list(x for x in range(n)))
    out.append(sorted(x for x in d))
    out.append(sorted(list(v for v in d.values())))
    out.append(sorted(list(k for k in d.items())))
    out.append(sorted(set(x for x in set(xs))))
    out.append(list(x for x in ListKind(xs)))
    out.append(list(x for x in iter(xs)))
    # one over another
    out.append(list(y + 1 for y in (x * 3 for x in xs)))
    return out


# where CPython keeps an index for these rather than making an iterator
def strings(n):
    return [list(c for c in 'abc'[:n]), list(b for b in b'abc'[:n])]


def closures(n):
    base = [10, 20, 30, 40]
    out = [list(base[i] + i for i in range(n)),
           set(base[i] - i for i in range(n)),
           tuple(base[i] for i in list(range(n))[::-1])]
    return out


def not_taken_early(n):
    # an iterable whose __iter__ is Python, one that raises, and one that
    # isn't iterable: iter() at the call
    LOG.clear()
    out = [list(x for x in PyIter(n)), list(LOG)]
    out.append(run(lambda: list(x for x in Refuses())))
    out.append(run(lambda: any(x for x in n)))
    out.append(run(lambda: tuple(x for x in None)))
    return out


def raiser(x):
    if x == 2:
        raise KeyError(x)
    return x


def body_raises(n):
    xs = list(range(n))
    return [run(lambda: list(raiser(x) for x in xs)),
            run(lambda: set(raiser(x) for x in xs)),
            run(lambda: any(raiser(x) > 5 for x in xs)),
            run(lambda: list(1 // (x - 1) for x in xs))]


def body_frames(n):
    return list(sys._getframe(1).f_code.co_name for x in range(n))


def stops_early(n):
    # any() and all() stop at the first answer, dropping the generator
    # paused, its iterable's items still held
    LOG.clear()
    ws = [Noted('w%d' % i) for i in range(n)]
    out = [any(w.name == 'w1' for w in ws), all(w.name != 'w1' for w in ws),
           list(LOG)]
    del ws
    # freed together with the list: in no promised order
    out.append(sorted(LOG))
    return out


def iterable_dies(n):
    # the iterable made only for the generator dies with it, as in CPython
    # (the order its items die in is another matter, so it is sorted)
    LOG.clear()
    out = [list(len(w.name) for w in [Noted('a'), Noted('b')][:n]),
           sorted(LOG)]
    LOG.clear()
    out.append(any(True for w in [Noted('c'), Noted('d')]))
    out.append(sorted(LOG))
    return out


# consumed inside a generator's body, between its yields; and a generator
# a loop with no yield in it leaves paused, held across the body's yield
def pairs(xs):
    for i in range(len(xs)):
        yield tuple(xs[j] for j in range(i + 1))
        yield sum(1 for x in xs if x > i), set(x - i for x in xs)


def half(xs):
    for x in xs:
        yield x


def held_gen(xs):
    g = half(xs)
    for x in g:
        if x == 1:
            break
    yield x
    yield list(g)
    yield sorted(g.gi_frame.f_locals) if g.gi_frame else None


def in_generator(n):
    xs = list(range(n))
    return [list(pairs(xs)), list(held_gen(xs))]


# one generator expression's iterable of many types, past what its site
# promotes
KINDS = [type('Kind%d' % i, (list,), {}) for i in range(40)]


def many_kinds(n):
    return [any(x > n for x in k(range(i))) for i, k in enumerate(KINDS)]


# a class already seen whose __iter__ is set later: the generator
# expression takes its iterator at the call again, in CPython's order
class LateIter(list):
    pass


def late_iter(self):
    LOG.append('iter')
    raise ValueError('late')


def consume_late(k):
    return run(lambda: list(x for x in k))


def loop_late(k):
    try:
        r = []
        for x in (y for y in k):
            r.append(x)
        return r
    except Exception as e:
        return ('raised', type(e).__name__, str(e), tb_names(e)[1:])


def iter_set_later(n):
    LOG.clear()
    out = []
    for i in range(n):
        out.append(consume_late(LateIter([i])))
        out.append(loop_late(LateIter([i])))
    LateIter.__iter__ = late_iter
    try:
        out.append(consume_late(LateIter([1])))
        out.append(loop_late(LateIter([1])))
    finally:
        del LateIter.__iter__
    out.append(consume_late(LateIter([2])))
    out.append(list(LOG))
    return out


def tb_lines(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name,
                    tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno))
        tb = tb.tb_next
    return out


class Noisy:
    # iter() with a side effect, and one that raises when told to
    def __init__(self, n, fail=False):
        self.n = n
        self.fail = fail

    def __iter__(self):
        LOG.append(('iter', self.n))
        if self.fail:
            raise ValueError('refused %d' % self.n)
        return iter(range(self.n))


class NotAnIterator:
    def __iter__(self):
        return 5


def note(tag, value):
    LOG.append(tag)
    return value


def consumer(it, extra):
    LOG.append('consumer entered')
    return sum(it) + extra


def iter_raises_where(n):
    # the exception comes from the call that makes the generator
    # expression, before the consumer's other argument and the consumer
    out = []
    for fail in (False, True):
        LOG.clear()
        try:
            out.append(consumer((x * 2 for x in Noisy(n, fail)),
                                note('extra', 1)))
        except ValueError as e:
            out.append(('raised', str(e), tb_lines(e)))
        out.append(list(LOG))
    LOG.clear()
    try:
        out.append(sum(x for x in n))
    except TypeError as e:
        out.append(('raised', str(e), tb_lines(e)))
    try:
        for x in (y for y in Noisy(n, True)):
            out.append(x)
    except ValueError as e:
        out.append(('raised', str(e), tb_lines(e)))
    try:
        out.append(sum(x for x in NotAnIterator()))
    except TypeError as e:
        out.append(('raised', str(e), tb_lines(e)))
    out.append(list(LOG))
    return out


def iter_order(n):
    # iter() runs once, when the generator expression is made, between the
    # arguments around it, and not again when it is stepped or made real
    LOG.clear()
    out = [consumer((x for x in note('iterable', Noisy(n))),
                    note('after', 0))]
    g = (x + 1 for x in Noisy(n))
    LOG.append('made')
    out.append(list(g))
    gs = [(x for x in Noisy(i)) for i in range(n)]
    LOG.append('all made')
    out.append([sum(g) for g in gs])
    total = 0
    for x in (y * y for y in note('loop', Noisy(n))):
        total += x
    out.append(total)
    out.append(list(LOG))
    return out


class Tree:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        for i in range(self.n):
            yield i


def standins(n):
    t = Tree(n)
    return [sum(1 for i, v in enumerate(t) if v >= i),
            sum(a * b for a, b in zip(t, t)),
            sum(x for x in map(abs, t)),
            list(a + b for a, b in zip(t, range(n, 0, -1))),
            max(i * v for i, v in enumerate(t, 1)) if n else 0,
            run(lambda: sum(x for x in zip(t, 5)))]


# a generator expression over a generator, inside each consumer: the
# consumer's loop may be compiled with the generator expression in it,
# and the generator it steps in that too


class Closing:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        try:
            for i in range(self.n):
                keep = Noted('k%d' % i)
                yield i
                del keep
        finally:
            LOG.append('closed')


def frame_names(f):
    out = []
    while f is not None and len(out) < 4:
        out.append(f.f_code.co_name)
        f = f.f_back
    return out


def each_consumer(make):
    return [run(lambda: sum(make())), run(lambda: max(make())),
            run(lambda: min(make())), run(lambda: sorted(make())),
            run(lambda: list(make())), run(lambda: tuple(make())),
            run(lambda: len(set(make()))),
            run(lambda: len(dict((x, x) for x in make()))),
            run(lambda: ','.join(str(x) for x in make())),
            run(lambda: any(x > 100 for x in make())),
            run(lambda: all(x < 100 for x in make()))]


def standin_bodies(n):
    t = Tree(n)
    return [each_consumer(lambda: (x * 2 for x in t)),
            each_consumer(lambda: (raiser(x) for x in t)),
            each_consumer(lambda: (1 // (x - 1) for x in t)),
            each_consumer(lambda: (a * b for a, b in zip(t, t))),
            each_consumer(lambda: (v - i for i, v in enumerate(t)))]


def standin_early_exit(n):
    # any() and all() stop at the first answer: the generator expression
    # and the generator it steps are closed as they are dropped
    out = []
    for f in (lambda c: any(x >= 1 for x in c),
              lambda c: all(x < 1 for x in c),
              lambda c: any(x >= 1 for x in Closing(n)),
              lambda c: next(x for x in c if x == 1)):
        LOG.clear()
        out.append((f(Closing(n)), list(LOG)))
    return out


def standin_frames(n):
    t = Tree(n)
    seen = lambda x: (x, frame_names(sys._getframe(1)))
    return [sum(seen(x)[0] for x in t),
            list(seen(x) for x in t),
            max(seen(x) for x in t),
            any(seen(x)[1] == [] for x in t),
            sorted(seen(x) for x in t)]


CASES = [
    ('consumers', [(0,), (1,), (3,)], {}),
    ('strings', [(0,), (3,)], {}),
    ('closures', [(3,)], {}),
    ('not_taken_early', [(3,)], {}),
    ('body_raises', [(4,)], {}),
    ('body_frames', [(2,)], {}),
    ('stops_early', [(3,)], {}),
    ('iterable_dies', [(2,)], {}),
    ('in_generator', [(3,)], {}),
    ('many_kinds', [(5,)], {}),
    ('iter_set_later', [(20,)], {}),
    ('iter_raises_where', [(3,)], {}),
    ('iter_order', [(3,)], {}),
    ('standins', [(0,), (5,)], {}),
    ('standin_bodies', [(0,), (4,)], {}),
    ('standin_early_exit', [(3,)], {}),
    ('standin_frames', [(3,)], {}),
]
