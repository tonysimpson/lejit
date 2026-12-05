# Generators that compiled code steps run on stacks of their own
# (segments.h); every call their bodies make, a step of another generator
# included, runs on the thread's stack. What Python sees must be
# CPython's: callees not inlined (recursive), their exceptions and
# tracebacks, frames walked from a callee through the bodies on their
# stacks, a recursion limit reached from a body, tracing turned on in a
# body's callee, and a yield from tree whose levels each run on their own
# stack. A yield passes its value as a return does, in its kind (an int,
# a float, a tuple, a bool), while the body keeps what it still holds. A
# body left paused by a break is closed on its stack, GeneratorExit raised
# at its yield: its finally blocks, a return or another yield in its
# handler, an error from it written as unraisable; one paused in a yield
# from closes its inner first. A body that raises ends its step with the
# exception, StopIteration turned into RuntimeError.
import re
import sys


def rec(n):
    return 1 if n <= 1 else rec(n - 1) + 1


def walker():
    f = sys._getframe()
    names = []
    while f is not None and len(names) < 6:
        names.append(f.f_code.co_name)
        f = f.f_back
    return names


def boom(x):
    if x == 2:
        raise ValueError(x)
    return rec(x)


def tb_names(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append(tb.tb_frame.f_code.co_name)
        tb = tb.tb_next
    return out


class Tree:
    def __init__(self, left, value, right):
        self.left = left
        self.value = value
        self.right = right

    def __iter__(self):
        if self.left:
            yield from self.left
        try:
            yield boom(self.value), rec(self.value + 3), walker()
        except ValueError as e:
            yield 'raised', tb_names(e)
        if self.right:
            yield from self.right


def tree(lo, hi):
    if lo >= hi:
        return None
    mid = (lo + hi) // 2
    return Tree(tree(lo, mid), mid, tree(mid + 1, hi))


def consume(it):
    out = []
    for v in it:
        out.append(v)
    return out


def calls(n):
    return [consume(tree(0, n)) for _ in range(3)]


class Raising:
    def __iter__(self):
        yield 1
        yield boom(2)


def raises(n):
    out = []
    for _ in range(n):
        try:
            consume(Raising())
        except ValueError as e:
            out.append(tb_names(e))
    return out


def deep(n):
    try:
        return rec(n)
    except RecursionError:
        return 'too deep'


class Deep:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        yield deep(self.n)
        yield deep(10)


def too_deep(n):
    return [consume(Deep(n)) for _ in range(3)]


EVENTS = []


def tracer(frame, event, arg):
    EVENTS.append((event, frame.f_code.co_name))
    return tracer


def start_trace():
    sys.settrace(tracer)
    return 1


class Traced:
    def __iter__(self):
        yield 1
        yield start_trace()
        yield rec(2)
        sys.settrace(None)


def traced(n):
    out = []
    for _ in range(n):
        del EVENTS[:]
        out.append((consume(Traced()), list(EVENTS)))
    return out


def kinds(n):
    held = [n]
    if n > 0:
        yield from kinds(n - 1)
    yield n * 2
    yield 1.5 * n
    yield (held, n + 1)
    held.append(n)
    yield n > 2
    yield held


def values(n):
    return [consume(kinds(n)) for _ in range(3)]


LOG = []


def fin(n):
    try:
        for i in range(n):
            yield i
    finally:
        LOG.append(('fin', sys.exc_info()[0].__name__))


def catch_return(n):
    try:
        for i in range(n):
            yield i * 2.5
    except GeneratorExit:
        LOG.append('caught')
        return 'returned'


def ignores(n):
    for i in range(n):
        try:
            yield (i, i + 1)
        except GeneratorExit:
            LOG.append(('ignored', i))


def raises_in_finally(n):
    try:
        for i in range(n):
            yield i
    finally:
        raise KeyError(n)


def stops_in_finally(n):
    try:
        for i in range(n):
            yield i
    finally:
        raise StopIteration


def nested(n):
    for i in range(n):
        try:
            try:
                yield i > 1
            finally:
                LOG.append(('inner', i))
        except GeneratorExit:
            LOG.append(('outer', i))
            raise


def delegating(n):
    try:
        yield from fin(n)
    finally:
        LOG.append('delegating')


def until(make, n, stop):
    out = []
    for x in make(n):
        if len(out) == stop:
            break
        out.append(x)
    return out


def unraisable(u):
    msg = u.err_msg and re.sub(r' at 0x[0-9a-f]+', '', u.err_msg)
    out = [msg, type(u.exc_value).__name__, str(u.exc_value)]
    if u.exc_value.__context__ is not None:
        out.append(type(u.exc_value.__context__).__name__)
    out.append(tb_names(u.exc_value))
    LOG.append(tuple(out))


def closed(n):
    out = []
    old = sys.unraisablehook
    sys.unraisablehook = unraisable
    try:
        for make in (fin, catch_return, ignores, raises_in_finally,
                     stops_in_finally, nested, delegating):
            del LOG[:]
            out.append((until(make, n, 2), list(LOG)))
    finally:
        sys.unraisablehook = old
    return out


def ends_raising(n):
    out = []
    for make in (Raising, stops):
        try:
            out.append(consume(make()))
        except (ValueError, RuntimeError) as e:
            out.append((type(e).__name__, str(e), tb_names(e)))
    return out


def stops():
    yield 1
    raise StopIteration


CASES = [
    ('values', [(4,)], {}),
    ('calls', [(5,)], {}),
    ('raises', [(3,)], {}),
    ('too_deep', [(100000,)], {}),
    ('traced', [(3,)], {}),
    ('closed', [(5,)] * 3, {}),
    ('ends_raising', [(3,)] * 3, {}),
]
