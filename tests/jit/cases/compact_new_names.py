# A store into a compact instance of a name its class hasn't had yet: the
# class learns the name, and the block, which has room for every name the
# class may learn, takes it in place, its id unchanged. A class that needs
# more names than a block has slots has its instances made real from then
# on. Where instances keep values, __dict__ shows the class keys' order.
import sys

CHECKED = {'checked': 'reads lejit._core._stats'}


def _made_real():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return 0
    return lejit._core._stats()['blocks_real']


class Opts:
    # names set only through object.__setattr__, so no class keys hold
    # them when the first instance is made
    def __setattr__(self, name, value):
        object.__setattr__(self, name, value)


def learns_through_setattr(n):
    out = []
    for i in range(n):
        o = Opts()
        if i % 3 == 0:
            o.timeout = i
        if i % 5 == 0:
            o.retries = -i
        if i % 7 == 0:
            o.limit = 'l%d' % i
        out.append((list(o.__dict__.items()), getattr(o, 'limit', None)))
    return out


class Item:
    def __init__(self, i):
        self.i = i


def taken_in_place(n):
    # every block is made before the class learns 'tag' and 'mark'
    items = [Item(i) for i in range(n)]
    ids = [id(x) for x in items]
    for x in items:
        x.tag = x.i * 2
    for x in items[::2]:
        x.mark = str(x.i)
    return ([(x.i, x.tag, list(x.__dict__.items())) for x in items],
            [id(x) for x in items] == ids)


class Warm:
    def __init__(self, i):
        self.i = i


class Tagged:
    def __init__(self, i):
        self.i = i


def nothing_made_real(n):
    # the stores of a new name into blocks made before make none real;
    # counted for the second class, once the code is compiled
    for cls in (Warm, Tagged):
        items = [cls(i) for i in range(n)]
        before = _made_real()
        for x in items:
            x.tag = x.i * 2
        made = _made_real() - before
    return sum([x.tag for x in items]), made


class Late:
    def __init__(self, x):
        self.x = x


# recursive, so not inlined: what it returns is compact
def make_late(i, n):
    if n > 0:
        return make_late(i, n - 1)
    return Late(i)


def returned_then_grown(n):
    out = []
    for i in range(n):
        p = make_late(i, 2)
        before = id(p)
        p.y = i + 1
        if i % 2:
            p.z = [i]
        out.append((list(p.__dict__.items()), id(p) == before))
    return out


class Many:
    def __init__(self, i):
        self.i = i


def grow_many(m):
    m.a0 = 0
    m.a1 = 1
    m.a2 = 2
    m.a3 = 3
    m.a4 = 4
    m.a5 = 5
    m.a6 = 6
    m.a7 = 7
    m.a8 = 8
    m.a9 = 9
    m.a10 = 10
    m.a11 = 11
    m.a12 = 12
    m.a13 = 13
    m.a14 = 14
    m.a15 = 15
    m.a16 = 16
    m.a17 = 17


def past_sixteen(n):
    # the 17th name marks the class full: blocks made before keep their
    # values, and the instances made after are real
    out = []
    held = [Many(i) for i in range(n)]
    ids = [id(m) for m in held]
    for m in held:
        grow_many(m)
    for m in held:
        out.append((m.i, m.a15, m.a17, list(m.__dict__.items())))
    for i in range(n):
        m = Many(i)
        m.a17 = i
        out.append((m.i, m.a17, list(m.__dict__.items())))
    out.append([id(m) for m in held] == ids)
    return out


CASES = [
    ('learns_through_setattr', [(40,)] * 3, {}),
    ('taken_in_place', [(20,)] * 3, {}),
    ('nothing_made_real', [(20,)] * 3, CHECKED),
    ('returned_then_grown', [(30,)] * 3, {}),
    ('past_sixteen', [(10,)] * 3, {}),
]
