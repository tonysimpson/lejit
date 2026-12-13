# reversed() of anything but a range: an exact list's reverse iterator and
# reversed's own object for a sequence, each stepped by compiled code, and
# __reversed__ called for anything else; the objects and errors CPython's.
import pickle


class Node:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def undo_list(n):
    # the list and its tuples are made in the loop and read backwards
    total = 0
    for i in range(n):
        undo = [(i & 7, Node(i, 1)), (2, Node(1, i & 3))]
        undo.append((3, Node(0, 0)))
        for a, node in reversed(undo):
            total += a * 10 + node.y
    return total


def list_iterator(n):
    lst = [(i, i * 2) for i in range(n)]
    r = reversed(lst)
    out = [type(r).__name__, r.__length_hint__(), next(r, None),
           r.__length_hint__(), r.__reduce__()[1:]]
    del lst[-2:]
    out += [r.__length_hint__(), list(r), r.__reduce__()[1:],
            r.__length_hint__(), next(r, 'end')]
    return out


def list_mutated(n):
    # the length is read at every step, as listreviter_next reads it
    m = list(range(n))
    acc = []
    for x in reversed(m):
        acc.append(x)
        if x == n - 2:
            m.append(99)
            del m[:2]
    grown = [1, 2, 3]
    r = reversed(grown)
    next(r)
    grown.clear()
    grown.extend([7, 8, 9, 10])
    return acc, list(r)


def set_state(n):
    out = []
    for state in (1, -5, n + 10, 0, True):
        r = reversed(list(range(n)))
        r.__setstate__(state)
        out.append(list(r))
    t = reversed(tuple(range(n)))
    t.__setstate__(1)
    out.append(list(t))
    for bad in ('x', 2**70):
        try:
            reversed([1]).__setstate__(bad)
        except (TypeError, OverflowError) as e:
            out.append((type(e).__name__, str(e)))
    ended = reversed([1])
    list(ended)
    ended.__setstate__(0)
    out.append((list(ended), ended.__reduce__()[1:]))
    return out


def sequences(n):
    t = tuple(range(n))
    r = reversed(t)
    out = [type(r).__name__, list(r), list(reversed('abc' * n)),
           bytes(reversed(b'xyz')), sum(reversed(t))]
    r = reversed(t)
    next(r, None)
    out += [r.__length_hint__(), r.__reduce__()[1:],
            pickle.loads(pickle.dumps(r)).__reduce__()[1:]]
    list(r)
    out += [r.__reduce__()[1:], r.__length_hint__()]
    return out


class Seq:
    def __init__(self, n, fail_at=None):
        self.n = n
        self.fail_at = fail_at
        self.log = []

    def __len__(self):
        self.log.append('len')
        return self.n

    def __getitem__(self, i):
        self.log.append(i)
        if i == self.fail_at:
            raise IndexError(i)
        return i * 10


class StopsSeq(Seq):
    def __getitem__(self, i):
        if i == 1:
            raise StopIteration
        return i


class BadItem(Seq):
    def __getitem__(self, i):
        raise KeyError(i)


class NoLen:
    def __getitem__(self, i):
        return i


def user_sequences(n):
    q = Seq(n, 1)
    out = [list(reversed(q)), q.log]
    q = Seq(n)
    r = reversed(q)
    out += [type(r).__name__, r.__length_hint__(), list(r), q.log]
    out.append(list(reversed(StopsSeq(n))))
    try:
        list(reversed(BadItem(n)))
    except KeyError as e:
        out.append(('KeyError', e.args))
    try:
        reversed(NoLen())
    except TypeError as e:
        out.append(str(e))
    return out


class Rev:
    def __reversed__(self):
        return iter(['b', 'a'])


class RevNone:
    __reversed__ = None


class RevNotImplemented:
    def __reversed__(self):
        return NotImplemented


class RevReturnsNone:
    def __reversed__(self):
        return None


class RevStatic:
    @staticmethod
    def __reversed__():
        return 'static'


class RevGetattr:
    # __reversed__ is looked up on the type, not the instance
    def __getattr__(self, name):
        return lambda: 'instance'

    def __len__(self):
        return 0


class SubList(list):
    def __len__(self):
        return 99

    def __getitem__(self, i):
        return 'sub'


class SubTuple(tuple):
    def __getitem__(self, i):
        return ('sub', i)


class OwnReversed(list):
    def __reversed__(self):
        return iter('own')


class NamedRev:
    pass


def dunder_reversed(n):
    out = [list(reversed(Rev())), reversed(RevNotImplemented()),
           reversed(RevReturnsNone()), reversed(RevStatic())]
    try:
        reversed(RevNone())
    except TypeError as e:
        out.append(str(e))
    try:
        reversed(RevGetattr())
    except TypeError as e:
        out.append(str(e))
    s = SubList(range(n))
    r = reversed(s)
    out += [type(r).__name__, list(r), list(reversed(SubTuple((1, 2)))),
            list(reversed(OwnReversed([1, 2])))]
    NamedRev.__name__ = 'x' * 300
    try:
        reversed(NamedRev())
    except TypeError as e:
        out.append(str(e))
    return out


def dicts(n):
    d = {i: -i for i in range(n)}
    out = []
    for view in (d, d.keys(), d.values(), d.items()):
        try:
            r = reversed(view)
        except TypeError as e:
            out.append(str(e))
            continue
        out.append((type(r).__name__, list(r)))
    return out


def errors(n):
    out = []
    for args, kwargs in [((), {}), (([], []), {}), (([],), {'x': 1}),
                         ((), {'sequence': [1]}), ((n,), {}),
                         ((iter([n]),), {}), (({n},), {}), ((None,), {})]:
        try:
            reversed(*args, **kwargs)
        except TypeError as e:
            out.append(str(e))
    return out


def objects(n):
    r = reversed([n, 2])
    t = reversed((n, 2))
    lri = type(r)
    try:
        lri([1])
    except TypeError as e:
        made = str(e)
    return (repr(r).split(' at ')[0], repr(t).split(' at ')[0],
            isinstance(r, reversed), isinstance(t, reversed), type(t) is reversed,
            lri.__name__, made, sorted(reversed([3, n, 1])),
            n in reversed([n]), dict(reversed([(1, 2), (3, 4)])),
            list(zip(reversed([1, 2]), reversed('ab'))))


CASES = [
    ('undo_list', "[(0,), (1,), (50,)]", {}),
    ('list_iterator', "[(0,), (1,), (6,)]", {}),
    ('list_mutated', "[(6,)]", {}),
    ('set_state', "[(4,)]", {}),
    ('sequences', "[(0,), (3,)]", {}),
    ('user_sequences', "[(4,)]", {}),
    ('dunder_reversed', "[(3,)]", {}),
    ('dicts', "[(3,)]", {}),
    ('errors', "[(3,)]", {}),
    ('objects', "[(5,)]", {}),
]
