# Functions with free variables or cells of their own called from C
# (sorted, map, list.sort, heapq, type.__call__) run with no real frame
# (eval_hook.c:frameless_cells_run): the call makes their cells and copies
# their free variables' cells as the frame's start would. Each case reads
# them back as Python sees them: results, f_locals, tracebacks (whose
# dead frames have no locals under LeJIT, so only names and lines are
# compared), a hand-off
# to ceval when tracing starts inside, and recursion through C.
import heapq
import sys


def by_offset(n):
    k = 3
    data = [(i * 7) % n for i in range(n)]
    return sorted(data, key=lambda x: (x + k) % n)


def mapped_and_sorted(n):
    k = [2]
    out = list(map(lambda x: x * k[0], range(n)))
    k[0] = 5
    data = list(range(n, 0, -1))
    data.sort(key=lambda x: -x * k[0])
    return out, data


class Item:
    def __init__(self, v):
        self.v = v

    def __lt__(self, other):
        return self.v < other.v


class Ranked(Item):
    def __init__(self, v):
        super().__init__(v)
        self.rank = -v

    def __lt__(self, other):
        return super().__lt__(other) if self.v != other.v else False


def heaps(n):
    k = 4
    h = []
    for i in range(n):
        heapq.heappush(h, ((i * k) % n, i))
    first = [heapq.heappop(h) for _ in range(n)]
    items = [Ranked((i * 5) % n) for i in range(n)]
    heapq.heapify(items)
    second = [heapq.heappop(items).v for _ in range(n)]
    return first, second


def super_from_c(n):
    made = list(map(Ranked, range(n)))
    return ([(r.v, r.rank) for r in made],
            [r.v for r in sorted(made[::-1])])


def _counted(x):
    total = x

    def add(v):
        nonlocal total
        total += v
    add(1)
    add(x)
    return total


def cell_written_inside(n):
    return sorted(range(n), key=_counted), list(map(_counted, range(n)))


def _cell_arg(x, y=10, *rest, z=1, **kw):
    def inner():
        return x + y + z + len(rest) + len(kw)
    x += 1
    return inner()


def cell_arguments(n):
    return (list(map(_cell_arg, range(n))),
            list(map(_cell_arg, range(n), range(n), range(n))))


def frame_locals(n):
    k = 7

    def peek(x):
        v = x + k
        return v, sorted(sys._getframe().f_locals.items())
    return list(map(peek, range(n)))


def with_locals(n):
    k = 7

    def peek(x):
        v = x + k
        return sorted(locals().items())
    return list(map(peek, range(n)))


def traceback_of(n):
    k = 2

    def fails(x):
        def inner():
            return x
        if x == k:
            raise ValueError(inner())
        return x
    try:
        list(map(fails, range(n)))
    except ValueError as e:
        tb = e.__traceback__
        out = []
        while tb is not None:
            f = tb.tb_frame
            out.append((f.f_code.co_name,
                        tb.tb_lineno - f.f_code.co_firstlineno))
            tb = tb.tb_next
        return out, e.args


_events = []


def _tracer(frame, event, arg):
    _events.append((frame.f_code.co_name, event))
    return _tracer


def handoff_traced(n):
    del _events[:]
    k = 3

    def traced(x):
        total = x

        def add(v):
            nonlocal total
            total += v + k
        add(1)
        sys.settrace(_tracer)
        add(2)
        y = total * 2
        sys.settrace(None)
        return y, total
    out = list(map(traced, range(n)))
    return out, sorted(set(_events))


def recursion(n):
    k = 1

    def down(x):
        return sum(map(down, [x - k] if x > 0 else [])) + x
    return down(n)


def recursion_limit(n):
    k = 1

    def down(x):
        return sum(map(down, [x - k])) + 1
    old = sys.getrecursionlimit()
    sys.setrecursionlimit(80)
    try:
        down(n)
    except RecursionError:
        return 'limit'
    finally:
        sys.setrecursionlimit(old)
    return 'no limit'


CASES = [
    ('by_offset', [(20,)], {}),
    ('mapped_and_sorted', [(6,)], {}),
    ('heaps', [(9,)], {}),
    ('super_from_c', [(6,)], {}),
    ('cell_written_inside', [(6,)], {}),
    ('cell_arguments', [(4,)], {}),
    ('frame_locals', [(3,)], {}),
    ('with_locals', [(3,)], {}),
    ('traceback_of', [(5,)], {}),
    ('handoff_traced', [(3,)], {}),
    ('recursion', [(30,)], {}),
    ('recursion_limit', [(200,)], {}),
]
