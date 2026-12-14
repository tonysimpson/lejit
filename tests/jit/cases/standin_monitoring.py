# A sys.monitoring tool turned on in the middle of a builtin's call, from
# the function the builtin calls: compiled code runs the builtin's standin,
# which goes on in ceval once the tool is on. The tool must see the events
# plain CPython gives, where the builtin is C and gives none of its own:
# its callees' events, and those of the code around it. The functions the
# builtins call aren't inlined into the standins' compiled code, except in
# inlined_in_standin.
import sys
import threading
from not_inlined import not_inlined

mon = getattr(sys, 'monitoring', None)
TOOL = 3
OTHER = 4
if mon is not None:
    E = mon.events
    NAMES = {getattr(E, name): name for name in dir(E)
             if name.isupper() and name != 'NO_EVENTS'}


def described(o):
    return getattr(o, '__name__', type(o).__name__)


def logger(log, name, tool):
    def callback(code, *args):
        if name in ('C_RETURN', 'C_RAISE') and hasattr(args[1], '__code__'):
            # CPython gives these for a Python function's call too while
            # an eval hook is installed, as LeJIT's is
            return
        if code.co_filename == threading.__file__:
            # a thread's own start and end
            return
        if name == 'LINE':
            what = args[0] - code.co_firstlineno
        elif name in ('CALL', 'C_RETURN', 'C_RAISE'):
            what = described(args[1])
        elif name in ('RAISE', 'RERAISE', 'PY_UNWIND', 'EXCEPTION_HANDLED',
                      'STOP_ITERATION'):
            what = type(args[1]).__name__
        elif name in ('PY_RETURN', 'PY_YIELD'):
            what = repr(args[1])
        else:
            what = None
        log.append((tool, name, code.co_name, what))
    return callback


class Watch:
    # 'tool' watching 'events' from the call of on(), which runs in
    # the middle of the builtin's call
    def __init__(self, events, tool=TOOL, callback=logger):
        self.events = events
        self.tool = tool
        self.callback = callback
        self.log = []
        self.used = False

    def on(self):
        if self.used:
            return
        self.used = True
        mon.use_tool_id(self.tool, 'standin_monitoring')
        for bit, name in NAMES.items():
            if bit & self.events and bit & (bit - 1) == 0:
                mon.register_callback(self.tool, bit,
                                      self.callback(self.log, name,
                                                    self.tool))
        mon.set_events(self.tool, self.events)

    def off(self):
        if self.used:
            mon.set_events(self.tool, 0)
            mon.free_tool_id(self.tool)


WATCH = AT = None


def watching(events, at, tool=TOOL, callback=logger):
    global WATCH, AT
    WATCH = Watch(events, tool, callback)
    AT = at
    return WATCH


@not_inlined
def mapped(x):
    if x == AT:
        WATCH.on()
    return x * 2


def mapped_inlined(x):
    if x == AT:
        WATCH.on()
    return x * 2


BAD = None


@not_inlined
def raising(x):
    if x == AT:
        WATCH.on()
    if x == BAD:
        raise ValueError(x)
    return x


CALLS = (E.CALL | E.C_RETURN | E.C_RAISE) if mon is not None else 0


def line_call_return(n):
    if mon is None:
        return None
    w = watching(E.LINE | E.PY_START | E.PY_RETURN | CALLS, 1)
    try:
        r = list(map(mapped, range(n)))
        r.append(len(r))
    finally:
        w.off()
    return r, w.log


def for_loop(n):
    if mon is None:
        return None
    w = watching(E.LINE | E.PY_START | E.PY_RETURN | CALLS | E.JUMP |
                 E.BRANCH, 1)
    out = []
    try:
        for y in map(mapped, range(n)):
            out.append(y)
    finally:
        w.off()
    return out, w.log


def every_event(n):
    if mon is None:
        return None
    w = watching(sum(NAMES), 2)
    try:
        r = sorted(range(n), key=mapped)
        t = sum(map(abs, r))
    finally:
        w.off()
    return r, t, w.log


def raise_events(n):
    global BAD
    if mon is None:
        return None
    w = watching(E.RAISE | E.RERAISE | E.PY_UNWIND | E.EXCEPTION_HANDLED |
                 E.PY_START | E.PY_RETURN | CALLS, 1)
    try:
        BAD = 3
        try:
            r = list(map(raising, range(n)))
        except ValueError as e:
            r = e.args
        BAD = 2
        try:
            r += tuple(filter(raising, range(n)))
        except ValueError as e:
            r += e.args
    finally:
        w.off()
    return r, w.log


def stop_iteration(n):
    if mon is None:
        return None
    w = watching(E.RAISE | E.STOP_ITERATION | E.PY_START | E.PY_RETURN |
                 E.LINE | CALLS, 1)
    it = iter(range(n))
    try:
        r = list(zip(map(mapped, it), 'ab'))
        r.append(next(it, None))
    finally:
        w.off()
    return r, w.log


def gen(n):
    for i in range(n):
        yield i


def generator_given(n):
    if mon is None:
        return None
    w = watching(E.PY_START | E.PY_RESUME | E.PY_YIELD | E.PY_RETURN |
                 E.LINE | CALLS, 1)
    try:
        r = list(enumerate(map(mapped, gen(n))))
    finally:
        w.off()
    return r, w.log


SECOND = None


@not_inlined
def turns_on_two(x):
    if x == 1:
        WATCH.on()
    if x == 2:
        SECOND.on()
    return -x


def two_tools(n):
    global SECOND
    if mon is None:
        return None
    a = watching(E.LINE | E.PY_START | E.CALL, None)
    b = SECOND = Watch(E.PY_RETURN | CALLS, OTHER)
    try:
        r = list(map(turns_on_two, range(n)))
    finally:
        a.off()
        b.off()
    return r, a.log, b.log


def disabling(log, name, tool):
    # each line seen once, then disabled where it is
    def callback(code, *args):
        log.append((name, code.co_name, args[0] - code.co_firstlineno))
        return mon.DISABLE
    return callback


def disabled(n):
    if mon is None:
        return None
    w = watching(E.LINE, 1, callback=disabling)
    try:
        r = list(map(mapped, range(n)))
        r += list(map(mapped, range(n)))
    finally:
        w.off()
        mon.restart_events()
    return r, w.log


def calling_standins(log, name, tool):
    # a callback that runs builtins with standins itself
    def callback(code, *args):
        log.append((name, code.co_name, sorted(map(abs, (-2, 1)))))
    return callback


def callback_calls_standins(n):
    if mon is None:
        return None
    w = watching(E.PY_START | E.PY_RETURN, 1, callback=calling_standins)
    try:
        r = list(map(mapped, range(n)))
    finally:
        w.off()
    return r, w.log


JOINED = []


@not_inlined
def thread_turns_on(x):
    # the tool is turned on by another thread, while this one waits
    if x == AT:
        th = threading.Thread(target=WATCH.on)
        th.start()
        th.join()
        JOINED.append(len(WATCH.log))
    return x * 2


def other_thread(n):
    if mon is None:
        return None
    w = watching(E.LINE | E.PY_START | E.PY_RETURN | CALLS, 1)
    try:
        r = list(map(thread_turns_on, range(n)))
    finally:
        w.off()
    # those from the join on: which this thread gives before depends on
    # when the other runs
    return r, w.log[JOINED.pop():]


def inlined_in_standin(n):
    if mon is None:
        return None
    w = watching(E.LINE | E.PY_START | E.PY_RETURN | CALLS, 1)
    try:
        r = list(map(mapped_inlined, range(n)))
    finally:
        w.off()
    return r, w.log


INLINED = {} if mon is None else {
    'xfail': "ceval can't take over a frame waiting in a for loop whose "
             "iterator's Python __next__ is inlined (list's standin over "
             "map's): it goes on compiled past the inlined function's "
             "return, whose own events are lost"}

# a release build inlines the function the builtin calls, as in
# inlined_in_standin
NOT_INLINED = {'checked': 'calls a function not_inlined marks'}

CASES = [
    ('line_call_return', "[(4,)]", NOT_INLINED),
    ('for_loop', "[(4,)]", NOT_INLINED),
    ('every_event', "[(4,)]", {}),
    ('raise_events', "[(5,)]", NOT_INLINED),
    ('stop_iteration', "[(4,)]", {}),
    ('generator_given', "[(4,)]", {}),
    ('two_tools', "[(4,)]", NOT_INLINED),
    ('disabled', "[(4,)]", NOT_INLINED),
    ('callback_calls_standins', "[(4,)]", NOT_INLINED),
    ('other_thread', "[(4,)]", {}),
    ('inlined_in_standin', "[(4,)]", INLINED),
]
