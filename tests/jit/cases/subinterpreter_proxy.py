# Another interpreter, with a GIL of its own, reads frames through PEP
# 667's proxy while compiled code in the main one does: each read of the
# main one is put back as it was, and the other's reads are CPython's.
import sys

BODY = '''
import sys


def peek():
    return sys._getframe(1).f_locals['c']


def f(a, b):
    c = a + b
    d = [a, b]
    return peek() + d[0]
'''
exec(BODY)


# looked for once: where it is missing, a failing import each round runs
# the import system's finders, which can keep a name made afresh each time
try:
    import _interpreters
except ImportError:
    _interpreters = None


# made once and kept, as making one takes longer than a call should;
# destroyed at exit
_made = []


def _destroy(interps):
    for i in _made:
        interps.destroy(i)


def _sub(interps, i, n, done):
    try:
        interps.exec(i, 'for k in range(%d): f(k, 1)\n' % n)
    finally:
        done.release()


def reads_meanwhile(threads, n):
    import _thread
    interps = _interpreters
    if interps is None or type(sys._getframe().f_locals) is dict:
        return None
    if not _made:
        import atexit
        atexit.register(_destroy, interps)
    while len(_made) < threads:
        i = interps.create()
        interps.exec(i, BODY)
        _made.append(i)
    locks = []
    for i in _made[:threads]:
        done = _thread.allocate_lock()
        done.acquire()
        locks.append(done)
        _thread.start_new_thread(_sub, (interps, i, n, done))
    total = k = 0
    while k < n or any(lock.locked() for lock in locks):
        total += f(k, 1) - 2 * k - 1
        k += 1
    for lock in locks:
        lock.acquire()
    return total


CASES = [
    ('reads_meanwhile', [(3, 1000)],
     {'objects': 'the main loop runs until the other interpreters end',
      'warmup': (250, 'where in the main loop the other threads ask for '
                 'the GIL depends on timing, and each rare path that takes '
                 'is compiled when first taken')}),
]
