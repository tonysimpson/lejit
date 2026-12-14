# Where CPython has type watchers, compiled code checks no class's state:
# the first check of a class on a path is a spot the watcher makes a jump
# when the class changes (pobject.c:class_spot_or_check), and attributes
# of instances are read at their fixed index in the values
# (pobject.c:values_fixed_get). Each change is made mid-loop, in a call
# between two reads of one instruction's operands, and while an inlined
# level reads the class; results must be CPython's.
import ctypes
import gc
import threading


def _returns(k):
    def m(self):
        return k
    return m


# -- the changes, each making the class's m return k ------------------------

def _python(cls, o, k):
    cls.m = _returns(k)
    return o


def _real_dict(cls):
    for r in gc.get_referents(cls.__dict__):
        if type(r) is dict:
            return r


# a change from C: the class's own dict written, then PyType_Modified, as
# an extension would
def _from_c(cls, o, k):
    _real_dict(cls)['m'] = _returns(k)
    ctypes.pythonapi.PyType_Modified(ctypes.py_object(cls))
    return o


def _through_base(cls, o, k):
    cls.__mro__[1].m = _returns(k)
    return o


# the instance's class is swapped for one whose m returns k
def _class_assigned(cls, o, k):
    cls.others[k % 2].m = _returns(k)
    o.__class__ = cls.others[k % 2]
    return o


def _metaclass(cls, o, k):
    setattr(cls, 'm', k)  # the metaclass's __setattr__ makes it a method
    return o


def _other_thread(cls, o, k):
    t = threading.Thread(target=_python, args=(cls, o, k))
    t.start()
    t.join()
    return o


def _shadowed(cls, o, k):
    o.m = lambda: k
    return o


CHANGES = {
    'python': _python,
    'from_c': _from_c,
    'through_base': _through_base,
    'class_assigned': _class_assigned,
    'metaclass': _metaclass,
    'other_thread': _other_thread,
    'shadowed': _shadowed,
}


class Meta(type):
    def __setattr__(cls, name, value):
        if name == 'm' and type(value) is int:
            value = _returns(value)
        super().__setattr__(name, value)


def _init(self, v):
    self.v = v
    self.w = v + 1


def _made(kind):
    base = type('Base', (), {'m': _returns(0)})
    meta = Meta if kind == 'metaclass' else type
    ns = {'__init__': _init}
    if kind != 'through_base':
        ns['m'] = _returns(0)
    cls = meta('C', (base,), ns)
    cls.others = [type('D', (), {'m': _returns(0), '__init__': _init})
                  for _ in range(2)]
    return cls, cls(1)


# one class and instance per kind, kept across calls, so code compiled in
# one call is entered again after the class changed
CLASSES = {kind: _made(kind) for kind in CHANGES}
_ticks = [0]


def _start(kind):
    cls, o = CLASSES[kind]
    if kind == 'shadowed':
        o.__dict__.pop('m', None)
    if kind == 'class_assigned':
        o.__class__ = cls
    _ticks[0] += 1
    return cls, o, _ticks[0] * 100


def _read(o):
    return o.m() + o.v * 10 + o.w * 1000


# -- where the change is made ------------------------------------------------

def mid_loop(kind, n):
    cls, o, k = _start(kind)
    change = CHANGES[kind]
    out = []
    for i in range(n):
        if i % 5 == 4:
            o = change(cls, o, k + i)
        out.append(o.m() + o.v * 10 + o.w * 1000)
    return out


# the change runs while the instruction's left operand is already read
def mid_call(kind, n):
    cls, o, k = _start(kind)
    change = CHANGES[kind]
    out = []
    for i in range(n):
        if i % 5 == 4:
            out.append(o.m() * 3 + change(cls, o, k + i).m() + o.v)
        else:
            out.append(o.m() * 3 + o.m() + o.v)
    return out


def inlined_level(kind, n):
    cls, o, k = _start(kind)
    change = CHANGES[kind]
    out = []
    for i in range(n):
        a = _read(o)
        if i % 5 == 4:
            o = change(cls, o, k + i)
        out.append((a, _read(o)))
    return out


# -- a class freed and another made, maybe at its address --------------------

def _make(i):
    return type('E', (), {'m': _returns(i), 'k': i * 3})


def freed_and_remade(n):
    out = []
    for i in range(n):
        cls = _make(i)
        o = cls()
        o.v = i
        o.w = 0
        out.append((_read(o), o.k))
        del o, cls
        gc.collect()
    return out


# -- many classes, past what a path keeps checked -----------------------------

def many_classes(n):
    classes = [type('K%d' % j, (), {'m': _returns(j)}) for j in range(40)]
    objs = []
    for j, cls in enumerate(classes):
        o = cls()
        o.v = j
        o.w = -j
        objs.append(o)
    out = []
    for i in range(n):
        t = 0
        for o in objs:
            t += o.m() + o.v + o.w * 3
        if i == n // 2:
            for cls in classes[::3]:
                cls.m = _returns(i)
        out.append(t)
    return out


# -- instance attributes read at their index in the values --------------------

class Grows:
    def __init__(self):
        self.a = 1

    def m(self):
        return self.a


# attributes added after the reads were compiled, an attribute deleted, a
# method shadowed by an instance's attribute, and the __dict__ asked for
def instance_values(n):
    objs = [Grows() for _ in range(4)]
    out = []
    for i in range(n):
        if i == n // 4:
            for k, o in enumerate(objs):
                setattr(o, 'x%d' % k, k)
        if i == n // 3:
            del objs[1].a
            objs[1].a = 7
        if i == n // 2:
            objs[2].m = lambda: 40
        if i == 2 * n // 3:
            objs[3].__dict__['b'] = 9
        t = []
        for o in objs:
            t.append((o.m(), o.a, getattr(o, 'b', None),
                      getattr(o, 'x0', None), hasattr(o, 'x3')))
        out.append(t)
    return out


class Many:
    def m(self):
        return 0


# more attributes than the class keys hold: the instances' values make way
# for a dict
def past_shared_keys(n):
    o = Many()
    out = []
    for i in range(n):
        setattr(o, 'a%d' % i, i)
        out.append((o.m(), getattr(o, 'a%d' % (i // 2)), hasattr(o, 'a0')))
    return out


CASES = [
    ('mid_loop', [(k, 20) for k in CHANGES], {}),
    # the other class's reads are another path
    ('mid_call', [(k, 20) for k in CHANGES if k != 'class_assigned'], {}),
    ('inlined_level', [(k, 20) for k in CHANGES], {}),
]
CASES += [
    ('freed_and_remade', [(20,)],
     {'clear_type_cache': True,
      'freed': 'gc.collect() frees code not entered since a few collections'}),
    ('many_classes', [(20,)], {}),
    ('instance_values', [(24,)], {}),
    ('past_shared_keys', [(60,)], {}),
]
