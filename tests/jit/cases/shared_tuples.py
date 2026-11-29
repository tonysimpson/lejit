# Virtual tuples passed into a compiled callee: CPython's one object.
import sys, gc

def look(t):
    return t[0] + t[1]

def give(t):
    return t

KEPT = []

def keep(t):
    KEPT.append(t)
    return t[0]

def ident(t):
    return id(t)

def reads_caller(t):
    return sys._getframe(1).f_locals['t'] is t

def reads_caller_twice(t):
    f = sys._getframe(1)
    return f.f_locals['t'] is f.f_locals['t']

# a loop keeps these from being inlined
def reads_caller_called(t):
    for i in range(1):
        pass
    f = sys._getframe(1)
    return f.f_locals['t'] is f.f_locals['t'], f.f_locals['t'] is t

def reads_two_up(t):
    for i in range(1):
        pass
    return sys._getframe(2).f_locals['t'] is t

def passes_on(t):
    for i in range(1):
        pass
    return reads_two_up(t), give(t) is t

def traced(t):
    for i in range(1):
        pass
    sys.settrace(lambda *a: None)
    x = t
    sys.settrace(None)
    return x

def raises_called(t):
    for i in range(1):
        pass
    raise ValueError(t)

def raises(t):
    x = t
    raise ValueError(x)

def deep(t):
    return give(t)

def two(a, b):
    return a is b

def nested_get(t):
    return t[1][0]

def plain_index(n):
    s = 0
    for i in range(n):
        t = (i, i + 1)
        s += look(t)
    return s

def given_back(n):
    t = (n, n + 1)
    return give(t) is t

def deep_back(n):
    t = (n, n + 1)
    return deep(t) is t

def kept(n):
    t = (n, n + 1)
    del KEPT[:]
    keep(t)
    return KEPT[0] is t

def ids(n):
    t = (n, n + 1)
    return ident(t) == id(t)

def frame_read(n):
    t = (n, n + 1)
    return reads_caller(t), reads_caller_twice(t)

def raised(n):
    t = (n, n + 1)
    try:
        raises(t)
    except ValueError as e:
        return e.args[0] is t
    return None

def same_twice(n):
    t = (n, n + 1)
    return two(t, t), two(t, (n, n + 1))

def nested(n):
    u = (n,)
    t = (n, u)
    return nested_get(t), give(t)[1] is u

def frame_read_called(n):
    t = (n, n + 1)
    return reads_caller_called(t)

def frame_two_up(n):
    t = (n, n + 1)
    return passes_on(t)

def traced_back(n):
    t = (n, n + 1)
    return traced(t) is t

def raised_called(n):
    t = (n, n + 1)
    try:
        raises_called(t)
    except ValueError as e:
        return e.args[0] is t
    return None

def tb_locals(n):
    t = (n, n + 1)
    try:
        raises_called(t)
    except ValueError as e:
        tb = e.__traceback__.tb_next
        return tb.tb_frame.f_locals['t'] is t
    return None

def first_a(t):
    for i in range(1):
        pass
    return t

def first_b(t):
    for i in range(1):
        pass
    return t[0]

def megamorphic(n):
    out = []
    for f in [first_a, first_b, give, look, first_a, first_b] * 2:
        t = (n, n + 1)
        r = f(t)
        out.append(r is t if type(r) is tuple else r)
    return out

def from_c_and_compiled(n):
    t = (n, n + 1)
    a = list(map(first_a, [t, t]))
    return a[0] is t, a[1] is t, first_a(t) is t

def down(k, t):
    if k == 0:
        return t
    return down(k - 1, t)

def recursion_at_call(n):
    t = (n, n + 1)
    try:
        down(100000, t)
    except RecursionError:
        return down(3, t) is t
    return None

class Grid:
    def __init__(self):
        self.d = {}
    def __getitem__(self, ij):
        i, j = ij
        return self.d.get(i * 10 + j, 0)
    def __setitem__(self, ij, v):
        i, j = ij
        self.d[i * 10 + j] = v

class Keeper:
    def __getitem__(self, ij):
        KEPT.append(ij)
        return 0

def grid(n):
    g = Grid()
    for i in range(n):
        g[i, 1] = i
    return sum(g[i, 1] for i in range(n))

def kept_key(n):
    k = Keeper()
    del KEPT[:]
    t = (n, 1)
    k[t]
    return KEPT[0] is t

# a shared tuple is never returned unmade, even inside a new one
def wrap(t):
    for i in range(1):
        pass
    return (t, 1)

def returned_inside(n):
    t = (n, n + 1)
    w = wrap(t)
    return w[0] is t, first_a(t) is t

# a tuple made only for the call, which the callee keeps: the caller
# drops the word's reference at the end of the instruction. Each count is
# taken against a tuple only the list holds, counted the same way, as a
# compiled loop's variable may borrow its item
def kept_temporaries(n):
    del KEPT[:]
    for i in range(n):
        keep((i, i + 1))
        if i % 2:
            keep((i, (i, i)))
    held = [tuple([0, 1])]
    base = [sys.getrefcount(t) for t in held][0]
    return KEPT, [sys.getrefcount(t) - base for t in KEPT]

# the binder's *args tuple is the callee's; the caller's tuples in it are
# still the caller's
def star(*a):
    for i in range(1):
        pass
    return a[0], a[-1]

def star_items(n):
    t = (n, n + 1)
    a, b = star(t, n, t)
    return a is t, b is t

CASES = [
    ('plain_index', [(10,)], {}),
    ('given_back', [(3,)], {}),
    ('deep_back', [(3,)], {}),
    ('kept', [(3,)], {}),
    ('ids', [(3,)], {}),
    ('frame_read', [(3,)], {}),
    ('raised', [(3,)], {}),
    ('same_twice', [(3,)], {}),
    ('nested', [(3,)], {}),
    ('grid', [(10,)], {}),
    ('megamorphic', [(3,)], {}),
    ('from_c_and_compiled', [(3,)], {}),
    ('recursion_at_call', [(3,)], {}),
    ('frame_read_called', [(3,)], {}),
    ('frame_two_up', [(3,)], {}),
    ('traced_back', [(3,)], {}),
    ('raised_called', [(3,)], {}),
    ('tb_locals', [(3,)], {}),
    ('kept_key', [(3,)], {}),
    ('returned_inside', [(3,)], {}),
    ('star_items', [(3,)], {}),
    ('kept_temporaries', [(5,)], {}),
]
