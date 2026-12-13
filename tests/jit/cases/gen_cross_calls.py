# A generator not yet started, passed to a compiled call that isn't inlined:
# the callee runs it, all of it or part, ends it, closes it, throws into it
# or passes it on, and the caller resumes or drops what is left. What Python
# sees must be CPython's: values, exceptions, finalisers, frames, gi_running,
# gc.get_referrers() and tracers turned on while it runs.
import dis, gc, sys
from not_inlined import not_inlined

LOG = []


class Noted:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append(('del', self.name))


def gen(n):
    for i in range(n):
        yield i * 3


def logged(n, name):
    held = Noted(name)
    try:
        for i in range(n):
            yield i
    finally:
        LOG.append(('finally', name, held.name))


def raising(n, at):
    for i in range(n):
        if i == at:
            raise ValueError('at %d' % i)
        yield i


def run(f):
    try:
        return f()
    except Exception as e:
        return ('raised', type(e).__name__, str(e))


@not_inlined
def consume(it):
    t = 0
    for x in it:
        t += x
    return t


@not_inlined
def take(it, k):
    out = []
    for x in it:
        if len(out) == k:
            break
        out.append(x)
    return out


@not_inlined
def by_next(it, k):
    return [next(it, None) for _ in range(k)]


@not_inlined
def passed_on(it):
    return consume(it) + 1


@not_inlined
def took_then_passed(it):
    first = take(it, 1)
    return first, consume(it)


def consumed(n):
    return [consume(gen(n)), consume(gen(0)), consume(x + 1 for x in gen(n))]


def partly(n):
    # the callee breaks: the caller drops it, or goes on with it
    del LOG[:]
    out = [take(gen(n), 2), take(logged(n, 'a'), 1), list(LOG)]
    del LOG[:]
    g = logged(n, 'b')
    out.append((take(g, 2), list(LOG), list(g), list(LOG)))
    del g
    out.append(list(LOG))
    del LOG[:]
    out.append((by_next(logged(n, 'c'), 2), list(LOG)))
    del LOG[:]
    return out


def passed_again(n):
    return [passed_on(gen(n)), took_then_passed(gen(n)),
            took_then_passed(logged(n, 'd')), consume(gen(n)) + consume(gen(n))]


@not_inlined
def catching(it):
    out = []
    try:
        for x in it:
            out.append(x)
    except ValueError as e:
        out.append(str(e))
    return out


def exceptions(n):
    return [catching(raising(n, 2)), run(lambda: consume(raising(n, 1))),
            catching(raising(n, n + 1)), run(lambda: take(raising(n, 0), 3))]


@not_inlined
def closing(it):
    a = next(it)
    it.close()
    return a, list(it), it.gi_frame is None


@not_inlined
def throwing(it):
    a = next(it)
    try:
        it.throw(KeyError('k'))
    except KeyError as e:
        return a, 'thrown', str(e), list(it)
    return a, 'kept'


def catches(n):
    try:
        yield 1
    except KeyError:
        yield 'caught'
    yield n


@not_inlined
def throw_at_start(it):
    try:
        it.throw(KeyError('early'))
    except KeyError as e:
        return 'early', str(e), list(it)


def close_throw(n):
    del LOG[:]
    out = [closing(logged(n, 'e')), list(LOG)]
    del LOG[:]
    out += [throwing(gen(n)), throwing(catches(n)), throw_at_start(gen(n)),
            throw_at_start(logged(n, 'f')), list(LOG)]
    del LOG[:]
    return out


KEPT = []


def held_elsewhere(n):
    # the caller, or a list, holds it too: what the callee does to it shows
    out = []
    g = gen(n)
    out.append((take(g, 1), list(g)))
    g = gen(n)
    KEPT.append(g)
    out.append((take(gen(n), 1), take(KEPT[-1], 2), list(g)))
    del KEPT[:]
    g = gen(n)
    pair = (g, g)
    out.append((consume(pair[0]), list(pair[1])))
    return out


def framed(n):
    # the body looks at its caller's frame, its own and its generator
    for i in range(n):
        f = sys._getframe()
        back = f.f_back
        g = getattr(f, 'f_generator', None)
        yield (i, back.f_code.co_name, sorted(back.f_locals),
               g is None or g.gi_running)


@not_inlined
def framed_loop(it):
    out = []
    for x in it:
        out.append(x)
    return out


class Held:
    pass


def referred(n):
    held = Held()
    for i in range(n):
        yield sorted(type(r).__name__ for r in gc.get_referrers(held)
                     if type(r).__name__ != 'list')


def running_holds():
    held = Held()
    yield gc.get_referrers(held)


# whether CPython's gc finds a running generator, or its frame, holding its
# locals: some versions don't traverse a running frame
RUNNING_FOUND = bool(next(running_holds()))


def frames(n):
    return framed_loop(framed(n))


def referrers(n):
    return framed_loop(referred(n))


EVENTS = []


def tracer(frame, event, arg):
    if frame.f_code.co_name in ('traced', 'framed_loop'):
        EVENTS.append((frame.f_code.co_name, event))
    return tracer


def traced(n):
    for i in range(n):
        if i == 1:
            sys.settrace(tracer)
        yield i
    sys.settrace(None)


def tracing(n):
    del EVENTS[:]
    try:
        out = framed_loop(traced(n))
    finally:
        sys.settrace(None)
    out = (out, list(EVENTS))
    del EVENTS[:]
    return out


MON = getattr(sys, 'monitoring', None)


def monitored(n):
    E = MON.events
    for i in range(n):
        if i == 1:
            MON.use_tool_id(4, 'gen_cross_calls')
            MON.register_callback(
                4, E.PY_YIELD,
                lambda code, off, val: EVENTS.append((code.co_name, val)))
            MON.set_events(4, E.PY_YIELD)
        yield i


def monitoring(n):
    del EVENTS[:]
    try:
        out = framed_loop(monitored(n))
    finally:
        MON.set_events(4, 0)
        MON.register_callback(4, MON.events.PY_YIELD, None)
        MON.free_tool_id(4)
    out = (out, list(EVENTS))
    del EVENTS[:]
    return out


def sent_in():
    g = yield 0
    try:
        yield next(g)
    except ValueError as e:
        yield str(e)


@not_inlined
def send_self(it):
    first = next(it)
    return first, it.send(it), list(it)


def sent_itself(n):
    return [send_self(sent_in()) for _ in range(n)]


def builtins_given(n):
    return [sum(gen(n)), max(gen(n)) if n else 0, min(gen(n)) if n else 0,
            sorted(gen(n)), any(gen(n)), all(gen(n)), list(gen(n)),
            sum(gen(n), 5), sorted(gen(n), reverse=True),
            max(gen(n), default=-1), any(x > 100 for x in gen(n))]


# a generator compiled into the callee's loop, the parameter that held it
# dead there: no object for a read of the callee's frame to find, or for
# gc.get_referrers() to find holding the body's locals
INLINE_WHY = ('a generator compiled into its consumer\'s loop has no '
              'generator object for a frame read or gc.get_referrers() to find')
SENT_WHY = ('a compact generator sent itself and stepped by its body '
            'crashes where generators start with RETURN_GENERATOR')
MON_WHY = 'a tool turned on from a running generator body misses its events'

CASES = [
    ('consumed', [(0,), (5,)], {}),
    ('partly', [(4,)], {}),
    ('passed_again', [(0,), (4,)], {}),
    ('exceptions', [(4,)], {}),
    ('close_throw', [(3,)], {}),
    ('held_elsewhere', [(3,)], {}),
    ('frames', [(3,)], {'xfail': INLINE_WHY}),
    ('referrers', [(3,)], {'xfail': INLINE_WHY} if RUNNING_FOUND else {}),
    ('tracing', [(3,)], {}),
    ('sent_itself', [(2,)],
     {'xfail': SENT_WHY} if 'RETURN_GENERATOR' in dis.opmap else {}),
    ('builtins_given', [(0,), (5,)], {}),
]
if MON is not None:
    CASES.append(('monitoring', [(3,)], {'xfail': MON_WHY}))
