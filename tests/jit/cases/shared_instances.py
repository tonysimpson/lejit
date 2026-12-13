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
    co = frame.f_code
    if co is traced.__code__ or co is write_traced.__code__:
        LINES.append((co.co_name, event, frame.f_lineno - co.co_firstlineno))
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



# Step 2: a callee's stores into attributes a shared instance has keep it
# virtual; the new values come back with the return. The caller, an
# exception's path, escapes, nested and recursive writers, frame reads,
# finalisers, collections, tracers and class changes all see them.


@not_inlined
def move(p, dx, dy):
    p.x = p.x + dx
    p.y = p.y + dy


@not_inlined
def retype(p, how):
    if how == 0:
        p.x = 1.5
    elif how == 1:
        p.x = 'text'
    elif how == 2:
        p.x = None
    elif how == 3:
        p.x = (p.y, 2)
    elif how == 4:
        p.x = P(how, -how)
    else:
        p.x = [how]
    return p.y


@not_inlined
def swap_two(p, q):
    p.x, q.x = q.x, p.x
    return p.y + q.y


@not_inlined
def bump_twice(p, q):
    p.x += 1
    q.x += 10
    return p.x


def writes_seen(n):
    out = []
    for i in range(n):
        p = P(i, 3)
        move(p, 1, 2)
        out.append((p.x, p.y))
        for how in range(6):
            p = P(i, how)
            r = retype(p, how)
            x = p.x
            out.append((r, type(x).__name__,
                        (x.x, x.y) if isinstance(x, P) else x))
        p, q = P(i, 1), P(-i, 2)
        out.append((swap_two(p, q), p.x, q.x))
        out.append((bump_twice(p, p), p.x))
    return out


@not_inlined
def count_up(p, k):
    for j in range(k):
        p.x += j
    return p.x


@not_inlined
def maybe_write(p, on):
    if on:
        p.y = -p.y
    return p.x


def writes_branches(n):
    out = []
    for i in range(n):
        p = P(i, 1)
        r = count_up(p, i % 4)
        q = P(i, i)
        s = maybe_write(q, i % 2)
        out.append((r, p.x, s, q.y))
    return out


@not_inlined
def write_fail(p, how):
    p.x = p.x * 2
    if how:
        p.y = 'late'
    raise ValueError(p.x)


def writes_raised(n):
    out = []
    for i in range(n):
        p = P(i, 7)
        try:
            write_fail(p, i % 2)
        except ValueError as e:
            out.append((e.args[0], p.x, p.y))
    return out


@not_inlined
def write_keep(p, v):
    p.x = v
    KEPT.append(p)
    p.y = v + 1
    return p.x


def writes_escape(n):
    del KEPT[:]
    out = []
    for i in range(n):
        p = P(i, 0)
        r = write_keep(p, i * 3)
        out.append((r, KEPT[-1] is p, p.x, p.y, KEPT[-1].y))
    del KEPT[:]
    return out


@not_inlined
def inner_write(p, v):
    p.x = v
    return p.y


@not_inlined
def outer_write(p, v):
    p.y = v
    a = inner_write(p, v + 1)
    p.y = p.y + p.x
    b = inner_write(p, v + 2)
    return a, b


@not_inlined
def down_write(p, k):
    if k == 0:
        return p.x
    p.x = p.x + k
    r = down_write(p, k - 1)
    p.y = p.y + r
    return r


def writes_nested(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        r = outer_write(p, i)
        out.append((r, p.x, p.y))
        q = P(i, 1)
        out.append((down_write(q, 3), q.x, q.y))
    return out


@not_inlined
def write_look(p, k):
    p.x = k
    f = sys._getframe(1)
    seen = f.f_locals['p'].x
    p.y = k * 2
    return seen


def writes_frames(n):
    out = []
    for i in range(n):
        p = P(-i, 'p')
        r = write_look(p, i)
        out.append((r, p.x, p.y, sys._getframe().f_locals['p'].y))
    return out


@not_inlined
def write_drops(p, k):
    v = Noisy(k)
    p.x = k * 5
    del v
    return p.x


@not_inlined
def write_drops_unknown(p, held, k):
    v = held.pop()
    p.x = k * 9
    del v
    return p.x


@not_inlined
def write_collects(p, k):
    p.x = k * 7
    gc.collect()
    return p.x


def writes_finalisers(n):
    del DIED[:]
    out = []
    for i in range(n):
        p = P(i, 1)
        out.append((write_drops(p, i), p.x))
        p = P(i, 3)
        out.append((write_drops_unknown(p, [Noisy(-i)], i), p.x))
        p = P(i, 2)
        out.append((write_collects(p, i), p.x))
    seen = list(DIED)
    del DIED[:]
    return out, seen


class Old:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        DIED.append(('old', self.k))


@not_inlined
def replace_old(p, k):
    p.x = k
    DIED.append(('stored', k))
    return k


def writes_old_value(n):
    del DIED[:]
    for i in range(n):
        p = P(Old(i), 0)
        replace_old(p, i)
        DIED.append(('back', p.x))
    seen = list(DIED)
    del DIED[:]
    return seen


@not_inlined
def write_recast(p):
    p.x = p.x + 1
    p.__class__ = Q
    p.y = 'after'
    return p.x


def writes_class_change(n):
    out = []
    for i in range(n):
        p = P(i, 2)
        r = write_recast(p)
        out.append((r, type(p).__name__, p.x, p.y))
    return out


@not_inlined
def write_traces(p):
    p.x = p.x + 1
    sys._getframe(1).f_trace = tracer
    sys.settrace(tracer)
    p.y = p.y + 1
    return p.x


def write_traced(i):
    p = P(i, 4)
    x = write_traces(p)
    y = p.y + x
    p.x = y
    sys.settrace(None)
    return p.x, y


def writes_tracing(n):
    del LINES[:]
    out = [write_traced(i) for i in range(n)]
    seen = list(LINES)
    del LINES[:]
    return out, seen


class Two:
    def __init__(self, a):
        self.a = a

    def __iter__(self):
        yield self.a
        yield 2


# a callee that makes the instance compact through its word, by a
# generator holding it, or a new attribute, or giving it to C code
@not_inlined
def walks(p):
    t = 0
    for x in p:
        t += x
    return t


@not_inlined
def walks_grows(p, k):
    t = walks(p)
    if k % 3 == 0:
        p.b = k
    if k % 4 == 0:
        p.a = 'a%d' % k
    return t


@not_inlined
def walks_keeps(p, kept):
    kept.append(p)
    return walks(p)


def taken_compact(n):
    out, kept = [], []
    for i in range(n):
        t = walks(Two(i))
        p = Two(i)
        q = p
        r = walks_grows(p, i)
        out.append((t, r, p.a, getattr(p, 'b', None), p is q,
                    sorted(p.__dict__)))
        p = Two(-i)
        r = walks_keeps(p, kept)
        p.a = r
        out.append((r, kept[-1] is p, kept[-1].a))
    gc.collect()
    return out, [k.a for k in kept]


# a class called where its __init__ can't be inlined, past the deepest
# inlined level: the instance stays virtual and crosses __init__ shared
def deep_make(i):
    p = P(i, 2)
    return (p.x, p.y, norm2(p), p)


def deep_5(i):
    return deep_make(i)


def deep_4(i):
    return deep_5(i)


def deep_3(i):
    return deep_4(i)


def deep_2(i):
    return deep_3(i)


def deep_1(i):
    return deep_2(i)


def deep_init(n):
    out = []
    for i in range(n):
        x, y, n2, p = deep_1(i)
        out.append((x, y, n2, p.x, p.y, type(p).__name__))
    return out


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
    ('writes_seen', "[(20,)]", {}),
    ('writes_branches', "[(20,)]", {}),
    ('writes_raised', "[(20,)]", {}),
    ('writes_escape', "[(20,)]", {}),
    ('writes_nested', "[(20,)]", {}),
    ('writes_frames', "[(10,)]", {}),
    ('writes_finalisers', "[(10,)]", {}),
    ('writes_old_value', "[(10,)]",
     {'xfail': "The value a callee's store replaces in a shared instance "
               "is let go of when the call returns, not at the store: the "
               "caller holds it until then"}),
    ('writes_class_change', "[(10,)]", {}),
    ('writes_tracing', "[(5,)]", {}),
    ('taken_compact', "[(30,)]", {}),
    ('deep_init', "[(30,)]", {}),
]
