# `x in o`, `x not in o` and hash(o) of an instance whose class defines
# __contains__ or __hash__ in Python: the method is called as compiled code,
# and its result treated as typeobject.c's slot_sq_contains and
# slot_tp_hash treat it, with CPython's exceptions and messages; a
# __contains__ or __hash__ set to None raises CPython's TypeError. The
# fallbacks (iteration by __iter__ or __getitem__), and such instances as
# dict keys and set members, give CPython's results with each method called
# as often.
import traceback


def contains(o, x):
    return x in o


def not_contains(o, x):
    return x not in o


def hashed(o):
    return hash(o)


def attempt(f, *args):
    try:
        return f(*args)
    except Exception as e:
        return type(e).__name__, str(e)


class Truthy:
    def __init__(self, v):
        self.v = v

    def __bool__(self):
        return self.v


class Box:
    def __init__(self, r):
        self.r = r

    def __contains__(self, x):
        return self.r


def contains_results():
    results = [True, False, 0, 1, 2, -1, '', 'x', [], [0], None,
               Truthy(True), Truthy(False), Truthy(3)]
    return [(attempt(contains, Box(r), 1), attempt(not_contains, Box(r), 1))
            for r in results]


class Range:
    def __init__(self, n):
        self.n = n

    def __contains__(self, x):
        return 0 <= x < self.n


def count_in(n):
    total = 0
    for i in range(n):
        if i in Range(n // 2):
            total += 1
        if i not in Range(n // 3):
            total += 2
    return total


class NoContains:
    __contains__ = None

    def __iter__(self):
        yield 1


class NoHash:
    __hash__ = None


class EqOnly:
    def __init__(self, a):
        self.a = a

    def __eq__(self, o):
        return isinstance(o, EqOnly) and o.a == self.a


class Hashable:
    def __hash__(self):
        return 1


class HashNoneSub(Hashable):
    __hash__ = None


def none_methods():
    return [attempt(contains, NoContains(), 1),
            attempt(not_contains, NoContains(), 1), attempt(hashed, NoHash()),
            attempt(hashed, EqOnly(1)), attempt(hashed, HashNoneSub()),
            attempt(hashed, []), attempt(hashed, {}), attempt(hashed, set())]


class Hashes:
    def __init__(self, h):
        self.h = h

    def __hash__(self):
        return self.h


class IntSub(int):
    def __hash__(self):
        return 99


def hash_results():
    results = [0, 7, -1, -2, 2**62, 2**63 - 1, 2**63, -2**63, -2**63 - 1,
               2**100, -2**100, True, False, IntSub(5), IntSub(-1), 3.0,
               '3', None, b'']
    return [attempt(hashed, Hashes(v)) for v in results]


def sum_hashes(n):
    total = 0
    for i in range(n):
        total += hash(Hashes(i)) - hash(Hashes(-1))
    return total


class ById:
    def __hash__(self):
        return id(self)


def id_hashes(n):
    same = 0
    for i in range(n):
        o = ById()
        same += hash(o) == id(o)
        same += hash(o) - id(o)
    return same


class Raises:
    def __contains__(self, x):
        raise KeyError('contains')

    def __hash__(self):
        raise KeyError('hash')


def raised_tracebacks():
    out = []
    for f in (contains, hashed):
        try:
            f(Raises(), 1) if f is contains else f(Raises())
        except KeyError as e:
            tb = traceback.extract_tb(e.__traceback__)
            out.append((str(e), [(t.name, t.line) for t in tb]))
    return out


def bad_hash_traceback():
    try:
        hashed(Hashes(1.5))
    except TypeError as e:
        tb = traceback.extract_tb(e.__traceback__)
        return str(e), [(t.name, t.line) for t in tb]


class Changing:
    def __contains__(self, x):
        return True

    def __hash__(self):
        return 5


Changing_contains = Changing.__contains__
Changing_hash = Changing.__hash__


def changed_mid_loop(n):
    o = Changing()
    out = []
    for i in range(n):
        h = attempt(hashed, o)
        out.append((attempt(contains, o, i), h if h in (5, 6) else
                    h == object.__hash__(o) or h))
        if i == 2:
            Changing.__contains__ = lambda self, x: False
            Changing.__hash__ = lambda self: 6
        elif i == 4:
            Changing.__contains__ = None
            Changing.__hash__ = None
        elif i == 6:
            del Changing.__contains__, Changing.__hash__
    Changing.__contains__ = Changing_contains
    Changing.__hash__ = Changing_hash
    return out


class Base:
    def __contains__(self, x):
        return x == 1

    def __hash__(self):
        return 11


class Sub(Base):
    pass


class SubOwn(Base):
    def __contains__(self, x):
        return super().__contains__(x) or x == 2

    def __hash__(self):
        return super().__hash__() + 1


def subclasses():
    return [(contains(o, 2), hashed(o)) for o in (Base(), Sub(), SubOwn())]


class NotFunction:
    __contains__ = staticmethod(lambda x: x == 3)
    __hash__ = staticmethod(lambda: 4)


class Bound:
    def contains(self, x):
        return x == 5

    def hash(self):
        return 6


Bound.__contains__ = Bound().contains
Bound.__hash__ = Bound().hash


def not_functions():
    return [attempt(contains, NotFunction(), 3),
            attempt(hashed, NotFunction()), attempt(contains, Bound(), 5),
            attempt(hashed, Bound())]


class Iterates:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        for i in range(self.n):
            yield i


class Indexes:
    def __init__(self, n):
        self.n = n

    def __getitem__(self, i):
        if i >= self.n:
            raise IndexError
        return i


class Neither:
    pass


class Weird:
    def __eq__(self, o):
        raise ValueError('eq')

    __hash__ = None


def fallbacks():
    return [contains(Iterates(4), 3), contains(Iterates(4), 4),
            not_contains(Iterates(4), 4), contains(Indexes(4), 2),
            contains(Indexes(4), 9), not_contains(Indexes(4), 9),
            attempt(contains, Neither(), 1), attempt(contains, Iterates(2),
                                                     Weird()),
            attempt(contains, Indexes(2), Weird())]


CALLS = []


class Key:
    def __init__(self, a):
        self.a = a

    def __hash__(self):
        CALLS.append(('hash', self.a))
        return self.a % 3

    def __eq__(self, o):
        CALLS.append(('eq', self.a, getattr(o, 'a', o)))
        return isinstance(o, Key) and o.a == self.a

    def __repr__(self):
        return 'Key(%d)' % self.a


def keys():
    del CALLS[:]
    d = {Key(1): 'one', Key(4): 'four'}
    s = {Key(2), Key(5)}
    r = [Key(1) in d, Key(7) in d, d.get(Key(4)), d.get(Key(3), 'none'),
         attempt(lambda: d[Key(10)]), d[Key(1)], Key(2) in s, Key(8) in s,
         Key(9) not in s, len({Key(1): 1, Key(1): 2})]
    d[Key(6)] = 'six'
    s.add(Key(6))
    r += [sorted(k.a for k in d), sorted(k.a for k in s),
          attempt(lambda: {NoHash(): 1}), attempt(lambda: {EqOnly(1)}),
          attempt(lambda: NoHash() in {}), attempt(lambda: EqOnly(1) in set())]
    return r, CALLS[:]


CASES = [
    ('contains_results', [()], {}),
    ('count_in', [(30,)], {}),
    ('none_methods', [()], {}),
    ('hash_results', [()], {}),
    ('sum_hashes', [(1000,)], {}),
    ('id_hashes', [(100,)], {}),
    ('raised_tracebacks', [()], {}),
    ('bad_hash_traceback', [()], {}),
    ('changed_mid_loop', [(9,)], {}),
    ('subclasses', [()], {}),
    ('not_functions', [()], {}),
    ('fallbacks', [()], {}),
    ('keys', [()], {}),
]
