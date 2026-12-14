# A path relies on a class's state from its first check (pobject.c:
# type_changed). However the class changes while compiled code runs, the
# loads after the change must see it: a finaliser, a C call, Python code
# called in the middle of an instruction, __bases__ assignment, a
# metaclass's __setattr__, class creation, a base's change, a paused
# generator, and a class changed until it has no version tags left. New
# instance attribute names are no change to the class: where CPython tells
# of one, a change after it is still seen. A frame handed off keeps the
# frame object its traceback entry gave.
import abc
import collections.abc
import enum
import sys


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
]
