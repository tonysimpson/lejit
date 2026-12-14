# A callee that returns many kinds of value, each with an index, as a
# parser's does: strings, ints, floats, None, True, False, a list and a
# dict holding a list. The compact dict and list it builds stay compact
# through its returns and its callers, and become real only where
# something outside compiled code looks: a frame read, the gc, C. Each
# case gives plain CPython's results: how many blocks LeJIT made real is
# checked inside.
import gc, json, sys
from not_inlined import not_inlined

CHECKED = {'checked': 'reads lejit._core._stats'}
# value_at returns more kinds than a callee's return contexts hold: the
# rest return as objects, and a dict or list among them is made real
MADE_REAL = dict(CHECKED, xfail='a value with no return context of its '
                 'own is made real')


def _made_real():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return 0
    return lejit._core._stats()['blocks_real']


@not_inlined
def value_at(s, i):
    c = s[i]
    if c == 's':
        return s[i + 1:i + 3], i + 3
    if c == 'i':
        return int(s[i + 1]), i + 2
    if c == 'f':
        return int(s[i + 1]) * 0.5, i + 2
    if c == 'n':
        return None, i + 1
    if c == 't':
        return True, i + 1
    if c == 'x':
        return False, i + 1
    if c == '[':
        return list_at(s, i + 1)
    if c == '{':
        return dict_at(s, i + 1)
    raise ValueError('bad %r at %d' % (c, i))


def list_at(s, i):
    values = []
    while s[i] != ']':
        value, i = value_at(s, i)
        values.append(value)
    return values, i + 1


def dict_at(s, i):
    d = {}
    while s[i] != '}':
        key, i = value_at(s, i)
        value, i = value_at(s, i)
        d[key] = value
    return d, i + 1


DOC = '{sabi1sbcf3sdensen[i1i2sxy]sfgtsghxshk{skk[i3]}}'


def parse(s):
    value, i = value_at(s, 0)
    if i != len(s):
        raise ValueError('extra at %d' % i)
    return value


def parsed(n):
    before = _made_real()
    out = []
    for _ in range(n):
        d = parse(DOC)
        d['ab'] += 1
        d['en'].append(len(d))
        out.append((d['ab'], d['de'], d['en'], d['hk']['kk'][0], len(d)))
    return out, _made_real() - before


def kinds(n):
    # every kind, and a document of each, at one call site
    out = []
    for s in ('sab', 'i7', 'f3', 'n', 't', 'x', '[i1sab]', '{saa[i2]}', DOC):
        for _ in range(n):
            out.append(parse(s))
    return out


@not_inlined
def passed_on(d, k):
    d[k] = [k]
    return d


def returned(n):
    before = _made_real()
    out = []
    for i in range(n):
        d = passed_on(passed_on(parse(DOC), 'p%d' % i), 'q')
        out.append((sorted(d.keys()) == sorted(d), d['p%d' % i], d['q']))
    return out, _made_real() - before


def look(name):
    return repr(sys._getframe(1).f_locals[name])


def frame_read(n):
    out = []
    for i in range(n):
        d = parse(DOC)
        d['i'] = i
        out.append((look('d'), d['ab'], d['en'][-1]))
    return out


class Holder:
    pass


def gc_seen(n):
    out = []
    for i in range(n):
        d = parse(DOC)
        h = Holder()
        h.d = d
        d['h'] = h
        gc.collect()
        out.append((gc.is_tracked(d), any(x is h for x in gc.get_referents(d)),
                    d['en'], len(d)))
        del d['h']
    return out


def to_c(n):
    out = []
    for i in range(n):
        d = parse(DOC)
        d['i'] = [i, -i]
        out.append((json.dumps(d, sort_keys=True), sorted(d), list(d.items()),
                    str(d['en']), dict(d) == d))
    return out


CASES = [
    ('parsed', [(1,), (6,)], MADE_REAL),
    ('returned', [(1,), (6,)], MADE_REAL),
    ('kinds', [(1,), (3,)], {}),
    ('frame_read', [(1,), (4,)], {}),
    ('gc_seen', [(1,), (4,)], {}),
    ('to_c', [(1,), (4,)], {}),
]
