# A virtual instance returned from a compiled call that isn't inlined comes
# back in its parts: a new one made in the callee as its fields, one the
# caller shares with the callee as itself. Whatever looks afterwards finds
# the one object CPython made: identity, ids, frames, finalisers,
# collectors, class changes and tracers.
import gc, sys
from not_inlined import not_inlined


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class Q(P):
    def kind(self):
        return 'Q'


class Seg:
    def __init__(self, a, b):
        self.a = a
        self.b = b


class Builder:
    def __init__(self):
        self.n = 0
        self.total = 0

    @not_inlined
    def add(self, v):
        self.n = self.n + 1
        self.total = self.total + v
        return self


@not_inlined
def make_point(i):
    return P(i, i * 2)


@not_inlined
def make_seg(i):
    return Seg(P(i, 1), P(2, i))


@not_inlined
def make_float(i):
    return P(i * 0.5, -1.5)


@not_inlined
def make_pair(i):
    return P(i, 0), P(0, i)


@not_inlined
def make_partly(i, on):
    p = P(i, 0)
    if on:
        p.z = i
    return p


def made(n):
    out = []
    for i in range(n):
        p = make_point(i)
        t = p.x + p.y
        s = make_seg(i)
        f = make_float(i)
        a, b = make_pair(i)
        r = make_partly(i, i % 3 == 0)
        out.append((t, s.a.x, s.b.y, s.a.y + s.b.x, f.x + f.y, a.x, b.y,
                    sorted(r.__dict__.items()), type(p).__name__))
    return out


KEPT = []


def escapes(n):
    del KEPT[:]
    out = []
    for i in range(n):
        p = make_point(i)
        p.x = p.x + 1
        KEPT.append(p)
        s = make_seg(i)
        KEPT.append(s.a)
        out.append((p.x, p.y, KEPT[-2] is p, KEPT[-1] is s.a,
                    sorted(s.a.__dict__.items())))
    r = [(q.x, q.y) for q in KEPT]
    del KEPT[:]
    return out, r


def chains(n):
    out = []
    for i in range(n):
        b = Builder()
        c = b.add(i).add(2).add(3)
        out.append((c is b, b.n, b.total, c.total))
    return out


@not_inlined
def given_back(p):
    return p


@not_inlined
def moved_back(p, d):
    p.x = p.x + d
    return p


@not_inlined
def pair_back(p, q):
    return q, p, q


@not_inlined
def wrapped(p):
    return Seg(p, P(p.x, 0))


def shared_back(n):
    out = []
    for i in range(n):
        p = P(i, 1)
        q = given_back(p)
        r = moved_back(p, 3)
        a, b, c = pair_back(p, P(0, 0))
        s = wrapped(p)
        out.append((q is p, r is p, p.x, b is p, a is c, s.a is p,
                    s.b.x, id(q) == id(p)))
    return out


@not_inlined
def level3(i):
    return P(i, -i)


@not_inlined
def level2(i):
    return level3(i + 1)


@not_inlined
def level1(i):
    p = level2(i)
    p.x = p.x * 10
    return p


@not_inlined
def back3(p):
    p.y = p.y + 1
    return p


@not_inlined
def back2(p):
    return back3(p)


@not_inlined
def back1(p):
    q = back2(p)
    q.x = q.x + 100
    return q


def levels(n):
    out = []
    for i in range(n):
        p = level1(i)
        q = P(i, 0)
        r = back1(q)
        out.append((p.x, p.y, r is q, q.x, q.y))
    return out


@not_inlined
def build_fail(i, how):
    p = P(i, 0)
    if how == 1:
        raise ValueError(p.x)
    if how == 2:
        return p.x // 0
    return p


@not_inlined
def back_fail(p, how):
    p.x = p.x + 1
    if how:
        raise KeyError(p.x)
    return p


def raised(n):
    out = []
    for i in range(n):
        try:
            r = build_fail(i, i % 3)
            out.append(('ok', r.x, r.y))
        except (ValueError, ZeroDivisionError) as e:
            out.append((type(e).__name__, e.args))
        p = P(i, 0)
        try:
            r = back_fail(p, i % 2)
            out.append(('ok', r is p, p.x))
        except KeyError as e:
            out.append(('raised', e.args, p.x))
    return out


@not_inlined
def look_back(k):
    # the caller's frame, which holds what earlier calls returned
    f = sys._getframe(1)
    l = f.f_locals
    return sorted((k, (v.x, v.y)) for k, v in l.items() if isinstance(v, P))


def frame_reads(n):
    out = []
    for i in range(n):
        p = make_point(i)
        q = given_back(P(i, 5))
        out.append((look_back(i), p.x, q.y))
    return out


DIED = []


class Fin:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        DIED.append(self.k)


@not_inlined
def holds_fin(k):
    p = P(k, 0)
    p.f = Fin(k)
    return p


def finalisers(n):
    del DIED[:]
    out = []
    for i in range(n):
        p = holds_fin(i)
        out.append((p.f.k, list(DIED)))
        p = None
        out.append(list(DIED))
    gc.collect()
    return out


@not_inlined
def cycle(i):
    p = P(i, 0)
    return p


def collects(n):
    out = []
    for i in range(n):
        p = cycle(i)
        p.y = p
        gc.collect()
        out.append((p.y is p, p.x))
        p.y = None
    return out


@not_inlined
def recast(p):
    p.__class__ = Q
    return p


@not_inlined
def made_recast(i):
    p = P(i, 0)
    p.__class__ = Q
    return p


def class_changes(n):
    out = []
    for i in range(n):
        p = made_recast(i)
        q = recast(P(i, 1))
        out.append((type(p).__name__, p.kind(), type(q).__name__, q.y))
    return out


LINES = []


def tracer(frame, event, arg):
    co = frame.f_code
    if co is traced.__code__:
        LINES.append((co.co_name, event, frame.f_lineno - co.co_firstlineno))
    return tracer


@not_inlined
def starts_tracing(i):
    p = P(i, 4)
    sys._getframe(1).f_trace = tracer
    sys.settrace(tracer)
    return p


@not_inlined
def made_then_traced(i):
    p = P(i, 4)
    q = P(i, 5)
    sys.settrace(tracer)
    return p


def traced(i):
    p = starts_tracing(i)
    y = p.y + p.x
    sys.settrace(None)
    q = made_then_traced(i)
    sys.settrace(None)
    return p.x, y, q.y


def tracing(n):
    del LINES[:]
    out = [traced(i) for i in range(n)]
    seen = list(LINES)
    del LINES[:]
    return out, seen


def identity(n):
    out = []
    for i in range(n):
        p = make_point(i)
        a = id(p)
        held = [p]
        q = given_back(p)
        out.append((held[0] is p, q is p, id(q) == a, id(held[0]) == a))
    return out


@not_inlined
def make_parts(i):
    return Seg(P(i, 1.5), P(2, i + 1))


@not_inlined
def make_deep(i):
    return Seg(Seg(P(i, 0), None), P(0, i + 1))


def nested(n):
    out = []
    for i in range(n):
        s = make_parts(i)
        d = make_deep(i)
        a = s.a
        out.append((a.x, a.y, s.b.x, s.b.y, d.a.a.x, d.a.b, d.b.y,
                    s.a is a, type(s.b).__name__))
    return out


def from_c(n):
    # called from C: the shape is made an object there
    ps = list(map(make_point, range(n)))
    ss = list(map(make_parts, range(n)))
    return [(p.x, p.y, s.a.y, s.b.y) for p, s in zip(ps, ss)]


@not_inlined
def many(i, k):
    if k == 0:
        return P(i, 0)
    if k == 1:
        return Seg(i, 0)
    if k == 2:
        return P(i, 0.5)
    if k == 3:
        return Q(i, 1)
    if k == 4:
        return Seg(P(i, 1), 2)
    return (i, k)


def many_shapes(n):
    out = []
    for i in range(n):
        r = many(i, i % 6)
        if isinstance(r, tuple):
            out.append(r)
        elif isinstance(r, Seg):
            a = r.a if isinstance(r.a, int) else (r.a.x, r.a.y)
            out.append(('Seg', a, r.b))
        else:
            out.append((type(r).__name__, r.x, r.y))
    return out


CASES = [
    ('made', "[(20,)]", {}),
    ('escapes', "[(20,)]", {}),
    ('chains', "[(20,)]", {}),
    ('shared_back', "[(20,)]", {}),
    ('levels', "[(20,)]", {}),
    ('raised', "[(20,)]", {}),
    ('frame_reads', "[(10,)]", {}),
    ('finalisers', "[(10,)]", {}),
    ('collects', "[(10,)]", {}),
    ('class_changes', "[(10,)]", {}),
    ('tracing', "[(5,)]", {}),
    ('identity', "[(20,)]", {}),
    ('nested', "[(20,)]", {}),
    ('from_c', "[(20,)]", {}),
    ('many_shapes', "[(30,)]", {}),
]
