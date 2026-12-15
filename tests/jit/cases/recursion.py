# Where RecursionError comes: compiled calls and inlined frames count no
# depth, but compare the stack with a mark, and ceval's count is brought
# up to date where compiled code enters C.
import re
import sys
import threading
from not_inlined import not_inlined
# imported before LeJIT starts, as CPython's test runner does here: each
# has a depth reader of CPython's tests, which LeJIT finds
try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None
try:
    import _testcapi
except ImportError:
    _testcapi = None


def down(n):
    return down(n + 1) + 1


# no comparison: CPython's int compare counts a level of its own and names
# itself in the message ("in comparison"), compiled code's doesn't
def depth(n):
    if not n:
        return 0
    return depth(n - 1) + 1


def limit_reached():
    try:
        down(0)
    except RecursionError as e:
        return str(e)
    return 'no error'


# RecursionError with CPython's message, and the depth is given back: the
# program can recurse again afterwards, and overflow again at the limit
def recursion_error_recovers():
    out = []
    for i in range(3):
        out.append(limit_reached())
        out.append(depth(500))
    return out


# the limit is read at run time: lowered and raised after compilation
def limit_changed_at_run_time():
    old = sys.getrecursionlimit()
    out = [depth(400)]
    try:
        sys.setrecursionlimit(200)
        try:
            out.append(depth(400))
        except RecursionError as e:
            out.append(str(e))
        sys.setrecursionlimit(5000)
        out.append(depth(2000))
        out.append(limit_reached())
    finally:
        sys.setrecursionlimit(old)
    out.append(depth(400))
    return out


def helper(n):
    return n + 1


# the handler at the limit calls on (CPython allows 50 more calls while
# 'overflowed' is set); leaving clears it, so a second overflow raises again
# instead of running on to "Cannot recover from stack overflow"
def handle_at_limit(n):
    try:
        return handle_at_limit(n + 1)
    except RecursionError:
        helper(n)
        depth(10)
        return 'handled'


def overflow_handled_twice():
    return [handle_at_limit(0), handle_at_limit(0), limit_reached()]


def raise_down(n):
    if not n:
        raise ValueError('bottom')
    try:
        return raise_down(n - 1)
    except ValueError:
        if n % 3:
            raise
        return n


def wrap_down(n):
    try:
        return wrap_down(n + 1)
    except RecursionError:
        raise
    except ValueError:
        return -1


# recursion through exceptions: raised and caught at many levels, and a
# RecursionError re-raised by every level on the way out
def recursion_through_exceptions():
    out = [raise_down(10), raise_down(200)]
    try:
        wrap_down(0)
    except RecursionError as e:
        out.append(str(e))
    out.append(depth(500))
    return out


@not_inlined
def base_case():
    return 0


def step(f, n):                       # inlined: a level of its own
    return f(n - 1) + 1


def through_inlined(n):
    if not n:
        return base_case()
    return step(through_inlined, n)


def ping(me, other, n):               # each inlined into the other
    if not n:
        return other(None, None, -1)
    if n < 0:
        return base_case()
    return other(other, me, n - 1) + 1


def pong(me, other, n):
    if not n:
        return other(None, None, -1)
    if n < 0:
        return base_case()
    return other(other, me, n - 1) + 1


def through_ping(n):
    return ping(ping, pong, n)


def nest_a(n):                       # each inlined into the one before
    if not n:
        return base_case()
    return nest_b(n) + 1


def nest_b(n):
    return nest_c(n) + 1


def nest_c(n):
    return nest_a(n - 1) + 1


def fails(n):                         # inlined, left by an exception
    raise ValueError(n)


# RecursionError may come a few levels off CPython's depth, up to the
# inlining depth: whether the Python levels on the stack where it came are
# within NEAR of the limit
NEAR = 8


def levels_at(e):
    levels = 0
    tb = e.__traceback__
    while tb is not None:
        levels += 1
        tb = tb.tb_next
    frame = sys._getframe(2)            # deepest's caller
    while frame is not None:
        levels += 1
        frame = frame.f_back
    return levels


def deepest(f):
    n = 1
    while True:
        try:
            f(n)
        except RecursionError as e:
            deepest.near = abs(levels_at(e) - sys.getrecursionlimit()) <= NEAR
            return n
        n += 1


# RecursionError comes near the limit with an inlined frame at every
# level that makes a compiled call, and the depth is given back by an
# inlined frame left by an exception
def inlined_levels_counted():
    old = sys.getrecursionlimit()
    try:
        sys.setrecursionlimit(150)
        first = deepest(through_inlined)
        for i in range(500):
            try:
                fails(i)
            except ValueError:
                pass
        near = deepest.near
        again = deepest(through_inlined)
        deepest(through_ping)
        return near, again == first, deepest.near
    finally:
        sys.setrecursionlimit(old)


# RecursionError comes near the limit through levels each of three frames
# inlined in one another, of which only the outermost tests the depth,
# and again at the same depth
def nested_inlined_limit():
    old = sys.getrecursionlimit()
    try:
        sys.setrecursionlimit(150)
        first = deepest(nest_a)
        near = deepest.near
        return near, deepest(nest_a) == first
    finally:
        sys.setrecursionlimit(old)


# Generators run from C in CPython (by sum(), next(), send()) and run
# directly by compiled code: each level is a call, then a generator, so
# only C's own check stops the nesting before the stack runs out (since
# sys.monitoring came; before, plain CPython crashes here). Each call
# catches RecursionError, so it is caught where raised. Where the check
# measures the stack, compiled levels take less of it and go far deeper
# than plain CPython's, so the levels run in a thread with a small stack;
# where it counts levels, the thread's stack is the default one, which
# the count fits. The thread gets the GIL when this one waits in join(),
# never by asking for it (the switch interval is far longer than this
# one runs), so no switch lands in the counted rounds' code.
def level_sum(k):
    try:
        return sum(nest_sum(k))
    except RecursionError:
        return -1


def nest_sum(k):
    yield level_sum(k - 1) if k else 1


# a generator's second step is run directly
def level_next(k):
    try:
        g = nest_next(k)
        next(g)
        return next(g)
    except RecursionError:
        return -1


def nest_next(k):
    yield 0
    yield level_next(k - 1) if k else 1


def level_send(k):
    try:
        g = nest_send(k)
        g.send(None)
        return g.send(None)
    except RecursionError:
        return -1


def nest_send(k):
    yield 0
    yield level_send(k - 1) if k else 1


def c_stack_limit():
    if not hasattr(sys, 'monitoring'):
        return None
    try:
        import _testinternalcapi
    except ImportError:
        _testinternalcapi = None
    stack_measured = hasattr(_testinternalcapi, 'get_stack_margin')
    out = []
    old_limit = sys.getrecursionlimit()
    old_size = threading.stack_size(1024 * 1024 if stack_measured else 0)
    old_interval = sys.getswitchinterval()
    sys.setrecursionlimit(10 ** 7)
    sys.setswitchinterval(100)
    try:
        def body():
            for f in (level_sum, level_next, level_send):
                out.append(f(10 ** 6))

        t = threading.Thread(target=body)
        t.start()
        t.join()
    finally:
        sys.setswitchinterval(old_interval)
        sys.setrecursionlimit(old_limit)
        threading.stack_size(old_size)
    return out


# Each level records how deep it is, then makes the next: by a compiled
# call, through C at every level (map, sorted's key), the two mixed, or
# through a generator stepped from its own stack. No comparison: CPython's
# counts a level of its own in some versions.
reached = 0


def call_down(n):
    global reached
    reached = n
    return call_down(n + 1)


def map_down(n):
    global reached
    reached = n
    return list(map(map_down, [n + 1]))


def sorted_down(n):
    global reached
    reached = n
    return sorted([n + 1], key=sorted_down)


def mixed_down(n):
    global reached
    reached = n
    if n % 3:
        return mixed_down(n + 1)
    return list(map(mixed_down, [n + 1]))


def gen_level(n):
    yield gen_down(n + 1)


def gen_down(n):
    global reached
    reached = n
    held = [gen_level(n)]                 # stepped from its own stack
    for x in held[0]:
        return x


def start_down(k, f):                     # k compiled levels, then f's
    if k:
        return start_down(k - 1, f)
    return f(0)


def how_deep(f, k):
    try:
        start_down(k, f)
    except RecursionError:
        return reached
    return None


def in_thread(fn):
    out = []
    t = threading.Thread(target=lambda: out.append(fn()))
    t.start()
    t.join()
    return out[0]


# the depth from deeper and deeper starts: the first from no start, and
# whether each later one comes at that depth, counting its start (two
# levels less on 3.7), or past it by at most as much again (in compiled
# code, at a mark that bigger levels before them placed)
def at_or_past(f, starts):
    first = how_deep(f, 0)
    return first, [first - 2 <= k + how_deep(f, k) <= 2 * first
                   for k in starts]


# CPython's depth however the levels are made, after the limit is lowered
# in compiled code, and in a new thread
def same_depth_every_way():
    old = sys.getrecursionlimit()
    out = []
    try:
        sys.setrecursionlimit(300)
        for f in (call_down, map_down, mixed_down):
            out.append(at_or_past(f, (40, 150)))
        out.append(in_thread(lambda: at_or_past(call_down, (150,))))
    finally:
        sys.setrecursionlimit(old)
    return out


gen_fresh = []     # made once: a thread more makes more objects


# Generator levels take less stack than the levels before them, so in
# compiled code their RecursionError can come a little past the limit, at
# a mark the earlier levels placed: whether it comes at the depth a new
# thread reaches from each start (two levels shallower), or past it by at
# most as many again; and whether the new thread's comes near the limit,
# each step two levels (gen_down's and gen_level's) after the start's
def gen_depth_at_or_past_limit():
    old = sys.getrecursionlimit()
    starts = (0, 40, 150)
    try:
        sys.setrecursionlimit(300)
        here = [how_deep(gen_down, k) for k in starts]
        if not gen_fresh:
            gen_fresh[:] = [in_thread(lambda: how_deep(gen_down, k))
                            for k in starts]
    finally:
        sys.setrecursionlimit(old)
    return ([abs(300 - (2 * fresh + k)) <= 2 * NEAR
             for fresh, k in zip(gen_fresh, starts)],
            [fresh - 2 <= r <= 2 * fresh
             for r, fresh in zip(here, gen_fresh)])


# the depth through sorted()'s key, from each start: LeJIT's comes later,
# as the compiled levels between entries from C are not counted
def sorted_depth():
    old = sys.getrecursionlimit()
    try:
        sys.setrecursionlimit(300)
        return [how_deep(sorted_down, k) for k in (0, 40, 150)]
    finally:
        sys.setrecursionlimit(old)


# test.support.get_recursion_depth: ceval's count, read from C, where
# CPython has a reader of it, else the frames walked
def recursion_depth():
    if hasattr(_testinternalcapi, 'get_recursion_depth'):
        depth = _testinternalcapi.get_recursion_depth()
    elif hasattr(_testcapi, 'get_recursion_depth'):
        depth = _testcapi.get_recursion_depth()
    else:
        depth = 0
        frame = sys._getframe()
        while frame is not None:
            depth += 1
            frame = frame.f_back
        frame = None
    return max(depth - 1, 1)


# sys.setrecursionlimit refuses a limit at or below the depth, counting
# the compiled levels (test_sys's test_setrecursionlimit_to_depth)
def refused_at_depth(depth, limit):
    if recursion_depth() >= depth:
        try:
            sys.setrecursionlimit(limit)
        except RecursionError as e:
            return bool(re.match('cannot set the recursion limit to [0-9]+ '
                                 'at the recursion depth [0-9]+: '
                                 'the limit is too low', str(e)))
        return 'not refused'
    return refused_at_depth(depth, limit)


def limit_refused_at_depth():
    old = sys.getrecursionlimit()
    try:
        sys.setrecursionlimit(1000)
        return [refused_at_depth(limit, limit)
                for limit in (10, 25, 50, 75, 100, 150, 200)]
    finally:
        sys.setrecursionlimit(old)


# the lowest limit sys.setrecursionlimit takes here, then n more
def set_relative_limit(n):
    depth = 1
    while True:
        try:
            sys.setrecursionlimit(depth)
        except RecursionError:
            depth += 1
        else:
            break
    sys.setrecursionlimit(depth + n)


def recurse_in_except():
    try:
        1 / 0
    except ZeroDivisionError:
        recurse_in_except()


def recurse_after_except():
    try:
        1 / 0
    except ZeroDivisionError:
        pass
    recurse_after_except()


def raised_below(k, f):
    if k:
        return raised_below(k - 1, f)
    try:
        f()
    except RecursionError:
        return 'raised'
    return 'returned'


# RecursionError only in the recursion, not in the few levels above it,
# with the limit a few levels past the depth (test_exceptions's
# test_recursion_in_except_handler; not its recursion in both the body
# and the handler, which stops CPython before 3.9)
def limit_just_past_depth():
    old = sys.getrecursionlimit()
    out = []
    try:
        set_relative_limit(10)
        for f in (recurse_in_except, recurse_after_except):
            try:
                out.append(raised_below(5, f))
            except RecursionError:
                out.append('raised above the recursion')
    finally:
        sys.setrecursionlimit(old)
    return out


def nest_pair(n):
    if n:
        return nest_other(n)
    return 'ok'


def nest_other(n):
    return nest_pair(n - 1)


# the levels the limit leaves, by test.support's count, can all be used
# (test_tomllib's test_inline_*_recursion_limit, through
# test.support.infinite_recursion)
def levels_left_usable():
    old = sys.getrecursionlimit()
    out = []
    try:
        sys.setrecursionlimit(max(recursion_depth() - 1, 1) + 100)
        available = sys.getrecursionlimit() - recursion_depth()
        out.append(nest_pair(available // 2 - 2))
        out.append(start_down(available - 5, lambda n: 'ok'))
    finally:
        sys.setrecursionlimit(old)
    return out


async def awaited_below():
    return 1


def coro_below(k, z=0):
    if k:
        return coro_below(k - 1, z=z)
    return awaited_below()


def plain_below(k, z=0):
    if k:
        return plain_below(k - 1, z=z)
    return k


# each depth from the last one that returned: the first that raises
def first_too_deep(f, lo, hi):
    for k in range(lo, hi):
        try:
            made = f(k)
        except RecursionError:
            return k
        if hasattr(made, 'close'):
            made.close()
    return None


# RecursionError at CPython's depth from recursion that went down, came
# back and goes down again, a level deeper each time, by keyword calls:
# the levels a walk counted out from a frame of an earlier descent are
# not used for the frame a later one put in its place
def deeper_each_time():
    old = sys.getrecursionlimit()
    try:
        sys.setrecursionlimit(150)
        return [first_too_deep(f, 80, 200)
                for f in (coro_below, plain_below)]
    finally:
        sys.setrecursionlimit(old)


LATER = ("an entry from C counts only its own level, so RecursionError may "
         "come later than CPython's (accepted, Tony 9 Dec 2026)")


CASES = [
    ('limit_refused_at_depth', [()], {
        'xfail': "ceval's count, which sys.setrecursionlimit's test of the "
                 "depth reads, lacks the compiled levels between entries "
                 "from C (accepted, Tony 9 Dec 2026)"}),
    ('limit_just_past_depth', [()], {}),
    ('levels_left_usable', [()], {}),
    ('same_depth_every_way', [()], {
        'xfail': "RecursionError comes deeper than CPython's through "
                 "list(map(f, ...)), the map standin's levels"}),
    ('gen_depth_at_or_past_limit', [()],
     {'objects': 'the levels past the limit make generators of their own'}),
    ('sorted_depth', [()], {'xfail': LATER}),
    ('recursion_error_recovers', [()], {}),
    ('limit_changed_at_run_time', [()], {}),
    ('overflow_handled_twice', [()], {}),
    ('recursion_through_exceptions', [()], {}),
    ('inlined_levels_counted', [()], {}),
    ('deeper_each_time', [()], {}),
    ('nested_inlined_limit', [()], {}),
    ('c_stack_limit', [()], {
        'skip': "the collector's walk of a million nested real generators "
                "(frames.c:le_gen_refs) is quadratic"}),
]
