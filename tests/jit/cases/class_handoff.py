# Compiled code keeps the classes it knows across calls and frees; a
# __class__ assignment hands every compiled frame, and every paused
# generator body, to ceval (Python/frames.c:class_set). Each case knows
# an object's class, has it changed somewhere compiled code can't see, and
# uses the object again in a later instruction or the same one.
import gc
import threading


class A:
    kind = 'A'

    def __init__(self, x):
        self.x = x

    def who(self):
        return 'A%d' % self.x

    def __add__(self, other):
        return 'A+'


class B:
    kind = 'B'

    def __init__(self, x):
        self.x = x

    def who(self):
        return 'B%d' % self.x

    def __add__(self, other):
        return 'B+'


def _change(o, to):
    o.__class__ = to


def _deep(o, to, depth):
    if depth:
        return _deep(o, to, depth - 1)
    _change(o, to)
    return depth


def in_callee(n):
    # changed two calls down; used in the next instructions and in a loop
    out = []
    for i in range(n):
        o = A(i)
        w = o.who()
        _deep(o, B if i % 2 else A, 2)
        out.append((w, o.who(), o.kind, o + o, type(o).__name__))
    return out


def in_callee_same_instruction(n):
    # the use after the call is part of the call's own instruction
    out = []
    for i in range(n):
        o = A(i)
        out.append((o.who(), _deep(o, B, 1), o.who(), o.kind))
    return out


class _Changer:
    def __init__(self, o, to):
        self.o, self.to = o, to

    def __del__(self):
        self.o.__class__ = self.to


def in_del_at_store(n):
    # a __del__ run by the free a STORE_FAST ends with
    out = []
    for i in range(n):
        o = A(i)
        c = _Changer(o, B)
        w = o.who()
        c = None
        out.append((w, o.who(), o.kind))
    return out


def in_del_mid_instruction(n):
    # a __del__ run by a free in the middle of building a tuple
    out = []
    for i in range(n):
        o = A(i)
        held = [_Changer(o, B)]
        out.append((o.who(), held.pop() and 0, o.who(), o + o))
    return out


def _paused(o):
    first = o.who()
    yield first
    yield first + o.who() + o.kind


def in_paused_body(n):
    # the generator's body knows o's class across its yield
    out = []
    for i in range(n):
        o = A(i)
        g = _paused(o)
        out.append(next(g))
        o.__class__ = B
        out.append(next(g))
    return out


def _sent(o):
    first = o.who()
    sent = yield 1
    return first + o.who() + str(sent)


def in_paused_body_sent(n):
    # resumed by send(), its result the generator's return value
    out = []
    for i in range(n):
        o = A(i)
        g = _sent(o)
        next(g)
        o.__class__ = B
        try:
            g.send(i)
        except StopIteration as e:
            out.append(e.value)
    return out


class P:
    def who(self):
        return 'P'


class Q:
    def who(self):
        return 'Q'


def _sent_empty(x):
    s = x.who()
    yield 1
    return s + x.who()


def in_paused_body_empty(n):
    # an instance with no attributes, its method's result a constant
    out = []
    for i in range(n):
        x = P()
        g = _sent_empty(x)
        next(g)
        x.__class__ = Q
        try:
            g.send(0)
        except StopIteration as e:
            out.append(e.value)
    return out


def _gen_both(x):
    r = []
    for i in range(3):
        r.append(x.who())
        yield i
        r.append(x.who())
    yield r


def in_two_bodies(n):
    # a loop body, then another whose code knows the class from before its
    # yield
    out = []
    for i in range(n):
        x = P()
        g = _gen_both(x)
        next(g)
        x.__class__ = Q
        out.append(list(g))
        x = P()
        g = _sent_empty(x)
        next(g)
        x.__class__ = Q
        try:
            g.send(0)
        except StopIteration as e:
            out.append(e.value)
    return out


def in_paused_body_once():
    # no loop around it: the body's code is compiled for the class it saw
    x = P()
    g = _sent_empty(x)
    next(g)
    x.__class__ = Q
    try:
        g.send(0)
    except StopIteration as e:
        return e.value


def _loop_body(o, n):
    for i in range(n):
        yield o.who()


def in_paused_loop(n):
    out = []
    o = A(0)
    g = _loop_body(o, n)
    for i, w in enumerate(g):
        out.append(w)
        o.__class__ = B if i % 2 == 0 else A
    return out


def by_object_setattr(n):
    out = []
    for i in range(n):
        o = A(i)
        w = o.who()
        object.__setattr__(o, '__class__', B)
        out.append((w, o.who()))
        setattr(o, '__class__', A)
        out.append(o.who())
    return out


def _waits(o, started, go, out):
    w = o.who()
    started.set()
    go.wait()
    out.append((w, o.who(), o.kind))


def by_other_thread(n):
    # another thread assigns it while this one waits in a call
    out = []
    for i in range(n):
        o = A(i)
        started, go = threading.Event(), threading.Event()
        t = threading.Thread(target=_waits, args=(o, started, go, out))
        t.start()
        started.wait()
        o.__class__ = B
        go.set()
        t.join()
    return out


class Base1:
    def who(self):
        return 'Base1'


class Base2:
    def who(self):
        return 'Base2'


class Derived(Base1):
    pass


def _rebase(to):
    Derived.__bases__ = (to,)


def bases_changed(n):
    # not a __class__ assignment: the class's own lookups are guarded
    out = []
    for i in range(n):
        d = Derived()
        w = d.who()
        _rebase(Base2 if i % 2 == 0 else Base1)
        out.append((w, d.who()))
    _rebase(Base1)
    return out


def _new_method(to):
    A.extra = lambda self: to


def class_attribute_changed(n):
    out = []
    for i in range(n):
        o = A(i)
        _new_method(i)
        w = o.extra()
        _new_method(-i)
        out.append((w, o.extra()))
    del A.extra
    return out


def dict_replaced(n):
    out = []
    for i in range(n):
        o = A(i)
        w = o.who()
        _replace_dict(o, i)
        out.append((w, o.who(), sorted(o.__dict__)))
    return out


def _replace_dict(o, i):
    o.__dict__ = {'x': i + 100, 'y': 1}


class R:
    # the method run, and the class C code sees
    def who(self):
        return 'R', repr(self).split(' object')[0][-1]


class S:
    def who(self):
        return 'S', repr(self).split(' object')[0][-1]


class _ChangesOnFree:
    def __init__(self, o):
        self.o = o
        self.cycle = self

    def __del__(self):
        self.o.__class__ = S


def _use_new_type(o, v):
    o.who()
    t = v + v  # code for a new type of v is compiled here
    w, c = o.who()
    return w == c, t


def _collects_in_allocation():
    # whether allocating runs a collection there, rather than at the next
    # check between instructions
    ran = []

    class Cycle:
        def __del__(self):
            ran.append(1)

    gc.collect()
    old = gc.get_threshold()
    c = Cycle()
    c.c = c
    del c
    gc.set_threshold(1)
    try:
        x = [[] for _ in ()] + [[], [], [], []]
        seen = bool(ran)
    finally:
        gc.set_threshold(*old)
    del x
    return seen


def in_compile():
    # a collection while the code after a call compiles frees a cycle
    # whose finaliser changes the class (where allocation collects)
    out = []
    for v in [1, 2.0, 'x', (1,), [2], b'y', 3j]:
        o = R()
        gc.collect()
        _ChangesOnFree(o)
        old = gc.get_threshold()
        gc.set_threshold(1)
        try:
            out.append(_use_new_type(o, v))
        finally:
            gc.set_threshold(*old)
    return out


CASES = [
    ('in_compile', [(), ()],
     {} if _collects_in_allocation() else
     {'skip': 'collections run between instructions, where LeJIT runs '
              'them elsewhere than ceval'}),
    ('in_callee', [(6,)], {}),
    ('in_callee_same_instruction', [(4,)], {}),
    ('in_del_at_store', [(4,)], {}),
    ('in_del_mid_instruction', [(4,)], {}),
    ('in_paused_body', [(4,)], {}),
    ('in_paused_body_sent', [(4,)], {}),
    ('in_paused_body_empty', [(4,)], {}),
    ('in_two_bodies', [(3,)], {}),
    ('in_paused_body_once', [(), (), ()], {}),
    ('in_paused_loop', [(6,)], {}),
    ('by_object_setattr', [(4,)], {}),
    ('by_other_thread', [(3,)], {}),
    ('bases_changed', [(4,)], {}),
    ('class_attribute_changed', [(4,)], {}),
    ('dict_replaced', [(4,)], {}),
]
