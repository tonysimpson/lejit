# A callee's return contexts: several at one call site, each compiled the
# first time it returns there, in an order that differs between call
# sites; more than a call site compiles before it merges, after which the
# old ones go on through conversions; a value of each kind returned to C,
# to the code that releases a kept frame, and from a callee that raises
# after it has numbered some. Each callee has a loop, so it is called, not
# inlined.
import sys


def kinds(i):
    for _ in range(1):
        pass
    k = i % 4
    if k == 0:
        return i + 1
    if k == 1:
        return i * 0.5
    if k == 2:
        return i > 5
    return (i, i)


def forwards(n):
    out = []
    for i in range(n):
        out.append(kinds(i))
    return out


def backwards(n):
    # the same callee, its contexts first seen here in another order
    out = []
    for i in range(n, 0, -1):
        out.append(kinds(i))
    return out


def summed(n):
    # the values used at once, not stored
    total = 0.0
    for i in range(n):
        v = kinds(i)
        if type(v) is tuple:
            total += v[0] - v[1]
        else:
            total += v
    return total


def five(i):
    for _ in range(1):
        pass
    k = i % 6
    if k == 0:
        return i * 3
    if k == 1:
        return i * 0.25
    if k == 2:
        return i % 4 == 0
    if k == 3:
        return (i, -i)
    if k == 4:
        return [i]
    return None


def merged(n):
    # more contexts than versions at one call site: they merge, and those
    # compiled before go on as objects
    out = []
    for i in range(n):
        out.append(five(i))
    for i in range(n):
        out.append(five(i))
    return out


def merged_late(n):
    # the merge comes after many calls through each version
    total = 0.0
    for i in range(n):
        v = five(i % 3)
        total += v
    for i in range(n):
        v = five(i)
        if type(v) is tuple:
            total += v[0] * 2 + v[1]
        elif v is not None and type(v) is not list:
            total += v
    return total


def picky(i):
    for _ in range(1):
        pass
    if i == 7:
        raise KeyError(i)
    if i % 2:
        return i * 0.5
    return i


def raising(n):
    out = []
    for i in range(n):
        try:
            out.append(picky(i))
        except KeyError as e:
            out.append(('error', e.args))
    return out


def maybe(i):
    for _ in range(1):
        pass
    if i % 3 == 0:
        return None
    if i % 3 == 1:
        return Ellipsis
    return i


def nones(n):
    # None and other objects that live for good, known to the caller
    out = []
    for i in range(n):
        v = maybe(i)
        out.append((v is None, v is Ellipsis, v))
    return out, list(map(maybe, range(n)))


def mixed_key(i):
    for _ in range(1):
        pass
    if i % 2:
        return i * 0.5
    return -i


def from_c(n):
    data = list(range(n))
    return (list(map(kinds, data)), list(map(five, data)),
            sorted(data, key=mixed_key))


def kept(i, frames):
    for _ in range(1):
        pass
    frames.append(sys._getframe())
    if i % 3 == 0:
        return i
    if i % 3 == 1:
        return i * 0.5
    return i > 4


def kept_frames(n):
    frames = []
    out = []
    for i in range(n):
        out.append(kept(i, frames))
    return out, len(frames)


CASES = [
    ('forwards', [(3,), (13,)], {}),
    ('backwards', [(13,)], {}),
    ('summed', [(17,)], {}),
    ('merged', [(4,), (25,)], {}),
    ('merged_late', [(40,)], {}),
    ('raising', [(12,)], {}),
    ('from_c', [(14,)], {}),
    ('kept_frames', [(10,)], {}),
    ('nones', [(2,), (10,)], {}),
]
