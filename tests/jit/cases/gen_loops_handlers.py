# A generator with a try or with that has no yield in it, compiled into
# the for loop that steps it: its handlers run at its own level, before
# an exception goes on to the consumer. What Python sees must be CPython's:
# the exception handled inside a handler and the one handled after it, an
# exception's context, a with's __exit__ and the traceback of what it
# raises again, PEP 479 only for a StopIteration that leaves the body,
# frames asked for in a handler, the consumer's own exceptions, which
# never reach the generator's handlers, a return through a finally, a
# loop inside a try, and (3.12+) list, set and dict comprehensions
# compiled inline, each with its own handler.
import sys

LOG = []


def tb_lines(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name,
                    tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno))
        tb = tb.tb_next
    return out


def run(f):
    try:
        return f()
    except Exception as e:
        return ('raised', type(e).__name__, str(e), tb_lines(e)[1:],
                type(e.__context__).__name__, type(e.__cause__).__name__)


def parsed(xs):
    for s in xs:
        try:
            v = int(s)
        except ValueError:
            v = -1
        yield v


def parsing(n):
    xs = [str(i) if i % 3 else 'x%d' % i for i in range(n)]
    out = [y for y in parsed(xs)]
    t = 0
    for y in parsed(xs):
        t += y
    out.append(t)
    return out


# the handled exception and the context, in the handler and after it
def seen(xs):
    for x in xs:
        try:
            if x % 2:
                raise KeyError(x)
            got = ('none', sys.exc_info()[0])
        except KeyError as e:
            got = ('caught', sys.exc_info()[1] is e, type(e.__context__))
        after = sys.exc_info()[0]
        yield got, after


def exc_info_seen(n):
    out = [y for y in seen(range(n))]
    try:
        raise IndexError('consumer')
    except IndexError:
        # the consumer's handled exception is the context there, and is
        # handled again after the generator's handler
        for y in seen(range(n)):
            out.append((y, sys.exc_info()[0]))
    return out


def raises_in_handler(xs):
    for x in xs:
        try:
            {}[x]
        except KeyError:
            if x == 2:
                raise ValueError('in handler')
            v = x
        yield v


def raise_from(xs):
    for x in xs:
        try:
            {}[x]
        except KeyError as e:
            if x == 1:
                raise TypeError('from') from e
        yield x


def handler_raises(n):
    out = [run(lambda: [y for y in raises_in_handler(range(n))])]
    out.append(run(lambda: [y for y in raise_from(range(n))]))
    try:
        raise IndexError('consumer')
    except IndexError:
        out.append(run(lambda: [y for y in raises_in_handler(range(n))]))
    return out


class Managed:
    def __init__(self, name, swallow=False):
        self.name = name
        self.swallow = swallow

    def __enter__(self):
        LOG.append(('enter', self.name))
        return self

    def __exit__(self, t, v, tb):
        LOG.append(('exit', self.name, t, sys.exc_info()[0]))
        return self.swallow


def withs(xs, swallow):
    t = 0
    for x in xs:
        with Managed(x, swallow):
            if x == 2:
                raise KeyError(x)
            t += x
        yield t


def with_exits(n):
    del LOG[:]
    out = [y for y in withs(range(n), True)]
    out.append(run(lambda: [y for y in withs(range(n), False)]))
    out.append(list(LOG))
    return out


# a StopIteration caught inside the body is no RuntimeError; one that
# leaves it is
def stops(xs):
    for x in xs:
        try:
            if x == 1:
                raise StopIteration(x)
        except StopIteration as e:
            x = ('caught', e.value)
        if x == 3:
            raise StopIteration('out')
        yield x


def pep479(n):
    return run(lambda: [y for y in stops(range(n))])


# frames asked for in a handler: the generator's own, as in CPython
def frame_of_caller():
    f = sys._getframe(1)
    return f.f_code.co_name, sorted(f.f_locals), f.f_lineno - \
        f.f_code.co_firstlineno


def asks_frame(xs):
    for x in xs:
        try:
            {}[x]
        except KeyError as e:
            got = frame_of_caller()
            tb = e.__traceback__
            got += (tb.tb_frame.f_code.co_name, sorted(tb.tb_frame.f_locals))
        yield got


def frames_in_handler(n):
    return [y for y in asks_frame(range(n))]


# the consumer's body raising: the generator's handlers, behind its
# yield, see nothing
def guarded(xs):
    for x in xs:
        try:
            v = x * 2
        except Exception:
            LOG.append('wrong handler')
            v = None
        yield v


def consumer_raises(n):
    del LOG[:]
    out = []
    try:
        for y in guarded(range(n)):
            if y == 4:
                raise KeyError(y)
            out.append(y)
    except KeyError as e:
        out.append(('consumer', tb_lines(e)))
    out.append(list(LOG))
    return out


# a return through a finally, after the yields
def finally_return(xs):
    for x in xs:
        yield x
    try:
        LOG.append('try')
        return 'done'
    finally:
        LOG.append('finally')


def returns_through_finally(n):
    del LOG[:]
    out = [y for y in finally_return(range(n))]
    out.append(list(LOG))
    return out


# a loop inside a try, whose head is a place a step can stop at
def summed_rows(rows):
    for row in rows:
        try:
            t = 0
            for v in row:
                t += 10 // v
        except ZeroDivisionError:
            t = None
        yield t


def loop_in_try(n):
    # the last raises after steps that paused at the inner loop's head
    rows = [list(range(i, i + 3)) for i in range(n)] + [[3, 2, 1, 0]]
    return [y for y in summed_rows(rows)]


# nested trys, and a with around a try
def nested(xs):
    for x in xs:
        try:
            try:
                v = 100 // x
            except ZeroDivisionError:
                v = [][x]
        except IndexError:
            v = 'index'
        with Managed('m', True):
            try:
                v = (v, {}[v])
            except KeyError:
                v = (v, 'missing')
        yield v


def nested_handlers(n):
    del LOG[:]
    out = [y for y in nested(range(n))]
    out.append(len(LOG))
    return out


# comprehensions in the body, compiled inline on 3.12+
def comprehended(xs):
    for x in xs:
        ys = [x * i for i in range(3)]
        zs = {i % 2 for i in ys}
        d = {i: x for i in zs}
        yield ys, zs, d


def comprehension_raises(xs):
    for x in xs:
        try:
            ys = [10 // (i - x) for i in range(3)]
        except ZeroDivisionError:
            ys = None
        yield ys


def comprehensions(n):
    out = [y for y in comprehended(range(n))]
    out.append([y for y in comprehension_raises(range(n))])
    i = 'outer'
    out.append(([y for y in comprehended(range(2))], i))
    return out


def _comprehensions_inlined():
    # a comprehension runs in its function's own frame (PEP 709), not in a
    # function of its own, so what it calls is inlined in that frame
    code = (lambda: [x for x in ()]).__code__
    return not any(hasattr(c, 'co_code') for c in code.co_consts)


COMPREHENSIONS_INLINED = _comprehensions_inlined()

GEN_SNAPSHOT_WHY = (
    'A frame of a generator compiled into its loop is a snapshot '
    'owned by no generator (accepted, Tony 9 Dec 2026)')

CASES = [
    ('parsing', [(0,), (1,), (7,)], {}),
    ('exc_info_seen', [(4,)], {}),
    ('handler_raises', [(4,)], {}),
    ('with_exits', [(4,)], {}),
    ('pep479', [(5,)], {}),
    ('frames_in_handler', [(3,)],
     {'xfail': GEN_SNAPSHOT_WHY} if COMPREHENSIONS_INLINED else {}),
    ('consumer_raises', [(4,)], {}),
    ('returns_through_finally', [(0,), (3,)], {}),
    ('loop_in_try', [(0,), (4,)], {}),
    ('nested_handlers', [(4,)], {}),
    ('comprehensions', [(0,), (4,)], {}),
]
