# A generator stepped by a for loop (a generator expression's consumer, or
# a loop over a generator function's call), which LeJIT compiles into the
# loop. What Python sees must be CPython's: values, the return value
# dropped, exceptions and tracebacks raised in the body (PEP 479's
# RuntimeError included), frames asked for in it, and the order objects
# die in when the generator ends, stops early or raises; the same for a
# step that goes round its loop without yielding, and for generators with
# several yields and with loops of their own, whose steps can end at a
# loop head, and for a generator's yield from of another, which is
# compiled into the loop too.
import inspect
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
        return ('raised', type(e).__name__, str(e), tb_names(e)[1:],
                type(e.__cause__).__name__)


def add(xs, b):
    for x in xs:
        yield x + b


def evens(xs):
    for x in xs:
        if x % 2 == 0:
            yield x * 10
    return 'done'


def loops(n):
    xs = list(range(n))
    t = 0
    for y in add(xs, 3):
        t += y
    out = [t, [y for y in evens(xs)]]
    s = 0
    for y in (x * 2 for x in xs):
        s += y
    out.append(s)
    out.append(sum(1 for x in xs if x > 1))
    out.append([list(x * 2 for x in xs), set(x % 3 for x in xs),
                tuple(x + 1 for x in xs), any(x > 1 for x in xs),
                all(x < n for x in xs)])
    # nested: the inner loop's generator, inside the outer's body
    out.append([[y for y in add(range(i), i)] for i in range(n)])
    # a break: the generator is dropped paused
    y = None
    for y in add(xs, 1):
        if y == 2:
            break
    out.append(y)
    return out


def raiser(x):
    if x == 2:
        raise KeyError(x)
    return x


def stops(xs):
    for x in xs:
        if x == 2:
            raise StopIteration
        yield x


def raises(n):
    xs = list(range(n))
    out = [run(lambda: [y for y in add(map(raiser, xs), 0)]),
           run(lambda: list(raiser(x) for x in xs)),
           run(lambda: [y for y in add(xs, None)]),
           run(lambda: any(1 // (x - 1) for x in xs)),
           # PEP 479: StopIteration raised in the body
           run(lambda: [y for y in stops(xs)])]

    def handled():
        try:
            for y in add(xs, None):
                pass
        except TypeError as e:
            return tb_names(e)
    out.append(handled())
    return out


def where(x):
    f = sys._getframe(1)
    return (f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
            f.f_back.f_code.co_name, x)


def framed(xs):
    for x in xs:
        yield where(x)


def frames(n):
    return [[y for y in framed(range(n))], list(where(x) for x in range(n))]


def kept(xs):
    a = Noted('a')
    for x in xs:
        b = Noted('b%d' % x)
        yield x
    LOG.append(('end', a.name))


def finalisers(n):
    out = []
    # to the end
    LOG.clear()
    for y in kept([Noted('i0'), Noted('i1')][:n] and range(n)):
        pass
    out.append(list(LOG))
    # dropped paused at its yield
    LOG.clear()
    for y in kept(range(n)):
        if y == 1:
            break
    out.append(list(LOG))
    LOG.clear()
    out.append(any(w.name == 'w0' for w in [Noted('w0'), Noted('w1')]))
    out.append(list(LOG))
    # ended by an exception
    LOG.clear()
    out.append(run(lambda: [y for y in kept(map(raiser, range(n)))]))
    out.append(list(LOG))
    return out


# the consumer's own frame, traceback and handlers, while the generator is
# paused in its loop
def consumer_side(n):
    out = []
    for y in add(range(n), 1):
        f = sys._getframe()
        out.append((f.f_code.co_name, sorted(f.f_locals)))
        try:
            raiser(y)
        except KeyError as e:
            out.append(('caught', tb_names(e)))
    try:
        for y in add(range(n), 1):
            raiser(y)
    except KeyError as e:
        out.append(('outside', tb_names(e)))
    out.append(run(lambda: [raiser(y) for y in add(range(n), 0)]))
    return out


# a body whose values are of many types, past what its sites promote
KINDS = [type('Kind%d' % i, (int,), {}) for i in range(40)]


def many_kinds(n):
    out = []
    for i, k in enumerate(KINDS):
        t = 0
        for y in add([k(i)] * n, 1):
            t += y
        out.append(t)
    return out


def traced(n):
    seen = []

    def tracer(frame, event, arg):
        if frame.f_code.co_name == 'add':
            seen.append(event)
        return tracer
    out = [y for y in add(range(n), 1)]
    old = sys.gettrace()
    sys.settrace(tracer)
    try:
        out.append([y for y in add(range(n), 2)])
    finally:
        sys.settrace(old)
    return out, seen


# frames of the body asked for while it runs, through a helper, kept
# across its steps: the generator's own frame, as in CPython
FRAMES = []


def grab(x):
    FRAMES.append(sys._getframe(1))
    return x


def grabbing(xs):
    for x in xs:
        yield grab(x) + 1


def place(f):
    return f.f_lineno - f.f_code.co_firstlineno


def kept_across_steps(n):
    FRAMES.clear()
    out = []
    for y in grabbing(range(n)):
        f = FRAMES[-1]
        out.append((y, f is FRAMES[0], place(f), sorted(f.f_locals.items()),
                    f.f_back is None, f.f_code.co_name))
    f = FRAMES[0]
    out.append((len(FRAMES), all(g is f for g in FRAMES), f.f_back is None))
    FRAMES.clear()
    # a generator expression's
    ys = [y for y in (grab(x) * 2 for x in range(n))]
    out.append((ys, all(g is FRAMES[0] for g in FRAMES),
                FRAMES[0].f_code.co_name))
    FRAMES.clear()
    return out


def current(xs):
    for x in xs:
        yield inspect.currentframe(), x


def generator_seen(f):
    """the generator whose frame f is, by f_generator where frames have
    it, else among f's referrers"""
    if hasattr(f, 'f_generator'):
        g = f.f_generator
    else:
        import gc
        gens = [r for r in gc.get_referrers(f) if inspect.isgenerator(r)]
        g = gens[0] if len(gens) == 1 else None
    if g is None:
        return None
    return (g.gi_frame is f, g.gi_running, g.__name__, g.__qualname__,
            inspect.getgeneratorstate(g))


def running_seen(x):
    return generator_seen(sys._getframe(1)), x


def asks_running(xs):
    for x in xs:
        yield running_seen(x)


def via_inspect(n):
    out = []
    first = None
    for f, x in current(range(n)):
        if first is None:
            first = f
        out.append((x, f is first, f.f_code.co_name, place(f),
                     f.f_locals.get('x'), generator_seen(f)))
    out.append([y for y in asks_running(range(n))])
    return out


def holding(xs):
    a = Noted('a')
    for x in xs:
        b = Noted('b%d' % x)
        yield grab(x)


def keeps_alive(n):
    out = []
    LOG.clear()
    FRAMES.clear()
    for y in holding(range(n)):
        out.append((y, sorted(FRAMES[-1].f_locals), list(LOG)))
    out.append(list(LOG))
    del FRAMES[:]
    out.append(list(LOG))
    # dropped paused, its frame held
    LOG.clear()
    for y in holding(range(n)):
        if y == 1:
            break
    out.append(list(LOG))
    f = FRAMES[-1]
    FRAMES.clear()
    out.append((sorted(f.f_locals), f.f_back is None, list(LOG)))
    del f
    out.append(list(LOG))
    return out


def grab_raise(xs):
    for x in xs:
        yield 1 // (grab(x) - 1)


def frame_then_raise(n):
    FRAMES.clear()
    out = []
    try:
        for y in grab_raise(range(n)):
            out.append(y)
    except ZeroDivisionError as e:
        tb = e.__traceback__
        while tb.tb_next is not None:
            tb = tb.tb_next
        out.append((tb_names(e), tb.tb_frame is FRAMES[-1],
                    all(g is FRAMES[0] for g in FRAMES)))
    f = FRAMES[0]
    out.append((f.f_back is None, place(f)))
    FRAMES.clear()
    return out


# tracing started in the loop's body, as pdb.set_trace() starts it
def trace_in_body(n):
    seen = []

    def tracer(frame, event, arg):
        if frame.f_code.co_name in ('add', 'trace_in_body'):
            seen.append((frame.f_code.co_name, event, place(frame)))
        return tracer
    old = sys.gettrace()
    out = []
    try:
        for y in add(range(n), 1):
            if y == 2:
                sys.settrace(tracer)
                sys._getframe().f_trace = tracer
            out.append(y)
    finally:
        sys.settrace(old)
    return out, seen


# a step that goes round its loop without yielding (a filter, a continue)
def odd_only(xs):
    for x in xs:
        if x % 2 == 0:
            continue
        yield x


def countdown(n):
    while n > 0:
        n -= 1
        if n % 3:
            continue
        yield n


def filtered(n):
    xs = list(range(n))
    out = [[y for y in odd_only(xs)], [y for y in countdown(n)],
           list(x for x in xs if x > 2), set(x % 3 for x in xs if x),
           tuple(x for x in xs if x % 2 if x > 1),
           any(x > n for x in xs if x), all(x < 3 for x in xs if x < 2),
           sum(x for x in xs if x % 3 == 0)]
    t = 0
    for y in (x * 2 for x in xs if x != 1):
        t += y
    out.append(t)
    # none passes, and all but the last
    out.append([y for y in (x for x in xs if x > n)])
    out.append([y for y in (x for x in xs if x == n - 1)])
    # a break after some went round
    y = None
    for y in odd_only(xs):
        if y > 2:
            break
    out.append(y)
    return out


def filter_raises(n):
    xs = list(range(n))
    return [run(lambda: [y for y in (x for x in xs if raiser(x) > 0)]),
            run(lambda: [y for y in odd_only(map(raiser, xs))]),
            run(lambda: list(x for x in xs if 1 // (x - 3)))]


def filter_frames(n):
    FRAMES.clear()
    out = [y for y in (x for x in range(n) if grab(x) % 2)]
    out.append((len(FRAMES), all(g is FRAMES[0] for g in FRAMES),
                FRAMES[0].f_code.co_name, FRAMES[0].f_back is None))
    FRAMES.clear()
    out.append([y for y in (x for x in range(n) if where(x)[3] > 0)])
    return out


def filter_finalisers(n):
    out = []
    LOG.clear()
    items = [Noted('n%d' % i) for i in range(n)]
    out.append([y.name for y in (w for w in items if w.name != 'n1')])
    del items
    out.append(list(LOG))
    LOG.clear()
    for y in (w for w in [Noted('m%d' % i) for i in range(n)]
              if w.name > 'm0'):
        break
    out.append(list(LOG))
    del y
    out.append(list(LOG))
    return out


def filter_kinds(n):
    out = []
    for i, k in enumerate(KINDS):
        out.append(sum(1 for x in [k(i), k(i + 1)] * n if x % 2))
        out.append([y for y in odd_only([k(i)] * n)])
    return out


def filter_traced(n):
    seen = []

    def tracer(frame, event, arg):
        if frame.f_code.co_name in ('odd_only', 'filter_traced'):
            seen.append((frame.f_code.co_name, event, place(frame)))
        return tracer
    old = sys.gettrace()
    out = []
    try:
        for y in odd_only(range(n)):
            if y == 3:
                sys.settrace(tracer)
                sys._getframe().f_trace = tracer
            out.append(y)
    finally:
        sys.settrace(old)
    return out, seen


# several yields, and loops in the body: a step can end at a yield or at
# a loop head it comes back to, and the consumer's loop steps it again
def pairs(xs):
    for x in xs:
        yield x
        yield -x
    return 'done'


def evens_while(n):
    i = 0
    while i < n:
        if i % 2 == 0:
            yield i
        i += 1


def triangle(n):
    for i in range(n):
        for j in range(i):
            yield i * 10 + j


def summed(rows):
    for row in rows:
        t = 0
        for x in row:
            t += x
        yield t


# loops inside a step: one with no yield, and a callee's, inlined in the
# generator's level, one of which reads its caller's locals
def summed(k, seen):
    t = 0
    for q in range(k):
        t += q
    if seen is not None:
        seen.append(sorted(sys._getframe(1).f_locals))
    return t


def inner_loops_gen(n, seen):
    i = 0
    while i < n:
        j = 0
        while j < i % 4:
            j += 1
        if i % 2:
            yield summed(i % 5, seen if i == 3 else None) + j
        i += 1


def inner_loops(n):
    seen = []
    out = [y for y in inner_loops_gen(n, seen)]
    t = 0
    for y in inner_loops_gen(n, None):
        t += y
    return out, t, seen


def several(n):
    xs = list(range(n))
    out = [[y for y in pairs(xs)], [y for y in evens_while(n)],
           [y for y in triangle(n)], [y for y in summed([xs] * n)]]
    t = 0
    for y in pairs(xs):
        for z in pairs(xs):
            t += y * z
    out.append(t)
    # a break at each yield, and in the inner loop
    for stop in (0, 1, -1):
        y = None
        for y in pairs(xs):
            if y == stop:
                break
        out.append(y)
    y = None
    for y in triangle(n):
        if y == 21:
            break
    out.append(y)
    return out


def held_pairs(n):
    for i in range(n):
        b = Noted(i)
        yield i
        yield -i


def held_loop(n):
    a = Noted('a')
    i = 0
    while i < n:
        if i % 2:
            yield i
        b = Noted(i)
        i += 1


def several_finalisers(n):
    out = []
    for stop in range(-n, n):
        LOG.clear()
        for y in held_pairs(n):
            if y == stop:
                break
        out.append((stop, list(LOG)))
    LOG.clear()
    for y in held_pairs(n):
        pass
    out.append(list(LOG))
    for stop in range(n):
        LOG.clear()
        for y in held_loop(n):
            if y == stop:
                break
        out.append((stop, list(LOG)))
    LOG.clear()
    for y in held_loop(n):
        pass
    out.append(list(LOG))
    return out


def raise_second(xs):
    for x in xs:
        yield x
        yield raiser(x)


def stop_in_loop(n):
    i = 0
    while True:
        i += 1
        if i > n:
            raise StopIteration(i)
        if i % 2:
            yield i


def several_raises(n):
    xs = list(range(n))
    return [run(lambda: [y for y in raise_second(xs)]),
            run(lambda: [y for y in stop_in_loop(n)])]


def grab_while(n):
    i = 0
    while i < n:
        if grab(i) % 3 == 0:
            yield i
        i += 1


def several_frames(n):
    FRAMES.clear()
    out = [y for y in grab_while(n)]
    out.append((len(FRAMES), all(g is FRAMES[0] for g in FRAMES),
                FRAMES[0].f_code.co_name, FRAMES[0].f_back is None,
                sorted(FRAMES[0].f_locals)))
    FRAMES.clear()
    return out


def several_traced(n):
    seen = []

    def tracer(frame, event, arg):
        if frame.f_code.co_name in ('triangle', 'several_traced'):
            seen.append((frame.f_code.co_name, event, place(frame)))
        return tracer
    old = sys.gettrace()
    out = []
    try:
        for y in triangle(n):
            if y == 21:
                sys.settrace(tracer)
                sys._getframe().f_trace = tracer
            out.append(y)
    finally:
        sys.settrace(old)
    return out, seen


def counted(n):
    i = 0
    while i < n:
        yield i
        i += 1
    return n * 10


def delegating(n):
    r = yield from counted(n)
    yield r
    r = yield from counted(2)
    yield r + 1


def delegating_deep(n):
    yield from delegating(n)
    yield from [7, 8]
    yield -1


def returns_at_once():
    return 5
    yield


def delegating_each(n):
    for k in range(n):
        r = yield from counted(k)
        yield r
        yield (yield from returns_at_once())


def delegated(n):
    return [[y for y in delegating(k)] for k in range(n)] + [
        [y for y in delegating_deep(n)], [y for y in delegating_each(n)]]


def delegating_raise(xs):
    yield from raise_second(xs)


def delegated_raises(n):
    xs = list(range(n))
    return [run(lambda: [y for y in delegating_raise(xs)])]


def held_delegate(n):
    a = Noted('outer')
    yield from held_pairs(n)
    b = Noted('after')
    yield 99


def delegated_finalisers(n):
    out = []
    for stop in list(range(-n, n)) + [99]:
        LOG.clear()
        for y in held_delegate(n):
            if y == stop:
                break
        out.append((stop, list(LOG)))
    LOG.clear()
    for y in held_delegate(n):
        pass
    out.append(list(LOG))
    return out


def grab_delegate(n):
    yield from grab_while(n)
    yield len(FRAMES)


def delegated_frames(n):
    FRAMES.clear()
    out = [y for y in grab_delegate(n)]
    out.append((len(FRAMES), all(g is FRAMES[0] for g in FRAMES),
                FRAMES[0].f_code.co_name, FRAMES[0].f_back is None,
                sorted(FRAMES[0].f_locals)))
    FRAMES.clear()
    return out


# a generator given a list, a tuple or an iterator holding instances made
# in the loop: they are the objects CPython has, freed when it frees them;
# the list is the one the caller still holds, so items added before the
# generator gets to them are seen; a tuple is the same object everywhere
class Held:
    def __init__(self, a, log):
        self.a = a
        self.log = log

    def __del__(self):
        self.log.append(('del', self.a))


def over(xs):
    for x in xs:
        yield x


def passed_on(t):
    yield t
    yield t[0]


def holds_instances(n):
    out = []
    log = []
    for i in range(n):
        x = Held(i, log)
        for a in (y.a for y in [x]):
            out.append(a)
        for y in (y for y in (x, Held(-i, log))):
            out.append((y.a, y is x))
        for a in over([x]):
            out.append(a is x)
        for _ in (1 for y in [x, x]):
            out.append(len(log))
        xs = [x]
        g = over(xs)
        xs.append(Held(i + 100, log))
        for y in g:
            out.append(y.a)
        t = (x, i)
        for v in passed_on(t):
            out.append(v is t or v is x)
        it = iter([x, Held(i + 200, log)])
        for y in (y for y in it):
            out.append(y.a)
        out.append(list(log))
        del x, xs, g, t, it, y, v
        out.append(list(log))
        log.clear()
    return out


def holds_instances_stepped(n):
    out = []
    log = []
    for i in range(n):
        x = Held(i, log)
        g = (y for y in [x])
        out.append(next(g) is x)
        out.append(sum(y.a for y in (x, x)))
        h = over([x])
        out.append(sorted(h.gi_frame.f_locals))
        out.append(next(h).a)
        del g, h, x
        out.append(list(log))
        log.clear()
    return out


GEN_SNAPSHOT_WHY = (
    'A frame of a generator compiled into its loop is a snapshot '
    'owned by no generator (accepted, Tony 9 Dec 2026)')


def _comprehensions_inlined():
    # a comprehension runs in its function's own frame (PEP 709), not in a
    # function of its own, so what it calls is inlined in that frame
    code = (lambda: [x for x in ()]).__code__
    return not any(hasattr(c, 'co_code') for c in code.co_consts)


COMPREHENSIONS_INLINED = _comprehensions_inlined()

CASES = [
    ('loops', [(0,), (1,), (4,)], {}),
    ('raises', [(4,)], {}),
    ('frames', [(2,)], {}),
    ('finalisers', [(2,)], {}),
    ('consumer_side', [(4,)], {}),
    ('many_kinds', [(3,)], {}),
    ('traced', [(3,)], {}),
    ('kept_across_steps', [(3,)], {'xfail': GEN_SNAPSHOT_WHY}),
    ('via_inspect', [(3,)],
     {'xfail': GEN_SNAPSHOT_WHY,
      'freed': 'where frames have no f_generator it is found with '
               'gc.get_referrers(), which makes real the blocks this frame '
               'holds and hands the frame to ceval, its code then unused'}),
    ('keeps_alive', [(3,)], {'xfail': GEN_SNAPSHOT_WHY}),
    ('frame_then_raise', [(3,)], {'xfail': GEN_SNAPSHOT_WHY}),
    ('trace_in_body', [(4,)], {}),
    ('filtered', [(0,), (1,), (7,)], {}),
    ('filter_raises', [(5,)], {}),
    ('filter_frames', [(4,)],
     {'xfail': GEN_SNAPSHOT_WHY} if COMPREHENSIONS_INLINED else {}),
    ('filter_finalisers', [(3,)], {}),
    ('filter_kinds', [(3,)], {}),
    ('filter_traced', [(7,)], {}),
    ('inner_loops', [(0,), (1,), (9,)], {}),
    ('several', [(0,), (1,), (5,)], {}),
    ('several_finalisers', [(4,)], {}),
    ('several_raises', [(4,)], {}),
    ('several_frames', [(7,)],
     {'xfail': GEN_SNAPSHOT_WHY} if COMPREHENSIONS_INLINED else {}),
    ('several_traced', [(5,)], {}),
    ('delegated', [(0,), (1,), (4,)], {}),
    ('delegated_raises', [(4,)], {}),
    ('delegated_finalisers', [(3,)], {}),
    ('delegated_frames', [(7,)],
     {'xfail': GEN_SNAPSHOT_WHY} if COMPREHENSIONS_INLINED else {}),
    ('holds_instances', [(0,), (1,), (4,)], {}),
    ('holds_instances_stepped', [(3,)], {}),
]
