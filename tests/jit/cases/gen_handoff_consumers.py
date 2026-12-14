# A generator compiled into its consumer, handed to ceval while it runs:
# by a write to its locals through its frame, or a trace function turned
# on inside it. Each consumer kind steps it: a for loop, a yield from, an
# await, an unpack, list(); and a coroutine run as a call from its await.
# The generator goes on in ceval as the real one, the consumer with it.
import ctypes
import sys

_locals_to_fast = getattr(ctypes.pythonapi, 'PyFrame_LocalsToFast', None)
if _locals_to_fast is not None:
    _locals_to_fast.argtypes = [ctypes.py_object, ctypes.c_int]
    _locals_to_fast.restype = None


def work(x):
    return x


def write(f, name, v):
    # the frame's own write: the proxy's, or the dict's put back
    f.f_locals[name] = v
    if _locals_to_fast is not None:
        _locals_to_fast(f, 0)


EVENTS = []


def tracer(frame, event, arg):
    if frame.f_code.co_name.startswith('stepped'):
        EVENTS.append((frame.f_code.co_name, event,
                       frame.f_lineno - frame.f_code.co_firstlineno))
    return tracer


def stepped(n):
    total = work(0)
    for i in range(n):
        if i == 1:
            write(sys._getframe(), 'total', total + 100)
        total += i
        yield total
    return total


def stepped_traced(n):
    total = work(0)
    for i in range(n):
        if i == 1:
            sys.settrace(tracer)
        total += i
        yield total
    return total


def traced(f, n):
    del EVENTS[:]
    try:
        r = f(n)
    finally:
        sys.settrace(None)
    out = [r, EVENTS[:]]
    del EVENTS[:]
    return out


def for_loop(n):
    out = []
    for x in stepped(n):
        out.append(x)
    return out


def for_loop_traced(n):
    def run(n):
        out = []
        for x in stepped_traced(n):
            out.append(x)
        return out
    return traced(run, n)


def delegating(n):
    r = yield from stepped(n)
    yield ('returned', r)


def yield_from(n):
    out = []
    for x in delegating(n):
        out.append(x)
    return out


class Awaited:
    def __init__(self, n):
        self.n = n

    def __await__(self):
        return (yield from stepped(self.n))


async def awaiting(n):
    return await Awaited(n)


def await_(n):
    c = awaiting(n)
    out = []
    try:
        while True:
            out.append(c.send(None))
    except StopIteration as e:
        out.append(('returned', e.value))
    return out


def unpacked(n):
    a, b, c = stepped(n)
    return a, b, c


def unpack(n):
    out = [unpacked(3)]
    for k in (2, 4):
        try:
            out.append(unpacked(k))
        except ValueError as e:
            out.append(str(e))
    return out


def listed(n):
    return list(stepped(n))


def listed_traced(n):
    return traced(lambda n: list(stepped_traced(n)), n)


# what a profiler turned on inside a generator list() steps sees, and the
# traceback of an exception out of one handed to ceval: no frame of the
# builtin's
PROFILED = []


def profiler(frame, event, arg):
    PROFILED.append((event, frame.f_code.co_name))


def stepped_profiled(n):
    for i in range(n):
        if i == 1:
            sys.setprofile(profiler)
        yield work(i)


def listed_profiled(n):
    del PROFILED[:]
    try:
        r = list(stepped_profiled(n))
    finally:
        sys.setprofile(None)
    out = [r, PROFILED[:]]
    del PROFILED[:]
    return out


class Added:
    def __init__(self, v):
        self.v = v

    def __add__(self, o):
        if self.v == 3 and o == 3 and not PROFILED:
            sys.setprofile(profiler)
        return self.v + (o if isinstance(o, int) else o.v)

    __radd__ = __add__


def summed_profiled(n):
    del PROFILED[:]
    try:
        r = sum([Added(i) for i in range(n)])
    finally:
        sys.setprofile(None)
    out = [r, PROFILED[:]]
    del PROFILED[:]
    return out


def stepped_raising(n):
    total = 0
    for i in range(n):
        if i == 1:
            write(sys._getframe(), 'total', total + 100)
        total += i
        yield total
    raise KeyError(total)


def listed_raising(n):
    try:
        list(stepped_raising(n))
    except KeyError as e:
        tb, names = e.__traceback__, []
        while tb is not None:
            names.append(tb.tb_frame.f_code.co_name)
            tb = tb.tb_next
        return e.args, names


async def body(n):
    total = work(0)
    for i in range(n):
        if i == 1:
            write(sys._getframe(), 'total', total + 100)
        total += i
    return total


async def calls_body(n):
    return await body(n)


def coroutine_call(n):
    c = calls_body(n)
    try:
        c.send(None)
    except StopIteration as e:
        return e.value


class Pause:
    def __await__(self):
        return (yield 'paused')


async def body_pausing(n):
    total = work(0)
    for i in range(n):
        if i == 1:
            write(sys._getframe(), 'total', total + 100)
        total += i
    total += await Pause()
    return total


async def calls_body_pausing(n):
    return await body_pausing(n)


def coroutine_call_suspends(n):
    # handed to ceval before its await suspends: it suspends in ceval, its
    # await taking the coroutine, and goes on there when sent to
    c = calls_body_pausing(n)
    out = [c.send(None)]
    try:
        c.send(1000)
    except StopIteration as e:
        out.append(e.value)
    return out


async def stepped_body_traced(n):
    total = work(0)
    for i in range(n):
        if i == 1:
            sys.settrace(tracer)
        total += i
    sys.settrace(None)
    return total


async def calls_body_traced(n):
    return await stepped_body_traced(n)


def coroutine_call_traced(n):
    del EVENTS[:]
    c = calls_body_traced(n)
    try:
        c.send(None)
    except StopIteration as e:
        return e.value, [e for e in EVENTS]


CASES = [
    ('for_loop', [(4,)], {}),
    ('for_loop_traced', [(4,)], {}),
    ('yield_from', [(4,)], {}),
    ('await_', [(4,)], {}),
    ('unpack', [(3,)], {}),
    ('listed', [(4,)], {}),
    ('listed_traced', [(4,)], {}),
    ('listed_profiled', [(4,)], {}),
    ('listed_raising', [(4,)], {}),
    ('summed_profiled', [(6,)], {}),
    ('coroutine_call', [(4,)], {}),
    ('coroutine_call_suspends', [(4,)], {}),
    ('coroutine_call_traced', [(4,)], {}),
]
