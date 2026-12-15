# A character read from a string (s[i], a for loop, chr(n)) used as the key
# of d[c], d.get(c), c in d and d[c] = v on a dict of exact str keys is
# looked up by its code point, hashed as CPython hashes the one-character
# str, without making the str; it is made where a key must exist (a
# KeyError, a new key stored) or the dict has other keys: a str subclass,
# an int whose hash is the character's, an object with its own __eq__.
# Then d.get(k) for a run-time key, through the probe d[k] uses where it
# is an exact str.

ESC = {'"': '\\"', '\\': '\\\\', '\n': '\\n', 'é': 'e', 'ω': 'w',
       '日': 'ri', '😀': ':)', ' ': '\\u2028', 'ab': 'two'}
TEXTS = ['', 'plain', 'say "hi"\\', 'café', 'Ωμέγα ω', '日本語', 'a😀b😀',
         'x y', 'mixed é€😀 ω "', '\U0010ffff￿Ā']


class S(str):
    pass


class Eq:
    def __init__(self, h):
        self.h = h

    def __hash__(self):
        return self.h

    def __eq__(self, other):
        return other == 'ω'


def gets(texts, d):
    out = []
    for s in texts:
        for i in range(len(s)):
            c = s[i]
            out.append((d.get(c), d.get(c, c), c in d, c not in d))
        for c in s:
            out.append(d.get(c, '-'))
    return out


def subscripts(texts, d):
    out = []
    for s in texts:
        for c in s:
            try:
                out.append(d[c])
            except KeyError as e:
                out.append(('KeyError', e.args[0], type(e.args[0])))
    return out


def stores(texts):
    out = []
    for s in texts:
        d = {'ω': 0, 'x': 0}
        for c in s:
            d[c] = d.get(c, 0) + 1
        counts = {}
        for i in range(len(s)):
            c = s[i]
            if c in counts:
                counts[c] += 1
            else:
                counts[c] = 1
        out.append((sorted(d.items()), sorted(counts.items()),
                    [type(k) for k in counts]))
    return out


def chr_keys(n, d):
    out = []
    for i in range(n):
        c = chr(0x3b0 + i)
        out.append((d.get(c), c in d))
    return out


def other_keys(texts):
    # dicts whose keys aren't all exact str take CPython's path
    sub = {S('ω'): 1, 'é': 2}
    num = {hash('ω'): 'int', 'é': 3}
    eq = {Eq(hash('ω')): 'eq', '日': 4}
    out = []
    for s in texts:
        for c in s:
            out.append((sub.get(c), c in sub, num.get(c), c in num,
                        eq.get(c), c in eq))
            try:
                out.append(sub[c])
            except KeyError as e:
                out.append(type(e.args[0]))
    return out


def subclass_key(texts, d):
    out = []
    for s in texts:
        for c in s:
            k = S(c)
            out.append((d.get(k), k in d))
    return out


def collisions(texts):
    # many keys in a small table, so probes pass entries of other hashes,
    # and a key equal by hash alone isn't taken
    d = {chr(0x400 + i): i for i in range(200)}
    d.update({chr(0x1f600 + i): -i for i in range(50)})
    out = []
    for s in texts:
        for c in s:
            out.append((d.get(c), c in d))
    return out


def deleted(texts):
    # a dict that has lost a key
    d = dict(ESC)
    del d['ω']
    out = []
    for s in texts:
        for c in s:
            out.append((d.get(c), c in d))
    return out


def get_str(d, keys):
    # a run-time str key, found and not
    out = []
    for k in keys:
        out.append((d.get(k), d.get(k, 0)))
    return out


def get_loop(d, s, n):
    t = 0
    for i in range(n):
        for c in s:
            v = d.get(c)
            if v is not None:
                t += len(v)
    return t


CASES = [
    ('gets', [(TEXTS, ESC)], {}),
    ('subscripts', [(TEXTS, ESC)], {}),
    ('stores', [(TEXTS,)], {}),
    ('chr_keys', [(40, ESC)], {}),
    ('other_keys', [(TEXTS,)], {}),
    ('subclass_key', [(TEXTS, ESC)], {}),
    ('collisions', [(TEXTS + ['ЀЁЂ ѐ😀😁', 'ӇӈӉ'],)], {}),
    ('deleted', [(TEXTS,)], {}),
    ('get_str', [(ESC, ['"', 'ab', 'é', 'none', 'ω', ''.join(['a', 'b'])]),
                 ({1: 2, 'a': 3}, ['a', 'b']),
                 ({1: 2, 'a': 3, None: 4}, [1, 'a', None, 2.5, 'zz', S('a')])],
     {}),
    ('get_loop', [(ESC, 'Ωμέγα "ω" 😀', 20), (ESC, '', 3)], {}),
]
