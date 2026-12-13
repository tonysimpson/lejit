# Each size's freed blocks are kept for reuse up to a cap, past which they
# are given back to the allocator: many freed at once, then made again,
# hold what they are given; the leak check counts the blocks kept.
import sys


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def made_dropped_made(n):
    objs = [P(i, -i) for i in range(n)]
    first = sum(o.x - o.y for o in objs)
    objs = None
    again = [P(i, i) for i in range(n)]
    return first, sum(o.x + o.y for o in again)


def gen(i):
    yield i
    yield i + 1


# each level's generator ended and freed as the recursion returns: freed
# one after another by compiled code that knows them, and counted
def ended_on_return(n):
    g = gen(n)
    t = next(g)
    if n > 0:
        t += ended_on_return(n - 1)
    for x in g:
        t += x
    return t


def ended_gens_freed(n):
    was = sys.getrecursionlimit()
    sys.setrecursionlimit(max(was, n + 1000))
    try:
        return ended_on_return(n)
    finally:
        sys.setrecursionlimit(was)


CASES = [
    ('made_dropped_made', "[(10,), (70000,)]",
     {'timeout': (90, 'more blocks than a size keeps, made and dropped in '
                      'each of the leak rounds')}),
    ('ended_gens_freed', "[(10,), (5000,)]", {}),
]
