# len() of an instance whose class defines __len__ in Python: __len__ is
# called as compiled code, and its result checked as typeobject.c's
# slot_sq_length checks it, with CPython's exceptions and messages.
import sys, traceback


def length(o):
    return len(o)


def attempt(f, *args):
    try:
        return f(*args)
    except Exception as e:
        return type(e).__name__, str(e)


class Sized:
    def __init__(self, n):
        self.n = n

    def __len__(self):
        return self.n


def plain_lengths(n):
    return [length(Sized(i)) for i in range(n)]


class Index:
    def __init__(self, n):
        self.n = n

    def __index__(self):
        return self.n


class IntSub(int):
    pass


def odd_results():
    results = [0, 7, -1, -2**70, 2**63 - 1, 2**63, 2**100, True,
               IntSub(5), IntSub(-3), Index(4), Index(-4), Index(2**64),
               Index('x'), 3.0, '3', None]
    return [attempt(length, Sized(v)) for v in results]


def sum_lengths(n):
    total = 0
    o = Sized(3)
    for i in range(n):
        total += len(o)
    return total


class Raises:
    def __len__(self):
        raise KeyError('inside')


def raised_traceback():
    try:
        length(Raises())
    except KeyError as e:
        tb = traceback.extract_tb(e.__traceback__)
        return [(f.name, f.line) for f in tb]


def bad_result_traceback():
    try:
        length(Sized(-1))
    except ValueError as e:
        tb = traceback.extract_tb(e.__traceback__)
        return str(e), [(f.name, f.line) for f in tb]


class Changes:
    def __len__(self):
        return 1


def replaced_mid_loop(n):
    o = Changes()
    out = []
    for i in range(n):
        out.append(len(o))
        if i == n // 2:
            Changes.__len__ = lambda self: 2
    Changes.__len__ = lambda self: 1
    return out


class Replacing:
    def __len__(self):
        Replacing.__len__ = lambda self: 20
        return 10


def replaced_by_itself():
    o = Replacing()
    r = [len(o), len(o)]
    Replacing.__len__ = Replacing_len
    return r


Replacing_len = Replacing.__len__


class Base:
    def __len__(self):
        return 5


class Sub(Base):
    pass


class SubOwn(Base):
    def __len__(self):
        return super().__len__() + 1


def subclasses():
    return [length(o) for o in (Base(), Sub(), SubOwn(), Base(), [1, 2])]


class NotFunction:
    __len__ = staticmethod(lambda: 9)


def not_a_function():
    return attempt(length, NotFunction())


EVENTS = []


def tracer(frame, event, arg):
    EVENTS.append((frame.f_code.co_name, event))
    return tracer


class StartsTracing:
    def __len__(self):
        sys.settrace(tracer)
        return 2


def tracing_started_inside():
    del EVENTS[:]
    n = len(StartsTracing())
    m = n + 1
    sys.settrace(None)
    return n, m, EVENTS[:]


CASES = [
    ('plain_lengths', [(5,)], {}),
    ('odd_results', [()], {}),
    ('sum_lengths', [(1000,)], {}),
    ('raised_traceback', [()], {}),
    ('bad_result_traceback', [()], {}),
    ('replaced_mid_loop', [(10,)], {}),
    ('replaced_by_itself', [()], {}),
    ('subclasses', [()], {}),
    ('not_a_function', [()], {}),
    ('tracing_started_inside', [()], {}),
]
