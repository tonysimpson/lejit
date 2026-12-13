# Dicts of constant keys passed into a compiled call that isn't inlined
# cross it as their values and an identity word, as instances do: the
# callee reads the values, a store into a key the dict holds comes back
# with the return, and anything else makes the dict compact or real through
# the word, which the caller takes after the call. Whatever looks meanwhile
# finds the one dict CPython made, its keys in CPython's order. A **kwargs
# dict crosses into a call that isn't inlined with no word, as only the
# callee holds it.
import gc, sys
from not_inlined import not_inlined


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


@not_inlined
def getd(d):
    return d['a'] + d['b']


@not_inlined
def probes(d):
    return ('a' in d, 'z' in d, d.get('b'), d.get('z', 'none'), len(d))


def read_only(n):
    out = []
    for i in range(n):
        d = {'a': i, 'b': 1}
        out.append((getd(d), getd({'a': -i, 'b': i}), probes(d), d['a']))
    return out


@not_inlined
def seta(d, v):
    d['a'] = v


@not_inlined
def add(d, v):
    d['z'] = v
    return d['a']


@not_inlined
def setdef(d, v):
    return d.setdefault('a', v), d.setdefault('y', v)


def callee_writes(n):
    out = []
    for i in range(n):
        d = {'a': i, 'b': 3}
        seta(d, i + 1)
        r = add(d, -i)
        e = {'a': i, 'b': 2}
        s = setdef(e, 'v')
        out.append((d['a'], d['b'], d['z'], r, list(d), s, list(e.items())))
    return out


@not_inlined
def pops(d):
    return d.pop('a'), d.pop('b', None), len(d)


@not_inlined
def updates(d, i):
    d.update(c=i)
    del d['a']
    return sorted(d)


@not_inlined
def rt_key(d, k):
    return d[k], d.get(k + 'x', 0)


@not_inlined
def walks(d):
    return list(d.items()), [k for k in d], repr(d)


@not_inlined
def splat(d):
    return kw(**d), {**d, 'c': 1}, dict(d, b=0)


def callee_changes(n):
    out = []
    for i in range(n):
        d = {'a': i, 'b': 5}
        r = pops(d)
        out.append((r, d))
        d = {'a': i, 'b': 6}
        out.append((updates(d, i), d))
        d = {'a': i, 'b': 7}
        out.append((rt_key(d, 'ab'[i % 2]), walks(d), d))
        d = {'a': i, 'b': 8}
        out.append((splat(d), d))
    return out


@not_inlined
def made_compact(d, k):
    # a key known only at run time makes it compact through its word
    return d[k]


def taken_back(n):
    out = []
    for i in range(n):
        d = {'a': i, 'b': -i}
        x = made_compact(d, 'ab'[i % 2]) + d['b']
        d['c'] = x
        y = d['a']
        out.append((x, y, d, made_compact({'a': 1}, 'a')))
        e = {'a': i}
        made_compact(e, 'a')
        out.append(e)
    return out


KEPT = []


@not_inlined
def keep(d):
    KEPT.append(d)
    return d['b']


def callee_stores(n):
    del KEPT[:]
    out = []
    for i in range(n):
        d = {'a': i, 'b': -i}
        b = keep(d)
        d['a'] += 100
        d['c'] = 1
        out.append((KEPT[-1] is d, KEPT[-1]['a'], list(KEPT[-1]), b))
    del KEPT[:]
    return out


@not_inlined
def inner_sets(d, v):
    d['b'] = v
    return d['a']


@not_inlined
def passes_on(d, v):
    a = d['a']
    b = inner_sets(d, v)
    return a, b, d['b']


@not_inlined
def down(d, k):
    if k == 0:
        d['a'] += 1
        return d['a']
    return down(d, k - 1) + d['b']


def passed_on(n):
    out = []
    for i in range(n):
        d = {'a': i, 'b': 0}
        r = passes_on(d, i * 2)
        out.append((r, d['b'], down({'a': i, 'b': 2}, 3)))
        e = {'a': i, 'b': 7}
        out.append((down(e, 2), e))
    return out


@not_inlined
def fail(d, how):
    if how == 1:
        d['a'] = 'set'
    elif how == 2:
        KEPT.append(d)
    elif how == 3:
        d['new'] = 1
    raise ValueError(d['b'])


def raised(n):
    del KEPT[:]
    out = []
    for i in range(n):
        for how in range(4):
            d = {'a': i, 'b': i * 3}
            try:
                fail(d, how)
            except ValueError as e:
                out.append((d, e.args[0], KEPT[-1] is d if KEPT else None))
    del KEPT[:]
    return out


@not_inlined
def deep(d):
    return d['p'].x + d['e']['k']


@not_inlined
def deep_set(d, v):
    d['p'].x = v
    d['e']['k'] = v
    return d['p'].y


@not_inlined
def holds(p):
    return p.y['a']


def nested(n):
    out = []
    for i in range(n):
        q = P(i, 1)
        e = {'k': i}
        d = {'p': q, 'e': e}
        out.append((deep(d), deep_set(d, -i), q.x, e, d['e'] is e))
        p = P(i, {'a': i})
        out.append((holds(p), deep({'p': P(1, 2), 'e': {'k': 3}})))
    return out


@not_inlined
def given_back(d):
    return d


@not_inlined
def ident(d):
    return id(d)


@not_inlined
def same(d, e):
    return d is e, d['a']


def identity(n):
    out = []
    for i in range(n):
        d = {'a': i}
        r = same(d, d)
        s = same(d, {'a': i})
        a = ident(d)
        e = given_back(d)
        out.append((r, s, a == id(d), e is d, id(e) == a))
    return out


@not_inlined
def look_back(d, k):
    # the caller's frame, which holds d and e
    f = sys._getframe(1)
    e = f.f_locals['e']
    seen = (f.f_locals['d'] is d, f.f_locals['d']['a'], e['a'])
    e['a'] += 1000
    f.f_locals['d']['b'] = k
    return seen


@not_inlined
def look_on(d, k):
    return look_back(d, k)


def frame_reads(n):
    out = []
    for i in range(n):
        e = {'a': i, 'b': 'e'}
        d = {'a': -i, 'b': 'd'}
        r = look_back(d, i)
        out.append((r, e['a'], d))
        r = look_on(d, i + 1)
        out.append((r[1:], e['a'], d['b'], sys._getframe().f_locals['d']))
    return out


DIED = []


class Noisy:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        f = sys._getframe(2)
        d = f.f_locals.get('d')
        DIED.append((self.k, None if d is None else d['a']))


@not_inlined
def drops(d, k):
    v = Noisy(k)
    t = d['a']
    del v
    return t + d['b']


@not_inlined
def collects(d):
    gc.collect()
    return d['a']


def finalisers(n):
    del DIED[:]
    out = []
    for i in range(n):
        d = {'a': i, 'b': 1}
        out.append((drops(d, i), d, collects(d) if i % 3 == 0 else None))
    seen = list(DIED)
    del DIED[:]
    return out, seen


LINES = []


def tracer(frame, event, arg):
    co = frame.f_code
    if co is traced.__code__:
        LINES.append((co.co_name, event, frame.f_lineno - co.co_firstlineno))
    return tracer


@not_inlined
def starts_tracing(d):
    sys._getframe(1).f_trace = tracer
    sys.settrace(tracer)
    d['a'] = 5
    return d['b']


def traced(i):
    d = {'a': i, 'b': 4}
    x = starts_tracing(d)
    y = d['a'] + x
    d['a'] = y
    sys.settrace(None)
    return d


def tracing(n):
    del LINES[:]
    out = [traced(i) for i in range(n)]
    seen = list(LINES)
    del LINES[:]
    return out, seen


@not_inlined
def write_then(d, how, v):
    d['a'] = v
    if how == 0:
        return d['a']
    if how == 1:
        KEPT.append(d)
        return len(KEPT)
    if how == 2:
        raise KeyError(v)
    if how == 3:
        return sorted(d)
    return d


def writes_seen(n):
    del KEPT[:]
    out = []
    for i in range(n):
        for how in range(5):
            d = {'a': i, 'b': how}
            try:
                r = write_then(d, how, i * 10 + how)
            except KeyError as e:
                r = ('raised', e.args[0])
            out.append((d, r if how != 4 else r is d,
                        KEPT[-1] is d if how == 1 else None))
    del KEPT[:]
    return out


@not_inlined
def branchy(d, i):
    if i % 3 == 0:
        d['a'] = i
    elif i % 3 == 1:
        d['b'] = -i
    return d['a'] - d['b']


def writes_branches(n):
    out = []
    for i in range(n):
        d = {'a': 1, 'b': 2}
        out.append((branchy(d, i), d))
    return out


@not_inlined
def kw(**k):
    return k['a'] + k['b']


@not_inlined
def kw_more(x, **k):
    k['a'] += x
    k['c'] = x
    return sorted(k.items()), kw(**k), len(k)


@not_inlined
def kw_keeps(**k):
    KEPT.append(k)
    return locals()['k'] is k


@not_inlined
def kw_passes(**k):
    return getd(k), probes(k)


def kwargs(n):
    del KEPT[:]
    out = []
    for i in range(n):
        out.append((kw(a=i, b=1), kw(b=i, a=2), kw_more(i, a=1, b=2),
                    kw_keeps(a=i), kw_passes(a=i, b=2),
                    kw(a=str(i * 1000), b='x'), kw(a=i * 10 ** 20, b=0.5)))
    out.append([sorted(k.items()) for k in KEPT])
    out.append(len(set(map(id, KEPT))) == len(KEPT))
    del KEPT[:]
    return out


def keyed(n):
    out = []
    for i in range(n):
        xs = [(i * 7) % 5, 3, -i, 2]
        out.append((max(xs, key=lambda v: -v), min(xs, key=abs),
                    max([], default=i), min(xs, key=None)))
    return out


CASES = [
    ('read_only', "[(30,)]", {}),
    ('callee_writes', "[(30,)]", {}),
    ('callee_changes', "[(20,)]", {}),
    ('taken_back', "[(30,)]", {}),
    ('callee_stores', "[(30,)]", {}),
    ('passed_on', "[(30,)]", {}),
    ('raised', "[(20,)]", {}),
    ('nested', "[(20,)]", {}),
    ('identity', "[(20,)]", {}),
    ('frame_reads', "[(10,)]", {}),
    ('finalisers', "[(6,)]", {}),
    ('tracing', "[(5,)]",
     {'leaks': "On 3.11 a traced frame given a dict leaks about one block "
               "a call, with or without the dict crossing the call shared, "
               "depending on the module's name"}),
    ('writes_seen', "[(20,)]", {}),
    ('writes_branches', "[(20,)]", {}),
    ('kwargs', "[(30,)]", {}),
    ('keyed', "[(30,)]", {}),
]
