# min() and max() of a generator compare its items in compiled code, and
# list() of one fills a compact list: the items, the order of comparisons
# and key calls, ties, errors and their tracebacks must be CPython's.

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


def items(*xs):
    for x in xs:
        yield x


class Ranked:
    def __init__(self, name, rank):
        self.name = name
        self.rank = rank

    def __lt__(self, other):
        LOG.append(('lt', self.name, other.name))
        return self.rank < other.rank

    def __gt__(self, other):
        LOG.append(('gt', self.name, other.name))
        return self.rank > other.rank

    def __repr__(self):
        return self.name


def neg(v):
    LOG.append(('key', v))
    return -v


def rank_key(r):
    LOG.append(('key', r.name))
    return r.rank


def numbers(n):
    out = []
    for i in range(n):
        out.append([max(items(i, 2, i * 3)), min(items(i, 2, i * 3)),
                    max(items(i, 2.5)), min(items(1.5, i)),
                    max(items(i % 3, 1, 2)), min(items(-i, -i)),
                    max(items(True, 1)), max(items(1, True)),
                    min(items('b', 'a', 'c')), max(items((1, i), (1, 2))),
                    max(items(i)), min(items(2 ** 70, i)),
                    max(items(float('nan'), 1.0)),
                    max(items(1.0, float('nan')))])
    return out


def ties_and_order(n):
    out = []
    for i in range(n):
        a, b, c = Ranked('a', 1), Ranked('b', 1), Ranked('c', 0)
        out.append([max(items(a, b, c)), min(items(a, b, c)),
                    max(items(a, b, c), key=rank_key),
                    min(items(c, a, b), key=rank_key),
                    max(items(i, 3, 5), key=neg),
                    min(items(i, 3, 5), key=neg), list(LOG)])
        LOG.clear()
    return out


def empty_and_default(n):
    out = []
    for i in range(n):
        out.append([max(items(), default=i), min(items(), default=None),
                    max(items(i), default=-1),
                    max(items(), key=neg, default='d'),
                    run(lambda: max(items())), run(lambda: min(items())),
                    run(lambda: min(items(), key=neg))])
    return out


def bad(v):
    raise KeyError(v)


def gen_raises(i):
    yield i
    raise ValueError(i)


def errors(n):
    out = []
    for i in range(n):
        out.append([run(lambda: max(items(i, 'x'))),
                    run(lambda: min(items('x', i))),
                    run(lambda: max(items(i, 2), key=bad)),
                    run(lambda: max(gen_raises(i))),
                    run(lambda: min(gen_raises(i), key=neg)),
                    list(LOG)])
        LOG.clear()
    return out


def lists(n):
    out = []
    for i in range(n):
        a = list(items(i, 2, 'x'))
        b = list(items(i, i + 1))
        b.append(i * 2)
        c = list(items())
        d = list(items(1.5, i))
        out.append([a, b, c, d, len(b), b[-1], sorted(items(3, i, 1)),
                    tuple(items(i, 'y')), str(list(items(i))),
                    list(items(Ranked('r', i)))[0].rank,
                    run(lambda: list(gen_raises(i)))])
    return out


CASES = [
    ('numbers', [(30,)], {}),
    ('ties_and_order', [(30,)], {}),
    ('empty_and_default', [(30,)], {}),
    ('errors', [(30,)], {}),
    ('lists', [(30,)], {}),
]
