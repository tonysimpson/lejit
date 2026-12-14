# One-character strings read from a str (s[i], a for loop over it, chr(n))
# are code points until something needs the object (punicodeobject.c
# "characters"): ord, ==, != and the orderings against characters and
# constants, 'in' a constant str or frozenset. The objects they become:
# CPython's cached string below 256, a new one from 256 up, one per
# character however often it is made real. Every kind of string, errors
# (index, ord, chr), frozensets rebound, subclasses. Then == and the
# orderings of exact str inline (short constants word by word, two
# run-time strings by length then the characters), and the same for
# bytes: items, iteration, compares and 'in'.
import sys


class S(str):
    pass


class B(bytes):
    pass


TEXTS = ['', 'a', 'hello world', 'abc\x00def', '\x7f\x80\xff', 'café crème',
         'Ωμέγα λ', '日本語テキスト', 'emoji 😀 and 😀', 'mixed é€😀 x',
         'x' * 40]

VOWELS = frozenset('aeiou')
DIGITS = frozenset('0123456789')
MIXED = frozenset(['a', 'é', '€', '😀', 'long', 'zz'])


def ident(x):
    return x


def keep(lst, x):
    lst.append(x)


def items(texts):
    out = []
    for s in texts:
        row = []
        for i in range(len(s)):
            c = s[i]
            row.append((c, ord(c), s[-1 - i], len(c)))
        out.append(row)
    return out


def iterated(texts):
    out = []
    for s in texts:
        out.append([(ch, ord(ch)) for ch in s])
        n = 0
        for ch in s:
            n += ord(ch)
        out.append(n)
    return out


def identities(texts):
    # below 256 the cached object, from 256 up a new one each read
    out = []
    for s in texts:
        for i in range(len(s)):
            c = s[i]
            d = s[i]
            out.append((c is d, c is c, ident(c) is c, c is chr(ord(c))))
    return out


def made_once(s):
    # a character made real in a callee and in the caller is one object
    out = []
    for i in range(len(s)):
        c = s[i]
        lst = []
        keep(lst, c)
        lst.append(c)
        keep(lst, c)
        out.append((lst[0] is lst[1], lst[1] is lst[2], lst[0] is c))
    return out


def joined(s, flag):
    out = []
    for ch in s:
        if flag:
            x = ch
        else:
            x = ch
            flag = not flag
        out.append((x is ch, x == ch))
    return out


def index_errors(s, i):
    try:
        return s[i]
    except IndexError as e:
        return 'IndexError', str(e)


def ords(values):
    out = []
    for v in values:
        try:
            out.append(ord(v))
        except Exception as e:
            out.append((type(e).__name__, str(e)))
    return out


def chrs(values):
    out = []
    for v in values:
        try:
            c = chr(v)
            out.append((c, ord(c), c is chr(v)))
        except Exception as e:
            out.append((type(e).__name__, str(e)))
    return out


def chr_loop(n):
    t = 0
    s = []
    for i in range(n):
        c = chr(i * 37 % 0x10ffff)
        if c == 'a' or 'b' <= c <= 'z':
            t += 1
        s.append(c)
    return t, ''.join(s[:300])


def char_compares(texts):
    out = []
    consts = ['', 'a', 'z', 'é', '€', '😀', 'ab', 'é!', '😀😀']
    for s in texts:
        for ch in s:
            row = []
            for k in consts:
                row.append((ch == k, ch != k, ch < k, ch <= k, ch > k,
                            ch >= k, k < ch, k == ch))
            out.append(row)
    return out


def char_pairs(a, b):
    out = []
    for x in a:
        for y in b:
            out.append((x == y, x != y, x < y, x <= y, x > y, x >= y))
    return out


def char_against_strings(s, others):
    out = []
    for ch in s:
        for o in others:
            out.append((ch == o, o != ch, ch < o))
    return out


def char_in(texts):
    out = []
    for s in texts:
        row = []
        for ch in s:
            row.append((ch in 'aeiou', ch not in 'aeiou', ch in '',
                        ch in 'aé€😀', ch in ' \t\n', ch in '0123456789',
                        ch in VOWELS, ch in DIGITS, ch in MIXED,
                        ch in 'abcdefghijklmnopqrstuvwxyz!?.,;:-_'))
        out.append(row)
    return out


def rebound(s, rounds):
    global VOWELS
    out = []
    keep_v = VOWELS
    try:
        for r in range(rounds):
            n = 0
            for ch in s:
                if ch in VOWELS:
                    n += 1
            out.append(n)
            VOWELS = frozenset('xyz') if r % 2 == 0 else keep_v
    finally:
        VOWELS = keep_v
    return out


def kinds_mixed(a, b):
    # the same text, built at run time, in one kind and another
    return [(a == b, a != b, a < b, a > b, a[i] == b[i] if i < len(b) else 0)
            for i in range(len(a))]


def eq_words(texts):
    consts = ['', 'a', 'ab', 'hello', 'hellowo', 'hellowor', 'hellowor!',
              'hello world', 'hello worldwide', 'hello worldwides',
              'hello worldwidest', 'é', 'café', 'café crè', '€x', 'Ωμέγα λ',
              '😀', '😀😀😀😀', 'abc\x00def', 'abc\x00deg']
    out = []
    for s in texts:
        for i in range(len(s) + 1):
            t = s[:i] + ''
            t = ''.join([t, ''])
            out.append([(t == 'a', t == 'hello', t == 'hellowor',
                         t == 'hello world', t == 'hello worldwide',
                         t == 'hello worldwides', t != 'café',
                         t == 'café crè', t == '😀😀😀😀',
                         t == 'abc\x00def', t == '')])
            out.append(sum(1 for k in consts if t == k))
    return out


def eq_runtime(texts):
    out = []
    built = [''.join([s, '']) for s in texts] + [''.join(['hell', 'o'])]
    for a in built:
        for b in built:
            out.append((a == b, a != b, a < b, a <= b, a > b, a >= b))
        out.append(a == ''.join([a[:1], a[1:]]))
    return out


def orderings(texts):
    built = sorted(''.join([s, 'x']) for s in texts)
    return [(a < 'hello', 'm' > a, a >= 'café', a <= 'z' * 20)
            for a in built]


def subclasses(texts):
    out = []
    for s in texts:
        t = S(s)
        row = []
        for i in range(len(t)):
            c = t[i]
            row.append((type(c).__name__, c == 'a', c, t == s, t < 'm'))
        for ch in t:
            row.append((type(ch).__name__, ch in 'aeiou'))
        out.append((row, t == S(s), s == t, t != 'hello'))
    return out


class EqStr(str):
    def __eq__(self, other):
        return True

    __hash__ = str.__hash__


def overridden(s):
    out = []
    for ch in s:
        out.append((EqStr('q') == ch, ch == EqStr('q'), ch in [EqStr('z')]))
    return out


def escapes(s):
    # characters that escape: kept in a list, a dict, a tuple, joined,
    # hashed, formatted
    lst, d = [], {}
    for i, ch in enumerate(s):
        lst.append(ch)
        d[ch] = i
        lst.append((ch, s[i]))
    return lst, d, '-'.join(lst[::2]), [hash(c) == hash(c + '') for c in s]


def iterator_escapes(s):
    it = iter(s)
    first = next(it, None)
    t = type(it).__name__
    rest = list(it)
    after = list(it)
    it2 = iter(s)
    for ch in it2:
        if ch == ' ':
            break
    return first, t, rest, after, type(it2).__name__, it2.__reduce__()[2], \
        list(it2)


def exhausted(s):
    it = iter(s)
    for ch in it:
        pass
    return type(it).__name__, it.__reduce__(), list(it)


def char_scan(text, n):
    t = 0
    for _ in range(n):
        for ch in text:
            if ch == 'a' or ch == 'e' or '0' <= ch <= '9':
                t += 1
    return t


def str_frame_read(s):
    out = []
    for ch in s:
        f = sys._getframe()
        out.append(f.f_locals['ch'] == ch)
    return out


def bytes_items(values):
    out = []
    for b in values:
        row = [b[i] for i in range(len(b))]
        row.append([x for x in b])
        row.append(sum(x for x in b))
        out.append(row)
    return out


def bytes_errors(b, i):
    try:
        return b[i]
    except IndexError as e:
        return 'IndexError', str(e)


def bytes_compares(values):
    consts = [b'', b'a', b'hello', b'hellowor', b'hello world',
              b'hello worldwides', b'hello worldwidest', b'\x00\xff']
    built = [b''.join([v, b'']) for v in values]
    out = []
    for a in built:
        out.append([(a == k, a != k, a < k, a >= k) for k in consts])
        out.append([(a == b, a != b, a < b, a > b) for b in built])
    return out


def bytes_contains(values):
    out = []
    for b in values:
        row = []
        for x in (0, 97, 101, 255):
            row.append((x in b, x in b'aeiou', x not in b'\x00\xff'))
        for x in b:
            row.append((x in b'aeiou', x in b'0123456789'))
        out.append(row)
    for bad in (256, -1, 2 ** 70):
        try:
            out.append(bad in b'abc')
        except ValueError as e:
            out.append(str(e))
    out.append(b'bc' in b'abc')
    return out


def bytes_subclass(values):
    out = []
    for b in values:
        t = B(b)
        out.append(([x for x in t], t == b, t < b'm', b'a'[0] in t))
    return out


def bytes_iterator_escapes(b):
    it = iter(b)
    first = next(it, None)
    rest = list(it)
    return first, type(it).__name__, rest, list(it), it.__reduce__()


def bytes_mixed(b, s):
    out = []
    for x in (b, s, 1):
        out.append((b == x, b != x))
    try:
        out.append(b < s)
    except TypeError as e:
        out.append(str(e))
    return out


BYTES = [b'', b'a', b'hello', b'hellowor', b'hello world',
         b'hello worldwides', b'\x00\xff\x80', bytes(range(256))]

CASES = [
    ('items', [(TEXTS,)], {}),
    ('iterated', [(TEXTS,)], {}),
    ('identities', [(TEXTS,)], {}),
    ('made_once', [('aé€😀',), ('Ā ',)], {}),
    ('joined', [('ab€😀', True), ('x', False)], {}),
    ('index_errors', [('abc', 3), ('abc', -4), ('é€', 5), ('😀', -2),
                      ('', 0), ('abc', -1), ('é€😀', 2)], {}),
    ('ords', [(['a', '\xff', '€', '😀', '', 'ab', b'a', 1, S('x'),
                'abc'[1:2], 'é€'[1:], '😀😀'],)], {}),
    ('chrs', [([0, 97, 127, 128, 255, 256, 0x20ac, 0xffff, 0x10000, 0x10ffff,
                -1, 0x110000, 2 ** 31, 2 ** 70, True, 3.0, '1'],)], {}),
    ('chr_loop', [(500,)], {}),
    ('char_compares', [(TEXTS,)], {}),
    ('char_pairs', [('aé€😀', 'a€😀z'), ('', 'x')], {}),
    ('char_against_strings', [('aé€😀', ['a', 'ab', '', 'é', S('a'),
                                         ''.join(['€', '']), 'é€'[1:],
                                         ''.join(['a', 'b'])])], {}),
    ('char_in', [(TEXTS,)], {}),
    ('rebound', [('the quick brown fox jumps', 6)], {}),
    ('kinds_mixed', [('abc', 'abc'), ('é' + 'x', 'éx'), ('a€', 'a😀')], {}),
    ('eq_words', [(['hello world', 'hello worldwides!', 'café crème',
                    '😀😀😀😀😀', 'abc\x00def', 'Ωμέγα λ'],)], {}),
    ('eq_runtime', [(TEXTS,)], {}),
    ('orderings', [(TEXTS,)], {}),
    ('subclasses', [(['abc', 'é€😀', ''],)], {}),
    ('overridden', [('aq',)], {}),
    ('escapes', [('aé€😀a',), ('',)], {}),
    ('iterator_escapes', [('hello world',), ('café crème',), ('😀 x',),
                          ('',)], {}),
    ('exhausted', [('ab',), ('é€',), ('',)], {}),
    ('char_scan', [('the year 1984 began early', 20), ('é€😀 a 1', 5)], {}),
    ('str_frame_read', [('ab€😀',)], {}),
    ('bytes_items', [(BYTES,)], {}),
    ('bytes_errors', [(b'abc', 3), (b'abc', -4), (b'', 0), (b'abc', -1)],
     {}),
    ('bytes_compares', [(BYTES,)], {}),
    ('bytes_contains', [(BYTES,)], {}),
    ('bytes_subclass', [([b'', b'abc', b'\xff'],)], {}),
    ('bytes_iterator_escapes', [(b'hello',), (b'',)], {}),
    ('bytes_mixed', [(b'abc', 'abc')], {}),
]
