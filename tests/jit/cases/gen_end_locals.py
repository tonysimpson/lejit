# A generator's locals as its body ends, by a return or a raise: they go
# in its frame's order, after the generator is closed (a finaliser or a
# weak reference's callback sees it closed, with no frame), and plain ints
# among them go unseen. A frame object held across the end, its own or
# gi_frame taken between steps, shows the locals the body ended with. At
# a raise the traceback holds the frame, so they go when it does.
import inspect, sys, weakref

LOG = []
GENS = []
REFS = []


def state():
    # the generator as a finaliser sees it, and the frames above the
    # finaliser's
    g = GENS[0] if GENS else None
    if g is None:
        return None
    f = sys._getframe(2)
    names = []
    while f is not None and len(names) < 3:
        names.append(f.f_code.co_name)
        f = f.f_back
    return inspect.getgeneratorstate(g), g.gi_frame is None, names


class Handle:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append((self.name, state()))


class Plain:
    pass


def returns(n):
    a = Handle('a')
    b = Handle('b')
    k = n * 7
    c = Handle('c')

    def inner():
        return c
    yield k
    d = Handle('d')
    t = (Handle('t0'), Handle('t1'))
    yield k + 1
    return


def raises(n):
    a = Handle('a')
    b = Handle('b')
    k = n + 1
    yield k
    c = Handle('c')
    yield 1 // (k - n - 1)


def dead_local(n):
    a = Handle('a')
    unused = Handle('unused')
    yield n
    b = Handle('b')
    yield n + 1


def run(body, n):
    del LOG[:]
    del GENS[:]
    g = body(n)
    GENS.append(g)
    out = []
    try:
        for x in g:
            out.append(x)
    except ZeroDivisionError:
        LOG.append('caught')
    LOG.append('after')
    del GENS[:]
    return out, LOG[:]


def at_return(n):
    return run(returns, n)


def at_raise(n):
    return run(raises, n)


def dead_local_at_end(n):
    return run(dead_local, n)


def holds_own_frame(n):
    x = n
    y = [n, Handle('y')]
    z = 'z'
    yield sys._getframe()
    w = n * 5
    del z
    return x


def gives_gi_frame(n):
    x = n
    y = [n]
    yield x
    w = n * 5
    y.append(w)
    return x


def own_frame_held(n):
    del LOG[:]
    g = holds_own_frame(n)
    f = next(g)
    try:
        next(g)
    except StopIteration as e:
        r = e.value
    out = r, sorted((k, repr(v) if k != 'y' else len(v))
                    for k, v in f.f_locals.items())
    del f
    LOG.append('dropped')
    return out, LOG[:]


def gi_frame_held(n):
    g = gives_gi_frame(n)
    next(g)
    f = g.gi_frame
    try:
        next(g)
    except StopIteration:
        pass
    return sorted(f.f_locals.items()), g.gi_frame


def weak_body(n):
    a = Plain()
    b = Plain()
    k = n + 3
    c = Plain()
    REFS[:] = [weakref.ref(o, lambda _, name=name: LOG.append((name, state())))
               for o, name in ((a, 'a'), (b, 'b'), (c, 'c'))]
    yield k


def weakref_callbacks(n):
    out = run(weak_body, n)
    del REFS[:]
    return out[1]


CASES = [
    ('at_return', [(k,) for k in range(3)], {}),
    ('at_raise', [(k,) for k in range(3)], {}),
    ('dead_local_at_end', [(k,) for k in range(3)], {}),
    ('own_frame_held', [(k,) for k in range(3)], {}),
    ('gi_frame_held', [(k,) for k in range(3)], {}),
    ('weakref_callbacks', [(k,) for k in range(3)], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, DEAD, ENDED
CASES = marked(CASES, {
    'at_raise': DEAD,
    'gi_frame_held': ENDED,
    'own_frame_held': ENDED,
})
