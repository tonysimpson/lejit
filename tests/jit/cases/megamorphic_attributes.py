# o.x and o.x = v where the site has seen too many types for LeJIT to
# promote o's: a load or store through the cache of every such site
# (pobject.c:mega_fill), keyed by the type's version tag. What each type
# gives must be CPython's: instance attributes, class attributes, methods,
# properties, slots and other descriptors, in CPython's order, and after any
# change to a class, __getattr__ and __getattribute__ added later, and
# __class__ assignment. And a property read where the type is known calls
# its getter directly (pobject.c:generic_getattr), while it is the getter.
import sys


class Base:
    k = 'class'

    def __init__(self, i):
        self.x = i

    def m(self):
        return ('m', self.x)

    @property
    def p(self):
        return ('p', self.x)


def classes(n, base=Base, **attrs):
    return [type('C%d' % i, (base,), dict(attrs)) for i in range(n)]


def load(o):
    return o.x


def load_k(o):
    return o.k


def load_p(o):
    return o.p


def load_m(o):
    return o.m


def store_x(o, v):
    o.x = v


def attempt(f, *a):
    try:
        return f(*a)
    except Exception as e:
        return (type(e).__name__, str(e))


def plain_reads(n):
    objs = [c(i) for i, c in enumerate(classes(12))]
    out = []
    for r in range(n):
        for o in objs:
            out.append((o.x, o.k, o.p, o.m(), o.m.__func__.__name__))
    return out


def instance_shadows_class(n):
    objs = [c(i) for i, c in enumerate(classes(10))]
    for o in objs[::2]:
        o.k = 'own'
        o.m = 'not a method'
    out = []
    for r in range(n):
        out.append([(o.k, load_m(o)) if isinstance(o.m, str) else o.k
                    for o in objs])
    return out


class Data:
    def __get__(self, o, t):
        return ('data', o.x)

    def __set__(self, o, v):
        o.__dict__['set'] = v


class NonData:
    def __get__(self, o, t):
        return ('nondata', o.x)


def descriptors(n):
    # a Python data descriptor beats the instance dict; a non-data one
    # loses to it
    cs = classes(8, d=Data(), nd=NonData())
    objs = [c(i) for i, c in enumerate(cs)]
    for o in objs:
        o.__dict__['d'] = 'own d'
        o.__dict__['nd'] = 'own nd'
    out = []
    for r in range(n):
        for o in objs:
            out.append((o.d, o.nd))
            o.d = r
            out.append(o.__dict__['set'])
    return out


class Slotted:
    __slots__ = ('a', 'b')

    def __init__(self, i):
        self.a = i


def slots(n):
    # subclasses with no dict, and with one: a slot beside the values
    cs = [type('S%d' % i, (Slotted,), {'__slots__': ()} if i % 2 else {})
          for i in range(10)]
    objs = [c(i) for i, c in enumerate(cs)]
    for o in objs[::2]:
        o.c = 'c'
    out = []
    for r in range(n):
        for i, o in enumerate(objs):
            try:
                b = o.b
            except AttributeError as e:
                b = str(e)
            out.append((o.a, b, getattr(o, 'c', None)))
            o.a = o.a + 1
            if i % 2 == 0:
                o.c = r
    return out


def builtin_descriptors(n):
    # members, getsets and methods of built-in types, a slot wrapper
    objs = [1, 2.5, 'abc', [1], (1,), {}, 3j, frozenset(), b'x', range(3)]
    out = []
    for r in range(n):
        for o in objs:
            out.append((o.__class__.__name__, attempt(lambda: o.real),
                        attempt(lambda: o.__len__())))
    return out


def missing(n):
    objs = [c(i) for i, c in enumerate(classes(9))] + [1, 'a', None]
    out = []
    for r in range(n):
        for o in objs:
            out.append(attempt(lambda: o.nothere))
    return out


def class_changes(n):
    base = type('B', (Base,), {'k': 'class'})
    cs = classes(9, base)
    objs = [c(i) for i, c in enumerate(cs)]
    out = []
    for r in range(n):
        out.append([load_k(o) for o in objs])
        out.append([attempt(load_p, o) for o in objs])
        if r == 0:
            cs[1].k = 'changed'
            cs[2].p = 'not a property'
            base.k = 'base changed'
        elif r == 1:
            cs[3].__getattr__ = lambda self, name: ('getattr', name)
            del cs[2].p
            cs[4].p = property(lambda self: 'new getter')
        elif r == 2:
            cs[5].__getattribute__ = lambda self, name: ('getattribute', name)
            del base.k
            cs[6].nothing = 1
        elif r == 3:
            base.k = 'back'
            del cs[3].__getattr__
    return out


def getattr_fallback(n):
    # an attribute the instance lacks, then __getattr__; an AttributeError
    # raised by a property's getter goes to __getattr__ too
    def getter(self):
        raise AttributeError('from the getter')
    cs = classes(8, __getattr__=lambda self, name: ('ga', name),
                 q=property(getter))
    objs = [c(i) for i, c in enumerate(cs)]
    out = []
    for r in range(n):
        for o in objs:
            out.append((o.x, o.y, o.q))
            del o.x
            out.append(o.x)
            o.x = r
    return out


def class_assigned(n):
    cs = classes(10)
    other = classes(3, k='other', x=property(lambda self: 'x prop'))
    objs = [c(i) for i, c in enumerate(cs)]
    out = []
    for r in range(n):
        out.append([(attempt(load, o), load_k(o)) for o in objs])
        objs[r % 10].__class__ = other[r % 3]
        store_x(objs[(r + 5) % 10], r)
    return out


def stores(n):
    # replaced values, new attributes, deleted ones, after __dict__ is
    # made, and on a class that gains __setattr__
    cs = classes(10)
    objs = [c(i) for i, c in enumerate(cs)]
    out = []
    for r in range(n):
        for i, o in enumerate(objs):
            store_x(o, (r, i))
            o.extra = r
            if i == r:
                o.__dict__
            if i == 2 * r:
                del o.extra
        out.append([(o.x, getattr(o, 'extra', None), sorted(o.__dict__))
                    for o in objs])
        if r == 1:
            cs[3].__setattr__ = lambda self, name, v: object.__setattr__(
                self, name, ('setattr', v))
        if r == 2:
            cs[4].x = property(lambda self: 'ro')
    out.append([attempt(store_x, o, 0) for o in objs])
    return out


def set_named(o, which, v):
    if which == 0:
        o.a = v
    elif which == 1:
        o.b = v
    else:
        o.c = v


def insertion_order(n):
    # new attributes stored in values keep the order they came in, with
    # deletions between
    cs = classes(10)
    out = []
    for r in range(n):
        objs = [c(i) for i, c in enumerate(cs)]
        for i, o in enumerate(objs):
            for which in ((i + r) % 3, (i + r + 1) % 3, (i + r + 2) % 3):
                set_named(o, which, (r, which))
            if i % 3 == 0:
                del o.b
                o.b = 'again'
        out.append([list(o.__dict__.items()) for o in objs])
    return out


def property_reinit(n):
    # the getter a property has now, where the type is known and where it
    # isn't. Each getter takes a second argument: CPython 3.14 specialises
    # a load of a property whose getter takes one, keeping that getter
    # without a reference, and calls it freed after property.__init__
    prop = property(lambda self, unused=None: 'first')
    cs = classes(9, q=prop)
    objs = [c(i) for i, c in enumerate(cs)]
    one = objs[0]
    out = []
    for r in range(n):
        out.append([o.q for o in objs])
        out.append([one.q for i in range(3)])
        if r == 1:
            prop.__init__(lambda self, unused=None: 'second')
        if r == 2:
            prop.__init__(None)
        if r == 3:
            prop.__init__(lambda self, unused=None: 'fourth')
    out.append(attempt(lambda: one.q))
    return out


def getter_arity(n):
    # a getter that takes no argument, or more: CPython's TypeError
    cs = classes(8, q=property(lambda: 'none'),
                 w=property(lambda self, more: 'two'),
                 d=property(lambda self, more=1: ('default', more)))
    objs = [c(i) for i, c in enumerate(cs)]
    one = objs[0]
    out = []
    for r in range(n):
        out.append([(attempt(lambda: o.q), attempt(lambda: o.w), o.d)
                    for o in objs])
        out.append((attempt(lambda: one.q), attempt(lambda: one.w), one.d))
    return out


def getter_raises(n):
    def getter(self):
        raise ValueError(self.x)
    cs = classes(8, q=property(getter))
    objs = [c(i) for i, c in enumerate(cs)]
    out = []
    for r in range(n):
        for o in objs:
            try:
                o.q
            except ValueError as e:
                tb = e.__traceback__
                names = []
                while tb is not None:
                    names.append(tb.tb_frame.f_code.co_name)
                    tb = tb.tb_next
                out.append((e.args, names))
    return out


def known_property(n):
    # one type: the getter is called directly
    o = Base(3)
    t = []
    for i in range(n):
        t.append(o.p)
    return t


def classes_die(n):
    # classes made and dropped at one site: a new class may be where an old
    # one was
    out = []
    for r in range(n):
        objs = [c(r) for c in classes(8, k=r)]
        out.append([(o.x, o.k, o.p) for o in objs])
        for o in objs:
            store_x(o, -r)
        out.append([o.x for o in objs])
    return out


def type_cache_emptied(n):
    # CPython 3.7-3.10 give every type its tag afresh after emptying the
    # type cache: a class changed since, given its old tag again, must not
    # be read as it was
    cs = classes(8)
    objs = [c(i) for i, c in enumerate(cs)]
    out = []
    for r in range(n):
        sys._clear_type_cache()
        for c in cs:
            c.k = ('k', r)
        out.append([load_k(o) for o in objs])
    return out


# attempt() is inlined: each way out of it (its return, its handler)
# compiles the rest of the round on its own, so the attribute sites there
# see the classes made afresh by each call on several paths, and take more
# rounds to go megamorphic
ATTEMPT_INLINED = {'warmup': (60, 'attribute sites after an inlined '
                              'handler go megamorphic later')}

CASES = [
    ('plain_reads', [(3,)], {}),
    ('instance_shadows_class', [(3,)], {}),
    ('descriptors', [(3,)], {}),
    ('slots', [(3,)], {}),
    ('builtin_descriptors', [(2,)], {}),
    ('missing', [(2,)], {}),
    ('class_changes', [(5,)], ATTEMPT_INLINED),
    ('getattr_fallback', [(3,)], {}),
    ('class_assigned', [(12,)],
     {'clear_type_cache': 'its rounds look up names on so many new classes '
      'that they push out of the type cache names made afresh before them'}),
    ('stores', [(4,)], {}),
    ('insertion_order', [(4,)], {}),
    ('property_reinit', [(5,)], {}),
    ('getter_arity', [(2,)], ATTEMPT_INLINED),
    ('getter_raises', [(2,)], {}),
    ('known_property', [(20,)], {}),
    ('classes_die', [(5,)], {}),
    ('type_cache_emptied', [(4,)], {'clear_type_cache': 'empties it in its calls'}),
]
