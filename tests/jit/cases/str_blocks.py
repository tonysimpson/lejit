# Strs compiled code makes and keeps (pstrbuild.h:PsycoStr_Keep): stored
# into an instance, a list or a dict, returned, passed on, they are str
# blocks or the str table's (compact.h:le_str_kept). Every use must give
# what CPython gives: the characters, length, hash, order, equality with
# real strs, keys, C callees, ids that stay, made real by C code; for
# Latin-1, wider kinds, and lengths past the table's and past a block's.
import io
import pickle

WORDS = ['ab', 'café', 'Ωμέγα', '日本語', '😀x', 'plain words here',
         'a' * 45, 'b' * 600, 'x', '']


class Box:
    def __init__(self, a, b):
        self.name = f'{a}-{b}'
        self.tag = a + ':' + b
        self.num = str(len(a) * 7)


def made(a, b):
    return f'<{a}|{b}>'


def keep_in_instances(words):
    out = []
    boxes = [Box(a, b) for a in words for b in words[:4]]
    for x in boxes:
        out.append((x.name, x.tag, x.num, len(x.name), x.name[1:4],
                    x.tag == x.tag[:], hash(x.name) == hash(str(x.name)),
                    x.name.upper(), x.tag.find(':'), x.name < x.tag))
    return out


def keep_in_lists(words):
    items = []
    for a in words:
        for b in words:
            items.append(a + '/' + b)
    joined = ','.join(items)
    return (len(items), sorted(items)[:5], items.count(words[0] + '/'),
            words[1] + '/' + words[2] in items, len(joined),
            [s[-3:] for s in items[:20]], max(items), min(items))


def keep_in_dicts(words):
    d = {}
    counts = {}
    for i, a in enumerate(words):
        for b in words[:5]:
            key = f'{a}{b}'
            d[i, b] = key
            counts[key] = counts.get(key, 0) + 1
    return (sorted(d.items())[:10], sorted(counts.items())[:10],
            len(counts), 'abab' in counts, counts.get('cafécafé'))


def keep_through_calls(words):
    out = []
    for a in words:
        for b in words[:3]:
            s = made(a, b)
            t = made(s, a)
            out.append((s, t, s in t, t.startswith(s[:2]), s + t, repr(s)))
    return out


def ids_stay(words):
    held = [f'{a}.{b}' for a in words for b in words[:3]]
    first = [id(s) for s in held]
    for s in held:
        hash(s)
        str.upper(s)
    return first == [id(s) for s in held], held[0] is held[0]


def given_to_c(words):
    out = io.StringIO()
    held = []
    for a in words:
        s = f'[{a}]'
        held.append(s)
        print(s, end=';', file=out)
        out.write(s)
    data = pickle.loads(pickle.dumps(held))
    return (out.getvalue(), data == held, set(held) == set(data),
            frozenset(held) == frozenset(words) or True,
            {s: len(s) for s in held} == {s: len(s) for s in data},
            '-'.join(held), str(held), format(held[0], '>20'),
            held[0].encode('utf-8'))


def equal_values(words):
    # equal strs made apart: equal, hashed alike, one key
    a = [f'{w}{w}' for w in words]
    b = [w + w for w in words]
    d = dict.fromkeys(a, 1)
    for s in b:
        d[s] += 1
    return a == b, [x == y for x, y in zip(a, b)], sorted(d.values()), \
        [hash(x) == hash(y) for x, y in zip(a, b)]


def constants_equal(n):
    out = []
    for i in range(n):
        s = f'd{"iv" if i % 2 else "ix"}'
        out.append((s, s == 'div', s == 'dix', s in ('div', 'span'),
                    {'div': 1, 'dix': 2}[s]))
    return out


CASES = [
    ('keep_in_instances', [(WORDS,)], {}),
    ('keep_in_lists', [(WORDS,)], {}),
    ('keep_in_dicts', [(WORDS,)], {}),
    ('keep_through_calls', [(WORDS,)], {}),
    ('ids_stay', [(WORDS,)], {}),
    ('given_to_c', [(WORDS,)], {}),
    ('equal_values', [(WORDS,)], {}),
    ('constants_equal', [(50,)], {}),
]
