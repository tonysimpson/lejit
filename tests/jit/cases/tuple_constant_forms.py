# Tuple constants take the form a tuple built at run time takes: held in a
# local at a loop head, a virtual tuple of its items' forms (numbers
# virtual, nested tuples too, three deep); stored into a compact
# instance, list or dict, a compact tuple. Values, types, hashes and
# equality are CPython's; identity with the constant is not compared, as
# it may differ (a new tuple, as for numbers in containers). The empty
# tuple, a tuple of more than 15 items and a NaN item keep the constant.

NAN_PAIR = (float('nan'), 1)
LONG = tuple(range(20))
DEEP = ((((1, 2.5),),),)


class Point:
    def __init__(self):
        self.pos = (0, 0)
        self.tag = ('p', 1.5, (True, None))


def local_counter(n):
    p = (0, 0)
    out = []
    for i in range(n):
        p = (p[0] + i, p[1] - 1)
        out.append(p)
    return out, p


def local_nested(n):
    t = ((1, 2.5), 'x', True, -2**40)
    out = []
    for i in range(n):
        if i % 3 == 0:
            t = ((t[0][0] + i, t[0][1] * 0.5), t[1], not t[2], t[3] + 1)
        out.append((t, hash(t), t == ((1, 2.5), 'x', True, -2**40)))
    return out


def local_kept(n):
    # a deep tuple, a long one, the empty one and a NaN item, in locals at
    # a loop head
    d, l, e, x = DEEP, LONG, (), NAN_PAIR
    out = []
    for i in range(n):
        out.append((d[0][0][0][1] + i, l[i % 20], len(e), x[0] in x,
                    x[1] + i))
    return out


def slots(n):
    out = []
    for i in range(n):
        p = Point()
        if i % 2:
            p.pos = (i, -i)
        else:
            p.pos = (1, 2)
        p.tag = ('q', p.tag[1] + i, p.tag[2])
        out.append((p.pos, p.tag, type(p.pos).__name__, p.pos[0] + p.pos[1]))
    return out


def lists(n):
    l = [(0, 0.5)] * 3
    for i in range(n):
        l[i % 3] = (i, 0.25)
        l.append((7, ('x', 1)))
        l.append((i, ('y', i)))
    return l, sum(t[0] for t in l), [t[1] for t in l][-4:]


def dicts(n):
    d = {'a': (1, 2), 'b': None}
    for i in range(n):
        d['b'] = (3, (4, 5.5))
        d['a'] = (d['a'][0] + i, d['a'][1])
    return sorted(d.items())


def types_local(xs):
    kinds = (int, float)
    out = []
    for x in xs:
        out.append(isinstance(x, kinds))
    return out


CASES = [
    ('local_counter', [(5,)], {}),
    ('local_nested', [(7,)], {}),
    ('local_kept', [(5,)], {}),
    ('slots', [(6,)], {}),
    ('lists', [(5,)], {}),
    ('dicts', [(5,)], {}),
    ('types_local', [([1, 2.5, 'x', None, 3],)], {}),
]
