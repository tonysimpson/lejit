# A collection that falls due during a compile, from an allocation the
# compiler makes, runs a finaliser that lets another thread take the GIL;
# that thread then compiles and runs code. Where an allocation can start
# a collection, it waits for the compile to end
# (codemanager.h:le_collections_hold); where it can't, it runs at the
# next eval breaker.
import gc
import threading
import time


class Sleeps:
    # its finaliser lets the other thread run until it has compiled and run
    # one more function, or ended
    def __del__(self):
        n = len(self.out)
        while (len(self.out) == n and self.worker.is_alive() and
               threading.current_thread() is not self.worker):
            time.sleep(0.0001)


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


def _compiles(stop, out):
    k = 1000
    while True:
        out.append(_fresh(k)(10))
        k += 1
        if stop:
            break


def finaliser_lets_a_thread_compile(n):
    stop, out = [], []
    worker = threading.Thread(target=_compiles, args=(stop, out))
    old = gc.get_threshold()
    worker.start()
    try:
        res = []
        for k in range(n):
            f = _fresh(k)
            gc.collect()
            s = Sleeps()
            s.out, s.worker = out, worker
            s.cycle = s
            del s
            # the next allocations start a collection, which finds the
            # cycle: the first call of f compiles it
            gc.set_threshold(1)
            res.append(f(10))
            gc.set_threshold(*old)
    finally:
        gc.set_threshold(*old)
        stop.append(True)
        worker.join(60)
    return res, out[:1], worker.is_alive()


CASES = [
    ('finaliser_lets_a_thread_compile', [(5,)],
     {'compiles_each_call': 'it makes new functions on every call',
      'objects': 'the other thread\'s allocations depend on timing',
      'leaks': 'a third copy of the loop body promotes f too, keeping up '
               'to five more of the functions and their code, freed with '
               'this code object'}),
]
