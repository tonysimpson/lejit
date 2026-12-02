# A frame holding compact instances across a C call that runs Python, read
# by that Python, then using them after the call.
import gc
import sys


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def read_locals(_):
    sys._getframe(1).f_locals
    return 1


def walk_back(_):
    f = sys._getframe(1)
    names = 0
    while f is not None:
        names += len(f.f_locals)
        f = f.f_back
    return 1


def referents(_):
    gc.get_referents(sys._getframe(1))
    return 1


def objects(_):
    gc.get_objects()
    return 1


def read_and_raise(_):
    sys._getframe(1).f_locals
    raise KeyError(1)


def raised(n):
    total = 0
    for i in range(n):
        p = P(i, i + 1)
        q = P(p, 2)
        try:
            sum(map(read_and_raise, [0]))
        except KeyError:
            total += 1
        total += p.x + q.y + q.x.y
    return total


def held(look, n):
    total = 0
    for i in range(n):
        p = P(i, i + 1)
        q = P(p, 2)
        total += sum(map(look, [0]))
        total += p.x + q.y + q.x.y
        q.x.x = 5
        total += p.x
    return total


def f_locals(n):
    return held(read_locals, n)


def f_back_walk(n):
    return held(walk_back, n)


def get_referents(n):
    return held(referents, n)


def get_objects(n):
    return held(objects, n)


def tiny(look):
    p = P(1, 2)
    return sum(map(look, [0])) + p.x


def tiny_stack(n):
    total = 0
    for i in range(n):
        total += tiny(walk_back)
    return total


def stack_value(n):
    # q.x is only on the value stack while the call runs; reading q makes
    # it real
    total = 0
    for i in range(n):
        q = P(P(i, 1), 2)
        t = [q.x, sum(map(read_locals, [0]))]
        total += t[0].x + (t[0] is q.x)
    return total


seen = []


def keep_x(o):
    seen.append(o.x)
    return 0


def arg_made_real(n):
    # b, read from a's slot, is made real with a, given to C
    total = 0
    for i in range(n):
        a = P(P(i, 1), 2)
        b = a.x
        sorted([a], key=keep_x)
        total += b.x + (seen.pop() is b)
    return total


CASES = [
    ('f_locals', [(5,), (50,)], {}),
    ('f_back_walk', [(5,), (50,)], {}),
    ('get_referents', [(5,), (50,)], {}),
    ('get_objects', [(3,)], {}),
    ('tiny_stack', [(5,), (50,)], {}),
    ('stack_value', [(5,), (50,)], {}),
    ('arg_made_real', [(5,), (50,)], {}),
    ('raised', [(5,), (50,)], {}),
]
