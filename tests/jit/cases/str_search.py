# startswith, endswith, find, rfind, index, count and 'in' on a str
# (punicodeobject.c "startswith, endswith, ..."): one helper call each,
# for an exact str, a subclass and a view (a slice or strip, searched
# unforced), with constant and run-time needles of every kind, one
# character or longer, empty, constant tuples for startswith and
# endswith, and start and end constant or run-time, negative, past
# either end, None and huge. Needles, bounds and tuples of other types
# call the method, so their errors are CPython's.


class S(str):
    pass


class Idx:
    def __init__(self, i):
        self.i = i

    def __index__(self):
        return self.i


class BigInt(int):
    pass


TEXTS = ['hello world', '', 'a', 'aaaa', 'abababab', 'xyz xyz xy',
         'café crème', 'ÿé\xa0ÿ', 'Ωμέγα ω ωω', '日本語の日本',
         '😀a😀😀 b😀', 'mixed é€😀 widths ab', 'a' * 40 + 'b' + 'a' * 40]
NEEDLES = ['', 'a', 'o', 'l', 'ab', 'aa', 'xyz', 'é', 'ω', 'ωω', '日本',
           '😀', '😀😀', 'é€', 'zz', 'hello world!', 'ÿ', 'b']
BOUNDS = [None, 0, 1, 2, -1, -2, -3, 5, 11, 12, 100, -100,
          2 ** 70, -2 ** 70]


def runtime_needles(texts, needles):
    out = []
    for s in texts:
        for t in needles:
            out.append((s.startswith(t), s.endswith(t), s.find(t),
                        s.rfind(t), s.count(t), t in s))
            try:
                out.append(s.index(t))
            except ValueError as e:
                out.append(str(e))
    return out


def constant_needles(s):
    return ((s.startswith('he'), s.startswith(''), s.startswith('é'),
             s.startswith('😀'), s.endswith('ld'), s.endswith('b'),
             s.endswith(''), s.endswith('日本')),
            (s.find('o'), s.find('ab'), s.find(''), s.find('é'),
             s.find('😀'), s.find('ω'), s.find('日本'), s.find('zz')),
            (s.rfind('o'), s.rfind('ab'), s.rfind(''), s.rfind('é'),
             s.rfind('😀'), s.rfind('a')),
            (s.count('a'), s.count('ab'), s.count(''), s.count('aa'),
             s.count('😀'), s.count('é'), s.count('ω')),
            ('w' in s, 'a' in s, 'é' in s, '😀' in s, 'ω' in s, '' in s,
             'ab' in s, 'ÿ' in s, '\x00' in s))


def constant_index(s):
    out = []
    for f in (lambda: s.index('o'), lambda: s.index('a'),
              lambda: s.index(''), lambda: s.index('ab'),
              lambda: s.index('😀'), lambda: s.index('zz')):
        try:
            out.append(f())
        except ValueError as e:
            out.append(('ValueError', str(e)))
    return out


def bounds(texts, bounds):
    out = []
    for s in texts:
        for i in bounds:
            for j in bounds:
                out.append((s.startswith('a', i, j), s.endswith('b', i, j),
                            s.startswith('', i, j), s.endswith('', i, j),
                            s.find('a', i, j), s.rfind('a', i, j),
                            s.find('', i, j), s.rfind('', i, j),
                            s.find('ab', i, j), s.rfind('ab', i, j),
                            s.count('a', i, j), s.count('', i, j),
                            s.count('ab', i, j), s.find('😀', i, j)))
                try:
                    out.append(s.index('', i, j))
                except ValueError as e:
                    out.append(str(e))
            out.append((s.startswith('a', i), s.find('a', i),
                        s.count('', i), s.rfind('', i)))
    return out


def constant_bounds(s):
    return (s.startswith('ab', 2), s.startswith('ab', -2),
            s.startswith('', 100), s.startswith('', 3, 2),
            s.endswith('ab', 0, -1), s.endswith('', -100, -100),
            s.find('a', 1), s.find('a', -3, -1), s.find('', 100),
            s.find('', 3, 1), s.rfind('a', 0, -1), s.rfind('', -2),
            s.count('a', 2, 6), s.count('', 2, 6), s.count('', 50),
            s.count('ab', -100, 100), s.find('a', None, 4),
            s.find('a', 2 ** 80), s.rfind('a', -2 ** 80))


def tuples(s):
    return (s.startswith(('x', 'he', 'a')), s.startswith(()),
            s.endswith(('d', 'b', '😀')), s.endswith(('zz', '')),
            s.startswith(('😀', 'é'), 1), s.endswith(('ab', 'ld'), 0, -1),
            s.startswith(('', 'q'), 100))


def views(texts):
    # a slice or a strip searched without being made real
    out = []
    for s in texts:
        v = s[1:-1]
        w = s.strip(' a')
        for t in ('a', 'b', '', 'ab', '😀', 'é', 'ω'):
            out.append((v.startswith(t), v.endswith(t), v.find(t),
                        v.rfind(t), v.count(t), t in v, w.find(t),
                        w.count(t), w.startswith(t), t in w))
        for i in (None, 0, 1, -1, 3, -3, 50, -50):
            out.append((v.find('a', i), v.rfind('a', i), v.count('a', i),
                        v.startswith('a', i), v.endswith('a', 0, i),
                        v.find('', i), v.rfind('', 0, i), v.count('', i),
                        v.find('ab', i, -1), w.find('b', i)))
        out.append((v.startswith(('a', 'b')), v.endswith(('',)), v))
    return out


def subclasses(s):
    t = S(s)
    return (t.startswith('a'), t.endswith(S('b')), t.find('a'),
            t.find(S('ab')), t.rfind('a', 1), t.count('a'), 'a' in t,
            S('a') in t, s.startswith(S('a')), s.find(S('é')),
            s.count(S('')), t.startswith(('a', S('b'))),
            t.index('a') if 'a' in t else -1, s.endswith(S(s)))


def index_like_bounds(s):
    # __index__, bool and int subclasses as bounds
    return (s.find('a', Idx(1)), s.startswith('a', Idx(-1)),
            s.count('a', True), s.rfind('a', BigInt(0), BigInt(-1)),
            s.endswith('a', False, Idx(3)))


def errors(s):
    out = []
    calls = [lambda: s.startswith(1), lambda: s.startswith(('a', 1)),
             lambda: s.endswith(None), lambda: s.endswith([s]),
             lambda: s.find(1), lambda: s.rfind(b'a'), lambda: s.count(None),
             lambda: s.index('zz'), lambda: s.index('a', 1, 1),
             lambda: s.find('a', 'x'), lambda: s.count('a', 0, 1.5),
             lambda: s.startswith('a', 0, 'x'), lambda: s.find(),
             lambda: s.find('a', 1, 2, 3),
             lambda: 1 in s, lambda: None in s, lambda: s.startswith(),
             lambda: s.index(1), lambda: s[1:].find(2), lambda: b'a' in s]
    for f in calls:
        try:
            out.append(f())
        except (TypeError, ValueError) as e:
            out.append((type(e).__name__, str(e)))
    return out


def in_loop(s, n):
    # results as words: no bool or int objects made
    c = 0
    for i in range(n):
        if s.startswith('ab'):
            c += 1
        if 'w' in s:
            c += 2
        c += s.find('o') + s.count('a') + s.rfind('b', 1, -1)
        if s.endswith(('x', 'yz')):
            c += 3
    return c


def unbound(s):
    return (str.startswith(s, 'a'), str.find(s, 'a', 1), str.count(s, 'a'))


CASES = [
    ('runtime_needles', [(TEXTS, NEEDLES)], {}),
    ('constant_needles', [(t,) for t in TEXTS], {}),
    ('constant_index', [(t,) for t in TEXTS], {}),
    ('bounds', [(['hello world', 'abababab', '', 'é😀aé b'], BOUNDS)], {}),
    ('constant_bounds', [(t,) for t in TEXTS], {}),
    ('tuples', [(t,) for t in TEXTS], {}),
    ('views', [(TEXTS + [' a b a ', 'xaby', '  '],)], {}),
    ('subclasses', [('abcab',), ('é😀a',), ('',)], {}),
    ('index_like_bounds', [('abcab',), ('',), ('aé😀a',)], {}),
    ('errors', [('abcab',), ('',), ('é😀',)], {}),
    ('in_loop', [('abcdwxyz', 50), ('hello world', 50), ('é😀ab', 5)], {}),
    ('unbound', [('abca',), ('',)], {}),
]
