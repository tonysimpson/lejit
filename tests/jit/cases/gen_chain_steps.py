# A paused chain of yield froms is stepped at its innermost generator,
# the levels between it and the one stepped skipped. Each case checks that
# what Python sees from inside such a step is CPython's: the frames above
# the innermost, the recursion depth, a skipped level's frame cleared or
# its locals written, a handled exception of a level, and tools started
# from inside the innermost. A chain is stepped at its innermost only when
# compiled code steps its top, so the cases step chains with for loops of
# their own: list() and other C consumers make the top a real generator.
import dis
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


def frames_seen(f, levels=8):
    out = []
    while f is not None:
        c = f.f_code
        out.append((c.co_name, f.f_lineno - c.co_firstlineno,
                    f.f_lasti >= 0))
        if len(out) == levels:
            break
        f = f.f_back
    return out


def looking(n, levels=8):
    for i in range(n):
        yield frames_seen(sys._getframe(1), levels)


def nest(n, inner):
    if n:
        yield from nest(n - 1, inner)
    else:
        yield from inner


# the frames above the innermost: names, lines and places of every level.
# A frame object of the chain's top makes the top a real generator, which
# isn't stepped at its innermost, so the compiled loop's rounds look only
# at the levels below it; list()'s look at all of them.
def frames(n):
    out = []
    for _ in range(3):
        seen = []
        for x in nest(4, looking(n, 4)):
            seen.append(x)
        out.append(seen)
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


# with overflowing's chain stepped by a compiled loop; depth_leaf walks to
# the top's frame, which makes the top real, so list() steps its chain
def depth(n):
    out = [list(nest(6, depth_leaf(n))) for _ in range(3)]
    old = sys.getrecursionlimit()
    sys.setrecursionlimit(200)
    try:
        for _ in range(3):
            seen = []
            for x in nest(20, overflowing(n)):
                seen.append(x)
            out.append(seen)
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
    old, err = sys.getrecursionlimit(), sys.stderr
    seen = []
    g = nest(levels, counting())
    if real:
        kept.append(g)
    # where the chain raises, the levels below the one that raised close
    # at the low limit and raise too, which CPython reports on stderr,
    # naming objects by address
    sys.stderr = None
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
        sys.stderr = err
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
        seen = []
        for x in nest(3, holder(n, clearing(n))):
            seen.append(x)
        out.append(seen)
        seen = []
        for x in nest(3, holder(n, writing(n))):
            seen.append(x)
        out.append(seen)
    return out


def raising(n):
    yield 1
    yield 2
    raise KeyError(n)


# a kept frame of a skipped level, then throw and close into the chain; a
# generator a local holds is real, so these steps aren't at the innermost.
# Then an exception out of the innermost in a step, and a stepped chain
# dropped by the loop's break.
def thrown(n):
    out = []
    for _ in range(3):
        seen = []
        try:
            for x in nest(3, holder(n, raising(n))):
                seen.append(x)
        except KeyError as e:
            seen.append(('raised', repr(e)))
        out.append(seen)
        seen = []
        for x in nest(3, holder(n, raising(n))):
            seen.append(x)
            if x == 2:
                break
        out.append(seen)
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
# that the chain is stepped at its innermost once warm). With no levels
# above, the frame is of the generator the loop steps, which paused.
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
    for i in range(400):
        out, keep = [], []
        for x in nest(i % 2 * 3, holder(n, keeping(n, keep))):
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
    out = []
    for _ in range(3):
        seen = []
        for x in nest(3, in_except(n, exc_leaf(n))):
            seen.append(x)
        out.append(seen)
    return out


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
    out = []
    for _ in range(3):
        seen = []
        for x in nest(3, profiling(n, log)):
            seen.append(x)
        out.append(seen)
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
            seen = []
            for x in nest(3, monitoring(n, mon, tool)):
                seen.append(x)
            out.append(seen)
            seen = []
            for x in nest(3, local_monitoring(n, mon, tool)):
                seen.append(x)
            out.append(seen)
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
        # stepped at its innermost, then dropped by the loop's break
        for x in noting(n, 'f'):
            if x == 2:
                break
        LOG.append('broken')
    return LOG[:]


# chains whose shape changes at every step: a tree walked by a yield from
# at each node, deepening and ending as the walk goes; two walks stepped
# in turn; one broken off, then another walked
class Node:
    def __init__(self, left, value, right):
        self.left = left
        self.value = value
        self.right = right

    def __iter__(self):
        if self.left:
            yield from self.left
        yield self.value
        if self.right:
            yield from self.right


def tree(lo, hi):
    if lo >= hi:
        return None
    mid = (lo + hi) // 2
    return Node(tree(lo, mid), mid, tree(mid + 1, hi))


def walk(t):
    yield from t


def walks(n):
    t, u = tree(0, n), tree(100, 100 + n)
    out = []
    for _ in range(3):
        seen = []
        for x in t:
            seen.append(x)
        out.append(seen)
        seen = []
        g = walk(u)
        for x in walk(t):
            seen.append((x, next(g)))
        out.append(seen)
        seen = []
        for x in t:
            seen.append(x)
            if x == n // 3:
                break
        for x in u:
            seen.append(x)
        out.append(seen)
    return out, compiled(Node.__iter__)


# a tree made in the loop's own function and walked at once, with
# collections frequent: one is often due as a walk's first step comes,
# which handles it and goes on, its generators kept as they would be
# with none due; under LeJIT none of them gets a generator of its own once
# the loop is warm
def escapes():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return 0
    return lejit._core._stats()['gen_real']


def collected_first(n):
    old = gc.get_threshold()
    gc.set_threshold(1)
    try:
        out, before = [], 0
        for i in range(4):
            # the first round's loop runs before its code is warm
            if i == 1:
                before = escapes()
            t = tree(i, i + n)
            seen = []
            for x in t:
                seen.append(x)
            out.append(seen)
        return out, escapes() - before
    finally:
        gc.set_threshold(*old)


# a tool turned on inside the innermost of a chain reaches the outer
# levels, already running compiled, only once the hand-off can take a
# running generator body: until then they miss their events
RUNNING_WHY = 'a tool turned on reaches no running generator body yet'
# a profile function sees the outer levels' yields itself where they are
# SEND's loop, which goes through the inner's step each time
# where yield from is its own opcode, holding its iterator on the value
# stack while it waits
KEPT_FRAMES = ({'xfail': 'gc.get_referents() of the frame object of a '
                         'level of a yield-from chain, not its top, leaves '
                         'out the iterator its yield from holds'}
               if 'YIELD_FROM' in dis.opmap else {})
PROFILED = {'xfail': RUNNING_WHY} if 'YIELD_FROM' in dis.opmap else {}
MONITORED = {'xfail': RUNNING_WHY} if hasattr(sys, 'monitoring') else {}

CASES = [
    ('frames', [(3,)], {}),
    ('depth', [(3,)], {}),
    ('too_deep', [(1,)], {'leaks': 'a RecursionError out of a chain of '
                          'generators deeper than the limit leaks on 3.11'}),
    ('lowered_limit', [(30,)], {}),
    ('skipped_frames', [(3,)], {}),
    ('thrown', [(3,)], {}),
    ('kept_frames', [(3,)], KEPT_FRAMES),
    ('handled', [(2,)], {}),
    ('profiled', [(1,)], PROFILED),
    ('monitored', [(1,)], MONITORED),
    ('drops', [(4,)], {}),
    ('walks', [(40,)], {}),
    ('collected_first', [(40,)],
     {'checked': 'reads lejit._core._stats'}),
]
