"""Fails if warm code makes an instance real, or allocates anything, on
each pass of a loop that should keep its instances virtual: a class call
in an inlined __add__ (fast_class), and one in the loop itself (point).
Counts the object allocator's allocations outside compiles
(testing.c:le_allocs_begin), after the loops are warm.

    python3.X tests/jit/stays_virtual.py [-v]
"""
import ctypes, importlib.machinery, os, sys
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
sys.path.insert(0, ROOT)
import lejit
if not hasattr(lejit._core, '_stats'):
    sys.exit('lejit was not built for tests: build it with LEJIT_DEV_TRACE=1')
lejit.start()

VERBOSE = '-v' in sys.argv
core = ctypes.PyDLL(os.path.join(
    ROOT, 'lejit', '_core' + importlib.machinery.EXTENSION_SUFFIXES[0]))
core.le_allocs_end.restype = ctypes.c_long
PASSES = 10000


class Test:
    def __init__(self, number):
        self.number = number

    def __add__(self, other):
        return Test(self.number + other.number)


def fast_class(n):
    a = Test(1)
    for i in range(n):
        a += Test(1)
    return a.number


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def point(n):
    a = 0
    for i in range(n):
        p = Point(i, 2)
        a += p.x + p.y
    return a


failed = 0
for loop in (fast_class, point):
    for _ in range(5):
        loop(1000)
    core.le_allocs_begin()
    loop(PASSES)
    allocs = core.le_allocs_end()
    # a few one-off allocations are allowed, not one a pass
    ok = 0 <= allocs < PASSES // 100
    if VERBOSE or not ok:
        print('%s %s: %d allocations in %d passes'
              % ('ok  ' if ok else 'FAIL', loop.__name__, allocs, PASSES))
    failed += not ok
sys.exit(1 if failed else 0)
