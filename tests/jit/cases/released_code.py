# Compiled code not entered for a few ticks (full collections, gc.collect()
# calls, marks run as code grows) goes cold while its
# code object lives: it is compiled afresh at the next call, and the mark
# frees what nothing reaches (codemanager.c). Code that a running frame is
# in, or that code which stays calls directly, stays; code objects that
# only call each other go together. A released generator's frame resumes
# as before.
import gc
import sys
from itertools import starmap


def went_cold():
    lejit = sys.modules.get('lejit')
    if lejit is None or not hasattr(lejit._core, '_stats'):
        return None
    return lejit._core._stats()['marks'][3]


def released_since(before):
    # True if code went cold (or LeJIT isn't there to release any)
    after = went_cold()
    return before is None or after > before


def collect(n=8):
    for _ in range(n):
        gc.collect()


def add_up(n):
    t = 0
    for i in range(n):
        t += i * i
    return t


def even(n):
    return True if n == 0 else odd(n - 1)


def odd(n):
    return False if n == 0 else even(n - 1)


def leaf(x):
    return x * 3 + 1


def caller(n):
    t = 0
    for i in range(n):
        t += leaf(i)
    return t


def counter(n):
    for i in range(n):
        yield i * 2


SRC = '''
def add_up(n):
    t = 0
    for i in range(n):
        t += i * i
    return t
def even(n):
    return True if n == 0 else odd(n - 1)
def odd(n):
    return False if n == 0 else even(n - 1)
'''


def called_again_after_release():
    # fresh code objects, so that each call sees them released once
    ns = {}
    exec(SRC, ns)
    before = went_cold()
    a = [ns['add_up'](k) for k in range(5, 50, 5)]
    collect()
    b = [ns['add_up'](k) for k in range(5, 50, 5)]
    return a == b, b, released_since(before)


def cold_recursion_goes_together():
    ns = {}
    exec(SRC, ns)
    before = went_cold()
    a = [ns['even'](k) for k in range(30)]
    collect()
    b = [ns['odd'](k) for k in range(30)]
    return a, b, released_since(before)


def running_frame_stays():
    # this frame runs through every collection; its loop goes on in its
    # code
    t = 0
    for k in range(6):
        gc.collect()
        for i in range(20):
            t += i ^ k
    return t


def long_loop(n):
    t = 0
    for k in range(n):
        gc.collect()
        t += k
    return t


def compiled(f):
    lejit = sys.modules.get('lejit')
    if lejit is None or not hasattr(lejit._core, '_code_info'):
        return True
    return lejit._core._code_info(f.__code__) == 'compiled'


def ran_through_collections_stays():
    # entered once through the hook (starmap, which has no standin, so
    # C calls it), then running through more full collections than make
    # code cold: just returned, it isn't cold
    t = list(starmap(long_loop, [(6,)]))
    gc.collect()
    return t, compiled(long_loop)


def direct_callee_stays():
    # caller's code calls leaf's directly and runs between the collections
    t = 0
    for k in range(10):
        t += caller(k + 5)
        gc.collect()
    return t


def paused_generator_resumes():
    it = counter(10)
    first = [next(it), next(it)]
    collect()
    return first, list(it)


def generator_stepped_across_collections():
    # stepped from this frame's compiled code while the collections run
    t = []
    for x in counter(12):
        if x % 4 == 0:
            gc.collect()
        t.append(x)
    return t


def released_and_compiled_again_repeatedly():
    # each time code goes cold it waits twice as long before it can again
    out = []
    for _ in range(6):
        out.append(add_up(30) + caller(7) + even(9))
        collect(6)
    return out


def pieces_freed():
    lejit = sys.modules.get('lejit')
    if lejit is None or not hasattr(lejit._core, '_stats'):
        return None
    return lejit._core._stats()['marks'][1]


def freed_since(before):
    return before is None or pieces_freed() > before


WARM_SRC = """
def total(objs):
    t = 0
    for o in objs:
        t += o.v
    return t
"""

DEAD_VALUE = """
class C:
    v = 1
objs = [C() for i in range(50)]
"""


def dead_value_freed_in_warm_code():
    # the code a warm function compiled for a class goes when the class
    # dies, while the function's other code stays; entered through map,
    # so that its code is its own, not inlined in this function's
    warm = {}
    exec(WARM_SRC, warm)
    out = []
    for k in range(3):
        ns = {}
        exec(DEAD_VALUE, ns)
        out += list(map(warm['total'], [ns['objs']]))
        before = pieces_freed()
        ns.clear()
        # the class dies in the first; the mark runs as a pending call
        # after a full collection, by the end of the second
        collect(2)
        out.append(freed_since(before))
    return out


COLD_SRC = """
def once(n):
    t = 0
    for i in range(n):
        t += i
    return t
"""


def cold_function_freed():
    # a function not called for a few full collections goes cold, and its
    # code is freed; called again, it compiles afresh
    ns = {}
    exec(COLD_SRC, ns)
    out = [ns['once'](40)]
    cold, freed = went_cold(), pieces_freed()
    collect(5)
    out += [released_since(cold), freed_since(freed), ns['once'](40)]
    return out


def freed_unused():
    lejit = sys.modules.get('lejit')
    if lejit is None or not hasattr(lejit._core, '_stats'):
        return None
    return lejit._core._stats()['marks'][4]


def growth_mark():
    # the mark code growing runs, which alone frees unused code in warm
    # code (codemanager.c); a checked build runs it now
    lejit = sys.modules.get('lejit')
    if lejit is not None and hasattr(lejit._core, '_collect'):
        lejit._core._collect()


BRANCH_SRC = """
def step(xs, kind):
    t = 0
    for x in xs:
        if x is None:
            t += 1000
        elif kind == 'a':
            t += x * 2
        else:
            t += x
    return t
"""


def unused_branch_freed_in_warm_code():
    # the branches a warm function compiled on its first run and then
    # doesn't take are freed once it ran without them between four marks
    # in a row after the one that armed them; taken again, they compile
    # afresh
    ns = {}
    exec(BRANCH_SRC, ns)
    xs = list(range(30))
    out = list(map(ns['step'], [xs + [None]], ['a']))
    before = freed_unused()
    for _ in range(7):
        out += list(map(ns['step'], [xs], ['b']))
        growth_mark()
    out.append(before is None or freed_unused() > before)
    out += list(map(ns['step'], [xs + [None]], ['a']))
    return out


RETURN_SRC = """
def kind(i):
    for _ in range(1):
        pass
    if i < 0:
        return i * 0.5
    return i + 1
def calls(xs):
    out = []
    for x in xs:
        out.append(kind(x))
    return out
"""


def unused_return_context_freed():
    # the code after a call for a kind of value the callee returned once
    # and then no more is freed, as an unused branch is; returned again,
    # it compiles afresh
    ns = {}
    exec(RETURN_SRC, ns)
    xs = list(range(30))
    out = ns['calls']([-3] + xs)
    before = freed_unused()
    for _ in range(7):
        out += ns['calls'](xs)
        growth_mark()
    out.append(before is None or freed_unused() > before)
    out += ns['calls']([-3] + xs)
    return out


PAUSE_SRC = """
def step(xs):
    t = -len(xs)
    for x in xs:
        if x >= 0:
            t += x
        else:
            t -= x * 1000
    return t
"""


def unused_paused_branch_freed():
    # the branch a jump reaches through a coding pause, compiled when first
    # taken, is freed as a respawn's is once unused; taken again, the
    # pause compiles it afresh. 't' starts with no known sign, so that the
    # branch doesn't give the loop head a block of its own, which the
    # other branch would then use.
    ns = {}
    exec(PAUSE_SRC, ns)
    xs = list(range(30))
    out = list(map(ns['step'], [[-3] + xs]))
    before = freed_unused()
    for _ in range(7):
        out += list(map(ns['step'], [xs]))
        growth_mark()
    out.append(before is None or freed_unused() > before)
    out += list(map(ns['step'], [[-3] + xs]))
    return out


DIRECT_SRC = """
def step(x):
    if x >= 0:
        t = x
    else:
        t = x * -1000
    a = t + 1; b = a + 2; c = b + 3; d = c + 4; e = d + 5; f = e + 6
    g = f + 7; h = g + 8; i = h + 9; j = i + 10; k = j + 11; m = k + 12
    return m - 77
def drive(xs):
    t = 0
    for x in xs:
        t += step(x * 1)
    return t
"""


def directly_called_unused_branch_freed():
    # a function only compiled code calls, directly, and given an int, so
    # that the path it takes goes through no stub or promotion, counts as
    # run when a call of it is the first after a mark: the branch it
    # compiled once and then doesn't take is freed, while the path it takes
    # keeps running; taken again, the branch compiles afresh
    ns = {}
    exec(DIRECT_SRC, ns)
    xs = list(range(30))
    out = list(map(ns['drive'], [xs, [-3] + xs]))
    before = freed_unused()
    for _ in range(7):
        out += list(map(ns['drive'], [xs]))
        growth_mark()
    out.append(before is None or freed_unused() > before)
    out += list(map(ns['drive'], [[-3] + xs, xs]))
    return out


DIRECT_GEN_SRC = """
def gen(xs):
    for x in xs:
        if x >= 0:
            yield x
        else:
            yield x * -1000
def drive(xs):
    g = gen(xs)
    t = 0
    for _ in xs:
        t += next(g)
    return t
"""


def directly_stepped_generator_across_marks():
    # a generator only compiled code steps goes through its entries, which
    # each mark points at a touch stub: its steps give the same values
    # throughout, and its branch left unused is freed
    ns = {}
    exec(DIRECT_GEN_SRC, ns)
    xs = list(range(30))
    out = list(map(ns['drive'], [xs, [-3] + xs]))
    before = freed_unused()
    for _ in range(7):
        out += list(map(ns['drive'], [xs]))
        growth_mark()
    out.append(before is None or freed_unused() > before)
    out += list(map(ns['drive'], [[-3] + xs, xs]))
    return out


def nothing_freed_between_marks():
    # marks with nothing run between them free nothing: the code didn't
    # run, so its unused branches tell nothing
    ns = {}
    exec(BRANCH_SRC, ns)
    xs = list(range(30))
    out = list(map(ns['step'], [xs + [None]], ['a']))
    out += list(map(ns['step'], [xs], ['b']))
    before = freed_unused()
    for _ in range(6):
        growth_mark()
    out.append(before is None or freed_unused() == before)
    return out


def full_collections_free_nothing_unused():
    # full collections free only dead code, however often they run while
    # warm code leaves branches unused
    ns = {}
    exec(BRANCH_SRC, ns)
    xs = list(range(30))
    out = list(map(ns['step'], [xs + [None]], ['a']))
    before = freed_unused()
    for _ in range(10):
        out += list(map(ns['step'], [xs], ['b']))
        gc.collect()
    out.append(before is None or freed_unused() == before)
    out += list(map(ns['step'], [xs + [None]], ['a']))
    return out


def marks_run():
    lejit = sys.modules.get('lejit')
    if lejit is None or not hasattr(lejit._core, '_stats'):
        return None
    return lejit._core._stats()['marks'][0]


DIES_SRC = """
def dies(n):
    t = 0
    for i in range(n):
        t += i
    return t
"""


def dead_code_freed_by_the_mark():
    # the mark is the one way code is freed: a code object that dies
    # leaves its code to the next one
    ns = {}
    exec(DIES_SRC, ns)
    out = list(map(ns['dies'], [20]))
    before, marks = pieces_freed(), marks_run()
    ns.clear()
    out.append(before is None or marks_run() != marks or
               pieces_freed() == before)
    growth_mark()
    out.append(before is None or pieces_freed() > before)
    return out


def _grow_source(functions, lines):
    src = ''
    for f in range(functions):
        src += 'def g%d(t):\n' % f
        src += ''.join('    t = t * 3 + %d if t < %d else t - %d\n'
                       % (i, 1000 + i, i) for i in range(lines))
        src += '    return t\n'
    src += 'def grows(n, stats):\n'
    src += '    m = stats()["marks"][0] if stats else 0\n'
    src += '    t = 0\n'
    src += '    for k in range(n):\n'
    src += ''.join('        t = g%d(t)\n' % f for f in range(functions))
    src += '    return t, stats is None or stats()["marks"][0] > m\n'
    return src


_grown = {}


def growth_marks_in_a_long_loop():
    # a loop that keeps compiling, through stubs, the callees it calls
    # directly, and enters no frame: the mark code growth asks for runs in
    # it (over 8 MB of code, compiled by the first call only)
    lejit = sys.modules.get('lejit')
    stats = getattr(lejit._core, '_stats', None) if lejit else None
    if not _grown:
        exec(_grow_source(36, 2000), _grown)
    return list(map(_grown['grows'], [2], [stats]))


def cold_through_growth_marks_alone():
    # marks run as code grows age code as full collections do: with the
    # collector off, a function not called across a few of them goes cold
    # and is compiled afresh; a checked build runs one now
    ns = {}
    exec(COLD_SRC, ns)
    out = [ns['once'](40)]
    cold, freed = went_cold(), pieces_freed()
    enabled = gc.isenabled()
    gc.disable()
    try:
        for _ in range(5):
            growth_mark()
    finally:
        if enabled:
            gc.enable()
    lejit = sys.modules.get('lejit')
    marked = lejit is not None and hasattr(lejit._core, '_collect')
    out += [not marked or released_since(cold),
            not marked or freed_since(freed), ns['once'](40)]
    return out


FRESH = 'compiles fresh code objects on every call'

CASES = [
    ('called_again_after_release', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('cold_recursion_goes_together', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('running_frame_stays', [()], {}),
    ('ran_through_collections_stays', [()], {}),
    ('direct_callee_stays', [()], {}),
    ('paused_generator_resumes', [()], {}),
    ('generator_stepped_across_collections', [()], {}),
    ('released_and_compiled_again_repeatedly', [()], {}),
    ('dead_value_freed_in_warm_code', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('cold_function_freed', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('unused_branch_freed_in_warm_code', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('unused_return_context_freed', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('unused_paused_branch_freed', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('directly_called_unused_branch_freed', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('directly_stepped_generator_across_marks', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('nothing_freed_between_marks', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('full_collections_free_nothing_unused', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('dead_code_freed_by_the_mark', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('cold_through_growth_marks_alone', [()],
     {'compiles_each_call': FRESH, 'interpreted': 'calls exec'}),
    ('growth_marks_in_a_long_loop', [()],
     {'interpreted': 'calls exec'}),
]
