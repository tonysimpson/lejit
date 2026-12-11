# A coroutine compiled code makes and doesn't await at once is written
# directly, as CPython's call and RETURN_GENERATOR write it
# (psyfunc.c:coro_make). Each case returns what CPython shows of the
# coroutines it makes, and what they give when run.
import gc, inspect, sys


async def plain(a, b=10):
    return a + b


def closure(x):
    async def inner(y):
        return x + y
    return inner


async def cell_argument(a):
    def get():
        return a
    a += 1
    return get()


async def pausing(a):
    await Pause()
    return a * 2


class Pause:
    def __await__(self):
        yield 'paused'


class Holder:
    async def method(self, k):
        return k + 1


def drive(c):
    out = []
    try:
        while True:
            out.append(c.send(None))
    except StopIteration as e:
        out.append(('returned', e.value))
    except Exception as e:
        out.append(('raised', type(e).__name__, str(e)))
    return out


def shown(c):
    f = c.cr_frame
    return (type(c).__name__, c.__name__, c.__qualname__,
            inspect.getcoroutinestate(c), c.cr_await, c.cr_origin,
            f.f_back, f.f_lasti, sorted(f.f_locals.items()),
            c.cr_code is plain.__code__, gc.is_tracked(c))


def kept(n):
    cs = [plain(i) for i in range(n)]
    cs.append(plain(1, 2))
    return [shown(cs[0])] + [drive(c) for c in cs]


def closures(n):
    f = closure(n)
    cs = [f(i) for i in range(3)]
    return [drive(c) for c in cs]


def cells(n):
    cs = [cell_argument(i) for i in range(n)]
    c = cs[0]
    before = sorted(c.cr_frame.f_locals)
    return before, [drive(c) for c in cs]


def paused(n):
    cs = [pausing(i) for i in range(n)]
    return [drive(c) for c in cs]


def methods(n):
    h = Holder()
    cs = [h.method(i) for i in range(n)]
    return [drive(c) for c in cs]


def renamed(n):
    # the names are the function's at the call
    c = plain(n)
    f = plain
    f.__name__ = 'other'
    f.__qualname__ = 'other'
    d = plain(n)
    names = (c.__name__, c.__qualname__, d.__name__, d.__qualname__)
    f.__name__ = f.__qualname__ = 'plain'
    return names, drive(c), drive(d)


def origins(n):
    old = sys.get_coroutine_origin_tracking_depth()
    sys.set_coroutine_origin_tracking_depth(2)
    try:
        c = plain(n)
    finally:
        sys.set_coroutine_origin_tracking_depth(old)
    d = plain(n)
    origin = [fn for _, _, fn in c.cr_origin]
    return origin, d.cr_origin, drive(c), drive(d)


def closed(n):
    c = plain(n)
    c.close()
    return inspect.getcoroutinestate(c), drive(c)


def _frame_objects():
    # whether frames are frame objects, where CPython's call of a coroutine
    # function runs no frame, so counts no level
    try:
        import lejit._core
    except ImportError:
        return True
    return not dict(lejit._core._build['features']).get(
        'LE_HAS_INTERPRETER_FRAME')


FRAME_OBJECTS = _frame_objects()


def deep(k):
    # every argument given: CPython 3.13's specialised call that fills in
    # defaults (CALL_PY_GENERAL) counts the frame without testing the limit
    if k == 0:
        return plain(1, 10)
    return deep(k - 1)


def recursion(n):
    # the call of a coroutine function counts a level where CPython runs
    # its frame in ceval. Where it runs none, LeJIT reaches one level more
    # than plain here whatever makes the coroutine (an inlined frame's level
    # isn't tested), so it isn't compared.
    if FRAME_OBJECTS:
        return None
    old = sys.getrecursionlimit()
    sys.setrecursionlimit(150)
    k = 80
    try:
        for k in range(80, 200):
            deep(k).close()
    except RecursionError:
        pass
    finally:
        sys.setrecursionlimit(old)
    return k


async def maker(n):
    # not awaited at once by the coroutine that makes it
    c = plain(n)
    x = n * 2
    return await c, x


def from_coroutine(n):
    return drive(maker(n))


def traced(n):
    seen = []
    def t(frame, event, arg):
        seen.append((frame.f_code.co_name, event))
        return t
    sys.settrace(t)
    try:
        c = plain(n)
    finally:
        sys.settrace(None)
    return seen, drive(c)


CASES = [
    ('kept', [(3,)], {}),
    ('closures', [(5,)], {}),
    ('cells', [(3,)], {}),
    ('paused', [(3,)], {}),
    ('methods', [(3,)], {}),
    ('renamed', [(1,)], {}),
    ('origins', [(1,)], {}),
    ('closed', [(1,)], {}),
    ('recursion', [(1,)], {} if FRAME_OBJECTS else {
        'xfail': "the level of the call that makes a coroutine isn't tested, "
                 'so the stack-pointer recursion check, its mark placed for '
                 'machine frames of 16 bytes, lets one level more through'}),
    ('from_coroutine', [(1,)], {}),
    ('traced', [(1,)], {}),
]
