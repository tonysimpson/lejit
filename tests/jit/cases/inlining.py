# Bodies of up to 16 instructions that make code, with no loop or join, are
# inlined into their compiled caller: their results, errors, tracebacks and
# frames must be CPython's.
import sys, traceback, weakref
from not_inlined import not_inlined


def eval_a(i, j):                      # 8 operations
    return 1.0 / ((i + j) * (i + j + 1) // 2 + i + 1)


def sums(n):
    t = 0.0
    for i in range(n):
        for j in range(n):
            t += eval_a(i, j) * j
    return t


class Vec:
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z

    def dot(self, other):              # 11 operations
        return self.x * other.x + self.y * other.y + self.z * other.z


def dots(n):
    a = Vec(1.5, 2, 3)
    b = Vec(4, 5.5, 6)
    t = 0
    for i in range(n):
        t += a.dot(b)
        b.x = i                        # an int after a float
    return t


def divide(a, b, c):                   # raises inside the inlined body
    return (a + b) * (a - b) // (c - 1) + a * b


def errors(n):
    out = []
    for i in range(n):
        try:
            out.append(divide(i, 2, i % 3))
        except ZeroDivisionError as e:
            tb = e.__traceback__
            names = []
            while tb is not None:
                names.append((tb.tb_frame.f_code.co_name,
                              tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno))
                tb = tb.tb_next
            out.append(names)
    return out


def locals_at_raise(a, b):             # its frame's locals, from a traceback
    s = a * b + a
    return s // (b - b)


def traceback_locals(n):
    out = []
    for i in range(n):
        try:
            locals_at_raise(i, 3)
        except ZeroDivisionError as e:
            f = e.__traceback__.tb_next.tb_frame
            out.append(sorted(f.f_locals.items()))
    return out


def caller_frame(a, b):                # reads its caller's frame
    t = a * b - a + b
    return t, sys._getframe(1).f_code.co_name, sys._getframe(0).f_lineno


def frames(n):
    return [caller_frame(i, i + 1) for i in range(n)]


def kw_body(a, b=2, *more, c=3, **rest):
    return a * b + c + len(more) + len(rest)


def kw_into(a, b, **rest):             # **rest is a new dict each call
    rest['seen'] = a + b
    return rest


def star_calls(n):
    out = []
    d = {'c': 5}
    for i in range(n):
        t = (i, i + 1)
        out.append(kw_body(*t, **d))
        out.append(kw_body(*t, **{'c': i, 'z': 1}))
        e = {'b': i}
        r = kw_into(i, **e)
        out.append((sorted(r.items()), r is e, sorted(e.items())))
    return out


def attr_sum(o):                       # promotes o's type inside the body
    return o.real + o.imag


def promoted(n):
    t = 0
    for i in range(n):
        for o in (i, i * 0.5, complex(i, 1), True):
            t += attr_sum(o)
    return t


class Box:
    def get(self, k):                  # a method's body
        return self.v * k

    def __init__(self, v):
        self.v = v


def methods(n):
    b = Box(3)
    t = 0
    for i in range(n):
        t += b.get(i) + Box.get(b, 2)
    return t


def step(t, i):
    return (t * 7 + i) % 1009


# enough inlined bodies in one function that its code fills buffers, some
# of which end inside a body
exec("def many_bodies(n):\n    t = 0\n    for i in range(n):\n" +
     "".join("        t = step(t, i + %d)\n" % k for k in range(300)) +
     "    return t\n")


# Special methods inlined into the operator, len() or class call that
# called them: what the slot function does with the result (NotImplemented,
# the reflected method, __init__'s None) follows the body, in CPython's
# order.
class Vec:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __add__(self, o):
        return Vec(self.x + o.x, self.y + o.y)

    def __sub__(self, o):
        return Vec(self.x - o.x, self.y - o.y)

    def __mul__(self, k):
        return Vec(self.x * k, self.y * k)

    def __rmul__(self, k):
        return Vec(k * self.x, k * self.y)

    def __iadd__(self, o):
        self.x += o.x
        self.y += o.y
        return self


def vectors(n):
    a = Vec(1.0, 2.0)
    b = Vec(0.5, -1.0)
    out = []
    for i in range(n):
        c = (a + b) * 2.0 - 3 * b
        c += a
        out.append((c.x, c.y))
    return out


class Declines:
    def __add__(self, o):
        return NotImplemented

    def __radd__(self, o):
        return NotImplemented


class Reflects:
    def __radd__(self, o):
        return ('radd', type(o).__name__)


class Plain:
    pass


class Both:
    def __add__(self, o):
        return 'Both.add' if isinstance(o, int) else NotImplemented

    def __radd__(self, o):
        return 'Both.radd'


class Sub(Both):                       # its reflected method goes first
    def __radd__(self, o):
        return 'Sub.radd'


def attempt(f, *args):
    try:
        return f(*args)
    except Exception as e:
        return type(e).__name__, str(e)


def add(a, b):
    return a + b


def iadd(a, b):
    a += b
    return a


def mul(a, b):
    return a * b


class ListDeclines(list):
    def __add__(self, o):
        return NotImplemented

    def __mul__(self, o):
        return NotImplemented

    def __iadd__(self, o):
        return NotImplemented


class AddOnly:
    def __init__(self, v):
        self.v = v

    def __add__(self, o):
        return AddOnly(self.v + o)


def not_implemented(n):
    out = []
    for i in range(n):
        out.append([attempt(add, x, y) for x, y in (
            (Declines(), Reflects()), (Declines(), Declines()),
            (Declines(), Plain()), (1, Reflects()), (Both(), 1),
            (Both(), Both()), (Both(), Sub()), (Sub(), Both()),
            (Both(), Declines()), (Plain(), Declines()))])
        out.append(attempt(add, ListDeclines([1]), [2]))
        out.append(attempt(mul, ListDeclines([1]), 2))
        out.append(attempt(iadd, ListDeclines([1]), [3]))
        out.append(attempt(iadd, Declines(), 1))
        out.append(iadd(AddOnly(i), 2).v)
    return out


class Other:
    def __radd__(self, o):
        return 'Other.radd'


class Moved:
    def __radd__(self, o):
        return 'Moved.radd'


class Renames:
    def __add__(self, o):
        self.__class__ = Renamed
        return NotImplemented


class Renamed:
    pass


class MovesOther:
    def __add__(self, o):
        o.__class__ = Moved
        return NotImplemented


def class_assigned(n):
    out = []
    for i in range(n):
        a = Renames()
        out.append((attempt(add, a, Other()), type(a).__name__))
        b = Other()
        out.append((attempt(add, MovesOther(), b), type(b).__name__))
    return out


class InitReturns:
    def __init__(self, v):
        self.v = v
        return v


class InitRaises:
    last = None

    def __init__(self, v):
        InitRaises.last = weakref.ref(self)
        self.v = 1 / v


def inits(n):
    out = []
    for i in range(n):
        out.append(attempt(InitReturns, None).v)
        out.append(attempt(InitReturns, i))
    return out


class Raises:
    def __add__(self, o):
        return o / 0

    def __len__(self):
        return {}['k']


def traceback_names(f, *args):
    try:
        f(*args)
    except Exception as e:
        return type(e).__name__, [t.name for t in
                                  traceback.extract_tb(e.__traceback__)]


def special_tracebacks():
    return [traceback_names(add, Raises(), 1),
            traceback_names(add, Declines(), Raises()),
            traceback_names(len, Raises()),
            traceback_names(InitRaises, 0), InitRaises.last()]


class Frames:
    def __add__(self, o):
        return NotImplemented

    def __radd__(self, o):
        f = sys._getframe()
        return f.f_code.co_name, f.f_back.f_code.co_name, f.f_lineno > 0


def reflected_frames(n):
    return [Plain() + Frames() for i in range(n)] + [Frames() + Frames()]


EVENTS = []


def tracer(frame, event, arg):
    EVENTS.append((frame.f_code.co_name, event))
    return tracer


class StartsTracing:
    def __add__(self, o):
        sys.settrace(tracer)
        return NotImplemented

    def __radd__(self, o):
        return 'radd'


def tracing_started_inside():
    del EVENTS[:]
    r = StartsTracing() + StartsTracing()
    m = 1
    sys.settrace(None)
    return r, m, EVENTS[:]



# Frames inlined in inlined frames, up to three deep: f's body is inlined
# into its caller, g's into f's and h's into g's.
def nest_h(a, b):
    return a * b - 1


def nest_g(a, b):
    return nest_h(a + 1, b) + a


def nest_f(a, b):
    return nest_g(a, b * 2) * 3


def nested(n):
    t = 0
    for i in range(n):
        t += nest_f(i, i + 1)
    return t


class Num:                             # __init__ inlined inside __add__
    def __init__(self, v):
        self.v = v

    def __add__(self, o):
        return Num(self.v + o.v)


def nested_init(n):
    a = Num(1)
    for i in range(n):
        a += Num(i)
    return a.v


def raise_h(a, b):
    return a // b


def raise_g(a, b):
    return raise_h(a, b - 1) + 1


def raise_f(a, b):
    return raise_g(a + 1, b) * 2


def nested_tracebacks(n):
    out = []
    for i in range(n):
        try:
            out.append(raise_f(i, i % 2))
        except ZeroDivisionError as e:
            tb = e.__traceback__
            names = []
            while tb is not None:
                f = tb.tb_frame
                names.append((f.f_code.co_name,
                              tb.tb_lineno - f.f_code.co_firstlineno,
                              sorted(f.f_locals.items())
                              if f.f_code is not CODE else None))
                tb = tb.tb_next
            out.append(names)
    return out


CODE = nested_tracebacks.__code__


class InitDivides:
    def __init__(self, v):
        self.v = 1 // v


class AddsInit:
    def __init__(self, v):
        self.v = v

    def __add__(self, o):
        return InitDivides(self.v - o.v)


def nested_special_raises(n):
    out = []
    for i in range(n):
        try:
            out.append(AddsInit(i) + AddsInit(1))
            out[-1] = out[-1].v
        except ZeroDivisionError as e:
            tb = e.__traceback__
            names = []
            while tb is not None:
                names.append(tb.tb_frame.f_code.co_name)
                tb = tb.tb_next
            out.append(names)
    return out


def frame_seen(f):                     # called, not inlined, at depth 4
    return (f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
            sorted(kv for kv in f.f_locals.items() if kv[0] != 'f'))


def frames_h(a):
    f = sys._getframe()
    return frame_seen(f), frame_seen(f.f_back), frame_seen(f.f_back.f_back)


def frames_g(a):
    b = a * 2
    return frames_h(b + 1)


def frames_f(a):
    c = a - 1
    return frames_g(c)


def nested_frames(n):
    return [frames_f(i) for i in range(n)]


def depth_getframe_h(a):
    return sys._getframe(2).f_locals['c'] + a, sys._getframe(3).f_code.co_name


def depth_getframe_g(a):
    return depth_getframe_h(a * 3)


def depth_getframe_f(a):
    c = a + 1
    return depth_getframe_g(c)


def nested_getframe_depths(n):
    return [depth_getframe_f(i) for i in range(n)]


NEST_EVENTS = []


def nest_tracer(frame, event, arg):
    NEST_EVENTS.append((frame.f_code.co_name, event))
    return nest_tracer


def traces_h(a):
    sys.settrace(nest_tracer)
    return a + 1


def traces_g(a):
    return traces_h(a) * 2


def traces_f(a):
    return traces_g(a) - 1


def tracing_started_nested():
    del NEST_EVENTS[:]
    r = traces_f(3)
    m = r + 1
    sys.settrace(None)
    return r, m, NEST_EVENTS[:]


@not_inlined
def rec_base():
    return 0


def rec_c(n):
    return rec_through(n - 1) + 1


def rec_b(n):
    return rec_c(n) + 1


def rec_a(n):
    return rec_b(n) + 1


# RecursionError comes near the limit with three frames inlined at
# every level, and with the deepest three inlined and calling nothing
def rec_through(n):                   # three inlined frames a level
    if not n:
        return rec_base()
    return rec_a(n)


def leaf_c(n):
    return n + 1


def leaf_b(n):
    return leaf_c(n) + 1


def leaf_a(n):
    return leaf_b(n) + 1


def rec_to_leaf(n):                   # the deepest frames inlined, calling
    if n:                             # nothing
        return rec_to_leaf(n - 1)
    return leaf_a(n)


# RecursionError may come a few levels off CPython's depth, up to the
# inlining depth: whether the Python levels on the stack where it came are
# within 8 of the limit
def rec_deepest(f):
    n = 1
    while True:
        try:
            f(n)
        except RecursionError as e:
            levels = 0
            tb = e.__traceback__
            while tb is not None:
                levels += 1
                tb = tb.tb_next
            frame = sys._getframe().f_back
            while frame is not None:
                levels += 1
                frame = frame.f_back
            rec_deepest.near = abs(levels - sys.getrecursionlimit()) <= 8
            return n
        n += 1


def nested_recursion_depth():
    old = sys.getrecursionlimit()
    try:
        sys.setrecursionlimit(200)
        through = rec_deepest(rec_through)
        out = [rec_deepest.near, rec_deepest(rec_through) == through]
        leaf = rec_deepest(rec_to_leaf)
        out += [rec_deepest.near, rec_deepest(rec_to_leaf) == leaf]
        return out
    finally:
        sys.setrecursionlimit(old)

class Order:
    def __init__(self, qty, price):
        self.qty = qty
        self.price = price

    def total(self):
        return self.qty * self.price


def past_the_cap(n):
    """calls inlined in blocks made after the loop head's cap: the locals
    take more forms than it compiles blocks for (a constant, an int, a
    float, None, a string, an instance)"""
    forms = [0, 7, 2.5, None, 'x', Order(1, 2.0), -3, 1 << 70]
    out = []
    held = 0
    for i in range(n):
        held = forms[i % len(forms)]
        o = Order(i, 1.5)
        out.append((o.total(), type(held).__name__))
        if i % 3 == 0:
            held = Order(i, -1.0)
            out.append(held.total())
    return out


CASES = [
    ('star_calls', [(6,)], {}),
    ('promoted', [(20,)], {}),
    ('methods', [(30,)], {}),
    ('many_bodies', [(4,)], {}),
    ('sums', [(30,)], {}),
    ('dots', [(50,)], {}),
    ('errors', [(7,)], {}),
    ('traceback_locals', [(4,)], {}),
    ('frames', [(5,)], {}),
    ('vectors', [(20,)], {}),
    ('not_implemented', [(3,)], {}),
    ('class_assigned', [(3,)], {}),
    ('inits', [(3,)], {}),
    ('special_tracebacks', [()], {}),
    ('reflected_frames', [(3,)], {}),
    ('tracing_started_inside', [()], {}),
    ('nested', [(30,)], {}),
    ('nested_init', [(30,)], {}),
    ('nested_tracebacks', [(4,)], {}),
    ('nested_special_raises', [(4,)], {}),
    ('nested_frames', [(3,)], {}),
    ('nested_getframe_depths', [(3,)], {}),
    ('tracing_started_nested', [()], {}),
    ('nested_recursion_depth', [()], {}),
    ('past_the_cap', [(40,)], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, DEAD
CASES = marked(CASES, {
    'traceback_locals': DEAD,
    'nested_tracebacks': DEAD,
})
