# A class made per call and promoted by long-lived code dies once no frame
# runs in the code compiled for it: what the code compiled for it is held by a group of
# its own, which the owner scan frees (codemanager.h, le_group_t).
import gc
import sys
import weakref
from not_inlined import not_inlined


def make(k):
    class C:
        def __init__(self, v):
            self.v = v

        def get(self):
            return self.v

        def __len__(self):
            return self.v

        def __add__(self, other):
            return self.v + other

    C.__name__ = 'C%d' % k
    return C


# none is inlined into its caller
@not_inlined
def by_attribute(objs):
    t = 0
    for o in objs:
        t += o.v
    return t


@not_inlined
def by_method(objs):
    t = 0
    for o in objs:
        t += o.get()
    return t


@not_inlined
def by_len(objs):
    t = 0
    for o in objs:
        t += len(o)
    return t


@not_inlined
def by_add(objs):
    t = 0
    for o in objs:
        t += o + 1
    return t


@not_inlined
def by_type(objs):
    t = 0
    for o in objs:
        t += len(type(o).__name__)
    return t


@not_inlined
def by_genexpr(objs):
    return sum(len(o) for o in objs)


USERS = [by_attribute, by_method, by_len, by_add, by_type, by_genexpr]


def one_round(k, users):
    C = make(k)
    objs = [C(1), C(k)]
    t = 0
    for f in users:
        t += f(objs)
    return t, weakref.ref(C)


def dying_classes(users):
    refs = []
    total = 0
    for k in range(20):
        t, r = one_round(k, users)
        total += t
        refs.append(r)
    gc.collect()
    return total, sum(r() is None for r in refs)


def classes_die():
    return dying_classes([by_len, by_type, by_genexpr])


def classes_die_at_loop_heads():
    return dying_classes([by_attribute]), dying_classes([by_method])


def classes_die_through_slots():
    return dying_classes([by_add])


K = 3


# small enough to be inlined into make_many's loop, and reads a global, so
# its inlined body has a guarded site
def made_and_used(i):
    class C:
        k = i + K

        def get(self):
            return self.k
    c = C()
    return c.get() + c.k, weakref.ref(C)


def make_many(n):
    t = 0
    refs = []
    for i in range(n):
        r, ref = made_and_used(i)
        t += r
        refs.append(ref)
    return t, refs


def classes_die_after_inlined_maker():
    # promoted in make_many's own code, and in get's, which it calls with
    # each class known
    t, refs = make_many(20)
    t2, refs2 = make_many(20)
    gc.collect()
    return t + t2, sum(r() is None for r in refs + refs2)


def collected_while_running(n):
    # the classes are promoted by this frame's own code, which is running
    # when it collects, but not in the code compiled for any of them
    refs = []
    for i in range(n):
        class D:
            pass
        o = D()
        o.x = i
        refs.append(weakref.ref(D))
        del o, D
    gc.collect()
    return sum(r() is None for r in refs)


def died_after_a_scan():
    # a class still alive at one full collection, which scans, and then
    # dropped while nothing new is compiled, dies at the next one
    C = make(0)
    seen = []
    r = weakref.ref(C, lambda r: seen.append(True))
    t = by_attribute([C(1), C(2)])
    gc.collect()
    alive = r() is not None
    del C
    gc.collect()
    return t, alive, seen


def code_made():
    lejit = sys.modules.get('lejit')
    if lejit is None:
        return 0
    return lejit._core._stats()['code_buffers']


stays_checked = []


def megamorphic_stays():
    # past MEGAMORPHIC_MAX classes each site goes to its megamorphic
    # version; once their groups are freed, a new class must go there too,
    # not compile again. A site in a freed group's code goes with it and
    # counts again, so the sites inside go megamorphic later (by round 10).
    # The genexpr's sites have no limit. The first call checks that; the
    # leak check's calls, whose results aren't compared, only make a few
    # classes for each site and free them, as each full collection costs
    # most of the case's time.
    total = 0
    grown = []
    rounds = 2 if stays_checked else 50
    for f in USERS[:-1]:
        made = []
        for i in range(rounds):
            total += one_round(i, [f])[0]
            if not stays_checked:
                gc.collect()
                made.append(code_made())
        if stays_checked:
            gc.collect()
        else:
            grown.append(made[-1] - made[29] < 3)
    stays_checked.append(True)
    return total, grown


CASES = [
    ('classes_die', [()], {}),
    ('classes_die_at_loop_heads', [()],
     {'warmup': (40, 'its classes go on compiling at the call sites of the '
                     'loops inlined into one_round for some rounds')}),
    ('classes_die_through_slots', [()], {}),
    ('classes_die_after_inlined_maker', [()],
     {'warmup': (40, 'its classes go on compiling at the call sites in '
                     'its inlined loop for some rounds'),
      'clear_type_cache': "each round's new classes take over the type "
                          "cache's slots, freeing names it kept from before "
                          "the rounds (about 70 blocks), which rounds run "
                          "again after a compile have already freed"}),
    ('collected_while_running', [(20,)], {}),
    ('died_after_a_scan', [()], {}),
    ('megamorphic_stays', [()], {'checked': 'reads lejit._core._stats'}),
]
