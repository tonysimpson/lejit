# A paused generator's body handed to ceval (a tool turned on) at a yield
# ceval can't go on from as it stands (frames.c:gen_hand_off): paused
# inside a for loop over a generator compiled into the body, inside an
# exception handler, or in a yield from of a generator compiled into the
# body. Its next resume goes on in code compiled again from the yield,
# which hands the body to ceval at the first instruction where it can, so
# the tool sees its events from there on as CPython gives them.
import sys


def watch(*fns):
    """a tracer recording (event, name, line) for frames of 'fns'"""
    codes = {f.__code__ for f in fns}
    events = []

    def tracer(frame, event, arg):
        co = frame.f_code
        if co in codes:
            events.append((event, co.co_name,
                           frame.f_lineno - co.co_firstlineno))
        return tracer
    return events, tracer


def inner(n):
    for i in range(n):
        yield i


def over_inner(n):
    for x in inner(n):
        yield x * 2
    yield -1


def in_handler(n):
    for i in range(n):
        try:
            raise KeyError(i)
        except KeyError:
            yield i
            i += 10
        yield i


def delegates(n):
    yield 100
    r = yield from inner(n)
    yield r


def stepped(make, n, after):
    """the generator stepped 'after' times, then traced to its end"""
    g = make(n)
    out = [next(g) for _ in range(after)]
    events, tracer = watch(make, inner)
    sys.settrace(tracer)
    try:
        for v in g:
            out.append(v)
    finally:
        sys.settrace(None)
    return out, events


def paused_over_inner(n):
    return stepped(over_inner, n, 2)


def paused_in_handler(n):
    return stepped(in_handler, n, 1)


def paused_in_yield_from(n):
    return stepped(delegates, n, 2)


def locals_written(n):
    """a paused body's locals written, then the body handed off as above"""
    g = over_inner(n)
    out = [next(g), next(g)]
    g.gi_frame.f_locals['x'] = 50
    sys.settrace(watch(over_inner)[1])
    try:
        out.extend(g)
    finally:
        sys.settrace(None)
    return out


OVER_INNER_WHY = (
    'a generator compiled into a paused body on its stack is made real only '
    'by compiled code: the body is handed to ceval at the first instruction '
    'after its resume, and the resume\'s call event and its line are missed')

CASES = [
    ('paused_over_inner', [(4,)], {'xfail': OVER_INNER_WHY}),
    ('paused_in_handler', [(3,)], {}),
    ('paused_in_yield_from', [(3,)], {}),
    ('locals_written', [(4,)], {}),
]
