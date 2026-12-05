# Generators that compiled code steps run on stacks of their own
# (segments.h); every call their bodies make, a step of another generator
# included, runs on the thread's stack. What Python sees must be
# CPython's: callees not inlined (recursive), their exceptions and
# tracebacks, frames walked from a callee through the bodies on their
# stacks, a recursion limit reached from a body, tracing turned on in a
# body's callee, and a yield from tree whose levels each run on their own
# stack. A yield passes its value as a return does, in its kind (an int,
# a float, a tuple, a bool), while the body keeps what it still holds.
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


CASES = [
    ('values', [(4,)], {}),
    ('calls', [(5,)], {}),
    ('raises', [(3,)], {}),
    ('too_deep', [(100000,)], {}),
    ('traced', [(3,)], {}),
]
