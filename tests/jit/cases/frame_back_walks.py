# f_back walks from a frame inlined in a compiled function that ceval
# called: the inlined frame's caller is the function it is inlined in,
# not that function's caller.
import sys


def walker(levels, b=None, c=None):
    # a loop: compiled as its own frame, not inlined
    f = sys._getframe()
    n = levels[0] if b is None else b
    while n > 0:
        nxt = f.f_back
        if nxt is None:
            break
        f = nxt
        n -= 1
    return f.f_code.co_name


def one_arg(levels):
    return walker(levels)


def three_args(levels, b, c):
    return walker(levels, b, c)


def inlined_callers(rounds, levels):
    out = []
    for i in range(rounds):
        out.append(one_arg(levels))
    for i in range(rounds):
        out.append(three_args(levels, levels[0], levels))
    return out


CASES = [
    # the second call runs the code the first compiled
    ('inlined_callers', [(4, [2]), (4, [2])], {}),
]
