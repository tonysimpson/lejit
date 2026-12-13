# A loop head that sees more states than a merge point compiles blocks
# for, while dead locals still hold objects compiled code had kept
# virtual: a list, its bound append, a tuple, a bound Python method, an
# int. Past the cap they are made real there. Their values stay what
# CPython shows: in f_locals, in a traceback's frame, the same object
# where two locals share one, and each released once when rebound.
# Computed ints and bools stay virtual past the cap instead, in loops
# holding objects too; they too must show CPython's values, read from
# the frame in the loop, from a callee, after the loop and from a
# traceback, and the objects beside them must be finalised in CPython's
# order. A dead list holding instances is made compact, not real, so
# the instances in it stay compact.
import sys
import weakref

CHECKED = {'checked': 'reads lejit._core._stats'}


class Obj:
    def meth(self):
        return 1


class Cell:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def _made_real():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return 0
    return lejit._core._stats()['blocks_real']


def shapes(n):
    out = []
    for i in range(n):
        if i & 1:
            chars = [i]
            add = chars.append
            add(i + 1)
            out.append(len(chars))
        if i & 2:
            pair = (i, str(i))
            out.append(pair[1])
        if i & 4:
            m = Obj().meth
            out.append(m())
        if i & 8:
            k = i * 3
            out.append(k + 1)
        if i & 16:
            out.append('x')
    return out


def seen_by_frame(n):
    out = []
    for i in range(n):
        if i & 1:
            chars = [i]
            add = chars.append
            add(-i)
        if i & 2:
            pair = (i, i + 1)
            out.append(pair[0])
        if i & 4:
            m = Obj().meth
            out.append(m())
        if i & 8:
            out.append(i)
        # read while the frame runs: a value the frame holds virtual is
        # shown through a proxy, which dies with the frame and is an
        # object of its own at each read; where the list is shown as
        # itself, the bound method's owner is that same list
        loc = sys._getframe().f_locals
        row = [repr(loc.get('chars')), repr(loc.get('pair')), 'm' in loc]
        if 'add' in loc:
            chars = loc['chars']
            row.append(loc['add'].__self__ is chars or type(chars) is not list)
        out.append(row)
    return out


def in_traceback(n):
    out = []
    for i in range(n):
        if i & 1:
            chars = [i]
            add = chars.append
            add(i)
        if i & 2:
            pair = (i, -i)
            out.append(pair[1])
        if i & 4:
            out.append(i)
        if i & 8:
            m = Obj().meth
            out.append(m())
        try:
            if i % 3 == 0:
                raise ValueError(i)
        except ValueError as e:
            loc = e.__traceback__.tb_frame.f_locals
            out.append((loc.get('chars'), loc.get('pair'), 'add' in loc))
    return out


def released(n):
    alive = []
    out = []
    for i in range(n):
        if i & 1:
            o = Obj()
            alive.append(weakref.ref(o))
            pair = (o, i)
            del o
            out.append(pair[1])
        if i & 2:
            chars = [i]
            add = chars.append
            add(i)
        if i & 4:
            out.append(-i)
        if i & 8:
            m = Obj().meth
            out.append(m())
        out.append(sum(r() is not None for r in alive))
    return out


def numeric(n):
    out = []
    total = 0
    for i in range(n):
        if i & 1:
            a = i * 3
            total += a
        if i & 2:
            b = i + 7
            total -= b
        if i & 4:
            c = i ^ 5
            total += c
        if i & 8:
            d = i * i
            total += d & 15
        loc = sys._getframe().f_locals
        out.append((total, loc.get('a'), loc.get('b'), loc.get('c'),
                    loc.get('d')))
    return out


def numeric_in_traceback(n):
    out = []
    total = 0
    for i in range(n):
        if i & 1:
            a = i * 3
            total += a
        if i & 2:
            b = i + 7
            total -= b
        if i & 4:
            c = i ^ 5
            total += c
        if i & 8:
            total += i
        try:
            if i % 3 == 0:
                raise ValueError(i)
        except ValueError as e:
            loc = e.__traceback__.tb_frame.f_locals
            out.append((loc.get('a'), loc.get('b'), loc.get('c'), total))
    return out


class Noisy:
    def __init__(self, log, name):
        self.log = log
        self.name = name

    def __del__(self):
        self.log.append(self.name)


def caller_locals():
    loc = sys._getframe(1).f_locals
    return loc.get('k'), loc.get('flag'), loc.get('big')


def ints_beside_objects(n):
    out = []
    for i in range(n):
        if i & 1:
            chars = [i]
            add = chars.append
            add(i + 1)
        if i & 2:
            pair = (i, str(i))
            out.append(pair[1])
        if i & 4:
            k = i * 3
            out.append(k & 7)
        if i & 8:
            flag = i > 20
            out.append(flag)
        if i & 16:
            big = i << 40
            out.append(big & 1)
        loc = sys._getframe().f_locals
        out.append((loc.get('k'), loc.get('flag'), loc.get('big')))
        out.append(caller_locals())
    loc = sys._getframe().f_locals
    out.append((loc.get('k'), loc.get('flag'), loc.get('big')))
    return out


def ints_beside_objects_traceback(n):
    out = []
    try:
        for i in range(n):
            if i & 1:
                chars = [i]
                add = chars.append
                add(i)
            if i & 2:
                m = Obj().meth
                out.append(m())
            if i & 4:
                k = i * 5
                out.append(k & 3)
            if i & 8:
                flag = i % 3 == 0
                out.append(flag)
            if i == n - 3:
                raise ValueError(i)
    except ValueError as e:
        loc = e.__traceback__.tb_frame.f_locals
        out.append((loc.get('k'), loc.get('flag'), 'add' in loc))
    return out


def ints_beside_finalisers(n):
    log = []
    out = []
    for i in range(n):
        if i & 1:
            a = Noisy(log, 'a%d' % i)
            k = i * 7
        if i & 2:
            pair = (Noisy(log, 'p%d' % i), i)
            out.append(pair[1])
        if i & 4:
            flag = i & 8 == 0
            out.append(flag)
        if i & 8:
            chars = [i]
            add = chars.append
            add(i)
        out.append(len(log))
    del a, pair
    out.append(sys._getframe().f_locals.get('k'))
    out.append(list(log))
    return out


def list_of_instances(n):
    made = _made_real()
    out = []
    keep = []
    for i in range(n):
        if i & 1:
            pair = (i, str(i))
            out.append(pair[1])
        if i & 2:
            m = Obj().meth
            out.append(m())
        if i & 4:
            k = i * 3
            out.append(k + 1)
        if i & 8:
            out.append('x')
        a = Cell(i, 0)
        keep.append(a)
        row = [a, Cell(0, i)]
        for c in row:
            out.append(c.x + c.y)
    return out, _made_real() - made


CASES = [
    ('shapes', [(64,)], {}),
    ('seen_by_frame', [(48,)], {}),
    ('in_traceback', [(48,)], {}),
    ('released', [(48,)], {}),
    ('numeric', [(48,)], {}),
    ('numeric_in_traceback', [(48,)], {}),
    ('ints_beside_objects', [(64,)], {}),
    ('ints_beside_objects_traceback', [(48,)], {}),
    ('ints_beside_finalisers', [(48,)], {}),
    ('list_of_instances', [(64,)] * 3, CHECKED),
]
