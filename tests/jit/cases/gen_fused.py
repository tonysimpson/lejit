# Builtin consumers run a generator with several yields, or a loop of its
# own, fused into them: list(), tuple(), set(), dict(), sum(), min(), max(),
# any(), all(), str.join() and list.extend(). What Python sees must be
# CPython's: values, exceptions and tracebacks, dict()'s errors for a bad
# item, the list extended before an exception, and the order objects die
# in when a consumer stops early.
import gc

LOG = []


class Noted:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append(('del', self.name))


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


def pairs(n):
    for i in range(n):
        yield i
        yield -i


def nested(n):
    for i in range(n):
        for j in range(i):
            yield i * 10 + j
    yield 99


def words(n):
    i = 0
    while i < n:
        yield 'w%d' % i
        if i % 2:
            yield '-'
        i += 1


def items(n):
    for i in range(n):
        yield (i, i * i)
        yield ['k%d' % i, i]


def values(n):
    out = []
    out.append(list(pairs(n)))
    out.append(tuple(nested(n)))
    out.append(sorted(set(pairs(n))))
    out.append(sum(pairs(n)))
    out.append(sum(nested(n), 0.5))
    out.append(min(nested(n)))
    out.append(max(pairs(n)))
    out.append(any(pairs(n)))
    out.append(all(nested(n)))
    out.append(','.join(words(n)))
    out.append(''.join(words(0)))
    l = [1]
    l.extend(pairs(n))
    l.extend(nested(n))
    out.append(l)
    out.append(dict(items(n)))
    out.append(dict(pairs(0)))
    return out


def raise_at(n, k):
    for i in range(n):
        if i == k:
            raise ValueError('at %d' % k)
        yield (i, i)
        yield (i, -i)


def bad(n, what):
    for i in range(n):
        yield (i, i)
        yield ('x', i)
    yield what


def raises(n):
    out = []
    out.append(run(lambda: list(raise_at(n, 2))))
    out.append(run(lambda: dict(raise_at(n, 1))))
    out.append(run(lambda: ','.join(raise_at(n, 1))))
    out.append(run(lambda: sum(raise_at(n, 1))))
    l = [0]
    out.append(run(lambda: l.extend(raise_at(n, 2))))
    out.append(l)
    for what in (5, (1, 2, 3), 'ab', 'abc', [9], {7: 8}, None):
        out.append(run(lambda: dict(bad(2, what))))
    return out


def held(name, n):
    a = Noted(name + '-a')
    for i in range(n):
        yield Noted('%s%d' % (name, i))
        yield None
    b = Noted(name + '-b')
    yield b


def finalisers(n):
    out = []
    LOG.clear()
    out.append(any(held('a', n)))
    out.append(list(LOG))
    LOG.clear()
    out.append(all(x is not None for x in held('b', n)))
    out.append(list(LOG))
    LOG.clear()
    out.append(len(list(held('c', n))))
    # a dropped list's finalisers run in no promised order
    out.append(sorted(LOG))
    return out


class Sub(list):
    pass


def lists(n):
    s = Sub()
    s.extend(pairs(n))
    l = []
    l.extend(x for x in pairs(n))
    l.extend(l[:2])
    m = []
    for i in range(n):
        m.extend(pairs(i))
    return [s, type(s).__name__, l, m]


class Held:
    pass


def holding():
    held = Held()
    yield sorted(type(r).__name__ for r in gc.get_referrers(held))
    yield 1


def referrers(n):
    return list(holding())


def running_holds():
    held = Held()
    yield gc.get_referrers(held)


# whether CPython's gc finds a running generator, or its frame, holding its
# locals: some versions don't traverse a running frame
RUNNING_FOUND = bool(next(running_holds()))


CASES = [
    ('values', [(0,), (1,), (4,)], {}),
    ('raises', [(4,)], {}),
    ('finalisers', [(3,)], {}),
    ('lists', [(3,)], {}),
    ('referrers', [(0,)],
     {'xfail': 'a generator compiled into its consumer\'s loop has no '
               'generator object for gc.get_referrers() to find holding its '
               'locals'}
     if RUNNING_FOUND else {}),
]
