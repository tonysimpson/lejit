# Bodies of up to 16 instructions that make code, with no loop or join, are
# inlined into their compiled caller: their results, errors, tracebacks and
# frames must be CPython's.
import sys, traceback, weakref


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
]
