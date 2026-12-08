# Compact sets of objects: strs, instances hashed by id(), and instances
# with their own __hash__ and __eq__, which are called as CPython's probe
# calls them, in the same order, errors and changes to the set included.


class Key:
    # a Python __hash__ and __eq__ that log their calls
    log = None

    def __init__(self, k, h=None):
        self.k = k
        self.h = k % 4 if h is None else h

    def __hash__(self):
        if Key.log is not None:
            Key.log.append(('h', self.k))
        return self.h

    def __eq__(self, other):
        if Key.log is not None:
            Key.log.append(('e', self.k, getattr(other, 'k', other)))
        return isinstance(other, Key) and self.k == other.k

    def __repr__(self):
        return 'Key(%r)' % self.k


class Plain:
    # object's hash and eq: by id()
    def __init__(self, k):
        self.k = k


def keys(s):
    return [getattr(x, 'k', x) for x in s]


def strs(n):
    s = set()
    for i in range(n):
        s.add('k%d' % (i * 7 % 11))
    found = sum('k%d' % i in s for i in range(12))
    s.discard('k3')
    s.discard('k99')
    return list(s), len(s), found, 'k3' in s, {'a', 'b', 'a'} == {'b', 'a'}


def by_id(n):
    objs = [Plain(i) for i in range(n)]
    s = set()
    for o in objs:
        s.add(o)
    for o in objs[::3]:
        s.discard(o)
    for o in objs[::6]:
        s.add(o)
    ref = set()
    list(map(ref.add, objs))
    list(map(ref.discard, objs[::3]))
    list(map(ref.add, objs[::6]))
    inside = [o in s for o in objs]
    return keys(s) == keys(ref), len(s), inside, sum(o.k for o in s)


def by_id_mixed(n):
    # ids among ints and strs: one set of objects
    a, b = Plain(1), Plain(2)
    s = {a, 1, 'x'}
    for i in range(n):
        s.add(i)
    s.add(b)
    s.discard(1)
    ref = set()
    list(map(ref.add, [a, 1, 'x'] + list(range(n)) + [b]))
    ref.discard(1)
    return keys(s) == keys(ref), a in s, b in s, 1 in s, len(s)


def python_hash(n):
    s = set()
    for i in range(n):
        s.add(Key(i * 5 % 13))
    s.add(Key(3))
    found = [Key(i) in s for i in range(14)]
    s.discard(Key(4))
    return keys(s), len(s), found


def call_order(n):
    # collisions (hash k % 4), deleted entries and resizes, as logged
    Key.log = log = []
    try:
        s = set()
        for i in range(n):
            s.add(Key(i))
        for i in range(0, n, 3):
            s.discard(Key(i))
        s.add(Key(0))
        Key(1) in s
        Key(n + 4) in s
        for x in s:
            pass
        out = keys(s)
    finally:
        Key.log = None
    return out, log


def same_object(n):
    # the same object found by identity: no __eq__ call
    Key.log = log = []
    try:
        ks = [Key(i) for i in range(n)]
        s = set(ks[:0])
        for k in ks:
            s.add(k)
        for k in ks:
            s.add(k)
        r = [k in s for k in ks]
    finally:
        Key.log = None
    return r, log


class Raises(Key):
    def __hash__(self):
        if self.k == 'hash':
            raise ValueError('no hash')
        return 1

    def __eq__(self, other):
        if self.k == 'eq' or getattr(other, 'k', None) == 'eq':
            raise ValueError('no eq')
        return self is other


def errors(n):
    out = []
    for k in ('hash', 'eq', 'fine'):
        s = {Raises('a')}
        for op in ('add', 'in', 'discard', 'remove'):
            try:
                x = Raises(k)
                if op == 'add':
                    s.add(x)
                elif op == 'in':
                    r = x in s
                elif op == 'discard':
                    s.discard(x)
                else:
                    s.remove(x)
                out.append((k, op, 'ok', len(s)))
            except (ValueError, KeyError) as e:
                out.append((k, op, type(e).__name__, str(e)[:20], len(s)))
    return out


class Mutates(Key):
    # an __eq__ that changes the set it is being looked up in
    target = None

    def __hash__(self):
        return 1

    def __eq__(self, other):
        t = Mutates.target
        if t is not None and self.k == 'm':
            Mutates.target = None
            t.add(Plain(0))
            t.add(Mutates('z'))
            t.discard(other)
        return self is other


def mutation(n):
    out = []
    for op in ('add', 'in', 'discard'):
        s = set()
        a = Mutates('a')
        s.add(a)
        for i in range(n):
            s.add(Mutates(i))
        Mutates.target = s
        m = Mutates('m')
        if op == 'add':
            s.add(m)
            r = m in s
        elif op == 'in':
            r = m in s
        else:
            s.discard(m)
            r = None
        Mutates.target = None
        out.append((op, r, len(s), sorted(map(str, keys(s)))))
    return out


def removed(n):
    s = {Key(i) for i in range(n)}
    s.remove(Key(1))
    try:
        s.remove(Key(1))
    except KeyError as e:
        missing = e.args
    p = Plain(7)
    t = {p}
    t.remove(p)
    try:
        t.remove(p)
    except KeyError as e:
        missing2 = type(e.args[0]).__name__
    return keys(s), missing, missing2, len(t)


def face(n):
    # given to C code: CPython's set, in its order
    s = {Key(i) for i in range(n)}
    s.discard(Key(2))
    s.add('s')
    c = s.copy()
    p = Plain(1)
    t = {p, Key(1)}
    f = frozenset(t)
    return (keys(c), keys(s), len(f), p in f, Key(1) in f, Key(3) in s,
            's' in c, sorted(map(repr, keys(s))))


def iterated(n):
    # hashes apart: what collides is call_order's
    s = set()
    for i in range(n):
        s.add(Key(i, i))
        s.add(Plain(i))
        s.add('i%d' % i)
    total = 0
    for x in s:
        total += x.k if not isinstance(x, str) else 1000
    return total, len(s)


CASES = [
    ('strs', "[(0,), (3,), (40,)]", {}),
    ('by_id', "[(0,), (5,), (60,)]", {}),
    ('by_id_mixed', "[(0,), (20,)]", {}),
    ('python_hash', "[(1,), (30,)]", {}),
    ('call_order', "[(1,), (6,), (30,), (60,)]", {}),
    ('same_object', "[(1,), (12,)]", {}),
    ('errors', "[(1,)]", {}),
    ('mutation', "[(0,), (3,), (12,)]", {}),
    ('removed', "[(3,), (20,)]", {}),
    ('face', "[(3,), (20,)]", {}),
    ('iterated', "[(0,), (4,), (30,)]", {}),
]
