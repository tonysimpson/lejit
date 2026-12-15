# Compact dicts read at sites that see too many of their layouts to
# promote them (Objects/pdictobject.c:any_form): iterated, indexed, tested
# and measured in the form their head has where the code runs, shaped,
# shared-keys or table, and made real by C code or changed while iterated.
# Every result must be CPython's: order, values of every format, errors.
import json
import math
from not_inlined import not_inlined

WORDS = ['user', 'item', 'price', 'qty', 'sku', 'url', 'ref', 'agent', 'ip',
         'code', 'msg', 'level', 'host', 'path', 'ms']


def fresh(s):
    """an equal str that is a new object, as a parser makes"""
    return ''.join([s[:1], s[1:]])


def _shared(i):
    # dicts built a key at a time: shared-keys, past a branch cap table
    d = {}
    for j in range(2 + i % 7):
        k = WORDS[(i * 7 + j * 3) % len(WORDS)]
        c = (i + j) % 7
        d[fresh(k)] = (i * 10 + j if c == 0 else (i + j) * 0.5 if c == 1 else
                       'v%d' % j if c == 2 else (i + j) % 2 == 0 if c == 3
                       else None if c == 4 else [i, j] if c == 5 else
                       {'in': j})
    return d


def _shaped(i):
    m = i % 8
    if m == 0:
        return {'a': i, 'b': 2}
    if m == 1:
        return {'c': i, 'd': 2, 'e': 1.5}
    if m == 2:
        return {'f': 'x', 'a': i}
    if m == 3:
        return {'g': i}
    if m == 4:
        return {'h': i, 'i': None, 'j': True, 'k2': False}
    if m == 5:
        return {'k': [i], 'l': 2}
    if m == 6:
        return {'m': i, 'n': 2, 'o': 3, 'p': {'q': i}}
    return {'q': i, 'a': 9, 1: 'int key'}


def _mixed(i):
    return _shared(i) if i % 3 else _shaped(i)


@not_inlined
def _use(d, k):
    out = [len(d), k in d, d.get(k, -1)]
    for kk in d:
        out.append((kk, d[kk]))
    out.append(list(d.items()))
    out.append(list(d.values()))
    out.append(list(d.keys()))
    if k in d:
        out.append(d[k])
    return out


def iterated(n):
    out = []
    for i in range(n):
        out.append(_use(_mixed(i), 'a'))
        out.append(_use(_mixed(i + 1), WORDS[i % len(WORDS)]))
    return out


def _walk(o):
    t = type(o)
    if t is dict:
        total = 0
        for k in o:
            total += _walk(o[k])
        for k, v in o.items():
            total += len(str(k)) + _walk(v)
        return total
    if t is list:
        total = 0
        for x in o:
            total += _walk(x)
        return total
    if t is str:
        return len(o)
    if t is int or t is bool:
        return int(o)
    if t is float:
        return int(o * 2)
    return 0


def walked(n):
    docs = [[_mixed(i * 5 + j) for j in range(12)] for i in range(n)]
    return [_walk(doc) for doc in docs]


@not_inlined
def _changed(d, how):
    out = []
    try:
        for k in d:
            out.append((k, d[k]))
            if how == 0:
                d[fresh('added')] = 1
            elif how == 1:
                d[k] = 'replaced'
            elif how == 2:
                out.append(json.dumps(d, default=str))
            elif how == 3:
                del d[k]
                d[fresh(str(k) + 'x')] = 0
    except RuntimeError as e:
        out.append(str(e))
    out.append(sorted(map(str, d)))
    return out


def changed_while_iterated(n):
    out = []
    for i in range(n):
        for how in range(4):
            out.append(_changed(_mixed(i), how))
    return out


@not_inlined
def _missing(d):
    out = []
    for k in ('a', 'user', 'nope', 1):
        try:
            out.append(d[k])
        except KeyError as e:
            out.append(('KeyError', e.args))
    return out


def missing(n):
    return [_missing(_mixed(i)) for i in range(n)]


@not_inlined
def _floats(d):
    return [(k, v, v != v) for k, v in d.items()]


def floats(n):
    out = []
    for i in range(n):
        d = _mixed(i)
        d[fresh('nan')] = math.nan
        d[fresh('inf')] = -math.inf
        out.append(_floats(d))
    return out


@not_inlined
def _constant_keys(d):
    out = [d.get('user'), d.get('item', 'none'), 'price' in d, 'nope' in d]
    try:
        out.append(d['qty'])
    except KeyError as e:
        out.append(('KeyError', e.args))
    out.append(d.get('sku'))
    return out


def constant_keys(n):
    # one chain grown a key at a time: dicts holding fewer entries than
    # the one a key is at, then one with a key deleted (table form)
    out = []
    for i in range(n):
        for j in range(len(WORDS)):
            d = {}
            for k in WORDS[:j]:
                d[fresh(k)] = i * j
            out.append(_constant_keys(d))
            out.append(_constant_keys(_mixed(i * 15 + j)))
        d = _shared(i)
        for k in list(d)[:1]:
            del d[k]
        out.append(_constant_keys(d))
    return out


CASES = [
    ('iterated', [(30,)], {}),
    ('walked', [(6,)], {}),
    ('changed_while_iterated', [(20,)], {}),
    ('missing', [(20,)], {}),
    ('floats', [(20,)], {}),
    ('constant_keys', [(6,)], {}),
]
