# Subclasses of dict, list, set and int that define one special method in
# Python. Where the method shares its slot with others (an operator and its
# reflection, the six comparisons, __setitem__ and __delitem__), the class's
# slot is CPython's slot function, which finds the others as the C class's
# wrappers: compiled code calls the C function behind each wrapper
# directly. Results and errors are CPython's, the reflected operators'
# operand order and NotImplemented included.


def attempt(f, *args):
    try:
        return f(*args)
    except Exception as e:
        return type(e).__name__, str(e)


def compare_all(a, b):
    return [attempt(lambda: a < b), attempt(lambda: a <= b),
            attempt(lambda: a == b), attempt(lambda: a != b),
            attempt(lambda: a > b), attempt(lambda: a >= b)]


def binary_all(a, b):
    return [attempt(lambda: a + b), attempt(lambda: a - b),
            attempt(lambda: a * b), attempt(lambda: a & b),
            attempt(lambda: a | b), attempt(lambda: a ^ b),
            attempt(lambda: a // b), attempt(lambda: a % b),
            attempt(lambda: a << b), attempt(lambda: a >> b),
            attempt(lambda: divmod(a, b)), attempt(lambda: a / b)]


def uses(o):
    return [attempt(len, o), attempt(bool, o), attempt(hash, o),
            attempt(lambda: 1 in o), attempt(lambda: sorted(iter(o))),
            attempt(lambda: o[0])]


class DictEq(dict):
    def __eq__(self, other):
        return 'eq' if isinstance(other, dict) else NotImplemented


class DictOr(dict):
    def __ror__(self, other):
        return ('ror', type(other).__name__)


class DictSet(dict):
    def __setitem__(self, key, value):
        dict.__setitem__(self, key, (value,))


def dicts():
    r = []
    for i in range(4):
        a, b = DictEq({0: i}), DictEq({0: 1})
        r.append(compare_all(a, b) + compare_all(a, {0: i}) +
                 compare_all({0: 2}, a) + compare_all(a, 3) + uses(a))
        o = DictOr({0: i})
        r.append([attempt(lambda: o | {1: 2}), attempt(lambda: {1: 2} | o),
                  attempt(lambda: o | 5), attempt(lambda: 5 | o), uses(o)])
        s = DictSet()
        s[0] = i
        s['k'] = 1
        del s['k']
        r.append([dict(s), attempt(s.__delitem__, 'k'),
                  attempt(lambda: s.__delitem__([])), uses(s)])
    return r


class ListLt(list):
    def __lt__(self, other):
        return ('lt', len(other))


class ListSet(list):
    def __setitem__(self, i, v):
        list.__setitem__(self, i, -v)


def lists():
    r = []
    for i in range(4):
        a = ListLt([i, 1])
        r.append(compare_all(a, [1, 1]) + compare_all([0], a) +
                 compare_all(a, ListLt([i])) + compare_all(a, 'x') +
                 [a + [2], attempt(lambda: a + 2), a * 2] + uses(a))
        s = ListSet([i, 2, 3])
        s[0] = 5
        del s[1]
        def gone():
            del s[9]
        r.append([list(s), attempt(gone), uses(s)])
    return r


class SetEq(set):
    def __eq__(self, other):
        return ('eq', len(other)) if isinstance(other, set) else False


class SetRor(set):
    def __ror__(self, other):
        return ('ror', sorted(other))

    def __rsub__(self, other):
        return ('rsub', sorted(other))

    def __rand__(self, other):
        return ('rand', sorted(other))


def sets():
    r = []
    for i in range(4):
        a = SetEq({i, 1})
        r.append(compare_all(a, {1}) + compare_all({1, i, 7}, a) +
                 compare_all(a, frozenset({i, 1})) + compare_all(a, 3) +
                 uses(a))
        s = SetRor({i, 2})
        r.append([sorted(s | {9}), attempt(lambda: {9} | s),
                  sorted(s - {2}), attempt(lambda: {9} - s),
                  sorted(s & {2, 3}), attempt(lambda: {9} & s),
                  sorted(s ^ {2}), attempt(lambda: s | 1),
                  attempt(lambda: 1 | s), attempt(lambda: s - []),
                  type(s - {2}).__name__, uses(s)])
    return r


class IntRadd(int):
    def __radd__(self, other):
        return ('radd', other)

    def __rsub__(self, other):
        return ('rsub', other)

    def __rmul__(self, other):
        return ('rmul', other)


class IntAdd(int):
    def __add__(self, other):
        return ('add', other)

    def __sub__(self, other):
        return NotImplemented

    def __truediv__(self, other):
        return NotImplemented


class IntEq(int):
    def __eq__(self, other):
        return ('eq', other)


class IntDeclines(int):
    def __add__(self, other):
        return NotImplemented


def ints():
    r = []
    for i in range(4):
        x, y, z = IntRadd(i + 3), IntAdd(i + 5), IntDeclines(i + 2)
        r.append(binary_all(x, 2) + binary_all(x, 2.5) + binary_all(x, y) +
                 binary_all(7, y) + binary_all(y, 3) + binary_all(z, y) +
                 binary_all(y, z) + binary_all(x, 'a') + binary_all('a', y) +
                 binary_all(z, 1) + binary_all(1.5, z) +
                 [type(x - 1).__name__, type(7 + y).__name__] + uses(x) +
                 uses(y))
        e = IntEq(i)
        r.append(compare_all(e, 2) + compare_all(2, e) + compare_all(e, 2.0) +
                 compare_all(e, 'a') + compare_all(e, IntEq(1)) +
                 [attempt(hash, e), -e, abs(e), ~e, bool(e)])
    return r


CASES = [
    ('dicts', [()], {}),
    ('lists', [()], {}),
    ('sets', [()], {}),
    ('ints', [()], {}),
]
