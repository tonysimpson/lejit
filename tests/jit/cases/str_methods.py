# isascii, isdigit, isalpha, isspace and isprintable on characters (a
# table below 256, CPython's tests above), on exact strings and views (one
# helper call each) and on subclasses (the method), for strings of every
# kind and empty ones; isascii on an exact str from its state. Then 'c in
# s', s.find(c) and s.index(c) for one character c, constant or read from
# a string, by memchr or its like on the characters, and startswith and
# endswith with a short constant compared a word at a time.


class S(str):
    pass


class T(str):
    def isdigit(self):
        return 'own'


TEXTS = ['', 'a', '7', ' ', 'abc', '0123456789', '12a', 'Hello World',
         ' \t\n\r\x0b\x0c\x1c\x1d\x1e\x1f\x85\xa0', '\x00\x7f\x80\x9f',
         'café', 'éèàçÿ', '²³¹', '\xad\xa0', 'Ωμέγα', '٠١٢٣', '日本語',
         ' 　', '😀', '𝟘𝟙', 'mixed é€😀 x', 'x' * 40, '1' * 33,
         '\ud800']
METHODS = ('isascii', 'isdigit', 'isalpha', 'isspace', 'isprintable')


def whole(texts):
    out = []
    for s in texts:
        out.append((s.isascii(), s.isdigit(), s.isalpha(), s.isspace(),
                    s.isprintable()))
    return out


def chars(texts):
    out = []
    for s in texts:
        for i in range(len(s)):
            c = s[i]
            out.append((c.isascii(), c.isdigit(), c.isalpha(), c.isspace(),
                        c.isprintable()))
        for c in s:
            out.append(c.isdigit() or c.isspace())
    return out


def every_code_point(lo, hi):
    # the table and CPython's tests on every code point in range
    out = []
    s = ''.join(chr(i) for i in range(lo, hi) if not 0xd800 <= i < 0xe000)
    for c in s:
        out.append((c.isascii(), c.isdigit(), c.isalpha(), c.isspace(),
                    c.isprintable()))
    return sum(1 << (i % 60) for i, x in enumerate(out) if x[1] or x[2]), \
        out.count((True, False, False, False, True)), len(out)


def chr_made(n):
    out = []
    for i in range(n):
        c = chr(i * 37 % 0x3000)
        out.append((c.isdigit(), c.isalpha(), c.isspace(), c.isprintable(),
                    c.isascii()))
    return out


def views(texts):
    out = []
    for s in texts:
        v = s[1:-1]
        w = s.strip()
        out.append((v.isascii(), v.isdigit(), v.isalpha(), v.isspace(),
                    v.isprintable(), w.isdigit(), w.isalpha(), w.isascii()))
    return out


def constants():
    return ('abc'.isalpha(), '123'.isdigit(), ''.isprintable(),
            ''.isascii(), ''.isdigit(), 'é'.isascii(), ' \t'.isspace(),
            '\x00'.isprintable(), 'ab'.upper().isalpha())


def subclasses(texts):
    out = []
    for s in texts:
        t = S(s)
        u = T(s)
        out.append((t.isascii(), t.isdigit(), t.isalpha(), t.isspace(),
                    t.isprintable(), u.isdigit(), u.isalpha(),
                    str.isdigit(u), str.isascii(t)))
    return out


def unbound(texts):
    out = []
    for s in texts:
        out.append([getattr(str, m)(s) for m in METHODS])
        out.append((str.isdigit(s), str.isascii(s)))
    return out


def built(a, b):
    # strings built from parts, and case maps
    x = a + b
    return (x.isascii(), x.isalpha(), (a * 2).isdigit(), a.lower().isalpha(),
            f'{a}{b}'.isprintable())


def errors():
    out = []
    for f in (lambda: 'a'.isdigit(1), lambda: str.isalpha(1),
              lambda: str.isascii(), lambda: 'a'.isspace(x=1)):
        try:
            out.append(f())
        except TypeError as e:
            out.append(str(e))
    return out


def in_loop(s, n):
    # results as words, no bool objects
    t = 0
    for i in range(n):
        for c in s:
            if c.isdigit():
                t += 1
            elif c.isspace():
                t += 2
            elif c.isalpha():
                t += 3
        if s.isascii():
            t += 5
        if s.isprintable():
            t += 7
    return t


# ---- one character in a string ----

NEEDLES = ['a', 'o', ' ', '"', '\\', '\x00', 'é', 'ÿ', 'Ā', 'ω', '日',
           '￿', '😀', '\U0010ffff', 'x']


def find_char(texts, needles):
    out = []
    for s in texts:
        for c in needles:
            out.append((c in s, c not in s, s.find(c)))
            try:
                out.append(s.index(c))
            except ValueError as e:
                out.append(str(e))
    return out


def find_const(s):
    out = [('"' in s, '\\' in s, 'a' in s, 'é' in s, 'ω' in s, '😀' in s,
            '\x00' in s, 'Ā' in s, '\U0010ffff' in s, 'ÿ' not in s),
           (s.find('o'), s.find('é'), s.find('😀'), s.find('ω'),
            s.find('Ā'), s.find('\x00'), s.find('ÿ'))]
    for f in (lambda: s.index('o'), lambda: s.index('😀'),
              lambda: s.index('Ā'), lambda: s.index('ÿ')):
        try:
            out.append(f())
        except ValueError as e:
            out.append(str(e))
    return out


def find_read(s, t):
    # a character read from another string as the needle
    out = []
    for c in t:
        out.append((c in s, s.find(c), s.count(c), s.rfind(c)))
        try:
            out.append(s.index(c))
        except ValueError as e:
            out.append(str(e))
    for i in range(len(t)):
        out.append(t[i] in s)
    return out


def find_subclass(s):
    t = S(s)
    return ('a' in t, t.find('a'), 'é' in t, t.find('😀'), S('a') in s,
            s.find(S('a')), t.find('a', 1))


def find_view(s):
    v = s[1:]
    out = []
    for c in 'aé😀ω':
        out.append((c in v, v.find(c)))
    for c in s:
        out.append((c in v, v.find(c)))
    return out


def find_loop(s, n):
    t = 0
    for i in range(n):
        if '"' in s:
            t += 1
        t += s.find('o')
        for c in s:
            if c in s:
                t += 2
    return t


# ---- startswith and endswith with a constant ----

def tails(s):
    return ((s.startswith('a'), s.startswith('ab'), s.startswith('hello'),
             s.startswith('hello wo'), s.startswith('hello wor'),
             s.startswith('é'), s.startswith('ca'), s.startswith('日本'),
             s.startswith('😀'), s.startswith('Ω'), s.startswith('\x00')),
            (s.endswith('d'), s.endswith('ld'), s.endswith('world'),
             s.endswith('lo world'), s.endswith('llo world'),
             s.endswith('è'), s.endswith('me'), s.endswith('本'),
             s.endswith('😀'), s.endswith('λ'), s.endswith('\x00')),
            (s.startswith(''), s.endswith(''), s.startswith('a', 1),
             s.endswith('d', 0, -1)))


def tails_loop(s, n):
    t = 0
    for i in range(n):
        if s.startswith('he'):
            t += 1
        if s.endswith('ld'):
            t += 2
        if s[1:].startswith('el'):
            t += 4
    return t


def tails_subclass(s):
    t = S(s)
    return (t.startswith('he'), t.endswith('ld'), t.startswith('é'),
            t.endswith('😀'))


TAIL_TEXTS = ['', 'a', 'ab', 'hello world', 'hello wo', 'hello', 'he',
              'café crème', 'é', 'è', 'cè', '日本語の日本', '本',
              '😀a😀', '😀', 'Ωμέγα λ', 'λ', '\x00', 'a\x00',
              'abcdefghijklmnopqrstuvwxyz world']

CASES = [
    ('whole', [(TEXTS,)], {}),
    ('chars', [(TEXTS,)], {}),
    ('every_code_point', [(0, 600), (0x2000, 0x2100), (0x1d7c0, 0x1d800),
                          (0xff00, 0x10000)], {}),
    ('chr_made', [(300,)], {}),
    ('views', [(TEXTS,)], {}),
    ('constants', [()], {}),
    ('subclasses', [(TEXTS,)], {}),
    ('unbound', [(TEXTS,)], {}),
    ('built', [('ab', 'cd'), ('1', '2'), ('é', 'x'), ('', '')], {}),
    ('errors', [()], {}),
    ('in_loop', [('ab 12 cd', 20), ('é 1 ω 日 😀', 20), ('', 3)], {}),
    ('find_char', [(TEXTS + ['"quoted" and \\', 'aÿÿĀ'], NEEDLES)], {}),
    ('find_const', [(t,) for t in TEXTS + ['say "hi"\\', 'aÿÿĀ']], {}),
    ('find_read', [('hello wörld', 'oxé"'), ('Ωμέγα 😀', 'αω😀a'),
                   ('abc', 'Āÿ😀c'), ('', 'a')], {}),
    ('find_subclass', [('abcé😀',), ('',), ('xa',)], {}),
    ('find_view', [('abcé😀',), ('',), ('xaω',), ('aa',)], {}),
    ('find_loop', [('say "hello"', 20), ('Ωμέγα "o"', 20), ('', 3)], {}),
    ('tails', [(t,) for t in TAIL_TEXTS], {}),
    ('tails_loop', [('hello world', 20), ('héllo world', 20), ('h', 5),
                    ('', 5)], {}),
    ('tails_subclass', [('hello world',), ('é😀',), ('',)], {}),
]
