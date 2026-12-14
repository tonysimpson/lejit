# A path relies on a class's state from its first check (pobject.c:
# type_changed). However the class changes while compiled code runs, the
# loads after the change must see it: a finaliser, a C call, Python code
# called in the middle of an instruction, __bases__ assignment, a
# metaclass's __setattr__, class creation, a base's change, a paused
# generator, and a class changed until it has no version tags left. A
# slot read before a call in the same instruction is seen changed after
# it: a class whose state the path checked is handed off, any other's is
# read again. New
# instance attribute names are no change to the class: where CPython tells
# of one, a change after it is still seen. A frame handed off keeps the
# frame object its traceback entry gave.
import abc
import collections.abc
import enum
import sys

from not_inlined import not_inlined


def _one(self):
    return 1


def _two(self):
    return 2


class AddByFinaliser:
    def __init__(self, v):
        self.v = v

    def __add__(self, other):
        return self.v + other


class AddChanger:
    def __del__(self):
        AddByFinaliser.__add__ = lambda self, other: self.v * 100 + other


def dunder_by_finaliser(n):
    AddByFinaliser.__add__ = lambda self, other: self.v + other
    o = AddByFinaliser(3)
    held = [None] * n
    held[n // 2] = AddChanger()
    out = []
    for i in range(n):
        a = o + 1
        held[i] = None
        out.append((a, o + 1))
    return out


class ByTypeSetattr:
    def m(self):
        return 0


def _type_setattr(i, k):
    if i == k:
        type.__setattr__(ByTypeSetattr, 'm', _two)


def type_setattr_between(n):
    ByTypeSetattr.m = _one
    o = ByTypeSetattr()
    out = []
    for i in range(n):
        a = o.m()
        _type_setattr(i, n // 2)
        out.append((a, o.m()))
    return out


class Registered:
    def __len__(self):
        return 2

    def __getitem__(self, i):
        if i < 2:
            return i
        raise IndexError(i)

    def m(self):
        return 1


try:
    exec(compile('''
def _match_kind(o):
    match o:
        case [a, b]:
            return 'sequence'
        case _:
            return 'other'
''', __name__, 'exec'))
except SyntaxError:
    def _match_kind(o):
        return isinstance(o, collections.abc.Sequence)


class _Sequence(collections.abc.Sequence):
    pass


# abc's register changes the class's flags from C (and, where CPython
# does, tells type watchers): match reads them
def abc_register_between(n):
    o = Registered()
    out = []
    for i in range(n):
        a = (o.m(), _match_kind(o))
        if i == n // 2:
            _Sequence.register(Registered)
        out.append((a, o.m(), _match_kind(o)))
    return out


class MidInstruction:
    def m(self):
        return 1

    def n(self):
        return 10


def _changes_n(o):
    type(o).n = lambda self: 20
    return 0


# the change is made by Python called inside one expression, between two
# loads of the same class
def python_mid_instruction(n):
    MidInstruction.n = lambda self: 10
    o = MidInstruction()
    out = []
    for i in range(n):
        out.append(o.n() + (_changes_n(o) if i == n // 2 else 0) + o.n())
    return out


class Left:
    def __init__(self, v):
        self.v = v

    def __lt__(self, other):
        if self.v == 7:
            Right.__gt__ = lambda self, other: 'changed'
        return NotImplemented


class Right:
    def __gt__(self, other):
        return 'first'


# a slot answers NotImplemented after it changed the other class's slot
def reflected_slot_changed(n):
    Right.__gt__ = lambda self, other: 'first'
    r = Right()
    return [Left(i) < r for i in range(n)]


class BaseOne:
    def m(self):
        return 1


class BaseTwo:
    def m(self):
        return 2


class Rebased(BaseOne):
    pass


def _rebase(i, k):
    if i == k:
        Rebased.__bases__ = (BaseTwo,)


def bases_assigned_between(n):
    Rebased.__bases__ = (BaseOne,)
    o = Rebased()
    out = []
    for i in range(n):
        a = o.m()
        _rebase(i, n // 2)
        out.append((a, o.m()))
    return out


class Parent:
    def m(self):
        return 1


class Child(Parent):
    pass


def _change_parent(i, k):
    if i == k:
        Parent.m = _two


def base_changed_between(n):
    Parent.m = _one
    o = Child()
    out = []
    for i in range(n):
        a = o.m()
        _change_parent(i, n // 2)
        out.append((a, o.m()))
    return out


class Meta(type):
    def __setattr__(cls, name, value):
        super().__setattr__(name, value)
        super().__setattr__('seen', name)


class WithMeta(metaclass=Meta):
    def m(self):
        return 1


def _meta_set(i, k):
    if i == k:
        WithMeta.m = _two


def metaclass_setattr_between(n):
    WithMeta.m = _one
    o = WithMeta()
    out = []
    for i in range(n):
        a = o.m()
        _meta_set(i, n // 2)
        out.append((a, o.m(), WithMeta.seen))
    return out


class AbcChanged(abc.ABC):
    def m(self):
        return 1


def _abc_set(i, k):
    if i == k:
        setattr(AbcChanged, 'm', _two)


def abc_metaclass_between(n):
    AbcChanged.m = _one
    o = AbcChanged()
    out = []
    for i in range(n):
        a = o.m()
        _abc_set(i, n // 2)
        out.append((a, o.m()))
    return out


def enum_created(n):
    out = []
    for i in range(n):
        E = enum.Enum('E', 'A B')

        class F(enum.IntEnum):
            X = i
            Y = i + 1

        out.append((E.A.value, E.B.name, F.X + F.Y, repr(F.Y), len(E)))
    return out


class Paused:
    def m(self):
        return 1


def _paused_body(o, n):
    for i in range(n):
        a = o.m()
        yield a
        yield a, o.m()


def generator_paused(n):
    Paused.m = _one
    o = Paused()
    out = []
    g = _paused_body(o, n)
    for i, v in enumerate(g):
        if i == n:
            Paused.m = _two
        out.append(v)
    return out


class Exhausted:
    v = 0

    def m(self):
        return self.v


def _set_v(i):
    Exhausted.v = i


# far more changes than CPython gives one class version tags (1000 from
# 3.13): after that its checks fail, and nothing is told of a change
def tags_exhausted(n):
    o = Exhausted()
    t = 0
    for i in range(n):
        a = o.m()
        _set_v(i)
        b = o.m()
        t += (b - a) * 3 + b
    return t



class Grows:
    late = -1

    def m(self):
        return 0


def _grow(o, i, n):
    setattr(Grows(), 'n%d' % i, i)
    if i == n // 4:
        o.late = i
    if i == n // 2:
        Grows.m = _two


# new names in the class's shared keys, one shadowing a class attribute,
# then the class changed
def new_names_between(n):
    Grows.m = _one
    o = Grows()
    out = []
    for i in range(n):
        a = o.m()
        b = o.late
        _grow(o, i, n)
        out.append((a, b, o.m(), o.late))
    return out


class ReadThroughTraceback:
    m = _one


def _raise(n):
    raise ValueError(n)


# the change hands the frame off on the call that compiles it, which runs
# in the frame ceval made for the call: its locals are read through the
# frame object of its traceback entry
def traceback_frame_after(n):
    o = ReadThroughTraceback()
    x = 'before'
    try:
        _raise(n)
    except ValueError:
        tb = sys.exc_info()[2]
    n = n + 100 + o.m()
    x = 'after'
    ReadThroughTraceback.m = _two
    f = tb.tb_frame
    del tb
    seen = f.f_locals
    r = f is sys._getframe(), seen['n'], seen['x'], o.m()
    ReadThroughTraceback.m = _one
    return r


# A slot read before a Python call that is not inlined, in the same
# instruction, used after it: the call gives a class a slot it lacked. The
# class's state is checked on the path (its attribute is loaded), or never
# checked anywhere (an instance made before compiling, never looked into).
class GainsGt:
    tag = 'r'


class GainsGtUnseen:
    pass


GAINS_GT_UNSEEN = GainsGtUnseen()


class GivesGt:
    def __init__(self, v, cls):
        self.v = v
        self.cls = cls

    @not_inlined
    def __lt__(self, other):
        if self.v == 7:
            self.cls.__gt__ = lambda self, other: 'changed'
        return NotImplemented


def _without(cls, name):
    if name in cls.__dict__:
        delattr(cls, name)


def compare_slot_gained(n):
    _without(GainsGt, '__gt__')
    r = GainsGt()
    out = []
    for i in range(n):
        try:
            out.append((r.tag, GivesGt(i, GainsGt) < r))
        except TypeError as e:
            out.append(str(e))
    return out


def unseen_slot_gained(n):
    _without(GainsGtUnseen, '__gt__')
    r = GAINS_GT_UNSEEN
    out = []
    for i in range(n):
        try:
            out.append(GivesGt(i, GainsGtUnseen) < r)
        except TypeError as e:
            out.append(str(e))
    return out


# the same through type.__setattr__ on a base class
class EqBase:
    pass


class EqGained(EqBase):
    tag = 'r'


class EqBaseUnseen:
    pass


class EqGainedUnseen(EqBaseUnseen):
    pass


EQ_GAINED_UNSEEN = EqGainedUnseen()


class GivesBaseEq:
    def __init__(self, v, base):
        self.v = v
        self.base = base

    @not_inlined
    def __eq__(self, other):
        if self.v == 7:
            type.__setattr__(self.base, '__eq__', lambda self, other: 'base')
        return NotImplemented


def base_slot_gained(n):
    _without(EqBase, '__eq__')
    r = EqGained()
    return [(r.tag, GivesBaseEq(i, EqBase) == r) for i in range(n)]


def unseen_base_slot_gained(n):
    _without(EqBaseUnseen, '__eq__')
    r = EQ_GAINED_UNSEEN
    return [GivesBaseEq(i, EqBaseUnseen) == r for i in range(n)]


# __class__ assigned to the other operand
class AssignedTo:
    tag = 'r'


class AssignedGt:
    tag = 'r'

    def __gt__(self, other):
        return 'assigned'


class AssignsClass:
    def __init__(self, v):
        self.v = v

    @not_inlined
    def __lt__(self, other):
        if self.v == 7:
            other.__class__ = AssignedGt
        return NotImplemented


def class_assigned_mid_compare(n):
    out = []
    for i in range(n):
        r = AssignedTo()
        try:
            out.append((r.tag, AssignsClass(i) < r))
        except TypeError as e:
            out.append(str(e))
    return out


# a __hash__ that gives its class an __eq__, before the key is compared
class GainsEq:
    tag = 'k'

    def __init__(self, v):
        self.v = v

    @not_inlined
    def __hash__(self):
        if self.v == 7:
            GainsEq.__eq__ = lambda self, other: True
        return 1


def hash_gives_eq(n):
    _without(GainsEq, '__eq__')
    d = {GainsEq(0): 'found'}
    out = []
    for i in range(n):
        k = GainsEq(i)
        out.append((k.tag, d.get(k, 'none')))
    return out


# an __index__ that gives the sequence's class a __getitem__: the
# subscript running goes on with list's
class IndexedList(list):
    tag = 's'


class ChangesIndexed:
    def __init__(self, v):
        self.v = v

    @not_inlined
    def __index__(self):
        if self.v == 7:
            IndexedList.__getitem__ = lambda self, i: 'new'
        return 1


def index_gives_getitem(n):
    _without(IndexedList, '__getitem__')
    s = IndexedList([10, 20, 30])
    return [(s.tag, s[ChangesIndexed(i)]) for i in range(n)]


CASES = [
    ('dunder_by_finaliser', [(20,)], {}),
    ('type_setattr_between', [(20,)], {}),
    ('abc_register_between', [(20,)], {}),
    ('python_mid_instruction', [(20,)], {}),
    ('reflected_slot_changed', [(20,)], {}),
    ('bases_assigned_between', [(20,)], {}),
    ('base_changed_between', [(20,)], {}),
    ('metaclass_setattr_between', [(20,)], {}),
    ('abc_metaclass_between', [(20,)], {}),
    ('enum_created', [(20,)], {}),
    ('generator_paused', [(20,)], {}),
    ('tags_exhausted', [(2000,)], {}),
    ('new_names_between', [(24,)], {}),
    ('traceback_frame_after', [(2,), (3,)], {}),
    ('compare_slot_gained', [(20,)], {}),
    ('unseen_slot_gained', [(20,)], {}),
    ('base_slot_gained', [(20,)], {}),
    ('unseen_base_slot_gained', [(20,)], {}),
    ('class_assigned_mid_compare', [(20,)], {}),
    ('hash_gives_eq', [(20,)], {}),
    ('index_gives_getitem', [(20,)], {}),
]
