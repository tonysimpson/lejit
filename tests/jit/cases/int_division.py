# Int // % divmod() and / on words: run-time and constant divisors over
# both signs, zero, +-1, powers of two, the 64-bit limits and 2**53 +- 1,
# against CPython. Wide words are built in compiled code from one-digit
# factors, as in word_ints, so they are compiled code's own.
M = 2**30 - 1
MAX = (153092023, 92737, 649657)       # factors of 2**63 - 1
MIN = (-2**21, 2**21, 2**21)           # -2**63
P53 = (2**26, 2**27, 1)                # 2**53

EDGES = [0, 1, -1, 2, -2, 3, -3, 7, -7, 8, -8, 64, -64, 1000003, -1000003,
         M, -M, M + 1, -M - 1, 2**31, -2**31, 2**53 - 1, 2**53, 2**53 + 1,
         -2**53 + 1, -2**53, -2**53 - 1, 2**59 + 5, -2**59 - 5]
DIVISORS = [1, -1, 2, -2, 3, -3, 7, -7, 8, -8, 64, -64, 1000003, -1000003,
            M, -M, M + 1, 2**31, -2**31, 2**53 - 1, 2**53 + 1, -2**53 - 1,
            2**59 + 5]


def by_each(xs, ds):
    # run-time dividend and divisor, read from lists
    out = []
    for x in xs:
        for d in ds:
            out.append((x // d, x % d, divmod(x, d)))
    return out


def true_by_each(xs, ds):
    out = []
    for x in xs:
        for d in ds:
            out.append(repr(x / d))
    return out


def by_constants(xs):
    out = []
    for x in xs:
        out.append((x // 3, x % 3, x // -3, x % -3, x // 7, x % 7, x // 10,
                    x % 10, x // -10, x % -10, x // 1000003, x % 1000003,
                    x // 2, x % 2, x // 64, x % 64, x // -64, x % -64,
                    x // -1, x % -1, x // 1, x % 1, divmod(x, 10),
                    divmod(x, -7), divmod(x, 8), x // (2**53 + 1),
                    x % (2**62 + 3), x // -(2**63)))
    return out


def true_by_constants(xs):
    out = []
    for x in xs:
        out.append(repr((x / 3, x / -3, x / 10, x / 2, x / -1, x / 7.0,
                         x / (2**53 - 1), x / (2**53 + 1), 3 / (x or 1),
                         -(2**53) / (x or 1))))
    return out


def wide(a, b, c, d):
    # a dividend, and a divisor, made in compiled code past one digit
    x = a * b * c
    y = d * b
    return (x // d, x % d, divmod(x, d), x // y, x % y, divmod(x, y),
            y // x, y % x, x // 3, x % -3, x // -1, x % -1, divmod(x, -1),
            repr(x / d), repr(y / d), repr(x / y))


def least_over_minus_one(a, b, c, d):
    # -2**63 // -1 is 2**63, a big int; the processor traps on it
    x = a * b * c
    return x // d, x % d, divmod(x, d), x // -1, x % -1, divmod(x, -1)


def exact_limits(a, b, c, d):
    # / of 2**53 +- 1 and its neighbours: the slot past 2**53
    x = a * b * c
    out = []
    for k in (-2, -1, 0, 1, 2):
        out.append(repr((x + k) / d))
        out.append(repr(d / (x + k)))
        out.append(repr(-(x + k) / d))
    return out


def in_place(xs, d):
    out = []
    for x in xs:
        t = x
        t //= d
        u = x
        u %= d
        v = x
        v //= 7
        w = x
        w %= -7
        z = x
        z /= d
        out.append((t, u, v, w, repr(z)))
    return out


def loop_counts(n, d):
    # the shapes of hot code: index wrap-round, digit sums, averages
    total = 0
    digits = 0
    s = 0.0
    for i in range(n):
        total += i % d
        k = i
        while k:
            digits += k % 10
            k //= 10
        s += i / d
        if i % 3 == 0:
            total -= i // d
    return total, digits, repr(s)


def zero_divisors(x, d):
    out = []
    for op in range(5):
        try:
            if op == 0:
                r = x // d
            elif op == 1:
                r = x % d
            elif op == 2:
                r = divmod(x, d)
            elif op == 3:
                r = x / d
            else:
                y = x
                y //= d
                r = y
            out.append(r)
        except ZeroDivisionError as e:
            out.append((type(e).__name__, str(e)))
    return out


def zero_constant(x):
    out = []
    for op in range(4):
        try:
            if op == 0:
                r = x // 0
            elif op == 1:
                r = x % 0
            elif op == 2:
                r = divmod(x, 0)
            else:
                r = x / 0
            out.append(r)
        except ZeroDivisionError as e:
            out.append(str(e))
    return out


def zero_late(xs, ds):
    # a divisor of zero after many that aren't
    out = []
    for x in xs:
        for d in ds:
            try:
                out.append((x // d, x % d, x / d))
            except ZeroDivisionError as e:
                out.append(str(e))
    return out


class Sub(int):
    pass


class OwnDiv(int):
    def __floordiv__(self, other):
        return ('floordiv', int(self), other)

    def __rfloordiv__(self, other):
        return ('rfloordiv', other, int(self))

    def __mod__(self, other):
        return ('mod', int(self), other)

    def __rmod__(self, other):
        return ('rmod', other, int(self))

    def __truediv__(self, other):
        return ('truediv', int(self), other)

    def __rtruediv__(self, other):
        return ('rtruediv', other, int(self))

    def __divmod__(self, other):
        return ('divmod', int(self), other)

    def __rdivmod__(self, other):
        return ('rdivmod', other, int(self))


def subclasses(x, d):
    s = Sub(d)
    o = OwnDiv(d)
    return (x // s, x % s, divmod(x, s), repr(x / s), Sub(x) // d,
            Sub(x) % d, repr(Sub(x) / d), type(Sub(x) // d),
            x // o, x % o, divmod(x, o), x / o, o // x, o % x,
            divmod(o, x), o / x)


def bools(x):
    return (x // True, x % True, divmod(x, True), repr(x / True),
            True // 2, True % 2, False // 3, repr(True / 2),
            repr(False / -3), divmod(True, 2), (x > 0) // 1)


def big_operands(x, d):
    big = 2**100 + 7
    return (x // big, big // d, x % big, big % d, divmod(big, d),
            repr(x / big), repr(big / d), (big * d) // d, (x * big) % big)


CASES = [
    ('by_each', [(EDGES, DIVISORS)], {}),
    ('true_by_each', [(EDGES, DIVISORS)], {}),
    ('by_constants', [(EDGES,)], {}),
    ('true_by_constants', [(EDGES,)], {}),
    ('wide', [MAX + (7,), MIN + (7,), MAX + (-3,), MIN + (-3,),
              MAX + (2**29,), MIN + (-2**29,), (M, M, 3, M), (-M, M, 5, -M),
              P53 + (3,), (1, 1, 1, 1)], {}),
    ('least_over_minus_one', [MIN + (-1,), MAX + (-1,), MIN + (1,),
                              (M, -M, 1, -1)], {}),
    ('exact_limits', [P53 + (1,), P53 + (3,), P53 + (-7,), P53 + (2**30,),
                      (1, 1, 1, 3)], {}),
    ('in_place', [(EDGES, 3), (EDGES, -7), (EDGES, 64), (EDGES, 2**53 + 1)],
     {}),
    ('loop_counts', [(2000, 7), (2000, 16), (500, -3)], {}),
    ('zero_divisors', [(7, 0), (-2**59, 0), (0, 0), (7, 2)], {}),
    ('zero_constant', [(7,), (2**59,)], {}),
    ('zero_late', [([5, -5, 2**40], [3, -1, 7, 0, 2])], {}),
    ('subclasses', [(17, 5), (-17, 5), (2**59, -7), (0, 3)], {}),
    ('bools', [(5,), (-5,), (0,)], {}),
    ('big_operands', [(5, 7), (-2**59, -3), (2**40, 2**30)], {}),
]
