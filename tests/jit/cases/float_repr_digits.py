# repr, str, format and f-strings of floats, whose digits compiled code
# writes itself (Objects/pfloatdigits.c): boxed floats, floats computed in
# registers, nan, inf, -0.0, subnormals, the switch to the exponent form at
# 1e16 and 1e-4, big and small exponents, random bit patterns, and float
# subclasses (CPython's own). Under LeJIT a checked build's test hook also
# compares the digits with CPython's over random and edge bit patterns.
import random, struct, sys

EDGES = [
    0.0, -0.0, float('inf'), float('-inf'), float('nan'), -float('nan'),
    1.0, -1.0, 0.1, 0.5, 1 / 3, 2 / 3, 123.456, 100.0, 1e15, 1e16, 1e17,
    9999999999999998.0, 9999999999999999.0, 1e16 - 2, 1e16 + 2,
    2.0 ** 53, 2.0 ** 53 + 2, 2.0 ** 63, 2.0 ** 64, 1e22, 1e23, 1e100,
    0.001, 0.0001, 0.00011, 0.00001, 0.000099999, 9.999999999999999e-05,
    1e-07, 1.5e-07, 5e-324, 1e-323, 1.5e-323, 2.2250738585072014e-308,
    2.225073858507201e-308, 1.7976931348623157e+308, 1e308, 1e-308,
    4.35, 9.995, 0.3, 0.30000000000000004, 1234567890123456.7,
    123456789012345678.0, 6.3539684088888064e+16, 2.0 ** -1022,
    2.0 ** -1074 * 3, 2.0 ** 1023, 1.5 * 2.0 ** 1023, 3.0e-310, 123e-310,
]


def floats_of(seed, n):
    r = random.Random(seed)
    out = []
    while len(out) < n:
        x = struct.unpack('<d', struct.pack('<Q', r.getrandbits(64)))[0]
        out.append(x)
        # a whole number, a short decimal and a power of 2 or 10 near it
        out.append(float(r.getrandbits(53)))
        out.append(round(r.random() * 10 ** r.randrange(-6, 20), 3))
        out.append(2.0 ** r.randrange(-1074, 1024))
        out.append(float('1e%d' % r.randrange(-323, 309)))
    return out[:n]


class F(float):
    pass


class R(float):
    def __repr__(self):
        return 'R(%s)' % float.__repr__(self)


def forms(x):
    return (repr(x), str(x), f'{x}', f'{x!r}', f'{x!s}', f'<{x}|{x!r}>',
            format(x), format(x, ''), '%s' % x, '%r' % x, '{}'.format(x),
            '{!r}'.format(x))


def edges(n):
    out = []
    for i in range(n):
        for x in EDGES:
            out.append(forms(x))
            # computed in a register, never boxed
            y = x * 1.0
            out.append((repr(y), str(y), f'{y}', f'{-y}', f'{y * 2.0}'))
    return out


def randoms(seed, n):
    out = []
    for x in floats_of(seed, n):
        y = x * 1.0
        out.append(repr(x) + ' ' + str(y) + f' {y} {x!r}')
    return out


def subclasses(n):
    out = []
    for i in range(n):
        for x in (F(1.5), F(-0.0), F(1e16), R(2.5), R(float('nan'))):
            out.append(forms(x))
    return out


def check(n):
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return n
    # small, as the leak check calls it 100 times more: the long check is
    # tools/float_digits/check.py
    for kind, start, count in [(1, n, 3000), (4, n, 1000), (2, 0, 1000),
                               (3, n, 1000),
                               (0, 0x4340000000000000 - 250, 500),
                               (0, 0x3f1a36e2eb1c432d - 250, 500),
                               (0, 0x0010000000000000 - 250, 500),
                               (0, 1, 500)]:
        lejit._core._float_repr_check(kind, start, count)
    return n


CASES = [
    ('edges', [(1,), (2,)], {}),
    ('randoms', [(1, 200), (2, 2000)], {}),
    ('subclasses', [(1,), (2,)], {}),
    ('check', [(1,), (2,)], {'checked': 'the digit check is a checked build hook'}),
]
