# Virtual instances passed into a compiled call that isn't inlined cross it
# as their fields and an identity word: the callee reads the fields, and
# the first frame that needs the object (a store, an escape, a call that
# may run Python) makes it compact through the word, which the others
# take after their calls. Whatever looks meanwhile finds the one object
# CPython made: the caller, identity, frames, finalisers, collectors,
# class changes and tracers.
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


@not_inlined
def norm2(p):
    return p.x * p.x + p.y * p.y


def read_only(n):
    out = []
    for i in range(n):
        p = P(i, 3)
        out.append((norm2(p), norm2(P(-i, i)), p.x, p.y))
    return out


@not_inlined
def setx(p, v):
    p.x = v


@not_inlined
def grow(p, v):
    p.z = v
    return p.x


def callee_writes(n):
    out = []
    for i in range(n):
        p = P(i, 3)
        setx(p, i + 1)
        r = grow(p, -i)
        out.append((p.x, p.y, p.z, r, sorted(p.__dict__)))
    return out


KEPT = []


@not_inlined
def keep(p):
    KEPT.append(p)
    return p.y


def callee_stores(n):
    del KEPT[:]
    out = []
    for i in range(n):
        p = P(i, -i)
        y = keep(p)
        p.x += 100
        out.append((KEPT[-1] is p, KEPT[-1].x, y))
    del KEPT[:]
    return out


@not_inlined
def inner_sets(p, v):
    p.y = v
    return p.x


@not_inlined
def passes_on(p, v):
    a = p.x
    b = inner_sets(p, v)
    return a, b, p.y


@not_inlined
def reads_on(p):
    return norm2(p) + p.x


@not_inlined
def down(p, k):
    if k == 0:
        p.x += 1
        return p.x
    return down(p, k - 1) + p.y


@not_inlined
def down_reads(p, k):
    if k == 0:
        return p.x
    return down_reads(p, k - 1) + p.y


def passed_on(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        r = passes_on(p, i * 2)
        out.append((r, p.y, reads_on(P(i, 1)), down(P(i, 2), 3),
                    down_reads(P(i, 5), 4)))
        q = P(i, 7)
        out.append((down(q, 2), q.x))
    return out


@not_inlined
def fail(p, how):
    if how == 1:
        p.x = 'set'
    elif how == 2:
        KEPT.append(p)
    raise ValueError(p.y)


def raised(n):
    del KEPT[:]
    out = []
    for i in range(n):
        for how in range(3):
            p = P(i, i * 3)
            try:
                fail(p, how)
            except ValueError as e:
                out.append((p.x, e.args[0], KEPT[-1] is p if KEPT else None))
    del KEPT[:]
    return out


@not_inlined
def seg_len2(s):
    dx = s.b.x - s.a.x
    dy = s.b.y - s.a.y
    return dx * dx + dy * dy


@not_inlined
def seg_move(s, d):
    s.a.x += d
    return s.b.y


@not_inlined
def seg_swap(s):
    s.a, s.b = s.b, s.a


def nested(n):
    out = []
    for i in range(n):
        out.append(seg_len2(Seg(P(i, 1), P(2, i))))
        q = P(i, 0)
        s = Seg(q, P(0, i))
        r = seg_move(s, 5)
        out.append((r, q.x, s.a is q, s.a.x))
        q = P(i, 1)
        s = Seg(q, Seg(P(1, 2), q))
        seg_len2(Seg(P(0, 0), q))
        seg_swap(s)
        out.append((s.b is q, s.a.b is q, s.a.a.y, q.x))
    return out


@not_inlined
def given_back(p):
    return p


@not_inlined
def ident(p):
    return id(p)


@not_inlined
def same(p, q):
    return p is q, p.x


def identity(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        r = same(p, p)
        s = same(p, P(i, 0))
        a = ident(p)
        q = given_back(p)
        out.append((r, s, a == id(p), q is p, id(q) == a))
    return out


@not_inlined
def look_back(p, k):
    # the caller's frame, which holds p and q
    f = sys._getframe(1)
    q = f.f_locals['q']
    seen = (f.f_locals['p'] is p, f.f_locals['p'].x, q.x)
    q.x += 1000
    f.f_locals['p'].y = k
    return seen


@not_inlined
def look_on(p, k):
    return look_back(p, k)


def frame_reads(n):
    out = []
    for i in range(n):
        q = P(i, 'q')
        p = P(-i, 'p')
        r = look_back(p, i)
        out.append((r, q.x, p.x, p.y))
        r = look_on(p, i + 1)
        out.append((r[1:], q.x, p.y, sys._getframe().f_locals['p'].y))
    return out


DIED = []


class Noisy:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        f = sys._getframe(2)
        p = f.f_locals.get('p')
        DIED.append((self.k, None if p is None else p.x))


@not_inlined
def drops(p, k):
    v = Noisy(k)
    t = p.x
    del v
    return t + p.y


@not_inlined
def collects(p):
    gc.collect()
    return p.x


def finalisers(n):
    del DIED[:]
    out = []
    for i in range(n):
        p = P(i, 1)
        out.append((drops(p, i), p.x, collects(p), collects(P(i, 2))))
    seen = list(DIED)
    del DIED[:]
    return out, seen


@not_inlined
def recast(p):
    p.__class__ = Q
    return p.x


@not_inlined
def class_attr(p, on):
    if on:
        P.y = property(lambda self: 'property')
    else:
        del P.y
    return p.x


def class_changes(n):
    out = []
    for i in range(n):
        p = P(i, 2)
        r = recast(p)
        out.append((r, type(p).__name__, p.kind(), isinstance(p, Q), p.y))
        p = P(i, 3)
        class_attr(p, True)
        a = p.y
        class_attr(p, False)
        out.append((a, p.y))
    return out


LINES = []


def tracer(frame, event, arg):
    if frame.f_code is traced.__code__:
        LINES.append((event, frame.f_lineno - traced.__code__.co_firstlineno))
    return tracer


@not_inlined
def starts_tracing(p):
    sys._getframe(1).f_trace = tracer
    sys.settrace(tracer)
    return p.x


def traced(i):
    p = P(i, 4)
    x = starts_tracing(p)
    y = p.y + x
    p.x = y
    sys.settrace(None)
    return p.x, y


def tracing(n):
    del LINES[:]
    out = [traced(i) for i in range(n)]
    seen = list(LINES)
    del LINES[:]
    return out, seen


CASES = [
    ('read_only', "[(30,)]", {}),
    ('callee_writes', "[(30,)]", {}),
    ('callee_stores', "[(30,)]", {}),
    ('passed_on', "[(30,)]", {}),
    ('raised', "[(20,)]", {}),
    ('nested', "[(20,)]", {}),
    ('identity', "[(20,)]", {}),
    ('frame_reads', "[(10,)]", {}),
    ('finalisers', "[(10,)]", {}),
    ('class_changes', "[(10,)]", {}),
    ('tracing', "[(5,)]", {}),
]
