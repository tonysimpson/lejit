# Compact instances outlive the code that made them, which a collection may
# free: a class's attribute names and the class itself must last as long as
# its instances, then go, so that a class made later where it was has its own.
import gc
import weakref

CLASS = '''
class Made:
%s
    def __init__(self, a, b):
        self.first = a
        self.second = b
'''
CODE = '''
def make(i):
    return Made(i, "s%d" % i)

def holder(make, i):
    return Box(make(i))

def boxes(make, n):
    made = []
    for i in range(n):
        made.append(holder(make, i))
    return made

def boxed(n):
    return boxes(make, n)

def last(n):
    box = None
    for i in range(n):
        box = holder(make, i)
    return box

def total(made):
    t = 0
    for box in made:
        t += box.v.first
    return t
'''


class Box:
    def __init__(self, v):
        self.v = v


def a_class(slots='    pass'):
    # one its module names, so that compiled code holds it as a constant
    exec(CLASS % slots, globals())
    return globals()['Made']


def code(cls, name):
    # a function whose code, with all it calls, is nothing else's
    ns = {'Made': cls, 'Box': Box}
    exec(CODE, ns)
    return ns[name]


def attributes(o):
    return list(vars(o).items())


def init_replaced(cls):
    # the code that set its attributes first goes
    def __init__(self, a, b):
        self.second = b
        self.first = a
    cls.__init__ = __init__


def collect(n):
    for _ in range(n):
        gc.collect()


def names_outlive_code():
    cls = a_class()
    box = code(cls, 'last')(200)
    init_replaced(cls)
    collect(6)
    return attributes(box.v)


def relearnt(cls):
    # its attributes are set the other way round once the code is gone
    made = code(cls, 'boxed')(6)
    init_replaced(cls)
    collect(6)
    others = code(cls, 'boxed')(6)
    total = code(cls, 'total')
    return (total(made), total(others), attributes(made[3].v),
            attributes(others[3].v))


def names_relearnt_in_another_order():
    return relearnt(a_class())


def names_relearnt_after_members():
    # members and a dict: no values in the object on 3.13
    return relearnt(a_class('    __slots__ = ("kept", "__dict__")'))


def made_and_dropped(refs, slots='    pass'):
    cls = a_class(slots)
    refs.append(weakref.ref(cls))
    made = code(cls, 'boxed')(6)
    globals()['Made'] = None
    return made


def class_lives_with_its_instances():
    refs = []
    made = made_and_dropped(refs)
    collect(6)
    # something else where the class was, were it freed
    others = [type('Other%d' % i, (), {}) for i in range(20)]
    return (refs[0]() is not None, len(others), type(made[0].v).__name__,
            attributes(made[0].v), made[5].v.first)


def class_dies_after_its_instances():
    refs = []
    for _ in range(2):
        made = made_and_dropped(refs)
        collect(6)
        made = None
        collect(1)
    return made, [r() is None for r in refs]


def addresses(made):
    return len(set([id(box.v) for box in made]))


SHAPES = ['    pass', '    __slots__ = ("first", "second")',
          '    __slots__ = ("first", "second", "third", "__weakref__")',
          '    __slots__ = ("kept", "__dict__")']


def classes_one_after_another():
    # each often made where the last one was, with instances of another size
    refs = []
    out = []
    for slots in SHAPES * 2:
        made = made_and_dropped(refs, slots)
        out.append((addresses(made), made[4].v.second, made[5].v.first))
        made = None
        collect(6)
    return out, [r() is None for r in refs]


def low_memory():
    # the memory used, in kB, of what is mapped from 1 to 2 GB, where LeJIT
    # keeps its layouts
    used, low = 0, False
    with open('/proc/self/smaps') as f:
        for line in f:
            words = line.split()
            if not words[0].endswith(':'):
                low = 1 << 30 <= int(words[0].split('-')[0], 16) < 1 << 31
            elif low and words[0] == 'Rss:':
                used += int(words[1])
    return used


def class_after_class(n):
    for i in range(n):
        made_and_dropped([])
        if i % 40 == 39:
            gc.collect()
    collect(3)


# measured once: the leak check's rounds would make tens of thousands of
# classes
GROWN = []


def dead_classes_leave_no_memory():
    if not GROWN:
        class_after_class(100)
        before = low_memory()
        class_after_class(400)
        GROWN.append(low_memory() - before)
    return GROWN[0] if GROWN[0] > 100 else 'steady'


FRESH = {'compiles_each_call': 'makes classes and code on every call'}

CASES = [
    ('names_outlive_code', '[()]',
     dict(FRESH, freed='it replaces an __init__ its code holds')),
    ('names_relearnt_in_another_order', '[()]', FRESH),
    ('names_relearnt_after_members', '[()]', FRESH),
    ('class_lives_with_its_instances', '[()]', FRESH),
    ('class_dies_after_its_instances', '[()]', FRESH),
    ('classes_one_after_another', '[()]', FRESH),
    ('dead_classes_leave_no_memory', '[()]', FRESH),
]
