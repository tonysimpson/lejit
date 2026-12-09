# Small bodies whose branches meet again (and, or, if/else, ternaries,
# chained comparisons) inlined into their compiled callers: each path is
# compiled on its own past the join. Results, exceptions raised after a
# join (traceback lines, the inlined frame's and its caller's lines seen
# from a callee) and frames read in the body must be CPython's.
import sys

import lejit


def both(a, b):
    return a and b


def either(a, b):
    return a or b


def nested(a, b, c):
    return (a and b) or (c and not a)


def if_both(a, b):
    if a > 0 and b > 0:
        r = a + b
    else:
        r = a - b
    return r * 2


def if_else_meet(a):
    if a & 1:
        x = 'odd'
    else:
        x = 'even'
    return x + str(a)


def ternary(a):
    return 'big' if a > 2 else 'small'


def chained(a, b, c):
    return a < b < c


def two_joins(a, b):
    x = a if a > b else b
    y = 1 if a & 1 else 2
    return x + y


def joins_called(n):
    out = []
    for i in range(n):
        out.append((both(i & 1, i), either(i & 2, 'z'), nested(i & 1, i & 2,
                    i & 4), if_both(i - 2, 3 - i), if_else_meet(i),
                    ternary(i), chained(1, i, 4), two_joins(i, 3)))
    return out


def inlinable(n):
    # calls of these are inlined; past a few copies, a body isn't
    return [lejit._core._inlinable(f.__code__) for f in
            (both, either, nested, if_both, if_else_meet, ternary, chained,
             two_joins, many_joins)]


def many_joins(a):
    x = 1 if a & 1 else 2
    y = 1 if a & 2 else 2
    z = 1 if a & 4 else 2
    return x + y + z


def many_called(n):
    return [many_joins(i) for i in range(n)]


def fails_after(a, b):
    x = a or b
    return 10 // x


def lines_of(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name,
                    tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno))
        tb = tb.tb_next
    return out


def raises_after_join(n):
    out = []
    for i in range(n):
        try:
            out.append(fails_after(i & 1, 0))
        except ZeroDivisionError as e:
            out.append(lines_of(e))
    return out


def where():
    f = sys._getframe(1)
    b = f.f_back
    return (f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
            b.f_code.co_name, b.f_lineno - b.f_code.co_firstlineno,
            sorted(k for k in f.f_locals))


def asks_after_join(a, get):
    x = 'yes' if a else 'no'
    return x, get()


def frames_after_join(n):
    out = []
    for i in range(n):
        out.append(asks_after_join(i & 1, where))
    return out


def reads_frame(a, b):
    c = a and b
    f = sys._getframe()
    return c, f.f_code.co_name, sorted(
        (k, v) for k, v in f.f_locals.items() if k != 'f')


def frame_read_inside(n):
    return [reads_frame(i & 1, i) for i in range(n)]


class Pair:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def larger(p, q):
    return p if p.x > q.x or p.y > q.y else q


def pick(p):
    return p.x if p.x and p.y else p.y


def virtual_arguments(n):
    t = 0
    for i in range(n):
        p = Pair(i, i & 3)
        q = Pair(3, i)
        t += larger(p, q).y + pick(p)
    return t


class Branched:
    def __init__(self, a, b):
        if a and b:
            self.y = b
            self.x = a
        else:
            self.x = a
            self.y = b


def branched_init(n):
    s = 0
    for i in range(n):
        o = Branched(i & 1, i)
        s += o.x + o.y
    return s


def chain(a, b):
    return both(a, b) or either(b, a)


def nested_inlined(n):
    return [chain(i & 1, i & 2) for i in range(n)]


CASES = [
    ('joins_called', [(9,)], {}),
    ('inlinable', [(1,)], {'checked': 'reads what LeJIT inlines',
                           'expected': [[True] * 8 + [False]]}),
    ('many_called', [(9,)], {}),
    ('raises_after_join', [(4,)], {}),
    ('frames_after_join', [(4,)], {}),
    ('frame_read_inside', [(4,)], {}),
    ('virtual_arguments', [(50,)], {}),
    ('branched_init', [(50,)], {}),
    ('nested_inlined', [(9,)], {}),
]
