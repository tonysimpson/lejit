# min() and max() with key= and default=, sorted() with and without key=
# and reverse=, frozenset(), set.update(), dict.update() and bytes.join()
# run a generator fused into them. What Python sees must be CPython's: the
# order key functions and comparisons are called in, which of equal items
# is kept, the errors for an empty generator, a bad keyword, a key or a
# comparison that raises, and their tracebacks.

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


class Noted:
    def __init__(self, v):
        self.v = v

    def __lt__(self, other):
        LOG.append(('lt', self.v, other.v))
        return self.v < other.v

    def __gt__(self, other):
        LOG.append(('gt', self.v, other.v))
        return self.v > other.v


def noted(x):
    LOG.append(('key', x))
    return Noted(x % 3)


def pairs(n):
    for i in range(n):
        yield i
        yield -i


def keyed(n):
    out = []
    LOG.clear()
    out.append(max(pairs(n), key=noted))
    out.append(min((x * 2 for x in range(n)), key=noted))
    out.append(list(LOG))
    out.append(max(((x % 3, x) for x in range(n)), key=lambda p: p[0]))
    out.append(min(((x % 3, x) for x in range(n)), key=lambda p: p[0]))
    out.append(max((x for x in range(n)), key=lambda v: (v % 2, -v)))
    out.append(min(pairs(n), key=abs, default='none'))
    out.append(max(pairs(n), default='none'))
    out.append(min((x for x in range(n)), key=None))
    return out


def bad_key(x):
    if x == 2:
        raise KeyError(x)
    return x


def errors(n):
    out = []
    out.append(run(lambda: max(x for x in range(n) if x > n)))
    out.append(run(lambda: min((x for x in range(n) if x > n), key=noted)))
    out.append(run(lambda: max((x for x in range(n)), key=bad_key)))
    out.append(run(lambda: min((x if x != 2 else 'a' for x in range(n)),
                               key=lambda v: v)))
    out.append(run(lambda: max((x for x in range(n)), keys=abs)))
    out.append(run(lambda: max((x for x in range(n)), key=n)))
    out.append(run(lambda: sorted((x for x in range(n)), cmp=None)))
    out.append(run(lambda: sorted((x for x in range(n)), key=bad_key)))
    out.append(run(lambda: sorted(x if x != 2 else 'a' for x in range(n))))
    out.append(run(lambda: b''.join(x for x in range(n))))
    out.append(run(lambda: {}.update((x, x, x) for x in range(n))))
    return out


def sorts(n):
    out = []
    LOG.clear()
    out.append(sorted(pairs(n)))
    out.append(sorted((x for x in range(n)), key=noted))
    out.append(list(LOG))
    out.append(sorted(((x % 3, x) for x in range(n)), key=lambda p: p[0],
                      reverse=True))
    out.append(sorted((x for x in range(n)), reverse=n % 2))
    out.append(sorted(x for x in ()))
    return out


def containers(n):
    out = []
    out.append(frozenset(pairs(n)))
    out.append(frozenset(x for x in ()) is frozenset())
    s = {100}
    out.append(s.update(pairs(n)))
    out.append(sorted(s))
    d = {'a': 1}
    out.append(d.update(('k%d' % x, d.get('k%d' % (x - 1), 0) + x)
                        for x in range(n)))
    out.append(d)
    out.append(b', '.join(b'%d' % x for x in pairs(n)))
    return out


CASES = [
    ('keyed', [(1,), (6,)], {}),
    ('errors', [(4,)], {}),
    ('sorts', [(0,), (5,)], {}),
    ('containers', [(0,), (4,)], {}),
]
