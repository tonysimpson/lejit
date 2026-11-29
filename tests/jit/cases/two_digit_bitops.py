# & | ^ and >> on ints of up to two digits are read as words at run time,
# with no split: their results, signs and types are CPython's, those in the
# small-int cache are its objects, and wider ints (three digits, past a
# word) go to CPython's slot.

EDGES = [0, 1, -1, 255, (1 << 30) - 1, 1 << 30, -(1 << 30), (1 << 31) - 1,
         1 << 31, -(1 << 31), 0xFFFFFFFF, -0xFFFFFFFF, (1 << 60) - 1,
         -((1 << 60) - 1), 1 << 60, -(1 << 60), (1 << 62) + 5, (1 << 63) - 1,
         -(1 << 63), 1 << 63, 1 << 64, -(1 << 64) - 3, 3 << 90]

COUNTS = [0, 1, 4, 29, 30, 31, 32, 60, 63, 64, 100, -1]


def seen(r):
    # the value, its type and whether it is the int CPython would share
    return r, type(r).__name__, r is int(str(r))


def ops(values):
    out = []
    for a in values:
        for b in values:
            out.append((seen(a & b), seen(a | b), seen(a ^ b)))
    return out


def shifts(values, counts):
    out = []
    for a in values:
        for n in counts:
            try:
                out.append(seen(a >> n))
            except ValueError as e:
                out.append(str(e))
    return out


def with_constants(values):
    # constants of two digits and past one word, on either side
    out = []
    for a in values:
        out.append((seen(a & 0xFFFFFFFF), seen(0xFFFFFFFF ^ a),
                    seen(a | (1 << 40)), seen((3 << 90) & a),
                    seen(a ^ -(1 << 45))))
    return out


def chained(values):
    # results kept as words through further operations, boxed at the end
    out = []
    for a in values:
        for b in values:
            x = (a ^ b) & (a | 0xFF00FF00) ^ (b >> 3)
            out.append(seen(x))
            out.append(seen(x >> 24 & 0xFF))
            out.append(seen(x + 1))
    return out


def read_then_other_ops(values):
    # a real int read by a bitwise operation, then by operations that take
    # one digit only
    out = []
    for a in values:
        x = a ^ 1
        out.append((seen(x), seen(a + 1), seen(-a), seen(~a), seen(a * 3),
                    seen(a << 2), seen(1 << 3 >> (a & 7)), a == x, hash(a)))
    return out


def table_rounds(rounds, big):
    # table words XORed in a loop, as an AES round does
    base = (1 << 31) if big else 0
    t1 = [base | (i * 2654435761 & 0x3FFFFFFF) for i in range(256)]
    t2 = [(i * 40503) & 0x3FFFFFFF | (base if i % 3 else 0)
          for i in range(256)]
    t = [1, 2, 3, 4]
    for r in range(rounds):
        a = [0, 0, 0, 0]
        for i in range(4):
            a[i] = (t1[(t[i] >> 24) & 0xFF] ^ t2[(t[(i + 1) % 4] >> 16) & 0xFF]
                    ^ t[(i + 2) % 4] ^ r)
        t = a
    return t


CASES = [
    ('ops', [(EDGES,)], {}),
    ('shifts', [(EDGES, COUNTS)], {}),
    ('with_constants', [(EDGES,)], {}),
    ('chained', [(EDGES,)], {}),
    ('read_then_other_ops', [(EDGES,)], {}),
    ('table_rounds', [(50, 0), (50, 1)], {}),
]
