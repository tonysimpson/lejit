# Int constants (large, small, negative, bools) stored into instances,
# dicts, lists and tuples, and read back across loop heads: an int that
# fits a word is stored as a raw word, as a run-time int is, so values
# are compared, not identity. Run-time ints stored into an instance's slot
# too: one past a word, or past one digit, widens the slot; a bool stays a
# bool, an int subclass stays its own object, and a small int read back
# is CPython's cached one.


class Box:
    pass


class MyInt(int):
    pass


def constants(n):
    out = []
    b = Box()
    d = {}
    l = [0, 0, 0, 0, 0]
    t = None
    for i in range(n):
        b.big, b.small, b.neg, b.flag, b.huge = 2**40, 7, -3000, True, 2**70
        d['big'], d['neg'], d['flag'] = 2**40, -2**62, False
        l[0], l[1], l[2], l[3], l[4] = 2**31, 5, -1, True, -2**63
        t = (2**40, 7, -3000, True, 2**64)
        out.append((b.big + i, b.small, b.neg, b.flag, b.huge,
                    d['big'], d['neg'], d['flag'], l[:], t,
                    type(b.flag).__name__, type(l[3]).__name__,
                    b.small is 7, l[1] is 5, l[2] is -1, b.flag is True))
    return out


def counter_slot(n):
    # a constant then counts in the slot across the loop
    b = Box()
    b.count = 1000
    b.neg = -1000
    for i in range(n):
        b.count += 1
        b.neg -= 3
    return b.count, b.neg


def runtime_ints(n, start):
    out = []
    b = Box()
    for i in range(n):
        v = start + i           # a run-time int
        b.v = v
        b.w = -v
        b.small = i % 4
        out.append((b.v, b.w, b.small is i % 4, b.small))
    return out


def widens(xs):
    # run-time ints of one digit, then past it, past a word, negative,
    # a bool and an int subclass, into one slot
    out = []
    b = Box()
    for x in xs:
        b.v = x
        out.append((b.v, type(b.v).__name__, b.v is x if type(x) is not int
                    or -5 <= x <= 256 else b.v == x))
    return out


def make_xs(k):
    return [k, 2**30 + k, -k, 2**63 + k, -2**63 - k, k > 1, MyInt(k), k,
            2**62 * k, 3]


def widens_all(k):
    return widens(make_xs(k))


CASES = [
    ('constants', [(4,)], {}),
    ('counter_slot', [(50,)], {}),
    ('runtime_ints', [(6, int('20000')), (6, int('-7')), (3, int(2**29))],
     {}),
    ('widens_all', [(2,), (5,)], {}),
]
