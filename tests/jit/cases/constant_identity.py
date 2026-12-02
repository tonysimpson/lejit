# A constant stored more than once, in any container, is one object, as in
# CPython: ids are compared one pass after the store, when the container
# has gone round the loop.


class C:
    pass


def containers(n):
    out = []
    l = f = t = s = o = d = None
    for i in range(n):
        if l is not None:
            out.append((id(l[0]) == id(l[-1]), id(f[0]) == id(f[1]),
                        id(t[0]) == id(t[1]), id(next(iter(s))) == id(o.a),
                        id(o.a) == id(o.b), id(o.c) == id(o.d),
                        id(d['a']) == id(d['b'])))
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


CASES = [
    ('containers', [(4,)], {}),
    ('repeated', [(5,)], {}),
]
