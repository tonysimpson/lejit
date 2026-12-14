# Iterators whose class defines __iter__ and __next__ in Python: a for
# loop, next() and iter() call them as CPython does, a StopIteration
# from __next__ ending a for loop and giving next()'s default, and
# anything else (another exception, a __next__ that isn't a function, a
# missing one, an __iter__ that returns no iterator, or raises) as CPython's.
import sys
import traceback


class Count:
    def __init__(self, n):
        self.i = 0
        self.n = n

    def __iter__(self):
        return self

    def __next__(self):
        self.i += 1
        if self.i > self.n:
            raise StopIteration
        return self.i


class Stop(StopIteration):
    pass


class SubStop(Count):
    def __next__(self):
        self.i += 1
        if self.i > self.n:
            raise Stop('sub')
        return self.i * 10


class ValueStop(Count):
    def __next__(self):
        self.i += 1
        if self.i > self.n:
            raise StopIteration(self.i, 'value')
        return -self.i


class Fails(Count):
    def __next__(self):
        self.i += 1
        if self.i > self.n:
            raise ValueError('done at %d' % self.i)
        return self.i


class NextNone(Count):
    __next__ = None


class IterBad:
    def __iter__(self):
        return 5


class IterOther:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        return Count(self.n)


class IterGen:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        for i in range(self.n):
            yield i * i


class Calls(Count):
    # __next__ calls another function that ends the iteration
    def __next__(self):
        return self.step()

    def step(self):
        self.i += 1
        if self.i > self.n:
            raise StopIteration
        return self.i


def msg(f, *a):
    try:
        return ('ok', f(*a))
    except BaseException as e:
        return (type(e).__name__, str(e), e.args)


def loops(n):
    out = []
    for k in range(n):
        for x in Count(k):
            out.append(x)
        for x in SubStop(k):
            out.append(x)
        for x in ValueStop(k):
            out.append(x)
        for x in Calls(k):
            out.append(x)
        for x in IterOther(k):
            for y in Count(x):
                out.append((x, y))
        for x in Count(k + 3):
            if x == 2:
                break
            out.append(x)
        else:
            out.append('else')
        for x in Count(k):
            out.append(x)
        else:
            out.append('else')
    return out


def totals(n):
    t = 0
    for k in range(n):
        c = Count(k)
        for x in c:
            t += x
        t += c.i
    return t


def ends_unseen(n):
    # the loop's StopIteration is gone: not in sys.exc_info, not the
    # context of a later exception
    out = []
    for k in range(n):
        try:
            raise KeyError(k)
        except KeyError:
            for x in Count(k):
                out.append(x)
            out.append(repr(sys.exc_info()[1]))
            try:
                raise ValueError(k)
            except ValueError as e:
                out.append(repr(e.__context__))
        out.append(sys.exc_info())
    return out


def errors(n):
    out = []
    for k in range(n):
        for f in (Fails, NextNone):
            try:
                for x in f(k):
                    out.append(x)
            except Exception as e:
                out.append((type(e).__name__, str(e)))
        try:
            for x in IterBad():
                out.append(x)
        except TypeError as e:
            out.append(str(e))
    return out


def error_traceback(n):
    out = []
    for k in range(n):
        try:
            for x in Fails(k):
                out.append(x)
        except ValueError:
            tb = sys.exc_info()[2]
            out.append([(fs.name, fs.line) for fs in traceback.extract_tb(tb)])
            while tb.tb_next is not None:
                tb = tb.tb_next
            it = tb.tb_frame.f_locals['self']
            out.append((type(it).__name__, it.i, it.n))
    return out


def nexts(n):
    out = []
    for k in range(n):
        c = Count(2)
        out.append(next(c))
        out.append(next(c, 'default'))
        out.append(next(c, 'default'))
        out.append(msg(next, c))
        s = SubStop(1)
        out.append((next(s), next(s, 'sub default')))
        v = ValueStop(0)
        out.append(msg(next, v))
        out.append(next(ValueStop(0), None))
        out.append(msg(next, Fails(0)))
        out.append(msg(next, Fails(0), 'default'))
        out.append(msg(next, NextNone(1)))
        out.append(msg(next, IterOther(1)))
        out.append(next(Calls(1)))
    return out


def iters(n):
    out = []
    for k in range(n):
        c = Count(k)
        out.append(iter(c) is c)
        out.append(list(iter(IterOther(k))))
        out.append(list(iter(IterGen(k))))
        out.append(msg(iter, IterBad()))
        out.append(type(iter(NextNone(1))).__name__)
        it = iter(Count(k))
        out.append([next(it, None) for _ in range(k + 1)])
        out.append(list(iter(Count(5).__next__, 3)))
    return out


class IterRaises:
    def __iter__(self):
        raise ValueError('no iterator')


class Pairs:
    # holds the iterators of what it is given, as zip does
    def __init__(self, a, b):
        self.its = (iter(a), iter(b))

    def __iter__(self):
        return self

    def __next__(self):
        its = self.its
        return (next(its[0]), next(its[1]))


def loop(it):
    out = []
    for x in it:
        out.append(x)
    return out


def for_iters(n):
    # a for loop's __iter__, inlined into GET_ITER: what it returns
    # checked, an exception it raises with its frame in the traceback,
    # and an instance holding iterators of slices
    out = []
    for k in range(n):
        items = [str(i) for i in range(k + 3)]
        for pair in Pairs(items[:-1], items[1:]):
            out.append(pair)
        for x in IterOther(k):
            out.append(x)
        for x in IterGen(k):
            out.append(x)
        out.append(msg(loop, IterBad()))
        try:
            for x in IterRaises():
                out.append(x)
        except ValueError as e:
            tb = e.__traceback__
            out.append([(fs.name, fs.line) for fs in traceback.extract_tb(tb)])
    return out


def replaced(n):
    class R:
        def __init__(self):
            self.i = 0

        def __iter__(self):
            return self

        def __next__(self):
            self.i += 1
            if self.i > 2:
                raise StopIteration
            return 'first'
    out = []
    for k in range(n):
        out.append(list(x for x in R()))
        for x in R():
            out.append(x)
        if k == 1:
            R.__next__ = Count.__next__
            R.n = 0
        if k == 2:
            del R.__next__
            out.append(msg(next, R()))
            try:
                for x in R():
                    out.append(x)
            except TypeError as e:
                out.append(str(e))
            R.__next__ = Count.__next__
            R.n = 1
    return out


class TraceStart(Count):
    # starts tracing from inside __next__, before raising StopIteration
    def __next__(self):
        self.i += 1
        if self.i > self.n:
            sys.settrace(TRACER)
            raise StopIteration
        return self.i


EVENTS = []


def TRACER(frame, event, arg):
    if event == 'exception':
        EVENTS.append((frame.f_code.co_name, arg[0].__name__,
                       sorted(frame.f_locals)))
    return TRACER


def traced(n):
    out = []
    for k in range(n):
        del EVENTS[:]
        sys.settrace(TRACER)
        try:
            for x in Count(k):
                out.append(x)
        finally:
            sys.settrace(None)
        out.append(list(EVENTS))
        del EVENTS[:]
        try:
            for x in TraceStart(k):
                out.append(x)
        finally:
            sys.settrace(None)
        out.append(list(EVENTS))
    return out


CASES = [
    ('loops', [(0,), (4,)], {}),
    ('totals', [(30,)], {}),
    ('ends_unseen', [(3,)], {}),
    ('errors', [(3,)], {}),
    ('error_traceback', [(3,)], {}),
    ('nexts', [(3,)], {}),
    ('iters', [(3,)], {}),
    ('for_iters', [(4,)], {}),
    ('replaced', [(5,)], {}),
    ('traced', [(3,)], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, DEAD
CASES = marked(CASES, {
    'error_traceback': DEAD,
})
