# Iterating dicts in compiled code: `for k in d`, keys(), values() and
# items() (unpacked, and kept), and d[k] right after the loop gave k, on
# shaped compact dicts (a display of constant keys), table dicts (keys
# known at run time), real dicts (made by C code, and an instance's
# __dict__, a split table on most versions); the dict changed while
# iterated (sizes and keys changed, a value replaced, which is allowed),
# subclasses with their own __iter__, keys() and items(), the same dict
# iterated inside its own loop, a generator paused mid-loop, views passed
# elsewhere, a dict made real by C code mid-loop, and a frame handed to
# ceval mid-loop.
import sys


def _through(d):
    for _ in range(1):
        pass
    return d


def _real(keys, values):
    # made by C code: a real dict
    d = dict.fromkeys(keys)
    d.update(zip(keys, values))
    return d


class Obj:
    def __init__(self, i):
        self.a = i
        self.b = str(i)
        self.c = i * 2


def _forms(i):
    """the same keys and values in each form"""
    shaped = {'a': i, 'b': str(i), 'c': i * 2.5, 'd': None}
    table = {}
    for k, v in (('a', i), ('b', str(i)), ('c', i * 2.5), ('d', None)):
        table[k] = v
    real = _real(['a', 'b', 'c', 'd'], [i, str(i), i * 2.5, None])
    return shaped, _through({'x': i, 'y': i + 1}), table, real


def keys_values_items(n):
    out = []
    for i in range(n):
        for d in _forms(i):
            ks = []
            for k in d:
                ks.append((k, d[k]))
            vs = []
            for v in d.values():
                vs.append(v)
            its = []
            for k, v in d.items():
                its.append((k, v, d[k]))
            kept = []
            for kv in d.items():
                kept.append(kv)
            out.append((ks, vs, its, kept, [k for k in d.keys()],
                        list(d), len(d)))
    return out


def display_iterated(n):
    out = []
    for i in range(n):
        t = 0
        for k in {'p': i, 'q': i + 1, 'r': i + 2}:
            t += len(k)
        for k, v in {'p': i, 'q': 'x' * i}.items():
            out.append((k, v))
        for v in {'p': i, 1: 2.0}.values():
            out.append(v)
        out.append(t)
    return out


def instance_dict(n):
    out = []
    for i in range(n):
        o = Obj(i)
        d = o.__dict__
        for k in d:
            out.append((k, d[k]))
        for k, v in o.__dict__.items():
            out.append((k, v))
        o2 = Obj(i + 1)
        o2.z = 1
        delattr(o2, 'a')
        for k in o2.__dict__:
            out.append((k, o2.__dict__[k]))
    return out


def other_keys(n):
    # int and mixed keys, an equal key that isn't the entry's own
    out = []
    for i in range(n):
        for d in (_real([1, 2, 3], ['x', 'y', 'z']),
                  _real([1, 'a', (2, 3), 4.5], [1, 2, 3, 4]),
                  {1: 'x', 2: 'y'}):
            for k in d:
                out.append((k, d[k]))
        d = _real(['ab', 'cd'], [1, 2])
        for k in d:
            out.append(d[k[0] + k[1]])
    return out


class StrKey(str):
    log = []

    def __hash__(self):
        StrKey.log.append(('hash', str(self)))
        return str.__hash__(self)

    def __eq__(self, other):
        StrKey.log.append(('eq', str(self)))
        return str.__eq__(self, other)


def python_hash_keys(n):
    # a key whose hash is Python's: d[k] still hashes it
    out = []
    for i in range(n):
        StrKey.log.clear()
        a, b = StrKey('a'), StrKey('b')
        for d in (_real([a, b], [1, 2]),):
            for k in d:
                out.append(d[k])
            for k, v in d.items():
                out.append((v, d[k]))
        out.append(list(StrKey.log))
    return out


class Colliding:
    # hashes as 'key' does: CPython's lookup of 'key' may compare it
    log = []

    def __init__(self, key):
        self.key = key

    def __hash__(self):
        return hash(self.key)

    def __eq__(self, other):
        Colliding.log.append(('eq', other))
        return False


def colliding_keys(n):
    # d[k] of an int or str key whose lookup meets an equal hash first
    out = []
    for i in range(n):
        Colliding.log.clear()
        for keys in ([Colliding(1), 1, 2], [Colliding('s'), 's', 't']):
            d = _real(keys, [i, i + 1, i + 2])
            for k in d:
                out.append(d[k])
            for k, v in d.items():
                out.append((v, d[k]))
        d = _real(['a', 'b'], [i, i + 1])
        for k in d:
            # a key of another type, gone again before the next step
            c = Colliding('a')
            d[c] = 0
            del d[c]
            out.append(d[k])
        out.append(list(Colliding.log))
    return out


def unstepped(n):
    # d[k] while an iterator of d not yet stepped is on the stack
    out = []
    for i in range(n):
        for d in _forms(i):
            ks = list(d)
            for k in ks:
                out.append((list(iter(d)), d[k]))
                out.append((len(d), next(iter(d)), d[k]))
    return out


def size_changed(n):
    out = []
    for i in range(n):
        for d in _forms(i):
            try:
                for k in d:
                    d[k + 'z'] = 0
            except RuntimeError as e:
                out.append((str(e), sorted(d, key=str)))
        for d in _forms(i):
            try:
                for k, v in d.items():
                    del d[k]
            except RuntimeError as e:
                out.append((str(e), list(d)))
    return out


def keys_changed(n):
    # a key deleted and another added: the size is the same
    out = []
    for i in range(n):
        for d in _forms(i):
            seen = []
            try:
                for k in d:
                    seen.append(k)
                    if k == 'b' or k == 'x':
                        del d[k]
                        d[k + str(i)] = 1
            except RuntimeError as e:
                out.append(str(e))
            out.append((seen, list(d)))
        for d in _forms(i):
            seen = []
            try:
                for k in d:
                    seen.append(k)
                    del d[k]
                    d[k] = 2
            except RuntimeError as e:
                out.append(str(e))
            out.append((seen, list(d.items())))
    return out


def value_changed(n):
    out = []
    for i in range(n):
        for d in _forms(i):
            for k in d:
                d[k] = (k, i)
                out.append(d[k])
            for k, v in d.items():
                d[k] = v[0]
                out.append((v, d[k]))
            for v in d.values():
                out.append(v)
    return out


def key_gone(n):
    # d[k] after the loop's entry was deleted
    out = []
    for i in range(n):
        for d in _forms(i):
            for k in d:
                v = d[k]
                del d[k]
                try:
                    out.append(d[k])
                except KeyError as e:
                    out.append(('KeyError', e.args, v))
                break
    return out


class OwnIter(dict):
    def __iter__(self):
        return iter(sorted(dict.keys(self), reverse=True))

    def keys(self):
        return ['k']

    def items(self):
        return [('i', 1)]

    def values(self):
        return ['v']


class Plain(dict):
    pass


def subclasses(n):
    out = []
    for i in range(n):
        d = OwnIter(a=i, b=i + 1)
        for k in d:
            out.append((k, d[k]))
        out.append((list(d.keys()), list(d.items()), list(d.values())))
        for k, v in d.items():
            out.append((k, v))
        p = Plain(a=i, b=i + 1)
        for k in p:
            out.append((k, p[k]))
        for k, v in p.items():
            out.append((k, v))
        out.append((list(p.keys()), list(p.values())))
    return out


def nested_same(n):
    out = []
    for i in range(n):
        for d in _forms(i):
            for a in d:
                for b in d:
                    out.append((a, b, d[a], d[b]))
            for a, x in d.items():
                for b in d.values():
                    out.append((a, x, b, d[a]))
    return out


def _gen_items(d):
    for k, v in d.items():
        yield k, v, d[k]


def _gen_keys(d):
    for k in d:
        yield k


def gen_paused(n):
    out = []
    for i in range(n):
        for d in _forms(i):
            g = _gen_items(d)
            out.append(next(g))
            out.append(list(g))
            g = _gen_keys(d)
            out.append(next(g))
            d['new'] = 1
            try:
                out.append(next(g))
            except RuntimeError as e:
                out.append(str(e))
            g = _gen_keys(d)
            out.append(next(g))
            d['new'] = 2
            out.append(list(g))
    return out


def _uses_view(v):
    return (len(v), list(v), 'a' in v)


def views_passed(n):
    out = []
    for i in range(n):
        for d in _forms(i):
            ks, vs, its = d.keys(), d.values(), d.items()
            out.append((_uses_view(ks), _uses_view(its), list(vs)))
            out.append((sorted(map(str, ks)), len(vs), ('a', i) in its))
            out.append((ks == {'a', 'b', 'c', 'd'}, type(ks).__name__,
                        type(iter(vs)).__name__))
            for k in ks:
                out.append(k)
            for k, v in its:
                out.append(v)
            d['added'] = 0
            out.append((list(ks), list(vs)))
    return out


def made_real_mid_loop(n):
    out = []
    for i in range(n):
        for d in _forms(i):
            for k in d:
                v = d[k]
                if k == 'b' or k == 'y':
                    # C code reads the dict: it is made real
                    out.append('{}'.format(d))
                out.append((k, v, d[k]))
            for k, v in d.items():
                if k == 'a' or k == 'x':
                    out.append('{}'.format(d))
                out.append((k, v, d[k]))
    return out


def _start(tracer):
    sys._getframe(1).f_trace = tracer
    sys.settrace(tracer)


def _tracer(frame, event, arg):
    return _tracer


def handed_off(n):
    out = []
    for i in range(n):
        for d in _forms(i):
            try:
                for k, v in d.items():
                    if k == 'b' or k == 'y':
                        _start(_tracer)
                    out.append((k, v, d[k]))
                for k in d:
                    out.append(d[k])
            finally:
                sys.settrace(None)
    return out


CASES = [
    ('keys_values_items', [(5,)], {}),
    ('display_iterated', [(5,)], {}),
    ('instance_dict', [(5,)], {}),
    ('other_keys', [(5,)], {}),
    ('python_hash_keys', [(4,)], {}),
    ('colliding_keys', [(4,)], {}),
    ('unstepped', [(4,)], {}),
    ('size_changed', [(4,)], {}),
    ('keys_changed', [(4,)], {}),
    ('value_changed', [(4,)], {}),
    ('key_gone', [(4,)], {}),
    ('subclasses', [(4,)], {}),
    ('nested_same', [(3,)], {}),
    ('gen_paused', [(4,)], {}),
    ('views_passed', [(4,)], {}),
    ('made_real_mid_loop', [(4,)], {}),
    ('handed_off', [(3,)], {}),
]
