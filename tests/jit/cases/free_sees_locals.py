# A free that runs Python sees the frame as CPython would: a __del__ run
# by a local's free reads its caller's f_locals and finds the locals
# there, compact ones too, while the frame holds a block read from a slot
# of another.
import sys

SEEN = []


class Box:
    def __init__(self, v, next):
        self.v = v
        self.next = next


def shown(f, name):
    if name not in f:
        return 'missing'
    x = f[name]
    while isinstance(x, Box):
        x = x.v
    return x


class Spy:
    # a class with __del__ is never compact: it stays real
    def __del__(self):
        f = sys._getframe(1)
        SEEN.append((f.f_code.co_name,) +
                    tuple(shown(f.f_locals, k) for k in ('a', 'c', 'h', 'y')))


# recursive past the inlining depth, so not inlined: what it is given goes
# compact
def keep(b, n):
    if n > 0:
        return keep(b, n - 1)
    return b.v


def borrowed_at_free(n):
    # a is held by h too, so it stays compact; y is read from a's block
    # after the last call, so the frame borrows it at the free
    del SEEN[:]
    out = []
    for i in range(n):
        a = Box(i, Box(-i, None))
        h = Box(a, None)
        c = Box(i * 10, None)
        keep(h, 10)
        keep(c, 10)
        s = Spy()
        y = a.next
        s = None
        out.append((y.v, c.v, a.v, h.v.v))
    return out, SEEN[:]


def holder_dropped_at_free(n):
    # the holders' locals are gone; only what was read from them is left
    del SEEN[:]
    out = []
    for i in range(n):
        a = Box(i, Box(-i, None))
        h = Box(a, None)
        c = Box(i * 10, None)
        keep(h, 10)
        keep(c, 10)
        s = Spy()
        y = a.next
        a = h = None
        s = None
        out.append((y.v, c.v))
    return out, SEEN[:]


def virtual_at_free(n):
    # h is the frame's alone, so it is a virtual instance again after the
    # call
    del SEEN[:]
    out = []
    for i in range(n):
        h = Box(Box(i, Box(-i, None)), None)
        c = Box(i * 10, None)
        keep(h, 10)
        keep(c, 10)
        s = Spy()
        y = h.v.next
        s = None
        out.append((y.v, c.v, h.v.v))
    return out, SEEN[:]


def returning(i):
    a = Box(i, Box(-i, None))
    h = Box(a, None)
    keep(h, 10)
    s = Spy()
    y = a.next
    return y.v


def freed_at_return(n):
    # the frame is gone by its return's frees: its caller is seen
    del SEEN[:]
    out = []
    for i in range(n):
        c = Box(i * 10, None)
        keep(c, 10)
        out.append(returning(i))
    return out, SEEN[:]


CASES = [
    ('borrowed_at_free', "[(20,)]", {}),
    ('holder_dropped_at_free', "[(20,)]", {}),
    ('freed_at_return', "[(20,)]", {}),
    ('virtual_at_free', "[(20,)]", {
        'xfail': "a free that runs Python leaves virtual instances out of "
                 "its locals map: it doesn't make them compact as a call "
                 "does"}),
]
