# Dicts given exact str keys at run time, kept in the shared-keys form
# (compact.h:le_dict_keys_t): one keys object for each chain of keys a
# site's dicts are built along, with branches where they part, values in
# formats that only widen, and the table form taken past a cap, on a
# delete, or for any other key. What each sees must be CPython's: order,
# lookups, errors, iteration while changing, the real dict C code gets,
# ids, weakrefs, the collector, generators, hand-offs and threads.
import gc
import json
import pickle
import sys
import weakref
from not_inlined import not_inlined

NAMES = ['id', 'name', 'email', 'age', 'city', 'country', 'zip', 'phone',
         'score', 'flag']


def fresh(s):
    """an equal str that is a new object, as a parser makes"""
    return ''.join([s[:1], s[1:]]) if len(s) > 1 else s + ''


def json_like(n):
    out = []
    for i in range(n):
        d = {}
        for j, name in enumerate(NAMES):
            d[fresh(name)] = i * 10 + j
        out.append((d['age'] + d['score'], len(d), 'zip' in d, 'nope' in d,
                    d.get('id'), d.get('nope', -1), list(d)[-1]))
        out.append(d)
    return out


def _object(pairs):
    d = {}
    for k, v in pairs:
        d[k] = v
    return d


def parsed(n):
    # json's own pattern: one site, a document's objects of a few shapes
    out = []
    for i in range(n):
        doc = []
        for j in range(6):
            pairs = [(fresh('id'), j), (fresh('name'), 'n%d' % j)]
            if j % 2:
                pairs.append((fresh('tags'), [j, 'x']))
            if j % 3 == 0:
                pairs.append((fresh('size'), j * 1.5))
            pairs.append((fresh('ok'), j % 2 == 0))
            doc.append(_object(pairs))
        out.append(doc)
        out.append(json.dumps(doc))
    return out


def branching(n):
    # chains that part at each place, and back again
    out = []
    orders = [NAMES, NAMES[::-1], NAMES[:3] + NAMES[5:], NAMES[:5],
              ['id', 'zz', 'name'], ['name', 'id']]
    for i in range(n):
        for order in orders:
            d = {}
            for k in order:
                d[fresh(k)] = len(k) + i
            out.append((list(d.items()), d.get('id'), d.get('name'),
                        'zz' in d, len(d)))
    return out


def replace(n):
    out = []
    for i in range(n):
        d = {}
        for k in NAMES[:4]:
            d[fresh(k)] = i
        d[fresh('name')] = 'again'
        d[fresh('id')] = None
        d['age'] = [i]
        out.append((d, list(d.values())))
    return out


def widening(n):
    # each entry's format widens: int, float, object; a raw value then a
    # str; None then a link; True then False
    out = []
    vals = [1, 2.5, 'str', None, True, False, 10 ** 30, float('nan'), (1, 2),
            [3], -7, 0.0]

    class P:
        def __init__(self, x):
            self.x = x

        def __repr__(self):
            return 'P(%r)' % self.x
    for i in range(n):
        for j, v in enumerate(vals):
            d = {}
            d[fresh('a')] = v
            d[fresh('b')] = P(j) if j % 2 else None
            d[fresh('c')] = i
            d[fresh('d')] = i * 0.5
            r = d['a']
            out.append((repr(d), r is v if v is None or isinstance(v, bool)
                        else type(r).__name__, d['b'], d['c'] + 1,
                        d['d'] * 2))
    return out


def nan_value(n):
    out = []
    nan = float('nan')
    for i in range(n):
        d = {}
        d[fresh('x')] = nan
        out.append((d['x'] is nan, nan in d.values(), list(d.values())[0] is nan))
    return out


def deletes(n):
    # a delete, pop, popitem or clear moves the dict to the table form
    out = []
    for i in range(n):
        d = {}
        for k in NAMES:
            d[fresh(k)] = i
        a = id(d)
        del d['email']
        out.append((list(d), id(d) == a))
        out.append((d.pop('zip'), d.pop('nope', 'dflt'), d.popitem(), len(d)))
        d['email'] = 'back'
        out.append(list(d.items()))
        e = {}
        e[fresh('x')] = 1
        e.clear()
        e[fresh('y')] = 2
        out.append(e)
        try:
            del e['x']
        except KeyError as err:
            out.append(('KeyError', err.args))
        try:
            e['nope']
        except KeyError as err:
            out.append(('KeyError', err.args))
    return out


def mutated_while_iterated(n):
    out = []
    for i in range(n):
        d = {}
        for k in NAMES[:4]:
            d[fresh(k)] = i
        try:
            for k in d:
                d[k + '!'] = 1
        except RuntimeError as e:
            out.append(str(e))
        try:
            for k in d:
                if k == 'id':
                    del d['name']
        except RuntimeError as e:
            out.append(str(e))
        seen = []
        for k, v in d.items():
            d[k] = v      # a replace keeps the size
            seen.append(k)
        out.append((seen, len(d)))
    return out


class S(str):
    pass


class H(str):
    def __hash__(self):
        return hash(str(self))

    def __eq__(self, other):
        return str.__eq__(self, other)


def other_keys(n):
    # str subclasses and other keys take the table form
    out = []
    for i in range(n):
        d = {}
        d[fresh('a')] = 1
        d[S('b')] = 2
        d[fresh('c')] = 3
        out.append((list(d), type(list(d)[1]).__name__, d['b'], d[S('a')]))
        e = {}
        e[fresh('a')] = 1
        e[1] = 'one'
        e[(1, 2)] = 't'
        out.append((list(e.items()), e.get('a'), e.get(1)))
        f = {}
        f[fresh('a')] = 1
        out.append((f.get(H('a')), H('a') in f, f.get(S('a')), 1 in f,
                    f.get(1.5, 'x')))
    return out


def equal_hashes(n):
    # an int of a str key's hash, and a str subclass of the same hash
    out = []
    for i in range(n):
        d = {}
        k = fresh('key%d' % (i % 3))
        d[k] = 'str'
        d[fresh('other')] = 'o'
        h = hash(k)
        out.append((h in d, d.get(h), d.get(H(k)), H(k) in d))
        d[h] = 'int'
        out.append((d[k], d[h], len(d), list(d.values())))
    return out


@not_inlined
def _update(a, b):
    a.update(b)
    return a


def made_real(n):
    # C code reading one: the dict it gets is CPython's, in its order
    out = []
    for i in range(n):
        d = {}
        for k in NAMES:
            d[fresh(k)] = i if k != 'name' else 'n%d' % i
        d[fresh('f')] = 1.5
        d[fresh('none')] = None
        out.append(json.dumps(d))
        out.append(pickle.loads(pickle.dumps(d)))
        out.append(_update({'first': 0}, d))
        e = {}
        e[fresh('x')] = i
        out.append((dict(e), {**e, 'y': 2}, e.copy(), repr(e), str(e),
                    e == {'x': i}, e != {'x': i + 1}, sys.getsizeof(dict(d))))
        g = {}
        g.update(d)
        out.append(list(g))
    return out


def ids(n):
    # one id through each move: a branch, a wider format, the table form
    out = []
    for i in range(n):
        d = {}
        d[fresh('a')] = 1
        a = id(d)
        d[fresh('b')] = 2
        d[fresh('z%d' % (i % 2))] = 3
        b = id(d)
        d['a'] = 'wider'
        c = id(d)
        d[5] = 'table'
        e = id(d)
        del d['b']
        out.append((a == b == c == e == id(d), d))
    return out


class Obj:
    pass


def weak_values(n):
    out = []
    log = []
    for i in range(n):
        d = {}
        a, b = Obj(), Obj()
        d[fresh('a')] = a
        d[fresh('b')] = b
        ra = weakref.ref(a, lambda r: log.append('a'))
        rb = weakref.ref(b, lambda r: log.append('b'))
        a = b = None
        out.append((ra() is d['a'], rb() is not None))
        d = None
        out.append((ra(), rb(), list(log)))
        log.clear()
    return out


def cycles(n):
    out = []
    for i in range(n):
        d = {}
        d[fresh('self')] = d
        o = Obj()
        o.d = d
        d[fresh('o')] = o
        d[fresh('n')] = i
        r = weakref.ref(o)
        out.append((d['self'] is d, d['o'].d is d, len(d)))
        d = o = None
        gc.collect()
        out.append(r() is None)
    return out


def _gen(n):
    d = {}
    for k in NAMES[:n]:
        d[fresh(k)] = len(k)
        yield len(d)
    yield d


def generator(n):
    out = []
    for i in range(n):
        g = _gen(4)
        out.append((next(g), next(g)))
        out.append(list(g))
    return out


@not_inlined
def _look(frame_depth):
    return dict(sys._getframe(frame_depth).f_locals.get('d', {}))


def hand_off(n):
    # a frame read mid-build
    out = []
    for i in range(n):
        d = {}
        d[fresh('a')] = i
        out.append(_look(1))
        d[fresh('b')] = 2.5
        out.append(sorted(sys._getframe(0).f_locals))
        d[fresh('c')] = None
        out.append(d)
    return out


def caps(n):
    # a map-like site: its root's keys run out, and it makes table dicts
    out = []
    for i in range(n):
        counts = {}
        for w in range(1100 + i):
            k = 'w%d' % (w % 1080)
            counts[k] = counts.get(k, 0) + 1
        out.append((len(counts), counts['w3'], list(counts)[-3:]))
    return out


def many_branches(n):
    # more branches at one place than are kept
    out = []
    for i in range(n):
        for j in range(70):
            d = {}
            d[fresh('first')] = 0
            d[fresh('b%d' % j)] = j
            d[fresh('last')] = i
            out.append((list(d), d['last']))
    return out


def many_shapes(n):
    # records of forty key sets after a common start, some with a nested
    # dict of its own keys: a tree of branches, each found again by key
    words = ['user', 'item', 'price', 'qty', 'sku', 'url', 'ref', 'agent',
             'ip', 'code', 'msg', 'level', 'host', 'path', 'ms', 'bytes']
    out = []
    for i in range(n):
        for r in range(120):
            t = (r * 7) % 40
            d = {}
            mine = [fresh('type'), fresh('id')]
            for k in mine:
                d[k] = t if k == 'type' else r
            for j in range(2 + t % 5):
                d[fresh(words[(t * 3 + j * 5) % len(words)])] = (
                    r if j % 3 == 0 else r * 0.5 if j % 3 == 1 else 's%d' % r)
            if t % 4 == 0:
                m = {}
                for j in range(3):
                    m[fresh(words[(t + r + j * 7) % len(words)])] = j
                d[fresh('meta')] = m
            out.append((list(d.items()), d['type'], d.get('meta'),
                        'qty' in d, len(d), list(d)[0] is mine[0]))
    return out


def threads(n):
    import threading
    out = []
    old = sys.getswitchinterval()
    sys.setswitchinterval(1e-5)

    def build(m, res):
        for i in range(m):
            d = {}
            for k in NAMES:
                d[fresh(k)] = i
            if i % 7 == 0:
                d[fresh('extra%d' % (i % 3))] = 1
            res.append(list(d.items()))
    try:
        res = [[] for _ in range(3)]
        ts = [threading.Thread(target=build, args=(n, r)) for r in res]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
    finally:
        sys.setswitchinterval(old)
    for r in res:
        out.append(r)
    return out


def iterated(n):
    # stepping a shared dict: keys, values, items, d[k] of the key just
    # stepped, values of every format, a form change mid-loop
    out = []
    for i in range(n):
        d = {}
        for j, k in enumerate(NAMES):
            d[fresh(k)] = [j, j * 0.5, None, True, 'v%d' % j][j % 5]
        t = []
        for k in d:
            t.append((k, d[k]))
        out.append(t)
        out.append((list(d.keys()), list(d.values()), list(d.items())))
        out.append([v for v in d.values()])
        out.append([(k, v) for k, v in d.items()])
        t = []
        for k in d:
            d[k] = 2.5     # a wider format as it steps
            t.append(d[k])
        out.append(t)
        t = []
        for k in d:
            t.append(d.get(k))
            if k == 'age':
                d[k] = None
        out.append((t, d))
        e = {}
        e[fresh('a')] = 1
        e[fresh('b')] = 2
        it = iter(e)
        out.append(next(it))
        e[fresh('a')] = 'same size'
        out.append((list(it), e))
        try:
            for k in e:
                e[1] = 'table'
        except RuntimeError as err:
            out.append(str(err))
        out.append(list(e.items()))
    return out


def iterated_shaped_to_shared(n):
    # a display dict stepped, given a run-time key mid-loop at the same size
    out = []
    for i in range(n):
        d = {'id': i, 'name': 'x'}
        t = []
        for k in d:
            d[fresh(k)] = d[k]
            t.append((k, d[k]))
        out.append((t, d))
    return out


class Hk:
    # a key whose hash and == are Python's
    def __init__(self, x):
        self.x = x

    def __hash__(self):
        CALLS.append(('hash', self.x))
        return hash(self.x)

    def __eq__(self, other):
        CALLS.append(('eq', self.x))
        return isinstance(other, Hk) and other.x == self.x

    def __repr__(self):
        return 'Hk(%r)' % self.x


CALLS = []


class Raises:
    def __iter__(self):
        raise TypeError('mine')


def built(n):
    # dict(zip(...)), dict(pairs), dict(d), dict(**d), dict(a=...), and
    # comprehensions: the shared form where their keys are exact str
    out = []
    desc = tuple((fresh(c), None) for c in NAMES)
    for i in range(n):
        row = tuple(range(i, i + len(NAMES)))
        d = dict(zip(NAMES, row))
        out.append((d['age'] + d['score'], list(d.items()), 'zip' in d))
        e = {col[0]: row[j] for j, col in enumerate(desc)}
        out.append((e['age'], e == d, list(e)))
        out.append({k: v for k, v in zip(NAMES, row) if v % 2})
        out.append({k * 2: v for k, v in d.items()})
        out.append(dict([('a', 1), ('b', i), ('a', 3)]))
        out.append(dict((('x', i), ['y', 2.5], 'zw', iter('uv'))))
        out.append(dict(dict(zip(NAMES, row))))
        out.append(dict({1: 2, 'a': 3}))
        out.append((dict(d) == d, dict(d) is d, list(dict(**d))))
        out.append(dict(a=1, b=i, c=None))
        out.append(dict([(1, 2), ('a', 3)]))
        out.append({i: str(i) for i in range(3)})
        f = dict(zip(NAMES, row))
        f[fresh('extra')] = [i]
        del f['id']
        out.append(f)
    return out


def built_other_keys(n):
    out = []
    for i in range(n):
        del CALLS[:]
        d = dict([('a', 1), (Hk(1), 2), ('c', 3), (Hk(1), 4)])
        out.append((d, list(CALLS)))
        del CALLS[:]
        e = {Hk(j % 2): j for j in range(3)}
        out.append((e, list(CALLS)))
        out.append(dict(zip([1, 'b', (2,)], 'xyz')))
    return out


def built_errors(n):
    out = []
    for i in range(n):
        for bad in ([1], [('a', 1, 2)], [('a', 1), 'abc'], [('a', 1), Raises()],
                    [('a', 1), 7], [('a', 1), [1, 2, 3]], 5, [(['l'], 1)],
                    {1: 2}.items()):
            try:
                out.append(dict(bad))
            except (TypeError, ValueError) as e:
                out.append((type(e).__name__, str(e),
                            getattr(e, '__notes__', None),
                            repr(e.__context__)))
    return out


def built_ids_and_gc(n):
    out = []
    for i in range(n):
        o = Obj()
        d = dict(zip(['a', 'b'], [o, i]))
        r = weakref.ref(o)
        o = None
        a = id(d)
        d['c'] = d
        out.append((r() is d['a'], id(d) == a, len(d)))
        d = None
        gc.collect()
        out.append(r() is None)
        out.append(json.dumps(dict(zip(NAMES, range(10)))))
    return out


def escaping_site(n):
    # a site whose dicts C code reads makes real dicts after a while; one
    # beside it whose dicts stay compact goes on; both CPython's to see
    out = []
    for i in range(n):
        d = {k: i for k in NAMES}
        out.append(json.dumps(d))
        a = id(d)
        d[fresh('later')] = [i]
        out.append((id(d) == a, list(d)[-2:], len(d)))
        e = {}
        for k in NAMES[:3]:
            e[fresh(k)] = i
        out.append((e['id'], list(e.items())))
        f = {}
        f[fresh('x')] = i
        out.append(pickle.loads(pickle.dumps(f)))
        out.append(dict(**f))
    return out


CASES = [
    ('json_like', [(5,)], {}),
    ('parsed', [(3,)], {}),
    ('branching', [(3,)], {}),
    ('replace', [(3,)], {}),
    ('widening', [(3,)], {}),
    ('nan_value', [(3,)], {}),
    ('deletes', [(3,)], {}),
    ('mutated_while_iterated', [(3,)], {}),
    ('other_keys', [(3,)], {}),
    ('equal_hashes', [(4,)], {}),
    ('made_real', [(3,)], {}),
    ('ids', [(4,)], {}),
    ('weak_values', [(3,)], {}),
    ('cycles', [(3,)], {}),
    ('generator', [(3,)], {}),
    ('hand_off', [(3,)], {}),
    ('iterated', [(3,)], {}),
    ('iterated_shaped_to_shared', [(3,)], {}),
    ('built', [(3,)], {}),
    ('built_other_keys', [(2,)], {}),
    ('built_errors', [(2,)], {}),
    ('built_ids_and_gc', [(2,)], {}),
    ('escaping_site', [(80,)], {}),
    ('caps', [(2,)], {}),
    ('many_branches', [(2,)], {}),
    ('many_shapes', [(3,)], {}),
    ('threads', [(30,)],
     {'objects': 'threads make their own objects',
      'leaks': 'compiles as threads switch at a 10 us interval'}),
]
