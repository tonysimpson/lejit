# A collection an allocation of the compiler's would start waits for the
# compile to end, where an allocation can start one: it runs at the next
# allocation after, as CPython's runs at the next allocation the program
# makes, not between two steps of one instruction.
import gc


class Logs(list):
    # a builtin's subclass, never compact: the cycle is CPython's to collect
    def __del__(self):
        self.log.append('del')


class LogsCompact:
    def __del__(self):
        self.log.append('del')


SOURCE = '''
def load%d(o, log, keep):
    log.append('a')
    v = o.m()
    log.append('b')
    keep.append([v])
    log.append('c')
'''


def _fresh(k):
    ns = {}
    exec(SOURCE % k, ns)
    return ns['load%d' % k]


def _method():
    # a new function each time, sharing one code object, whose frame
    # CPython reuses where calls make frame objects
    def m(self):
        return 1
    return m


def _object(name):
    return type(name, (), {'m': _method()})()


def finaliser_at_next_allocation(n, cls=Logs):
    # each function is compiled by a first call, then called with an
    # object of a new class, whose method call compiles while a cycle with a
    # finaliser waits and the next allocation starts a collection
    old = gc.get_threshold()
    out = []
    try:
        for k in range(n):
            load = _fresh(k)
            load(_object('First'), [], [])
            o = _object('Then%d' % k)
            log, keep = [], []
            gc.collect()
            gc.disable()
            s = cls()
            s.log = log
            s.cycle = s
            del s
            gc.set_threshold(1)
            gc.enable()
            load(o, log, keep)
            gc.set_threshold(*old)
            out.append(log)
    finally:
        gc.set_threshold(*old)
        gc.enable()
    return out


def compact_finaliser_at_next_allocation(n):
    # the cycle compact, found by LeJIT's cycle finder at its own pace,
    # made real for CPython's collector: finalised by gc.collect() at last
    out = finaliser_at_next_allocation(n, LogsCompact)
    gc.collect()
    return [sorted(log) for log in out]


CASES = [
    ('finaliser_at_next_allocation', [(5,)],
     {'compiles_each_call': 'it makes new functions on every call'}),
    ('compact_finaliser_at_next_allocation', [(5,)],
     {'compiles_each_call': 'it makes new functions on every call',
      'leaks': 'its one run of rounds keeps code compiled late, about 200 '
               'blocks, which further runs give back'}),
]
