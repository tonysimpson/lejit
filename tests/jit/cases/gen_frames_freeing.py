# A paused generator holds the code it goes on in: code freed while
# generators are paused in it (each a root of the code manager's mark,
# found from the tiny stacks the pool has handed out) still runs them on.
import gc

SRC = '''
def body(n):
    t = 0
    for i in range(n):
        t += i
        yield t
'''


def paused_through_free(n):
    gens = []
    for k in range(5):
        ns = {}
        exec(SRC, ns)
        g = ns['body'](n + k)
        next(g)
        gens.append(g)
        del ns
    gc.collect()
    gc.collect()
    return [list(g) for g in gens]


def paused_after_write_through_free(n):
    import ctypes
    ns = {}
    exec(SRC, ns)
    g = ns['body'](n)
    next(g)
    f = g.gi_frame
    f.f_locals['t'] = 50
    ltf = getattr(ctypes.pythonapi, 'PyFrame_LocalsToFast', None)
    if ltf is not None:
        ltf.argtypes = [ctypes.py_object, ctypes.c_int]
        ltf(f, 0)
    del ns, f
    gc.collect()
    return list(g)


CASES = [
    ('paused_through_free', "[(4,)]", {}),
    ('paused_after_write_through_free', "[(4,)]", {}),
]
