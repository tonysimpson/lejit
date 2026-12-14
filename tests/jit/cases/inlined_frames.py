# A small body inlined into its compiled caller, seen from what it calls:
# the inlined frame's line, its own and its caller's locals, and the frame
# itself, one object for the call, which goes on with what was set on it,
# must be CPython's.
import sys
from not_inlined import not_inlined


def where_called(x):
    # run by map, from C: the frames out of it. The locals as text: a
    # compiled frame's virtual and compact values are proxies, which refuse
    # to be read once the frame has moved on.
    f = sys._getframe(1)
    back = f.f_back
    return (x, f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
            back.f_code.co_name,
            sorted((k, repr(v)) for k, v in back.f_locals.items()
                   if not callable(v)))


def through_c(f, a, m):                # inlined: no loop, join or global
    b = a + 1
    return [*m(f, (a, b))]


def caller(n):
    out = {}
    for i in range(n):
        s = 's%d' % i
        t = i * 2.5
        out[i] = through_c(where_called, i, map)
    return out, s, t


class Seen:
    @property
    def place(self):
        f = sys._getframe(1)
        return (f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
                sorted(k for k in f.f_back.f_locals))


def read_place(o, k):                  # inlined; the property runs in C's call
    j = k * 3
    return j, o.place


def property_caller(n):
    o = Seen()
    out = {}
    for i in range(n):
        w = -i
        out[i] = read_place(o, i)
    return out, w


def start_tracing(tf):
    sys.settrace(tf)
    sys._getframe(1).f_trace = tf      # the inlined frame's


def traced_inline(tf, start):          # inlined: sets nothing itself
    start(tf)
    start = None


def traced(n):
    out = []
    for i in range(n):
        seen = []

        def tf(frame, event, arg):
            # (a resumed frame's caller during its return event isn't
            # CPython's yet)
            seen.append((frame.f_code.co_name, event,
                         event != 'return' and frame.f_back.f_code.co_name))
            return tf
        traced_inline(tf, start_tracing)
        sys.settrace(None)
        out.append(seen)
    return out


def same_frame():
    # an inlined caller's frame is made anew for each request, so two may
    # differ (accepted, Tony 9 Dec 2026): only the code they are of is
    # compared
    f = sys._getframe(1)
    return sys._getframe(1).f_code is f.f_code, f.f_code.co_name


def ask_twice(g):                      # inlined: asked for by its callee
    return g()


def ask_through_c(g):                  # inlined: asked for through map
    return [*map(lambda _: g(), (0,))]


def identity(n):
    return [(ask_twice(same_frame), ask_through_c(same_frame))
            for i in range(n)]


def caller_frame():
    return sys._getframe(1)


def line_now(f):
    return f.f_lineno - f.f_code.co_firstlineno


def two_calls(get, read):              # inlined: its frame outlives a call
    f = get()
    return f is get(), read(
        f)


def across_calls(n):
    return [two_calls(caller_frame, line_now) for i in range(n)]


def write_caller_local():
    sys._getframe(1).f_locals['x'] = 'written'


def writes_its_local(w):               # inlined: its local written by w
    x = 'mine'
    w()
    return x


def local_written(n):
    return [writes_its_local(write_caller_local) for i in range(n)]


def write_local_two_up():
    sys._getframe(2).f_locals['x'] = 'written'


def relay(w):                          # inlined: its callee writes its caller
    w()


def parent_local_written(n):
    out = []
    for i in range(n):
        x = 'mine'
        relay(write_local_two_up)
        out.append(x)
    return out


def callers_locals(up=1):
    return sorted((k, v) for k, v in sys._getframe(up).f_locals.items()
                  if not callable(v))


def own_locals(k, read):               # inlined: its callee reads its locals
    a = k + 1
    return read()


def own_locals_through_c(k, read):     # the same, through map
    a = k * 2
    return [*map(read, (1,))]


def locals_seen(n):
    return [(own_locals(i, callers_locals),
             own_locals_through_c(i, callers_locals))
            for i in range(n)]


def grab_then_fail(box):
    box.append(sys._getframe(1))
    return 1 / 0


def relay_fail(get, box):             # inlined: left by its callee's error
    x = 5
    return get(box)


def kept_after_error(n):
    # the frame outlives its code, which left it by an exception: it is
    # the traceback's, with the locals as they ended, and the next call has
    # a frame of its own
    out = []
    for i in range(n):
        box, tbs = [], []
        for j in range(2):
            try:
                relay_fail(grab_then_fail, box)
            except ZeroDivisionError as e:
                tbs.append(e.__traceback__.tb_next.tb_frame)
        out.append((box[0].f_code.co_name, box[0] is box[1],
                    box[0] is tbs[0], box[0].f_locals.get('x')))
    return out


class Holder:
    def __init__(self):
        self.w = None


@not_inlined
def nothing():
    pass


def leave_by_jump(h, f):               # inlined: runs Python, then jumps
    f()                                # to a return, popping h.w
    if h.w is not None:
        return 2
    return 1


def leave_many(h, n):
    t = 0
    for i in range(n):
        t += leave_by_jump(h, nothing)
    return t


def ask_frame():
    return sys._getframe(1)


def keep_then_call(h, ask, run):       # inlined: its frame kept during run
    f = ask()
    return run(h, 3), f.f_code.co_name


def kept_during_jump_exit(n):
    # leave_many is compiled while no inlined frame's frame object is kept,
    # then runs while one is: that branch is compiled by replaying from the
    # state leave_by_jump's jump left, which must give the first compile's
    h = Holder()
    first = [leave_many(h, 3) for i in range(n)]
    later = [keep_then_call(h, ask_frame, leave_many) for i in range(n)]
    return first, later


class AsksOnLoad:
    def __getattr__(self, name):
        return sys._getframe(1)


def load_asks(o):                      # inlined: runs Python with no call
    return o.anything


def frames_per_call(n):
    o = AsksOnLoad()
    frames = [load_asks(o) for i in range(n)]
    return [f is frames[0] for f in frames], [f.f_code.co_name for f in frames]


def kept_frame(box, a):                # inlined: its locals change after
    x = a + 1
    box.append(sys._getframe())
    x = x * 10
    return x


def final_locals(n):
    # a frame object kept past its inlined frame's return has the locals
    # the frame ended with, and its caller as f_back
    box = []
    total = sum(kept_frame(box, i) for i in range(n))
    return total, [(f.f_locals['a'], f.f_locals['x'], f.f_back.f_code.co_name)
                   for f in box]


INLINED_SNAPSHOT_WHY = (
    'A frame of an inlined function is a fresh snapshot for each '
    'request, not updated once it returns (accepted, Tony 9 Dec 2026)')


def _comprehensions_inlined():
    # a comprehension runs in its function's own frame (PEP 709), not in a
    # function of its own, so what it calls is inlined in that frame
    code = (lambda: [x for x in ()]).__code__
    return not any(hasattr(c, 'co_code') for c in code.co_consts)


COMPREHENSIONS_INLINED = _comprehensions_inlined()

# a tuple passed into an inlined body stays as it is in the caller: read
# through either frame it has the same items, and its identity is one
def tuple_seen(k):
    f = sys._getframe(1)
    return f.f_locals['t'], f.f_back.f_locals['t'], k


def tuple_body(t, u, seen):         # inlined: no loop, join or global
    a = t[0] + t[2]
    if seen:
        return a, t is u, tuple_seen(t[1]), id(t)
    return a, t is u, len(t), id(t)


def tuple_args(n):
    out = []
    for i in range(n):
        t = (i, 'x%d' % i, i * 2)
        a, same, more, ident = tuple_body(t, t, i % 2)
        out.append((a, same, more, ident == id(t), t))
    return out


CASES = [
    ('caller', [(3,)], {}),
    ('property_caller', [(3,)], {}),
    ('traced', [(3,)], {}),
    ('identity', [(3,)], {}),
    ('across_calls', [(3,)], {'xfail': INLINED_SNAPSHOT_WHY}),
    ('local_written', [(3,)], {}),
    ('parent_local_written', [(3,)], {}),
    ('locals_seen', [(3,)], {}),
    ('kept_after_error', [(3,)], {'xfail': INLINED_SNAPSHOT_WHY}),
    ('kept_during_jump_exit', [(3,)], {}),
    ('frames_per_call', [(3,)], {}),
    ('final_locals', [(3,)], {'xfail': INLINED_SNAPSHOT_WHY}),
    ('tuple_args', [(30,)], {}),
]
