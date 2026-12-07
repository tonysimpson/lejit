# A collection that starts during a compile, from an allocation the
# compiler makes, runs a finaliser on the compiling thread: it compiles and
# runs new code inside the open compile, or walks the frames, the one being
# compiled for among them.
import gc
import sys
from itertools import repeat

def _collects_inside_c_calls():
    # whether a collection can start at an allocation inside a C call, as
    # in a compile, rather than only between instructions
    seen = []
    def note(phase, info):
        seen.append(phase)
    old = gc.get_threshold()
    gc.callbacks.append(note)
    gc.set_threshold(1)
    try:
        made = list(zip(map(list, repeat((), 1000)), map(len, repeat(seen, 1000))))
    finally:
        gc.set_threshold(*old)
        gc.callbacks.remove(note)
    return made[-1][1] > made[0][1]


SOURCE = '''
def f%d(n):
    t = 0
    for i in range(n):
        t += i * %d
    return t
'''


def _fresh(k):
    ns = {}
    exec(SOURCE % (k, k), ns)
    return ns['f%d' % k]


class Compiles:
    def __del__(self):
        self.out.append(_fresh(self.k)(10))


class Walks:
    # every frame the walk finds, with its locals read; and whether the
    # function marked running (state), if any, is among them
    def __del__(self):
        names = []
        f = sys._getframe(0)
        while f is not None:
            f.f_locals
            names.append(f.f_code.co_name)
            f = f.f_back
        running = self.state[0]
        self.out.append((names[0], running is None or running in names))


def _collected(make, out, call, *args):
    # 'make()''s cycle is garbage, and the next allocations start a
    # collection: a call that compiles meets it
    old = gc.get_threshold()
    gc.collect()
    s = make()
    s.out = out
    s.cycle = s
    del s
    gc.set_threshold(1)
    try:
        return call(*args)
    finally:
        gc.set_threshold(*old)


def finaliser_compiles(n):
    res, out = [], []
    for k in range(n):
        def make(k=k):
            c = Compiles()
            c.k = 1000 + k
            return c
        res.append(_collected(make, out, _fresh(k), 10))
    gc.collect()
    return res, out


class Point:
    def __init__(self, x):
        self.x = x


def _adds(state, ps):
    state[0] = '_adds'
    t = 0
    for p in ps:
        t += p.x
    state[0] = None
    return t


def run_with(state, out, ps):
    return _adds(state, ps)


def finaliser_walks(n):
    # the first call compiles _adds; each later one brings a new class,
    # whose promotion compiles while _adds runs
    res, out, state = [], [], [None]
    for k in range(n):
        cls = Point if k == 0 else type('P%d' % k, (Point,), {})
        ps = [cls(0), cls(1), cls(2), cls(3), cls(4)]

        def make():
            w = Walks()
            w.state = state
            return w
        res.append(_collected(make, out, run_with, state, out, ps))
    gc.collect()
    return res, out


class ReadsLocals:
    def __del__(self):
        f = sys._getframe(0)
        while f is not None:
            f.f_locals
            f = f.f_back


SIZED = '''
def g%d(ps):
    return len(ps)
'''


def _sized(k):
    ns = {}
    exec(SIZED % k, ns)
    return ns['g%d' % k]


def finaliser_reads_a_compact_list(n):
    # a list a comprehension made, passed to a function whose first call
    # compiles; the finaliser makes it real through its caller's locals
    res = []
    for k in range(n):
        ps = [i for i in range(5)]
        res.append(_collected(ReadsLocals, [], _sized(k), ps))
        res.append(len(ps))
    gc.collect()
    return res


CASES = [
    ('finaliser_compiles', [(4,)],
     {'compiles_each_call': 'it makes new functions on every call',
      'objects': 'when the finaliser runs depends on the compiles'}),
    ('finaliser_walks', [(4,)],
     {'compiles_each_call': 'it makes new classes on every call',
      'objects': 'when the finaliser runs depends on the compiles',
      'freed': 'the walk hands its frame to ceval, and its last '
               'gc.collect() frees its code, which no compiled frame runs'}),
    ('finaliser_reads_a_compact_list', [(30,)],
     {'compiles_each_call': 'it makes new functions on every call',
      'objects': 'when the finaliser runs depends on the compiles',
      **({'xfail': 'the compact list is made real twice: "GC object already '
                   'tracked" on 3.7, "a compact block not at its place in '
                   'the list" on 3.11 (KNOWN_BUGS)'}
         if _collects_inside_c_calls() else {})}),
]
