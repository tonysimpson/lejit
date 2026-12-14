# zip(), enumerate() and map() over generators, which a for loop steps as
# its own, compiling the generators into its body, with lists, tuples and
# ranges alongside them. What Python sees must be
# CPython's: values, which iterator is stepped and when, exceptions and
# tracebacks from a generator or map's function, the zip used after a
# break, the order objects die in, frames asked for in a generator's body,
# tracing turned on in the loop, and generators whose yield from steps
# another of their own code.
import sys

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


def upto(n):
    i = 0
    while i < n:
        LOG.append(('upto', i))
        yield i
        i += 1


def pairs(n):
    for i in range(n):
        yield i
        yield -i
    return 'done'


def nested(n):
    for i in range(n):
        for j in range(i):
            yield i * 10 + j


def raise_at(n, k):
    for i in range(n):
        if i == k:
            raise ValueError('at %d' % k)
        yield i


def plus(x, y):
    return x + y


def values(n):
    LOG.clear()
    out = []
    for x, y in zip(upto(n), pairs(n)):
        out.append((x, y))
    for t in zip(nested(n), upto(n + 2), pairs(2)):
        out.append(t)
    for k, x in enumerate(pairs(n)):
        out.append((k, x))
    for k, x in enumerate(nested(n), 10):
        out.append((k, x))
    for k, x in enumerate(upto(n), -3):
        out.append((k, x))
    for x in map(abs, pairs(n)):
        out.append(x)
    for x in map(plus, nested(n), upto(n + 3)):
        out.append(x)
    for x in zip(upto(n)):
        out.append(x)
    out.append(list(LOG))
    return out


def mixed(n):
    LOG.clear()
    out = []
    for x, y in zip(upto(n), [10, 20, 30]):
        out.append((x, y))
    for t in zip(range(5), pairs(n), (7, 8, 9, 10, 11, 12)):
        out.append(t)
    for x in map(plus, nested(n), range(100, 200)):
        out.append(x)
    for x in map(plus, (1, 2), upto(n)):
        out.append(x)
    for x, y in zip([], upto(n)):
        out.append(x)
    out.append(list(LOG))
    l = [1, 2, 3]
    for x, y in zip(upto(n), l):
        l.append(x)
    out.append(l)
    return out


def ratio(x):
    return 10 // x


def raises(n):
    out = []
    out.append(run(lambda: [(x, y) for x, y in zip(upto(n), raise_at(n, 2))]))
    t = 0
    try:
        for x, y in zip(raise_at(n, 1), upto(n)):
            t += x + y
    except ValueError as e:
        out.append((t, str(e), tb_names(e)))
    try:
        for k, x in enumerate(raise_at(n, 3)):
            t += k * x
    except ValueError as e:
        out.append((t, str(e), tb_names(e)))
    try:
        for x in map(ratio, upto(n)):
            t += x
    except ZeroDivisionError as e:
        out.append((t, str(e), tb_names(e)))
    try:
        for x in map(plus, upto(n), pairs(1)):
            t += x
        for x in map(plus, upto(n), upto(n), upto(n)):
            t += x
    except TypeError as e:
        out.append((t, type(e).__name__))
    return out


def after_break(n):
    out = []
    z = zip(upto(n), pairs(n))
    for x, y in z:
        if x == 1:
            break
    out.append(type(z).__name__)
    out.append(list(z))
    e = enumerate(nested(n), 5)
    for k, x in e:
        if k == 6:
            break
    out.append(next(e, None))
    out.append(list(e))
    m = map(abs, pairs(n))
    for x in m:
        break
    out.append(list(m))
    return out


# the second ends first: zip keeps what the first gave in the result it
# reuses, past the first's frame, until the zip goes
def finalisers_second_ends(n):
    LOG.clear()
    for x, y in zip(held('r', n + 1), held('s', n)):
        pass
    del x, y
    return list(LOG)


def held(name, n):
    a = Noted(name + '-a')
    for i in range(n):
        yield Noted('%s%d' % (name, i))
    b = Noted(name + '-b')
    yield b


def finalisers(n):
    out = []
    for stop in range(-1, n + 1):
        LOG.clear()
        for x, y in zip(held('p', n), held('q', n + 1)):
            if x.name == 'p%d' % stop:
                break
        del x, y
        out.append((stop, list(LOG)))
    # the second ends first: what the first gave dies before map goes
    LOG.clear()
    for x in map(lambda x, y: (x.name, y.name), held('t', n + 1),
                 held('u', n)):
        pass
    out.append(list(LOG))
    LOG.clear()
    for k, x in enumerate(held('e', n)):
        pass
    del x
    out.append(list(LOG))
    LOG.clear()
    for x in map(id, held('m', n)):
        pass
    out.append(list(LOG))
    return out


FRAMES = []


def grabbing(n):
    for i in range(n):
        FRAMES.append(sys._getframe())
        yield i


def frames(n):
    FRAMES.clear()
    out = []
    for x, y in zip(grabbing(n), grabbing(n + 1)):
        out.append((x, y))
    for k, x in enumerate(grabbing(n)):
        out.append((k, x))
    out.append((len(FRAMES), [f.f_code.co_name for f in FRAMES],
                len(set(map(id, FRAMES)))))
    FRAMES.clear()
    return out


def tracing(events):
    def tracer(frame, event, arg):
        if frame.f_code.co_name in ('upto', 'pairs'):
            events.append((frame.f_code.co_name, event))
        return tracer
    return tracer


def traced(n):
    events = []
    out = []
    for k, x in enumerate(upto(n)):
        if k == 1:
            sys.settrace(tracing(events))
        out.append((k, x))
    sys.settrace(None)
    for x in map(abs, pairs(n)):
        if x == 1:
            sys.settrace(tracing(events))
        out.append(x)
    sys.settrace(None)
    out.append(events)
    return out


# the generator a zip leaves paused is closed as the zip goes
def traced_zip(n):
    events = []
    out = []
    for x, y in zip(upto(n), pairs(n)):
        if x == 1:
            sys.settrace(tracing(events))
        out.append((x, y))
    sys.settrace(None)
    out.append(events)
    return out


def leaves(node, path=None):
    if path is None:
        path = []
    path.append(node)
    if isinstance(node, list):
        for e in node:
            yield from leaves(e, path)
    else:
        yield node, len(path)
    path.pop()


def recursive(n):
    # each call steps the yield from chains again, through a zip or
    # enumerate, from compiled code
    tree = [[1, [2]], 3]
    for k in range(n):
        tree = [tree, k]
    out = [list(leaves(tree))]
    for i, (x, depth) in enumerate(leaves(tree)):
        out.append((i, x, depth))
    for t in zip(leaves(tree)):
        out.append(t)
    return out


def paused():
    yield 1


def close_traced():
    events = []

    def tracer(frame, event, arg):
        if frame.f_code is paused.__code__:
            events.append(event)
        return tracer
    g = paused()
    sys.settrace(tracer)
    try:
        next(g)
        del events[:]
        g.close()
    finally:
        sys.settrace(None)
    return events


# whether CPython's close of a paused generator, resumed while traced as
# traced_zip's is, is traced: some versions close one paused in no try
# block without running it, tracer or not; some ask the code's tools as
# they were when it last ran
CLOSE_TRACED = bool(close_traced())


def cleared_last_first():
    order = []

    class Kept:
        def __init__(self, name):
            self.name = name

        def __del__(self):
            order.append(self.name)

    def body():
        a = Kept('a')
        b = Kept('b')
        yield a, b

    g = body()
    next(g)
    del g
    return order == ['b', 'a']


# finalisers_second_ends: where a frame lets go of its locals last first,
# the item zip's standin took from the first iterator dies with the
# first's frame, before what that frame held
SECOND_ENDS = ({'xfail': "zip lets go of the first iterator's item when "
                         'the second ends, not when the zip goes'}
               if cleared_last_first() else {})


CASES = [
    ('values', [(0,), (1,), (4,)], {}),
    ('mixed', [(0,), (2,), (5,)], {}),
    ('raises', [(4,)], {}),
    ('after_break', [(4,)], {}),
    ('finalisers', [(3,)], {}),
    ('finalisers_second_ends', [(3,)], SECOND_ENDS),
    ('frames', [(3,)], {}),
    ('traced', [(3,)], {}),
    ('recursive', [(0,), (1,), (3,)], {}),
    ('traced_zip', [(3,)],
     {'xfail': 'a generator compiled into its loop, made real by tracing and '
               'dropped paused, is closed with no trace events, as after a '
               'break in a for loop over it'} if CLOSE_TRACED else {}),
]
