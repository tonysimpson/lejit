# Ints made floats, floats compared with ints, x ** 2, ** to known
# exponents and math.sqrt, on edge values: zeros, infinities, NaNs, ints
# just past 2**53, 2**63 and 2**1023, negative bases, bools and int and
# float subclasses (with methods of their own, which float arithmetic
# doesn't call and math calls). Ints arrive as arguments (real ints) and
# are computed here (words), and some are constants.
import math

INTS = [0, 1, -1, 7, -7, 2**30 - 1, 2**30, -2**30, 2**53, 2**53 + 1,
        -2**53 - 1, 2**53 + 3, 2**62 + 1, 2**63 - 1, -2**63, 2**63, 2**64 + 1,
        2**1023, 2**1024 - 2**970, 2**1024 - 2**969, 2**1024, -2**1024,
        10**400, True, False]

FLOATS = [0.0, -0.0, 1.0, -1.0, 1.5, -2.5, 7.0, 2.0**53, 2.0**53 + 2,
          -2.0**53, 2.0**63, -2.0**63, 2.0**64, 1e300, 5e-324, math.inf,
          -math.inf, math.nan, -math.nan]


class Int(int):
    def __float__(self):
        return 99.5

    def __pow__(self, other):
        return 'Int.__pow__'

    def __lt__(self, other):
        return 'Int.__lt__'


class Plain(int):
    pass


class Float(float):
    def __pow__(self, other):
        return 'Float.__pow__'


class HasFloat:
    def __float__(self):
        return 2.25


class HasIndex:
    def __index__(self):
        return 2**60 + 1


SUBS = [Int(5), Int(-2**60), Plain(3), Plain(2**53 + 1), Float(-2.0),
        Float(9.0)]


def shown(f, *args):
    try:
        r = f(*args)
    except (ArithmeticError, TypeError, ValueError) as e:
        return type(e).__name__ + ': ' + str(e)
    if isinstance(r, float):
        return (type(r).__name__, r.hex(),
                '-' if math.copysign(1.0, r) < 0 else '+')
    if isinstance(r, int) and abs(r) > 10**100:
        return (type(r).__name__, r.bit_length(), r % 1000003)
    return (type(r).__name__, repr(r))


def to_float(n, one):
    w = n * one
    return [shown(float, n), shown(lambda: n * 1.5), shown(lambda: 0.5 + n),
            shown(lambda: n - 0.25), shown(lambda: n / 3.0),
            shown(lambda: 2.0 / n if n else 0), shown(float, w),
            shown(lambda: w * 1.0), shown(lambda: 1.0 - w)]


def conversions(one):
    return [to_float(n, one) for n in INTS + SUBS]


def compares_of(x, n):
    return (x < n, x <= n, x == n, x != n, x > n, x >= n,
            n < x, n <= x, n == x, n != x, n > x, n >= x)


def compares(one):
    out = []
    for x in FLOATS + SUBS:
        for n in INTS + SUBS:
            out.append(shown(compares_of, x, n))
            w = n * one if type(n) is int else n
            out.append(shown(compares_of, x, w))
    return out


def compares_known(x):
    return (x < 0, x >= 1, x == 7, x > -7, x < 2**53 + 1, x <= -2**53 - 1,
            x == 2**63, x != 2**53 + 1, x > 10**400, x < -10**400,
            x == True, x > False)


def known(one):
    return [shown(compares_known, x) for x in FLOATS + SUBS]


def square(x):
    return x ** 2


def square_float(x):
    return x ** 2.0


def cube(x):
    return x ** 3


def inverse_cube(x):
    return x ** -3


def root(x):
    return x ** 0.5


def inverse_root3(x):
    return x ** (-1.5)


def big(x):
    return x ** 1023


def powers(one):
    bases = INTS + FLOATS + SUBS + [0.5, -0.5, 1e-200, -1e-200, 1e200,
                                    -1e200, 1.0000001, 2.0**-537]
    out = []
    for f in (square, square_float, cube, inverse_cube, root, inverse_root3,
              big):
        for x in bases:
            if f is big and type(x) is int and abs(x) > 2**64:
                continue   # a big int to the power of 1023 takes seconds
            out.append(shown(f, x))
            if type(x) is int and -2**62 < x < 2**62:
                out.append(shown(f, x * one))
    return out


def sqrts(one):
    out = []
    for x in INTS + FLOATS + SUBS + [HasFloat(), HasIndex(), 2.0, -1e-300,
                                     4.0 * one, 'x']:
        out.append(shown(math.sqrt, x))
    return out


CASES = [
    ('conversions', [(1,)], {}),
    ('compares', [(1,)], {}),
    ('known', [(1,)], {}),
    ('powers', [(1,)], {}),
    ('sqrts', [(1,)], {}),
]
