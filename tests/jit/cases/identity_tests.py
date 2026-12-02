# 'is' and 'is not' on virtual ints, floats and bools, and on virtual and
# compact instances, against constants, run-time objects and each other:
# the answers CPython gives, including for the ints it shares (small ints)
# and the floats and ints arithmetic makes new.

ONE = 1
SMALL = 256
BIG = 1000
TWO = 2
MIDDLE = 300
HALF = 0.5


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def float_none(a, b):
    t = a * b
    r = [t is None, t is not None]
    if t is not None:
        r.append(t)
    if t is None:
        r.append('none')
    return r


def first_hit(xs):
    # the shape of raytrace's firstIntersection: a float in a tuple
    result = None
    for x in xs:
        hit = (x, x * 2.0 - 1.0)
        t = hit[1]
        if t is not None and t > 0.0:
            if result is None or t < result[1]:
                result = hit
    return result


def default_none(a, b=None):
    # the shape of chaos's linear_combination
    if b is None:
        b = 1.0 - a
    return a * b


def calls_default(a):
    return default_none(a * 2.0, a * 3.0), default_none(a * 2.0)


def two_floats(a, b):
    t = a * b
    u = a * b
    w = t
    return t is u, t is w, t is t, t is not u, t is a


def float_runtime(a, b, other):
    t = a + b
    return t is other, t is not other


def int_shared(a):
    i = a + 1
    return (i is ONE, i is SMALL, i is BIG, i is not ONE, i is None,
            i is HALF)


def int_known():
    i = ONE + ONE
    j = ONE - ONE + 300
    return i is TWO, j is MIDDLE, i is not TWO, j is BIG


def int_runtime(a, other):
    i = a + 0
    return i is other, i is not other


def two_ints(a, b):
    i = a + 1
    j = b + 1
    return i is j, i is i, i is not j


def step_default(start, stop=None, step=ONE):
    # the shape of random.randrange
    if stop is None:
        if step is not ONE:
            return 'step'
        return start
    return stop


def calls_step(a):
    return step_default(a + 1), step_default(a, None, a - a + 1), \
        step_default(a, None, a + 1)


def bools(a, b):
    c = a < b
    return c is True, c is False, c is None, c is not True, c is ONE


def instance_none(a):
    p = Point(a, a + 1)
    return p is None, p is not None, p is ONE, p is p


def instance_kept(n):
    kept = []
    for i in range(n):
        p = Point(i, None)
        kept.append(p)
    first = kept[0]
    return [k is first for k in kept], [k is not None for k in kept]


def float_and_int(a):
    t = a * 1.5
    i = a + 1
    return t is i, i is t, t is not i


CASES = [
    ('float_none', [(1.5, 2.0), (0.0, -1.0), (2.0, float('nan'))], {}),
    ('first_hit', "[([0.0, 2.0, 0.75, -1.0],), ([],), ([0.25],)]", {}),
    ('calls_default', [(0.5,), (2.0,)], {}),
    ('two_floats', [(1.5, 2.0), (0.0, 0.0)], {}),
    ('float_runtime', "[(1.0, 2.0, 3.0), (0.5, 0.5, None), (1.0, 0.0, 1)]",
     {}),
    ('int_shared', [(0,), (-6,), (-7,), (255,), (256,), (999,), (5000,)],
     {}),
    ('int_known', [()], {}),
    ('int_runtime', [(1, 1), (300, 300), (-5, -5), (-6, -6), (2, None),
                     (2, 2.0)], {}),
    ('two_ints', [(1, 1), (255, 255), (256, 256), (-6, -6), (1, 2)], {}),
    ('calls_step', [(0,), (5,), (300,)], {}),
    ('bools', [(1, 2), (2, 1)], {}),
    ('instance_none', [(1,), (2.5,)], {}),
    ('instance_kept', [(1,), (5,)], {}),
    ('float_and_int', [(2,), (0,)], {}),
]
