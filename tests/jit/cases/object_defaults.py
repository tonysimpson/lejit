# Calls of object's own methods, however reached (explicit, an alias,
# super(), cls.__new__), which compiled code makes as the default operation
# they stand for: x.__class__ as type(x); object.__init__ with no other
# argument as None, and with more as CPython's errors; object.__setattr__
# from a closure's cell (frozen dataclasses); object.__new__(cls) as LeJIT's
# own instance; and the call of a class with a __new__ of its own, then its
# __init__ as type_call runs it. Each must give what CPython gives:
# results, which __init__ runs, and CPython's errors and messages.
import abc
import dataclasses
import weakref


def err(f):
    try:
        return ('ok', f())
    except Exception as e:
        return (type(e).__name__, str(e))


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def same(self, other):
        return other.__class__ is self.__class__

    def name(self):
        return self.__class__.__name__


class SubPoint(Point):
    pass


class Masked:
    @property
    def __class__(self):
        return int


class Proxy:
    def __init__(self, target):
        object.__setattr__(self, 'target', target)

    def __getattribute__(self, name):
        if name == '__class__':
            return object.__getattribute__(self, 'target').__class__
        return object.__getattribute__(self, name)


# x.__class__ read on new instances, real ones, builtins, a class that
# overrides it as a property and a proxy that answers for it
def class_reads(n):
    out = []
    kept = Point(0, 0)
    for i in range(n):
        p = Point(i, 1)
        s = SubPoint(i, 2)
        out.append((p.__class__.__name__, s.name(), p.same(s), p.same(kept),
                    kept.__class__ is Point, (i).__class__, 'x'.__class__,
                    Masked().__class__, Proxy(s).__class__,
                    Point.__class__, type(p) is p.__class__))
    return out


class Base:
    def __init__(self):
        super().__init__()
        self.base = 1


class Mixin:
    def __init__(self):
        super().__init__()
        self.mixin = 2


class Both(Mixin, Base):
    def __init__(self, v):
        super().__init__()
        self.v = v


class Explicit:
    def __init__(self, v):
        object.__init__(self)
        self.v = v


init_alias = object.__init__


class Aliased:
    def __init__(self, v):
        init_alias(self)
        self.v = v


class OnlyInit:
    def __init__(self):
        pass


class Neither:
    pass


class OwnNew:
    def __new__(cls, *args):
        return object.__new__(cls)


# object.__init__: through cooperative super(), explicitly and by an
# alias; with more arguments, CPython's errors, which depend on the
# class's own __init__ and __new__
def object_init(n):
    out = []
    for i in range(n):
        b = Both(i)
        out.append((b.v, b.mixin, b.base, Explicit(i).v, Aliased(i).v))
        out.append(err(lambda: object.__init__(OnlyInit(), 1)))
        out.append(err(lambda: object.__init__(Neither(), 1)))
        out.append(err(lambda: object.__init__(Neither(), x=1)))
        out.append(err(lambda: object.__init__(OwnNew(), 1)))
        out.append(err(lambda: object.__init__()))
        out.append(err(lambda: object.__init__(Neither())))
    return out


@dataclasses.dataclass(frozen=True)
class Frozen:
    x: int
    y: str = 'y'


try:
    @dataclasses.dataclass(frozen=True, slots=True)
    class FrozenSlots:
        x: int
except TypeError:  # no slots=True before 3.10
    @dataclasses.dataclass(frozen=True)
    class FrozenSlots:
        __slots__ = ('x',)
        x: int


@dataclasses.dataclass
class Plain:
    x: int
    y: list = dataclasses.field(default_factory=list)


# frozen dataclasses' __init__ calls object.__setattr__ from a cell
def dataclasses_made(n):
    out = []
    for i in range(n):
        f = Frozen(i)
        out.append((f.x, f.y, f == Frozen(i), FrozenSlots(i).x, Plain(i).x))
        out.append(err(lambda: setattr(f, 'x', 1)))
    return out


class Made:
    def __init__(self, a):
        self.a = a

    @classmethod
    def raw(cls, a):
        self = object.__new__(cls)
        self.a = a
        return self

    @classmethod
    def by_super(cls, a):
        self = super(Made, cls).__new__(cls)
        self.a = a
        return self

    @classmethod
    def by_zero_super(cls, a):
        self = super().__new__(cls)
        self.a = a
        return self

    @classmethod
    def by_class(cls, a):
        self = cls.__new__(cls)
        self.a = a
        return self


class MadeSub(Made):
    pass


class Slotted:
    __slots__ = ('a',)

    def __init__(self, a):
        self.a = a


class Abstract(abc.ABC):
    @abc.abstractmethod
    def f(self):
        pass


class AbstractSet:
    pass


AbstractSet.__abstractmethods__ = frozenset({'f'})


# object.__new__(cls) explicit, through super() with two arguments and
# none, and as cls.__new__; its errors
def object_new(n):
    out = []
    for i in range(n):
        out.append((Made.raw(i).a, Made.by_super(i).a, Made.by_zero_super(i).a,
                    Made.by_class(i).a, type(MadeSub.raw(i)).__name__,
                    type(MadeSub.by_super(i)).__name__))
        out.append(err(lambda: type(object.__new__(Slotted)).__name__))
        out.append(err(lambda: type(object.__new__(OnlyInit)).__name__))
        out.append(err(lambda: object.__new__(OnlyInit, 1).__class__))
        out.append(err(lambda: object.__new__(Neither, 1)))
        out.append(err(lambda: object.__new__(OwnNew, 1)))
        out.append(err(lambda: object.__new__(Abstract)))
        out.append(err(lambda: object.__new__(AbstractSet)))
        out.append(err(lambda: object.__new__(int)))
        out.append(err(lambda: object.__new__(1)))
        out.append(err(lambda: object.__new__()))
    return out


class Frac:
    __slots__ = ()

    def __new__(cls, n, d=1):
        self = super(Frac, cls).__new__(cls)
        return self


class Value:
    def __new__(cls, n, d=1):
        self = super().__new__(cls)
        self.n = n
        self.d = d
        return self

    def __add__(self, other):
        return Value(self.n * other.d + other.n * self.d, self.d * other.d)


class ValueInit(Value):
    def __init__(self, n, d=1):
        self.inited = (n, d)


class ValueNoInit:
    def __new__(cls, *args):
        return super().__new__(cls)


class ReturnsOther:
    def __new__(cls, x):
        return x

    def __init__(self, x):
        raise AssertionError('not called')


class Child:
    def __init__(self, x):
        self.child = x


class ReturnsChild:
    def __new__(cls, x):
        return object.__new__(ReturnsChildSub)

    def __init__(self, x):
        self.parent = x


class ReturnsChildSub(ReturnsChild):
    def __init__(self, x):
        self.sub = x


class ReturnsStranger:
    def __new__(cls, x):
        return Child(x)

    def __init__(self, x):
        raise AssertionError('not called')


class InitReturns:
    def __new__(cls, x):
        return super().__new__(cls)

    def __init__(self, x):
        return x


class SlotsNew:
    __slots__ = ('a', '__weakref__')

    def __new__(cls, a):
        self = super().__new__(cls)
        self.a = a
        return self


class WeakNew:
    def __new__(cls, a):
        self = super().__new__(cls)
        self.a = a
        return self


class ChangesInit:
    def __new__(cls, x):
        cls.__init__ = lambda self, x: setattr(self, 'late', x)
        return super().__new__(cls)


class Meta(type):
    def __call__(cls, *args):
        return ('meta', cls.__name__, args)


class WithMeta(metaclass=Meta):
    def __new__(cls, *args):
        raise AssertionError('not called')


class Subclassed:
    seen = []

    def __init_subclass__(cls, **kw):
        Subclassed.seen.append(cls.__name__)

    def __new__(cls, x):
        self = super().__new__(cls)
        self.x = x
        return self


class AbstractNew(abc.ABC):
    def __new__(cls, x):
        return super().__new__(cls)

    @abc.abstractmethod
    def f(self):
        pass


class ABCNew(abc.ABC):
    def __new__(cls, x):
        self = super().__new__(cls)
        self.x = x
        return self

    def __init__(self, x):
        self.y = x + 1


# its __new__ becomes a data descriptor, which slot_tp_new's lookup on a
# class finds before the class's own
class LaterMeta(type):
    pass


class MetaLater(metaclass=LaterMeta):
    def __new__(cls, x):
        self = super().__new__(cls)
        self.x = x
        return self


def plain_new(cls, x):
    self = object.__new__(cls)
    self.plain = x
    return self


class LateNew:
    pass


LateNew.__new__ = plain_new


# the call of a class with a __new__ of its own: __new__ then __init__ as
# type_call runs them, whatever __new__ returns
def class_new_calls(n):
    out = []
    total = Value(0)
    for i in range(n):
        total = total + Value(i, 2)
        v = ValueInit(i, 3)
        out.append((v.n, v.d, v.inited, type(ValueNoInit(i, 2)).__name__,
                    ReturnsOther(i), ReturnsOther('s')))
        r = ReturnsChild(i)
        out.append((type(r).__name__, getattr(r, 'sub', None),
                    getattr(r, 'parent', None)))
        out.append(ReturnsStranger(i).child)
        out.append(err(lambda: InitReturns(i)))
        out.append(err(lambda: InitReturns(None).__class__.__name__))
        s = SlotsNew(i)
        w = weakref.ref(s)
        out.append((s.a, w() is s, WeakNew(i).a, weakref.ref(WeakNew(i))() is None))
        c = ChangesInit(i)
        out.append(getattr(c, 'late', None))
        out.append(WithMeta(i))
        out.append((Subclassed(i).x, list(Subclassed.seen)))
        out.append(err(lambda: AbstractNew(i)))
        out.append(LateNew(i).plain)
        a = ABCNew(i)
        out.append((a.x, a.y))
        if i == n - 1:
            LaterMeta.__new__ = property(lambda c: lambda k, *a: ('later', a))
        out.append(err(lambda: MetaLater(i).x))
        out.append(err(lambda: Value()))
        out.append(err(lambda: ValueNoInit.__new__()))
        out.append(err(lambda: type(Frac(1)).__name__))
    return (total.n, total.d, out)


class Node:
    def __init__(self, v):
        self.v = v

    def mro(self):
        return 'own mro'

    def __repr__(self):
        return 'Node(%r)' % self.v


class Leaf(Node):
    def __init__(self, v):
        Node.__init__(self, v)
        object.__init__(self)
        self.leaf = True


# loads from a class of a name type has too: the class's own first, as
# type_getattro, unless type's is a data descriptor
def class_loads(n):
    out = []
    for i in range(n):
        leaf = Leaf(i)
        out.append((leaf.v, leaf.leaf, Leaf.mro(leaf), Node.__repr__(leaf),
                    Neither.__init__ is object.__init__,
                    Neither.__new__ is object.__new__, Node.__name__,
                    Neither.mro(), Leaf.__new__(Leaf).__class__.__name__,
                    Neither.__repr__(Neither())[:16]))
    return out


class ExcessNew:
    def __new__(cls, *args):
        return super().__new__(cls, *args)


class ExcessNewInit:
    def __new__(cls, *args):
        return super().__new__(cls, *args)

    def __init__(self, *args):
        pass


# object.__new__ given more than the class: CPython's errors, which depend
# on the class's own __new__ and __init__
def excess_new(n):
    out = []
    for i in range(n):
        out.append(err(lambda: ExcessNew(i)))
        out.append(err(lambda: type(ExcessNew()).__name__))
        out.append(err(lambda: ExcessNewInit(i)))
    return out


CASES = [
    ('class_reads', [(3,)], {}),
    ('object_init', [(3,)], {}),
    ('dataclasses_made', [(3,)], {}),
    ('object_new', [(3,)], {}),
    ('class_new_calls', [(3,)], {}),
    ('excess_new', [(3,)], {}),
    ('class_loads', [(3,)], {}),
]
