# A callee's return contexts: several at one call site, each compiled the
# first time it returns there, in an order that differs between call
# sites; more than a call site compiles before it merges, after which the
# old ones go on through conversions; a value of each kind returned to C,
# to the code that releases a kept frame, and from a callee that raises
# after it has numbered some. An error returns in a context of its own:
# raised before any return, after a merge, to C, through a kept frame and
# out of a generator compiled into its consumer; a shape returned to C by
# an entry that unifies with code compiled for a call. A shape's doubles
# travel in XMM registers beside its other parts: several of them, among
# ints, exact to the bit, to compiled code and to C. Each callee has a
# loop, so it is called, not inlined.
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


SLOTS_SRC = """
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

def caller(n):
    out = []
    for i in range(n):
        out.append(five(i))
    return out
"""


def collect(n=8):
    import gc
    for _ in range(n):
        gc.collect()


def slots_across_collections():
    # code compiled for each return kind, merged too, kept through the
    # mark while the caller stays, then freed with its code objects
    ns = {}
    exec(SLOTS_SRC, ns)
    a = ns['caller'](30)
    collect()
    b = ns['caller'](30)
    collect(2)
    c = list(map(ns['caller'], [30]))[0]
    ns.clear()
    collect()
    return a == b == c, a


def slots_in_running_frame():
    # a frame in a loop whose calls return each kind runs through
    # collections, the code for each kind reached only from its record
    out = []
    for k in range(4):
        collect(3)
        for i in range(12):
            out.append(five(i))
    return out


def six(i):
    for _ in range(1):
        pass
    k = i % 7
    if k == 6:
        raise ValueError(i)
    return five(k)


def errors_merged(n):
    # errors at a call site before and after its versions merge
    out = []
    for i in range(n):
        try:
            out.append(six(i))
        except ValueError as e:
            out.append(('error', e.args))
    return out


def fails_first(i):
    for _ in range(1):
        pass
    if i < 3:
        raise IndexError(i)
    return i * 2


def errors_before_returns(n):
    # the callee raises before it has numbered any context
    out = []
    for i in range(n):
        try:
            out.append(fails_first(i))
        except IndexError as e:
            out.append(('error', e.args))
    return out


def errors_to_c(n):
    out = []
    for i in range(n):
        try:
            out.append(list(map(six, range(i))))
        except ValueError as e:
            out.append(('error', e.args))
    return out


def kept_raising(i, frames):
    for _ in range(1):
        pass
    frames.append(sys._getframe())
    if i % 3 == 2:
        raise KeyError(i)
    return i * 0.5 if i % 3 else i


def errors_kept_frames(n):
    frames = []
    out = []
    for i in range(n):
        try:
            out.append(kept_raising(i, frames))
        except KeyError as e:
            out.append(('error', e.args, e.__traceback__.tb_next.tb_frame
                        is frames[-1]))
    return out, len(frames)


def gen_raising(n, bad):
    return list(x // (x - bad) for x in range(n))


def errors_fused(n):
    out = []
    for bad in range(-1, n + 1):
        try:
            out.append(gen_raising(n, bad))
        except ZeroDivisionError as e:
            out.append(('error', str(e)))
    return out


def deep_raise(d):
    for _ in range(1):
        pass
    if d == 0:
        raise RuntimeError('bottom')
    return deep_raise(d - 1) + 1


def errors_deep(n):
    out = []
    for d in range(n):
        try:
            out.append(deep_raise(d))
        except RuntimeError as e:
            tb, depth = e.__traceback__, 0
            while tb is not None:
                depth += 1
                tb = tb.tb_next
            out.append(('error', depth))
    return out


def pair_kw(a, b=None, **kw):
    for _ in range(1):
        pass
    return (a, b)


def forwards_kw(a, b, **kw):
    for _ in range(1):
        pass
    return pair_kw(a, b, **kw)


def unified_entry(n):
    # pair_kw is compiled first for the call in forwards_kw, which owns
    # the dict it binds to kw; the entry from C then matches that code,
    # with code of its own that takes a reference to the dict
    return (list(map(forwards_kw, range(n), range(n))),
            list(map(pair_kw, range(n), range(n))))


def doubled(i, x):
    for _ in range(1):
        pass
    if i % 3 == 0:
        return x * 0.5
    if i % 3 == 1:
        return (x + 0.25, i, -x, x * x, i + 1)
    return (i, x * 2.0)


def bits(v):
    import struct
    if isinstance(v, tuple):
        return tuple(bits(w) for w in v)
    return struct.pack('<d', v).hex() if isinstance(v, float) else v


def doubles(n):
    out = []
    for i in range(n):
        for x in (1.5, -0.0, float('nan'), 1e308, float('-inf')):
            out.append(bits(doubled(i, x)))
    return out, [bits(v) for v in map(doubled, range(n), [0.75] * n)]


CASES = [
    ('doubles', [(4,), (7,)], {}),
    ('forwards', [(3,), (13,)], {}),
    ('backwards', [(13,)], {}),
    ('summed', [(17,)], {}),
    ('merged', [(4,), (25,)], {}),
    ('merged_late', [(40,)], {}),
    ('raising', [(12,)], {}),
    ('from_c', [(14,)], {}),
    ('kept_frames', [(10,)], {}),
    ('nones', [(2,), (10,)], {}),
    ('slots_across_collections', [()],
     {'compiles_each_call': 'compiles fresh code objects on every call',
      'interpreted': 'calls exec',
      'objects': 'each call compiles fresh code, which makes objects'}),
    ('slots_in_running_frame', [()], {}),
    ('errors_merged', [(8,), (30,)], {}),
    ('errors_before_returns', [(8,)], {}),
    ('errors_to_c', [(9,)], {}),
    ('errors_kept_frames', [(9,)], {}),
    ('errors_fused', [(5,)], {}),
    ('errors_deep', [(6,)], {}),
    ('unified_entry', [(4,)], {}),
]
