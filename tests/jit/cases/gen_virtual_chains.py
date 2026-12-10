# yield from inside a virtual generator: the generator it steps stays
# virtual too, its record held in the stepping one's frame while that one
# is paused, so a paused chain is records only. Each case checks that what
# Python sees is CPython's: values, sends and returns down the chain,
# exceptions and tracebacks through it, frames from inside it, the order
# things die in when the chain is dropped, closed or thrown into, and each
# way a generator of the chain is made real, followed by its use.
import gc, sys

LOG = []


class Noted:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append(('del', self.name))


def work(x):
    return x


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


def tb_names(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name,
                    tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno))
        tb = tb.tb_next
    return out


def caller_names(f):
    out = []
    while f is not None and len(out) < 5:
        out.append(f.f_code.co_name)
        f = f.f_back
    return out


# a tree whose __iter__ recurses by yield from, as pyperformance's
# generators benchmark does
class Tree:
    def __init__(self, left, value, right):
        self.left = left
        self.value = value
        self.right = right

    def __iter__(self):
        if self.left:
            yield from self.left
        yield work(self.value)
        if self.right:
            yield from self.right


def tree(values):
    if not values:
        return None
    i = len(values) // 2
    return Tree(tree(values[:i]), values[i], tree(values[i + 1:]))


def walk(t):
    out = []
    for x in t:
        out.append(x)
    return out


def trees(n):
    t = tree(list(range(n)))
    # a tree of one node may be compiled into walk's loop
    return [walk(t) for _ in range(3)], compiled(trees) and (
        n < 2 or compiled(Tree.__iter__))


# sends, return values and the chain's end
def leaf(n):
    got = []
    for i in range(n):
        got.append((yield work(i)))
    return ('leaf', got)


def mid(n):
    r = yield from leaf(n)
    yield r
    return 'mid'


def top(n):
    r = yield from mid(n)
    yield r


def sends(n):
    out = []
    for x in top(n):
        out.append(x)
    g = top(n)
    out.append(next(g))
    for i in range(n + 2):
        out.append(run(lambda: g.send(i * 10)))
    return out, compiled(leaf, mid, top)


# exceptions out of the innermost, caught and not
def raising_leaf(n):
    yield work(n)
    raise ValueError(n)


def catching_mid(n):
    try:
        yield from raising_leaf(n)
    except ValueError as e:
        yield ('caught', str(e), tb_names(e))
    yield from raising_leaf(n + 1)


def raises(n):
    out = []
    try:
        for x in catching_mid(n):
            out.append(x)
    except ValueError as e:
        out.append(('out', str(e), tb_names(e)))
    return out


def stopping_leaf(n):
    yield work(n)
    raise StopIteration('inside')


def stopping_top(n):
    yield from stopping_leaf(n)


def pep479(n):
    out = []
    try:
        for x in stopping_top(n):
            out.append(x)
    except RuntimeError as e:
        out.append((str(e), repr(e.__cause__), tb_names(e)))
    return out


# frames from the innermost body: its callers are the chain, then the
# consumer
def frame_leaf(n):
    for i in range(n):
        f = sys._getframe()
        yield work((caller_names(f), f.f_back.f_lineno -
                    f.f_back.f_code.co_firstlineno))


def frame_mid(n):
    yield from frame_leaf(n)


def frame_top(n):
    yield from frame_mid(n)


def frames(n):
    out = []
    for x in frame_top(n):
        out.append(x)
    return out


# a frame object of a generator of the chain kept while it is paused
KEPT = []


def keeping_leaf(n):
    KEPT.append(sys._getframe(1))
    for i in range(n):
        yield work(i)


def keeping_top(n):
    q = Noted('top_local')
    yield from keeping_leaf(n)
    yield 'end'


def kept_frames(n):
    out = []
    LOG.clear()
    for x in keeping_top(n):
        f = KEPT[-1]
        out.append((x, f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
                    sorted(f.f_locals)))
    f = KEPT.pop()
    out.append((list(LOG), f.f_code.co_name))
    del f
    return out


# dropped, closed and thrown into while paused deep in the chain
def finally_leaf(n):
    a = Noted('leaf_local')
    try:
        for i in range(n):
            yield work(i)
    finally:
        LOG.append('leaf finally')


def finally_mid(n):
    b = Noted('mid_local')
    try:
        yield from finally_leaf(n)
    finally:
        LOG.append('mid finally')


def plain_leaf(n):
    a = Noted('plain_leaf')
    for i in range(n):
        yield work(i)


def plain_mid(n):
    b = Noted('plain_mid')
    yield from plain_leaf(n)


def drops(n):
    out = []
    LOG.clear()
    for x in finally_mid(n):
        if x == 1:
            break
    out.append(list(LOG))
    LOG.clear()
    for x in plain_mid(n):
        if x == 1:
            break
    out.append(list(LOG))
    LOG.clear()
    for x in plain_mid(n):
        pass
    out.append(list(LOG))
    LOG.clear()
    try:
        for x in finally_mid(n):
            work(1) // 0
    except ZeroDivisionError:
        out.append(list(LOG))
    LOG.clear()
    return out


def catching_leaf(n):
    for i in range(n):
        try:
            yield work(i)
        except KeyError as e:
            LOG.append(('leaf caught', str(e)))
            yield 'after'


def closes(n):
    out = []
    LOG.clear()
    g = finally_mid(n)
    out.append(next(g))
    g.close()
    out.append((list(LOG), g.gi_frame))
    LOG.clear()
    g = plain_mid(n)
    out.append(next(g))
    out.append(type(g.gi_yieldfrom).__name__)
    out.append(g.gi_yieldfrom.gi_code.co_name)
    out.append(g.gi_yieldfrom.gi_frame.f_lineno -
               plain_leaf.__code__.co_firstlineno)
    out.append(next(g))
    del g
    out.append(list(LOG))
    LOG.clear()
    g = top_catching(n)
    out.append(next(g))
    out.append(g.throw(KeyError('k')))
    out.append(next(g))
    out.append(run(lambda: g.throw(ValueError('v'))))
    out.append(list(LOG))
    return out


def top_catching(n):
    yield from catching_leaf(n)


# made real while paused: the generator that steps the chain is stored,
# then each use of it and of the one it steps
HELD = []


def holds(n):
    out = []
    g = plain_mid(n)
    for x in g:
        out.append(x)
        if x == 1:
            HELD.append(g)
            break
    g = HELD.pop()
    inner = g.gi_yieldfrom
    out.append((g.gi_running, inner.gi_running, inner.gi_code.co_name,
                sorted(inner.gi_frame.f_locals)))
    out.append(list(g))
    out.append(run(lambda: next(inner)))
    out.append(gc.is_tracked(inner))
    return out


# tracing started from the innermost body: the chain goes on in ceval
def tracing_leaf(n):
    yield work(1)
    sys.settrace(lambda *a: None)
    yield 2
    sys.settrace(None)
    yield caller_names(sys._getframe())


def tracing_top(n):
    yield from tracing_leaf(n)
    yield 'top'


# the same once the chain has paused and been resumed
def later_tracing_leaf(n):
    for i in range(n):
        yield work(i)
    sys.settrace(lambda *a: None)
    yield 'traced'
    sys.settrace(None)
    yield caller_names(sys._getframe())


def later_tracing_top(n):
    yield from later_tracing_leaf(n)
    yield caller_names(sys._getframe())


def traces(n):
    out = []
    for x in tracing_top(n):
        out.append(x)
    sys.settrace(None)
    for x in later_tracing_top(n):
        out.append(x)
    sys.settrace(None)
    return out


# a chain as deep as the recursion allows a run of
def chain(n):
    if n > 0:
        yield from chain(n - 1)
    yield work(n)


def deep(n):
    return walk(chain(n))


# objects sent down the chain by send(): the one the body keeps is the
# one sent, and once the chain has gone nothing more holds it
def keeper():
    got = []
    while True:
        x = yield len(got)
        if x is None:
            return got
        got.append(x)


def passes_on():
    r = yield from keeper()
    yield r


def sent_objects(n):
    objs = [[i] for i in range(n)]
    before = [sys.getrefcount(objs[i]) for i in range(n)]
    g = passes_on()
    out = [next(g)]
    for i in range(n):
        out.append(g.send(objs[i]))
    r = g.send(None)
    out.append([r[i] is objs[i] for i in range(n)])
    del r, g
    out.append([sys.getrefcount(objs[i]) - before[i] for i in range(n)])
    return out, compiled(keeper, passes_on)


# paused by ceval (tracing on) inside a yield from, then resumed compiled:
# what is under the value is ceval's, a list and its index included
def from_items(items):
    yield 'start'
    yield from items
    yield from (x for x in items)
    yield 'end'


def ceval_paused(n):
    out = []
    for k in (2, n + 2):
        g = from_items(list(range(n)))
        sys.settrace(lambda *a: None)
        try:
            out.append([next(g) for _ in range(k)])
        finally:
            sys.settrace(None)
        out.append(list(g))
    return out


# tracing, or a code's own sys.monitoring events, switched on between two
# resumes of a paused chain: a step down the chain tests them once, at its
# top, and also tests the events of each generator whose code isn't the
# code of the generator stepping it
def chain_tracer(log, codes):
    def tracer(frame, event, arg):
        if frame.f_code in codes:
            log.append((event, frame.f_code.co_name,
                        frame.f_lineno - frame.f_code.co_firstlineno))
    return tracer


# each walk makes its generator itself, as one passed to it would be made
# real
def traced_steps(k, log, codes):
    if k == 2:
        sys.settrace(chain_tracer(log, codes))
    elif k == 4:
        sys.settrace(None)


def traced_walks(t, n, log, codes):
    out = []
    try:
        k = 0
        for x in t:
            out.append(x)
            k += 1
            traced_steps(k, log, codes)
        k = 0
        for x in top(n):
            out.append(x)
            k += 1
            traced_steps(k, log, codes)
    finally:
        sys.settrace(None)
    return out


def tracing_between(n):
    log = []
    codes = (Tree.__iter__.__code__, leaf.__code__, mid.__code__,
             top.__code__)
    t = tree(list(range(n)))
    # again once the chain's code has compiled
    return [traced_walks(t, n, log, codes) for _ in range(3)], log


def watched_steps(k, mon, tool, code):
    if k == 2:
        mon.set_local_events(tool, code,
                             mon.events.PY_RESUME | mon.events.PY_YIELD)
    elif k == 4:
        mon.set_local_events(tool, code, 0)


def watched_walks(t, n, mon, tool):
    out = []
    try:
        # the same code at every level, then a leaf of other code than
        # the generator stepping it
        k = 0
        for x in t:
            out.append(x)
            k += 1
            watched_steps(k, mon, tool, Tree.__iter__.__code__)
        mon.set_local_events(tool, Tree.__iter__.__code__, 0)
        k = 0
        for x in top(n):
            out.append(x)
            k += 1
            watched_steps(k, mon, tool, leaf.__code__)
    finally:
        mon.set_local_events(tool, Tree.__iter__.__code__, 0)
        mon.set_local_events(tool, leaf.__code__, 0)
    return out


# a generator compiled into its loop doesn't see local events turned on
# for its code while the loop runs
LOCAL_EVENTS = {'xfail': 'local events turned on while a generator compiled '
                         'into its loop runs are lost'} if hasattr(
    sys, 'monitoring') else {}


def local_resume_events(n):
    if not hasattr(sys, 'monitoring'):
        return None
    mon = sys.monitoring
    tool = mon.DEBUGGER_ID
    events = []
    mon.use_tool_id(tool, 'test')
    mon.register_callback(tool, mon.events.PY_RESUME,
                          lambda c, off: events.append(('resume', c.co_name)))
    mon.register_callback(
        tool, mon.events.PY_YIELD,
        lambda c, off, v: events.append(('yield', c.co_name, v)))
    t = tree(list(range(n)))
    try:
        # again once the chain's code has compiled
        out = [watched_walks(t, n, mon, tool) for _ in range(3)]
    finally:
        mon.free_tool_id(tool)
    return out, events


# one generator code with two globals, around the collections that free
# compiled code: a paused chain made with the first, then the code run
# with the second, then the chain resumed; each sees its own
LEAF_SRC = '''
def scaled_leaf(n):
    for i in range(n):
        yield i * SCALE
'''
FIRST_GLOBALS = {'SCALE': 10}
exec(LEAF_SRC, FIRST_GLOBALS)
first_leaf = FIRST_GLOBALS['scaled_leaf']
second_leaf = type(first_leaf)(first_leaf.__code__, {'SCALE': 1000})


def scaled_mid(n):
    yield from first_leaf(n)


def scaled_top(n):
    yield from scaled_mid(n)


def started_top(n):
    g = scaled_top(n)
    return g, [next(g), next(g)]


def globals_across_release(n):
    # the chain is started through C, so that no running code calls its
    # code directly and keeps it from release
    out = list(scaled_top(n))
    g, first = next(map(started_top, [n]))
    out += first
    for _ in range(8):
        gc.collect()
    out.append(list(second_leaf(n)))
    out.extend(g)
    return out


# one generator code with two globals, each stepped in turn: the body
# isn't compiled again at each switch, which would keep memory each time
ALT_GLOBALS = {'SCALE': 10}
exec(LEAF_SRC, ALT_GLOBALS)
alt_first = ALT_GLOBALS['scaled_leaf']
alt_second = type(alt_first)(alt_first.__code__, {'SCALE': 1000})


def two_steps(g):
    return next(g) + next(g)


def alternating_globals(n):
    out = []
    for i in range(n):
        a = alt_first(3)
        b = alt_second(3)
        out.append(two_steps(a) + two_steps(b))
    return out


GEN_SNAPSHOT_WHY = (
    'A frame of a generator compiled into its loop is a snapshot '
    'owned by no generator (accepted, Tony 9 Dec 2026)')

CASES = [
    ('trees', [(1,), (2,), (20,)], {}),
    ('sends', [(2,)], {}),
    ('raises', [(3,)], {}),
    ('pep479', [(3,)], {}),
    ('frames', [(2,)], {}),
    ('kept_frames', [(3,)], {'xfail': GEN_SNAPSHOT_WHY}),
    ('drops', [(3,)], {}),
    ('closes', [(3,)], {}),
    ('holds', [(3,)], {}),
    ('traces', [(3,)], {}),
    ('deep', [(40,), (300,)], {}),
    ('sent_objects', [(3,)], {}),
    ('ceval_paused', [(3,)], {}),
    ('tracing_between', [(7,)], {}),
    ('local_resume_events', [(7,)], LOCAL_EVENTS),
    ('globals_across_release', [(5,)], {}),
    ('alternating_globals', [(4,)], {}),
]
