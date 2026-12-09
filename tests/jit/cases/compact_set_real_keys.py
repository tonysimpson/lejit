# Compact sets of instances with a Python __hash__ and __eq__, where C
# code has made some stored keys real (sys.getrefcount here): a new key compared
# with them is compared by compiled code, and the stored key stays the one
# found.


import sys


class V:
    log = None
    raise_on = None
    grow = None

    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __hash__(self):
        return hash((self.x, self.y))

    def __eq__(self, o):
        if V.log is not None:
            V.log.append((self.x, self.y, o.x, o.y))
        if V.raise_on is not None and self.x == V.raise_on:
            raise KeyError(self.x)
        if V.grow is not None:
            V.grow.add(V(100 + len(V.grow), 0))
        return self.x == o.x and self.y == o.y


class Collide(V):
    def __hash__(self):
        return self.x % 2


def hits(n):
    s = set()
    for i in range(n):
        k = V(i % 7, i % 3)
        if k not in s:
            s.add(k)
            sys.getrefcount(k)
    found = 0
    for i in range(n):
        if V(i % 7, i % 3) in s:
            found += 1
        if V(i, -1) in s:
            found += 100
    return found, len(s), sorted((k.x, k.y) for k in s)


def identity(n):
    first = V(1, 2)
    s = {first}
    sys.getrefcount(first)
    for i in range(n):
        s.add(V(1, 2))
    return len(s), next(iter(s)) is first


def collisions(n):
    V.log = log = []
    s = set()
    for i in range(n):
        k = Collide(i, 0)
        s.add(k)
        if i % 2:
            sys.getrefcount(k)
    out = [Collide(i, 0) in s for i in range(n + 2)]
    V.log = None
    return out, len(s), len(log) > 0


def raising(n):
    s = set()
    for i in range(n):
        k = V(i, 0)
        s.add(k)
        sys.getrefcount(k)
    out = []
    V.raise_on = 2
    try:
        for i in range(n):
            try:
                out.append(V(i, 0) in s)
            except KeyError as e:
                out.append(('raised', e.args))
    finally:
        V.raise_on = None
    return out


def grows(n):
    s = set()
    for i in range(n):
        k = V(i, 0)
        s.add(k)
        sys.getrefcount(k)
    V.grow = s
    try:
        out = [V(i, 0) in s for i in range(n)]
    finally:
        V.grow = None
    return out, len(s)


CASES = [
    ('hits', [(3,), (40,)], {}),
    ('identity', [(1,), (10,)], {}),
    ('collisions', [(4,), (12,)], {}),
    ('raising', [(5,)], {}),
    ('grows', [(4,)], {}),
]
