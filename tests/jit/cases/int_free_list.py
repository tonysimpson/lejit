# Ints that compiled code boxes and frees go through CPython's own int free
# list where CPython has one, in CPython's order: a store makes the new box
# before it frees the old one, so two boxes take turns; the list keeps at
# most 100 compact ints and gives the last freed first; ints made on one
# thread and freed on another share the interpreter's list; small ints stay
# the cache's own; an int subclass and an int of more than one digit are
# never put on it; a stored int's refcount is CPython's as a local takes
# and drops it; and while tracemalloc traces, ints are traced as CPython
# traces them. Where CPython has no int free list, the cases that follow
# freed ints' addresses are skipped: which block an int gets is then up to
# the allocator, and moves with every other object of its size.
import os, sys, threading, tracemalloc

# a checked build with CPPFLAGS=-DLE_SMALL_EXTENTS pauses compiles often
SMALL_EXTENTS = '-DLE_SMALL_EXTENTS' in os.environ.get('CPPFLAGS', '').split()

MASK = (1 << 30) - 1
# loop indices made once: plain CPython boxes each index above 256 that a
# range gives, taking a block from the list, and compiled code doesn't
INDICES = list(range(1000))


class Box:
    pass


def boxes(n, base):
    """a list holding n ints from base, boxed in order: a list that holds
    a None first holds its ints as objects, not raw"""
    out = [None]
    for i in INDICES[:n]:
        out.append(base + i)
    del out[0]
    return out


def labels_of_ids(ids):
    """each id as the order it was first seen in"""
    seen = {}
    return [seen.setdefault(i, len(seen)) for i in ids]


def take_turns(items, box, values, n):
    # a list item, an attribute and a dict value overwritten in a loop,
    # each old value still held as it is replaced, so not written over in
    # place (number_reuse_in_place)
    seen_item, seen_attr, seen_value = [], [], []
    for i in range(n):
        held_item = items[0]
        held_attr = getattr(box, 'v', None)
        held_value = values['v']
        items[0] = i + 100000
        seen_item.append(id(items[0]))
        box.v = i - 200000
        seen_attr.append(id(box.v))
        values['v'] = i + 300000
        seen_value.append(id(values['v']))
        del held_item, held_attr, held_value
    return (labels_of_ids(seen_item), labels_of_ids(seen_attr),
            labels_of_ids(seen_value), items[0], box.v, values['v'])


def refcounts(n):
    # None first: a list of ints or floats only holds them raw
    items = [None] * 4
    out = []
    for i in range(n):
        items[i % 4] = i + 5000000
        x = items[i % 4]
        # read through the list: a local passed to C is borrowed under
        # LeJIT, so CPython before 3.14 counts one more for it
        out.append(sys.getrefcount(items[i % 4]))
        del x
        out.append(sys.getrefcount(items[i % 4]))
    return out, items


def emptied_and_filled(n):
    # n ints live empty the list; freed, the first 100 are kept, and the
    # next ints made are those, last freed first
    held = boxes(n, 100000)
    ids = [id(x) for x in held]
    for i in INDICES[:n]:
        held[i] = None
    again = boxes(n, 700000)
    where = dict((x, k) for k, x in enumerate(ids))
    return [where.get(id(x), -1) for x in again[:100]], sum(again)


def made_on_a_thread(n):
    # the last few the list gives depend on when the first thread's own
    # objects are freed, after join, so only the first 90 are compared
    made = []

    def make():
        for i in INDICES[:n]:
            made.append(i + 100000)
    t = threading.Thread(target=make)
    t.start()
    t.join()
    total = sum(made)
    ids = [id(x) for x in made]
    for i in INDICES[:n]:
        made[i] = None
    again = []

    def remake():
        for i in INDICES[:n]:
            again.append(i + 50000000)
    t = threading.Thread(target=remake)
    t.start()
    t.join()
    where = dict((x, k) for k, x in enumerate(ids))
    return total, [where.get(id(x), -1) for x in again[:90]], sum(again)


class Sub(int):
    pass


def never_kept(n, big):
    # int subclasses and ints of two digits or more are freed, not kept
    held = boxes(n, 100000)
    ids = [id(x) for x in held]
    for i in INDICES[:n]:
        held[i] = None
    others = [Sub(i + 100000) for i in range(10)]
    others += [big + i for i in range(10)]
    for i in range(20):
        others[i] = None
    again = boxes(n, 900000)
    where = dict((x, k) for k, x in enumerate(ids))
    return [where.get(id(x), -1) for x in again[:100]]


def edges(start, n):
    # values each side of the small-int cache's ends and of one digit, both
    # signs, made from run-time words and stored
    out = []
    items = [None]
    for base in (-MASK - 1, -MASK, -6, -5, 0, 255, 256, 257, 1024, 1025,
                 1026, MASK, MASK + 1):
        for i in range(start, start + n):
            items[0] = base + i
            x = items[0]
            out.append((x, type(x) is int, x == base + i, x - base - i))
    return out


def small_ints_untouched(n):
    # the cache's ints are its own, not taken or given back
    items = [None] * 3
    same = []
    for i in range(n):
        items[0] = i - 5
        items[1] = i + 1000
        items[2] = i + 100000
        same.append((items[0] is int(str(i - 5)), items[1] == i + 1000,
                     items[2] - i))
    items = None
    return same


def made_first(n):
    return [i + 100000 for i in range(n)]


def made_again(n):
    again = []
    for i in range(n):
        again.append(i + 400000)
    return again


def traced(n):
    # ints made while tracemalloc traces, from the list and not, are traced
    # as CPython traces them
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
    ('take_turns', "[([0], Box(), {'v': 0}, n) for n in (1, 6, 40)]",
     {'skip': 'small extents: a compile pauses inside the loop, which changes'
              ' which freed blocks its first call reuses'}
     if SMALL_EXTENTS else {}),
    ('refcounts', [(10,)], {}),
    ('emptied_and_filled', [(300,), (300,)], {}),
    ('made_on_a_thread', [(300,)], {'objects': 'a thread\'s objects'}),
    ('never_kept', [(300, 1 << 40)], {}),
    ('edges', [(-2, 4)], {}),
    ('small_ints_untouched', [(260,)], {}),
    ('traced', [(300,)], {'objects': 'tracemalloc\'s own'}),
]


def _int_block_kept():
    # a freed int's block goes back to the allocator, and the next object
    # of its size class takes it, unless an int free list keeps it. The
    # ints made first empty any such list; those either side keep the
    # freed block's pool in use, as the allocator gives back a pool left
    # empty and takes the next block from another
    before = [i + 5000000 for i in range(200)]
    x = int('5000001')
    after = [i + 6000000 for i in range(200)]
    where = id(x)
    del x
    other = complex(float('1.5'), float('2.5'))
    del before, after
    return id(other) != where


def _has_int_free_list():
    # the first time, making the complex can make another object of its
    # size, which takes the block: only a block kept every time is a free
    # list's
    return all([_int_block_kept() for _ in range(3)])


if not _has_int_free_list():
    for _case in CASES:
        if _case[0] in ('take_turns', 'emptied_and_filled', 'made_on_a_thread',
                        'never_kept'):
            _case[2]['skip'] = ("CPython has no int free list, so which block"
                                " an int gets is the allocator's")
