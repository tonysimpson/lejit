# hash() of a tuple compiled code builds: CPython's value, for items of
# every kind, nested tuples, items whose hash is -1 and items whose
# __hash__ raises.


class H:
    def __init__(self, h):
        self.h = h

    def __hash__(self):
        if self.h is None:
            raise ValueError('no hash')
        return self.h


class P:
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z

    def __hash__(self):
        return hash((self.x, self.y, self.z))

    def __eq__(self, o):
        return self.x == o.x and self.y == o.y and self.z == o.z


def ints(n):
    total = 0
    for i in range(n):
        total ^= hash((i, -i, i * 1000003, -1, -2, 2 ** 62 + i))
    return total, hash(()), hash((n,)), hash((-1,)), hash((-1, -1))


def mixed(n):
    out = []
    s = 'k%d' % n
    for i in range(n):
        out.append(hash((i, s, 1.5 * i, None, True, False, i > 2)))
    return out


def nested(n):
    out = []
    for i in range(n):
        out.append(hash(((i, i + 1), (i, (i, 'a')), ())))
    return out


def lanes_minus_one(n):
    out = []
    for i in range(n):
        out.append(hash((H(-1), H(i - 2), -1)))
        out.append(hash((H(2 ** 63 - 1), H(-2 ** 63))))
    return out


def raises(n):
    out = []
    for i in range(n):
        try:
            out.append(hash((i, H(None) if i % 2 else H(i))))
        except ValueError as e:
            out.append(str(e))
    return out


def unhashable(n):
    out = []
    for i in range(n):
        try:
            out.append(hash((i, [i])))
        except TypeError as e:
            out.append(str(e))
    return out


def in_dunder_hash(n):
    s = set()
    for i in range(n):
        s.add(P(i % 5, i % 3, 0))
    return len(s), sorted(hash(p) for p in s), P(1, 2, 3) in s


def stored_tuple(n):
    # the tuple is hashed and then kept
    out = []
    for i in range(n):
        t = (i, i + 1)
        out.append((hash(t), t))
    return out


CASES = [
    ('ints', [(5,), (40,)], {}),
    ('mixed', [(6,)], {}),
    ('nested', [(5,)], {}),
    ('lanes_minus_one', [(4,)], {}),
    ('raises', [(6,)], {}),
    ('unhashable', [(3,)], {}),
    ('in_dunder_hash', [(30,)], {}),
    ('stored_tuple', [(5,)], {}),
]
