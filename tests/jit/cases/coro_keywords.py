# Coroutines made by calls with keywords, of functions with keyword-only
# parameters, *args or **kwargs: awaited at once (their bodies run as calls
# from the await, psyfunc.c:psyco_coro_start) or not (written directly,
# psyfunc.c:coro_make). Each case returns what CPython shows of the
# coroutines and their arguments.
import sys


async def defaults(a, b=1, c=2):
    return a, b, c


async def kwonly(a, *, k, j=5):
    return a, k, j


async def star(a, *rest):
    return a, rest


async def varkw(a, **kw):
    return a, list(kw.items())


# positional-only parameters are 3.8's syntax: where code objects have no
# count of them, everything and positional_only take a and b0..b16 as
# ordinary parameters
SLASH = ', /' if hasattr(defaults.__code__, 'co_posonlyargcount') else ''
exec('async def everything(a%s, b=2, *rest, k, j=7, **kw):\n'
     '    return a, b, rest, k, j, list(kw.items())\n' % SLASH)


async def keeps(**kw):
    return kw


async def changes(**kw):
    kw['added'] = 1
    return sorted(kw)


async def captured(a, *, k, **kw):
    def get():
        return a, k, kw
    k += 1
    return get()


async def many(a, b0=0, b1=1, b2=2, b3=3, b4=4, b5=5, b6=6, b7=7, b8=8,
               b9=9, b10=10, b11=11, b12=12, b13=13, b14=14, b15=15, b16=16):
    return a, b0, b8, b16


def many_plain(a, b0=0, b1=1, b2=2, b3=3, b4=4, b5=5, b6=6, b7=7, b8=8,
               b9=9, b10=10, b11=11, b12=12, b13=13, b14=14, b15=15, b16=16):
    return a, b0, b8, b16


exec('def positional_only(a, b0=0, b1=1, b2=2, b3=3, b4=4, b5=5, b6=6, b7=7,\n'
     '                    b8=8, b9=9, b10=10, b11=11, b12=12, b13=13, b14=14,\n'
     '                    b15=15, b16=16%s, **kw):\n'
     '    return a, b0, b16, kw\n' % SLASH)


class Session:
    async def get(self, url, **kwargs):
        return await self.request('GET', url, **kwargs)

    async def request(self, method, url, params=None, headers=None,
                      timeout=None, stream=False):
        return method, url, params, headers, timeout, stream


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


def error(f):
    try:
        c = f()
    except TypeError as e:
        return 'TypeError', str(e)
    return drive(c)


async def awaits(n):
    d = {'x': n, 'y': 2}
    out = [await defaults(n, c=3),
           await defaults(a=n),
           await kwonly(n, k=1),
           await kwonly(n, j=0, k=2),
           await star(n),
           await varkw(n),
           await varkw(n, z=1, a2=2),
           await varkw(n, **d),
           await varkw(**d, a=n),
           await everything(n, k=1),
           await everything(n, 3, 4, 5, k=1, j=2, q=3),
           await everything(n, **d, k=0)]
    ret = await keeps(**d)
    out.append((ret == d, ret is d))
    out.append((await changes(**d), sorted(d)))
    out.append(await captured(n, k=1, z=2))
    out.append(await Session().get('u'))
    out.append(await Session().get('u', timeout=3, stream=True))
    e = {'b8': n}
    out.append(await many(n, **e))
    out.append(await many(n))
    out.append(await many(n, b16=n))
    return out


def awaited(n):
    return drive(awaits(n))


def defaults_tuple(n):
    # more defaults than a constant tuple LeJIT loads
    e = {'b8': n, 'b16': 1}
    out = [drive(many(n, **e)), drive(many(n)), many_plain(n),
           many_plain(n, b3=1), many_plain(n, **e), many_plain(a=n, **e),
           positional_only(n, **e), positional_only(n, 1, **e)]
    try:
        many_plain(n, **{'a': 1})
    except TypeError as x:
        out.append(str(x))
    return out


def made(n):
    d = {'x': n, 'y': 2}
    cs = [defaults(n, c=3), kwonly(n, k=1), star(n), varkw(n),
          varkw(n, z=1), varkw(n, **d), everything(n, 3, 4, k=1, q=2),
          keeps(**d), captured(n, k=1, z=2)]
    shown = [sorted(c.cr_frame.f_locals) for c in cs]
    kept = cs[7].cr_frame.f_locals['kw']
    out = [drive(c) for c in cs]
    return shown, (kept == d, kept is d), out


async def await_errors(n):
    out = []
    for f in (lambda: defaults(), lambda: defaults(n, a=1),
              lambda: defaults(n, z=1), lambda: kwonly(n),
              lambda: kwonly(n, 1, k=1), lambda: everything(a=n, k=1),
              lambda: varkw(n, a=1)):
        try:
            out.append(await f())
        except TypeError as e:
            out.append(('TypeError', str(e)))
    d = {'z': 1}
    try:
        out.append(await defaults(n, **d))
    except TypeError as e:
        out.append(('TypeError', str(e)))
    return out


def errors(n):
    out = [error(lambda: defaults(a=n, b=1, q=1)),
           error(lambda: kwonly(n, j=1)),
           error(lambda: varkw(n, n)),
           error(lambda: everything(n, a=1, k=1))]
    return out, drive(await_errors(n))


def origins(n):
    # where CPython records an origin, the coroutine is CPython's own,
    # made from the values the call bound
    async def outer():
        old = sys.get_coroutine_origin_tracking_depth()
        sys.set_coroutine_origin_tracking_depth(1)
        try:
            c = everything(n, 3, 4, k=1, q=2)
            r = await everything(n, 3, 4, k=1, q=2)
        finally:
            sys.set_coroutine_origin_tracking_depth(old)
        return r, c.cr_origin is not None, drive(c)
    return drive(outer())


async def down_kw(n, **kw):
    if n == 0:
        return 0
    return await down_kw(n - 1, **kw) + 1


async def down_named(n, x=0):
    if n == 0:
        return 0
    return await down_named(n - 1, x=x) + 1


async def down_star(n, *a):
    # a's length known only at run time
    if n == 0:
        return len(a)
    return await down_star(n - 1, *a) + 1


async def leaf(n, **kw):
    return n


def makes_kw(k, **kw):
    if k == 0:
        return leaf(1, **kw)
    return makes_kw(k - 1, **kw)


def depth():
    f, n = sys._getframe(), 0
    while f is not None:
        f, n = f.f_back, n + 1
    return n


def ends(c):
    # how c ends, without the message, whose wording can differ
    try:
        c.send(None)
    except StopIteration as e:
        return e.value
    except RecursionError:
        return 'RecursionError'


def _frame_objects():
    # whether frames are frame objects: there LeJIT's awaited recursion
    # reaches one level more than plain whatever the call (an inlined
    # frame's level isn't tested), as in coro_made.recursion
    try:
        import lejit._core
    except ImportError:
        return True
    return not dict(lejit._core._build['features']).get(
        'LE_HAS_INTERPRETER_FRAME')


FRAME_OBJECTS = _frame_objects()


def recursion(n):
    # f(*a, **kw) calls count their frames untested on some versions
    # (CALL_EX_PY), so recursion through them passes the limit there.
    # Depths within a level or two of the limit aren't asked: where C calls
    # share the count (3.11), compiled code's call of send() doesn't take
    # the level ends' send() takes in CPython.
    out = []
    old = sys.getrecursionlimit()
    try:
        calls = ((down_kw, ()), (down_named, ()), (down_star, ()),
                 (down_star, (1, 2)))
        for fn, args in () if FRAME_OBJECTS else calls:
            sys.setrecursionlimit(depth() + 100)
            row = []
            for k in (50, 97, 102, 150):
                row.append(ends(fn(k, *args)))
            out.append(row)
        # compiled f(**kw) recursion tests the limit as a named keyword
        # call's does, which can trip some levels past it on 3.7-3.11, so
        # the depth asked to fail is well past it
        sys.setrecursionlimit(depth() + 100)
        row = []
        for k in (90, 97, 99, 150):
            try:
                row.append(ends(makes_kw(k, z=1)))
            except RecursionError:
                row.append('RecursionError')
        out.append(row)
    finally:
        sys.setrecursionlimit(old)
    return out


CASES = [
    ('awaited', [(1,), (2,)], {}),
    ('made', [(1,)], {}),
    ('defaults_tuple', [(1,)], {}),
    ('errors', [(1,)], {}),
    ('origins', [(1,)], {}),
    ('recursion', [(1,)], {}),
]
