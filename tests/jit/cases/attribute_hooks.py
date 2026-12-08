# Instances of classes defining __getattr__, __getattribute__, __setattr__
# or __delattr__ in Python, made and used in compiled code, where they stay
# virtual: loads find the attribute as usual and a miss calls __getattr__;
# the hooks are called directly, and object's and super()'s
# __getattribute__, __setattr__ and __delattr__ in them are the generic
# load and store. Results, exceptions and the order of calls must be
# CPython's, also when a hook is added, changed or removed between calls.


class Fallback:
    k = 'class'

    def __init__(self, a):
        self.a = a

    def m(self):
        return self.a + 1

    def __getattr__(self, name):
        if name.startswith('no'):
            raise AttributeError(name)
        if name == 'boom':
            raise KeyError(name)
        return ('ga', name)


def getattr_hit_and_miss(n):
    out = []
    for i in range(n):
        x = Fallback(i)
        out.append((x.a, x.k, x.m(), x.dyn, getattr(x, 'other'),
                    hasattr(x, 'nothing'), hasattr(x, 'a')))
        x.dyn = i * 2
        out.append(x.dyn)
    return out


def _context(e, x):
    # the object and the name PyObject_GetAttr gives an AttributeError,
    # where it does
    return getattr(e, 'name', None), getattr(e, 'obj', None) is x


def getattr_exceptions(n):
    out = []
    for i in range(n):
        x = Fallback(i)
        try:
            x.nope
        except AttributeError as e:
            out.append(('attr', str(e), e.args, _context(e, x)))
        try:
            x.boom
        except KeyError as e:
            out.append(('key', e.args))
    return out


class WithProperty:
    def __init__(self, a):
        self.a = a

    @property
    def p(self):
        if self.a % 2:
            raise AttributeError('odd')
        return self.a

    def __getattr__(self, name):
        return ('ga', name)


def getattr_after_property(n):
    # an AttributeError from a property's getter goes to __getattr__
    return [WithProperty(i).p for i in range(n)]


class Changing:
    def __init__(self, a):
        self.a = a


def _changing_loads(n):
    t = []
    for i in range(n):
        x = Changing(i)
        t.append((x.a, x.b))
    return t


def _getattr_one(self, name):
    return 1


def _getattr_two(self, name):
    return (2, name)


Changing.__getattr__ = _getattr_one


def getattr_changed(n):
    out = [_changing_loads(n)]
    Changing.__getattr__ = _getattr_two
    out.append(_changing_loads(n))
    del Changing.__getattr__
    try:
        _changing_loads(n)
    except AttributeError as e:
        out.append(str(e))
    Changing.__getattr__ = _getattr_one
    out.append(_changing_loads(n))
    return out


log = []


class Traced:
    def __init__(self, a):
        self.a = a

    def __getattribute__(self, name):
        log.append(('get', name))
        if name == 'missing':
            raise AttributeError(name)
        return object.__getattribute__(self, name)


def getattribute_calls(n):
    del log[:]
    out = []
    for i in range(n):
        x = Traced(i)
        out.append(x.a)
        try:
            x.missing
        except AttributeError as e:
            out.append(e.args)
        out.append((hasattr(x, 'a'), getattr(x, 'missing', 'default')))
        try:
            x.absent
        except AttributeError as e:
            out.append(str(e))
    return out, log[:]


class Both:
    def __init__(self, a):
        self.a = a

    def __getattribute__(self, name):
        log.append(('get', name))
        return super().__getattribute__(name)

    def __getattr__(self, name):
        log.append(('fallback', name))
        return name * 2


def getattribute_and_getattr(n):
    del log[:]
    out = []
    for i in range(n):
        x = Both(i)
        out.append((x.a, x.zz))
    return out, log[:]


class Setter:
    def __init__(self, a):
        self.a = a

    def __setattr__(self, name, value):
        log.append(('set', name, value))
        if name == 'bad':
            raise ValueError(value)
        object.__setattr__(self, name, value * 10)


def setattr_calls(n):
    del log[:]
    out = []
    for i in range(n):
        x = Setter(i)
        x.b = i
        x.a += 1
        try:
            x.bad = 1
        except ValueError as e:
            out.append(e.args)
        out.append((x.a, x.b))
    return out, log[:]


class SuperSetter:
    def __init__(self, a):
        self.a = a

    def __setattr__(self, name, value):
        log.append(('set', name))
        super().__setattr__(name, -value)

    def __delattr__(self, name):
        log.append(('del', name))
        super().__delattr__(name)


def super_setattr_delattr(n):
    del log[:]
    out = []
    for i in range(n):
        x = SuperSetter(i)
        x.b = i
        out.append((x.a, x.b))
        del x.b
        out.append(hasattr(x, 'b'))
        try:
            del x.b
        except AttributeError as e:
            out.append(str(e))
    return out, log[:]


class Deleter:
    def __init__(self, a):
        self.a = a

    def __delattr__(self, name):
        log.append(('del', name))
        if name == 'keep':
            return
        object.__delattr__(self, name)


def delattr_calls(n):
    del log[:]
    out = []
    for i in range(n):
        x = Deleter(i)
        x.keep = 1
        del x.keep
        del x.a
        out.append((x.keep, hasattr(x, 'a')))
    return out, log[:]


class Meta(type):
    pass


class WithMeta(metaclass=Meta):
    pass


def object_setattr_on_class(n):
    # object.__setattr__ refuses a class (type overrides tp_setattro)
    out = []
    for i in range(n):
        try:
            object.__setattr__(WithMeta, 'x', i)
        except TypeError as e:
            out.append(str(e))
        x = Fallback(i)
        object.__setattr__(x, 'q', i)
        out.append((object.__getattribute__(x, 'q'), x.q))
        object.__delattr__(x, 'q')
        out.append(x.q)
    return out


def _passed(x):
    return x.a, x.dyn


def instances_passed(n):
    out = []
    for i in range(n):
        x = Fallback(i)
        y = Setter(i)
        out.append((_passed(x), [x][0].a, (y, 1)[0].a))
    return out


CASES = [
    ('getattr_hit_and_miss', [(5,)], {}),
    ('getattr_exceptions', [(4,)], {}),
    ('getattr_after_property', [(6,)], {}),
    ('getattr_changed', [(4,)], {}),
    ('getattribute_calls', [(4,)], {}),
    ('getattribute_and_getattr', [(4,)], {}),
    ('setattr_calls', [(4,)], {}),
    ('super_setattr_delattr', [(4,)], {}),
    ('delattr_calls', [(4,)], {}),
    ('object_setattr_on_class', [(3,)], {}),
    ('instances_passed', [(4,)], {}),
]
