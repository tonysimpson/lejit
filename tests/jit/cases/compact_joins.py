# A local that is a compact block on one path into a join and a real
# object on another shares one version after it: the block is made real
# where the paths meet. That is only a change of form: identity and when
# __del__ runs are CPython's.
import sys

LOG = []


class Res:
    # a class with __del__ is never compact: the blocks hold it real
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('del', self.k))


class N:
    def __init__(self, v, r):
        self.v = v
        self.r = r


# the real object arrives first
def real_first(n, REAL):
    keep = []
    total = 0
    for i in range(n):
        keep.append(N(i, None))
        if i & 1:
            x = keep[-1]
        else:
            x = REAL
        total += x.v
    return total


# the block arrives first, twice before the real one
def compact_first(n, REAL):
    keep = []
    total = 0
    for i in range(n):
        keep.append(N(i, None))
        if i % 3 != 2:
            x = keep[-1]
        else:
            x = REAL
        total += x.v
    return total


# carried round the loop head
def carried(n, REAL):
    keep = []
    x = REAL
    total = 0
    for i in range(n):
        total += x.v
        keep.append(N(i, None))
        if i % 3:
            x = keep[-1]
        else:
            x = REAL
    return total, x.v


# the object made real at the join is the one the list holds
def same_object(n, REAL):
    keep = []
    out = []
    for i in range(n):
        keep.append(N(i, None))
        if i & 1:
            x = keep[-1]
        else:
            x = REAL
        out.append((x is keep[-1], x is REAL, id(x) == id(keep[-1])))
    return out


# the join holds the only reference: dropping it runs __del__ there
def dropped_joined(n, REAL):
    del LOG[:]
    keep = []
    for i in range(n):
        keep.append(N(i, Res(i)))
        if i % 3:
            x = keep[-1]
            keep[-1] = None
        else:
            x = REAL
        LOG.append(('joined', i))
        x = None
        LOG.append(('dropped', i))
    return LOG[:]


# a frame read after the join sees the object
def seen_by_frame(n, REAL):
    keep = []
    out = []
    for i in range(n):
        keep.append(N(i, None))
        if i & 1:
            x = keep[-1]
        else:
            x = REAL
        if i == n - 1:
            seen = sys._getframe().f_locals['x']
            out.append((seen.v, seen is x))
            del seen
        out.append(x.v)
    return out


CASES = [
    ('real_first', "[(10, N(1000, None)), (31, N(1000, None))]", {}),
    ('compact_first', "[(10, N(1000, None)), (31, N(1000, None))]", {}),
    ('carried', "[(10, N(1000, None)), (31, N(1000, None))]", {}),
    ('same_object', "[(10, N(1000, None))]", {}),
    ('dropped_joined', "[(10, N(1000, None))]", {}),
    ('seen_by_frame', "[(10, N(1000, None))]", {}),
]
