# Format specs LeJIT renders itself: ints (word and longer), bools,
# floats (raw and not), strs and their views, every spec field, in
# f-strings, format() and str.format, alone and among other parts, in +=
# and join. Each must give CPython's string, or CPython's error.
import math

SPECS = ['', '5', '<5', '>5', '^7', '*^9', '=+8', '+', ' ', '-', '#x',
         '#o', '#b', 'X', '08', '0=+10', ',', '_', ',d', '_x', '_b',
         '.3', '.0f', '.2f', '10.3e', 'E', 'g', '.1g', '#g', '.3%', '%',
         'n', 'c', '>3c', '.12', ',.2f', '_.3f', 's', '.2s', '>6.2s',
         '€^11', 'z.1f', '.,f', '.3_f', '015,.2f', '=10', '#.0f', 'F']

VALUES = [0, 1, -1, 7, 255, -255, 1234567, -987654321, 2 ** 63 - 1,
          -2 ** 63, 2 ** 64 + 1, -10 ** 40, 10 ** 300, True, False,
          0.0, -0.0, 1.5, -2.25, 1e16, 1e-7, 3.141592653589793, 1e300,
          float('inf'), float('-inf'), float('nan'),
          '', 'a', 'abc', 'h\xe9llo', '€ uro', '\U0001f600!', None]


def one(v, spec):
    try:
        return format(v, spec)
    except Exception as e:
        return type(e).__name__, str(e)


def fs(v, spec):
    try:
        return f'[{v:{spec}}]'
    except Exception as e:
        return type(e).__name__, str(e)


def walk(rounds):
    out = []
    for _ in range(rounds):
        for v in VALUES:
            for s in SPECS:
                out.append((one(v, s), fs(v, s)))
    return out


def constant_specs(n):
    out = []
    for i in range(n):
        x, f, s = i * 37 - 50, i / 7 - 1, 'ab' * (i % 4)
        b = i % 2 == 0
        out.append(f'{x:5}|{x:<6}|{x:^+8}|{x:08,}|{x:#x}|{x:_b}|{x:c}|'
                   f'{f:.3f}|{f:10.2e}|{f:g}|{f:%}|{f:z.1f}|{f}|{f!r:>12}|'
                   f'{s:>5}|{s:.1}|{s:*^7}|{s!r:>9}|{b:d}|{b:>3}|{b}')
        out.append('{:>4}-{:,.2f}-{!r:<5}'.format(x, f, s))
        out.append(format(f, '.4g') + format(x, '+'))
    return out


def big_ints(n):
    out = []
    x = 10 ** 18
    for i in range(n):
        x = x * 7 + i
        out.append(f'{x:,}|{x:x}|{-x:>60}|{x:.3e}')
    return out


def chars(n):
    out = []
    for i in range(n):
        for c in (65, 0x20ac, 0x10ffff, 0x110000, -1, 2 ** 70):
            try:
                out.append(f'{c + i % 2:c}')
            except Exception as e:
                out.append((type(e).__name__, str(e)))
    return out


def lazy(n):
    s = ''
    parts = []
    for i in range(n):
        s += f'{i:>4}{i / 3:.2f}'
        parts.append(f'{i:04x}')
    return s, '-'.join(parts), len(f'{n:>10}')


def views(n):
    t = 'abcdefghij' * 3
    out = []
    for i in range(n):
        u = t[i % 7:i % 7 + 5]
        out.append(f'{u:>8}|{u:.2}|{u}|{u:^5}')
    return out


def run_time_specs(n):
    out = []
    for i in range(n):
        w = i % 9
        for spec in (f'>{w}', f'.{w}f', f'^{w}', ',', 'x', 'q', '{', '>'):
            for v in (i, i * 1.5, 'ab' * w, 10 ** 30 + i):
                try:
                    out.append(f'{v:{spec}}')
                except Exception as e:
                    out.append((type(e).__name__, str(e)))
    return out


def errors(n):
    out = []
    for i in range(n):
        for v, spec in ((i, 's'), (i * 0.5, 'd'), ('x', 'd'), (i, '.2d'),
                        ('x', '='), (i, ',c'), (i, '+c'), (1.0, '#,x'),
                        ('ab', '+'), ('ab', ',')):
            try:
                out.append(f'{v:{spec}}')
            except Exception as e:
                out.append((type(e).__name__, str(e)))
    return out


def _pow(a, b):
    return a ** b


def _shown(f, a, b):
    try:
        r = f(a, b)
    except ArithmeticError as e:
        return type(e).__name__
    if isinstance(r, float):
        # the field outlives what the call after it knows of r's type
        return repr(r) + ('-' if math.copysign(1.0, r) < 0 else '+')
    return repr(r)


def type_forgotten(n):
    vals = [0.0, -0.0, 1.0, 3, 2 ** 60, float('nan'), -0.5]
    return [_shown(_pow, a, b) for _ in range(n) for a in vals for b in vals
            if not (isinstance(a, int) and isinstance(b, int))]


CASES = [
    ('type_forgotten', [(3,)], {}),
    ('walk', [(2,)], {}),
    ('constant_specs', [(60,)], {}),
    ('big_ints', [(40,)], {}),
    ('chars', [(30,)], {}),
    ('lazy', [(50,)], {}),
    ('views', [(40,)], {}),
    ('run_time_specs', [(30,)], {}),
    ('errors', [(20,)], {}),
]
