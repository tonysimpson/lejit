# Classmethods and staticmethods loaded through an instance, a subclass's
# instance and the class, which compiled code calls directly when the
# callable is a function (pfuncobject.c:pclassmethod_descr_get,
# pstaticmethod_descr_get): results, the bound method when it is kept,
# frames and tracebacks, and every change that must undo it: an instance
# attribute of the same name, the callable replaced by __init__, the class
# attribute replaced or deleted, and callables that aren't functions.
import collections
import functools
import sys
import traceback


class Base:
    @classmethod
    def make(cls, x):
        return (cls.__name__, x)

    @staticmethod
    def double(x):
        return x * 2

    @classmethod
    def caller(cls):
        return sys._getframe(1).f_code.co_name

    @classmethod
    def fails(cls, x):
        return 1 // x

    def use(self, x):
        return [self.make(x), self.double(x), type(self).make(x),
                Base.double(x)]


class Sub(Base):
    pass


def through_instance(x):
    b, s = Base(), Sub()
    return [b.make(x), s.make(x), b.double(x), s.double(x), Base.make(x),
            Sub.make(x), Sub.double(x), b.use(x), s.use(x)]


def kept(x):
    b = Base()
    m = b.make
    other = Base.make
    return [type(m).__name__, m.__self__.__name__, m.__func__.__name__,
            m == other, m is other, m(x), b.double is Base.double,
            b.double is Base.__dict__['double'].__func__]


def frames():
    b = Sub()
    return [b.caller(), Sub.caller()]


def tracebacks(x):
    b = Base()
    try:
        return b.fails(x)
    except ZeroDivisionError as e:
        return [line.name for line in traceback.extract_tb(e.__traceback__)]


class Shadowed:
    @classmethod
    def m(cls):
        return 'class'

    @staticmethod
    def s():
        return 'static'


def shadowed(shadow):
    o = Shadowed()
    if shadow:
        o.m = lambda: 'instance m'
        o.s = lambda: 'instance s'
    return [o.m(), o.s()]


def first(cls, x):
    return ('first', cls.__name__, x)


def second(cls, x):
    return ('second', cls.__name__, x)


def static_first(x):
    return ('static first', x)


def static_second(x):
    return ('static second', x)


class Rebound:
    m = classmethod(first)
    s = staticmethod(static_first)


def call_rebound(o, x):
    return [o.m(x), o.s(x), Rebound.m(x), Rebound.s(x)]


def rebound(x):
    o = Rebound()
    out = [call_rebound(o, x)]
    Rebound.__dict__['m'].__init__(second)
    Rebound.__dict__['s'].__init__(static_second)
    out.append(call_rebound(o, x))
    Rebound.__dict__['m'].__init__(first)
    Rebound.__dict__['s'].__init__(static_first)
    out.append(call_rebound(o, x))
    return out


class Replaced:
    @classmethod
    def m(cls):
        return 'classmethod'

    @staticmethod
    def s():
        return 'staticmethod'


original_m = Replaced.__dict__['m']
original_s = Replaced.__dict__['s']


def call_replaced(o):
    out = []
    try:
        out.append(o.m())
    except AttributeError as e:
        out.append(str(e))
    try:
        out.append(o.s())
    except AttributeError as e:
        out.append(str(e))
    return out


def replaced():
    o = Replaced()
    out = [call_replaced(o)]
    Replaced.m = staticmethod(lambda: 'now static')
    Replaced.s = classmethod(lambda cls: 'now class ' + cls.__name__)
    out.append(call_replaced(o))
    del Replaced.m
    del Replaced.s
    out.append(call_replaced(o))
    Replaced.m = original_m
    Replaced.s = original_s
    out.append(call_replaced(o))
    return out


class NotFunctions:
    m = classmethod(functools.partial(lambda tag, cls, x: (tag, cls, x), 'p'))
    s = staticmethod(len)
    b = staticmethod(functools.partial(max, 1))


def not_functions(x):
    o = NotFunctions()
    return [o.m(x)[0], o.m(x)[1].__name__, o.m(x)[2], o.s(x), o.b(len(x)),
            NotFunctions.s(x)]


Point = collections.namedtuple('Point', 'x y')


def namedtuples(n):
    p = Point(0, 0)
    for i in range(n):
        p = p._replace(x=p.x + i)
    return [p, Point._make([n, n]), p._make((1, 2))]


CASES = [
    ('through_instance', [(1,), ('a',)], {}),
    ('kept', [(3,)], {}),
    ('frames', [()], {}),
    ('tracebacks', [(0,), (1,)], {}),
    ('shadowed', [(False,), (True,), (False,)], {}),
    ('rebound', [(1,), (2,)], {}),
    ('replaced', [()], {}),
    ('not_functions', [('abc',), ('',)], {}),
    ('namedtuples', [(0,), (5,)], {}),
]
