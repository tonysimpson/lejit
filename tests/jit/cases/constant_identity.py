# A constant stored more than once, in any container, is one object, as in
# CPython: ids are compared one pass after the store, when the container
# has gone round the loop. Not for an int that fits a word, a float or a
# tuple: a constant takes the form its kind's run-time values take, a raw
# word or a compact tuple in a container, so only its value is kept
# (accepted).


class C:
    pass


def containers(n):
    out = []
    l = f = t = s = o = d = None
    for i in range(n):
        if l is not None:
            out.append((l[0] == l[-1], f[0] == f[1], t[0] == t[1],
                        next(iter(s)) == o.a, o.a == o.b, o.c == o.d,
                        d['a'] == d['b'], l[1] == o.e, o.e == t[2],
                        d['c'] == o.e))
        l = [2**31 for j in range(3)]
        f = []
        f.append(-1.5)
        f.append(-1.5)
        l[1] = ('x', 2.5)
        t = (2**40, 2**40, ('x', 2.5))
        s = {2**31}
        o = C()
        o.a = 2**31
        o.b = 2**31
        o.c = 0.25
        o.d = 0.25
        o.e = ('x', 2.5)
        d = {'a': 0.0, 'b': 0.0, 'c': ('x', 2.5)}
    return out


def repeated(n):
    l = [0.5] * n
    m = [2**33] * n
    k = [('x', 2.5)] * n
    return l[0] == l[-1], m[0] == m[-1], id(k[0]) == id(k[-1])




class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def slot_changes(n):
    # a constant's slot then takes a raw value, and a raw slot a constant
    out = []
    ps = [P(2.3, -10), P(1.5 * n, 7)]
    for i in range(n):
        p = ps[i % 2]
        out.append((p.y is ps[0].y, p.x + p.y))
        p.x = 2.3 if i % 3 else p.x * 0.5
        p.y = -10 if i % 4 else i
        out.append((p.x, p.y, p.x is ps[0].x))
    return out


CASES = [
    ('containers', [(4,)], {}),
    ('repeated', [(5,)], {}),
    ('slot_changes', [(9,)], {}),
]
