# A caller's own virtual instances and shaped dicts stay virtual across a
# call that may run Python, compiled or C, and so do instances a callee was
# given shared: nothing makes them compact in case something looks. What
# does look finds the object CPython made, from the call's record: frame
# reads and writes, gc's listers, finalisers, tracers and class changes.
# A middle frame that passed a shared instance on takes it back compact,
# and instances passed by keyword cross as positional ones do.
import gc, sys
from not_inlined import not_inlined


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class Marker:
    pass


MARK = Marker()


@not_inlined
def noop(k):
    return k + 1


@not_inlined
def peek(name):
    f = sys._getframe(1)
    o = f.f_locals[name]
    return o.x, repr(o.y)


@not_inlined
def poke(name, v):
    sys._getframe(1).f_locals[name].x = v
    return v


def own_kept(n):
    out = []
    for i in range(n):
        p = P(i, 'own')
        q = P(-i, [i])
        r = noop(i)
        out.append((r, p.x, p.y, q.x, q.y, peek('p'), peek('q')))
        poke('p', i * 10)
        out.append((p.x, p.y))
        q.y.append(poke('q', 'set'))
        out.append((q.x, q.y))
    return out


def key_reads(v):
    f = sys._getframe(2)
    return (f.f_locals['p'].x, v)


def through_c(n):
    """a C function that calls back into Python while the caller holds a
    virtual instance"""
    out = []
    for i in range(n):
        p = P(i, i + 1)
        keys = sorted([3, 1, 2], key=key_reads)
        out.append((keys, p.x, p.y))
    return out


@not_inlined
def objects_of_p():
    return sum(1 for o in gc.get_objects()
               if type(o) is P and o.y == 'listed')


@not_inlined
def referrers_of_mark():
    return sorted(type(r).__name__ for r in gc.get_referrers(MARK)
                  if type(r) is P)


def listed(n):
    out = []
    for i in range(n):
        p = P(MARK, 'listed')
        out.append((objects_of_p(), referrers_of_mark(), p.y))
        out.append(((P(i, 'listed'), objects_of_p())[1], p.x is MARK))
    return out


@not_inlined
def share_then_list(p):
    p.x = 'written'
    return objects_of_p(), p.x


def listed_shared(n):
    out = []
    for i in range(n):
        p = P(i, 'listed')
        out.append((share_then_list(p), p.x))
    return out


DIED = []


class Noisy:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        f = sys._getframe(1)
        p = f.f_locals.get('p')
        DIED.append((self.k, None if p is None else (p.x, p.y)))


@not_inlined
def drop(v):
    return v.k


def finalisers(n):
    del DIED[:]
    out = []
    for i in range(n):
        p = P(i, Noisy(i))
        out.append(drop(p.y))
        p.y = None
        out.append(p.x)
    seen = list(DIED)
    del DIED[:]
    return out, seen


@not_inlined
def make_property(on):
    if on:
        P.z = property(lambda self: 'property')
    else:
        del P.z
    return on


def class_changes(n):
    out = []
    for i in range(n):
        p = P(i, 2)
        p.z = 'own'
        make_property(True)
        try:
            a = p.z
        except AttributeError as e:
            a = 'error'
        make_property(False)
        out.append((a, p.z, p.x))
    return out


LINES = []


def tracer(frame, event, arg):
    if frame.f_code is traced.__code__:
        LINES.append((event, frame.f_lineno - frame.f_code.co_firstlineno))
    return tracer


@not_inlined
def starts_tracing():
    sys._getframe(1).f_trace = tracer
    sys.settrace(tracer)
    return 1


def traced(i):
    p = P(i, 4)
    x = starts_tracing()
    p.x += x
    sys.settrace(None)
    return p.x, p.y


def tracing(n):
    del LINES[:]
    out = [traced(i) for i in range(n)]
    seen = list(LINES)
    del LINES[:]
    return out, seen


@not_inlined
def keeps(p, held):
    held.append(p)
    return p.y


@not_inlined
def middle(p, held):
    a = keeps(p, held)
    p.x += 1
    return a, p.x


@not_inlined
def middle_reads(p, k):
    for _ in range(k):
        noop(p.x)
    a = deeper(p)
    return a + p.x + p.y


@not_inlined
def deeper(p):
    return middle_writes(p)


@not_inlined
def middle_writes(p):
    p.y += 1
    noop(p.y)
    return p.y


def passed_on(n):
    held = []
    out = []
    for i in range(n):
        p = P(i, -i)
        r = middle(p, held)
        out.append((r, p.x, held[-1] is p, held[-1].x))
        q = P(i, 1)
        out.append((middle_reads(q, 2), q.x, q.y))
    return out


@not_inlined
def by_keyword(p=None, q=None):
    return p.x + q.y


@not_inlined
def by_keyword_writes(p=None, d=None):
    p.x = d['a']
    noop(p.x)
    return peek_caller()


@not_inlined
def peek_caller():
    f = sys._getframe(2)
    return f.f_locals['p'].x, f.f_locals['d']['a']


@not_inlined
def by_keyword_keeps(**kw):
    kw['p'].y = 'kept'
    return kw['p']


def keywords(n):
    out = []
    for i in range(n):
        out.append(by_keyword(q=P(0, i), p=P(i, 0)))
        p = P(i, 1)
        d = {'a': -i}
        out.append((by_keyword_writes(p=p, d=d), p.x, d))
        r = by_keyword_keeps(p=p)
        out.append((r is p, p.y))
    return out


@not_inlined
def peek_out(depth):
    return sys._getframe(depth).f_locals['p'].x


def genexpr_reads(n):
    out = []
    for i in range(n):
        p = P(i, 'g')
        out.append((sum(peek_out(2) for _ in range(2)), p.x))
        p.x = -i
        out.append(list(peek_out(2) for _ in range(1)))
    return out


def key_of(x):
    return -x


def min_max_keys(n):
    out = []
    for i in range(n):
        out.append((min([i, 3, 1], key=key_of), max(i, 2, 5, key=key_of),
                    min([2, i]), max([P(i, 0).x, 1])))
    return out


CASES = [
    ('own_kept', "[(10,)]", {}),
    ('through_c', "[(10,)]", {}),
    ('listed', "[(5,)]",
     {'freed': 'gc.get_objects() hands its frame, which holds virtual '
               'objects, to ceval, then frees the code no compiled frame '
               'runs'}),
    ('listed_shared', "[(5,)]", {}),
    ('finalisers', "[(10,)]", {}),
    ('class_changes', "[(10,)]", {}),
    ('tracing', "[(5,)]", {}),
    ('passed_on', "[(20,)]", {}),
    ('keywords', "[(20,)]", {}),
    ('genexpr_reads', "[(20,)]", {}),
    ('min_max_keys', "[(20,)]", {}),
]
