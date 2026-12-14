# Special methods defined in Python, compiled into the instruction that
# calls them. A rich comparison method in COMPARE_OP: its result is the
# instruction's (as bool() of it in a test), and where it returns
# NotImplemented the reflected method of the other operand runs, then
# ==/!='s identity or CPython's TypeError. __bool__ in a truth test (if,
# while, not): its bool decides, and a result that isn't one raises
# CPython's TypeError. != of a class with only __eq__: object.__ne__
# inverts its result's truth, NotImplemented passing through; the class's
# other comparisons are object's, which decline, == being identity. A property's getter in the load: its result is the
# attribute, called where the load is a method call's, and an
# AttributeError it raises is the load's. __setitem__ and __delitem__ in
# the store and the delete, slices included. A with's __enter__ and
# __exit__ on a manager made outside, its class changed between uses.
import traceback


class V:
    def __init__(self, x):
        self.x = x

    def __lt__(self, o):
        if isinstance(o, V):
            return self.x < o.x
        return NotImplemented

    def __eq__(self, o):
        if isinstance(o, V):
            return self.x == o.x
        return NotImplemented

    def __le__(self, o):
        if o is None:
            raise ValueError('none')
        return [self.x] if self.x <= o.x else []

    __hash__ = object.__hash__


class W:
    def __init__(self, x):
        self.x = x

    def __gt__(self, o):
        return ('gt', o.x, self.x)

    def __eq__(self, o):
        return NotImplemented


def values(n):
    out = []
    vs = [V(i % 5) for i in range(n)]
    for i in range(1, n):
        a, b = vs[i - 1], vs[i]
        out.append((a < b, a == b, a != b, b <= a, a < W(i), a == W(i)))
    return out


def tests(n):
    t = 0
    vs = [V(i % 7) for i in range(n)]
    for i in range(1, n):
        if vs[i - 1] < vs[i]:
            t += 1
        if not (vs[i] == vs[i - 1]):
            t += 10
        if vs[i] <= vs[i - 1]:
            t += 100
    return t


def declined(n):
    out = []
    for i in range(n):
        a = V(i)
        try:
            out.append(a < 'x')
        except TypeError as e:
            out.append(str(e))
        out.append((a == 'x', a != 'x', a == a))
    return out


def raised(n):
    out = []
    for i in range(n):
        try:
            V(i) <= (None if i % 3 == 0 else V(i))
            out.append('ok')
        except ValueError:
            tb = traceback.extract_tb(__import__('sys').exc_info()[2])
            out.append([f.name for f in tb])
    return out


class B:
    def __init__(self, v):
        self.v = v

    def __bool__(self):
        if self.v is None:
            raise KeyError('none')
        if self.v == 'int':
            return 1
        return self.v > 2


def truths(n):
    out = []
    bs = [B(i % 5) for i in range(n)]
    for b in bs:
        r = []
        if b:
            r.append('if')
        if not b:
            r.append('not')
        r.append(not b)
        r.append(bool(b))
        k = 0
        while b and k < 2:
            k += 1
        r.append(k)
        r.append((b and 'and') is b)
        out.append(r)
    return out


def bad_truths(n):
    out = []
    for i in range(n):
        b = B(None if i % 3 == 0 else ('int' if i % 3 == 1 else 5))
        try:
            out.append('yes' if b else 'no')
        except (KeyError, TypeError) as e:
            out.append((type(e).__name__, str(e)))
    return out


class P:
    def __init__(self, v):
        self.v = v

    @property
    def p(self):
        if self.v is None:
            raise AttributeError('gone')
        if self.v == 'f':
            return len
        return self.v * 2


def properties(n):
    out = []
    for i in range(n):
        o = P(None if i % 4 == 0 else ('f' if i % 4 == 1 else i))
        try:
            if i % 4 == 1:
                out.append(o.p('abc'))
            else:
                out.append(o.p)
        except AttributeError as e:
            # (name and obj: CPython's specialized load leaves them unset)
            out.append(('AttributeError', str(e)))
        out.append(getattr(o, 'p', 'dflt') if i % 4 != 1 else 'f')
        out.append(hasattr(o, 'p'))
    return out


class S:
    def __init__(self):
        self.log = []

    def __setitem__(self, k, v):
        if k == 'bad':
            raise KeyError(k)
        self.log.append(('set', k, v))
        return 'ignored'

    def __delitem__(self, k):
        self.log.append(('del', k))


def item_stores(n):
    s = S()
    out = []
    for i in range(n):
        s[i] = i * 2
        s[i:i + 2] = 'ab'
        del s[i]
        del s[:i]
        try:
            s['bad' if i % 3 == 0 else 'ok'] = i
        except KeyError as e:
            out.append(('KeyError', str(e)))
    return s.log, out


class M:
    def __init__(self, log):
        self.log = log

    def __enter__(self):
        self.log.append('enter')
        return len(self.log)

    def __exit__(self, t, v, tb):
        self.log.append(('exit', t and t.__name__))
        return t is KeyError


def _other_exit(self, t, v, tb):
    self.log.append(('other', t and t.__name__))
    return False


def managed(m, n):
    out = []
    for i in range(n):
        try:
            with m as x:
                out.append(x)
                if i % 3 == 1:
                    raise KeyError(i)
                if i % 3 == 2:
                    raise ValueError(i)
        except ValueError:
            out.append('ValueError')
    return out


def managers(n):
    log = []
    m = M(log)
    r = managed(m, n)
    M.__exit__, old = _other_exit, M.__exit__
    try:
        try:
            r2 = managed(m, 3)
        except KeyError:
            r2 = 'KeyError'
    finally:
        M.__exit__ = old
    return r, r2, log


class OnlyEq:
    def __init__(self, v):
        self.v = v

    def __eq__(self, o):
        if self.v == 'ni':
            return NotImplemented
        if self.v == 'raise':
            raise KeyError('eq')
        if self.v == 'badbool':
            return BadBool()
        if self.v == 'num':
            return o.v if isinstance(o, OnlyEq) else 0
        return isinstance(o, OnlyEq) and self.v == o.v

    __hash__ = None


class BadBool:
    def __bool__(self):
        raise ValueError('truth')


class NeSub(OnlyEq):
    def __ne__(self, o):
        return 'sub ne'


def not_equals(n):
    out = []
    vals = [OnlyEq(1), OnlyEq(2), OnlyEq('ni'), OnlyEq('num'), OnlyEq(0),
            OnlyEq('raise'), OnlyEq('badbool'), NeSub(1), 3]
    for i in range(n):
        for a in vals:
            for b in vals:
                try:
                    r = a != b
                    out.append((r, 'if' if a != b else 'else'))
                except (KeyError, ValueError) as e:
                    out.append((type(e).__name__, str(e)))
    return out


class OnlyLt:
    def __init__(self, v):
        self.v = v

    def __lt__(self, o):
        if isinstance(o, OnlyLt):
            return self.v < o.v
        return NotImplemented


class LtSub(OnlyLt):
    def __gt__(self, o):
        return 'sub gt'


def object_compares(n):
    out = []
    a = OnlyLt(1)
    vals = [a, OnlyLt(2), a, LtSub(1), 5]
    for i in range(n):
        for x in vals:
            for y in vals:
                r = []
                for f in (lambda: x < y, lambda: x > y, lambda: x <= y,
                          lambda: x >= y, lambda: x == y, lambda: x != y):
                    try:
                        r.append(f())
                    except TypeError as e:
                        r.append(str(e))
                r.append(x == y and 'eq')
                if isinstance(x, OnlyLt) and isinstance(y, OnlyLt):
                    r.append('gt' if x > y else 'not gt')
                out.append(r)
    return out


CASES = [
    ('object_compares', [(2,)], {}),
    ('not_equals', [(2,)], {}),
    ('managers', [(6,)], {}),
    ('item_stores', [(7,)], {}),
    ('properties', [(12,)], {}),
    ('truths', [(20,)], {}),
    ('bad_truths', [(9,)], {}),
    ('values', [(30,)], {}),
    ('tests', [(40,)], {}),
    ('declined', [(10,)], {}),
    ('raised', [(9,)], {}),
]
