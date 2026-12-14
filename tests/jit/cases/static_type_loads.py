# Loads from a static type, and issubclass() of one known when compiling,
# taken when compiled where they give the same object every time: the type
# promoted where it is one (type(x).attr). A class method, a data
# descriptor of type's, an attribute of type's own and a heap class are
# CPython's load.
import collections.abc


class Mine(int):
    def __repr__(self):
        return 'Mine'


OBJS = [1, 'a', [1, 2], {'a': 1}, (1, 2), 2.5, None, Mine(3), True, b'x']


def loads(n):
    out = []
    for i in range(n):
        typ = type(OBJS[i % len(OBJS)])
        r = getattr(typ, '__repr__', None)
        out.append((typ.__name__, r is int.__repr__, r is dict.__repr__,
                    r is typ.__repr__, getattr(typ, 'missing', 'none'),
                    getattr(typ, '__hash__') is None, typ.__qualname__,
                    typ.__module__, typ.mro() == list(typ.__mro__),
                    hasattr(typ, '__len__'), getattr(typ, 'mro', 0) is typ.mro,
                    typ.__dict__ is typ.__dict__,
                    typ.__repr__(OBJS[i % len(OBJS)])))
        out.append((int.from_bytes is int.from_bytes, str.join is str.join,
                    str.join('-', ['a', str(i)]), dict.fromkeys([i]),
                    int.__add__(i, 1), float.fromhex('0x1p1')))
        try:
            typ.nothing
        except AttributeError as e:
            out.append(str(e))
    return out


def subclasses(n):
    out = []
    kinds = (int, object, dict, Mine, collections.abc.Sequence, bool, str)
    for i in range(n):
        typ = type(OBJS[i % len(OBJS)])
        out.append(tuple(issubclass(typ, k) for k in kinds))
        out.append((issubclass(bool, int), issubclass(int, bool),
                    issubclass(int, Mine), issubclass(Mine, int)))
        for bad in (lambda: issubclass(OBJS[i % len(OBJS)], int),
                    lambda: issubclass(int, 3)):
            try:
                out.append(bad())
            except TypeError as e:
                out.append(str(e))
    return out


CASES = [
    ('loads', [(30,)], {}),
    ('subclasses', [(30,)], {}),
]
