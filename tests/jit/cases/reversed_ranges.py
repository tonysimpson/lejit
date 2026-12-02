# reversed() of a range compiled code makes, iterated as a loop: what
# escapes is the range iterator CPython's range.__reversed__ gives.
import builtins


def looped(n):
    out = []
    for i in reversed(range(n)):
        out.append(i)
    return out


def stepped(a, b, c):
    return [i * 2 for i in reversed(range(a, b, c))]


def broken_off(n):
    # a new reversed range each time round, left after one item
    total = 0
    for k in range(n):
        for i in reversed(range(k + 1)):
            total += i * k
            break
    return total


def escaped(n):
    it = reversed(range(1, n, 3))
    first = next(it, None)
    return type(it).__name__, first, list(it), it.__length_hint__()


def half_used(n):
    it = reversed(range(n))
    for i in it:
        if i < n // 2:
            break
    return list(it)


def empty_and_edges(n):
    return (list(reversed(range(0))), list(reversed(range(n, 0))),
            list(reversed(range(-n, n, n or 1))),
            list(reversed(range(n, -n - 1, -2))))


def big_values(n):
    # past one digit: the real call
    return list(reversed(range(2**40, 2**40 + n)))


def zero_step(n):
    try:
        reversed(range(0, n, 0))
    except ValueError as e:
        return str(e)


def not_a_range(n):
    return list(reversed([1, 2, n])), list(reversed((n, 1)))


class Backwards:
    def __reversed__(self):
        return iter(['b', 'a'])


def shadowed(n):
    saved = builtins.reversed
    builtins.reversed = lambda x: ['shadowed', x]
    try:
        r = reversed(range(n))
    finally:
        builtins.reversed = saved
    return r[0], list(r[1]), list(reversed(Backwards()))


CASES = [
    ('looped', "[(0,), (1,), (20,)]", {}),
    ('stepped', "[(0, 10, 3), (10, 0, -3), (5, 5, 1), (-7, 9, 4)]", {}),
    ('broken_off', "[(0,), (1,), (30,)]", {}),
    ('escaped', "[(1,), (2,), (20,)]", {}),
    ('half_used', "[(0,), (1,), (20,)]", {}),
    ('empty_and_edges', "[(0,), (1,), (7,)]", {}),
    ('big_values', "[(0,), (3,)]", {}),
    ('zero_step', "[(3,)]", {}),
    ('not_a_range', "[(3,)]", {}),
    ('shadowed', "[(4,)]", {}),
]


# iter() of a range made elsewhere: a loop over its words where start, step
# and length are one digit, else CPython's iterators
def held(r):
    out = []
    for i in r:
        out.append(i)
    it = iter(r)
    return out, type(it).__name__, next(it, None), list(it)


def held_twice(r, n):
    total = 0
    for k in range(n):
        for i in r:
            total += i - k
    return total


def held_in_generator(r):
    return sum(x * 2 for x in r), len(set(x % 3 for x in r))


CASES += [
    ('held', "[(range(5),), (range(0),), (range(-3, 30, 4),), "
     "(range(10, -10, -3),), (range(2**40, 2**40 + 3),), "
     "(range(0, 2**31, 2**30),), (range(1, 2**31 + 1, 2**30),), "
     "(range(5, 2**40, 2**29),)]", {}),
    ('held_twice', "[(range(4), 3), (range(2**35, 2**35 + 2), 2)]", {}),
    ('held_in_generator', "[(range(10),), (range(-5, 5),), (range(0),)]", {}),
]
