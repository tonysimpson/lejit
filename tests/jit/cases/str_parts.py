# Strings built from parts (pstrbuild.c): a + b, f-strings, str(int),
# '%' and str.format with a constant format, join of a list or tuple, and
# s += x grown in a buffer, for str and bytes, made once when something
# needs them. Each must give what CPython gives: the string; its identity
# where CPython's builder gives an operand back ('' + s is s, a one-item
# join, '%s' % s, the shared ''); errors at the operation that raises them,
# with __str__, __format__ and __repr__ called in CPython's order; kinds
# 1, 2 and 4 mixed; str subclasses, which take CPython's own way; and a
# grown string that is aliased, escapes on each pass or widens.
import collections
import sys

WORDS = ['ab', '', 'x', 'café', 'Ωμέγα', '日本', '😀😀', 'plain words here']


class S(str):
    def __str__(self):
        return 'S:' + str.__str__(self)


class Log:
    def __init__(self, log, name):
        self.log, self.name = log, name

    def __str__(self):
        self.log.append('str ' + self.name)
        return '<' + self.name + '>'

    def __repr__(self):
        self.log.append('repr ' + self.name)
        return 'R' + self.name

    def __format__(self, spec):
        self.log.append('format ' + self.name + spec)
        return '{' + self.name + '}'


class BadStr:
    def __str__(self):
        raise KeyError('bad str')

    def __format__(self, spec):
        raise ValueError('bad format')


class MyInt(int):
    def __str__(self):
        return 'MyInt'


def concat(words):
    out = []
    for a in words:
        for b in words:
            s = a + b
            t = a + '/' + b + '.' + a
            out.append((s, t, len(s), len(t), s == a + b, t == 'ab/x.ab',
                        s is a, s is b, s != 'abx'))
    return out


def concat_identity(a, b):
    s = a + b
    t = '' + a
    u = a + ''
    v = '' + a + '' + b + ''
    return (s is a, s is b, t is a, u is a, v is a, v is b, v is s,
            ('' + '') is '', s)


def concat_held(a, b):
    # a sum held in a local and added to: made first, as CPython's object
    s = a + b
    t = s + ''
    u = '' + s
    w = s + 'z'
    return t is s, u is s, w, s


def concat_long(words):
    s = ''
    t = 'a'
    for w in words:
        t = t + w + '|' + w + '-'
    for w in words + words + words + words + words:
        s = w + s + w
    return s, t, len(s), len(t)


def concat_chain(a, b, c, d):
    return (a + b + c + d + a + b + c + d + a + b + c + d + a + b + c + d +
            a + b + c + d + a + b + c + d + a + b + c + d + a + b + c + d +
            a + b + c + d + 'end')


def concat_errors(a):
    out = []
    for b in [1, None, b'x', ['x']]:
        try:
            out.append(a + b)
        except TypeError as e:
            out.append(str(e))
    return out


def fstrings(a, n):
    out = []
    for i in range(-3, n):
        s = f'{a}-{i}'
        t = f'{i}{i}{a}{i * 1000003}'
        out.append((s, t, len(s), s == a + '-0', f'{i}', f'{-i}x'))
    return out


def fstring_big(n):
    out = []
    for k in [1, 18, 19, 20, 40, 100, 600]:
        x = n ** k
        out.append((f'<{x}>', f'{-x}', 'x' + str(x), len(f'{x}'), str(-x)))
    return out


def fstring_too_long(n):
    x = 10 ** n
    log = []
    try:
        log.append(f'a{len(log)}b{x}c')
    except ValueError as e:
        log.append(str(e)[:40])
    try:
        log.append('a' + str(x))
    except ValueError as e:
        log.append(str(e)[:40])
    return log


def str_of(i, s):
    t = str(i)
    u = str(s)
    return (t, u is s, str(True), str(MyInt(i)), 'n=' + str(i) + '.',
            str(i) == '7', len(str(i)), str(-i))


def percent(a, i):
    log = []
    x, y = Log(log, 'x'), Log(log, 'y')
    s = '%s' % a
    return ('%s=%d' % (a, i), '%r and %s' % (x, y), '%s' % (a,) is a,
            s is a, '%s%%' % a, '%i|%d|%s' % (i, -i, i), '%s%s' % (a, ''),
            ('%s%s' % (a, '')) is a, '%a' % 'é', '%s' % [a], log,
            '%d' % True, '%s' % S('q'), 'lit' % (), '%%' % (),
            ('%d' % (i % 10)) is ('%d' % (i % 10)),
            ('%d%s' % (i % 10, '')) is ('%d' % (i % 10)),
            ('%s%s' % (a, '')) is ('%s%s' % (a, '')),
            ('%s%s' % ('', a)) is a, ('%r' % (i % 10)) is '%r' % (i % 10))


def percent_errors(a):
    out = []
    log = []
    for fmt, args in [('%d', ('x',)), ('%s %s', (1,)), ('%s', (1, 2)),
                      ('%s %s', (Log(log, 'p'), BadStr())), ('%d', (1.5,)),
                      ('%(a)s', ({'a': 1},)), ('%5s', (a,)), ('%', ())]:
        try:
            out.append(fmt % args)
        except (TypeError, ValueError, KeyError) as e:
            out.append(type(e).__name__ + str(e))
    return out, log


def formats(a, i):
    log = []
    x, y = Log(log, 'x'), Log(log, 'y')
    return ('{}={}'.format(a, i), '{0}{1}{0}'.format(a, i),
            '{!r}-{!s}-{}'.format(x, y, x), '{}'.format(a) is a,
            '{}{}'.format(a, '') is a, '{{{}}}'.format(i),
            '{!a}'.format('é'), '{}'.format(S('q')), '{}'.format(1.5),
            log, '{}{}'.format('', a) is a, '{}{}'.format(a, '') is a,
            '{}'.format(i % 10) is '{}'.format(i % 10),
            '{}{}'.format(i % 10, '') is '{}'.format(i % 10),
            '{!s}{}'.format('', a) is a, '{}{}{}'.format('', a, '') is a,
            '{}{}{}'.format(a, '', a) is a, ('%s%s%s' % ('', a, '')) is a)


def format_errors(a):
    out = []
    log = []
    for fmt, args in [('{}{0}', (1, 2)), ('{1}', (1,)), ('{', ()),
                      ('}', ()), ('{} {}', (Log(log, 'p'), BadStr())),
                      ('{:>5}', (a,)), ('{a}', ())]:
        try:
            out.append(fmt.format(*args))
        except (IndexError, ValueError, KeyError) as e:
            out.append(type(e).__name__ + str(e))
    return out, log


def joins(a, b):
    one = [a]
    return ('-'.join([a, b, a]), ''.join((a, b)), ', '.join((a, b, a, b, a)),
            ''.join(one) is a, ''.join((a,)) is a, ''.join([]) is '',
            ''.join((a, '')) is a, '-'.join(()), len(','.join([a, b])),
            '/'.join((a, str(len(a)), b)))


def join_many(words):
    t = tuple(words * 6)
    return '.'.join(t), ''.join(t[:40])


def join_errors(a):
    out = []
    for x in [(a, 1), [a, None], (a, b'x')]:
        try:
            out.append(','.join(x))
        except TypeError as e:
            out.append(str(e))
    return out


def grow(words):
    s = ''
    for w in words:
        s += w
    t = ''
    for w in words:
        t = t + w + ','
    u = 'start'
    for i in range(30):
        u += str(i)
    return s, t, u, len(s), s == ''.join(words)


def grow_identity(w):
    s = ''
    for x in [w]:
        s += x
    t = w
    t += ''
    return s is w, t is w, s


def grow_alias(words):
    s = 'a'
    kept = []
    for w in words:
        t = s
        s += w
        kept.append((t, s, t is s))
    return kept


def grow_escapes(words):
    s = ''
    seen = []
    for w in words * 3:
        s += w
        seen.append(s)
        seen.append(len(s))
    return seen, s


def grow_widens(n):
    s = ''
    for i in range(n):
        s += 'a'
        s += chr(0xe9 + i % 2)
        s += 'Ω'
        s += '😀'
    return s, len(s)


def grow_subclass(n):
    s = S('x')
    t = 'y'
    for i in range(n):
        s += 'a'
        t += S('b')
    return s, type(s).__name__, t, type(t).__name__


def subclasses(a):
    sa = S(a)
    return (type(sa + 'b').__name__, type('b' + sa).__name__, 'b' + sa,
            sa + '', type(sa + '').__name__, ('' + sa) is sa,
            f'{sa}-{sa!s}', '%s' % sa, '{}'.format(sa), '-'.join([a, sa]))


def bytes_parts(a, b, i):
    s = a + b
    return (s, a + b'-' + b, b'' + a is a, a + b'' is a, s is a, s is b,
            b'-'.join([a, b, a]), b''.join((a,)) is a, b''.join([]),
            b'%s=%d' % (a, i), b'%b' % b, (b'%s' % a) is a, len(s),
            len(a + b'xy'), b''.join((a, b'')) is a, b'%d%%' % -i)


def bytes_errors(a):
    out = []
    for f in [lambda: a + 'x', lambda: b'%d' % b'x', lambda: b'%s' % 'x',
              lambda: b','.join([a, 'x']), lambda: b'%s %s' % (a,)]:
        try:
            out.append(f())
        except TypeError as e:
            out.append(str(e))
    return out


def items(a, n):
    out = []
    for i in range(n):
        s = 'ab' + str(i % 10)
        t = 'é' + a + 'Ω'
        u = a + 'x'
        out.append((s[0], s[1], s[2], s[-1], t[0], t[-1], u[0] if u else '',
                    s[0] is 'a', t[0] is 'é'))
    try:
        out.append(('ab' + str(n))[9])
    except IndexError as e:
        out.append(str(e))
    return out


Key = collections.namedtuple('Key', 'name fd')


def values_from_calls(a, n):
    # values made by a call or an attribute read only the call holds; the
    # joined items' types checked where the list is held
    out = []
    for i in range(n):
        k = Key(a, i)
        out.append('{!r} (FD {}) is {}'.format(a, k.fd, k.name))
        out.append('%s:%d' % (k.name, k.fd))
        items = [a, k.name, str(k.fd)]
        out.append('/'.join(items))
        out.append('-'.join([k.name, a]))
        out.append(''.join((a, a, k.name)) is a)
    return out


def chars(s, n):
    # characters of s (small below 256 when s is 1-byte) as parts
    out = []
    for i in range(n):
        c = s[i % len(s)]
        d = s[-1]
        e = ''
        out.append((c + d, 'x' + c + 'y', ''.join([c, d, c]), f'{c}{i}{d}',
                    (e + c) is c, (c + e) is c, ''.join([c]) is c,
                    ('' + c) is ('' + c), len(c + d + c), c + d == s[:2]))
    t = ''
    for ch in s:
        t += ch
        t += '.'
    out.append(t)
    return out


def compares(a, i):
    out = []
    for k in range(i):
        s = a + str(k)
        t = f'{a}{k}'
        out.append((s == 'ab3', s != t, t == s, len(s), s == a, 'ab3' == t,
                    s == 'ab3x', s < 'ac'))
    return out


def _peek():
    return sorted(sys._getframe(1).f_locals)


def seen_nested(n):
    # a frame read finds a built str however deep it sits in the values a
    # local holds: here its int is four levels down
    out = []
    for i in range(n):
        r = ['n' + str(i)]
        t = (r, i)
        out.append(_peek())
    out.append(t)
    return out


def char_append(s):
    # a character of a wide str grown by +=, as re's tokenizer does
    out = []
    for i in range(len(s) - 1):
        c = s[i]
        if c == '\\':
            c += s[i + 1]
        out.append(c)
    return out


class _Sub(str):
    pass


_LONG = 'not cached or interned ' * 2


class _Gives:
    def __init__(self, v):
        self.v = v

    def __str__(self):
        return self.v

    def __repr__(self):
        return self.v


# '%s' and '%r' of one value: CPython's result is the str the conversion
# gave, a subclass's included
def percent_whole(n):
    out = []
    for v in [_LONG, _Sub('sub'), '', 'x', repr(3), 5]:
        for i in range(n):
            g = _Gives(v)
            for r in ('%s' % g, '%r' % g, '%s' % (g,), '%s' % v, '%r' % v,
                      '%s' % (v,), '%r' % (i + 3), '%s' % (i + 3.5)):
                out.append((type(r).__name__, r is v, r if isinstance(r, str)
                            else None))
    return out


def percent_whole_raises():
    out = []
    for v in [5, None, b'b']:
        for f in ('%s', '%r'):
            try:
                out.append(f % _Gives(v))
            except TypeError as e:
                out.append(('TypeError', str(e)))
    return out


CASES = [
    ('percent_whole', [(3,)], {}),
    ('percent_whole_raises', [()], {}),
    ('concat', [(WORDS,)], {}),
    ('char_append', [('[\\wĨ-\uffff]',), ('a\\b\\😀\\',), ('x\\y',)], {}),
    ('concat_identity', [('ab', 'c'), ('', 'c'), ('ab', ''), ('', ''),
                         ('é', '😀')], {}),
    ('concat_held', [('ab', 'c'), ('', 'c'), ('ab', ''), ('', '')], {}),
    ('concat_long', [(WORDS,), (['x'],)], {}),
    ('concat_chain', [('a', 'é', 'Ω', '😀'), ('', '', '', '')], {}),
    ('concat_errors', [('a',)], {}),
    ('fstrings', [('ab', 5), ('é', 3), ('', 2)], {}),
    ('fstring_big', [(7,), (-3,)], {}),
    ('fstring_too_long', [(5000,), (10,)], {}),
    ('str_of', [(7, 'x'), (-123456789012345678901234567890, '')], {}),
    ('percent', [('ab', 3), ('😀', -5), ('', 0), ('x', 7), ('é', 1)], {}),
    ('percent_errors', [('a',)], {}),
    ('formats', [('ab', 3), ('Ω', 12345678901234567890123), ('x', 7)],
     {}),
    ('format_errors', [('a',)], {}),
    ('joins', [('ab', 'c'), ('', ''), ('é', '😀')], {}),
    ('join_many', [(WORDS,)], {}),
    ('join_errors', [('a',)], {}),
    ('grow', [(WORDS,), ([],), (['x'] * 100,)], {}),
    ('grow_identity', [('ab',), ('',), ('é',)], {}),
    ('grow_alias', [(WORDS,)], {}),
    ('grow_escapes', [(WORDS,)], {}),
    ('grow_widens', [(5,), (0,)], {}),
    ('grow_subclass', [(3,)], {}),
    ('subclasses', [('ab',), ('',)], {}),
    ('bytes_parts', [(b'ab', b'c', 3), (b'', b'', -1), (b'x', b'', 10)], {}),
    ('bytes_errors', [(b'a',)], {}),
    ('items', [('ab', 12), ('', 3)], {}),
    ('values_from_calls', [('ab', 3), ('', 2), ('Ω', 2)], {}),
    ('chars', [('héllo', 7), ('abc', 4), ('aΩ😀', 5), ('\xff\x00', 3)], {}),
    ('compares', [('ab', 5), ('', 3)], {}),
    ('seen_nested', [(3,)], {}),
]
