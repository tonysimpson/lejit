# Instances of classes with __slots__ kept virtual or compact, as plain
# classes' are: their members read and written, unset ones giving
# CPython's AttributeError (or a default to getattr and hasattr), deleted,
# reached through the class's member descriptors, shadowed by a subclass's
# class attribute or a subclass's slot of the same name, mixed with
# __dict__ and __weakref__, inherited, given a new __class__, copied,
# pickled, sized and read from a frame.
import copy, gc, pickle, sys, weakref
from fractions import Fraction


class P:
    __slots__ = ('x', 'y')

    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __add__(self, o):
        return P(self.x + o.x, self.y + o.y)

    def __eq__(self, o):
        return type(o) is P and (self.x, self.y) == (o.x, o.y)

    def __reduce__(self):
        return (P, (self.x, self.y))


class Half:
    __slots__ = ('a', 'b')

    def __init__(self, a, both):
        self.a = a
        if both:
            self.b = a + 1


def err(f, *args):
    try:
        return ('ok', f(*args))
    except Exception as e:
        return (type(e).__name__, str(e))


def adds(n):
    a = P(0, 0)
    for i in range(n):
        a = a + P(i, 1)
    return a.x, a.y


def unset_reads(n):
    out = []
    for i in range(n):
        h = Half(i, i % 2)
        out.append((h.a, getattr(h, 'b', None), hasattr(h, 'b')))
        try:
            out.append(h.b)
        except AttributeError as e:
            out.append(str(e))
    return out


def deletes(n):
    out = []
    for i in range(n):
        p = P(i, i)
        del p.y
        out.append((p.x, hasattr(p, 'y')))
        try:
            del p.y
        except AttributeError as e:
            out.append(str(e))
        p.y = -i
        out.append(p.y)
    return out


def other_names(n):
    out = []
    for i in range(n):
        p = P(i, i)
        try:
            p.z = 1
        except AttributeError as e:
            out.append(str(e))
        out.append(err(getattr, p, "__dict__"))
        out.append(introspected(p))
    return out


def introspected(p):
    # not compiled: it names vars and dir
    return err(vars, p), [n for n in dir(p) if not n.startswith('__')]


def descriptors(n):
    out = [type(P.x).__name__, P.x.__name__, P.x.__objclass__ is P]
    for i in range(n):
        p = P(i, 0)
        P.y.__set__(p, i * 2)
        out.append((P.x.__get__(p, P), p.y))
        P.x.__delete__(p)
        out.append(err(P.x.__get__, p, P))
    return out


class Shadow(P):
    __slots__ = ()
    x = 'class'


class Again(P):
    __slots__ = ('x',)


def shadowed(n):
    out = []
    for i in range(n):
        s = Shadow(i, i)
        out.append(err(getattr, s, "x"))
    for i in range(n):
        a = Again(i, i)
        P.x.__set__(a, 'base')
        out.append((a.x, P.x.__get__(a, P), a.y))
    return out


class WithDict:
    __slots__ = ('x', '__dict__')

    def __init__(self, x):
        self.x = x
        self.extra = x + 1


class Sub(P):
    def __init__(self, x, y):
        P.__init__(self, x, y)
        self.z = x * y


class More(P):
    __slots__ = ('z',)

    def __init__(self, x, y):
        P.__init__(self, x, y)
        self.z = x - y


def mixed(n):
    out = []
    for i in range(n):
        w = WithDict(i)
        s = Sub(i, 2)
        m = More(i, 3)
        out.append((w.x, w.extra, w.__dict__, s.x, s.z, s.__dict__,
                    m.x, m.y, m.z, err(getattr, m, "__dict__")))
    return out


class Base:
    __slots__ = ('x',)


class Open(Base):
    x = 'class'

    def __init__(self, v):
        self.x = v
        self.y = v + 1


def member_and_dict_names(n):
    out = []
    for i in range(n):
        o = Open(i)
        out.append((o.x, o.y, o.__dict__, err(Base.x.__get__, o, Open)))
        Base.x.__set__(o, 'member')
        out.append((o.x, Base.x.__get__(o, Open)))
        del o.x
        out.append((o.x, o.__dict__))
    return out


class Tracked(P):
    def __init__(self, x, y, z):
        P.__init__(self, x, y)
        self.z = z


def mixed_tree(n):
    head = None
    for i in range(n):
        head = Tracked(i, head, [i])
    total = 0
    node = head
    while node is not None:
        total += node.x + node.z[0]
        node = node.y
    kept = [head]
    return total, sorted(kept[0].__dict__), gc.collect() >= 0


class Weak:
    __slots__ = ('v', '__weakref__')

    def __init__(self, v):
        self.v = v


def weak_slots(n):
    out = []
    log = []
    for i in range(n):
        w = Weak(i)
        r = weakref.ref(w, lambda ref: log.append(i))
        out.append(r() is w)
        out.append(r().v)
        del w
        out.append(r())
    out.append(len(log))
    for i in range(n):
        out.append(err(weakref.ref, P(i, i)))
    return out


class Q:
    __slots__ = ('x', 'y')


def class_assign(n):
    out = []
    for i in range(n):
        p = P(i, i + 1)
        p.__class__ = Q
        out.append((type(p).__name__, p.x, p.y))
        p.__class__ = P
        out.append(p == P(i, i + 1))
        try:
            p.__class__ = Weak
        except TypeError as e:
            out.append(str(e))
    return out


def copies(n):
    out = []
    for i in range(n):
        p = P(i, [i])
        c = copy.copy(p)
        d = copy.deepcopy(p)
        out.append((c.x, c.y is p.y, d.y == p.y, d.y is p.y))
        q = pickle.loads(pickle.dumps(p))
        out.append(q == p)
        h = Half(i, False)
        out.append(err(lambda: copy.copy(h).b))
    return out


def sizes(n):
    out = []
    for i in range(n):
        p = P(i, i)
        out.append(sys.getsizeof(p) == sys.getsizeof(P(0, 0)))
        out.append(gc.is_tracked(p))
        out.append(len(gc.get_referents(p)) >= 1)
    return out


def frame_read(n):
    out = []
    for i in range(n):
        p = P(i, -i)
        f = sys._getframe()
        q = f.f_locals['p']
        out.append((q.x, q.y))
    return out


class Node:
    __slots__ = ('value', 'next')

    def __init__(self, value, next):
        self.value = value
        self.next = next


def linked(n):
    head = None
    for i in range(n):
        head = Node(i, head)
    total = 0
    node = head
    while node is not None:
        total += node.value
        node.value = 0
        node = node.next
    kept = [head, head.next]
    return total, kept[0].value, kept[1].next.value


def object_new(n):
    out = []
    for i in range(n):
        p = object.__new__(P)
        out.append(err(getattr, p, "x"))
        p.x = i
        out.append((p.x, getattr(p, 'y', 'unset')))
    return out


class Mangled:
    __slots__ = ('__secret', 'open')

    def __init__(self, s):
        self.__secret = s
        self.open = s + 1

    def secret(self):
        return self.__secret


def mangled(n):
    out = []
    for i in range(n):
        m = Mangled(i)
        out.append((m.secret(), m.open, m._Mangled__secret))
    return out


def fractions(n):
    t = Fraction(0)
    for i in range(1, n):
        t = t + Fraction(1, i)
    return t


def maybe_unset(n):
    out = []
    for i in range(n):
        h = Half(i, i % 3 == 0)
        if i % 2:
            h.b = 'set'
        out.append(getattr(h, 'b', 'unset'))
    return out


try:
    import dataclasses

    @dataclasses.dataclass(slots=True)
    class DataSlots:
        x: int
        y: int = 0
except TypeError:  # no slots= before 3.10
    DataSlots = None


def dataclass_slots(n):
    if DataSlots is None:
        return None
    out = []
    for i in range(n):
        d = DataSlots(i)
        out.append((d.x, d.y, d == DataSlots(i, 0), repr(d)))
    return out


def fresh_slot_classes(n):
    # a class made per pass, often where the last one was freed, with its
    # slots named and ordered differently each time; instances made real
    out = []
    for i in range(n):
        names = ('a', 'b', 'c') if i % 2 else ('c', 'a')
        C = type('C%d' % (i % 3), (), {'__slots__': names})
        o = C()
        o.a = i
        o.c = -i
        held = [o]
        out.append((type(held[0]).__name__, o.a, o.c, getattr(o, 'b', None)))
        del C, o, held
        gc.collect()
    return out


CASES = [
    ('adds', [(5,), (200,)], {}),
    ('unset_reads', [(6,)], {}),
    ('deletes', [(4,)], {}),
    ('other_names', [(3,)], {}),
    ('descriptors', [(3,)], {}),
    ('shadowed', [(3,)], {}),
    ('mixed', [(3,)], {}),
    ('member_and_dict_names', [(3,)], {}),
    ('mixed_tree', [(40,)], {}),
    ('weak_slots', [(3,)], {}),
    ('class_assign', [(3,)], {}),
    ('copies', [(3,)], {}),
    ('sizes', [(3,)], {}),
    ('frame_read', [(3,)], {}),
    ('linked', [(50,)], {}),
    ('object_new', [(3,)], {}),
    ('mangled', [(3,)], {}),
    ('fractions', [(30,)], {}),
    ('maybe_unset', [(12,)], {}),
    ('dataclass_slots', [(3,)], {}),
    ('fresh_slot_classes', [(12,)],
     {'compiles_each_call': 'it makes new classes on every call, and code '
                            'compiled for them goes with them'}),
]
