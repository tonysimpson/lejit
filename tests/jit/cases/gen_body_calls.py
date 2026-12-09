# Calls inlined into the body of a generator that LeJIT compiles into its
# consumer's loop. What Python sees must be CPython's: an exception raised
# in the callee, caught in the body or not, with its traceback; frames
# asked for in the callee (its f_back is the generator's frame, whose
# f_back is the consumer's), and their locals; tracing and profiling
# events; a gc collection in the callee; the generator made real while
# the callee runs, seen running; callees that are generators or that the
# body yields from; and recursion through the body and through the
# callee.
import gc
import sys

FRAMES = []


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


def half(x):
    if x == 3:
        raise ValueError(x)
    return x // 2


def halves(xs):
    for x in xs:
        yield half(x)


def caught_halves(xs):
    for x in xs:
        try:
            v = half(x)
        except ValueError as e:
            v = tb_names(e)
        yield v


def caught_after(xs):
    for x in xs:
        try:
            v = plus(x) // (x - 1)
        except ZeroDivisionError as e:
            v = tb_names(e)
        yield v


def loop_after_delegate(xs):
    for x in xs:
        for k in range(x):
            r = yield from delegated_to(k)
            if k > 1:
                break
        try:
            v = 1 // (x - 2)
        except ZeroDivisionError:
            v = 'caught'
        yield v


def raises(n):
    xs = list(range(n))
    out = [run(lambda: [y for y in halves(xs)]),
           run(lambda: list(halves(xs))),
           run(lambda: sum(half(x) for x in xs)),
           [y for y in caught_halves(xs)],
           [y for y in caught_after(xs)],
           [y for y in loop_after_delegate(xs)]]

    def handled():
        t = 0
        try:
            for y in halves(xs):
                t += y
        except ValueError as e:
            return t, tb_names(e)
    out.append(handled())
    return out


def place(f):
    return (f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno)


def where(x):
    f = sys._getframe()
    return (place(f), place(f.f_back), place(f.f_back.f_back), x)


def looked(xs):
    for x in xs:
        yield where(x)


def keep(x):
    FRAMES.append(sys._getframe())
    return x + 1


def kept(xs):
    a = 'a'
    for x in xs:
        b = x * 10
        yield keep(x)


def peek(x):
    loc = sys._getframe(1).f_locals
    return (x, sorted(loc), loc.get('b'))


def peeked(xs):
    for x in xs:
        b = x * 3
        yield peek(x)


def frames(n):
    out = [[y for y in looked(range(n))],
           list(where(x) for x in range(n)),
           [y for y in peeked(range(n))]]
    FRAMES.clear()
    out.append([y for y in kept(range(n))])
    # a kept frame's line once its call has returned isn't CPython's
    out.append([(f.f_code.co_name, place(f.f_back), sorted(f.f_back.f_locals),
                 f.f_back.f_back is None) for f in FRAMES])
    FRAMES.clear()
    return out


def plus(x):
    return x + 1


def plussed(xs):
    for x in xs:
        yield plus(x)


def traced(n):
    seen = []

    def tracer(frame, event, arg):
        if frame.f_code.co_name in ('plus', 'plussed'):
            seen.append((frame.f_code.co_name, event, place(frame)))
        return tracer
    old = sys.gettrace()
    out = []
    try:
        for y in plussed(range(n)):
            if y == 2:
                sys.settrace(tracer)
                sys._getframe().f_trace = tracer
            out.append(y)
    finally:
        sys.settrace(old)
    out.append([y for y in plussed(range(n))])
    return out, seen


def start_trace(x, tracer):
    sys.settrace(tracer)
    return x * 2


def trace_starters(xs, tracer):
    for x in xs:
        yield start_trace(x, tracer if x == 1 else sys.gettrace())


def trace_in_callee(n):
    seen = []

    def tracer(frame, event, arg):
        if frame.f_code.co_name in ('start_trace', 'trace_starters'):
            seen.append((frame.f_code.co_name, event, place(frame)))
        return tracer
    old = sys.gettrace()
    try:
        out = [y for y in trace_starters(range(n), tracer)]
    finally:
        sys.settrace(old)
    return out, seen


def profiled(n):
    seen = []

    def profiler(frame, event, arg):
        if frame.f_code.co_name in ('plus', 'plussed'):
            seen.append((frame.f_code.co_name, event))
    old = sys.getprofile()
    out = []
    try:
        for y in plussed(range(n)):
            if y == 2:
                sys.setprofile(profiler)
            out.append(y)
    finally:
        sys.setprofile(old)
    return out, seen


class Cyclic:
    def __init__(self):
        self.me = self


def collect(x):
    gc.collect()
    return x


def collected(xs):
    for x in xs:
        c = Cyclic()
        yield collect(x)


def collects(n):
    return [y for y in collected(range(n))]


def check_running(f, x):
    gens = [g for g in gc.get_referrers(f)
            if type(g).__name__ == 'generator' and g.gi_frame is f]
    if len(gens) != 1:
        return (x, len(gens))
    g = gens[0]
    try:
        next(g)
    except ValueError as e:
        err = str(e)
    return (x, g.gi_running, g.gi_code.co_name, err)


def running(x):
    return check_running(sys._getframe(1), x)


def made_real(xs):
    for x in xs:
        yield running(x)


def realised(n):
    return [y for y in made_real(range(n))]


def gen_callee(x):
    yield x
    yield -x


def listed(x):
    return list(gen_callee(x)), sum(y * y for y in range(x))


def squares_raise(x):
    return sum(1 // (y - 2) for y in range(x))


def calls_generators(xs):
    for x in xs:
        yield list(gen_callee(x))
        for y in gen_callee(x):
            yield plus(y)
        yield listed(x)
        try:
            v = squares_raise(x)
        except ZeroDivisionError as e:
            v = tb_names(e)
        yield v


def delegated_to(x):
    yield plus(x)
    yield half(x)


def delegates(xs):
    for x in xs:
        yield from delegated_to(x)
        yield plus(-x)


def generators(n):
    xs = list(range(n))
    return [[y for y in calls_generators(xs)],
            run(lambda: [y for y in delegates(xs)])]


def total(n):
    return sum(counted(n - 1)) if n else 0


def counted(n):
    for i in range(n + 1):
        yield total(i)


def depth(n):
    return depth(n - 1) + 1 if n else 0


def deep(xs):
    for x in xs:
        yield depth(x)


def deep_forever(xs):
    for x in xs:
        yield depth(10 ** 6)


def recursion(n):
    return [[y for y in counted(n)], [y for y in deep(range(n))],
            run(lambda: [y for y in deep_forever(range(n))])[:2]]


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
    ('raises', [(5,)], {}),
    ('frames', [(3,)], {'xfail': GEN_SNAPSHOT_WHY}),
    ('traced', [(4,)], {}),
    ('trace_in_callee', [(3,)], {}),
    ('profiled', [(4,)], {}),
    ('collects', [(3,)], {}),
    ('realised', [(3,)],
     {'xfail': GEN_SNAPSHOT_WHY} if COMPREHENSIONS_INLINED else {}),
    ('generators', [(4,)], {}),
    ('recursion', [(4,)], {}),
]

