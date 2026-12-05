# id() of a value compiled code keeps out of CPython's heap is the address
# its real object will have: the same before and after it becomes real,
# for instances, tuples, lists and dicts, unique while it lives, and what
# ctypes, the default repr and hash find there. The id holds nothing: the
# value dies as its last name goes, the int id() gave still alive.
import ctypes


class Node:
    def __init__(self, x):
        self.x = x


def made(i):
    return Node(i), (i, i + 1.5), [i, i], {'a': i, 'b': 2}


def kept_then_real(n):
    out = []
    for i in range(n):
        values = made(i)
        out.append((values, [id(v) for v in values]))
    same = all([id(v) for v in values] == ids for values, ids in out)
    seen = set()
    for values, ids in out:
        seen.update(ids)
    return same, len(seen) == 4 * n


def taken_after_stored(n):
    out = []
    for i in range(n):
        out.append(made(i))
    ids = [[id(v) for v in values] for values in out]
    return all([id(v) for v in values] == i for values, i in zip(out, ids))


def found_by_ctypes(n):
    out = []
    for i in range(n):
        values = made(i)
        out.append(all(ctypes.cast(id(v), ctypes.py_object).value is v
                       for v in values))
    return out


def repr_and_hash(n):
    out = []
    for i in range(n):
        node = Node(i)
        k = id(node)
        out.append((repr(node).endswith('%#x>' % k), hash(node) == hash(node),
                    node.x))
    return out


def dying_at_once(n):
    total = 0
    for i in range(n):
        node = Node(i)
        total += node.x + (id(node) & 0)
        pair = (i, i)
        total += pair[0] + (id(pair) & 0)
    return total


LOG = []


class Logged:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append('del ' + self.name)


class Holder:
    def __init__(self, held):
        self.held = held


def made_in(i, depth):
    if depth > 0:
        return made_in(i, depth - 1)
    return Holder(Logged('called %d' % i))


def dies_as_named(n):
    for i in range(n):
        held = made_in(i, 2)
        a = id(held)
        LOG.append('drop')
        held = None
        LOG.append('dropped')
        here = Holder(Logged('here %d' % i))
        b = id(here)
        LOG.append('drop')
        del here
        LOG.append('dropped')
    out = LOG[:]
    del LOG[:]
    return out


def set_holds_nothing(n):
    seen = set()
    for i in range(n):
        held = made_in(i, 1)
        seen.add(id(held))
        LOG.append('drop')
        held = None
        LOG.append('dropped')
    out = LOG[:]
    del LOG[:]
    return out, len(seen) <= n


def cast_finds_compact(n):
    out = []
    for i in range(n):
        held = made_in(i, 1)
        k = id(held)
        seen = {k}
        same = k == id(held) and k in seen and hash(k) == hash(id(held))
        found = ctypes.cast(k, ctypes.py_object).value
        out.append((same, found is held, found.held.name))
        again = made_in(i, 1)
        found = ctypes.cast(id(again) + 0, ctypes.py_object).value
        out.append((found is again, found.held.name))
        again = made_in(i, 1)
        seen = {id(again)}
        for k in seen:
            found = ctypes.cast(k, ctypes.py_object).value
        out.append((found is again, found.held.name))
    del LOG[:]
    return out


class Stamp:
    def __init__(self, value, kind):
        if kind == 0:
            self.value = value
        elif kind == 1:
            self.value = str(value)
        else:
            self.value = None

    def __repr__(self):
        return '<Stamp at %#x>' % id(self)


# the block moves to a wider layout as its attribute is stored
def id_after_store(n):
    out = []
    for i in range(n):
        stamp = Stamp(i, 1)
        shown = '<Stamp at %#x>' % id(stamp)
        out.append(stamp.__repr__() == shown)
    return out


CASES = [
    ('kept_then_real', "[(1,), (30,)]", {}),
    ('taken_after_stored', "[(1,), (30,)]", {}),
    ('found_by_ctypes', "[(1,), (10,)]", {}),
    ('repr_and_hash', "[(1,), (10,)]", {}),
    ('dying_at_once', "[(1,), (100,)]", {}),
    ('dies_as_named', "[(1,), (10,)]", {}),
    ('set_holds_nothing', "[(1,), (10,)]", {}),
    ('cast_finds_compact', "[(1,), (10,)]", {}),
    ('id_after_store', "[(1,), (10,)]", {}),
]
