# A generator held compact by a compiled frame paused in a call, its step
# or another, is made real meanwhile by something reaching it through a
# frame: a walk out through f_back (sys._getframe, inspect.stack), a use
# of the holder's f_locals that makes it real, or gi_yieldfrom of the real
# generator that holds it, during the step or while that one is paused.
# The holder goes on with the real generator. Each at the holder's own
# level and at a level inlined in it.
import dis
import gc
import inspect
import sys


def names(f, levels=4):
    out = []
    while f is not None and len(out) < levels:
        out.append(f.f_code.co_name)
        f = f.f_back
    return out


def kinds(loc):
    # hash() makes a value the read gave real, which the holder then goes
    # on with
    return sorted([hash(v), v.__class__.__name__][1] for v in loc.values())


def walking(k, at, out):
    for i in range(k):
        if i == at:
            # out through f_back, reading each frame's locals
            f, seen = sys._getframe(), []
            while f is not None and len(seen) < out + 2:
                seen.append((f.f_code.co_name, len(f.f_locals)))
                f = f.f_back
            yield seen
        yield i


def stacked(k, at, out):
    for i in range(k):
        if i == at:
            yield [x.function for x in inspect.stack()[:out + 2]]
        yield i


def reading(k, at, out):
    for i in range(k):
        if i == at:
            # the holder's locals: the generator it holds made real
            yield kinds(sys._getframe(out).f_locals)
        yield i


def collected(k, at, out):
    for i in range(k):
        if i == at:
            # the gc functions that list objects make every block real
            gc.get_referrers(MARK)
            yield 'listed'
        yield i


MARK = object()
HOLDER = None


def yieldfrom_seen(k, at, out):
    for i in range(k):
        if i == at:
            inner = HOLDER.gi_yieldfrom
            yield (type(inner).__name__, getattr(inner, 'gi_running', None))
        yield i


def holder_yield_from(make, k, at):
    it = make(k, at, 1)
    yield from it
    yield 'end'


def holder_for(make, k, at):
    it = make(k, at, 1)
    for x in it:
        yield x
    yield 'end'


def step(it):
    return next(it, 'done')


def holder_inlined(make, k, at, out=1):
    # step is inlined: out=1 reads its locals, out=2 the holder's
    it = make(k, at, out)
    while True:
        x = step(it)
        if x == 'done':
            break
        yield x
    yield 'end'


def holder_function(make, k, at):
    got = []
    it = make(k, at, 1)
    for x in it:
        got.append(x)
    return got


def run(make, n):
    out = []
    for k in range(n):
        for holder in (holder_yield_from, holder_for, holder_inlined):
            got = []
            # the holder compact too, stepped by this loop
            for x in holder(make, k, k // 2):
                got.append(x)
            out.append(got)
        out.append(list(holder_inlined(make, k, k // 2, 2)))
        out.append(holder_function(make, k, k // 2))
    return out


def walked(n):
    return run(walking, n)


def stack_listed(n):
    return run(stacked, n)


def locals_read(n):
    return run(reading, n)


def listed_by_gc(n):
    return run(collected, n)


def yieldfrom_running(n):
    global HOLDER
    out = []
    for k in range(n):
        HOLDER = holder_yield_from(yieldfrom_seen, k, k // 2)
        out.append(list(HOLDER))
    HOLDER = None
    return out


def counting(k):
    for i in range(k):
        yield i


def yieldfrom_paused(n):
    out = []
    for k in range(2, n + 2):
        g = holder_yield_from(lambda k, at, out: counting(k), k, 0)
        got = [next(g)]
        # read while the parent is paused, holding its child
        inner = g.gi_yieldfrom
        got.append(type(inner).__name__)
        got.extend(g)
        out.append(got)
    return out


def yieldfrom_paused_stepped(n):
    out = []
    for k in range(2, n + 2):
        g = holder_yield_from(lambda k, at, out: counting(k), k, 0)
        got = [next(g)]
        inner = g.gi_yieldfrom
        # the child stepped on its own, then the parent goes on
        got.append(next(inner))
        got.extend(g)
        out.append(got)
    return out


def frame_locals_paused(n):
    def holder(k):
        it = counting(k)
        for x in it:
            yield x

    out = []
    for k in range(2, n + 2):
        g = holder(k)
        got = [next(g)]
        loc = g.gi_frame.f_locals
        got.append(sorted(v.__class__.__name__ for v in loc.values()))
        got.extend(g)
        out.append(got)
    return out


# where yield from starts with GET_ITER, inspect.stack() in its child, on
# the call that compiles the holder, lists only the child's frame
STACK_WHY = ('inspect.stack() in a generator stepped by a yield from, on '
             'the call that compiles its holder, lists only the '
             "generator's own frame")
STACK_LISTED = ({} if 'GET_YIELD_FROM_ITER' in dis.opmap
                else {'xfail': STACK_WHY})

CASES = [
    ('walked', [(3,), (10,)], {}),
    ('stack_listed', [(3,), (6,)], STACK_LISTED),
    ('locals_read', [(3,), (10,)], {}),
    ('listed_by_gc', [(3,), (5,)], {}),
    ('yieldfrom_running', [(3,), (12,)], {}),
    ('yieldfrom_paused', [(3,), (12,)], {}),
    ('yieldfrom_paused_stepped', [(3,), (12,)], {}),
    ('frame_locals_paused', [(3,), (12,)], {}),
]
