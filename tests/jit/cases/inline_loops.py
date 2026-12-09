# Small bodies with loops inlined into their compiled callers: each call
# site has the body's merge points to itself. Results, exceptions raised
# in the loop (traceback lines, the inlined frame's and its caller's lines
# seen from a callee), frames read in the loop, the eval breaker at the
# inlined loop's head and the recursion limit must be CPython's.
import signal
import sys

import lejit


def total(n):
    s = 0
    for i in range(n):
        s += i
    return s


def over_list(xs):
    s = 0
    for x in xs:
        s += x * 2
    return s


def find(xs, v):
    for i, x in enumerate(xs):
        if x == v:
            return i
    return -1


def countdown(n):
    while n > 0:
        n -= 1
        if n == 3:
            break
    return n


def odd_sum(n):
    s = 0
    i = 0
    while i < n:
        i += 1
        if i & 1 == 0:
            continue
        s += i
    return s


def squares(n):
    for i in range(n):
        yield i * i


def over_gen(n):
    s = 0
    for v in squares(n):
        s += v
    return s


class Upto:
    def __init__(self, n):
        self.i = 0
        self.n = n

    def __iter__(self):
        return self

    def __next__(self):
        if self.i >= self.n:
            raise StopIteration
        self.i += 1
        return self.i


def over_iterator(n):
    s = 0
    for v in Upto(n):
        s += v
    return s


def loops_called(n):
    out = []
    for k in range(n):
        out.append((total(k), over_list([k, 1, 2]), find([1, 2, 3, 4], k),
                    countdown(k), odd_sum(k), over_gen(k),
                    over_iterator(k)))
    return out


def inlinable(n):
    # calls of these are inlined
    return [lejit._core._inlinable(f.__code__) for f in
            (total, over_list, find, countdown, odd_sum, over_gen,
             over_iterator, row_total)]


def row_total(row):
    s = 0
    for x in row:
        s += total(x)
    return s


def nested_loops(n):
    # a looping body inlined into a looping body inlined into a loop
    return [row_total([k, k + 1, 2]) for k in range(n)]


def two_sites(n):
    # each call site has its own blocks: one passes ints, one floats
    a = b = 0
    for k in range(n):
        a += over_list([k, 2])
        b += over_list([k + 0.5, 1.5])
    return a, b


def lines_of(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name,
                    tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno))
        tb = tb.tb_next
    return out


def divides(xs, d):
    s = 0
    for x in xs:
        s += x // d
        d -= 1
    return s


def raises_in_loop(n):
    out = []
    for k in range(n):
        try:
            out.append(divides([1, 2, 3, 4], k))
        except ZeroDivisionError as e:
            out.append(lines_of(e))
    return out


def where():
    f = sys._getframe(1)
    b = f.f_back
    return (f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
            b.f_code.co_name, b.f_lineno - b.f_code.co_firstlineno,
            sorted(k for k in f.f_locals))


def asks_in_loop(n, get):
    out = []
    for i in range(n):
        out.append(get())
    return out


def frames_in_loop(n):
    return [asks_in_loop(k & 3, where) for k in range(n)]


def reads_frame(n):
    s = 0
    for i in range(n):
        s += i
    f = sys._getframe()
    return s, f.f_code.co_name, sorted(
        (k, v) for k, v in f.f_locals.items() if k != 'f')


def frame_read_inside(n):
    return [reads_frame(k) for k in range(n)]


def caller_line():
    f = sys._getframe(1)
    return f.f_lineno - f.f_code.co_firstlineno


def lines_in_loop(n):
    out = []
    for i in range(n):
        out.append(caller_line())
    return out


def frame_lines(n):
    return [lines_in_loop(k & 3) for k in range(n)]


class Pair:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def biggest(ps):
    best = ps[0]
    for p in ps:
        if p.x + p.y > best.x + best.y:
            best = p
    return best


def walk(p, n):
    s = 0
    for i in range(n):
        s += p.x * i + p.y
    return s


def virtual_arguments(n):
    t = 0
    for i in range(n):
        p = Pair(i, i & 3)
        t += walk(p, 4) + walk(Pair(1, i), 3)
    return t


def virtual_list_argument(n):
    t = 0
    for i in range(n):
        t += biggest([Pair(i, 1), Pair(2, i & 3), Pair(1, 1)]).x
    return t


def early_return(xs):
    for x in xs:
        if x < 0:
            return x
    return None


def returns_early(n):
    return [early_return([1, 2, -k, 3]) for k in range(n)]


def on_alarm(signum, frame):
    raise KeyboardInterrupt


def spin(flag):
    # on one line, as where the handler runs in it differs between runs
    i = 0
    while not flag: i += 1  # noqa: E701
    return i


def breaker_in_loop(n):
    # the handler runs at the inlined loop's head, the loop's only test,
    # and its exception leaves the inlined frame from there
    old = signal.signal(signal.SIGALRM, on_alarm)
    out = []
    try:
        for k in range(n):
            signal.setitimer(signal.ITIMER_REAL, 0.005)
            try:
                out.append(spin([]))
            except KeyboardInterrupt as e:
                out.append(('interrupted', lines_of(e)))
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, old)
    return out


def recurse(n):
    s = 0
    for i in range(2):
        s += i
    return s + recurse(n - 1) if n else s


def recursion_limit(n):
    out = []
    for k in range(n):
        try:
            out.append(recurse(10 ** 6))
        except RecursionError:
            out.append('deep')
    return out


CASES = [
    ('loops_called', [(9,)], {}),
    ('inlinable', [(1,)], {'checked': 'reads what LeJIT inlines',
                           'expected': [[True] * 8]}),
    ('nested_loops', [(9,)], {}),
    ('two_sites', [(9,)], {}),
    ('raises_in_loop', [(6,)], {}),
    ('frames_in_loop', [(6,)], {}),
    ('frame_read_inside', [(5,)], {}),
    ('frame_lines', [(6,)], {}),
    ('virtual_arguments', [(50,)], {}),
    ('virtual_list_argument', [(50,)], {}),
    ('returns_early', [(5,)], {}),
    ('breaker_in_loop', [(3,)], {}),
    ('recursion_limit', [(2,)], {}),
]
