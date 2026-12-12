# Float constants stored into instance and dict slots keep their values:
# -0.0, inf and a NaN's bits too. Their identity is not kept: a read may
# give a new float, so identity is not compared here.
import math
import struct

NAN = struct.unpack('<d', struct.pack('<Q', 0x7FF8DEADBEEF0001))[0]


class Vec:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def bits(x):
    return struct.unpack('<Q', struct.pack('<d', x))[0]


def stored(n):
    vs = [Vec(0.0, -0.0), Vec(math.inf, -math.inf), Vec(1.5, NAN)]
    for i in range(n):
        vs.append(Vec(i * 0.5, i * -1.0))
    out = []
    for v in vs:
        out.append((repr(v.x), repr(v.y), bits(v.x), bits(v.y), v.x == v.y,
                    v.x == 0.0, v.y != v.y, math.copysign(1.0, v.y)))
    return out


def overwritten(n):
    v = Vec(n * 1.0, n * 2.0)
    out = []
    for i in range(n):
        v.x = 0.0 if i % 2 else -0.0
        v.y = NAN if i % 3 else math.inf
        out.append((repr(v.x), bits(v.x), bits(v.y), v.x + v.y,
                    str((v.x, v.y))))
    return out


def summed(n):
    vs = [Vec(0.0, 0.0) for _ in range(n)]
    for i in range(n):
        vs[i].x += i * 0.25
        vs[i].y -= 1.5
    total = 0.0
    for v in vs:
        total += v.x * v.y
    return total, repr(vs[0].x), repr(vs[-1].y)


def dicts(n):
    out = []
    for i in range(n):
        d = {'x': 0.0, 'y': -0.0}
        d['z'] = NAN
        d['x'] = 1.5 if i % 2 else d['x']
        out.append((repr(d['x']), bits(d['y']), bits(d['z']), repr(d)))
    return out


CASES = [
    ('stored', [(5,), (20,)], {}),
    ('overwritten', [(7,)], {}),
    ('summed', [(10,)], {}),
    ('dicts', [(6,)], {}),
]
