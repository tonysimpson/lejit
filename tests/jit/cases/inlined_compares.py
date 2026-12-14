# A rich comparison method defined in Python, compiled into the COMPARE_OP
# that calls it: its result is the instruction's (as bool() of it in a
# test), and where it returns NotImplemented the reflected method of the
# other operand runs, then ==/!='s identity or CPython's TypeError.
import traceback


class V:
    def __init__(self, x):
        self.x = x

    def __lt__(self, o):
        if isinstance(o, V):
            return self.x < o.x
        return NotImplemented

    def __eq__(self, o):
        if isinstance(o, V):
            return self.x == o.x
        return NotImplemented

    def __le__(self, o):
        if o is None:
            raise ValueError('none')
        return [self.x] if self.x <= o.x else []

    __hash__ = object.__hash__


class W:
    def __init__(self, x):
        self.x = x

    def __gt__(self, o):
        return ('gt', o.x, self.x)

    def __eq__(self, o):
        return NotImplemented


def values(n):
    out = []
    vs = [V(i % 5) for i in range(n)]
    for i in range(1, n):
        a, b = vs[i - 1], vs[i]
        out.append((a < b, a == b, a != b, b <= a, a < W(i), a == W(i)))
    return out


def tests(n):
    t = 0
    vs = [V(i % 7) for i in range(n)]
    for i in range(1, n):
        if vs[i - 1] < vs[i]:
            t += 1
        if not (vs[i] == vs[i - 1]):
            t += 10
        if vs[i] <= vs[i - 1]:
            t += 100
    return t


def declined(n):
    out = []
    for i in range(n):
        a = V(i)
        try:
            out.append(a < 'x')
        except TypeError as e:
            out.append(str(e))
        out.append((a == 'x', a != 'x', a == a))
    return out


def raised(n):
    out = []
    for i in range(n):
        try:
            V(i) <= (None if i % 3 == 0 else V(i))
            out.append('ok')
        except ValueError:
            tb = traceback.extract_tb(__import__('sys').exc_info()[2])
            out.append([f.name for f in tb])
    return out


CASES = [
    ('values', [(30,)], {}),
    ('tests', [(40,)], {}),
    ('declined', [(10,)], {}),
    ('raised', [(9,)], {}),
]
