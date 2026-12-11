# An exception thrown into a paused generator or coroutine (throw(),
# close(), contextlib's __exit__) is raised by its compiled entry at its
# place (eval_hook.c:face_step), so that the body's handlers run compiled.
# Each case returns what CPython shows: values, handlers run, tracebacks,
# trace events; thrown() says whether the throws ran compiled, where LeJIT
# can tell. The bodies yield in no exception handler, so that they compile
# on every version.
import contextlib, sys

# generators' and coroutines' code: their traceback entries' places are
# compared, a caller's aren't
GEN_FLAGS = 0x20 | 0x80


def compiled(*fns):
    lejit = sys.modules.get('lejit')
    # a release build can't say what compiled
    if lejit is None or not hasattr(lejit._core, '_code_info'):
        return True
    return all(lejit._core._code_info(f.__code__) == 'compiled'
               for f in fns)


def throws():
    lejit = sys.modules.get('lejit')
    # a release build keeps no counts
    if lejit is None or not hasattr(lejit._core, '_stats'):
        return None
    return lejit._core._stats()['gen_throws']


def thrown(before, n):
    # at least n throws raised compiled since 'before'
    after = throws()
    return before is None or after - before >= n


class D:
    log = []

    def __init__(self, name):
        self.name = name

    def __del__(self):
        D.log.append(self.name)


def taken():
    out = D.log[:]
    del D.log[:]
    return out


def tb_of(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        code = tb.tb_frame.f_code
        out.append((code.co_name, tb.tb_lineno,
                    tb.tb_lasti if code.co_flags & GEN_FLAGS else None,
                    tb.tb_frame is FRAMES.get(code)))
        tb = tb.tb_next
    return out


# the frame object of the generator each code was last thrown into
FRAMES = {}


def frame_of(g):
    FRAMES[g.gi_code] = g.gi_frame
    return g


def run(f):
    try:
        return f()
    except BaseException as e:
        return 'exc %s: %s' % (type(e).__name__, e), tb_of(e)


def handler(n):
    d = D('handler')
    r = 'after'
    try:
        for i in range(n):
            yield i
    except ValueError as e:
        D.log.append('caught %s' % e)
        r = 'handled'
    except KeyError:
        D.log.append('key')
        raise
    finally:
        D.log.append('finally')
    del d
    yield r
    yield 'end'


def caught(n):
    before = throws()
    out = []
    for i in range(3):
        g = frame_of(handler(n))
        out.append(next(g))
        out.append(g.throw(ValueError('v%d' % i)))
        out.append((next(g), taken()))
        out.append((run(lambda: next(g)), taken()))
    return out, compiled(handler), thrown(before, 3)


def reraised(n):
    before = throws()
    out = []
    for i in range(3):
        g = frame_of(handler(n))
        next(g)
        out.append((run(lambda: g.throw(KeyError(i))), taken()))
        out.append(run(lambda: next(g)))
        g = frame_of(handler(n))
        next(g)
        # not caught here: the finally block runs, and it goes on out
        out.append((run(lambda: g.throw(TypeError('t'))), taken()))
    return out, compiled(handler), thrown(before, 6)


def plain(n):
    # paused in no handler: the exception ends it
    yield n
    yield n + 1


def unhandled(n):
    before = throws()
    out = []
    for i in range(3):
        g = frame_of(plain(n))
        next(g)
        out.append(run(lambda: g.throw(ValueError(i))))
        out.append(run(lambda: next(g)))
        # before its first run: as ceval throws it
        g = plain(n)
        out.append(run(lambda: g.throw(ValueError(i))))
        out.append(run(lambda: next(g)))
    return out, compiled(plain), thrown(before, 3)


def ignoring(n):
    for i in range(2):
        try:
            yield n
        except GeneratorExit:
            D.log.append('exit')


def returning(n):
    try:
        yield n
    except GeneratorExit:
        D.log.append('exit')
        return 'returned'


def closing(n):
    before = throws()
    out = []
    for i in range(3):
        g = ignoring(n)
        next(g)
        out.append((run(g.close), taken()))
        out.append(run(g.close))
        g = returning(n)
        next(g)
        out.append((run(g.close), taken()))
        out.append(run(lambda: next(g)))
        g = handler(n)
        next(g)
        out.append((run(g.close), taken()))
        g = handler(n)
        next(g)
        del g
        out.append(taken())
    return out, compiled(ignoring, returning, handler), thrown(before, 15)


def stop_iteration(n):
    # PEP 479: a StopIteration thrown in and not caught becomes RuntimeError
    before = throws()
    out = []
    for i in range(3):
        g = plain(n)
        next(g)
        out.append(run(lambda: g.throw(StopIteration('s'))))
        g = handler(n)
        next(g)
        out.append((run(lambda: g.throw(StopIteration('s'))), taken()))
    return out, thrown(before, 6)


class Resource:
    def __init__(self, name):
        self.name = name

    def __enter__(self):
        D.log.append(('enter', self.name))
        return self

    def __exit__(self, t, v, tb):
        D.log.append(('exit', self.name, t and t.__name__))
        return t is KeyError


def with_body(n):
    with Resource('a') as r:
        x = yield r.name
        D.log.append(('sent', x))
        yield n
    yield 'out'


def with_blocks(n):
    before = throws()
    out = []
    for i in range(3):
        g = with_body(n)
        next(g)
        out.append((run(lambda: g.throw(KeyError(i))), taken()))
        g = with_body(n)
        next(g)
        out.append((run(lambda: g.throw(ValueError(i))), taken()))
        g = with_body(n)
        next(g)
        g.send('s')
        out.append((run(g.close), taken()))
    return out, compiled(with_body), thrown(before, 9)


@contextlib.contextmanager
def managed(name):
    D.log.append(('enter', name))
    try:
        yield name
    except KeyError as e:
        D.log.append(('suppressed', str(e)))
    finally:
        D.log.append(('exit', name))


def contextmanagers(n):
    before = throws()
    out = []
    for i in range(n):
        with managed(i) as v:
            out.append(v)
        with managed(i):
            raise KeyError(i)
        try:
            with managed(i):
                raise ValueError(i)
        except ValueError as e:
            out.append((str(e), tb_of(e), e.__context__))
        out.append(taken())
    return out, compiled(managed.__wrapped__), thrown(before, 2 * n)


def inner(n):
    try:
        yield n
        yield n + 1
    except KeyError:
        D.log.append('inner caught')
    finally:
        D.log.append('inner finally')
    yield 'inner'


def outer(n):
    r = 'outer'
    try:
        r = yield from inner(n)
    except ValueError:
        D.log.append('outer caught')
    finally:
        D.log.append('outer finally')
    yield r


def yield_from(n):
    # CPython throws into the inner generator first, then into the outer
    before = throws()
    out = []
    for i in range(3):
        g = outer(n)
        next(g)
        out.append((g.throw(KeyError(i)), taken()))
        out.append((run(lambda: g.throw(ValueError(i))), taken()))
        out.append((run(lambda: next(g)), taken()))
        g = outer(n)
        next(g)
        out.append((run(g.close), taken()))
    return out, compiled(inner, outer), thrown(before, 15)


class Step:
    def __await__(self):
        return (yield 'step')


async def coro_body(n):
    try:
        x = await Step()
        D.log.append(('got', x))
        await Step()
    except ValueError as e:
        D.log.append(('caught', str(e)))
        return 'handled'
    finally:
        D.log.append('finally')


def coroutines(n):
    before = throws()
    out = []
    for i in range(3):
        c = coro_body(n)
        out.append(c.send(None))
        out.append(c.send('x'))
        out.append((run(lambda: c.throw(ValueError(i))), taken()))
        c = coro_body(n)
        c.send(None)
        out.append((run(c.close), taken()))
    return out, compiled(coro_body), thrown(before, 9)


def exc_info_in(n):
    seen = None
    try:
        yield n
    except ValueError:
        seen = repr(sys.exc_info()[1])
    yield seen
    yield repr(sys.exc_info()[1])


def exception_state(n):
    before = throws()
    out = []
    for i in range(3):
        g = exc_info_in(n)
        next(g)
        try:
            raise KeyError('outside')
        except KeyError:
            out.append(g.throw(ValueError(i)))
            out.append(repr(sys.exc_info()[1]))
        out.append(next(g))
        out.append(run(lambda: next(g)))
    return out, compiled(exc_info_in), thrown(before, 3)


SAVED = []


def keeps_caught(n):
    total = n
    try:
        yield total
    except ValueError as e:
        SAVED.append(e)
    total += 10
    try:
        raise KeyError(total)
    except KeyError as e:
        SAVED.append(e)
    total += 1
    word = 'w%d' % total
    return word


def tb_locals(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        if tb.tb_frame.f_code is keeps_caught.__code__:
            out.append(sorted((k, v) for k, v in tb.tb_frame.f_locals.items()
                              if k != 'e'))
        tb = tb.tb_next
    return out


def ended_locals(n):
    # an exception the generator caught keeps its frame: once the generator
    # has ended, its locals are as it ended
    before = throws()
    out = []
    for i in range(3):
        g = keeps_caught(n + i)
        next(g)
        out.append(run(lambda: g.throw(ValueError(i))))
        out.append([tb_locals(e) for e in SAVED])
        del SAVED[:]
    return out, compiled(keeps_caught), thrown(before, 3)


EVENTS = []


def _tracer(frame, event, arg):
    if frame.f_code is handler.__code__:
        EVENTS.append((event, frame.f_lineno,
                       arg[0].__name__ if event == 'exception' else None))
    return _tracer


def traced(n):
    out = []
    g = handler(n)
    next(g)
    sys.settrace(_tracer)
    try:
        out.append(g.throw(ValueError('v')))
        out.append(run(lambda: g.throw(KeyError('k'))))
    finally:
        sys.settrace(None)
    out.append(EVENTS[:])
    del EVENTS[:]
    taken()
    return out


CASES = [
    ('caught', [(2,)], {}),
    ('reraised', [(2,)], {}),
    ('unhandled', [(2,)], {}),
    ('closing', [(2,)], {}),
    ('stop_iteration', [(2,)], {}),
    ('with_blocks', [(2,)], {}),
    ('contextmanagers', [(3,)], {}),
    ('yield_from', [(2,)], {}),
    ('coroutines', [(2,)], {}),
    ('exception_state', [(2,)], {}),
    ('ended_locals', [(2,)], {}),
    ('traced', [(2,)], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, ENDED, IDENTITY
CASES = marked(CASES, {
    'ended_locals': ENDED,
    'reraised': IDENTITY,
    'unhandled': IDENTITY,
})
