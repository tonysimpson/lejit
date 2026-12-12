# Compact instances of one class that reach a join with different names
# set share one layout there: each name set on one path and not on another
# becomes maybe unset in the class, its slot's word 0 where unset. Reads
# of one that is unset take the class attribute, __getattr__ or the
# AttributeError path, as for any name not set; __dict__ keeps the order
# names were set in.
import sys

CHECKED = {'checked': 'reads lejit._core._stats'}


def _made_real():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return 0
    return lejit._core._stats()['blocks_real']


class Opts:
    # a store through Python code, so the instance is a block at the joins
    def __setattr__(self, name, value):
        object.__setattr__(self, name, value)


def make(i):
    o = Opts()
    if i % 2 == 0:
        o.a = i
    if i % 3 == 0:
        o.b = 'b%d' % i
    if i % 5 == 0:
        o.c = [i]
    return o


def any_combination(n):
    out = []
    for i in range(n):
        o = make(i)
        out.append((getattr(o, 'a', None), getattr(o, 'b', None),
                    getattr(o, 'c', None), list(o.__dict__.items())))
    return out


def any_order(n):
    # the same names set in a different order on some paths
    out = []
    for i in range(n):
        o = Opts()
        if i % 2:
            o.a = i
            o.b = -i
        else:
            o.b = -i
            if i % 4 == 0:
                o.a = i
        if i % 3 == 0:
            o.c = i * 2
        out.append(list(o.__dict__.items()))
    return out


def unset_read_errors(n):
    out = []
    for i in range(n):
        o = make(i)
        try:
            out.append(o.b)
        except AttributeError as e:
            out.append((str(e), getattr(e, 'name', None),
                        getattr(e, 'obj', None) is o))
    return out


def has_and_get(n):
    out = []
    for i in range(n):
        o = make(i)
        out.append((hasattr(o, 'a'), hasattr(o, 'b'), hasattr(o, 'c'),
                    getattr(o, 'a', 'no a'), getattr(o, 'c', 'no c')))
    return out


def deleted(n):
    out = []
    for i in range(n):
        o = make(i)
        try:
            del o.b
            out.append(('deleted', hasattr(o, 'b')))
        except AttributeError as e:
            out.append(str(e))
        o.b = i
        out.append(list(o.__dict__.items()))
        del o.b
        out.append(attributes(o))
    return out


def attributes(o):
    # vars() isn't compiled: o is given to it real
    return list(vars(o).items())


def set_later(n):
    # a name set after others that came later in the class: __dict__ has
    # it last, as CPython's
    out = []
    for i in range(n):
        o = make(i)
        if i % 7 == 0:
            o.b = 'late'
        if i % 4 == 0:
            o.a = 'again'
        out.append((list(o.__dict__.items()), sorted(dir(o))[-3:]))
    return out


class Defaulted:
    a = 'class a'

    def __setattr__(self, name, value):
        object.__setattr__(self, name, value)

    def __getattr__(self, name):
        return 'missing ' + name


def class_and_getattr(n):
    out = []
    for i in range(n):
        o = Defaulted()
        if i % 2:
            o.a = i
        if i % 3:
            o.b = i
        out.append((o.a, o.b, o.z))
    return out


class Kept:
    def __setattr__(self, name, value):
        object.__setattr__(self, name, value)


def keep(i):
    o = Kept()
    if i % 2:
        o.x = i
    if i % 3:
        o.y = [i]
    return o


def moved_later(n):
    # blocks made before their class joined its layouts move to the joined
    # one when next read, keeping their values and ids
    early = []
    for i in range(n):
        o = Kept()
        if i % 2:
            o.x = i
        early.append(o)
    ids = [id(o) for o in early]
    late = [keep(i) for i in range(n)]
    out = [(getattr(o, 'x', None), getattr(o, 'y', None),
            list(o.__dict__.items())) for o in early + late]
    out.append([id(o) for o in early] == ids)
    return out


def nothing_made_real(n):
    # once compiled, the paths through the joins make no block real
    make(0)
    before = _made_real()
    total = 0
    for i in range(n):
        o = make(i)
        # hasattr, not getattr with a default, which is CPython's
        total += (o.a if hasattr(o, 'a') else 1) + (
            len(o.c) if hasattr(o, 'c') else 0)
    return total, _made_real() - before


CASES = [
    ('any_combination', [(60,)] * 3, {}),
    ('any_order', [(40,)] * 3, {}),
    ('unset_read_errors', [(30,)] * 3, {}),
    ('has_and_get', [(30,)] * 3, {}),
    ('deleted', [(30,)] * 3, {}),
    ('set_later', [(60,)] * 3, {}),
    ('class_and_getattr', [(30,)] * 3, {}),
    ('moved_later', [(20,)] * 3, {}),
    ('nothing_made_real', [(60,)] * 3, CHECKED),
]
