# str(), repr(), format() and f-strings of an instance whose class defines
# __str__, __repr__ or __format__ in Python, and int(), float(), complex()
# and indexes (seq[x], slices, range(), operator.index) of one defining
# __int__, __float__, __complex__ or __index__: the method is called as
# compiled code and its result checked as CPython checks it, with
# CPython's exceptions, messages and deprecation warnings.
import operator, warnings


def attempt(f, *args):
    with warnings.catch_warnings(record=True) as caught:
        warnings.simplefilter('always')
        try:
            r = f(*args)
            r = type(r).__name__, r
        except Exception as e:
            r = type(e).__name__, str(e)
    return r, [(w.category.__name__, str(w.message), w.lineno)
               for w in caught]


class StrSub(str):
    pass


class IntSub(int):
    pass


class FloatSub(float):
    pass


class ComplexSub(complex):
    pass


class Text:
    def __init__(self, v):
        self.v = v

    def __str__(self):
        return self.v

    def __repr__(self):
        return self.v

    def __format__(self, spec):
        return self.v


class OnlyRepr:
    def __init__(self, v):
        self.v = v

    def __repr__(self):
        return self.v


class OnlyStr:
    def __init__(self, v):
        self.v = v

    def __str__(self):
        return self.v


def to_str(o):
    return str(o)


def to_repr(o):
    return repr(o)


def to_fstring(o):
    return f"{o}"


def to_fstring_r(o):
    return f"{o!r}"


def to_fstring_s(o):
    return f"{o!s}"


def to_fstring_spec(o):
    return f"{o:>4}"


def to_format(o):
    return format(o)


def to_format_spec(o):
    return format(o, 'x')


def texts(n):
    out = []
    for i in range(n):
        t = Text('t%d' % i)
        out.append((str(t), repr(t), f"{t}", f"{t!r}", f"<{t:>9}>",
                    format(t), format(t, 'q')))
        r = OnlyRepr('r%d' % i)
        out.append((str(r), repr(r), f"{r}", format(r), f"{r!s}"))
        s = OnlyStr('s%d' % i)
        out.append((str(s), f"{s}", format(s, ''), "%s" % s))
    return out


# values made elsewhere, of several types, at one site
def texts_of(values):
    return [(repr(v), f"{v}", f"{v!r}", f"{v:}", format(v), format(v, ''))
            for v in values]


def mixed_texts(n):
    return texts_of([Text('a'), OnlyRepr('b'), 1, 'd', 2.5, None, (1,),
                     StrSub('e'), Text('f')] * n)


TEXT_RESULTS = ['ok', StrSub('sub'), 7, None, b'b']


def odd_texts():
    out = []
    for v in TEXT_RESULTS:
        for f in (to_str, to_repr, to_fstring, to_fstring_r, to_fstring_s,
                  to_fstring_spec, to_format, to_format_spec):
            out.append(attempt(f, Text(v)))
        for f in (to_str, to_repr, to_fstring, to_format, to_format_spec):
            out.append(attempt(f, OnlyRepr(v)))
        # repr() of OnlyStr has its address
        for f in (to_str, to_fstring, to_format, to_format_spec):
            out.append(attempt(f, OnlyStr(v)))
    return out


class Number:
    def __init__(self, v):
        self.v = v

    def __int__(self):
        return self.v

    def __float__(self):
        return self.v

    def __complex__(self):
        return self.v

    def __index__(self):
        return self.v


def to_int(o):
    return int(o)


def to_float(o):
    return float(o)


def to_complex(o):
    return complex(o)


def to_index(o):
    return operator.index(o)


def numbers(n):
    out = []
    for i in range(n):
        x = Number(i)
        out.append((int(x), float(Number(i + 0.5)), complex(Number(i * 1j)),
                    operator.index(x)))
    return out


NUMBER_RESULTS = [3, -2**70, True, IntSub(4), 2.5, FloatSub(1.5), -0.0,
                  1j, complex(-0.0, -0.0), ComplexSub(2j), 'x', None]


def odd_numbers():
    out = []
    for v in NUMBER_RESULTS:
        for f in (to_int, to_float, to_complex, to_index):
            out.append(attempt(f, Number(v)))
    return out


def identities():
    big = 2**80
    f = 1.25
    c = 3j
    return (int(Number(big)) is big, float(Number(f)) is f,
            complex(Number(c)) is c, operator.index(Number(big)) is big)


SEQ = [10, 11, 12, 13, 14]


def item(i):
    return SEQ[i]


def tuple_item(i):
    return tuple(SEQ)[i]


def str_item(i):
    return 'abcde'[i]


def store(i):
    L = list(SEQ)
    L[i] = 99
    return L


def slice_from(i):
    return SEQ[i:]


def slice_to(i):
    return SEQ[:i]


def slice_both(i):
    return SEQ[i:i]


def slice_mixed(i):
    return SEQ[1:i]


def ranged(i):
    return list(range(i))


def ranged2(i):
    return list(range(1, i))


def ranged3(i):
    return list(range(i, 10, i))


def indexes(n):
    out = []
    for i in range(n):
        x = Number(i % 5)
        out.append((SEQ[x], tuple(SEQ)[x], 'abcde'[x], SEQ[x:], SEQ[:x],
                    SEQ[x:4], len(range(x)), list(range(1, x)),
                    list(range(x, 9, 2))))
    return out


INDEX_RESULTS = [2, -1, -9, 7, 2**70, -2**70, True, IntSub(1), 1.0, '1',
                 None]


def odd_indexes():
    out = []
    for v in INDEX_RESULTS:
        for f in (item, tuple_item, str_item, store, slice_from, slice_to,
                  slice_both, slice_mixed, ranged, ranged2, ranged3):
            out.append(attempt(f, Number(v)))
    return out


class Raises:
    def __str__(self):
        raise KeyError('str')

    def __format__(self, spec):
        raise KeyError('format ' + spec)

    def __int__(self):
        raise KeyError('int')

    def __index__(self):
        raise KeyError('index')


def raised():
    r = Raises()
    return [attempt(f, r) for f in (to_str, to_fstring, to_format_spec,
                                    to_int, to_index, item, slice_from,
                                    ranged)]


class NoFormat:
    pass


def object_format():
    # object.__format__ calls str() for an empty spec, and raises for any
    # other
    return [attempt(f, OnlyStr('s')) for f in (to_fstring, to_format,
                                               to_fstring_spec,
                                               to_format_spec)]


class Changes:
    def __str__(self):
        return 'a'

    def __index__(self):
        return 0


def replaced_mid_loop(n):
    o = Changes()
    out = []
    for i in range(n):
        out.append((str(o), SEQ[o]))
        if i == n // 2:
            Changes.__str__ = lambda self: 'b'
            Changes.__index__ = lambda self: 1
    Changes.__str__ = lambda self: 'a'
    Changes.__index__ = lambda self: 0
    return out


class NotFunction:
    __str__ = staticmethod(lambda: 'static')
    __index__ = staticmethod(lambda: 2)


def not_a_function():
    return [attempt(f, NotFunction()) for f in (to_str, item)]


class Outer:
    class Inner:
        def __str__(self):
            return 5

        def __index__(self):
            return 2.0


def nested_names():
    return [attempt(f, Outer.Inner()) for f in (to_str, item, to_index)]


CASES = [
    ('texts', [(3,)], {}),
    ('odd_texts', [()], {}),
    ('mixed_texts', [(3,)], {}),
    ('numbers', [(4,)], {}),
    ('odd_numbers', [()], {}),
    ('identities', [()], {}),
    ('indexes', [(7,)], {}),
    ('odd_indexes', [()], {}),
    ('raised', [()], {}),
    ('object_format', [()], {}),
    ('replaced_mid_loop', [(10,)], {}),
    ('not_a_function', [()], {}),
    ('nested_names', [()], {}),
]
