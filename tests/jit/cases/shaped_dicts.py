# Dict displays whose keys are exact str or int constants, made virtually:
# constant-key reads, stores, 'in', get and setdefault while compiling,
# and anything else on the real dict made with CPython's table and order.
# Where it is stored or passed between compiled frames, it goes compact,
# a block of its values; whatever reaches it from outside compiled code
# finds the dict CPython would have made.
import gc, sys


def record(n):
    out = 0
    for i in range(n):
        d = {'x': i, 'y': i + 1}
        out += d['x'] * d['y'] + len(d)
    return out


def const_key_map(n):
    out = []
    for i in range(n):
        d = {'a': i, 'b': 'two', 'c': None, 'd': i * 2.5}
        out.append((d['a'], d.get('b'), d.get('z'), d.get('z', 7),
                    'c' in d, 'z' in d, len(d), bool(d)))
    return out


def grows(n):
    out = []
    for i in range(n):
        d = {}
        d['p'] = i
        d['q'] = i + 1
        d['p'] = 'again'
        d.setdefault('r', [])
        d.setdefault('p', 'not set')
        out.append((list(d), list(d.values()), d))
    return out


def escapes(n):
    out = []
    for i in range(n):
        d = {'k%d' % 0: i}
        e = {'one': i, 'two': [i]}
        e['three'] = d
        out.append(e)
        out.append(repr(e))
    return out


def many_keys(n):
    # past sixteen keys, and a run-time key: a real dict of CPython's size
    out = []
    for i in range(n):
        d = {'a0': i, 'a1': i, 'a2': i, 'a3': i, 'a4': i, 'a5': i}
        for k in list('bcdefghijklmnopqrstu'):
            d[k] = i
        out.append((len(d), sys.getsizeof(d), list(d)[-3:]))
        f = {'a0': 0, 'a1': 1, 'a2': 2, 'a3': 3, 'a4': 4, 'a5': 5, 'a6': 6}
        out.append(sys.getsizeof(f))
        g = {}
        for k in ['x0', 'x1', 'x2', 'x3', 'x4', 'x5', 'x6']:
            g[k] = 1
        g['y'] = 2
        out.append(sys.getsizeof(g))
    return out


def run_time_keys(n):
    out = []
    keys = ['x', 'y', 'w']
    for i in range(n):
        d = {'x': i, 'y': 2}
        k = keys[i % 3]
        out.append((d.get(k), k in d))
        try:
            out.append(d[k])
        except KeyError as e:
            out.append(('KeyError', e.args))
        d[k] = 'set'
        out.append(sorted(d.items()))
    return out


def missing(n):
    out = []
    for i in range(n):
        d = {'x': i}
        try:
            d['nope']
        except KeyError as e:
            out.append(e.args)
        del d['x']
        out.append(d)
    return out


def _kw(**kw):
    return kw.get('a', 0) + kw.get('b', 0) + len(kw)


def _kw_keep(**kw):
    kw['extra'] = 1
    return kw


def kwargs_callee(n):
    out = 0
    keep = None
    for i in range(n):
        out += _kw(a=i, b=2)
        out += _kw()
        keep = _kw_keep(z=i, a=1)
    return out, keep, list(keep)


class Dies:
    def __init__(self, name, log):
        self.name = name
        self.log = log

    def __del__(self):
        self.log.append(self.name)


def freed_in_order(n):
    log = []
    for i in range(n):
        d = {'one': Dies('one', log), 'two': Dies('two', log)}
        d['three'] = Dies('three', log)
        d['one'] = Dies('one again', log)
        del d
    return log


def _peek():
    return sorted(sys._getframe(1).f_locals)


def seen_by_frame_reads(n):
    out = list()
    for i in range(n):
        d = {'x': i}
        out.append(_peek())
        out.append(d)
    return out


def aliased(n):
    out = []
    for i in range(n):
        d = {'x': i}
        e = d
        e['y'] = 1
        out.append((d is e, d, len(d)))
    return out


def merged(n):
    out = []
    for i in range(n):
        d = {'x': i}
        if i % 2:
            d['y'] = 1
        out.append(d.get('y', 0) + d['x'])
    return out


def duplicate_keys(n):
    out = []
    for i in range(n):
        out.append(list({'a': 1, 'b': 2, 'a': i}.items()))
    return out


class Box:
    def __init__(self, d):
        self.d = d


# each helper below has a loop, so that it isn't inlined: the dicts it is
# given or returns cross a compiled call compact
def _through(d):
    for _ in range(1):
        pass
    return d


def _record(i):
    for _ in range(1):
        pass
    return {'id': i, 'name': 'n%d' % (i & 3), 'score': i * 0.5, 'ok': True}


def _total(r):
    for _ in range(1):
        pass
    return r['id'] + r['score'] + len(r) + ('name' in r) + ('z' in r)


def _bump(r):
    for _ in range(1):
        pass
    r['id'] = r['id'] + 1
    r['score'] = 'replaced'


def _add_key(r):
    for _ in range(1):
        pass
    r['new'] = len(r)


def _show(r):
    for _ in range(1):
        pass
    return repr(r), sorted(r), list(r.values())


# a compact dict whose keys are names of dict methods: its methods are
# still the class's
def _items_of(d):
    for _ in range(1):
        pass
    return sorted((d or {}).items()), list(d.keys())


def compact_method_names(n):
    out = []
    for i in range(n):
        out.append(_items_of({'items': [i], 'keys': i, 'y': 0}))
    return out


def compact_passed(n):
    out = []
    for i in range(n):
        r = _record(i)
        out.append(_total(r))
        _bump(r)
        out.append((r['id'], r['score'], r.get('ok'), r.get('nope', 9)))
        _add_key(r)
        out.append((len(r), list(r)))
    return out


def compact_stored(n):
    out = []
    rows = []
    keep = Box(None)
    for i in range(n):
        keep.d = _through({'x': i, 'pt': Box(i)})
        rows.append({'a': i, 'b': [i], 'c': None})
        out.append(keep.d['x'] + keep.d['pt'].d + rows[-1]['a'])
        keep.d['x'] = 'set'
        out.append((keep.d['x'], keep.d.setdefault('x', 0)))
    out.append([(r['a'], r['b'], r['c']) for r in rows])
    out.append(rows)
    keep.d['pt'] = i
    out.append(_show(keep.d))
    return out


def compact_seen(n):
    # C code, frames and the collector find the real dict, made once
    out = list()
    for i in range(n):
        r = _record(i)
        t = (r, i)
        out.append(_peek())
        out.append(_show(r))
        out.append(t[0] is r)
        out.append(r['id'])
        r['id'] = -i
        out.append((t[0]['id'], r == {'id': -i, 'name': r['name'],
                                      'score': i * 0.5, 'ok': True}))
        out.append(sys.getsizeof(r) > 0)
        out.append(type(r).__name__)
        out.append(len(gc.get_referents(r)))
    return out


def compact_cycle(n):
    out = []
    for i in range(n):
        d = _through({'me': None, 'i': i})
        d['me'] = d
        b = Box(d)
        out.append((b.d['me'] is d, b.d['me']['i']))
        del d, b
        out.append(gc.collect() >= 0)
    return out


def _freed(log):
    for _ in range(1):
        pass
    d = {'one': Dies('one', log), 'two': Dies('two', log), 'n': 1}
    keep = Box(d)
    keep.d['one'] = Dies('one again', log)
    return keep


def compact_freed_in_order(n):
    log = []
    for i in range(n):
        k = _freed(log)
        log.append('held')
        del k
    return log


def _gen(n):
    for i in range(n):
        d = {'i': i, 'sq': i * i}
        yield d
        d['i'] = 'after'


def compact_yielded(n):
    out = []
    for d in _gen(n):
        out.append((d['i'], d['sq'], len(d)))
    return out


def _grow(r, i):
    for _ in range(1):
        pass
    r['k%d' % 0] = i
    r['added'] = i
    r.setdefault('kept', [i])
    r.setdefault('added', 'not set')
    return r['added'] + len(r)


def compact_grows(n):
    # keys added in callees while compact, past its block's room too
    out = []
    for i in range(n):
        r = {'a': i, 'b': None}
        out.append(_grow(r, i))
        out.append((list(r), sys.getsizeof(r)))
        s = {'a': 1, 'b': 2, 'c': 3, 'd': 4, 'e': 5, 'f': 6}
        _add_key(s)
        _add_key(Box(s).d)
        for k in 'ghijklmnopq':
            s[k] = i
        out.append((len(s), list(s)[-3:], s.get('new'), sys.getsizeof(s)))
    return out


class Name(str):
    def __eq__(self, other):
        return str.__eq__(self, other)

    __hash__ = str.__hash__


def compact_run_time_keys(n):
    out = []
    keys = ['x', 'y', 'w', 'x' * 2, Name('y'), 3, ''.join(['y'])]
    for i in range(n):
        d = _through({'x': [i], 'y': ['y'], 'xx': None})
        for k in keys:
            out.append((d.get(k), d.get(k, 'dflt'), k in d))
            try:
                out.append(d[k])
            except KeyError as e:
                out.append(('KeyError', e.args))
        c = _through({'p': 1, 'q': 2.5})
        out.append((c.get(keys[i % 3]), keys[i % 3] in c))
    return out


def nan_value(n):
    out = []
    nan = float('nan')
    for i in range(n):
        d = _through({'v': nan, 'w': i * 1.5})
        out.append((d['v'] is nan, d == {'v': nan, 'w': i * 1.5}))
    return out


class Num(int):
    def __eq__(self, other):
        return int.__eq__(self, other)

    __hash__ = int.__hash__


# int keys: equal to True and 1.0, never to a str; big ints equal to the
# display's though other objects; the values instances, freed in entry
# order; more than five keys presize the dict CPython makes
def int_keys(n):
    out = []
    log = []
    big = int('10' * 12)
    for i in range(n):
        x = Dies('x%d' % i, log)
        d = {1: x, 2: 'two', 'a': i, 1000000000000: [i], -1: None}
        out.append((d[1] is x, d.get(2), d[big // 10 ** 12 * 10 ** 12],
                    1 in d, 3 in d, '1' in d, d.get(1).name, d.get(5, 'no'),
                    d[True] is x, 1.0 in d, d.get(Num(2)), len(d)))
        d[2] = x
        d[3] = 'three'
        out.append((d.setdefault(4, i), d.setdefault(1).name, d[2] is x))
        out.append(list(d.items()) == list({1: x, 2: x, 'a': i,
                                            1000000000000: [i], -1: None,
                                            3: 'three', 4: i}.items()))
        try:
            d[0]
        except KeyError as e:
            out.append(e.args)
        many = {1: x, 2: i, 3: 3, 4: 4, 5: 5, 6: 6, 7: 7}
        out.append((many[1].name, many[7], sys.getsizeof(many)))
        dup = {1: 'a', 2: 'b', 1: x}
        out.append((list(dup), dup[1] is x))
        del x, d, many, dup
        out.append(list(log))
        log.clear()
    return out


def int_keys_compact(n):
    out = []
    log = []
    keys = [1, 2, 7, True, 1.0, 'x', Num(1), 3 ** 40]
    for i in range(n):
        x = Dies('x%d' % i, log)
        d = _through({1: x, 2: Dies('y%d' % i, log), 3 ** 40: x})
        for k in keys:
            v = d.get(k)
            out.append((getattr(v, 'name', v), k in d))
            try:
                out.append(d[k].name)
            except KeyError as e:
                out.append(('KeyError', e.args))
        r = {1: x, 2: x}
        out.append(r[i % 2 + 1] is x)
        out.append((list(d), [w.name for w in d.values()]))
        del x, d, r, v
        out.append(list(log))
        log.clear()
    return out


CASES = [
    ('int_keys', [(3,)], {}),
    ('int_keys_compact', [(3,)], {}),
    ('compact_method_names', [(6,)], {}),
    ('compact_passed', [(6,)], {}),
    ('compact_stored', [(5,)], {}),
    ('compact_seen', [(4,)], {}),
    ('compact_cycle', [(3,)], {}),
    ('compact_freed_in_order', [(3,)], {}),
    ('compact_yielded', [(5,)], {}),
    ('nan_value', [(4,)], {}),
    ('compact_grows', [(4,)], {}),
    ('compact_run_time_keys', [(3,)], {}),
    ('record', [(50,)], {}),
    ('const_key_map', [(5,)], {}),
    ('grows', [(4,)], {}),
    ('escapes', [(4,)], {}),
    ('many_keys', [(3,)], {}),
    ('run_time_keys', [(6,)], {}),
    ('missing', [(3,)], {}),
    ('kwargs_callee', [(10,)], {}),
    ('freed_in_order', [(3,)], {}),
    ('aliased', [(3,)], {}),
    ('seen_by_frame_reads', [(3,)], {}),
    ('merged', [(6,)], {}),
    ('duplicate_keys', [(3,)], {}),
]
