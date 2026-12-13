# A generator's frame, running or paused, as Python sees it: its locals
# live, f_back its resumer's while running and None while paused,
# sys._getframe inside the body, the same frame object at every pause,
# and a write to a paused generator's locals seen when it goes on, by
# ceval from then (frames.c, "Generators").
import ctypes
import sys

_locals_to_fast = getattr(ctypes.pythonapi, 'PyFrame_LocalsToFast', None)
if _locals_to_fast is not None:
    _locals_to_fast.argtypes = [ctypes.py_object, ctypes.c_int]
    _locals_to_fast.restype = None


def write_frames(f, name, v):
    # the frame's own write: the proxy's, or the dict's put back
    f.f_locals[name] = v
    if _locals_to_fast is not None:
        _locals_to_fast(f, 0)


def counter(n):
    total = 0
    for i in range(n):
        total += i
        yield total


def paused_locals_live(n):
    g = counter(n)
    out = []
    for v in g:
        loc = g.gi_frame.f_locals
        out.append((v, loc['i'], loc['total']))
    return out, g.gi_frame


def same_frame_each_pause(n):
    g = counter(n)
    next(g)
    f = g.gi_frame
    same = []
    for _ in g:
        same.append(g.gi_frame is f)
    return same


def paused_has_no_back(n):
    g = counter(n)
    next(g)
    return g.gi_frame.f_back is None, g.gi_frame.f_lineno > 0


def body_sees_itself(n):
    def body():
        for i in range(n):
            f = sys._getframe()
            yield f.f_code.co_name, f.f_locals['i'], f.f_back.f_code.co_name

    def resumer():
        return list(body())
    return resumer()


def back_is_resumer(n):
    def body():
        for i in range(n):
            yield sys._getframe(1).f_code.co_name

    def first():
        return next(g)

    def second():
        return next(g)
    g = body()
    return first(), second(), [next(g) for _ in range(n - 2)]


def written_while_paused(n):
    g = counter(n)
    out = [next(g)]
    write_frames(g.gi_frame, 'total', 1000)
    out.extend(g)
    return out


def written_twice(n):
    g = counter(n)
    out = [next(g)]
    write_frames(g.gi_frame, 'total', 1000)
    out.append(next(g))
    write_frames(g.gi_frame, 'total', -5)
    out.extend(g)
    return out


def sent_after_write(n):
    def echo():
        x = 0
        while True:
            got = yield x
            x += got
    g = echo()
    next(g)
    out = [g.send(1)]
    write_frames(g.gi_frame, 'x', 100)
    for k in range(n):
        out.append(g.send(k))
    return out


def thrown_after_write(n):
    def catcher():
        seen = 0
        while True:
            try:
                yield seen
            except ValueError:
                seen += 10
    g = catcher()
    next(g)
    write_frames(g.gi_frame, 'seen', n)
    return g.throw(ValueError), next(g), g.throw(ValueError)


def written_then_closed(n):
    def body():
        try:
            for i in range(n):
                yield i
        finally:
            LOG.append(i)
    g = body()
    next(g)
    write_frames(g.gi_frame, 'i', 77)
    g.close()
    out = LOG[:]
    del LOG[:]
    return out


LOG = []


def frame_kept_after_end(n):
    g = counter(n)
    next(g)
    f = g.gi_frame
    list(g)
    return g.gi_frame is None, f.f_locals.get('total')


def written_body(n):
    total = 0
    for i in range(n):
        write_frames(sys._getframe(), 'total', total + 100)
        yield total


def written_while_running(n):
    out = []
    for t in written_body(n):
        out.append(t)
    return out


def written_while_listed(n):
    return list(written_body(n))


FUSED_WHY = ('a generator body compiled into its consumer refuses the '
             "frame's hand-off: a write to its locals while it runs is lost")

CASES = [
    ('paused_locals_live', "[(4,)]", {}),
    ('same_frame_each_pause', "[(5,)]", {}),
    ('paused_has_no_back', "[(3,)]", {}),
    ('body_sees_itself', "[(3,)]", {}),
    ('back_is_resumer', "[(4,)]", {}),
    ('written_while_paused', "[(5,)]", {}),
    ('written_twice', "[(5,)]", {}),
    ('sent_after_write', "[(4,)]", {}),
    ('thrown_after_write', "[(3,)]", {}),
    ('written_then_closed', "[(3,)]", {}),
    ('frame_kept_after_end', "[(4,)]", {}),
    ('written_while_running', "[(3,)]", {'xfail': FUSED_WHY}),
    ('written_while_listed', "[(3,)]", {'xfail': FUSED_WHY}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, ENDED, IDENTITY
CASES = marked(CASES, {
    'frame_kept_after_end': ENDED,
    'same_frame_each_pause': IDENTITY,
})
