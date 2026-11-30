# A paused chain of yield froms is stepped at its innermost generator,
# the levels between it and the one stepped skipped. Each case checks that
# what Python sees from inside such a step is CPython's: the frames above
# the innermost, the recursion depth, a skipped level's frame cleared or
# its locals written, a handled exception of a level, and tools started
# from inside the innermost.
import gc
import sys


def compiled(*fns):
    lejit = sys.modules.get('lejit')
    # a release build can't say what compiled
    if lejit is None or not hasattr(lejit._core, '_code_info'):
        return True
    return all(lejit._core._code_info(f.__code__) == 'compiled'
               for f in fns)


def run(f):
    try:
        return f()
    except Exception as e:
        return ('raised', type(e).__name__, str(e))


def frames_seen(f):
    out = []
    while f is not None and len(out) < 8:
        c = f.f_code
        out.append((c.co_name, f.f_lineno - c.co_firstlineno,
                    f.f_lasti >= 0, f.f_back is not None))
        f = f.f_back
    return out


def looking(n):
    for i in range(n):
        yield frames_seen(sys._getframe(1))


def nest(n, inner):
    if n:
        yield from nest(n - 1, inner)
    else:
        yield from inner


# the frames above the innermost: names, lines and places of every level
def frames(n):
    out = []
    for _ in range(3):
        out.append(list(nest(4, looking(n))))
    return out, compiled(nest)


# the depth seen from inside a step, and RecursionError at a low limit
def depth_leaf(n):
    for i in range(n):
        d = 0
        f = sys._getframe()
        while f is not None:
            d += 1
            f = f.f_back
        yield d


def deeper(k):
    if k:
        return deeper(k - 1)
    return k


def overflowing(n):
    yield 0
    for i in range(n):
        yield run(lambda: deeper(10 ** 6))


def depth(n):
    out = [list(nest(6, depth_leaf(n))) for _ in range(3)]
    old = sys.getrecursionlimit()
    sys.setrecursionlimit(200)
    try:
        for _ in range(3):
            out.append(list(nest(20, overflowing(n))))
    finally:
        sys.setrecursionlimit(old)
    return out


# a chain deeper than the limit
def too_deep(n):
    old = sys.getrecursionlimit()
    sys.setrecursionlimit(200)
    try:
        return [run(lambda: list(nest(300, depth_leaf(n)))) for _ in range(3)]
    finally:
        sys.setrecursionlimit(old)


# a paused chain stepped once the limit is lowered below its depth: its
# levels resumed as CPython's yield from resumes them, and a call from the
# innermost tested against the limit; the top a record or a real generator,
# stepped by a for loop or next()
def counting():
    yield 0
    yield 1
    yield run(lambda: deeper(1))


kept = []


def lowered(levels, how, real):
    f, here = sys._getframe(), 0
    while f is not None:
        f, here = f.f_back, here + 1
    old = sys.getrecursionlimit()
    seen = []
    g = nest(levels, counting())
    if real:
        kept.append(g)
    try:
        if how == 'for':
            for x in g:
                seen.append(x)
                sys.setrecursionlimit(here + 10)
        else:
            seen.append(next(g))
            sys.setrecursionlimit(here + 10)
            seen.append(next(g))
            seen.append(next(g))
    except RecursionError as e:
        seen.append(('RecursionError', str(e)))
    finally:
        sys.setrecursionlimit(old)
        kept.clear()
    return seen


# the last round's: before nest is compiled, its yield from is ceval's
# under an eval hook, which steps through C and tests the limit
def lowered_limit(levels):
    for _ in range(3):
        out = [lowered(levels, how, real) for how in ('for', 'next')
               for real in (False, True)]
    return out, compiled(nest)


# a skipped level's frame, asked for from inside, cleared or written
def frame_of(level, n):
    f = sys._getframe(1)
    for _ in range(level):
        f = f.f_back
    return f


def clearing(n):
    yield 1
    f = frame_of(2, n)
    yield run(f.clear)
    yield 2


def writing(n):
    yield 1
    f = frame_of(2, n)
    yield sorted(f.f_locals)
    try:
        f.f_locals['n'] = 99
    except Exception as e:
        yield type(e).__name__
    yield 2


def holder(n, inner):
    r = yield from inner
    yield ('n', n)
    return r


def skipped_frames(n):
    out = []
    for _ in range(3):
        out.append(list(nest(3, holder(n, clearing(n)))))
        out.append(list(nest(3, holder(n, writing(n)))))
    return out


# a kept frame of a skipped level, then throw and close into the chain
def thrown(n):
    out = []
    for _ in range(3):
        g = nest(3, holder(n, looking(5)))
        out.append(next(g))
        f = g.gi_frame
        out.append(next(g))
        out.append(run(lambda: g.throw(KeyError(n))))
        out.append(f.f_lineno - f.f_code.co_firstlineno)
        g = nest(3, holder(n, looking(5)))
        next(g)
        next(g)
        g.close()
        out.append(g.gi_frame is None)
    return out


# frames of skipped levels kept past the step that made them, seen from
# the loop that steps the chain: each is its generator's (a for loop, so
# that the chain is stepped at its innermost once warm)
def keeping(n, keep):
    for i in range(n):
        yield i
    keep.append(sys._getframe(1))
    keep.append(sys._getframe(2))
    yield n


def frame_seen(f):
    gen = getattr(f, 'f_generator', None)
    return (f.f_code.co_name,
            sorted(type(o).__name__ for o in gc.get_referents(f)),
            type(gen).__name__, gen is None or gc.is_tracked(gen))


def kept_frames(n):
    seen = []
    for _ in range(200):
        out, keep = [], []
        for x in nest(3, holder(n, keeping(n, keep))):
            out.append(x)
            if keep:
                out.append([frame_seen(f) for f in keep])
                del keep[:]
        if out not in seen:
            seen.append(out)
    return seen


# a level paused in an except block, its handled exception seen inside
def exc_leaf(n):
    for i in range(n):
        yield repr(sys.exc_info()[1])


def in_except(n, inner):
    try:
        raise ValueError(n)
    except ValueError:
        yield from inner
    yield repr(sys.exc_info()[1])


def handled(n):
    return [list(nest(3, in_except(n, exc_leaf(n)))) for _ in range(3)]


# tools started from inside the innermost, while the chain runs
def profiling(n, log):
    yield 0
    sys.setprofile(lambda f, ev, a: log.append((ev, f.f_code.co_name))
                   if f.f_code.co_name in ('nest', 'profiling') else None)
    yield 1
    sys.setprofile(None)
    yield 2


def profiled(n):
    log = []
    out = [list(nest(3, profiling(n, log))) for _ in range(3)]
    return out, log


def monitoring(n, mon, tool):
    yield 0
    mon.set_events(tool, mon.events.PY_YIELD | mon.events.PY_RESUME)
    yield 1
    mon.set_events(tool, 0)
    yield 2


def local_monitoring(n, mon, tool):
    yield 0
    mon.set_local_events(tool, nest.__code__, mon.events.PY_YIELD)
    yield 1
    mon.set_local_events(tool, nest.__code__, 0)
    yield 2


def monitored(n):
    if not hasattr(sys, 'monitoring'):
        return None
    mon = sys.monitoring
    tool = mon.DEBUGGER_ID
    events = []
    mon.use_tool_id(tool, 'test')
    mon.register_callback(
        tool, mon.events.PY_RESUME,
        lambda c, off: events.append(('resume', c.co_name)))
    mon.register_callback(
        tool, mon.events.PY_YIELD,
        lambda c, off, v: events.append(('yield', c.co_name, v)))
    try:
        out = []
        for _ in range(3):
            out.append(list(nest(3, monitoring(n, mon, tool))))
            out.append(list(nest(3, local_monitoring(n, mon, tool))))
    finally:
        mon.set_events(tool, 0)
        mon.set_local_events(tool, nest.__code__, 0)
        mon.free_tool_id(tool)
    return out, events


# the order things die in when a chain paused in a step is dropped
LOG = []


class Noted:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append(('del', self.name))


def noting(n, name):
    x = Noted(name)
    if n:
        yield from noting(n - 1, name + '>')
    else:
        yield 1
        yield 2


def drops(n):
    del LOG[:]
    for _ in range(3):
        g = noting(n, 'g')
        next(g)
        next(g)
        del g
        LOG.append('dropped')
    return LOG[:]


# where code has no co_lines, a profile function set inside a yield from
# chain two or more deep loses the innermost's next value
PROFILED = {} if hasattr(nest.__code__, 'co_lines') else {
    'xfail': 'a profile function set inside a chain of yield froms loses '
             'the next value'}

CASES = [
    ('frames', [(3,)], {}),
    ('depth', [(3,)], {}),
    ('too_deep', [(1,)], {'leaks': 'a RecursionError out of a chain of '
                          'generators deeper than the limit leaks on 3.11'}),
    ('lowered_limit', [(30,)], {}),
    ('skipped_frames', [(3,)], {}),
    ('thrown', [(3,)], {}),
    ('kept_frames', [(3,)], {}),
    ('handled', [(2,)], {}),
    ('profiled', [(1,)], PROFILED),
    ('monitored', [(1,)], {}),
    ('drops', [(4,)], {}),
]
