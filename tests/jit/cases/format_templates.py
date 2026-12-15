# % formats (str and bytes, with flags, widths, precisions, '*' and
# mapping keys) and str.format templates (numbering, attributes, indexes,
# keys, conversions, nested specs), constant and promoted from run-time
# formats, past the promotion limit. Python __format__, __str__ and
# __repr__ are called as CPython calls them, in order, with CPython's
# checks and errors.


class Fmt:
    def __init__(self, log, name):
        self.log, self.name = log, name

    def __format__(self, spec):
        self.log.append(('format', self.name, spec))
        return '<%s:%s>' % (self.name, spec)

    def __str__(self):
        self.log.append(('str', self.name))
        return 'S' + self.name

    def __repr__(self):
        self.log.append(('repr', self.name))
        return 'R' + self.name


class Raises:
    def __format__(self, spec):
        raise ValueError('bad format %r' % spec)

    def __str__(self):
        raise KeyError('bad str')

    def __repr__(self):
        raise IndexError('bad repr')


class NotStr:
    def __format__(self, spec):
        return 42

    def __str__(self):
        return 43

    def __repr__(self):
        return b'x'


class Other:
    def __format__(self, spec):
        return 'other'

    def __str__(self):
        return 'other-str'


class Point:
    def __init__(self, x, y):
        self.x, self.y = x, y


class IntSub(int):
    def __str__(self):
        return 'intsub'


def attempt(f, *a):
    try:
        return f(*a)
    except Exception as e:
        return type(e).__name__, str(e)


def percents(n):
    out = []
    for i in range(n):
        x, f, s = i * 41 - 300, i / 3 - 2, 'w' * (i % 5)
        out.append('%5d|%-6d|%+d|% d|%05d|%x|%#X|%#o|%c|%%|%r' %
                   (x, x, x, x, x, abs(x), abs(x), abs(x), 65 + i % 26, s))
        out.append('%.2f|%10.3e|%-+8.1f|%g|%G|%#.0f|%08.2f|%s|%r|%a' %
                   (f, f, f, f, f * 1e20, f, f, f, f, s + '\xe9'))
        out.append('%5s|%-5s|%.2s|%7.3s|%s|%d' % (s, s, s, s, i, True))
        out.append('%*d|%-*.*f|%.*s' % (i % 7, x, i % 9, i % 4, f, i % 3, s))
        out.append('%(a)s-%(b)05d-%(a)r-%(c).1f' %
                   {'a': s, 'b': x, 'c': f})
        out.append('%i %u %s' % (IntSub(i), IntSub(-i), IntSub(i)))
        out.append(b'%s|%5b|%-4d|%x|%c|%r|%5.1f' %
                   (b'ab', b'c', x, abs(x), 65 + i % 20, b'q', f))
        out.append(b'%(k)s=%(v)d' % {b'k': b'key', b'v': i})
    return out


def percent_errors(n):
    out = []
    for i in range(n):
        for fmt, args in (('%d', ('x',)), ('%c', (0x110000 + i,)),
                          ('%c', ('ab',)), ('%s %s', (1,)), ('%s', (1, 2)),
                          ('%(a)s', ({},)), ('%x', (1.5,)), ('%*d', ('a', 1)),
                          ('%y', (1,)), ('%(a', ({},)), ('%s', (Raises(),)),
                          ('%r', (Raises(),)), ('%s', (NotStr(),)),
                          ('%5r', (NotStr(),)), ('%d', (2 ** 100 + i,)),
                          ('%.3d', (-i,)), ('%c', (-1,)), ('%#5.3x', (i,))):
            out.append(attempt(lambda: fmt % args))
        out.append(attempt(lambda: '%d' % 'x'))
        out.append(attempt(lambda: '%s %5d %x' % ('a', i, 'x')))
        out.append(attempt(lambda: '%(a)d' % {'a': 'x'}))
        out.append(attempt(lambda: b'%(k)d' % {b'k': b'x'}))
        out.append(attempt(lambda: '%s %*d' % ('a', 'w', 1)))
        out.append(attempt(lambda: '%-*.*f' % (3, 'p', 1.0)))
        out.append(attempt(lambda: b'%s' % ('str',)))
        out.append(attempt(lambda: b'%c' % (256,)))
    return out


def braces(n):
    out = []
    p = Point(3, 'y')
    seq, d = [10, 20, 30], {'k': 'v', 'n': 7}
    for i in range(n):
        x, f, s = i - 20, i * 0.25, 'z' * (i % 3)
        out.append('{}|{:>5}|{!r}|{!s:^7}|{!a}|{:,.1f}|{:x}'.format(
            x, s, s, x, s + '\xff', f * 1000, abs(x)))
        out.append('{0}{1}{0}|{1:>{0}}|{2:{3}.{4}f}'.format(
            i % 6, s, f, 9, i % 4))
        out.append('{0.x}|{0.y!r}|{1[2]}|{2[k]}|{2[n]:03}'.format(p, seq, d))
        out.append('{:{}}|{:{}{}}'.format(x, i % 5, s, '>', i % 4))
        out.append('{{}}{}{{{}}}'.format(x, s))
        out.append('{} {}'.format(IntSub(i), 1.0 * i))
    return out


def brace_errors(n):
    out = []
    for i in range(n):
        for fmt, args in (('{} {}', (1,)), ('{0} {}', (1, 2)),
                          ('{:d}', ('x',)), ('{!x}', (1,)), ('{', ()),
                          ('}', ()), ('{0.nope}', (1,)), ('{0[5]}', ([],)),
                          ('{:{}}', (1, 'q')), ('{}', (Raises(),)),
                          ('{!s}', (Raises(),)), ('{!r}', (Raises(),)),
                          ('{}', (NotStr(),)), ('{!s}', (NotStr(),)),
                          ('{:>3}', (NotStr(),)), ('{:{}}', (1, 2)),
                          ('{a}', (1,)), ('{:,c}', (65 + i,))):
            out.append(attempt(lambda: fmt.format(*args)))
    return out


def python_methods(n):
    log = []
    out = []
    for i in range(n):
        a, b = Fmt(log, 'a%d' % (i % 3)), Fmt(log, 'b')
        out.append(f'{a}|{b:>{i % 4}}|{a!s}|{b!r}|{a:spec}')
        out.append('{}|{:x}|{!s}|{!r}'.format(a, b, a, b))
        out.append('%s|%r|%5s|%-6r' % (a, b, a, b))
        out.append(format(a, 'q') + str(b) + repr(a))
    return out, log


def class_changes(n):
    out = []
    o = Fmt([], 'c')
    for i in range(n):
        if i == n // 2:
            o.__class__ = Other
        out.append(attempt(lambda: f'{o}|{o:>3}|{o!s}'))
        out.append(attempt(lambda: '%s' % (o,)))
        out.append(attempt(lambda: '{}'.format(o)))
    return out


def method_changes(n):
    out = []
    for i in range(n):
        if i == n // 2:
            Fmt.__format__ = lambda self, spec: 'patched ' + spec
        out.append(f'{Fmt([], "m"):abc}')
    del Fmt.__format__
    return out


def instance_attr(n):
    out = []
    o = Fmt([], 'i')
    o.__format__ = lambda spec: 'instance'
    o.__str__ = lambda: 'instance'
    for i in range(n):
        out.append(f'{o:x}|{o!s}|{o}')
    return out


def raising(n):
    out = []
    for i in range(n):
        out.append(attempt(lambda: f'{Raises()}'))
        out.append(attempt(lambda: f'{Raises()!s}'))
        out.append(attempt(lambda: f'{Raises()!r:>4}'))
        out.append(attempt(lambda: f'{NotStr()}'))
        out.append(attempt(lambda: f'{NotStr()!s}'))
        out.append(attempt(lambda: f'{NotStr()!r}'))
    return out


def promoted(n):
    # each format is a run-time str: promoted at its site, up to the
    # limit, then CPython's call
    fmts = ['%s=%d', '<%5s>', '%(message)s', '[%-4d]', '%x', '%.2f%%',
            '%s %s %s', '%r']
    braces = ['{}={}', '{:>6}', '{0}{0}', '{!r}', '{:.1f}', '{:^5}']
    out = []
    for i in range(n):
        fmt = fmts[i % len(fmts)]
        if fmt == '%(message)s':
            out.append(fmt % {'message': 'm%d' % i})
        elif fmt.count('%') == 3 and '%%' not in fmt:
            out.append(fmt % (i, i, i))
        elif fmt.count('%') == 2 and '%%' not in fmt:
            out.append(fmt % ('k', i))
        elif fmt == '%.2f%%':
            out.append(fmt % (i / 7,))
        else:
            out.append(fmt % (i,))
        b = braces[i % len(braces)]
        out.append(b.format(i, i * 2) if b.count('{') == 2 and '0' not in b
                   else b.format(i * 1.5))
        out.append(b'%s:%d' % (b'b', i) if i % 2 else b'%5d' % (i,))
    return out


def one_format(n):
    out = []
    for i in range(n):
        fmt = '%s|%5d' if i < n // 2 else '%r|%-5d'
        out.append(fmt % ('a', i))
    return out


def laziness(n):
    s = ''
    parts = []
    for i in range(n):
        s += '%4d|%-6.2f|' % (i, i / 3)
        s += '{:>4}{:x}'.format(i, i)
        parts.append('%03d' % i)
        parts.append('{:<3}'.format(i))
    return s, ','.join(parts), len('%10s' % 'abc'), '%5s' % 'abc' == '  abc'


def identity(n):
    out = []
    for i in range(n):
        s = 'abc' * (i % 3)
        out.append(('%s' % s is s, '{}'.format(s) is s, f'{s}' is s,
                    format(s) is s, format(s, '') is s, f'{s:3}' is s,
                    '%s' % (s,) is s))
    return out


class StrSub(str):
    pass


def _whole(v, w):
    return ('{:{}}'.format(v, w), '{}'.format(v), '%s' % (v,), f'{v:{w}}',
            '{0:{1}}{0:.0}'.format(v, w), format(v, str(w)))


def subclass_results(n):
    # a format whose only field gives a str subclass's own instance
    out = []
    for i in range(n):
        out.append([(type(r).__name__, r) for r in _whole(StrSub('s'), i % 2)])
    return out


def bytes_returned(v):
    # a bytes format's string made as the function returns it
    return b'[%d]' % (v,), b'[%5d|%x]' % (v, v), '[%d]' % (v,)


CASES = [
    ('subclass_results', [(20,)], {}),
    ('bytes_returned', [(5,), (2 ** 40,), (2 ** 63 - 1,), (2 ** 64,), (-7,)],
     {}),
    ('percents', [(40,)], {}),
    ('percent_errors', [(10,)], {}),
    ('braces', [(40,)], {}),
    ('brace_errors', [(10,)], {}),
    ('python_methods', [(20,)], {}),
    ('class_changes', [(20,)], {'clear_type_cache': 'its class changes'}),
    ('method_changes', [(20,)], {'clear_type_cache': 'a method changes',
                                 'objects': 'the class changes'}),
    ('instance_attr', [(10,)], {}),
    ('raising', [(10,)], {}),
    ('promoted', [(60,)], {}),
    ('one_format', [(30,)], {}),
    ('laziness', [(40,)], {}),
    ('identity', [(10,)], {}),
]
