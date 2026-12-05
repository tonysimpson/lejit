# A free that runs Python shows the frame that made it as CPython would:
# a __del__ or weakref callback run by a decref sees its caller's locals
# through sys._getframe, whether the object freed was real or a compact
# block holding it.
import sys, weakref

SEEN = []


def look():
    f = sys._getframe(2)
    names = sorted(k for k in f.f_locals if not k.startswith('_'))
    SEEN.append((f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
                 names, f.f_locals.get('i'), f.f_locals.get('total')))


class Res:
    # a class with __del__ is never compact: blocks hold it real
    def __init__(self, k):
        self.k = k

    def __del__(self):
        look()


class N:
    def __init__(self, r):
        self.r = r


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def real_freed(n):
    del SEEN[:]
    total = 0
    for i in range(n):
        r = Res(i)
        total += r.k
        r = None
    return SEEN[:]


def block_freed(n):
    del SEEN[:]
    total = 0
    for i in range(n):
        b = N(Res(i))
        total += b.r.k
        b = None
    return SEEN[:]


def block_deleted(n):
    del SEEN[:]
    total = 0.5
    for i in range(n):
        b = N(Res(i))
        p = P(i, total)
        total += b.r.k + p.y
        del b
    return SEEN[:]


def callback_freed(n):
    del SEEN[:]
    total = 0
    keep = []
    for i in range(n):
        r = N(i)
        keep.append(weakref.ref(r, lambda w: look2()))
        total += i
        r = None
    return SEEN[:]


def look2():
    f = sys._getframe(2)
    SEEN.append((f.f_code.co_name, f.f_locals.get('i'),
                 f.f_locals.get('total')))


def inner(i):
    b = N(Res(i))
    j = i * 2
    b = None
    return j


def inlined_freed(n):
    del SEEN[:]
    total = 0
    for i in range(n):
        total += inner(i)
    return SEEN[:]


def look_values():
    f = sys._getframe(2)
    p = f.f_locals.get('p')
    SEEN.append((f.f_code.co_name, f.f_locals.get('i'),
                 None if p is None else (p.x, p.y)))


class Res2(Res):
    def __del__(self):
        look_values()


def compact_values_seen(n):
    del SEEN[:]
    for i in range(n):
        p = P(i, i + 1)
        b = N(Res2(i))
        b = None
        p.x += 1
    return SEEN[:]


def borrowed_at_free(n):
    del SEEN[:]
    t = P(P(0, 1), 2)
    for i in range(n):
        p = t.x
        b = N(Res2(i))
        b = None
        p.y += i
    return SEEN[:], t.x.y


def raw_blocks(n):
    total = 0
    for i in range(n):
        p = P(i, 2.5)
        total += p.x + p.y
        p = None
    return total


CASES = [
    ('real_freed', "[(20,)]", {}),
    ('block_freed', "[(20,)]", {}),
    ('block_deleted', "[(20,)]", {}),
    ('callback_freed', "[(20,)]", {}),
    ('inlined_freed', "[(20,)]", {}),
    ('compact_values_seen', "[(20,)]", {}),
    ('borrowed_at_free', "[(20,)]", {}),
    ('raw_blocks', "[(20,)]", {}),
]
