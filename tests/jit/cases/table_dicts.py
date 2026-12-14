# Dicts whose keys are known only at run time, kept as a block holding a
# hash table laid out as CPython's: stores, reads, 'in', get, setdefault,
# pop, del, len and iteration on it, keys whose class has its own __hash__
# and __eq__ hashed and compared at the points CPython's probe does, and
# the real dict anything outside compiled code finds sized and ordered as
# CPython's.
import sys


class Key:
    log = []

    def __init__(self, name, h):
        self.name = name
        self.h = h

    def __hash__(self):
        Key.log.append(('hash', self.name))
        return self.h

    def __eq__(self, other):
        Key.log.append(('eq', self.name, getattr(other, 'name', other)))
        return isinstance(other, Key) and self.name == other.name

    def __repr__(self):
        return 'Key(%r)' % (self.name,)


class Raises:
    def __init__(self, where):
        self.where = where

    def __hash__(self):
        if self.where == 'hash':
            raise ValueError('in hash')
        if self.where == 'type':
            raise TypeError('not hashable here')
        return 7

    def __eq__(self, other):
        if self.where == 'eq':
            raise ValueError('in eq')
        return False


def _through(d):
    for _ in range(1):
        pass
    return d


def run_time_keys(n):
    out = []
    for i in range(n):
        d = {}
        d[i] = i * 2
        d['s%d' % i] = 'str'
        d[i + 0.5] = None
        d[(i, 'k')] = [i]
        out.append((d[i], d['s%d' % i], d.get(i + 0.5, 'dflt'), d.get(-1),
                    d.get(-1, 'dflt'), i in d, -1 in d, len(d)))
        d[i] = 'replaced'
        out.append((list(d), list(d.values()), list(d.items())))
        del d['s%d' % i]
        out.append((d.pop(i), d.pop(-1, 'none'), d.setdefault('n', []),
                    d.setdefault((i, 'k'), 'kept'), len(d), d))
        try:
            d[-1]
        except KeyError as e:
            out.append(('KeyError', e.args))
        try:
            del d[-1]
        except KeyError as e:
            out.append(('KeyError', e.args))
        try:
            d.pop((-1,))
        except KeyError as e:
            out.append(('KeyError', e.args))
    return out


def grows_and_shrinks(n):
    # resizes, dummies reused, and the real dict CPython's size
    out = []
    for i in range(n):
        d = {}
        for k in range(i, i + 40):
            d[k] = k
            if k % 3 == 0:
                del d[k]
        for k in range(i, i + 20):
            d.pop(k, None)
        for k in range(i, i + 10):
            d[k] = 'back'
        out.append((len(d), list(d), sys.getsizeof(d)))
        e = {}
        for k in ('a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'):
            e[k + str(i)] = k
        e[i] = 'not a str'
        out.append((list(e.items()), sys.getsizeof(e)))
    return out


def displays(n):
    out = []
    for i in range(n):
        a, b, c = i, 'b%d' % i, (i,)
        d = {a: 1, b: 2, c: 3, a: 4}
        out.append((d, len(d), d[a], d.get(c)))
        e = {a: x for x in range(3)}
        out.append(e)
    return out


def display_hashed_once(n):
    # a later key's types found while compiling the display: an earlier
    # key's __hash__ still runs once
    out = []
    for i in range(n):
        Key.log.clear()
        x = _through(i if i % 2 else 'x')
        d = {Key('a', 1): 1, (x, i): 2, Key('b', 2): 3, (i, x): 4}
        out.append((len(d), list(Key.log)))
    return out


def iteration(n):
    out = []
    for i in range(n):
        d = {}
        for k in range(i, i + 6):
            d[str(k)] = k
        del d[str(i + 2)]
        ks = []
        for k in d:
            ks.append(k)
        vs = [v for v in d.values()]
        its = []
        for k, v in d.items():
            its.append((k, v))
        out.append((ks, vs, its, list(d.keys()), sorted(d)))
        it = iter(d)
        out.append((next(it), list(it), list(it)))
    return out


def changed_while_iterated(n):
    out = []
    for i in range(n):
        d = {}
        for k in range(i, i + 4):
            d[k] = k
        try:
            for k in d:
                d[k + 100] = 0
        except RuntimeError as e:
            out.append(str(e))
        d = _through({i: 1, i + 1: 2})
        try:
            for k in d:
                del d[k]
        except RuntimeError as e:
            out.append(str(e))
        d = {}
        d[i] = 1
        d[i + 1] = 2
        try:
            for k in d:
                del d[k]
                d[k + 10] = 0
        except RuntimeError as e:
            out.append(str(e))
        out.append(d)
    return out


def python_hash_keys(n):
    out = []
    for i in range(n):
        Key.log.clear()
        a, a2, b, c = Key('a', 1), Key('a', 1), Key('b', 1), Key('c', 2)
        d = {}
        d[a] = 'A'
        d[b] = 'B'
        d[c] = 'C'
        out.append((d[a2], d.get(b), a2 in d, Key('z', 1) in d, len(d)))
        d[a2] = 'A2'
        out.append((d.pop(b), d.setdefault(Key('b', 1), 'b again'),
                    list(d.values())))
        del d[a2]
        out.append((list(d.keys()), list(Key.log)))
    return out


def python_hash_compact(n):
    # the dict held by another frame between operations
    out = []
    for i in range(n):
        Key.log.clear()
        d = _through({})
        for name in 'abcab':
            d[Key(name, ord(name) & 1)] = name
        d = _through(d)
        out.append((d.get(Key('a', 1)), Key('b', 0) in d, len(d),
                    list(Key.log)))
    return out


def errors_in_keys(n):
    out = []
    for i in range(n):
        d = {}
        d[i] = 1
        d[Raises('no')] = 2
        for where in ('hash', 'type', 'eq'):
            k = Raises(where)
            for op in (d.get, d.__getitem__, d.__contains__, d.pop):
                try:
                    out.append(op(k))
                except (ValueError, TypeError) as e:
                    out.append((type(e).__name__, str(e)))
                except KeyError as e:
                    out.append(('KeyError', type(e.args[0]).__name__))
            try:
                d[k] = 3
            except (ValueError, TypeError) as e:
                out.append((type(e).__name__, str(e)))
        try:
            d[[i]] = 1
        except TypeError as e:
            out.append(('TypeError', str(e)))
        try:
            d.get({})
        except TypeError as e:
            out.append(('TypeError', str(e)))
        out.append(len(d))
    return out


class Mutates:
    def __init__(self, d, h):
        self.d = d
        self.h = h

    def __hash__(self):
        return self.h

    def __eq__(self, other):
        # CPython starts its probe again when the dict changed
        self.d.clear()
        self.d[self] = 'again'
        return False


def mutated_in_eq(n):
    out = []
    for i in range(n):
        d = {}
        m = Mutates(d, 5)
        d[Mutates(d, 5)] = 'first'
        try:
            out.append(d.get(m, 'missing'))
        except RuntimeError as e:
            out.append(str(e))
        out.append(len(d))
    return out


def empty_pop(n):
    # an empty dict's pop hashes nothing
    out = []
    for i in range(n):
        Key.log.clear()
        d = {}
        out.append(d.pop(Key('a', 1), 'dflt'))
        try:
            d.pop(Key('b', 1))
        except KeyError as e:
            out.append(('KeyError', e.args))
        d[i] = i
        del d[i]
        out.append((d.pop(Key('c', 1), 'dflt'), list(Key.log)))
    return out


def _keep(x):
    return x


def holes(n):
    # deleted entries keep their places in the real dict: its size, and an
    # iterator's place, are CPython's
    out = []
    for i in range(n):
        d = {}
        for k in range(i, i + 30):
            d[k] = k
        for k in range(i, i + 25):
            del d[k]
        it = iter(d)
        out.append((next(it), sys.getsizeof(d)))
        it = _keep(it)
        out.append(list(it))
        s = {}
        for k in range(i, i + 30):
            s['k%d' % k] = k
        for k in range(i, i + 25):
            del s['k%d' % k]
        vs = iter(s.values())
        out.append((next(vs), sys.getsizeof(s)))
        out.append(list(_keep(vs)))
        s[i] = 'not a str'
        out.append((list(s.items()), sys.getsizeof(s)))
    return out


class _Meddler:
    # a value whose + changes its dict between the get and the store
    def __init__(self, d, how):
        self.d = d
        self.how = how

    def __add__(self, other):
        if self.how == 0:
            del self.d['b']
        elif self.how == 1:
            self.d.clear()
        elif self.how == 2:
            for j in range(20):
                self.d['m%d' % j] = j
        else:
            del self.d['b']
            self.d['b'] = 'back'
        return other


def fused_get_store(n):
    # d[k] = d.get(k, x) + y: keys equal but not the same object, and a +
    # that changes the dict in between
    words = ''.join('w%d ' % (i % 7) for i in range(40)).split()
    out = []
    for i in range(n):
        d = {}
        for w in words:
            d[w] = d.get(w, 0) + 1
        for w in words[:9]:
            d[w] = d[w] + 10
        out.append(list(d.items()))
        for how in range(4):
            e = {}
            e['a'] = 1
            e['b'] = _Meddler(e, how)
            e['c'] = 3
            for k in 'ab' + 'c':
                e[k] = e.get(k, 0) + 1
            out.append(list(e.items()))
    return out


def tuple_keys(n):
    # tuples stored as keys, compared with == to a looked-up tuple
    out = []
    for i in range(n):
        depth = 0
        seen = {}
        for kind, name in [(1, 'a'), (1, 'b'), (2, 'b'), (2, 'a'), (2, 'c')]:
            if kind == 1:
                seen[(depth, name)] = i
                depth += 1
            else:
                depth -= 1
                out.append((depth, name) in seen)
    return out


CASES = [
    ('tuple_keys', [(30,)], {}),
    ('fused_get_store', [(5,)], {}),
    ('holes', [(4,)], {}),
    ('run_time_keys', [(6,)], {}),
    ('grows_and_shrinks', [(4,)], {}),
    ('displays', [(4,)], {}),
    ('display_hashed_once', [(4,)], {}),
    ('iteration', [(5,)], {}),
    ('changed_while_iterated', [(4,)], {}),
    ('python_hash_keys', [(5,)], {}),
    ('python_hash_compact', [(5,)], {}),
    ('errors_in_keys', [(4,)], {}),
    ('mutated_in_eq', [(4,)], {}),
    ('empty_pop', [(4,)], {}),
]
