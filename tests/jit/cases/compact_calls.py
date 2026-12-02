# Instances passed to a compiled call that isn't inlined: they go compact,
# and the caller and the callee read and write the one block. Whatever
# looks from outside compiled code meanwhile finds the object CPython would
# have made: C functions, containers, identity, frames and tracers.
import ctypes, sys, threading, weakref


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class Node:
    def __init__(self, x, next):
        self.x = x
        self.next = next



# recursive, so not inlined into the caller
def bump(p, n):
    if n > 0:
        return bump(p, n - 1)
    p.x += 1
    p.y = p.x * 2
    return p.x


def callee_writes(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        r = bump(p, 3)
        out.append((r, p.x, p.y))
    return out


KEPT = []


def keep(p, n):
    if n > 0:
        return keep(p, n - 1)
    KEPT.append(p)
    return len(KEPT)


def callee_stores(n):
    del KEPT[:]
    out = []
    for i in range(n):
        p = P(i, -i)
        keep(p, 2)
        p.x += 100
        out.append((KEPT[-1] is p, KEPT[-1].x, p.y))
    del KEPT[:]
    return out


def fail(p, n):
    if n > 0:
        return fail(p, n - 1)
    p.x = 'set'
    raise ValueError(p.y)


def callee_raises(n):
    out = []
    for i in range(n):
        p = P(i, i * 3)
        try:
            fail(p, 2)
        except ValueError as e:
            out.append((p.x, e.args[0]))
    return out


def depth(node, acc):
    if node is None:
        return acc
    node.x += 1
    return depth(node.next, acc + node.x)


def recursion(n):
    node = None
    for i in range(n):
        node = Node(i, node)
    total = depth(node, 0)
    xs = []
    while node is not None:
        xs.append(node.x)
        node = node.next
    return total, xs


def ident(p, n):
    if n > 0:
        return ident(p, n - 1)
    return id(p)


def identity(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        a = id(p)
        b = ident(p, 2)
        out.append((a == b, id(p) == a))
    return out


def by_address(p, n):
    if n > 0:
        return by_address(p, n - 1)
    q = ctypes.cast(id(p), ctypes.py_object).value
    q.y = 'through ctypes'
    return q is p


def cast_inside(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        same = by_address(p, 2)
        out.append((same, p.y, p.x))
    return out


def look_back(p, n):
    if n > 0:
        return look_back(p, n - 1)
    # the caller's frame, which holds q and p
    f = sys._getframe(n + 3)
    q = f.f_locals['q']
    q.x += 1000
    return f.f_locals['p'] is p, q.y


def frame_sees(n):
    out = []
    for i in range(n):
        q = P(i, 'q')
        p = P(-i, 'p')
        r = look_back(p, 2)
        out.append((r, q.x, q.y, p.y))
    return out


SEEN = []


def tracer(frame, event, arg):
    if event == 'call' and frame.f_code is noted.__code__:
        caller = frame.f_back.f_back.f_back
        q = caller.f_locals.get('q')
        SEEN.append(None if q is None else (q.x, q.y))
    return None


def noted():
    return 1


def traced_callee(p, n):
    if n > 0:
        return traced_callee(p, n - 1)
    old = sys.gettrace()
    sys.settrace(tracer)
    try:
        noted()
    finally:
        sys.settrace(old)
    return p.x


def tracer_sees(n):
    del SEEN[:]
    out = []
    for i in range(n):
        q = P(i, 'traced')
        out.append(traced_callee(q, 1))
    seen = list(SEEN)
    del SEEN[:]
    return out, seen


def worker(results, k, n):
    total = 0
    for i in range(n):
        p = P(i, k)
        total += bump(p, 5) + p.y
    results[k] = total


def threads(n):
    results = {}
    old = sys.getswitchinterval()
    sys.setswitchinterval(1e-6)
    try:
        ts = [threading.Thread(target=worker, args=(results, k, n))
              for k in range(3)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
    finally:
        sys.setswitchinterval(old)
    return sorted(results.items())


def same(p, n):
    if n > 0:
        return same(p, n - 1)
    return p


# the callee returns the block it was given: made real through one of the
# two values, it is read again through the other
def returned_given(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        q = same(p, 2)
        p.z = i
        out.append(q.x + q.z)
    return out


# a list the frame made, given to a callee that returns it, comes back to
# a frame given no compact instance, which holds it across a call whose
# callee makes it real: the block must stay for the caller to read
def strip(f):
    for x in f:
        if x:
            break
    return f


def built(i):
    h = []
    for k in range(i, i + 3):
        h.append(k)
    return strip(h)


class Rep:
    __slots__ = ('rep', 'lev')

    def __init__(self, rep, lev):
        for x in ():  # a loop, so not inlined
            pass
        self.rep = rep
        self.lev = lev

    @classmethod
    def make(cls, i):
        return cls(built(i), i)


def returned_held(n):
    out = []
    for i in range(n):
        out.append(Rep.make(i).rep[1])
    return out


class Stream:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        return self

    def __next__(self):
        if self.n == 0:
            raise StopIteration
        self.n -= 1
        return self.n


# __iter__ returns the compact instance it is given
def iterated_self(n):
    out = []
    for i in range(n):
        s = Stream(3)
        bump_n(s, 2)
        for x in s:
            out.append(x)
    return out


def bump_n(s, n):
    if n > 0:
        return bump_n(s, n - 1)
    s.n += 1


class Formatter:
    def __init__(self):
        try:
            width = {}['COLUMNS']
        except KeyError:
            width = 80

    def set_parser(self, parser):
        self.parser = parser


class Parser:
    def __init__(self, formatter=None):
        self.groups = []
        if formatter is None:
            formatter = Formatter()
        self.formatter = formatter
        self.formatter.set_parser(self)

    def destroy(self):
        for group in self.groups:
            pass
        del self.formatter


class Option:
    def __init__(self, *names):
        self.names = names


class OptionParser(Parser):
    def __init__(self, formatter=None):
        self.groups = []
        if formatter is None:
            formatter = Formatter()
        self.formatter = formatter
        self.formatter.set_parser(self)
        self.add_option('-h')

    def add_option(self, *names):
        option = Option(*names)
        option.container = self


def linked(cls):
    big = [42]
    before = sys.getrefcount(big)
    parser = cls()
    parser.big = big
    parser.destroy()
    del parser
    return sys.getrefcount(big) - before


# a parser in a cycle with its formatter, made real as an attribute is
# added, or in a callee as it is stored in a real object: once the cycle
# is broken it dies at its del, as in CPython
def made_real_linked(n):
    return [linked(Parser) for i in range(n)]


def stored_linked(n):
    return [linked(OptionParser) for i in range(n)]


# a made real while b, of its class, is still compact: a dies at its del,
# as in CPython
def made_real_beside(n):
    out = []
    for i in range(n):
        a = P(i, 0)
        b = P(0, i)
        d = {2: a, 1: b}
        r = weakref.ref(a)
        del a, d
        out.append((r() is None, b.y))
    return out


CASES = [
    ('callee_writes', "[(20,)]", {}),
    ('callee_stores', "[(20,)]", {}),
    ('callee_raises', "[(20,)]", {}),
    ('recursion', "[(0,), (1,), (30,)]", {}),
    ('identity', "[(20,)]", {}),
    ('returned_given', "[(20,)]", {}),
    ('returned_held', "[(20,)]", {}),
    ('iterated_self', "[(20,)]", {}),
    ('made_real_linked', "[(5,)]", {}),
    ('stored_linked', "[(5,)]", {}),
    ('made_real_beside', "[(5,)]", {}),
    ('cast_inside', "[(20,)]", {}),
    ('frame_sees', "[(20,)]", {}),
    ('tracer_sees', "[(10,)]", {}),
    ('threads', "[(300,)]",
     {'objects': 'threads allocate as they are scheduled',
      'leaks': 'at this switch interval, thread switches still find new '
               'places to compile code after every repeat of the rounds'}),
]
