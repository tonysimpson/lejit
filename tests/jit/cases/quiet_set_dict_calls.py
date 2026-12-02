# `in` and add() on a real set, and the steps of a dict's iterators, run no
# Python for keys of str, int, float or bool, so compiled code makes them
# with its instances left as they are. A key or set entry of any other
# type, whose == may be Python's, and a step that drops a last reference,
# whose dealloc may run __del__, go the way any other C call does: each
# below reads the caller's locals in that Python, which must see them.
import sys


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def caller_point():
    p = sys._getframe(2).f_locals.get('p')
    return None if p is None else (p.x, p.y)


class Colliding:
    """Hashes as the int or str it is given, and is == to nothing, after
    reading the caller's local p"""

    seen = []

    def __init__(self, like):
        self.like = like

    def __hash__(self):
        return hash(self.like)

    def __eq__(self, other):
        Colliding.seen.append(caller_point())
        return False


class Shout(str):
    def __hash__(self):
        return str.__hash__(self)

    def __eq__(self, other):
        Colliding.seen.append(caller_point())
        return str.__eq__(self, other)


class Noisy:
    deleted = []

    def __del__(self):
        Noisy.deleted.append(caller_point())


def str_keys(n):
    seen = {'a'}
    p = Point(1, 2)
    found = 0
    for i in range(n):
        k = 'k%d' % (i % 7)
        if k not in seen:
            seen.add(k)
            p.x += 1
        found += k in seen
    return sorted(seen), found, p.x, p.y


def mixed_keys(n):
    s = {1, 'a', 2.5, True}
    p = Point(3, 4)
    out = []
    for i in range(n):
        for k in (i, 'a', 2.5, float(i), False, i * 1.0, str(i)):
            out.append(k in s)
            s.add(k)
            p.y += 1
    return out, sorted(map(repr, s)), p.y


def colliding_entries(n):
    Colliding.seen = []
    s = {Colliding(5), Colliding('x')}
    p = Point(5, 6)
    out = []
    for i in range(n):
        p.x = i
        out.append(5 in s)
        out.append('x' in s)
        s.add(5)
        s.add('x')
    return out, len(s), Colliding.seen


def subclass_keys(n):
    Colliding.seen = []
    s = {'b', 'c'}
    p = Point(7, 8)
    out = []
    for i in range(n):
        p.x = i
        k = Shout('b')
        out.append(k in s)
        s.add(k)
        s.add(Shout('d%d' % i))
    return out, sorted(s), Colliding.seen


def key_unknown(keys):
    s = set()
    p = Point(0, 0)
    out = []
    for k in keys:
        p.x += 1
        out.append(k in s)
        s.add(k)
    return out, len(s), Colliding.seen


def dict_iterated(n):
    d = {}
    for i in range(n):
        d['k%d' % i] = i
        d[i] = str(i)
    p = Point(1, 1)
    keys = []
    for k in d:
        keys.append(k)
        p.x += 1
    values = [v for v in d.values()]
    items = []
    for k, v in d.items():
        items.append((k, v))
        p.y += 1
    it = iter(d.keys())
    first = next(it, None)
    rest = list(it)
    vit = iter(d.values())
    try:
        while True:
            rest.append(next(vit))
    except StopIteration as e:
        stop = e.args
    return keys, values, items, first, rest, stop, p.x, p.y


def dict_iterator_owns_dict(n):
    Noisy.deleted = []
    p = Point(9, 9)
    count = 0
    for v in {i: Noisy() for i in range(n)}.values():
        p.x += 1
        count += 1
    for k in dict.fromkeys([Noisy() for i in range(n)]):
        p.y += 1
    return count, p.x, p.y, Noisy.deleted


def items_reused(n):
    Noisy.deleted = []
    d = {i: Noisy() for i in range(n)}
    p = Point(0, 0)
    seen = 0
    for k, v in d.items():
        p.x = k
        del v
        if k + 1 in d:
            d[k + 1] = Noisy()
        seen += 1
    return seen, p.x, len(Noisy.deleted), Noisy.deleted[:3]


def changed_size(n):
    d = {i: i for i in range(n)}
    p = Point(0, 0)
    try:
        for k in d:
            p.x += 1
            d[k + n] = 0
    except RuntimeError as e:
        return str(e), p.x
    return None, p.x


CASES = [
    ('str_keys', "[(0,), (3,), (40,)]", {}),
    ('mixed_keys', "[(1,), (12,)]", {}),
    ('colliding_entries', "[(1,), (5,)]", {}),
    ('subclass_keys', "[(1,), (5,)]", {}),
    ('key_unknown',
     "[([1, 'a', 1, 'a'],), ([Shout('q'), 'q', 2.0, 2, (1, 2), (1, 2)],)]",
     {}),
    ('dict_iterated', "[(0,), (3,), (30,)]", {}),
    ('dict_iterator_owns_dict', "[(0,), (3,), (20,)]", {}),
    ('items_reused', "[(1,), (10,)]", {}),
    ('changed_size', "[(1,), (5,)]", {}),
]
