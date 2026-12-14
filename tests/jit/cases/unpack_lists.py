# a, b, c = lst where lst is an exact list compiled code didn't make: its
# size checked, its items read with their references; ValueError where the
# size differs; subclasses and lists changing as they are unpacked.
import sys


def msg(f, *a):
    try:
        return ('ok', f(*a))
    except Exception as e:
        return (type(e).__name__, str(e))


def made(n):
    # lists made by plain code, as module-level code makes them
    return [[float(i), float(i + 1), float(i + 2)] for i in range(n)]


PAIRS = [([1.0, 2.0, 3.0], [0.5, 0.25, 0.125], 4.0),
         ([4.0, 5.0, 6.0], [1.5, 1.25, 1.125], 2.0)]


def unpack_three(rows):
    total = 0.0
    for row in rows:
        x, y, z = row
        total += x * 100 + y * 10 + z
    return total


def unpack_right(n):
    return unpack_three(made(n))


def nested(n):
    out = []
    for i in range(n):
        for ([x, y, z], v, m) in PAIRS:
            out.append(x * m + y + z - v[0])
    return out


def nested_real(n):
    pairs = [list(p) for p in PAIRS]
    out = []
    for i in range(n):
        for ([x, y, z], [vx, vy, vz], m) in pairs:
            out.append(x * vx + y * vy + z * vz + m + i)
    return out


def unpack_lengths(n):
    rows = [[1, 2, 3], [1, 2], [], [1, 2, 3, 4], ['a', 'b', 'c'], [None] * 3,
            list(range(9))]
    out = []
    for i in range(n):
        out.append(msg(unpack_three, rows))
        for row in rows:
            try:
                a, b, c = row
                out.append((a, b, c))
            except ValueError as e:
                out.append(str(e))
    return out


def unpack_two_wrong(n):
    out = []
    for i in range(n):
        for row in ([1], [1, 2], [1, 2, 3], []):
            try:
                a, b = row
                out.append(a + b)
            except ValueError as e:
                out.append(str(e))
    return out


class L(list):
    pass


class Odd(list):
    def __iter__(self):
        yield 'own'
        yield 'iter'
        yield 'here'

    def __len__(self):
        return 99


def subclasses(n):
    rows = [L([1, 2, 3]), Odd([1, 2, 3]), [1, 2, 3], L([1, 2]), Odd([])]
    out = []
    for i in range(n):
        for row in rows:
            try:
                a, b, c = row
                out.append((a, b, c))
            except ValueError as e:
                out.append(str(e))
    return out


def changed(n):
    row = [1, 2, 3]
    out = []
    for i in range(n):
        try:
            a, b, c = row
            out.append(a + b + c)
        except ValueError as e:
            out.append(str(e))
        if i % 3 == 0:
            row.append(i)
        elif i % 3 == 1:
            del row[0]
        else:
            row[1] = i * 2
        if len(row) > 4:
            row[:] = [i, i + 1, i + 2]
    return out


def changed_by_other(n):
    rows = [[1, 2, 3] for i in range(4)]
    out = []
    for i in range(n):
        for row in rows:
            a, b, c = row
            out.append(a * b - c)
            rows[i % 4] = [c, a, b] if i % 2 else [b, c, a]
            row[0] = b + 1
    return out


class Box:
    pass


ROW = [Box(), Box()]


def references(n):
    # the items keep their counts: the leak check sees one taken too many
    # or too few (sys.getrefcount reads borrowed arguments differently)
    out = []
    for i in range(n):
        x, y = ROW
        out.append((sys.getrefcount(x) - sys.getrefcount(y), x is ROW[0],
                    y is ROW[1]))
        del x, y
    out.append((sys.getrefcount(ROW[0]), sys.getrefcount(ROW[1])))
    return out


def last_holder(n):
    # the list dies at the unpack: its items live on in the names
    out = []
    for i in range(n):
        x, y = [Box(), str(i)]
        out.append((type(x).__name__, y))
    return out


def from_c(n):
    # a list made compact by compiled code, then made real by C code
    out = []
    for i in range(n):
        row = [i, i + 1.5, 'x']
        sorted(row[:2])
        len(row)
        row.sort(key=str)
        a, b, c = row
        out.append((a, b, c))
    return out


def star(n):
    out = []
    for i in range(n):
        for row in ([1, 2, 3], [1], [], [1, 2, 3, 4, 5]):
            try:
                a, *b = row
                c, *d, e = row
                out.append((a, b, c, d, e))
            except ValueError as e:
                out.append(str(e))
    return out


CASES = [
    ('unpack_right', [(3,), (20,)], {}),
    ('nested', [(3,), (10,)], {}),
    ('nested_real', [(3,), (10,)], {}),
    ('unpack_lengths', [(2,)], {}),
    ('unpack_two_wrong', [(3,)], {}),
    ('subclasses', [(3,)], {}),
    ('changed', [(12,)], {}),
    ('changed_by_other', [(8,)], {}),
    ('references', [(4,)], {}),
    ('last_holder', [(4,)], {}),
    ('from_c', [(4,)], {}),
    ('star', [(3,)], {}),
]
