# Several paused generators of one function, of which one goes down a path
# compiled only then, which needs a bigger stack than any of them was
# given: the others, resumed after, take that path too, by the jumps
# already patched to it, so their stacks must have grown with it.


def wide(*a):
    return len(a)


def gen():
    x = yield 1
    if x:
        x = wide(x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x,
                 x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x,
                 x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x,
                 x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x)
        x = (x, [x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x,
                 x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x, x])
    yield x


def paused_others(n):
    gs = [gen() for _ in range(n)]
    for g in gs:
        next(g)
    return [g.send(True) for g in gs]


CASES = [
    ('paused_others', [(5,), (5,), (1,)], {}),
]
