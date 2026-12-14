# Ints computed in compiled code past one digit (2**30), kept as machine
# words: crossing 2**30, 2**31 and 2**63 each way, both signs, with big ints,
# int subclasses and bools, and seen by C and by frames. Wide values are
# built from one-digit arguments (a * b * c), so they are compiled code's own.
import sys

M = 2**30 - 1      # the largest one-digit int
MAX = (153092023, 92737, 649657)       # factors of 2**63 - 1
MIN = (-2**21, 2**21, 2**21)   # -2**63


def adds(a, b, k, step, n):
    t = a * b * k
    seen = 0
    for i in range(n):
        t = t + step
        seen ^= t
    return t, seen


def subs(a, b, k, step, n):
    t = a * b * k
    seen = 0
    for i in range(n):
        t = t - step
        seen = seen + (t & 0xffff)
    return t, seen


def doubles(start, n):
    t = start
    u = start
    seen = []
    for i in range(n):
        t = t + t
        u = u * 2
        if i % 9 == 0:
            seen.append(t == u)
    return t, u, seen


def products(a, b, n):
    t = a
    seen = 0
    for i in range(n):
        t = t * b
        seen ^= t
    return t, seen


def word_edges(a, b, c):
    # a * b * c is 2**63 - 1 or -2**63
    x = a * b * c
    return (x + 1, x - 1, x + x, x * -1, 0 - x, x * 1, x - x, x + 0,
            x * 0, 1 + x, -1 + x)


def bitops(a, b, c, k):
    x = a * b * c
    y = (0 - a) * b * c
    return (x & y, x | y, x ^ y, x & 0xff, y | 1, x ^ -1, x & -1,
            x >> 3, y >> 1, x >> k, y >> k, x >> 63, y >> 63, y >> 64,
            x >> 1000, y >> 1000)


def divmods(a, b, c):
    x = a * b * c
    return (x // 1, x // -1, x % 1, x % -1, x // 2, x // -2, x % 2, x % -2,
            x // 7, x // -7, x % 7, x % -7, x // 64, x % 64, x // -64,
            x % -64, divmod(x, 7), divmod(x, -1), divmod(x, 64))


def divide_by(a, b, c, d):
    x = a * b * c
    return x // d, x % d, divmod(x, d)


def compares(a, b, c):
    x = a * b * c
    y = x + 1
    z = x - 1
    return (x < y, x <= z, x == y - 1, x != z, x > z, x >= y,
            x > 2**40, x < -2**40, x == 2**63 - 1, x == -2**63,
            x < 2**100, x > -2**100, x == M, x > M, x < -M)


def with_big(a, b, c):
    x = a * b * c
    big = 2**100
    return (x + big, big + x, x - big, x * big, big * x, x & big,
            x | big, x ^ big, x // big, big // x, x % big, x < big,
            x * 2**70, (x + big) - big, (x * big) // big)


def big_start(start, step, n):
    # a start too wide to be a word: CPython's slot throughout
    t = start
    for i in range(n):
        t = t + step
    return t


class Sub(int):
    pass


def subclass_and_bool(a, b, c):
    x = a * b * c
    s = Sub(3)
    return (x + s, s * x, x - s, x & s, x // s, x > s, x + True,
            True + x, x - False, x * True, x & True, x + (x > 0),
            type(x + s), type(x + True))


def seen_by_c(a, b, n):
    out = []
    t = a * b
    for i in range(n):
        t = t + t + 1
        out.append(t)
    return (out, str(t), '%d' % t, hex(t), max(t, 0), min(t, 0),
            sorted(out)[:3], t.bit_length(), [x.bit_length() for x in out])


def frame_sees(a, b, c):
    x = a * b * c
    y = x + x
    seen = sys._getframe().f_locals
    return seen['x'] == x, seen['y'] == y, str(seen['x']), str(seen['y'])


def raises_with(a, b, c):
    x = a * b * c
    y = x - 1
    return y // (x - x)


def traceback_sees(a, b, c):
    try:
        raises_with(a, b, c)
    except ZeroDivisionError as e:
        tb = e.__traceback__.tb_next
        seen = tb.tb_frame.f_locals['x'], tb.tb_frame.f_locals['y']
        del e, tb
        return seen


def overflow_late(a, b, n):
    # the add first overflows after about a thousand iterations
    step = a * b
    t = 0
    for i in range(n):
        t = t + step
    return t


def mul_overflow_late(n):
    t = 3
    for i in range(n):
        t = t * 3
    return t


def back_down(a, b, k, n):
    # down from past 2**63 to one digit and below zero
    t = a * b * k
    t = t * 4
    out = []
    for i in range(n):
        t = t // 3
        out.append(t & 7)
    for i in range(n):
        t = t - 2**28
    return t, out


def read_from_list(xs, n):
    # ints read from memory, of one digit, two and three, mixed, of
    # either sign, in one loop
    t = 0
    out = []
    for k in range(n):
        for x in xs:
            t = t + x - (x >> 1)
            out.append(x & 0xFFFF)
    return t, out[-len(xs):]


CASES = [
    ('read_from_list', "[([0, 1, -1, (1 << 30) - 1, 1 << 30, -(1 << 30), "
     "(1 << 45) + 3, -(1 << 59), (1 << 62) + 1, -(1 << 61), 7], 20)]", {}),
    ('adds', [(1, 1, 1, M, 5), (3, 2**29, 1, -2**29, 8),
              (M, M, 8, M, 20), (-M, M, 8, -M, 20),
              (M, M, 4, -M, 10)], {}),
    ('subs', [(1, 1, 1, -M, 6), (M, M, 8, -M, 20), (-M, M, 8, M, 20),
              (3, 2**29, 1, 2**29, 8)], {}),
    ('doubles', [(1, 70), (-1, 70), (3, 64), (-M, 40), (0, 10)], {}),
    ('products', [(3, 3, 45), (-3, 3, 45), (M, -M, 4), (7, -1, 6),
                  (2, 2, 70), (-2, 2, 70)], {}),
    ('word_edges', [MAX, MIN, (M, M, 1), (-M, M, 2)], {}),
    ('bitops', [MAX + (5,), MIN + (63,), MIN + (64,), (M, M, 7, 0),
                (M, -M, 3, 1000), (1, 1, 1, 2)], {}),
    ('divmods', [MAX, MIN, (M, M, 3), (-M, M, 5), (M, -7, 1), (0, 1, 1)],
     {}),
    ('divide_by', [MIN + (-1,), MAX + (-1,), MIN + (7,), (M, M, 2, -1),
                   MIN + (0,), (5, 1, 1, -1)], {}),
    ('compares', [MAX, MIN, (M, M, 1), (-M, M, 1), (M, 1, 1), (-M, 1, 1),
                  (2**15, 2**15, 1)], {}),
    ('with_big', [MAX, MIN, (M, M, 7), (-3, 1, 1)], {}),
    ('big_start', [(2**64, M, 10), (-2**64, -M, 10), (2**63 - 5, 1, 10)],
     {}),
    ('subclass_and_bool', [MAX, MIN, (M, M, 3), (1, 1, 1)], {}),
    ('seen_by_c', [(M, M, 6), (-M, M, 6), (1, 1, 40), (-1, 1, 70)], {}),
    ('frame_sees', [MAX, MIN, (M, M, 3), (-M, 2, 1)], {}),
    ('traceback_sees', [MAX, MIN, (M, M, 3), (-M, 2, 1)], {}),
    ('overflow_late', [(2**26, 2**27, 1100), (-2**26, 2**27, 1100),
                       (2**26, 2**27, 10)], {}),
    ('mul_overflow_late', [(30,), (39,), (40,), (60,)], {}),
    ('back_down', [(M, M, 8, 50), (-M, M, 8, 50)], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, DEAD
CASES = marked(CASES, {
    'traceback_sees': DEAD,
})
