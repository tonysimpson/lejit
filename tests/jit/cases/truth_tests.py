# Truth tests (if, not, bool(), while, and, or) of an instance whose class
# defines __bool__ or __len__ in Python: the method is called as compiled
# code and its result checked as typeobject.c's slot_nb_bool and
# slot_sq_length check it, with CPython's exceptions and messages.
import traceback


def attempt(f, *args):
    try:
        return f(*args)
    except Exception as e:
        return type(e).__name__, str(e)


class Flag:
    def __init__(self, v):
        self.v = v

    def __bool__(self):
        return self.v


class Sized:
    def __init__(self, n):
        self.n = n

    def __len__(self):
        return self.n


class Neither:
    def __init__(self, n):
        self.n = n


def every_test(o):
    out = []
    out.append(1 if o else 0)
    out.append(not o)
    out.append(bool(o))
    n = 0
    while o:
        n += 1
        if n > 2:
            break
    out.append(n)
    out.append(o and 5)
    out.append(o or 6)
    return [x if x is not o else 'o' for x in out]


def fresh_flags(n):
    total = 0
    for i in range(n):
        x = Flag(i % 3 == 0)
        if x:
            total += 1
        if not x:
            total += 10
        total += bool(x)
    return total


def fresh_sized(n):
    total = 0
    for i in range(n):
        x = Sized(i % 2)
        if x:
            total += 1
        total += bool(x) + (not x)
    return total


def fresh_neither(n):
    total = 0
    for i in range(n):
        x = Neither(i)
        if x:
            total += 1
        total += bool(x)
    return total


def bool_results():
    return [attempt(every_test, Flag(v)) for v in (True, False)]


class IntSub(int):
    pass


class Index:
    def __init__(self, n):
        self.n = n

    def __index__(self):
        return self.n


def wrong_bool_results():
    out = []
    for v in (1, 0, None, 'x', 1.0, IntSub(1), []):
        o = Flag(v)
        out.append((attempt(bool, o), attempt(lambda: not o),
                    attempt(lambda: 1 if o else 0)))
    return out


def len_results():
    out = []
    for v in (0, 3, -1, -2**70, 2**63, 2**100, True, IntSub(4), Index(2),
              Index(-2), 'x', 2.0, None):
        o = Sized(v)
        out.append((attempt(bool, o), attempt(lambda: not o),
                    attempt(lambda: 1 if o else 0)))
    return out


def neither_results():
    return attempt(every_test, Neither(0))


class Raises:
    def __bool__(self):
        raise KeyError('inside')


class LenRaises:
    def __len__(self):
        raise KeyError('inside len')


def raised_tracebacks():
    out = []
    for o in (Raises(), LenRaises()):
        try:
            if o:
                pass
        except KeyError as e:
            tb = traceback.extract_tb(e.__traceback__)
            out.append((str(e), [(f.name, f.line) for f in tb]))
    return out


def wrong_type_traceback():
    try:
        not Flag(1)
    except TypeError as e:
        tb = traceback.extract_tb(e.__traceback__)
        return str(e), [(f.name, f.line) for f in tb]


class BoolNone:
    __bool__ = None

    def __len__(self):
        return 1


def bool_is_none():
    o = BoolNone()
    return (attempt(bool, o), attempt(lambda: not o),
            attempt(lambda: 1 if o else 0))


class NotFunction:
    __bool__ = staticmethod(lambda: False)


def not_a_function():
    return attempt(every_test, NotFunction())


class Both:
    def __bool__(self):
        return False

    def __len__(self):
        return 5


def bool_before_len():
    return every_test(Both())


def replaced_mid_loop(n):
    class Changing:
        def __bool__(self):
            return True

    out = []
    for i in range(n):
        if i == n // 2:
            Changing.__bool__ = lambda self: False
        out.append(bool(Changing()))
    return out


def deleted_bool():
    class Lost:
        def __bool__(self):
            return False

        def __len__(self):
            return 2

    first = bool(Lost())
    del Lost.__bool__
    return first, bool(Lost()), not Lost()


class Base:
    def __bool__(self):
        return False


class Sub(Base):
    pass


class SubOwn(Base):
    def __bool__(self):
        return not super().__bool__()


def subclasses():
    return [bool(o) for o in (Base(), Sub(), SubOwn(), Base(), [1])]


CASES = [
    ('fresh_flags', [(300,)], {}),
    ('fresh_sized', [(300,)], {}),
    ('fresh_neither', [(300,)], {}),
    ('bool_results', [()], {}),
    ('wrong_bool_results', [()], {}),
    ('len_results', [()], {}),
    ('neither_results', [()], {}),
    ('raised_tracebacks', [()], {}),
    ('wrong_type_traceback', [()], {}),
    ('bool_is_none', [()], {}),
    ('not_a_function', [()], {}),
    ('bool_before_len', [()], {}),
    ('replaced_mid_loop', [(10,)], {}),
    ('deleted_bool', [()], {}),
    ('subclasses', [()], {}),
]
