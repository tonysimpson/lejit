# A real list's item is read with no reference of its own while nothing
# can change the list: each case changes or drops the list while the item
# is still used, which must find the item alive, its finaliser not run
# before CPython's runs it.
import gc

ORDER = []


class Handle:
    def __init__(self, name):
        self.name = name

    def __del__(self):
        ORDER.append('del ' + self.name)


def _fresh(n):
    return [Handle('h%d' % i) for i in range(n)]


# the same slot stored over while the item is used
def stored_over():
    del ORDER[:]
    items = _fresh(2)
    x = items[0]
    items[0] = None
    ORDER.append('stored')
    ORDER.append(x.name)
    return ORDER[:]


# a float the list alone holds, its slot stored over before it is used
def float_stored_over(n):
    floats = [float(n) + 0.5, float(n) + 1.5]
    x = floats[0]
    floats[0] = 7.25
    return x * 2.0, floats[0]


# the list emptied by a method, by del and by a slice store
def emptied(how):
    del ORDER[:]
    items = _fresh(3)
    x = items[1]
    if how == 0:
        items.clear()
    elif how == 1:
        del items[:]
    elif how == 2:
        items[:] = []
    else:
        items.pop(1)
    ORDER.append('emptied')
    ORDER.append(x.name)
    return ORDER[:]


def _drop_all(lst):
    lst[:] = []
    return len(lst)


# the list changed by Python code the frame calls
def changed_by_call():
    del ORDER[:]
    items = _fresh(2)
    x = items[1]
    _drop_all(items)
    ORDER.append('called')
    ORDER.append(x.name)
    return ORDER[:]


# the list itself dropped while its item is used: a temporary, a local
# rebound, a global rebound
def list_dropped(how):
    global HELD
    del ORDER[:]
    if how == 0:
        x = _fresh(1)[0]
    elif how == 1:
        items = _fresh(1)
        x = items[0]
        items = None
    else:
        HELD = _fresh(1)
        x = HELD[0]
        HELD = None
    ORDER.append('dropped')
    ORDER.append(x.name)
    return ORDER[:]


HELD = None


class Clearer:
    def __init__(self, lst):
        self.lst = lst

    def __del__(self):
        ORDER.append('clearer')
        self.lst.clear()


# a finaliser run by a decref empties the list
def emptied_by_finaliser():
    del ORDER[:]
    items = _fresh(2)
    c = Clearer(items)
    x = items[0]
    c = None
    ORDER.append('after')
    ORDER.append(x.name)
    return ORDER[:]


# items read and stored back in a loop, as nbody's velocities are; the
# list stored into is sometimes the one read from
def loop_read_store(n):
    a = [float(i) + 0.25 for i in range(4)]
    b = [float(i) * 2.0 for i in range(4)]
    for k in range(n):
        a[0] -= b[1] * 0.5
        b[1] += a[0] * 0.25
        x = a[2]
        a[2] = a[3]
        a[3] = x + 1.0
        t = b[k % 4]
        b[k % 4] = 0.5
        a[1] = t + b[k % 4]
    return a, b


# an item kept across a loop's back edge while the list changes
def kept_across_loop(n):
    del ORDER[:]
    items = _fresh(n)
    first = items[0]
    for i in range(1, n):
        items[i - 1] = items[i]
    items[n - 1] = None
    gc.collect()
    ORDER.append(first.name)
    return ORDER[:]


CASES = [
    ('stored_over', [()], {}),
    ('float_stored_over', [(1,), (2,)], {}),
    ('emptied', [(0,), (1,), (2,), (3,)], {}),
    ('changed_by_call', [()], {}),
    ('list_dropped', [(0,), (1,), (2,)], {}),
    ('emptied_by_finaliser', [()], {}),
    ('loop_read_store', [(10,), (200,)], {}),
    ('kept_across_loop', [(5,)], {}),
]
