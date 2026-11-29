# Tuples, and values nested in them, a compiled callee returns without
# making them: flat and nested tuples, unpacked at the call site or kept
# (so later uses see one object), the same object twice in a tuple, a
# virtual met twice in one value (refused: it is made, once), values too
# deep or with too many parts to return unmade, mixed shapes past a call
# site's cap, calls from C, and a virtual whose field must stay a constant
# (a split's separator from a global: it is made, not returned unmade).
# Each callee has a loop, so it is called, not inlined.


def pair(x):
    for _ in range(1):
        pass
    return x + 1.0, x * 2.0


def nested(x):
    for _ in range(1):
        pass
    return (x, (x + 1, x * 0.5)), x > 3


def deep(x):
    # deeper than a returned value may nest
    for _ in range(1):
        pass
    return ((((x + 1,),),),)


def wide(x):
    # more run-time words than a return has registers for
    for _ in range(1):
        pass
    return x + 1, x + 2, x + 3, x + 4, x + 5, x + 6, x + 7


def objects(s, x):
    # objects as items: an argument twice, a constant and None
    for _ in range(1):
        pass
    return s, s, 'k', None, x


def shared(x):
    # one virtual met twice: the two items are one object
    for _ in range(1):
        pass
    inner = (x, x + 1)
    return inner, inner


def flat(n):
    total = 0.0
    for i in range(n):
        a, b = pair(i)
        total += a * b
    return total


def nested_unpack(n):
    out = []
    for i in range(n):
        (a, (b, c)), d = nested(i)
        out.append(a + b + c + d)
    return out


def nested_kept(n):
    out = []
    for i in range(n):
        out.append(nested(i))
    return out


def kept(n):
    # the tuple is used as an object, then again: one object both times
    out = []
    for i in range(n):
        t = pair(i)
        u = t
        out.append((t is u, t == u, len(t), t, id(t) == id(u)))
    return out


def held_items(n):
    out = []
    for i in range(n):
        t = nested(i)
        out.append(t[0][1] is t[0][1])
        out.append(t)
    return out


def deep_and_wide(n):
    out = []
    for i in range(n):
        out.append(deep(i))
        out.append(wide(i))
    return out


def same_object_twice(n):
    out = []
    for i in range(n):
        s = 'v%d' % i
        t = objects(s, i)
        out.append((t[0] is t[1], t[0] is s, t))
    return out


def shared_inner(n):
    out = []
    for i in range(n):
        a, b = shared(i)
        out.append((a is b, a, b))
    return out


def shapes(i):
    # more shapes than a call site compiles for
    for _ in range(1):
        pass
    k = i % 7
    if k == 0:
        return i, i + 1
    if k == 1:
        return i * 0.5, i
    if k == 2:
        return (i,), None
    if k == 3:
        return i + 1
    if k == 4:
        return ((i, i * 1.5),)
    if k == 5:
        return i > 2, str(i), i
    return [i]


def past_the_cap(n):
    out = []
    for i in range(n):
        out.append(shapes(i))
    return out


def key_pair(x):
    for _ in range(1):
        pass
    return x % 3, -x * 0.5


def key_nested(x):
    for _ in range(1):
        pass
    return (x % 2, (x % 4, -x)), str(x)


def from_c(n):
    data = list(range(n))
    return (sorted(data, key=key_pair), sorted(data, key=key_nested),
            list(map(pair, data)), list(map(shapes, data)),
            min(data, key=key_pair), max(data, key=key_nested),
            dict(map(key_pair, data)))


SEPARATOR = ':'


def words(s):
    for _ in range(1):
        pass
    return s.split(SEPARATOR)


def split_kept(n):
    out = []
    for i in range(n):
        for w in words('a:b%d:c' % i):
            out.append(w)
    return out


CASES = [
    ('flat', [(0,), (5,), (40,)], {}),
    ('nested_unpack', [(8,)], {}),
    ('nested_kept', [(8,)], {}),
    ('kept', [(6,)], {}),
    ('held_items', [(6,)], {}),
    ('deep_and_wide', [(6,)], {}),
    ('same_object_twice', [(6,)], {}),
    ('shared_inner', [(6,)], {}),
    ('past_the_cap', [(30,)], {}),
    ('from_c', [(12,)], {}),
    ('split_kept', [(6,)], {}),
]
