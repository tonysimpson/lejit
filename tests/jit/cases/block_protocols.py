# with, hasattr, del and dir on instances compiled code keeps virtual or
# compact: __enter__ and __exit__ are looked up on the class and called
# with the exception, a true result suppressing it; hasattr is getattr with
# only an AttributeError giving False; del unsets the attribute, or raises
# CPython's AttributeError; dir lists the attributes and the class's names,
# or calls the class's __dir__. Anything else is CPython's own.
import sys


class Manager:
    def __init__(self, i, log, suppress=False):
        self.i = i
        self.log = log
        self.suppress = suppress

    def __enter__(self):
        self.log.append(('enter', self.i))
        return self

    def __exit__(self, tp, value, tb):
        self.log.append(('exit', self.i,
                         tp.__name__ if tp is not None else None,
                         str(value) if value is not None else None,
                         tb is not None))
        return self.suppress


class Other:
    def __init__(self, i):
        self.i = i

    def __enter__(self):
        return self.i * 2

    def __exit__(self, *args):
        return None


class ExitRaises(Manager):
    def __exit__(self, tp, value, tb):
        raise KeyError(self.i)


class NoExit:
    def __init__(self, i):
        self.i = i

    def __enter__(self):
        return self


class NoEnter:
    def __init__(self, i):
        self.i = i

    def __exit__(self, *args):
        return False


class StaticEnter:
    def __init__(self, i):
        self.i = i

    __enter__ = staticmethod(lambda: 'static')

    def __exit__(self, *args):
        return False


def with_plain(n):
    log = []
    out = []
    for i in range(n):
        with Manager(i, log) as m:
            out.append(m.i)
        with Other(i) as v:
            out.append(v)
    return out, log


def with_raising(n):
    log = []
    out = []
    for i in range(n):
        try:
            with Manager(i, log, suppress=i % 2 == 0):
                out.append(1 // (i % 3))
            out.append('after')
        except ZeroDivisionError as e:
            out.append(('caught', str(e)))
    return out, log


def with_exit_raises(n):
    log = []
    out = []
    for i in range(n):
        try:
            with ExitRaises(i, log):
                if i % 2:
                    raise ValueError(i)
        except (KeyError, ValueError) as e:
            out.append((type(e).__name__, str(e), type(e.__context__).__name__))
    return out


def with_leaving(n):
    log = []
    out = []
    for i in range(n):
        with Manager(i, log):
            if i % 3 == 0:
                continue
            if i == n - 1:
                break
        out.append(i)
    return out, log


def returns_from(i, log):
    with Manager(i, log) as m:
        return m.i + 1


def with_return(n):
    log = []
    return [returns_from(i, log) for i in range(n)], log


def with_missing(n):
    out = []
    for i in range(n):
        for make in (NoExit, NoEnter):
            try:
                with make(i):
                    out.append('body')
            except (AttributeError, TypeError) as e:
                out.append((type(e).__name__, str(e)))
    return out


def with_not_function(n):
    out = []
    for i in range(n):
        with StaticEnter(i) as v:
            out.append(v)
    return out


def with_on_instance_ignored(n):
    out = []
    log = []
    for i in range(n):
        m = Manager(i, log)
        m.__enter__ = lambda: 'instance'
        with m as v:
            out.append(v is m)
    return out, log


class Node:
    def __init__(self, i, next):
        self.i = i
        self.next = next

    def __enter__(self):
        return self.next

    def __exit__(self, tp, value, tb):
        return tp is KeyError


def with_compact(n):
    head = None
    out = []
    for i in range(n):
        head = Node(i, head)
        if head.next is not None:
            with head.next as nxt:
                out.append(nxt.i if nxt is not None else None)
                if i % 2:
                    raise KeyError(i)
    return out


class Bare:
    def __init__(self, i):
        self.i = i

    def __enter__(self):
        return self

    def __exit__(self, tp, value, tb):
        return False


def _made_real():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return 0
    return lejit._core._stats()['blocks_real']


def with_nothing_made_real(n):
    # __enter__'s body is inlined, so the manager stays virtual; counted
    # in the second loop, once the code is compiled
    out = []
    for rounds in range(2):
        before = _made_real()
        for i in range(n):
            with Bare(i) as b:
                out.append(b.i)
        made = _made_real() - before
    return out, made


class EnterRaises(Manager):
    def __enter__(self):
        self.log.append(('enter', self.i))
        if self.i % 2:
            raise KeyError(self.i)
        return self


def with_enter_raises(n):
    # an exception from __enter__ is raised before the block: its
    # __exit__ isn't called
    log = []
    out = []
    for i in range(n):
        try:
            with EnterRaises(i, log, suppress=True) as m:
                out.append(m.i)
        except KeyError as e:
            out.append(('caught', str(e)))
    return out, log


class Prop:
    def __init__(self, i):
        self.i = i

    @property
    def missing(self):
        raise AttributeError('missing')

    @property
    def bad(self):
        raise ValueError('bad')

    kind = 'class'


class Fallback:
    def __init__(self, i):
        self.i = i

    def __getattr__(self, name):
        if name == 'dynamic':
            return self.i
        raise AttributeError(name)


def hasattr_cases(n):
    out = []
    for i in range(n):
        p = Prop(i)
        if i % 2:
            p.extra = i
        out.append((hasattr(p, 'i'), hasattr(p, 'extra'), hasattr(p, 'nope'),
                    hasattr(p, 'missing'), hasattr(p, 'kind'),
                    hasattr(p, '__class__')))
        try:
            hasattr(p, 'bad')
        except ValueError as e:
            out.append(str(e))
        try:
            hasattr(p, 1)
        except TypeError as e:
            out.append(str(e))
        f = Fallback(i)
        out.append((hasattr(f, 'dynamic'), hasattr(f, 'other'),
                    hasattr(f, 'i')))
    return out


def hasattr_compact(n):
    head = None
    out = []
    for i in range(n):
        head = Node(i, head)
        nxt = head.next
        if nxt is not None:
            out.append((hasattr(nxt, 'i'), hasattr(nxt, 'gone')))
            if i % 3 == 0:
                nxt.gone = 1
    return out


class Plain:
    def __init__(self, i):
        self.a = i
        self.b = i + 1


class Logged:
    def __init__(self, i, log):
        self.i = i
        self.log = log

    def __delattr__(self, name):
        self.log.append(name)
        object.__delattr__(self, name)


def del_cases(n):
    out = []
    log = []
    for i in range(n):
        p = Plain(i)
        p.c = 3
        del p.a
        out.append((hasattr(p, 'a'), sorted(p.__dict__)))
        p.a = 5
        out.append(list(p.__dict__))
        del p.b, p.c
        out.append(list(p.__dict__.items()))
        try:
            del p.b
        except AttributeError as e:
            out.append((type(e).__name__, str(e)))
        try:
            del p.__class__
        except TypeError as e:
            out.append(str(e))
        g = Logged(i, log)
        del g.i
        out.append(hasattr(g, 'i'))
    return out, log


def del_maybe(n):
    out = []
    for i in range(n):
        p = Plain(i)
        if i % 2:
            p.c = i
        try:
            del p.c
            out.append('deleted')
        except AttributeError as e:
            out.append(str(e))
        out.append(list(p.__dict__))
    return out


def del_compact(n):
    head = None
    out = []
    for i in range(n):
        head = Node(i, head)
        nxt = head.next
        if nxt is not None:
            del nxt.i
            out.append((hasattr(nxt, 'i'), list(nxt.__dict__)))
            nxt.i = -i
            try:
                del nxt.missing
            except AttributeError as e:
                out.append(str(e))
    total = 0
    while head is not None:
        total += head.i
        head = head.next
    out.append(total)
    return out


class Listed:
    def __init__(self, i):
        self.z = i
        self.a = i

    def method(self):
        return self.a


class SubListed(Listed):
    extra = 1


class OwnDir:
    def __init__(self, i):
        self.i = i

    def __dir__(self):
        return ('b', 'a', str(self.i))


class BadDir:
    def __dir__(self):
        return 5


def dir_cases(n):
    out = []
    for i in range(n):
        p = Listed(i)
        if i % 2:
            p.m = 1
        out.append(dir(p))
        s = SubListed(i)
        del s.z
        out.append(dir(s))
        out.append(dir(OwnDir(i)))
        try:
            dir(BadDir())
        except TypeError as e:
            out.append(str(e))
    return out


def dir_locals(n):
    out = []
    for i in range(n):
        p = Listed(i)
        out.append((dir(), dir(p)))
    return out


def dir_compact(n):
    head = None
    out = []
    for i in range(n):
        head = Node(i, head)
        if head.next is not None:
            out.append(dir(head.next))
            if i % 2:
                head.next.tag = i
    return out


CASES = [
    ('with_plain', [(5,)], {}),
    ('with_raising', [(7,)], {}),
    ('with_exit_raises', [(4,)], {}),
    ('with_leaving', [(7,)], {}),
    ('with_return', [(4,)], {}),
    ('with_missing', [(3,)], {}),
    ('with_not_function', [(3,)], {}),
    ('with_on_instance_ignored', [(3,)], {}),
    ('with_compact', [(8,)], {}),
    ('with_nothing_made_real', [(50,)],
     {'checked': 'reads lejit._core._stats'}),
    ('with_enter_raises', [(5,)], {}),
    ('hasattr_cases', [(4,)], {}),
    ('hasattr_compact', [(8,)], {}),
    ('del_cases', [(4,)], {}),
    ('del_maybe', [(4,)], {}),
    ('del_compact', [(8,)], {}),
    ('dir_cases', [(4,)], {}),
    ('dir_compact', [(6,)], {}),
    ('dir_locals', [(2,)], {'interpreted': 'dir() reads the frame'}),
]
