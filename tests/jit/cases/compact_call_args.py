# Values a compiled call can't take virtual go compact, not real: tuples
# given to an inlined body, functions made here (closures, lambdas, nested
# defs) and pending generators, alone or inside tuples. Whatever looks from
# outside compiled code finds the object CPython would have made, once:
# identity, attributes, frames, finalisers, collectors.
import gc, sys, weakref
from not_inlined import not_inlined


@not_inlined
def call_with(f, x):
    return f(x)


@not_inlined
def given(v):
    return v


def inlined(v):
    return v


# a closure and a lambda called by a callee that isn't inlined
def closure_called(n):
    out = []
    for i in range(n):
        def add(x):
            return x + i
        out.append(call_with(add, 10))
        out.append(call_with(lambda x: x * i, 3))
    return out


# the function given back is the one passed, alone or in a tuple, to
# an inlined body and to one that isn't, and reads as CPython's
def function_identity(n):
    out = []
    for i in range(n):
        f = lambda x: x + i
        t = (f, i)
        out.append((given(f) is f, given(t) is t, given(t)[0] is f,
                    inlined(f) is f, inlined(t) is t, inlined(t)[0] is f))
        out.append((f.__name__, f.__qualname__, f(1),
                    f.__closure__[0].cell_contents, len(f.__closure__)))
    return out


# a tuple given to an inlined body is one object in both frames
def tuple_identity(n):
    out = []
    for i in range(n):
        t = (i, i + 1)
        out.append((inlined(t) is t, given(t) is t))
    return out


# defaults, keyword-only defaults and keywords: the call needs the real
# function, which is still the same one
def with_defaults(n):
    out = []
    for i in range(n):
        f = lambda x, y=i: x + y
        g = lambda x, *, z=i: x + z
        out.append((call_with(f, 1), call_with(g, 2), f.__defaults__,
                    g.__kwdefaults__))
    return out


@not_inlined
def call_keywords(f):
    return f(x=4)


def keywords(n):
    return [call_keywords(lambda x: x * i) for i in range(n)]


# annotations and a nested def with a docstring
def annotated(n):
    out = []
    for i in range(n):
        def f(x: int) -> int:
            "doc"
            return x + i
        g = given(f)
        out.append((g is f, g(1), sorted(g.__annotations__), g.__doc__,
                    g.__name__))
    return out


@not_inlined
def frame_reads(f):
    loc = sys._getframe().f_locals
    return loc['f'] is f, loc['f']()


def frame_sees(n):
    out = []
    for i in range(n):
        f = lambda: i
        out.append(frame_reads(f))
    return out


# a function given to a callee, then an attribute set on it and read
# back
@not_inlined
def tag(f, i):
    f.tag = i
    return f


def attributes(n):
    out = []
    for i in range(n):
        f = lambda: i
        g = tag(f, i)
        out.append((g is f, f.tag, g.tag))
    return out


class Noisy:
    def __init__(self, log, name):
        self.log = log
        self.name = name

    def __del__(self):
        self.log.append(self.name)


# a function whose closure and defaults hold objects with finalisers,
# dropped after a call: they go when CPython's would
def finalisers(n):
    log = []
    for i in range(n):
        a = Noisy(log, 'cell%d' % i)
        b = Noisy(log, 'default%d' % i)
        f = lambda x, d=b: (a, d, x)
        call_with(f, i)
        del a, b
        log.append('dropping%d' % i)
        del f
        log.append('dropped%d' % i)
    return log


# a function given to a callee keeps what it holds alive; a weak
# reference to it dies with it
def weak(n):
    out = []
    for i in range(n):
        f = lambda: i
        r = weakref.ref(given(f))
        out.append(r() is f)
        del f
        out.append(r() is None)
    return out


# the collector sees what the function holds once a callee has it
@not_inlined
def referents(f):
    return [type(x).__name__ for x in gc.get_referents(f)]


def collector(n):
    out = []
    for i in range(n):
        def g():
            return i
        out.append(sorted(referents(g)))
    return out


# a function in a cycle with its own cell, given to a callee
def cycle(n):
    out = []
    for i in range(n):
        def f():
            return f
        r = weakref.ref(given(f))
        del f
        gc.collect()
        out.append(r() is None)
    return out


# pending generators given to a call, alone, in a *args tuple, or inside
# a tuple
def s1(it):
    s = 0
    for x in it:
        s += x
    return s


def sv(*a):
    s = 0
    for x in a[0]:
        s += x
    return s


def in_tuple(t):
    s = 0
    for x in t[1]:
        s += x * t[0]
    return s


@not_inlined
def in_tuple_apart(t):
    s = 0
    for x in t[1]:
        s += x * t[0]
    return s


def pending_generators(t):
    return [sum(1 for i, v in enumerate(t) if v > i),
            sum(x * y for x, y in zip(t, t)),
            s1(1 for i, v in enumerate(t) if v > i),
            sv(1 for i, v in enumerate(t) if v > i),
            in_tuple((2, (v for v in t))),
            in_tuple_apart((3, (v for v in t))),
            given(list(v for v in t)),
            max((v for v in t), default=None)]


# a generator in a tuple, part run by a callee, then run on by its maker:
# one object throughout
@not_inlined
def take_two(t):
    g = t[0]
    return next(g), next(g), g is t[0]


def generator_shared(n):
    out = []
    for i in range(n):
        g = (x * i for x in range(5))
        out.append((take_two((g,)), list(g)))
    return out


# functions held by a tuple given to a callee that calls them
@not_inlined
def apply_all(fs, x):
    return [f(x) for f in fs]


def function_tuple(n):
    out = []
    for i in range(n):
        out.append(apply_all((lambda x: x + i, lambda x: x * i), 3))
    return out


CASES = [
    ('closure_called', "[(20,)]", {}),
    ('function_identity', "[(20,)]", {}),
    ('tuple_identity', "[(20,)]", {}),
    ('with_defaults', "[(20,)]", {}),
    ('keywords', "[(20,)]", {}),
    ('annotated', "[(20,)]", {}),
    ('frame_sees', "[(20,)]", {}),
    ('attributes', "[(20,)]", {}),
    ('finalisers', "[(5,)]", {}),
    ('weak', "[(20,)]", {}),
    ('collector', "[(20,)]", {}),
    ('cycle', "[(5,)]", {}),
    ('pending_generators', "[((3, 1, 4, 1, 5, 9, 2, 6),), ([5, 4, 3],)]",
     {}),
    ('generator_shared', "[(10,)]", {}),
    ('function_tuple', "[(20,)]", {}),
]
