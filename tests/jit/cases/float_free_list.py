# Floats that compiled code boxes and frees go through CPython's own free
# list, in CPython's order: a store makes the new box before it frees the
# old one, so two boxes take turns; the list keeps at most 100 and gives
# the last freed first; floats made on one thread and freed on another
# share the interpreter's list; a float subclass is never put on it; a
# stored float's refcount is CPython's as a local takes and drops it; and
# while tracemalloc traces, floats are traced as CPython traces them.
import sys, threading, tracemalloc


class Box:
    pass


def boxes(n, step):
    """a list holding n floats, boxed in order: a list that holds a None
    first holds its floats as objects, not raw"""
    out = [None]
    for i in range(n):
        out.append(i * step)
    del out[0]
    return out


def take_turns(items, box, values, n):
    # a list item, an attribute and a dict value overwritten in a loop,
    # each old value still held as it is replaced, so not written over in
    # place (number_reuse_in_place)
    seen_item, seen_attr, seen_value = [], [], []
    for i in range(n):
        held_item = items[0]
        held_attr = getattr(box, 'v', None)
        held_value = values['v']
        items[0] = i * 1.5
        seen_item.append(id(items[0]))
        box.v = i * 2.5
        seen_attr.append(id(box.v))
        values['v'] = i * 3.5
        seen_value.append(id(values['v']))
        del held_item, held_attr, held_value
    return (labels_of_ids(seen_item), labels_of_ids(seen_attr),
            labels_of_ids(seen_value), items[0], box.v, values['v'])


def labels_of_ids(ids):
    """each id as the order it was first seen in"""
    seen = {}
    return [seen.setdefault(i, len(seen)) for i in ids]


def refcounts(n):
    # None first: a list of ints or floats only holds them raw
    items = [None] * 4
    out = []
    for i in range(n):
        items[i % 4] = i * 0.5
        x = items[i % 4]
        # read through the list: a local passed to C is borrowed under
        # LeJIT, so CPython before 3.14 counts one more for it
        out.append(sys.getrefcount(items[i % 4]))
        del x
        out.append(sys.getrefcount(items[i % 4]))
    return out, items


def emptied_and_filled(n):
    # n floats live empty the list; freed, the first 100 are kept, and the
    # next floats made are those, last freed first
    held = boxes(n, 0.5)
    ids = [id(x) for x in held]
    for i in range(n):
        held[i] = None
    again = boxes(n, 0.25)
    where = dict((x, k) for k, x in enumerate(ids))
    return [where.get(id(x), -1) for x in again[:100]], sum(again)


def made_on_a_thread(n):
    made = []

    def make():
        for i in range(n):
            made.append(i * 0.75)
    t = threading.Thread(target=make)
    t.start()
    t.join()
    total = sum(made)
    ids = [id(x) for x in made]
    for i in range(n):
        made[i] = None
    again = []

    def remake():
        for i in range(n):
            again.append(i * 0.5)
    t = threading.Thread(target=remake)
    t.start()
    t.join()
    where = dict((x, k) for k, x in enumerate(ids))
    return total, [where.get(id(x), -1) for x in again[:100]], sum(again)


class Sub(float):
    pass


def subclass_never_kept(n):
    held = boxes(n, 0.5)
    ids = [id(x) for x in held]
    for i in range(n):
        held[i] = None
    subs = [Sub(i) for i in range(10)]
    for i in range(10):
        subs[i] = None
    again = boxes(n, 0.25)
    where = dict((x, k) for k, x in enumerate(ids))
    return [where.get(id(x), -1) for x in again[:100]]


def made_first(n):
    return [i * 0.5 for i in range(n)]


def made_again(n):
    again = []
    for i in range(n):
        again.append(i * 0.25)
    return again


def traced(n):
    # floats made while tracemalloc traces, from the list and not, are
    # traced as CPython traces them (where a float is traced again is not
    # compared: tracemalloc sees no compiled frame)
    tracemalloc.start()
    try:
        first = made_first(n)
        for i in reversed(range(n)):
            first[i] = None
        again = made_again(n)
        return ([tracemalloc.get_object_traceback(x) is not None
                 for x in again[:100]], sum(again))
    finally:
        tracemalloc.stop()


CASES = [
    ('take_turns', "[([0.0], Box(), {'v': 0.0}, n) for n in (1, 6, 40)]", {}),
    ('refcounts', [(10,)], {}),
    ('emptied_and_filled', [(300,), (300,)], {}),
    ('made_on_a_thread', [(300,)], {'objects': 'a thread\'s objects'}),
    ('subclass_never_kept', [(300,)], {}),
    ('traced', [(300,)], {'objects': 'tracemalloc\'s own'}),
]
