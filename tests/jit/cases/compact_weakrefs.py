# weakref.ref(x) of an instance compiled code keeps out of CPython's heap
# is kept out with it: x dies as CPython's object would, its weakrefs then
# give None and their callbacks run newest first, before what x held goes;
# made real, x's weakrefs become CPython's, in the order CPython keeps
# them; a weakref made real alone makes x real while it lives. Its hash is
# x's, kept past x's death, and == compares the targets while both live.
import gc, sys, weakref

LOG = []


def logged(tag):
    return lambda r: LOG.append((tag, r() is None, type(r).__name__))


def taken_log():
    out = LOG[:]
    del LOG[:]
    return out


class Node:
    def __init__(self, x):
        self.x = x


class Pair:
    def __init__(self, a, b):
        self.a = a
        self.b = b


class Ints:
    def __init__(self, i):
        self.i = i
        self.j = i + 1


class Logged:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        LOG.append(('del', self.name))


class Eq:
    def __init__(self, x):
        self.x = x

    def __eq__(self, other):
        return self.x == other.x

    def __hash__(self):
        return hash(self.x)


def reads(n):
    out = []
    for i in range(n):
        o = Node(i)
        r = weakref.ref(o)
        out.append((r is weakref.ref(o), r is weakref.ref(o, None), r() is o,
                    r().x, type(r) is weakref.ref))
        del o
        out.append(r() is None)
    return out


def callbacks_newest_first(n):
    for i in range(n):
        o = Node(i)
        a = weakref.ref(o, logged('a%d' % i))
        plain = weakref.ref(o)
        b = weakref.ref(o, logged('b%d' % i))
        LOG.append('drop')
        del o
        LOG.append(('dropped', a() is None, plain() is None, b() is None,
                    a.__callback__, b.__callback__))
    return taken_log()


# the callbacks run before what the target held goes
def callbacks_before_parts(n):
    # the parts die together, finalised in no promised order
    for i in range(n):
        o = Pair(Logged('a%d' % i), Logged('b%d' % i))
        r = weakref.ref(o, logged('r%d' % i))
        LOG.append('drop')
        o = None
        LOG[-2:] = sorted(LOG[-2:])
        LOG.append('dropped')
    return taken_log()


# a part's finaliser runs while a later part still lives
R = []


class Peeks:
    def __del__(self):
        LOG.append(('peek', R[0]() is None))


def sibling_sees_alive(n):
    for i in range(n):
        target = Node(i)
        R.append(weakref.ref(target, logged('t%d' % i)))
        p = Pair(Peeks(), target)
        del target
        LOG.append('drop')
        p = None
        LOG.append('dropped')
        del R[:]
    return taken_log()


# the same with no callback: the weakref is cleared only as the target dies
def sibling_sees_alive_plain(n):
    for i in range(n):
        target = Node(i)
        R.append(weakref.ref(target))
        p = Pair(Peeks(), target)
        del target
        LOG.append('drop')
        p = None
        LOG.append(('dropped', R[0]() is None))
        del R[:]
    return taken_log()


# a block of raw slots alone: its free runs the callback
def raw_target(n):
    for i in range(n):
        o = Ints(i)
        r = weakref.ref(o, logged('raw%d' % i))
        LOG.append(o.i + o.j)
        o = None
    return taken_log()


def made_real_by_target(n):
    out = []
    for i in range(n):
        o = Node(i)
        cb = logged('c%d' % i)
        a = weakref.ref(o, cb)
        plain = weakref.ref(o)
        b = weakref.ref(o, logged('d%d' % i))
        refs = weakref.getweakrefs(o)
        out.append((weakref.getweakrefcount(o), [x is plain for x in refs],
                    [x is a for x in refs], [x is b for x in refs],
                    a.__callback__ is cb, plain() is o, weakref.ref(o) is plain))
        del o
        out.append((a() is None, b() is None))
    return out, taken_log()


def made_real_alone(n):
    out = []
    for i in range(n):
        o = Node(i)
        r = weakref.ref(o)
        kept = [r]
        out.append((kept[0] is r, r() is o, weakref.getweakrefcount(o)))
        del o
        out.append((r() is None, kept[0]() is None))
        dead = weakref.ref(Node(i))
        held = [dead]
        out.append((held[0] is dead, dead() is None, type(dead).__name__))
    return out


def callback_seen_by_c(n):
    out = []
    for i in range(n):
        o = Node(i)
        cb = logged('e%d' % i)
        r = weakref.ref(o, cb)
        out.append(r.__callback__ is cb)
        o = None
        out.append(r.__callback__)
    return out, taken_log()


def hashes_and_equality(n):
    out = []
    for i in range(n):
        o = Node(i)
        p = Node(i)
        a = weakref.ref(o)
        b = weakref.ref(o, logged('h%d' % i))
        c = weakref.ref(p)
        out.append((hash(a) == hash(b), a == b, a != b, a == c, a != c))
        h = hash(a)
        del o
        out.append((hash(a) == h, a == b, a != b, a == a, a == c))
        try:
            hash(b)
        except TypeError as e:
            out.append(str(e))
        e1, e2 = Eq(i), Eq(i)
        out.append((weakref.ref(e1) == weakref.ref(e2),
                    hash(weakref.ref(e1)) == hash(i)))
    return out, taken_log()


def not_weakrefable(n):
    out = []
    for i in range(n):
        for make in (lambda: [i], lambda: (i, i), lambda: {'a': i}, lambda: i):
            try:
                weakref.ref(make())
            except TypeError as e:
                out.append(str(e))
    return out


def kept_in_blocks(n):
    out = []
    for i in range(n):
        o = Node(i)
        holder = Pair(weakref.ref(o), [weakref.ref(o, logged('k%d' % i))])
        out.append((holder.a() is o, holder.b[0]() is o))
        del o
        out.append((holder.a() is None, holder.b[0]() is None))
    return out, taken_log()


def returned_and_passed(i):
    o = Node(i)
    return o, weakref.ref(o, logged('p%d' % i))


def deref(r):
    return r()


def across_calls(n):
    out = []
    for i in range(n):
        o, r = returned_and_passed(i)
        out.append(deref(r) is o)
        o = None
        out.append(deref(r) is None)
    return out, taken_log()


def ids_and_weakrefs(n):
    out = []
    for i in range(n):
        o = Node(i)
        k = id(o)
        r = weakref.ref(o)
        out.append((id(r()) == k, r() is o))
        rid = id(r)
        out.append((rid == id(r), r() is o, id(o) == k))
    return out


class Cycle:
    def __init__(self, i):
        self.me = self
        self.i = i


def in_dead_cycles(n):
    for i in range(n):
        o = Cycle(i)
        r = weakref.ref(o, logged('cyc%d' % i))
        o = None
        LOG.append(('before collect', r() is None))
        gc.collect()
        LOG.append(('after collect', r() is None))
        o = Node(i)
        o.r = weakref.ref(o, logged('self%d' % i))
        o = None
        gc.collect()
    return taken_log()


def callback_raises(n):
    seen = []
    old = sys.unraisablehook
    sys.unraisablehook = lambda u: seen.append(
        (type(u.exc_value).__name__, u.object is bad))
    try:
        for i in range(n):
            o = Node(i)
            r = weakref.ref(o, bad)
            o = None
            seen.append(r() is None)
    finally:
        sys.unraisablehook = old
    return seen


def bad(r):
    raise ValueError(r() is None)


def weak_containers(n):
    keys = weakref.WeakKeyDictionary()
    values = weakref.WeakValueDictionary()
    seen = weakref.WeakSet()
    kept = []
    out = []
    for i in range(n):
        k = Node(i)
        keys[k] = i
        values[i] = k
        seen.add(k)
        out.append((keys[k], values[i] is k, k in seen, len(keys)))
        if i % 2:
            kept.append(k)
        del k
        out.append((len(keys), len(values), len(seen)))
    out.append(sorted(keys.values()))
    return out


def short_lived(n):
    total = 0
    for i in range(n):
        o = Node(i)
        r = weakref.ref(o)
        total += r().x
    return total


CASES = [
    ('reads', "[(1,), (20,)]", {}),
    ('callbacks_newest_first', "[(1,), (10,)]", {}),
    ('callbacks_before_parts', "[(1,), (10,)]", {}),
    ('sibling_sees_alive', "[(1,), (10,)]", {}),
    ('sibling_sees_alive_plain', "[(1,), (10,)]", {}),
    ('raw_target', "[(1,), (10,)]", {}),
    ('made_real_by_target', "[(1,), (10,)]", {}),
    ('made_real_alone', "[(1,), (10,)]", {}),
    ('callback_seen_by_c', "[(1,), (10,)]", {}),
    ('hashes_and_equality', "[(1,), (10,)]", {}),
    ('not_weakrefable', "[(1,), (5,)]", {}),
    ('kept_in_blocks', "[(1,), (10,)]", {}),
    ('across_calls', "[(1,), (10,)]", {}),
    ('ids_and_weakrefs', "[(1,), (10,)]", {}),
    ('in_dead_cycles', "[(1,), (5,)]", {}),
    ('callback_raises', "[(1,), (5,)]", {}),
    ('weak_containers', "[(1,), (20,)]", {}),
    ('short_lived', "[(1,), (1000,)]", {}),
]
