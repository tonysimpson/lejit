# A compiled generator resumed by C code (sum, deque), so through the eval
# hook (eval_hook.c:face_step): each resume counts a level of recursion as
# ceval does, and leaves the run to ceval while an event is flagged
# (signals, KeyboardInterrupt) or a tool is monitoring.
import collections, itertools, signal, sys


def compiled(*fns):
    lejit = sys.modules.get('lejit')
    # the plain run imports lejit too, without starting it (_py_count_own);
    # a release build can't say what compiled
    if (lejit is None or not lejit._started or
            not hasattr(lejit._core, '_code_info')):
        return True
    return all(lejit._core._code_info(f.__code__) == 'compiled'
               for f in fns)


# Each level is one generator frame, resumed by sum. The handler around its
# yields keeps sum() from running it fused into itself.
def nest(k):
    try:
        if k:
            yield sum(nest(k - 1))
        yield 1
    finally:
        pass


def deepest(limit):
    old = sys.getrecursionlimit()
    sys.setrecursionlimit(limit)
    try:
        k = 1
        while True:
            try:
                sum(nest(k))
            except RecursionError as e:
                return k, str(e)
            k += 1
    finally:
        sys.setrecursionlimit(old)


# RecursionError at the same level as in CPython. Before sys.monitoring
# came, CPython counted C calls and Python frames in one count, which
# compiled code counts less of (the depth differs); since, Python frames
# have a count of their own.
def recursion_depth():
    if not hasattr(sys, 'monitoring'):
        return None
    out = []
    for limit in (60, 90, 60):
        out.append(deepest(limit))
        out.append(sum(nest(20)))
    return out, compiled(nest)


# With no Python limit in reach, C's own check stops the nesting before the
# stack runs out (since sys.monitoring came; before, plain CPython crashes
# here), at the same depth where C counts levels. Where it measures the
# stack instead, the depth comes out only about the same (stack_charged), so
# only the error is compared. The error branch is first compiled there.
def stack_limit():
    if not hasattr(sys, 'monitoring'):
        return None
    try:
        import _testinternalcapi
    except ImportError:
        _testinternalcapi = None
    stack_measured = hasattr(_testinternalcapi, 'get_stack_margin')
    old = sys.getrecursionlimit()
    try:
        sys.setrecursionlimit(10 ** 7)
        k = 1000
        while k < 10 ** 6:
            try:
                sum(nest(k))
            except RecursionError:
                depth = 'stopped' if stack_measured else k
                return depth, sum(nest(30)), compiled(nest)
            k *= 2
        return 'no error'
    finally:
        sys.setrecursionlimit(old)


# Where C's check measures the stack, RecursionError through sum() comes at
# about CPython's depth: compiled levels are charged what ceval's would take
# (mechanisms/recursion.h), so a 1 MiB thread stops before 3,500 levels
# (plain about 1,200; uncharged, compiled levels of 64 bytes reach 15,000).
def sum_nest(k):
    yield sum(sum_nest(k - 1)) if k else 1


def stack_charged():
    try:
        import _testinternalcapi
    except ImportError:
        return None
    if not hasattr(_testinternalcapi, 'get_stack_margin'):
        return None
    import threading
    out = []

    def run():
        old = sys.getrecursionlimit()
        sys.setrecursionlimit(10 ** 6)
        k = 100
        try:
            while True:
                next(sum_nest(k))
                k += 100
        except RecursionError:
            out.append(k < 3500)
        finally:
            sys.setrecursionlimit(old)
    size = threading.stack_size(1 << 20)
    try:
        t = threading.Thread(target=run)
        t.start()
        t.join()
    finally:
        threading.stack_size(size)
    return out, compiled(sum_nest)


# Signals arrive while C code resumes a compiled generator for ever: the
# handler runs, and KeyboardInterrupt ends the loop.
def counting(box):
    n = 0
    while not box.get('stop'):
        n += 1
        yield n


# Runs counting once to its end first, so that it is compiled before the
# timer is armed. A resume with a signal flagged is left to ceval, so if the
# timer fired before counting's first resume (a busy machine), the handler
# would end the loop in that resume and counting would never compile.
def start_counting(box):
    collections.deque(counting({'stop': True}), maxlen=0)
    signal.setitimer(signal.ITIMER_REAL, 0.002)
    collections.deque(counting(box), maxlen=0)


def handler_runs():
    box = {}

    def handle(signum, frame):
        box['stop'] = True
    old = signal.signal(signal.SIGALRM, handle)
    try:
        start_counting(box)
        return 'stopped', compiled(counting)
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, old)


def keyboard_interrupt():
    old = signal.signal(signal.SIGALRM, signal.default_int_handler)
    try:
        try:
            start_counting({})
        except KeyboardInterrupt:
            return 'interrupted', compiled(counting)
        return 'not interrupted'
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, old)


# sys.monitoring switched on between resumes: the resumes after it give
# their events.
def watched(n):
    for i in range(n):
        yield i


def monitored(n):
    mon = sys.monitoring
    tool = mon.PROFILER_ID
    me = watched.__code__
    events = []
    mon.use_tool_id(tool, 'test')
    mon.register_callback(
        tool, mon.events.PY_RESUME,
        lambda code, off: events.append('resume') if code is me else None)
    mon.register_callback(
        tool, mon.events.PY_YIELD,
        lambda code, off, value: events.append('yield')
        if code is me else None)
    try:
        g = watched(n)
        total = next(g) + next(g)
        mon.set_events(tool, mon.events.PY_RESUME | mon.events.PY_YIELD)
        total += sum(g)
    finally:
        mon.set_events(tool, 0)
        mon.free_tool_id(tool)
    return total, events


def monitoring_between_resumes(n):
    if not hasattr(sys, 'monitoring'):
        return None
    return [monitored(n) for k in range(3)], compiled(watched)


# A resume from C refused at the recursion limit ends the generator as
# ceval's does, raising there: the paused frame it clears still holds its
# stack items (two loops' iterators), which go with it.
def pairs(seq):
    for x in seq:
        for y in seq:
            yield x * 10 + y


def resumed_at(depth, g):
    if depth:
        return resumed_at(depth - 1, g)
    return list(itertools.islice(g, 1))


def refused_resume(n):
    g = pairs(list(range(n)))
    got = [next(g)]
    refused = False
    old = sys.getrecursionlimit()
    sys.setrecursionlimit(80)
    try:
        for depth in range(200):
            try:
                got += resumed_at(depth, g)
            except RecursionError:
                refused = True
                break
    finally:
        sys.setrecursionlimit(old)
    every = [x * 10 + y for x in range(n) for y in range(n)]
    return (refused, got == every[:len(got)], list(g), g.gi_frame,
            compiled(pairs))


# Python's view of generators stepped from C, nested: their frames from
# sys._getframe, with lines and locals, and a traceback through them, seen
# from the innermost while each outer one is in the middle of its step.
def frame_view():
    f = sys._getframe(1)
    out = []
    while f is not None and f.f_code.co_name != 'faces_seen':
        out.append((f.f_code.co_name, f.f_lineno,
                    sorted(k for k in f.f_locals if k != 'self')))
        f = f.f_back
    return out


def raised_through(k):
    try:
        list(failing(k))
    except ValueError as e:
        tb, lines = e.__traceback__, []
        while tb is not None:
            lines.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
            tb = tb.tb_next
        return lines


def failing(k):
    if k:
        yield from list(failing(k - 1))
    raise ValueError(k)


def viewed(k, outer):
    level = k * 10
    if k:
        yield list(viewed(k - 1, outer))
    else:
        yield frame_view()
        yield [g.gi_running for g in outer]
        yield raised_through(2)


def faces_seen(n):
    outer = []
    g = viewed(3, outer)
    outer.append(g)
    return [list(g) for _ in range(1)] + [compiled(viewed)] * (n > 0)


def _feature(name):
    try:
        import lejit._core
    except ImportError:
        return False
    return bool(dict(lejit._core._build['features']).get(name))


def _py_count_own():
    return _feature('LE_HAS_PY_RECURSION_REMAINING')


UNCOUNTED = ("a consumer standin's generator steps take no C recursion "
             "count, so nesting through sum() never raises RecursionError")


CASES = [
    ('recursion_depth', [()],
     {'xfail': "after a lowered limit, generator resumes from the sum "
               "standin's loop go deeper than CPython's"}
     if _py_count_own() else {}),
    ('stack_limit', [()],
     {'xfail': UNCOUNTED}
     if _py_count_own() else {}),
    ('stack_charged', [()],
     {'xfail': UNCOUNTED}
     if _feature('LE_HAS_C_STACK_SOFT_LIMIT') else {}),
    ('handler_runs', [()], {}),
    ('keyboard_interrupt', [()], {}),
    ('monitoring_between_resumes', [(10,)], {}),
    ('refused_resume', [(30,)], {}),
    ('faces_seen', [(1,)], {}),
]
