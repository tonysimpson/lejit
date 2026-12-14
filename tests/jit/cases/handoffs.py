# A compiled frame running when a tool turns on goes on in ceval from the
# call it waits in (frames.c:le_hand_off_thread), so the tool sees its
# events from there on as CPython gives them: when the call returns, and
# when it raises, as the frame's own 'exception' event and its handler.
import sys
from not_inlined import not_inlined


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


@not_inlined
def start(tracer):
    """traces the caller, and new frames, from now"""
    if tracer is not None:
        sys._getframe(1).f_trace = tracer
        sys.settrace(tracer)


@not_inlined
def start_and_raise(tracer):
    if tracer is not None:
        sys._getframe(1).f_trace = tracer
        sys.settrace(tracer)
        raise ValueError(tracer)


def caught(tracer, n):
    t = 0
    for i in range(n):
        t += i
    try:
        start_and_raise(tracer)
    except ValueError:
        t += 1
    t += 2
    return t


def raise_caught(n):
    for i in range(20):
        caught(None, n)
    events, tracer = watch(caught)
    try:
        r = caught(tracer, n)
    finally:
        sys.settrace(None)
    return r, events


def passed(tracer, n):
    t = n * 2
    start_and_raise(tracer)
    return t


def frames_of(tb):
    out = []
    while tb is not None:
        co = tb.tb_frame.f_code
        out.append((co.co_name, tb.tb_lineno - co.co_firstlineno))
        tb = tb.tb_next
    return out


# the exception passes through the frame: one traceback entry for it,
# made by ceval, with its 'exception' and 'return' events
def raise_passed(n):
    for i in range(20):
        passed(None, n)
    events, tracer = watch(passed)
    try:
        passed(tracer, n)
    except ValueError as e:
        r = frames_of(e.__traceback__)[1:]
        e.__traceback__ = None
    finally:
        sys.settrace(None)
    return r, events


def returns(tracer, n):
    t = n
    start(tracer)
    t += 1
    return t


def returned(n):
    for i in range(20):
        returns(None, n)
    events, tracer = watch(returns)
    try:
        r = returns(tracer, n)
    finally:
        sys.settrace(None)
    return r, events


def chain():
    f = sys._getframe(1)
    out = []
    while f is not None and f.f_code.co_name != 'run_case':
        out.append((f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno))
        f = f.f_back
    return out[:3]


def inner(tracer, n):
    t = n
    start(tracer)
    return chain(), t, sys._getframe(1).f_lasti


# frames inlined in a frame handed over are each a frame of ceval's, the
# innermost run first, each the f_back of the next in, and each out from
# it at its call
def backs(n):
    for i in range(20):
        inner(None, n)
    events, tracer = watch(inner, backs)
    try:
        r = inner(tracer, n)
        r = r, chain()
    finally:
        sys.settrace(None)
    return r, events


def run_traced(tracer, code):
    sys.settrace(tracer)
    try:
        exec(code)
    finally:
        sys.settrace(None)


@not_inlined
def waits(tracer, args):
    t = 1
    run_traced(*args)                 # through C
    return t


def calls_waits(tracer, args):
    return waits(tracer, args)


# a frame handed over in the call it waits in, whose caller is handed over
# at its return, is one frame object each time a tracer walks to it
def kept_after(n):
    seen = []

    def tracer(frame, event, arg):
        f = frame
        while f is not None and f.f_code is not waits.__code__:
            f = f.f_back
        if f is not None:
            seen.append(f)
        return tracer
    code = compile('\nx = %d\ny = 3\n' % n, '<kept_after>', 'exec')
    r = calls_waits(tracer, (tracer, code))
    return r, len(seen), len({id(f) for f in seen}), \
        [f.f_lineno - waits.__code__.co_firstlineno for f in seen]


def appends(t, tracer, i):
    start(tracer)
    t.append(('in', i))
    return t


# a list the caller made and an inlined call was given is one object for
# both frames when they are handed over together
def shares(tracer, i):
    t = [i]
    r = appends(t, tracer, i)
    t.append('out')
    return t, r is t


def shared_list(n):
    for i in range(20):
        shares(None, i)
    events, tracer = watch(shares)
    try:
        return shares(tracer, n)
    finally:
        sys.settrace(None)


class Starts:
    """turns 'tracer' on for its finaliser's caller and new frames"""

    def __init__(self, tracer):
        self.tracer = tracer

    def __del__(self):
        if self.tracer is not None:
            sys._getframe(1).f_trace = self.tracer
            sys.settrace(self.tracer)


class Holder:
    pass


def freed_in_subscript(tracer, n):
    t = n
    t = (Starts(tracer), t)[1] + 1
    t += 2
    return t


def freed_in_len(tracer, n):
    t = n
    t = len([Starts(tracer), t]) * t
    t += 2
    return t


def freed_in_store(tracer, n):
    o = Holder()
    o.a = Starts(tracer)
    t = n
    o.a = t; t += o.a
    t += 1
    return t


def freed_in_local(tracer, n):
    s = Starts(tracer)
    t = n
    s = t; t += s
    t += 1
    return t


def freed_at_line_end(tracer, n):
    s = Starts(tracer)
    t = n
    s = t
    t += s
    return t


class Adds:
    """turns 'tracer' on in its __add__, and in its property"""

    def __init__(self, tracer):
        self.tracer = tracer

    def __add__(self, other):
        if self.tracer is not None:
            sys._getframe(1).f_trace = self.tracer
            sys.settrace(self.tracer)
        return other + 1

    @property
    def value(self):
        if self.tracer is not None:
            sys._getframe(1).f_trace = self.tracer
            sys.settrace(self.tracer)
        return 2


def started_in_operator(tracer, n):
    a = Adds(tracer)
    t = n
    t = (a + t) * 2; t += 1
    t += 2
    return t


def started_in_property(tracer, n):
    a = Adds(tracer)
    t = n
    t = a.value * t; t += 1
    t += 2
    return t


# a free that runs a finaliser turning a tool on, in the middle of an
# instruction or at its end, hands the frame to ceval from its next
# instruction
def freed(n, which):
    fn = globals()[which]
    for i in range(20):
        fn(None, n)
    events, tracer = watch(fn)
    try:
        r = fn(tracer, n)
    finally:
        sys.settrace(None)
    return r, events


# a frame holding a compact function whose cell an inlined call of it
# read gives ceval its reference to the cell along with the function
def tool_on_off():
    sys.settrace(lambda *a: None)
    sys.settrace(None)


def calls_then_hands_off(f):
    r = f()
    tool_on_off()
    return r


def closure_called(n):
    f = lambda: n
    return calls_then_hands_off(f) + f()


# ceval given a frame at the start of a line, where it takes the place
# to go on from for its last instruction run, gives a 'line' event for it
# that CPython doesn't (3.12) or misses one CPython gives (3.13 on)
LINE_START = ({'xfail': "a frame handed to ceval at the start of a line "
               "doesn't get the line event CPython gives there"}
              if hasattr(sys, 'monitoring') else {})


CASES = [
    ('freed', [(3, 'freed_in_subscript'), (3, 'freed_in_len'),
               (3, 'freed_in_store'), (3, 'freed_in_local')], {}),
    ('freed', [(3, 'freed_at_line_end')], LINE_START),
    ('freed', [(3, 'started_in_operator'), (3, 'started_in_property')], {}),
    ('raise_caught', [(3,)], {}),
    ('raise_passed', [(3,)], {}),
    ('returned', [(3,)], {}),
    ('backs', [(3,)], {}),
    ('kept_after', [(3,)], {}),
    ('shared_list', [(3,)], {}),
    ('closure_called', [(3,)], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, IDENTITY, MADE_THEN, DEAD, ENDED, FUNCTION
CASES = marked(CASES, {
    'kept_after': MADE_THEN,
})
