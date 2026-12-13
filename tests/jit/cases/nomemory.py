# Running out of memory while compiling. Each child fails allocations and
# must exit normally, with the result or a MemoryError; a compile that runs
# out is abandoned, and the code runs interpreted or is compiled again
# (codemanager.h:psyco_guard_abandon).
#
# memory_runs_out: each child fails exactly one allocation (n) during g's
# first call, via _testcapi.set_nomemory, with a fixed hash seed. With
# LeJIT, the first dozen are the merge-point analysis; the compile follows,
# then frame registration at run time. The plain run fails other
# allocations, and an exit status of 1 (a MemoryError outside the try)
# happens with and without LeJIT, so only deaths by a signal and wrong
# results count.
#
# injected: a checked build fails the n-th allocation at each site
# (lejit._core._fail_after, psyco.h:LE_FAIL), in the first compile, in
# coding pauses, respawns and promotions; the child's results must be the
# plain run's. Children run LeJIT only when the parent does, so the plain
# run is the oracle. Results are cached: the leak check calls each case
# 109 more times.
import os
import subprocess
import sys

ROOT = sys.path[1]   # the repo root, inserted by tests/jit/child.py
CHILD = '''
import sys, _testcapi
if sys.argv[2] == 'lejit':
    sys.path.insert(0, %r)
    import lejit
    lejit.start()
SRC = """
def g():
    a = 500
    b = a + 600
    return b
"""
ns = {}
exec(SRC, ns)
_testcapi.set_nomemory(int(sys.argv[1]), int(sys.argv[1]) + 1)
try:
    r = ns['g']()
except MemoryError:
    r = 'MemoryError'
finally:
    _testcapi.remove_mem_hooks()
print(r)
''' % ROOT

INJECT = '''
import sys
site, n = sys.argv[1], int(sys.argv[2])
if site != 'plain':
    sys.path.insert(0, %r)
    import lejit
    lejit.start()

def h(x):
    return x * 2

class A:
    def m(self):
        return 1

class B(A):
    def m(self):
        return 2

def g(n):
    t = 0
    for i in range(n):
        if i %% 3:
            t += h(i)
        else:
            t -= len(str(i))
    for v in [1, 'a', 2.0, (1,), A(), B(), None, [3]]:
        t += 1 if isinstance(v, A) and v.m() == 2 else 0
        t += len(type(v).__name__)
    try:
        t += [][n]
    except IndexError as e:
        t += len(e.args)
    return t

if site != 'plain':
    lejit._core._fail_after(site, n)
r = g(50), g(70)
fired = site == 'plain' or lejit._core._fail_after(site, 0) == 0
print(r, fired)
''' % ROOT

SITES = ['psycoobject', 'array', 'codebuf', 'piece']
_cache = {}


def _started():
    # the plain run imports lejit too, without starting it (_feature)
    lejit = sys.modules.get('lejit')
    return lejit is not None and lejit._started


def _run(src, *args):
    env = dict(os.environ)
    env['PYTHONHASHSEED'] = '0'
    p = subprocess.run([sys.executable, '-c', src] + [str(a) for a in args],
                       env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p.returncode, p.stdout.strip()


def memory_runs_out(lo, hi):
    if (lo, hi) not in _cache:
        mode = 'lejit' if _started() else 'plain'
        bad = []
        for n in range(lo, hi):
            c, out = _run(CHILD, n, mode)
            if c < 0 or (c == 0 and out not in (b'1100', b'MemoryError')):
                bad.append((n, c, out))
        _cache[lo, hi] = bad
    return _cache[lo, hi]


# memory_runs_out_later: as memory_runs_out, failing the n-th allocation
# from the start of INJECT's calls, so through promotions, respawns and
# inlined calls too
LATER = INJECT[:INJECT.index("if site != 'plain':\n    lejit._core._fail_after")] + \
    """
import _testcapi
_testcapi.set_nomemory(n, n + 1)
try:
    r = g(50), g(70)
except MemoryError:
    r = 'MemoryError'
finally:
    _testcapi.remove_mem_hooks()
print(r)
"""


def memory_runs_out_later(lo, hi):
    if ('later', lo, hi) not in _cache:
        mode = 'lejit' if _started() else 'plain'
        expected = _run(INJECT, 'plain', 0)[1][:-5]
        bad = []
        for n in range(lo, hi):
            c, out = _run(LATER, mode, n)
            if c < 0 or (c == 0 and out not in (expected, b'MemoryError')):
                bad.append((n, c, out))
        _cache['later', lo, hi] = bad
    return _cache['later', lo, hi]


# memory_runs_out_for_good: real exhaustion under an address-space limit,
# at the n-th tick, which fills memory and keeps it; g goes on compiled and
# needs more compiles (the run-time ones take the emergency reserve,
# codemanager.c:reserve_release). The fill's loop is in C (list.extend over
# map), and its code is compiled before, so that no compile of its own
# takes what the reserve released. Plain CPython finishes from every tick.
FOR_GOOD = """
import sys, resource
from itertools import repeat
mode, n = sys.argv[1], int(sys.argv[2])
if mode == 'lejit':
    sys.path.insert(0, %r)
    import lejit
    lejit.start()
hog = []
ticks = 0

def fill():
    for size in SIZES:
        try:
            hog.extend(map(bytearray, repeat(size)))
        except MemoryError:
            pass

SIZES = [1 << k for k in range(20, -1, -1)]

def tick():
    global ticks
    ticks += 1
    if ticks == n:
        fill()

def h(x):
    return x * 2

class A:
    def m(self):
        return 1

class B(A):
    def m(self):
        return 2

def g(n):
    t = 0
    for i in range(n):
        tick()
        if i %% 3:
            t += h(i)
        else:
            t -= len(str(i))
    for v in [1, 'a', 2.0, (1,), A(), B(), None, [3]]:
        tick()
        t += 1 if isinstance(v, A) and v.m() == 2 else 0
        t += len(type(v).__name__)
    try:
        t += [][n]
    except IndexError as e:
        tick()
        t += len(e.args)
    return t

for line in open('/proc/self/status'):
    if line.startswith('VmSize:'):
        limit = int(line.split()[1]) * 1024 + (64 << 20)
resource.setrlimit(resource.RLIMIT_AS, (limit, limit))
fill()
del hog[:]
try:
    r = g(50), g(70)
except MemoryError:
    r = 'MemoryError'
del hog[:]
print(r)
""" % ROOT


def memory_runs_out_for_good(lo, hi):
    if ('for good', lo, hi) not in _cache:
        mode = 'lejit' if _started() else 'plain'
        expected = _run(INJECT, 'plain', 0)[1][:-5]
        bad = []
        for n in range(lo, hi):
            c, out = _run(FOR_GOOD, mode, n)
            if c != 0 or out not in (expected, b'MemoryError'):
                bad.append((n, c, out))
        _cache['for good', lo, hi] = bad
    return _cache['for good', lo, hi]


# memory_runs_out_at_megamorphic_site: isinstance's site has a megamorphic
# version (made for A, a heap type) when a new static type comes with every
# allocation failing: that version runs it, as no compile can
MEGA_SITE = """
import sys, _testcapi
if sys.argv[1] == 'lejit':
    sys.path.insert(0, %r)
    import lejit
    lejit.start()

class A:
    pass

def f(v):
    return isinstance(v, A)

for v in [1, A(), 'a', A()]:
    f(v)
_testcapi.set_nomemory(0, 0)
try:
    r = f(2.0)
except MemoryError:
    r = 'MemoryError'
finally:
    _testcapi.remove_mem_hooks()
print(r)
""" % ROOT


def memory_runs_out_at_megamorphic_site():
    if 'mega' not in _cache:
        mode = 'lejit' if _started() else 'plain'
        _cache['mega'] = _run(MEGA_SITE, mode)
    return _cache['mega']


# memory_runs_out_handing_off: a compiled frame waiting in a call is
# handed to ceval as the call turns a tool on or writes the frame's
# locals, the n-th allocation from there failing: the call gets a
# MemoryError, or it all goes on as without the failure
HANDING = """
import sys, _testcapi
how, mode, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
if mode == 'lejit':
    sys.path.insert(0, %r)
    import lejit
    lejit.start()
events = []

def tracer(frame, event, arg):
    events.append(event)
    return tracer

def turn_on(f):
    if how == 'trace':
        sys.settrace(tracer)
    elif how == 'profile':
        sys.setprofile(tracer)
    else:
        f.f_locals['a'] = 5

def turn_off():
    sys.settrace(None)
    sys.setprofile(None)

def inner(n):
    f = sys._getframe(1)
    if n >= 0:
        _testcapi.set_nomemory(n, n + 1)
    try:
        turn_on(f)
        r = 'on'
    except MemoryError:
        r = 'MemoryError'
    finally:
        _testcapi.remove_mem_hooks()
    turn_off()
    return r

def outer(n):
    a = 1
    r = inner(n)
    b = a + 1
    return b, r

outer(-1)
outer(-1)
try:
    print(outer(n))
except MemoryError:
    print('MemoryError')
""" % ROOT


def memory_runs_out_handing_off(how, lo, hi):
    if ('handing', how, lo, hi) not in _cache:
        mode = 'lejit' if _started() else 'plain'
        expected = _run(HANDING, how, 'plain', -1)[1]
        bad = []
        for n in range(lo, hi):
            c, out = _run(HANDING, how, mode, n)
            if c < 0 or (c == 0 and out != expected and
                          b"MemoryError" not in out):
                bad.append((n, c, out))
        _cache['handing', how, lo, hi] = bad
    return _cache['handing', how, lo, hi]


def injected(counts):
    # the plain run has nothing to inject: the oracle is []
    if 'lejit' not in sys.modules:
        return []
    if counts not in _cache:
        expected = _run(INJECT, 'plain', 0)
        bad = []
        for site in SITES:
            fired = False
            for n in counts:
                c, out = _run(INJECT, site, n)
                if out.endswith(b' True'):
                    fired = True
                    out = out[:-5] + b' False'
                if c != 0 or out != expected[1][:-5] + b' False':
                    bad.append((site, n, c, out))
            if not fired:
                bad.append((site, 'never fired'))
        _cache[counts] = bad
    return _cache[counts]


# every count early on, then spread out: what a failure leaves behind can
# show only in a later compile (a respawn of code compiled after a failed
# coding pause fails for most counts between 59 and 289)
INJECT_COUNTS = tuple(range(1, 10)) + tuple(range(15, 300, 30))

# the first call of each runs every child, one at a time: past run.py's
# limit on a loaded machine
SLOW = (120, 'runs a child process for each count')
RESPAWN_OUT = ("taking a passed value back after the call that raised "
               "MemoryError respawns, and with memory gone that compile "
               "can't finish even with the reserve")

def _feature(name):
    try:
        import lejit._core
    except ImportError:
        return False
    return bool(dict(lejit._core._build['features']).get(name))


CASES = [
    ('memory_runs_out', [(0, 50)], {'leaks': 'runs child processes'}),
    ('memory_runs_out_later', [(0, 300)], {'leaks': 'runs child processes',
                                          'timeout': SLOW}),
    ('memory_runs_out_for_good', [(1, 140)],
     dict({'leaks': 'runs child processes', 'timeout': SLOW},
          **({'xfail': RESPAWN_OUT} if _feature('LE_HAS_FUNCTION_VECTORCALL')
             else {'skip': RESPAWN_OUT + ', in some runs only'}))),
    ('memory_runs_out_at_megamorphic_site', [()],
     {'leaks': 'runs child processes'}),
    ('memory_runs_out_handing_off',
     [('trace', 0, 40), ('profile', 0, 40), ('locals', 0, 40)],
     {'leaks': 'runs child processes', 'timeout': SLOW}),
    ('injected', [(INJECT_COUNTS,)], {'leaks': 'runs child processes',
                                   'checked': 'calls lejit._core._fail_after'}),
]
