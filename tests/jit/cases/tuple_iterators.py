# Iterators of tuples, which compiled code makes virtual for a for loop and
# makes real when they escape (piterobject.c, ptupleobject.c:ptuple_iter):
# CPython's tuple_iterator (type, next, __length_hint__, __reduce__,
# __setstate__, pickling), a run-time one passed in, subclasses, an item
# replaced under the loop through C, and the frames and tracebacks of code
# looping over a tuple.
import ctypes
import pickle
import sys
import traceback


def state(it):
    return [type(it).__name__, it.__length_hint__(), it.__reduce__()[1:]]


def loops(t):
    out = []
    for x in t:
        out.append(x)
    for x in t:
        for y in t:
            out.append((x, y))
    return out


class Items(tuple):
    def __getitem__(self, i):
        return 'never read by the iterator'


class OwnIter(tuple):
    def __iter__(self):
        return iter(['own', len(self)])


def subclasses(n):
    t = tuple(range(n))
    return [loops(Items(t)), loops(OwnIter(t)), [type(iter(Items(t))).__name__]]


def escapes(t, stop):
    it = iter(t)
    for x in it:
        if x == stop:
            break
    out = [state(it), next(it, 'end'), list(it), list(it), state(it)]
    return out


def forced(t, taken):
    it = iter(t)
    out = []
    for _ in range(taken):
        out.append(next(it, 'end'))
    out.append(state(it))
    copy = iter(t)
    copy.__setstate__(taken)
    out.append(list(copy))
    copy.__setstate__(-5)
    out.append(copy.__length_hint__())
    out.append(list(it))
    out.append(state(it))
    out.append(list(it))
    return out


def pickled(t, taken):
    it = iter(t)
    for x in it:
        if x == taken:
            break
    return pickle.loads(pickle.dumps(it)).__reduce__()[1:]


def run_time(it):
    out = []
    for x in it:
        out.append(x)
    out.append(state(it))
    return out


def made(t, index):
    it = iter(t)
    it.__setstate__(index)
    return it


def item_address(t, i):
    return id(t) + tuple.__basicsize__ + i * ctypes.sizeof(ctypes.c_void_p)


def replaced_through_c(n):
    # a fresh tuple, an item of which C replaces while the loop runs
    t = tuple([i * 10 for i in range(n)])
    new = 'replaced'
    out = []
    old = None
    for x in t:
        out.append(x)
        if old is None and n > 2:
            slot = ctypes.c_void_p.from_address(item_address(t, 2))
            old = t[2]
            ctypes.pythonapi.Py_IncRef(ctypes.py_object(new))
            slot.value = id(new)
    if old is not None:
        slot.value = id(old)
        ctypes.pythonapi.Py_DecRef(ctypes.py_object(new))
    return out


def fails(t):
    total = 0
    for x in t:
        total += 10 // x
    return total


def tracebacks(t):
    try:
        return fails(t)
    except ZeroDivisionError as e:
        return [(f.name, f.lineno - fails.__code__.co_firstlineno)
                for f in traceback.extract_tb(e.__traceback__)][1:]


def frame_lines(t):
    # (a virtual list local is missing from f_locals, so out is left out)
    out = []
    for x in t:
        f = sys._getframe()
        out.append((x, f.f_lineno - f.f_code.co_firstlineno,
                    sorted(k for k in f.f_locals if k not in ('f', 'out'))))
    return out


def traced(t):
    seen = []

    def tf(frame, event, arg):
        if frame.f_code is traced.__code__ and event == 'line':
            seen.append(frame.f_lineno - traced.__code__.co_firstlineno)
        return tf
    out = []
    for x in t:
        if x == 1:
            sys.settrace(tf)
            sys._getframe().f_trace = tf
        out.append(x)
    sys.settrace(None)
    return out, seen


def paused(t):
    def gen():
        for x in t:
            yield x
    g = gen()
    first = next(g, 'end')
    return [first, list(g), next(g, 'end')]


# a tuple made here and passed into a compiled callee (shared) is looped
# over there, or given back inside an iterator: still one object
def sum_items(t):
    s = 0
    for x in t:
        s += x
    return s


def iter_back(t):
    for i in range(1):
        pass
    return iter(t)


def shared(n):
    out = []
    for i in range(n):
        t = (i, i + 1, i + 2)
        out.append(sum_items(t))
        it = iter_back(t)
        out.append(next(it))
        out.append(it.__reduce__()[1][0] is t)
        out.append(list(it))
    return out


class Num:
    def __init__(self, v):
        self.v = v


def star_loop(*args):
    t = []
    for a in args:
        t.append(a)
    return t


def star_break(*args):
    for a in args:
        if a == 2:
            break
    else:
        return 'no break'
    return a


def star_nested(*args):
    return [(a, b) for a in args for b in args]


def star_escapes(*args):
    it = iter(args)
    first = next(it)
    return first, state(it), list(it), state(it)


def unrolled(n):
    # loops over small tuples the compiler knows the items of
    out = []
    for i in range(n):
        p = Num(i)
        out.append([star_loop(), star_loop(i), star_loop(i, 'a', 2.5, None, p)[:4],
                    star_loop(*range(9)), star_break(1, 2, 3), star_break(5),
                    star_nested(i, 1), star_escapes(i, 2, 3),
                    [x for x in (i, i + 1, i * 2)], sum(x for x in (i, 1)),
                    [type(x).__name__ for x in (i, 1.5, 'c', p)],
                    [x.v for x in (p, Num(2))]])
    return out


CASES = [
    ('loops', [((1, 2, 3),), ((),), (('a',),)], {}),
    ('subclasses', [(3,), (0,)], {}),
    ('escapes', [((1, 2, 3), 2), ((1, 2, 3), 9), ((), 0)], {}),
    ('forced', [((1, 2, 3), 0), ((1, 2, 3), 2), ((1, 2, 3), 4), ((), 0)],
     {}),
    ('pickled', [((1, 2, 3), 2), ((1, 2, 3), 9)],
     {'clear_type_cache': 'unpickling looks iter up by a name it reads '
                          'afresh each time'}),
    ('run_time', "[(iter((1, 2, 3)),), (made((1, 2, 3), 1),),"
                 " (made((1, 2, 3), -1),), (made((1, 2, 3), 9),)]", {}),
    ('replaced_through_c', [(2,), (4,)], {}),
    ('tracebacks', [((1, 2, 0),), ((0,),)], {}),
    ('frame_lines', [((1, 2),)], {}),
    ('traced', [((0, 1, 2),)], {}),
    ('paused', [((1, 2, 3),), ((),)], {}),
    ('shared', [(3,)], {}),
    ('unrolled', [(30,)], {}),
]
