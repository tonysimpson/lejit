# Runs one test case in a fresh interpreter. Kept at module level on purpose:
# this module's code is already running when lejit.start() is called, so the
# harness itself isn't compiled.
import sys, importlib
# on a timeout, tests/jit/run.py sends SIGUSR2 for every thread's stack
import faulthandler, signal
faulthandler.register(signal.SIGUSR2)
sys.path.insert(0, sys.argv[1])          # repo root (for lejit)
sys.path.insert(0, sys.argv[2])          # cases directory
mod = importlib.import_module(sys.argv[3])
fn = getattr(mod, sys.argv[4])
# list of argument tuples: a Python expression evaluated in the case module
calls = eval(sys.argv[5], dict(vars(mod), nan=float('nan'), inf=float('inf')))
# The objects check counts, in the same rounds as the leak check, the
# object allocator's allocations (testing.c:le_allocs_begin, through ctypes
# so the plain run needn't import lejit; not for a release build, which
# has none)
# and, by type, the objects the gc tracks that are alive after them against
# those alive before them, and whether the case called lejit._core's test
# functions meanwhile. Both start after the warm-up, so what compiling
# makes and keeps isn't counted.
# sys.getallocatedblocks counts neither LeJIT's blocks, which live in pages
# of its own, nor the memory for ids it keeps freed for reuse, so the leak
# check adds what LeJIT gives (blockmem.c:le_blocks_counted, looked up
# after the calls whose results count, so that a release run's process is
# as it was before them)
import gc
allocs_begin = allocs_end = allocs_asked = None
blocks_counted = int
counting = sys.argv[10] == '1'


def core_function(name):
    import ctypes, importlib.machinery, os
    path = os.path.join(sys.argv[1], 'lejit',
                        '_core' + importlib.machinery.EXTENSION_SUFFIXES[0])
    try:
        f = getattr(ctypes.PyDLL(path), name)
    except (OSError, AttributeError):
        return None
    f.restype = ctypes.c_long
    return f


if counting:
    allocs_begin = core_function('le_allocs_begin')
    allocs_end = core_function('le_allocs_end')
    allocs_asked = core_function('le_allocs_asked')
    if allocs_asked is None:
        allocs_begin = allocs_end = None
# '0' plain, '1' a checked build of LeJIT, '2' a release build, which
# can't say whether it compiled the function. One character each, as Python
# keeps one-character strings made already: a longer one would be one more
# object allocated before the case module's, and the objects a case prints
# would be at other addresses than in the plain run
use_lejit = sys.argv[6] != '0'
checked = sys.argv[6] == '1'
if use_lejit:
    import lejit
    if checked and not hasattr(lejit._core, '_stats'):
        sys.exit('lejit was not built for tests: build it with LEJIT_DEV_TRACE=1')
    lejit.start()
    if 'not_inlined' in sys.modules:
        sys.modules['not_inlined'].mark(lejit._core)
# run with locals apart from its globals, so LeJIT never compiles it; it
# names no object it counts, as loading a name bound to a lazy import's
# object (3.15) imports its module
COUNT_ALIVE = compile('''
alive = {}
for t in map(type, gc.get_objects()):
    name = t.__qualname__ if t.__module__ == 'builtins' else '%s.%s' % (t.__module__, t.__qualname__)
    alive[name] = alive.get(name, 0) + 1
del t, name
''', 'count_alive', 'exec')
counted = {}
out = []
for args in calls:
    try:
        r = fn(*args)
        out.append('ok ' + repr(r))
    except Exception as e:
        out.append('exc %s: %s' % (type(e).__name__, e))
if checked:
    # a case running module code names it as the code to check
    info = lejit._core._code_info(getattr(fn, 'compiled_code', fn.__code__))
    out.append('compiled: yes' if info == 'compiled' else
               'compiled: no (%s)' % info)
# leak check: after warm-up, run the calls 100 more times and report how
# many more memory blocks are allocated than before. The warm-up is a few
# rounds (9 unless the case says), not one: compiling can go on for a few
# calls (a call site that sees a new function each time specialises until
# it goes megamorphic), and that bounded growth is
# tests/jit/bounds.py's business. The collector is off for the 100 rounds
# and runs at their end: where it is scheduled through eval_breaker, a
# collection starting in compiled code takes that test's rare path, which
# is compiled when first taken, so which of them compile during the rounds
# would depend on when collections happen. The last warm-up round runs
# with the collector off as well: where a collection is due at the same
# point in every round with it on, the path taken without one compiles
# then, not in the counted rounds.
# The type cache keeps the attribute names it was last asked for, by slot,
# so a name made afresh for each lookup (PyObject_CallMethod's) stays alive
# until another lookup takes its slot: an amount that differs from process
# to process. A case that makes such names can ask for the cache emptied.
# Where emptying it also drops the types' version tags (before 3.11),
# compiled code that checks a tag compiles again on its next run, so the
# calls run once more after the cache is emptied, before the count starts.
# not a lambda: the harness's own compiled code, called once between the
# rounds, would be released by the sweep (codemanager.c) during them and
# compiled again after them
clear_type_cache = int
if sys.argv[8] == '1':
    # the old name warns on 3.14 and later, and LeJIT would compile the
    # warning's display between the rounds
    clear_type_cache = (getattr(sys, '_clear_internal_caches', None) or
                        sys._clear_type_cache)
blocks_counted = core_function('le_blocks_counted') or int
warmup = int(sys.argv[7])
for _ in range(warmup):
    if _ == warmup - 1:
        gc.disable()
    for args in calls:
        try:
            fn(*args)
        except Exception:
            pass
gc.enable()
# The rounds are run again (up to three times) and the last run counts
# while they changed the count of blocks by more than the leak check
# allows either way, or, in a checked build, while any code compiled or
# was freed during them. The plain run does the same, so what CPython
# fills once (its type cache, interned strings, free lists: on 3.13 a few
# hundred blocks over a few hundred rounds) settles in both runs before
# they are compared. A leak grows in every run. Code compiled before the rounds
# and freed at their closing collection gives back its blocks once, which
# would hide a leak: a release build sees that only when it gives back more
# than the slack. A branch first taken late (a thread switch or a
# signal landing at a check not reached before) compiles then and keeps
# its code, which is not a leak. A case that compiles new code on every
# call always compiles during the rounds, so its rounds are run again only
# while they kept more blocks than the leak check allows: what its first
# rounds alone keep, which grows with what they hold alive until their
# closing collection (hundreds of modules, classes and functions), is
# given back in the next, and a leak still grows in every run.
fresh = sys.argv[9] != '0'
max_repeats = 0 if sys.argv[9] == '2' else 3
slack = int(sys.argv[11])
repeats = 0
while True:
    clear_type_cache()
    gc.collect()
    if sys.argv[8] == '1':
        for args in calls:
            try:
                fn(*args)
            except Exception:
                pass
        gc.collect()
    buffers = lejit._core._stats()['code_buffers'] if checked else 0
    marks = lejit._core._stats()['marks'] if checked else None
    blocks = [0] * 10
    if counting:
        # a dict the last collection emptied (a base's subclasses, when
        # they die) is tracked until the next full one: counted after it
        # however many collections came before
        gc.collect()
        # the count after the rounds sees this count's dict alive, so this
        # one sees a dict of the same kind in its place, not the last
        # run's: a dict of strs and ints is tracked only from 3.14
        alive_before = {'': 0}
        exec(COUNT_ALIVE, {'gc': gc}, counted)
        alive_before = counted['alive']
    before = sys.getallocatedblocks() + blocks_counted()
    gc.disable()
    if allocs_begin:
        allocs_begin()
    for _ in range(100):
        for args in calls:
            try:
                fn(*args)
            except Exception:
                pass
        if _ % 10 == 9:
            blocks[_ // 10] = sys.getallocatedblocks() + blocks_counted()
    allocs = allocs_end() if allocs_end else -1
    asked = allocs_asked() if allocs_asked else 0
    gc.enable()
    clear_type_cache()
    gc.collect()
    leak = (sys.getallocatedblocks() + blocks_counted()) - before
    steady = (leak if fresh else abs(leak)) <= slack
    if checked and not fresh:
        stats = lejit._core._stats()
        steady = steady and (stats['code_buffers'] == buffers and
                             stats['marks'][1] == marks[1])
        del stats
    if steady or repeats == max_repeats:
        break
    repeats += 1
out.append('leak: %d %d' % (leak, repeats))
# what the last rounds did, shown when the case fails the leak check:
# blocks every 10 rounds, then after the collection at their end, and the
# marks that ran from their start (codemanager.c: marks, pieces freed,
# bytes) and the change in code buffers; a leak grows steadily, a compile
# or a free during them shows as one step
# (no comprehension: LeJIT would compile it)
rounds = ''
for b in blocks:
    rounds += '%d ' % (b - before)
rounds += '%d' % leak
if checked:
    stats = lejit._core._stats()
    rounds += '; marks %d %d %d; code buffers %+d' % (
        stats['marks'][0] - marks[0], stats['marks'][1] - marks[1],
        stats['marks'][2] - marks[2], stats['code_buffers'] - buffers)
    del stats
left = []
if counting:
    gc.collect()
    exec(COUNT_ALIVE, {'gc': gc}, counted)
    alive = counted['alive']
    left = sorted((name, alive.get(name, 0) - alive_before.get(name, 0))
                  for name in set(alive) | set(alive_before)
                  if alive.get(name, 0) != alive_before.get(name, 0))
out.append('objects: %d %d %r' % (allocs, asked, left))
out.append('rounds: ' + rounds)
for line in out:
    print(line)
