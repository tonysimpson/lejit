# Forms the bytecode compiler chooses differently across versions: truth
# tests, pairs of locals, f-string conversions, function attributes, calls
# by keyword or through a bound attribute, the end of for loops, and
# imports (whose argument carries the name's index with other bits), and
# the REPL's print.
import sys

from ref_tracer import count_made, made


class Truthy:
    def __init__(self, v):
        self.v = v

    def __bool__(self):
        return self.v


class NoTruth:
    def __bool__(self):
        raise ValueError('no truth')


class Cmp:
    """comparisons give objects that are not bools"""

    def __init__(self, v):
        self.v = v

    def __lt__(self, other):
        return Truthy(self.v < other.v)

    def __eq__(self, other):
        return NoTruth() if other is None else Truthy(self.v == other.v)

    __hash__ = None


def truth(values):
    out = []
    for v in values:
        if v:
            out.append(1)
        elif not v:
            out.append(0)
        out.append(bool(v))
    return out


def compare_kept(a, b):
    # the comparison's own result, then its truth
    r = a < b
    return type(r).__name__, 'lt' if a < b else 'ge'


def compare_raises(a):
    try:
        if a == None:  # noqa: E711
            return 'eq'
        return 'ne'
    except ValueError as e:
        return str(e)


def truth_raises(x):
    try:
        while x:
            return 'true'
        return 'false'
    except ValueError as e:
        return str(e)


def swaps(a, b, n):
    for _ in range(n):
        a, b = b, a + b
    x, y = a, b
    return x, y


def store_then_load(n):
    t = 0
    while n:
        n -= 1
        t += n
    return t


def conversions(x, w):
    return [f'{x!r}', f'{x!s}', f'{x!a}', f'{x:>{w}}', f'{x!r:>{w}}', f'{w}{x}']


class Shout(str):
    def __format__(self, spec):
        return 'SHOUT'

    def __str__(self):
        return self


def converted_subclass(s):
    return f'{s!s}', f'{s}', f'{s!s:3}'


def function_attributes(a):
    def inner(x=a, *, y=a + 1) -> int:
        return x + y + a
    return (inner(), inner(1, y=2), inner.__defaults__, inner.__kwdefaults__,
            inner.__annotations__, inner.__closure__[0].cell_contents)


def lambda_defaults(a):
    fs = [lambda i=i: i * a for i in range(3)]
    return [f() for f in fs]


class Obj:
    def __init__(self):
        self.fn = lambda x, y=0: (x, y)

    def m(self, x, y=0):
        return (self.__class__.__name__, x, y)


def calls_by_keyword(o, f):
    return (o.m(1, y=2), o.fn(3, y=4), f(5, y=6), o.m(*(7,), **{'y': 8}),
            f(*(9, 10)), dict(a=1, b=2))


class Base:
    def m(self, x, y=0):
        return ('base', x, y)


class Derived(Base):
    def m(self, x, y=0):
        return super().m(x, y=y + 1)


def super_by_keyword(x):
    return Derived().m(x, y=1)


def loop_ends(items):
    out = []
    for i in items:
        for j in items:
            if j > i:
                break
        else:
            out.append(('else', i))
        out.append(i)
    for k in ():
        out.append(k)
    return out, [i * 2 for i in items if i], sum(i for i in items)


def fstring_parts_made(n, a, b, c):
    # f-strings of up to 7 parts whose values aren't known: the tuples made
    # joining them, per round of the five (after the first, which compiles)
    out = []
    for i in range(n):
        count_made(tuple)
        for k in range(100):
            r = [f'{a}{b}', f'<{a}|{b}>', f'{a}{b}{c}{a}{b}{c}',
                 f'<{a}|{b}|{c}>', f'{a}{b}{c}{a}{b}{c}{a}']
        count = made()
        out.append((r, count // 100 if i and count is not None else None))
    return out


def fstring_ints_made(n, c):
    # an exact int formatted for an f-string is written into the result,
    # with no str of its own, whatever loads stand between it and the
    # BUILD_STRING: a constant with a spec, and a local that may be
    # unbound. The strs made per round (after the first, which compiles)
    # include none of m's: 4 for each of the 10 (the results, the constant's
    # part and x's, which may be unbound), and one made once, where CPython
    # makes 6 for each.
    if c:
        x = n + 2
    out = []
    for i in range(3):
        count_made(str)
        for k in range(10):
            m = n + k
            r = (f'{m}{2:>3}', f'{m}{x}')
        count = made()
        if i and count is not None:
            out.append(count)
    return r, max(out, default=40) <= 41


# an expression statement typed at the REPL: its value goes to
# sys.displayhook, and the statement leaves nothing on the stack
_SINGLE = compile('x * 2\n', '<single>', 'single')
# one globals dict for every run: compiled code runs only with the globals
# it was compiled for, and a new dict each call would get that dict's
# address back only in some heap layouts
_SINGLE_GLOBALS = {}


def interactive_print(x):
    seen = []
    old = sys.displayhook
    sys.displayhook = seen.append
    _SINGLE_GLOBALS['x'] = x
    try:
        exec(_SINGLE, _SINGLE_GLOBALS)
    finally:
        sys.displayhook = old
    return seen


interactive_print.compiled_code = _SINGLE


def imports(name):
    first = name.upper()
    import os.path
    from collections import OrderedDict as od, deque
    import json as j
    return (first, os.path.basename('/a/b'), od.__name__, deque.__name__,
            j.__name__)


CASES = [
    ('truth', "[([0, 1, '', 'x', [], [0], None, Truthy(True), Truthy(False)],)]",
     {}),
    ('compare_kept', "[(Cmp(1), Cmp(2)), (Cmp(2), Cmp(1)), (1, 2)]", {}),
    ('compare_raises', "[(Cmp(1),), (1,), (None,)]", {}),
    ('truth_raises', "[(NoTruth(),), (1,), (0,)]", {}),
    ('swaps', [(0, 1, 10), (1.5, 2, 3)], {}),
    ('store_then_load', [(10,), (0,)], {}),
    ('conversions', [('é', 4), (12, 5), (None, 6)], {}),
    ('converted_subclass', "[(Shout('x'),), ('y',)]", {}),
    ('function_attributes', [(1,), (10,)], {}),
    ('lambda_defaults', [(2,)], {}),
    ('calls_by_keyword', "[(Obj(), lambda x, y=0: (x * 2, y))]", {}),
    ('super_by_keyword', [(1,)], {}),
    ('loop_ends', [([0, 1, 2],), ([],)], {}),
    ('fstring_parts_made', [(3, 'x', 'yy', 'zzz'), (2, '', 'é', '')], {}),
    ('fstring_ints_made', [(5, True)],
     {'expected': [(('14  2', '147'), True)]}),
    ('interactive_print', [(3,), ('a',)], {}),
    ('imports', [('json',)], {}),
]
