# A constant stored more than once, in any container, is one object, as in
# CPython: ids are compared one pass after the store, when the container
# has gone round the loop. A float constant in an instance's or a dict's
# slot is stored as a raw float, so only its value is kept.


class C:
    pass


def containers(n):
    out = []
    l = f = t = s = o = d = None
    for i in range(n):
        if l is not None:
            out.append((id(l[0]) == id(l[-1]), id(f[0]) == id(f[1]),
                        id(t[0]) == id(t[1]), id(next(iter(s))) == id(o.a),
                        id(o.a) == id(o.b), o.c == o.d,
                        d['a'] == d['b']))
        l = [2**31 for j in range(3)]
        f = []
        f.append(-1.5)
        f.append(-1.5)
        t = (2**40, 2**40)
        s = {2**31}
        o = C()
        o.a = 2**31
        o.b = 2**31
        o.c = 0.25
        o.d = 0.25
        d = {'a': 0.0, 'b': 0.0}
    return out


def repeated(n):
    l = [0.5] * n
    m = [2**33] * n
    return id(l[0]) == id(l[-1]), id(m[0]) == id(m[-1])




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
