# Dicts that compiled code makes go compact, out of CPython's heap, while
# their keys are all ints or all strs. Whatever reaches them from outside
# compiled code finds the dict CPython would have made: the same order,
# values and errors.
import gc, sys


class Node:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def int_keys(n):
    d = {}
    for i in range(n):
        d[i * 7 % 13] = i
        d[-i] = i * 2
    found = 0
    for i in range(-n, 3 * n):
        found += i in d
    total = 0
    for i in range(n):
        total += d[-i]
    return list(d.items()), len(d), found, total, d.get(5), d.get(-1, 'x')


def str_keys(n):
    d = {}
    for i in range(n):
        d['k%d' % (i % 7)] = i
        d['a' + str(i)] = -i
    return (list(d.items()), d.get('k3'), d.get('zz', 0), 'k1' in d,
            'k9' in d, len(d))


def counted(n):
    # the common counting loops
    words = ['a', 'b', 'c', 'a', 'b', 'a'] * n
    counts = {}
    for w in words:
        counts[w] = counts.get(w, 0) + 1
    seen = {}
    for w in words:
        if w in seen:
            seen[w] += 1
        else:
            seen[w] = 1
    return counts, seen


def values_widened(n):
    d = {}
    for i in range(n):
        d[i] = i
    d[n] = 1.5
    d[n + 1] = 'x'
    e = {}
    for i in range(n):
        e['f%d' % i] = i * 0.5
    e['nan'] = float('nan')
    return list(d.items()), [(k, repr(v)) for k, v in e.items()]


def mixed_keys(n):
    d = {}
    for i in range(n):
        d[i] = i
    d['s'] = 1
    d[2.0] = 'two'
    d[True] = 'one'
    return list(d.items()), d.get(1), d.get(0.5)


def other_kinds_looked_up(n):
    d = {}
    for i in range(n):
        d[i] = i
    e = {'a': 1}
    return d.get('a'), 'a' in d, e.get(1), 1 in e, d.get(1.0), True in d


def missing(n):
    d = {}
    for i in range(n):
        d[i] = i
    out = []
    for k in (n, -1, 'x'):
        try:
            out.append(d[k])
        except KeyError as e:
            out.append(('KeyError', e.args))
    try:
        del d[n + 5]
    except KeyError as e:
        out.append(('del', e.args))
    return out


def deleted(n):
    d = {}
    for i in range(n):
        d[i] = Node(i, i)
    for i in range(0, n, 3):
        del d[i]
    for i in range(n, n + 5):
        d[i] = Node(i, -i)
    total = 0
    for k, v in d.items():
        total += v.x + k
    return sorted(d), list(d), total, len(d)


def iterated(n):
    d = {}
    for i in range(n):
        d['k%d' % i] = i * 3
    keys = []
    for k in d:
        keys.append(k)
    values = []
    for v in d.values():
        values.append(v)
    items = []
    for k, v in d.items():
        items.append((k, v))
    ks = [k for k in d.keys()]
    it = iter(d)
    first = next(it, None)
    return keys, values, items, ks, first, list(it)


def changed_while_iterated(n):
    d = {}
    for i in range(n):
        d[i] = i
    seen = []
    try:
        for k in d:
            seen.append(k)
            d[k + 1000] = 0
    except RuntimeError as e:
        return seen, str(e)
    return seen, None


def keys_changed_while_iterated(n):
    # within the room the dict has: past it, CPython's table is made again
    # and its iterator's place moves with it
    d = {}
    for i in range(n):
        d[i] = i
    seen = []
    try:
        for k in d:
            seen.append(k)
            if k == 0:
                del d[0]
                d[-1] = 0
    except RuntimeError as e:
        return seen, str(e)
    return seen, None


def made_real_while_iterated(n):
    d = {}
    for i in range(n):
        d[i] = str(i)
    seen = []
    for k, v in d.items():
        seen.append((k, v))
        if k == n // 2:
            # C code reads it: real from here on
            seen.append(repr(d))
    return seen


def iterator_escapes(n):
    d = {'a': 1, 'b': 2, 'c': 3}
    for i in range(n):
        d['x%d' % i] = i
    it = iter(d.items())
    next(it)
    rest = list(it)
    return rest, list(iter(d.values()))


def literals(n):
    out = []
    for i in range(n):
        d = {'x': i, 'y': i * 2, 'z': None}
        e = {i: 'a', i + 1: 'b'}
        d['w'] = e
        out.append(d)
    return out


def comprehension(n):
    d = {i: i * i for i in range(n)}
    e = {str(k): v for k, v in d.items() if v % 2}
    return d, e


def setdefault_used(n):
    groups = {}
    for i in range(n):
        groups.setdefault(i % 4, []).append(i)
    other = {}
    for i in range(n):
        other.setdefault('k', i)
    return groups, other


def instances_kept(n):
    d = {}
    for i in range(n):
        d[i] = Node(i, i + 1)
    total = 0
    for i in range(n):
        total += d[i].y
    return total, [(k, v.x, v.y) for k, v in d.items()]


def replaced(n):
    d = {}
    for i in range(n):
        d[i % 5] = Node(i, i)
        d['s%d' % (i % 3)] = str(i) if False else None
    return sorted((k, v.x) for k, v in d.items() if isinstance(k, int))


def identity(n):
    d = {}
    for i in range(n):
        d[i] = i
    e = d
    e[-1] = 5
    return d is e, len(d), -1 in d, d == e


def given_to_c(n):
    d = {}
    for i in range(n):
        d['k%d' % i] = [i]
    s = sorted(d)
    import json
    return s, json.dumps(d), dict(d), str(d)


def frame_sees(n):
    d = {}
    for i in range(n):
        d[i] = i
        if i == n // 2:
            seen = sys._getframe().f_locals['d']
            seen[-1] = 'f'
    return list(d.items()), seen is d


def referents(n):
    d = {}
    for i in range(n):
        d['k%d' % i] = i + 1000
    return sorted(map(str, gc.get_referents(d)))


def in_instance(n):
    node = Node({}, None)
    for i in range(n):
        node.x[i] = i * 5
    return list(node.x.items()), 5 in node.x


def in_list(n):
    dicts = []
    for i in range(n):
        d = {}
        d[i] = i
        d[i + 1] = 'v'
        dicts.append(d)
    return [list(d.items()) for d in dicts]


def returned(n):
    def make(k):
        d = {}
        for i in range(k):
            d[i] = Node(i, i)
        return d
    total = 0
    for j in range(n):
        d = make(j)
        total += len(d) + sum(v.x for v in d.values())
    return total


def sizes(n):
    d = {}
    for i in range(n):
        d[i] = i
    return sys.getsizeof(d) > 0, len(d)


def truth(n):
    d = {}
    out = [bool(d)]
    for i in range(n):
        d[i] = i
    out.append(bool(d))
    if d:
        out.append('yes')
    return out


CASES = [
    ('int_keys', "[(0,), (1,), (5,), (40,)]", {}),
    ('str_keys', "[(0,), (1,), (30,)]", {}),
    ('counted', "[(1,), (20,)]", {}),
    ('values_widened', "[(0,), (10,)]", {}),
    ('mixed_keys', "[(0,), (5,)]", {}),
    ('other_kinds_looked_up', "[(0,), (5,)]", {}),
    ('missing', "[(0,), (5,)]", {}),
    ('deleted', "[(1,), (10,), (100,)]", {}),
    ('iterated', "[(0,), (3,), (60,)]", {}),
    ('changed_while_iterated', "[(1,), (10,)]", {}),
    ('keys_changed_while_iterated', "[(1,), (4,)]", {}),
    ('made_real_while_iterated', "[(2,), (10,)]", {}),
    ('iterator_escapes', "[(0,), (10,)]", {}),
    ('literals', "[(1,), (10,)]", {}),
    ('comprehension', "[(0,), (20,)]", {}),
    ('setdefault_used', "[(1,), (20,)]", {}),
    ('instances_kept', "[(1,), (30,)]", {}),
    ('replaced', "[(1,), (30,)]", {}),
    ('identity', "[(0,), (5,)]", {}),
    ('given_to_c', "[(1,), (10,)]", {}),
    ('frame_sees', "[(2,), (20,)]", {}),
    ('referents', "[(1,), (20,)]", {}),
    ('in_instance', "[(1,), (20,)]", {}),
    ('in_list', "[(1,), (10,)]", {}),
    ('returned', "[(1,), (10,)]", {}),
    ('sizes', "[(1,), (20,)]", {}),
    ('truth', "[(0,), (5,)]", {}),
]
