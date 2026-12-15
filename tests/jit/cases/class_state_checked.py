# A path checks a class's state once until something that can change a
# class (pobject.c:type_changed): the loads and stores after the first
# check rely on it. Every change made between them must still be seen:
# by a finaliser, a C call, Python code, a __class__ assignment, and a
# change after the code was compiled.
import gc


def _one(self):
    return 1


def _two(self):
    return 2


class Vec:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def sub(self, o):
        return Vec(self.x - o.x, self.y - o.y)

    def m(self):
        return 1


def path_of_loads(n):
    a = Vec(5, 7)
    b = Vec(1, 2)
    s = 0
    for i in range(n):
        c = a.sub(b)
        s += c.x * 10 + c.y + a.m()
    return s


class ByFinaliser:
    def m(self):
        return 0


class Changer:
    def __init__(self, cls, f):
        self.cls = cls
        self.f = f

    def __del__(self):
        self.cls.m = self.f


# The class is changed in one pass after the code is compiled, between
# two loads of the same path: the change is made in a function compiled
# into the loop, whose branches are paths of their own with no merge
# point before the loop's next pass.
def finaliser_between(n):
    ByFinaliser.m = _one
    o = ByFinaliser()
    held = [None] * n
    held[n // 2] = Changer(ByFinaliser, _two)
    out = []
    for i in range(n):
        a = o.m()
        held[i] = None
        out.append((a, o.m()))
    return out


class ByCall:
    def m(self):
        return 0


def _set_by_call(i, k):
    if i == k:
        setattr(ByCall, 'm', _two)


def c_call_between(n):
    ByCall.m = _one
    o = ByCall()
    out = []
    for i in range(n):
        a = o.m()
        _set_by_call(i, n // 2)
        out.append((a, o.m()))
    return out


class ByPython:
    def m(self):
        return 0


def _change(cls, f):
    cls.m = f


def _set_by_python(i, k):
    if i == k:
        _change(ByPython, _two)


def python_between(n):
    ByPython.m = _one
    o = ByPython()
    out = []
    for i in range(n):
        a = o.m()
        _set_by_python(i, n // 2)
        out.append((a, o.m()))
    return out


class First:
    def m(self):
        return 1


class Second:
    def m(self):
        return 2


def class_assigned_between(n):
    out = []
    for i in range(n):
        o = First()
        a = o.m()
        if i % 2:
            o.__class__ = Second
        out.append((a, o.m()))
    return out


class Reclassing:
    def __init__(self, obj):
        self.obj = obj

    def __del__(self):
        self.obj.__class__ = Second


# the finaliser runs as compiled code lets go of the list's item, and
# hands off the compiled frames, the loop's among them
def class_assigned_by_finaliser(n):
    o = First()
    held = [None] * n
    held[n // 2] = Reclassing(o)
    out = []
    for i in range(n):
        a = o.m()
        held[i] = None
        out.append((a, o.m()))
    return out


# the same as a slice of a real list stores another's items over the item
def class_assigned_by_finaliser_of_slice(n, held, nones):
    o = First()
    held[n // 2] = Reclassing(o)
    out = []
    for i in range(n):
        a = o.m()
        held[i:i + 1] = nones[i:i + 1]
        out.append((a, o.m()))
    return out


class Later:
    def __init__(self):
        self.x = 1

    def m(self):
        return 1


def _later_loop(o, n):
    t = 0
    for i in range(n):
        t += o.m() * 10 + o.x
    return t


def changed_after_compile(n):
    Later.m = _one
    o = Later()
    a = _later_loop(o, n)
    Later.m = _two
    b = _later_loop(o, n)
    Later.k = 3                 # a change that leaves the loads as they were
    c = _later_loop(o, n)
    Later.m = _one
    return a, b, c, _later_loop(o, n)


class ByCollection:
    def m(self):
        return 0


_seen = [0]


class Cycle:
    def __init__(self, k):
        self.me = self
        self.k = k

    def __del__(self):
        ByCollection.m = (lambda self, k=self.k: k)
        _seen[0] = self.k


def collection_between(n):
    # a collection started by an allocation runs a finaliser that changes
    # the class; wherever it falls, the method found must be one it set
    old = gc.get_threshold()
    gc.set_threshold(1)
    try:
        o = ByCollection()
        ByCollection.m = (lambda self: 0)
        _seen[0] = 0
        bad = 0
        for i in range(n):
            Cycle(i + 1)
            before = _seen[0]
            a = o.m()
            seen = _seen[0]
            str(i)
            b = o.m()
            # a collection may fall in a call's own check too: each method
            # found is one set before or after it
            bad += (a != before and a != seen) + (b != seen and b != _seen[0])
        return bad
    finally:
        gc.set_threshold(*old)
        gc.collect()


CASES = [
    ('path_of_loads', [(50,)], {}),
    ('finaliser_between', [(20,)], {}),
    ('c_call_between', [(20,)], {}),
    ('python_between', [(20,)], {}),
    ('class_assigned_between', [(20,)], {}),
    ('class_assigned_by_finaliser', [(20,)], {}),
    ('class_assigned_by_finaliser_of_slice',
     '[(20, [None] * 20, [None] * 20)]', {}),
    ('changed_after_compile', [(50,)], {}),
    ('collection_between', [(200,)], {}),
]
