# Instances of plain classes made by a class call and filled by attribute
# stores in the same code, which compiled code keeps virtual: every way
# Python can see one finds the object CPython would have made, with its
# attributes in the order they were set. Classes with __slots__, their own
# __getattribute__ or __setattr__, or a __del__ give the same results.
import ctypes, gc, sys, tracemalloc, weakref


class C:
    pass


class Other:
    pass


class WithDefault:
    x = 5

    def total(self):
        return self.x + self.y


class Slotted:
    __slots__ = ('x', 'y')


class Shown:
    def __getattribute__(self, name):
        return 'shown ' + name


class Doubled:
    def __setattr__(self, name, value):
        object.__setattr__(self, name, value * 2)


DELETED = []


class Keyed:
    pass


class Reserved:
    pass


Reserved().p = 0


class Finalised:
    def __del__(self):
        DELETED.append(self.x)


class Toggled:
    pass


def attrs(o):
    return list(o.__dict__.items())


def plain_loop(n):
    a = 0
    for i in range(n):
        o = C()
        o.x = i
        o.y = 2
        a += o.x + o.y
    return a


def escapes(n):
    kept = []
    for i in range(n):
        o = C()
        o.y = i
        o.x = i * 2
        o.y = i * 3
        kept.append(o)
    return [(type(o).__name__, attrs(o)) for o in kept]


def dict_written(n):
    o = C()
    o.x = n
    d = o.__dict__
    d['y'] = n + 1
    return o.y, sorted(d)


def carried(n):
    o = C()
    o.s = 0
    for i in range(n):
        o.s = o.s + i
    return o.s


def chain(n):
    node = None
    for i in range(n):
        new = C()
        new.value = i
        new.next = node
        node = new
    count = 0
    while node is not None:
        count += node.value
        node = node.next
    return count


def nested(n):
    o = C()
    o.inner = C()
    o.inner.v = n
    o.t = (n, o.inner.v * 1.5)
    return o.inner.v, o.t, sorted(o.__dict__)


def seen_by_gc(n):
    o = C()
    o.x = n
    return any(x is o for x in gc.get_objects()), o.x


def peek():
    return sys._getframe(1).f_locals


def frame_changes(n):
    o = C()
    o.x = n
    seen = peek()['o']
    seen.x = n * 10
    return seen is o, o.x


def caught_locals(n):
    o = C()
    o.x = n
    try:
        1 / (n - n)
    except ZeroDivisionError as e:
        f = e.__traceback__.tb_frame
        return f.f_locals['o'] is o, attrs(f.f_locals['o'])


def raises(n):
    o = C()
    o.x = n
    1 / (n - n)


def traceback_locals(n):
    try:
        raises(n)
    except ZeroDivisionError as e:
        return attrs(e.__traceback__.tb_next.tb_frame.f_locals['o'])


def identity(n):
    o = C()
    o.x = n
    p = o
    q = C()
    q.x = n
    return o is p, o is q, id(o) == id(p), o == p, o.x == q.x


def weakly_held(n):
    o = C()
    o.x = n
    r = weakref.ref(o)
    return r() is o, r().x


def class_assigned(n):
    o = C()
    o.x = n
    o.__class__ = Other
    return type(o).__name__, o.x


class Made:
    def __init__(self, n):
        self.x = n


def refcount(n):
    # as one made by __init__, which is real from the start
    o = C()
    o.x = n
    m = Made(n)
    return sys.getrefcount(o) - sys.getrefcount(m)


def traced(n):
    before = C()
    before.x = n
    tracemalloc.start()
    try:
        after = C()
        after.x = n
        return (tracemalloc.get_object_traceback(before) is None,
                tracemalloc.get_object_traceback(after) is not None)
    finally:
        tracemalloc.stop()


def resumed_traced(n):
    seen = []

    def tracer(frame, event, arg):
        if event == 'line' and 'o' in frame.f_locals:
            seen.append(sorted(frame.f_locals['o'].__dict__))
        return tracer

    o = C()
    o.x = n
    sys._getframe().f_trace = tracer
    sys.settrace(tracer)
    try:
        o.y = n + 1
        r = o.x + o.y
    finally:
        sys.settrace(None)
    return r, seen[:2]


def missing(n):
    o = C()
    o.x = n
    try:
        return o.y
    except AttributeError as e:
        return str(e)


def deleted(n):
    o = C()
    o.x = n
    o.y = n
    del o.x
    try:
        return o.x
    except AttributeError as e:
        return str(e), attrs(o)


def class_default(n):
    o = WithDefault()
    first = o.x
    o.x = n
    o.y = 1
    return first, o.x, o.total(), WithDefault.x


def property_added(n):
    o = C()
    o.x = n
    before = o.x
    C.x = property(lambda self: 'property')
    try:
        during = o.x
    finally:
        del C.x
    return before, during, o.x


def not_plain(n):
    s = Slotted()
    s.x = n
    s.y = n + 1
    g = Shown()
    g.x = n
    d = Doubled()
    d.x = n
    f = Finalised()
    f.x = n
    del f
    return s.x + s.y, g.x, d.x, attrs(d), DELETED[-1]


def toggled(n):
    # the class changes between calls: the code compiled for one state
    # must give the other's result
    if n % 2:
        Toggled.__setattr__ = lambda self, k, v: object.__setattr__(
            self, k, v + 100)
    elif '__setattr__' in Toggled.__dict__:
        del Toggled.__setattr__
    o = Toggled()
    o.x = n
    return o.x


def returned(n):
    o = C()
    o.x = n
    o.items = [n]
    return o


def from_returned(n):
    o = returned(n)
    return o.x, o.items, sorted(o.__dict__)


def self_held(n):
    o = C()
    o.x = n
    o.me = o
    a = C()
    b = C()
    a.b = b
    b.a = a
    b.v = n
    return o.me is o, o.me.x, a.b.a is a, a.b.v


def gen_body(n):
    for i in range(n):
        o = C()
        o.x = i
        yield o.x
        o.y = i
        yield o


def gen_paused(n):
    g = gen_body(n)
    first = next(g)
    seen = sorted(g.gi_frame.f_locals['o'].__dict__)
    rest = [v if isinstance(v, int) else (v.x, v.y) for v in g]
    return first, seen, rest


def gen_consumed(n):
    total = 0
    found = []
    for v in gen_body(n):
        if isinstance(v, int):
            total += v
        else:
            found.append(any(x is v for x in gc.get_objects()))
    return total, found


# Instances made by a class call whose __init__ is compiled into it: kept
# virtual while __init__ fills them, and after it


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def init_loop(n):
    a = 0
    for i in range(n):
        p = Point(i, 2)
        a += p.x + p.y
    return a


def init_escapes(n):
    kept = []
    for i in range(n):
        kept.append(Point(i, i * 2))
    return [attrs(p) for p in kept]


class ReturnsOne:
    def __init__(self, n):
        self.x = n
        return 1


class ReturnsArg:
    def __init__(self, n):
        self.x = n
        return n


def init_returns(n):
    out = []
    for cls, arg in ((ReturnsOne, n), (ReturnsArg, None), (ReturnsArg, n)):
        try:
            out.append(attrs(cls(arg)))
        except TypeError as e:
            out.append(str(e))
    return out


class Raises:
    def __init__(self, n):
        self.x = n
        self.y = 1 // (n - n)


def init_raises(n):
    try:
        Raises(n)
    except ZeroDivisionError as e:
        tb = e.__traceback__
        while tb.tb_next is not None:
            tb = tb.tb_next
        self = tb.tb_frame.f_locals['self']
        return tb.tb_frame.f_code.co_name, type(self).__name__, attrs(self)


class Becomes:
    def __init__(self, n):
        self.x = n
        self.__class__ = Other
        self.y = n + 1


def init_class_assigned(n):
    o = Becomes(n)
    return type(o).__name__, attrs(o), o.x + o.y


HELD = []


class Holds:
    def __init__(self, n):
        self.x = n
        self.me = self
        HELD.append(self)
        self.y = n + 1


def init_stores_self(n):
    del HELD[:]
    o = Holds(n)
    return o.me is o, HELD[0] is o, len(HELD), attrs(o)[0], o.y


def look(o):
    return sorted(o.__dict__)


class Calls:
    def __init__(self, n):
        self.x = n
        self.seen = look(self)
        self.y = n


def init_calls(n):
    o = Calls(n)
    return o.seen, attrs(o)


class Keywords:
    def __init__(self, *args, **kw):
        self.args = args
        self.n = len(kw)
        self.seen = sorted(kw.items())


def init_keywords(n):
    out = []
    for i in range(n):
        o = Keywords(i, a=i, b=2)
        out.append((attrs(o), look(o)))
    return out


class Big:
    def __init__(self, n):
        for i in range(n):
            setattr(self, 'a%d' % i, i)


def init_not_inlined(n):
    o = Big(n)
    o.z = n
    return attrs(o)


class Section:
    def __init__(self, owner):
        self.owner = owner
        self.items = []


class Owner:
    def __init__(self):
        self.root = Section(self)


def list_field_stored(n):
    # made real where it is stored, with a virtual list as an attribute
    holder = C()
    o = C()
    o.items = [n]
    holder.o = o
    owners = [Owner() for i in range(n)]
    return (holder.o.items, [w.root.owner is w for w in owners],
            owners[0].root.items, items_of(Section(n)), items_of(o))


def items_of(o):
    return o.items


def list_field(n):
    # made real with a virtual list as an attribute: where it is stored,
    # and where it is passed to a call
    holder = C()
    o = C()
    o.items = [n]
    holder.o = o
    p = C()
    p.items = [n, n]
    return holder.o.items, items_of(p)


def function_field(n):
    # made real with a function made here as an attribute
    o = C()

    def f(a):
        return a + n
    o.f = f
    keys = sorted(items_of_dict(o))
    return o.f is f, o.__dict__['f'] is f, o.f(1), keys


def items_of_dict(o):
    return o.__dict__


def method_field(n):
    # made real with a bound method as an attribute, as
    # test_xml_etree's writer.write = raw.write
    raw = []
    o = C()
    o.write = raw.append
    o.seekable = lambda: True
    keys = sorted(items_of_dict(o))
    o.write(n)
    return raw, o.seekable(), keys


# what an instance's own storage shows of its class's shared names
try:
    from _testinternalcapi import get_object_dict_values as values_of
except ImportError:
    def values_of(o):
        return None


def keys_kept(n):
    # names stored into an instance that dies still join the class's names
    for i in range(n):
        o = Keyed()
        o.p = i
        o.q = i
    o = Keyed()
    o.r = 1
    return values_of(o), sys.getsizeof(o.__dict__)


def keys_reserved(n):
    # each instance made keeps room for one more name, until one is left
    for i in range(n):
        o = Reserved()
        o.p = i
    o = Reserved()
    for name in 'abcdef':
        setattr(o, name, 1)
    return values_of(o), sys.getsizeof(o.__dict__), attrs(o)


# id() of a virtual instance is the address it has once real
def held(o):
    return [o]


def id_stable(n):
    o = C()
    o.x = n
    i = id(o)
    kept = held(o)
    return i == id(kept[0]), i == id(o), kept[0].x


def id_repr(n):
    o = C()
    o.x = n
    i = id(o)
    return repr(o) == '<%s.C object at %#x>' % (__name__, i)


def pointer_hash(i):
    bits = 8 * ctypes.sizeof(ctypes.c_void_p)
    h = ((i >> 4) | (i << (bits - 4))) & ((1 << bits) - 1)
    if h >= 1 << (bits - 1):
        h -= 1 << bits
    return -2 if h == -1 else h


def id_hash(n):
    o = C()
    o.x = n
    i = id(o)
    return hash(o) == pointer_hash(i)


def id_cast(n):
    o = C()
    o.x = n
    seen = ctypes.cast(id(o), ctypes.py_object).value
    return seen is o, seen.x


def id_is(n):
    a = C()
    a.x = n
    b = C()
    b.x = n
    p = a
    return id(a) == id(p), id(a) != id(b), a is p, a is not b, id(a) == id(held(a)[0])


def id_dies_virtual(n):
    total = 0
    for k in range(n):
        o = C()
        o.x = k
        total += o.x + (id(o) & 0)
    return total


def id_many(n):
    # more than a page of slots, all freed, then again
    rounds = []
    for r in range(3):
        objs = []
        ids = []
        for k in range(n):
            o = C()
            o.x = k
            ids.append(id(o))
            objs.append(o)
        rounds.append((len(set(ids)) == n,
                       all(id(o) == i for o, i in zip(objs, ids)),
                       sum(o.x for o in objs)))
        del objs
    return rounds


def id_traced(n):
    tracemalloc.start()
    try:
        o = C()
        o.x = n
        i = id(o)
        return (tracemalloc.get_object_traceback(o) is not None,
                i == id(o))
    finally:
        tracemalloc.stop()


def id_seen_by_gc(n):
    o = C()
    o.x = n
    i = id(o)
    return any(x is o for x in gc.get_objects()), i == id(o)


CASES = [
    ('plain_loop', "[(1000,)]", {}),
    ('escapes', "[(3,)]", {}),
    ('dict_written', "[(3,)]", {}),
    ('carried', "[(100,)]", {}),
    ('chain', "[(50,)]", {}),
    ('nested', "[(3,)]", {}),
    ('seen_by_gc', "[(3,)]", {}),
    ('frame_changes', "[(3,)]", {}),
    ('caught_locals', "[(3,)]", {}),
    ('traceback_locals', "[(3,)]", {}),
    ('identity', "[(3,)]", {}),
    ('weakly_held', "[(3,)]", {}),
    ('class_assigned', "[(3,)]", {}),
    ('refcount', "[(3,)]", {}),
    ('traced', "[(3,)]", {}),
    ('resumed_traced', "[(3,)]", {}),
    ('missing', "[(3,)]", {}),
    ('deleted', "[(3,)]", {}),
    ('class_default', "[(3,)]", {}),
    ('property_added', "[(3,)]", {}),
    ('not_plain', "[(3,)]", {}),
    ('toggled', "[(1,), (2,), (3,), (4,)]", {}),
    ('from_returned', "[(3,)]", {}),
    ('self_held', "[(3,)]", {}),
    ('gen_paused', "[(3,)]", {}),
    ('gen_consumed', "[(3,)]", {}),
    ('init_loop', "[(1000,)]", {}),
    ('init_escapes', "[(3,)]", {}),
    ('init_returns', "[(3,)]", {}),
    ('init_raises', "[(3,)]", {}),
    ('init_class_assigned', "[(3,)]", {}),
    ('init_stores_self', "[(3,)]", {}),
    ('init_calls', "[(3,)]", {}),
    ('init_keywords', "[(3,)]", {}),
    ('init_not_inlined', "[(3,)]", {}),
    ('list_field_stored', "[(3,)]", {}),
    ('list_field', "[(3,)]", {}),
    ('function_field', "[(3,)]", {}),
    ('method_field', "[(3,)]", {}),
    ('keys_kept', "[(3,), (3,)]", {}),
    ('keys_reserved', "[(40,)]", {}),
    ('id_stable', "[(3,)]", {}),
    ('id_repr', "[(3,)]", {}),
    ('id_hash', "[(3,)]", {}),
    ('id_cast', "[(3,)]", {}),
    ('id_is', "[(3,)]", {}),
    ('id_dies_virtual', "[(1000,)]", {}),
    ('id_many', "[(500,)]", {}),
    ('id_traced', "[(3,)]", {}),
    ('id_seen_by_gc', "[(3,)]", {}),
]
