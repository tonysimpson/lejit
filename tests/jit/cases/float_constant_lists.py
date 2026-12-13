# A list holding float constants beside other floats gives their values
# back. A float constant is stored as a raw double, as any float, so `is`
# on it is not compared (accepted); a NaN stored keeps its own identity.
import math


def repeat_then_store(n):
    totals = [0.0] * 4
    out = []
    for i in range(n):
        totals[i % 4] += i * 0.5
        out.append((totals[0] == totals[3], totals[2] == totals[3],
                    totals[2] + 1.0))
    return out, totals, sum(totals), max(totals), min(totals) == totals[3]


def appended(n):
    xs = []
    for i in range(n):
        xs.append(1.5 if i % 2 else i * 0.25)
    ys = sorted(xs)
    return (xs, ys, xs[1] == xs[3], ys[-1] == xs[1], max(xs) == xs[1],
            1.5 in xs, xs.index(1.5), xs.count(1.5), tuple(xs)[1] == xs[3],
            any(xs), all(xs), xs + xs, xs[1:4], xs * 2)


def nans(n):
    nan = float('nan')
    xs = [0.5] * n
    xs[0] = nan
    xs.append(nan)
    ys = []
    for i in range(n):
        ys.append(i * 0.5)
    ys.append(math.inf)
    ys.append(-0.0)
    ys.append(nan)
    return (xs[0] is nan, xs[-1] is xs[0], nan in xs, xs[1] is xs[2],
            ys[-1] is nan, repr(ys[-2]), repr(ys[-3]), str(ys))


def iterate(n):
    xs = [2.5] * n
    xs[1] = n * 1.0
    seen = []
    for x in xs:
        seen.append((x, x == xs[0]))
    a, b, *rest = xs
    return seen, a == xs[-1], b, rest


CASES = [
    ('repeat_then_store', [(9,)], {}),
    ('appended', [(6,)], {}),
    ('nans', [(3,)], {}),
    ('iterate', [(4,)], {}),
]
