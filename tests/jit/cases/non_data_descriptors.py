# A class attribute whose type is a Python class with __get__ and no
# __set__ (a value cached in the instance, as Mercurial's propertycache
# and functools.cached_property do) loses to the instance dict: the load
# reads the dict first (pobject.c:generic_getattr), and calls __get__ only
# when the name isn't there. The descriptor's class may gain __set__, or
# the descriptor a new __class__, without the instance's class changing:
# from then on it is a data descriptor and wins. Instances whose dict has
# been made, as obj.__dict__[name] = value makes it, keep being read from
# it, many names or few.
import functools


class cached:
    def __init__(self, func):
        self.func = func
        self.name = func.__name__

    def __get__(self, obj, type=None):
        if obj is None:
            return self
        value = self.func(obj)
        obj.__dict__[self.name] = value
        return value


# functools.cached_property where there is one (3.8+), else the same kind
# of descriptor
cached_property = getattr(functools, 'cached_property', cached)

# the getters' calls; a count kept in the class would change the class
_calls = [0]


class Index:
    def __init__(self, data):
        self._data = data
        self._extra = []

    @cached
    def size(self):
        _calls[0] += 1
        return len(self._data) * 2

    @cached_property
    def total(self):
        _calls[0] += 1
        return sum(self._data)


def _reads(o, n):
    t = 0
    for i in range(n):
        t += o.size + o.total + len(o._data) + len(o._extra)
    return t


def cached_values(n):
    _calls[0] = 0
    objs = [Index(list(range(i))) for i in range(4)]
    out = [_reads(o, n) for o in objs]
    out.append(_calls[0])
    out.append(sorted(objs[-1].__dict__))
    return out


def deleted_value(n):
    # the value removed from the dict: __get__ runs again
    _calls[0] = 0
    o = Index([1, 2, 3])
    out = []
    for r in range(n):
        out.append(_reads(o, 3))
        if r % 2:
            del o.size
    out.append(_calls[0])
    return out


class Many:
    @cached
    def size(self):
        return 7

    def __init__(self, i, wide):
        for k in range(wide):
            setattr(self, 'a%d' % k, i + k)
        self.x = i


def _many_reads(objs, n):
    t = 0
    for i in range(n):
        for o in objs:
            t += o.size + o.x + o.a0
    return t


def made_dicts(n):
    # few names (the class's shared keys) and more than they hold
    out = []
    for wide in (1, 3, 40):
        objs = [Many(i, wide) for i in range(3)]
        out.append(_many_reads(objs, n))
        objs[0].x = 'x'
        objs[1].__dict__['y'] = 1
        out.append(_many_reads(objs[2:], n))
        out.append(sorted(objs[0].__dict__)[:4])
    return out


def replaced_dict(n):
    o = Many(1, 2)
    out = [_many_reads([o], n)]
    o.__dict__ = {'x': 10, 'a0': 20}
    out.append(_many_reads([o], n))
    o.__dict__ = {'x': 1, 'a0': 2, 'size': 3}
    out.append(_many_reads([o], n))
    return out


class Plain:
    pass


class Holder:
    k = Plain()

    def __init__(self, own):
        if own:
            self.k = 'own'


def no_get(n):
    # a class attribute of a Python class without __get__ is the attribute
    # itself, unless the instance has its own
    objs = [Holder(False), Holder(True)]
    out = []
    for r in range(n):
        for o in objs:
            out.append(o.k is Holder.k or o.k)
    return out


class GainsSet:
    def __get__(self, obj, type=None):
        return 'from __get__'


class Gains:
    d = GainsSet()

    def __init__(self):
        self.__dict__['d'] = 'own'


def _load_d(o, n):
    return [o.d for i in range(n)]


def descriptor_gains_set(n):
    o = Gains()
    out = [_load_d(o, n)]
    GainsSet.__set__ = lambda self, obj, value: None
    out.append(_load_d(o, n))
    del GainsSet.__set__
    out.append(_load_d(o, n))
    return out


class DataKind:
    def __get__(self, obj, type=None):
        return 'data'

    def __set__(self, obj, value):
        pass


class NonDataKind:
    def __get__(self, obj, type=None):
        return 'non-data'


class Reclassed:
    d = NonDataKind()

    def __init__(self):
        self.__dict__['d'] = 'own'


def descriptor_reclassed(n):
    o = Reclassed()
    out = [_load_d(o, n)]
    Reclassed.__dict__['d'].__class__ = DataKind
    out.append(_load_d(o, n))
    Reclassed.__dict__['d'].__class__ = NonDataKind
    out.append(_load_d(o, n))
    return out


class MegaSet:
    def __get__(self, obj, type=None):
        return 'from __get__'


def _mega_d(objs):
    return [o.d for o in objs]


def megamorphic(n):
    # a site of many classes reads through the cache of every such site
    cs = [type('M%d' % i, (), {'d': MegaSet()}) for i in range(10)]
    objs = [c() for c in cs]
    for o in objs[::2]:
        o.__dict__['d'] = 'own'
    out = [_mega_d(objs) for r in range(n)]
    MegaSet.__set__ = lambda self, obj, value: None
    out.append(_mega_d(objs))
    del MegaSet.__set__
    out.append(_mega_d(objs))
    return out


# test_descr's test_vicious_descriptor_nonsense: a key of the instance
# dict whose hash is the name's and whose __eq__ removes the class
# attribute while the dict is searched. CPython calls the __get__ of the
# descriptor it found before the search.
class Vicious:
    def __init__(self, cls):
        self.cls = cls

    def __hash__(self):
        return hash('attr')

    def __eq__(self, other):
        if 'attr' in self.cls.__dict__:
            del self.cls.attr
        return False


class One:
    def __get__(self, ob, type=None):
        return 1


def _load_attr(o):
    return o.attr


def _call_attr(o):
    return o.attr()


class Two:
    def __get__(self, ob, type=None):
        return lambda: 2


_vicious_classes = [type('V%d' % i, (), {}) for i in range(10)]
_vicious_objects = [c() for c in _vicious_classes]
for _o in _vicious_objects:
    _o.__dict__[Vicious(type(_o))] = 0


def removed_during_dict_lookup(n):
    out = []
    for r in range(n):
        for c in _vicious_classes:
            c.attr = One()
        out.append([_load_attr(o) for o in _vicious_objects[:1]])
        for c in _vicious_classes:
            c.attr = One()
        out.append([_load_attr(o) for o in _vicious_objects])
        for c in _vicious_classes:
            c.attr = Two()
        out.append([_call_attr(o) for o in _vicious_objects])
    return out


CASES = [
    ('cached_values', [(5,)], {}),
    ('deleted_value', [(4,)], {}),
    ('made_dicts', [(4,)], {}),
    ('replaced_dict', [(3,)], {}),
    ('no_get', [(3,)], {}),
    ('descriptor_gains_set', [(3,)], {}),
    ('descriptor_reclassed', [(3,)], {}),
    ('megamorphic', [(3,)], {}),
    ('removed_during_dict_lookup', [(3,)], {}),
]
