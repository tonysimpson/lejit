# x.__len__(), x.__init__(...) and other methods a type's slots give it,
# where LeJIT knows x's type: as in CPython, the method load makes no bound
# method-wrapper where the slot's wrapper is a method descriptor, and the
# call passes x first. An instance attribute of the same name, a class
# that replaces or deletes the method, and wrong arguments are as in
# CPython.


def first(cls, x):
    return ('first', x)


def second(cls, x):
    return ('second', x)


class Plain:
    pass


class Shadowing:
    pass


class Changed:
    pass


def builtins(x):
    items = [x, x + 1]
    cm = classmethod(first)
    out = [items.__len__(), items.__contains__(x), items.__getitem__(1),
           'ab'.__add__('c'), (x).__add__(3), {x: 1}.__contains__(x)]
    items.__init__((x, x, x))
    cm.__init__(second)
    out.append(items)
    out.append(cm.__get__(None, Plain)(x))
    return out


def objects(x):
    o = Plain()
    o.__init__()
    return [o.__repr__()[:7], o.__eq__(o), o.__ne__(x), o.__sizeof__() > 0]


def shadowed(shadow):
    o = Shadowing()
    if shadow:
        o.__repr__ = lambda: 'instance repr'
    return o.__repr__()[:13]


def changed(step):
    o = Changed()
    if step == 1:
        Changed.__repr__ = lambda self: 'class repr'
    elif step == 2:
        del Changed.__repr__
    return o.__repr__()[:10]


def wrong_arguments(x):
    items = [x]
    try:
        return items.__len__(x)
    except TypeError as e:
        return str(e)


CASES = [
    ('builtins', [(1,), (5,)], {}),
    ('objects', [(2,)], {}),
    ('shadowed', [(False,), (True,), (False,)], {}),
    ('changed', [(0,), (1,), (2,), (0,)], {}),
    ('wrong_arguments', [(3,)], {}),
]
