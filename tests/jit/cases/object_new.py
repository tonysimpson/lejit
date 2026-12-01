# Instances of classes with object's __new__, made by compiled code and
# made real (Objects/ptypeobject.c:psyco_object_new_checked): their
# attributes, dicts and sizes as CPython makes them, with many instances
# of one class, weak references, the collector's tracking, __slots__, and
# CPython's error for an abstract class.
import gc
import sys
import weakref


class Vec:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class Empty:
    pass


class Slots:
    __slots__ = ('a', 'b')

    def __init__(self, a):
        self.a = a


class SlotsDict:
    __slots__ = ('a', '__dict__')

    def __init__(self, a):
        self.a = a
        self.b = a + 1


class Sub(Vec):
    seen = []

    def __init_subclass__(cls, **kw):
        Sub.seen.append(cls.__name__)


class SubSub(Sub):
    def __init__(self, x):
        super().__init__(x, -x)
        self.z = x * 2


class Abstract:
    pass


Abstract.__abstractmethods__ = frozenset({'f'})


class Many:
    def __init__(self, i):
        for k in range(i % 12):
            setattr(self, 'a%d' % k, k)


def show(o):
    d = getattr(o, '__dict__', None)
    return (type(o).__name__, sorted(d.items()) if d is not None else None,
            gc.is_tracked(o), sys.getsizeof(o))


# instances kept, so they are made real
def kept(n):
    keep = []
    for i in range(n):
        keep.append(Vec(i, -i))
        keep.append(Empty())
        keep.append(Slots(i))
        keep.append(SlotsDict(i))
        keep.append(SubSub(i))
    return [show(o) for o in keep] + [Sub.seen]


# many instances of one class, with more attributes than the class keys
# had when it was made
def many(n):
    keep = []
    for i in range(n):
        keep.append(Many(i))
    later = Many(11)
    later.extra = 1
    keep.append(later)
    out = []
    for m in keep:
        out.append(sorted(m.__dict__.items()))
    return out


# weak references to instances made in the loop, and their deaths
def weak(n):
    out = []
    for i in range(n):
        v = Vec(i, i)
        r = weakref.ref(v)
        out.append(r() is v)
        del v
        out.append(r() is None)
        e = Empty()
        e.v = Vec(i, 0)
        out.append(weakref.ref(e.v)().x)
    return out


# an empty instance's dict, made after it is real
def dicts(n):
    out = []
    for i in range(n):
        e = Empty()
        d = e.__dict__
        d['k'] = i
        out.append((e.k, gc.is_tracked(e)))
    return out


def errors(n):
    out = []
    for _ in range(n):
        try:
            out.append(Abstract())
        except TypeError as e:
            out.append(str(e))
    return out


CASES = [
    ('kept', [(4,)], {}),
    ('many', [(40,)], {}),
    ('weak', [(5,)], {}),
    ('dicts', [(5,)], {}),
    ('errors', [(2,)], {}),
]
