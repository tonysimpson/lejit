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
    return seen == o, o.x


def caught_locals(n):
    o = C()
    o.x = n
    try:
        1 / (n - n)
    except ZeroDivisionError as e:
        f = e.__traceback__.tb_frame
        return f.f_locals['o'] == o, attrs(f.f_locals['o'])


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
    return values_of(o)


def keys_reserved(n):
    # names join the class's names; how much room each instance keeps
    # (sys.getsizeof) is sized when it is made real, so isn't compared
    for i in range(n):
        o = Reserved()
        o.p = i
    o = Reserved()
    for name in 'abcdef':
        setattr(o, name, 1)
    return attrs(o)


# whether an instance keeps its attributes in its values, not in a dict
try:
    from _testinternalcapi import has_inline_values
except ImportError:
    def has_inline_values(o):
        return values_of(o) is not None


class WideBase:
    def __init__(self, n):
        self.a0 = n; self.a1 = n; self.a2 = n; self.a3 = n; self.a4 = n
        self.a5 = n; self.a6 = n; self.a7 = n; self.a8 = n; self.a9 = n
        self.a10 = n; self.a11 = n; self.a12 = n; self.a13 = n


class WideMiddle(WideBase):
    def __init__(self, n):
        super().__init__(n)
        self.b0 = n; self.b1 = n; self.b2 = n; self.b3 = n; self.b4 = n
        self.b5 = n; self.b6 = n; self.b7 = n; self.b8 = n; self.b9 = n


class Wide(WideMiddle):
    def __init__(self, n):
        super().__init__(n)
        self.c0 = n; self.c1 = n; self.c2 = n

    def __del__(self):
        pass


def keys_room_kept(n):
    # names its base classes set join the class's names as the instance
    # is made: every one still fits in the values of the instance
    o = Wide(n)
    return has_inline_values(o), len(attrs(o))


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


# id() of a virtual instance is an int that keeps the instance virtual
# until the int leaves compiled code
def id_compared(n):
    a = C()
    a.x = n
    b = C()
    b.x = n
    i = id(a)
    return (i == id(a), i != id(b), (id(a) < id(b)) != (id(b) < id(a)),
            a.x + b.x)


def id_offset(n):
    o = C()
    o.x = n
    p = id(o) + 16
    q = 8 + p - 24
    return (q == id(o), p > id(o), p - 16 == id(o),
            ctypes.cast(q, ctypes.py_object).value is o,
            ctypes.cast(p - 16, ctypes.py_object).value.x)


def id_constant(n):
    o = C()
    o.x = n
    return (id(o) & 0) + (id(o) * 0), (id(o) & 15) == (id(o) & 15), o.x


def id_two_pointers(n):
    a = C()
    a.x = n
    b = C()
    b.x = n + 1
    d = id(a) - id(b)
    s = id(a) + id(b)
    return (d != 0, s - id(b) == id(a),
            ctypes.cast(id(a), ctypes.py_object).value is a,
            ctypes.cast(s - id(a), ctypes.py_object).value.x)


def id_other_ops(n):
    o = C()
    o.x = n
    i = id(o)
    return (hash(i) == hash(id(o)), -i == -id(o), bool(i), i % 7 == id(o) % 7,
            i // 16 == id(o) >> 4, float(i) == float(id(o)),
            divmod(i, 16) == divmod(id(o), 16), str(i) == str(id(o)))


def id_memo(n):
    memo = {}
    o = C()
    o.x = n
    memo[id(o)] = o
    return memo[id(o)] is o, id(o) in memo, len(memo)


def id_of(o):
    return id(o)


def id_returned(n):
    o = C()
    o.x = n
    i = id_of(o)
    return i == id(o), ctypes.cast(i, ctypes.py_object).value is o


def id_frame_read(n):
    o = C()
    o.x = n
    i = id(o) + 0
    seen = sys._getframe().f_locals['i']
    return seen == id(o), ctypes.cast(seen, ctypes.py_object).value is o


def id_outlives(n):
    o = C()
    o.x = n
    i = id(o)
    w = weakref.ref(o)
    del o
    return w() is None, i != 0


def id_in_loop(n):
    a = 0
    first = None
    for k in range(n):
        o = C()
        o.x = k
        i = id(o) if k % 3 else k
        if k % 3 and i == id(o):
            a += 1
        if first is None:
            first = o
            j = id(o)
    return a, j == id(first), ctypes.cast(j, ctypes.py_object).value is first


def id_kept_in_loop(n):
    o = C()
    o.x = n
    i = id(o)
    a = 0
    for k in range(n):
        a += (i + k) - k == id(o)
        i = i + 1 - 1
    return a, i == id(o), ctypes.cast(i, ctypes.py_object).value is o


def id_in_container(n):
    o = C()
    o.x = n
    t = (id(o), o)
    l = [id(o)]
    return t[0] == id(o), l[0] == id(t[1]), t[1] is o


# a class's layout: a name keeps the slot it first took in any instance;
# each instance keeps the order it set its own names in
class Optional:
    y = -1

    def __init__(self, x, y=None):
        self.x = x
        if y is not None:
            self.y = y


def default_skips(n):
    a = 0
    kept = []
    for i in range(n):
        p = Optional(i) if i % 3 else Optional(i, i * 2)
        a += p.x + p.y
        if i < 6:
            kept.append(p)
    return a, [attrs(p) for p in kept]


class Ordered:
    def __init__(self, first, a, b):
        if first:
            self.a = a
            self.b = b
        else:
            self.b = b
            self.a = a


def set_orders(n):
    a = 0
    kept = []
    for i in range(n):
        o = Ordered(i % 2, i, 2)
        o.c = 3
        a += o.a + o.b + o.c
        if i < 4:
            kept.append(o)
    return a, [attrs(o) for o in kept]


class Grows:
    pass


def gains_name(n, late):
    # a store of a name no instance has set yet, after the code compiled
    a = 0
    kept = []
    for i in range(n):
        o = Grows()
        o.p = i
        if late and i >= n - 3:
            o.q = i
            kept.append(o)
        a += o.p
    return a, [attrs(o) for o in kept]


class Meta(type):
    pass


class MetaMade(metaclass=Meta):
    def __init__(self, x):
        self.x = x


def meta_call(*args):
    return 'called'


def meta_call_changes(n):
    out = []
    for changed in (False, True, False):
        if changed:
            Meta.__call__ = meta_call
        a = []
        for i in range(n):
            o = MetaMade(i)
            a.append(o if isinstance(o, str) else o.x)
        if changed:
            del Meta.__call__
        out.append(a[-3:])
    return out


class NewOverridden:
    def __init__(self, x):
        self.x = x


def new_made(cls, *args):
    o = object.__new__(cls)
    o.made = 1
    return o


def give_new():
    if '__new__' not in vars(NewOverridden):
        NewOverridden.__new__ = new_made


def new_changes(n):
    # the class gains a __new__ on the first call, after the loop compiled
    out = []
    for changed in (False, True):
        if changed:
            give_new()
        a = 0
        for i in range(n):
            o = NewOverridden(i)
            a += o.x
        out.append((a, attrs(o)))
    return out


class ReturnsLate:
    def __init__(self, n):
        self.x = n
        return n if n == 7 else None


def init_returns_late(n):
    a = 0
    for i in range(n):
        try:
            a += ReturnsLate(i).x
        except TypeError as e:
            a += 1000
            err = str(e)
    return a, err


CASES = [
    ('default_skips', "[(100,)]", {}),
    ('set_orders', "[(100,)]", {}),
    ('gains_name', "[(50, False), (50, True)]", {}),
    ('meta_call_changes', "[(30,)]", {}),
    ('new_changes', "[(30,)]", {}),
    ('init_returns_late', "[(20,)]", {}),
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
    ('traced', "[(3,)]",
     {'skip': 'a compact instance made before tracemalloc.start() and '
              'made real after it is traced when made real, on some '
              'versions'}),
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
    ('keys_room_kept', "[(3,), (4,)]", {}),
    ('id_stable', "[(3,)]", {}),
    ('id_repr', "[(3,)]", {}),
    ('id_hash', "[(3,)]", {}),
    ('id_cast', "[(3,)]", {}),
    ('id_is', "[(3,)]", {}),
    ('id_dies_virtual', "[(1000,)]", {}),
    ('id_many', "[(500,)]", {}),
    ('id_traced', "[(3,)]", {}),
    ('id_seen_by_gc', "[(3,)]", {}),
    ('id_compared', "[(3,)]", {}),
    ('id_offset', "[(3,)]", {}),
    ('id_constant', "[(3,)]", {}),
    ('id_two_pointers', "[(3,)]", {}),
    ('id_other_ops', "[(3,)]", {}),
    ('id_memo', "[(3,)]", {}),
    ('id_returned', "[(3,)]", {}),
    ('id_frame_read', "[(3,)]", {}),
    ('id_outlives', "[(3,)]", {}),
    ('id_in_loop', "[(100,)]", {}),
    ('id_kept_in_loop', "[(100,)]", {}),
    ('id_in_container', "[(3,)]", {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, DEAD
CASES = marked(CASES, {
    'traceback_locals': DEAD,
    'init_raises': DEAD,
})
