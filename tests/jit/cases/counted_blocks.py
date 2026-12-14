# Compact instances freed as their counts reach zero, in CPython's order
# but for the items of one list, whose order isn't promised (unordered):
# a function's locals at its return, a list's items as it goes, an
# instance a list and a local both hold, and generators closed between
# finalisers, and a value borrowed from an instance kept by the block it
# reaches.
import gc

LOG = []


class K0:
    def __init__(s, v):
        s.v = v

    def __del__(s):
        LOG.append(('del', s.v))


class Slotted:
    __slots__ = ('v', 'r', '__weakref__')

    def __init__(s, v):
        s.v = v

    def __del__(s):
        LOG.append(('del', s.v))


def G2(o):
    try:
        yield getattr(o, 'v', None)
        yield o
    finally:
        LOG.append(('fin', getattr(o, 'v', None)))


def unordered(log):
    # each run of finalisers in log sorted
    out, run = [], []
    for e in log + [None]:
        if isinstance(e, tuple) and e[0] == 'del':
            run.append(e)
            continue
        out += sorted(run)
        run = []
        if e is not None:
            out.append(e)
    return out


def run(body, *args):
    was = gc.isenabled()
    gc.disable()
    try:
        gc.collect()
        del LOG[:]
        r = body(*args)
        out = LOG[:]
        del LOG[:]
        return r, out, gc.collect(), LOG[:]
    finally:
        del LOG[:]
        if was:
            gc.enable()


def list_rebound_body(n):
    o0 = K0(0)
    o1 = K0(1)
    o2 = K0(2)
    l1 = []
    for i in range(n):
        l1 = [K0(i * 1.5) for j in range(3)]
    return len(l1)


def list_rebound(n):
    return run(list_rebound_body, n)


def slotted_locals_body(n):
    o0 = Slotted(0)
    o1 = Slotted(1)
    o2 = Slotted(2)
    l2 = [None]
    for i in range(n):
        l2 = [Slotted(j + 10) for j in range(3)]
    return len(l2)


def slotted_locals(n):
    r, out, found, late = run(slotted_locals_body, n)
    return r, unordered(out), found, late


def held_twice_body(n):
    o0 = K0(0)
    o1 = K0(1)
    o2 = K0(2)
    l2 = []
    for i in range(n):
        l2 = [o0 for j in range(3)]
    return len(l2)


def held_twice(n):
    return run(held_twice_body, n)


def gen_closed_body(n):
    o2 = K0(2)
    g0 = iter(())
    l0 = []
    for i in range(n):
        g0 = G2(o2)
        next(g0)
        l0 = [K0(j + 20) for j in range(i % 3)]
    return len(l0)


def gen_closed(n):
    r, out, found, late = run(gen_closed_body, n)
    return r, unordered(out), found, late


def borrowed_kept_body(n):
    a = K0(0)
    a.r = K0(1)
    a.r.r = K0(2)
    for i in range(n):
        b = a.r
        a.r = K0(i + 3)
        c = b.r
        b = None
    return c.v


def borrowed_kept(n):
    return run(borrowed_kept_body, n)


class Holder:
    pass


# not inlined, as h may be unbound
def holding(v, flag):
    if flag:
        h = Holder()
    h.items = [v]
    return h


# the list read from h is borrowed from it; the jump of 'or' leaves it
# for a block compiled later, which must count it before h goes
def borrowed_after_pause_body(flag):
    for v in [1, 2]:
        if flag == 'never':
            items = []
        h = holding(v, flag)
        items = h.items or []
    return items[0]


def borrowed_after_pause(flag):
    return run(borrowed_after_pause_body, flag)


CASES = [
    ('list_rebound', "[(1,), (2,)]", {}),
    ('slotted_locals', "[(1,), (3,)]", {}),
    ('held_twice', "[(1,), (2,)]", {}),
    ('gen_closed', "[(1,), (2,), (3,)]", {}),
    ('borrowed_kept', "[(1,), (3,)]", {}),
    ('borrowed_after_pause', "[('x',), ('y',)]", {}),
]
