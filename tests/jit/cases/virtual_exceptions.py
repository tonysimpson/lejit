# Exceptions raised and caught in compiled code, kept virtual where
# nothing looks at them: every way one can be looked at must find what
# CPython makes (type, args, context, cause, traceback, the handled
# exception), whenever it is looked at.
import sys
import traceback

exc_info = sys.exc_info


class Plain(Exception):
    pass


class WithInit(Exception):
    def __init__(self, a):
        Exception.__init__(self, a * 2)


def tb_lines(tb):
    out = []
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
        tb = tb.tb_next
    return out


def describe(e):
    return (type(e).__name__, e.args, type(e.__context__).__name__,
            type(e.__cause__).__name__, e.__suppress_context__,
            tb_lines(e.__traceback__))


def caught_unseen(n):
    c = 0
    for i in range(n):
        try:
            raise KeyError(i)
        except KeyError:
            c += 1
    return c, exc_info()


def caught_as(n):
    out = []
    for i in range(n):
        try:
            raise KeyError(i, 'x')
        except KeyError as e:
            out.append(describe(e))
    return out


def caught_class(n):
    out = []
    for i in range(n):
        try:
            if i % 2:
                raise ValueError
            raise Plain
        except (ValueError, Plain) as e:
            out.append(describe(e))
    return out


def caught_with_init(n):
    out = []
    for i in range(n):
        try:
            raise WithInit(i)
        except WithInit as e:
            out.append(describe(e))
    return out


def handled_info(n):
    out = []
    for i in range(n):
        try:
            raise IndexError(i)
        except IndexError:
            t, v, tb = exc_info()
            out.append((t.__name__, v.args, tb_lines(tb)))
    return out, exc_info()


def look(where):
    t, v, tb = sys.exc_info()
    return where, t and t.__name__, v and v.args


def handled_in_callee(n):
    out = []
    for i in range(n):
        try:
            raise LookupError(i)
        except LookupError:
            out.append(look('in'))
        out.append(look('after'))
    return out


def raiser(i):
    if i >= 0:
        raise KeyError(i)
    return i


def raised_in_callee(n):
    out = []
    for i in range(n):
        try:
            raiser(i)
        except KeyError as e:
            out.append(describe(e))
    return out


def chained(n):
    out = []
    for i in range(n):
        try:
            try:
                raise KeyError(i)
            except KeyError:
                raise ValueError(i + 1)
        except ValueError as e:
            out.append((describe(e), describe(e.__context__)))
    return out


def lookup_default(name):
    try:
        return {'a': 1}[name]
    except KeyError:
        raise AttributeError(name) from None


def from_none(n):
    out = []
    for i in range(n):
        try:
            lookup_default('b' if i % 2 else 'a')
            out.append('found')
        except AttributeError as e:
            out.append((describe(e), describe(e.__context__)))
    return out


def from_virtual(n):
    out = []
    for i in range(n):
        try:
            raise KeyError(i) from ValueError(i)
        except KeyError as e:
            out.append((describe(e), describe(e.__cause__)))
    return out


def bare_reraise(i):
    try:
        raise KeyError(i)
    except KeyError:
        raise


def reraised(n):
    out = []
    for i in range(n):
        try:
            bare_reraise(i)
        except KeyError as e:
            out.append(describe(e))
    return out


def no_match_inner(i):
    try:
        raise KeyError(i)
    except ValueError:
        return 'wrong'


def no_match(n):
    out = []
    for i in range(n):
        try:
            no_match_inner(i)
        except KeyError as e:
            out.append(describe(e))
    return out


def finally_virtual(n):
    out = []
    for i in range(n):
        try:
            try:
                raise KeyError(i)
            finally:
                out.append(exc_info()[0])
        except KeyError as e:
            out.append(describe(e))
    return out


class Suppress:
    def __enter__(self):
        return self

    def __exit__(self, kind, value, tb):
        return kind is KeyError


class Records:
    def __init__(self):
        self.seen = []

    def __enter__(self):
        return self

    def __exit__(self, kind, value, tb):
        self.seen.append((kind and kind.__name__,
                          value and describe(value)))
        return True


def with_suppress(n):
    c = 0
    for i in range(n):
        with Suppress():
            if i % 2:
                raise KeyError(i)
            c += 1
    return c, exc_info()


def with_records(n):
    r = Records()
    for i in range(n):
        with r:
            if i % 2:
                raise KeyError(i)
    return r.seen


def real_in_handler(n):
    out = []
    for i in range(n):
        try:
            try:
                raise KeyError(i)
            except KeyError:
                [][i]
        except IndexError as e:
            out.append((describe(e)[:4], describe(e.__context__)))
    return out


def loop_in_handler(n):
    out = []
    for i in range(n):
        try:
            raise KeyError(i)
        except KeyError:
            for j in range(2):
                out.append(exc_info()[1].args)
    return out


def gen_handler(n):
    try:
        raise KeyError(n)
    except KeyError:
        yield 1
        yield exc_info()[1].args


def yield_in_handler(n):
    out = []
    for i in range(n):
        for v in gen_handler(i):
            out.append((v, exc_info()))
    return out


def made_not_raised(n):
    out = []
    for i in range(n):
        e = KeyError(i)
        out.append((repr(e), e.__context__, e.__traceback__))
    return out


def raise_twice(n):
    out = []
    e = KeyError(n)
    for i in range(2):
        try:
            raise e
        except KeyError as x:
            out.append(describe(x))
    return out


def return_in_handler(i):
    try:
        raise KeyError(i)
    except KeyError:
        return i


def after_return(n):
    out = []
    for i in range(n):
        out.append((return_in_handler(i), exc_info()))
    return out


def escapes(n):
    out = []
    for i in range(n):
        try:
            try:
                raise KeyError(i)
            except ValueError:
                pass
        except KeyError:
            out.append(traceback.format_exc().splitlines()[-1])
    return out


def nested_virtual(n):
    out = []
    for i in range(n):
        try:
            raise KeyError(i)
        except KeyError:
            try:
                raise ValueError(i)
            except ValueError:
                out.append(look('inner'))
            out.append(look('outer'))
    return out


def tracer_events(n):
    events = []

    def tracer(frame, event, arg):
        if frame.f_code.co_name == 'raiser':
            events.append((event, arg[0].__name__ if event == 'exception'
                           else None))
        return tracer
    out = []
    sys.settrace(tracer)
    try:
        for i in range(n):
            try:
                raiser(i)
            except KeyError:
                out.append(i)
    finally:
        sys.settrace(None)
    return out, events


# misses in C: KeyError, IndexError

def dict_miss(n):
    out = []
    d = {'a': 1, 2: 'b'}
    for i in range(n):
        for k in ('a', 'zz' + str(i), 2, i + 10):
            try:
                out.append(d[k])
            except KeyError:
                out.append(('miss', exc_info()[0]))
    return out


def dict_miss_as(n):
    out = []
    d = {}
    for i in range(n):
        d['k%d' % i] = i
        for k in ('k0', 'k%d' % (i + 1), i, (i, 'x')):
            try:
                out.append(d[k])
            except KeyError as e:
                out.append((describe(e), str(e)))
    return out


def dict_miss_chained(n):
    out = []
    d = {'a': 1}
    for i in range(n):
        try:
            try:
                d['b']
            except KeyError:
                d[i]
        except KeyError as e:
            out.append((describe(e), describe(e.__context__)))
    return out


def dict_miss_unseen(n):
    d = {i: i for i in range(10)}
    c = 0
    for i in range(n):
        try:
            c += d[i]
        except KeyError:
            c -= 1
    return c, exc_info()


def index_misses(n):
    out = []
    lst = [1, 2, 3]
    tup = (1, 2, 3)
    s = 'abc'
    for i in range(n):
        for seq in (lst, tup, s):
            for j in (1, -1, 3 + i, -4 - i):
                try:
                    out.append(seq[j])
                except IndexError as e:
                    out.append(describe(e))
                except Exception as e:
                    out.append(('other', describe(e)))
    return out


def index_unseen(n):
    lst = list(range(10))
    c = 0
    for i in range(n):
        try:
            c += lst[i]
        except IndexError:
            c -= 1
    return c, exc_info()


def miss_escapes_callee(d, k):
    return d[k]


def miss_escapes(n):
    out = []
    for i in range(n):
        try:
            miss_escapes_callee({}, i)
        except LookupError as e:
            out.append(describe(e))
    return out


def miss_finally(n):
    out = []
    d = {}
    for i in range(n):
        try:
            try:
                d[i]
            finally:
                d[i] = 'set'
        except KeyError as e:
            out.append((describe(e), d[i]))
    return out


# hasattr and getattr with a default: a __getattr__ hook's AttributeError
# is "absent", never looked at

class Lazy:
    def __init__(self):
        self.real = 1

    def __getattr__(self, name):
        if name.startswith('v'):
            return name * 2
        if name == 'boom':
            raise KeyError(name)
        if name == 'sub':
            raise SubAttrError(name)
        raise AttributeError(name)


class SubAttrError(AttributeError):
    pass


class Slotted:
    __slots__ = ('a',)


def hasattr_hook(n):
    out = []
    o = Lazy()
    for i in range(n):
        out.append((hasattr(o, 'real'), hasattr(o, 'vx'), hasattr(o, 'nope'),
                    hasattr(o, 'sub'), exc_info()))
    return out


def getattr_default_hook(n):
    out = []
    o = Lazy()
    d = object()
    for i in range(n):
        out.append((getattr(o, 'real', 0), getattr(o, 'vy', 0),
                    getattr(o, 'nope', i), getattr(o, 'sub', None) is None,
                    getattr(o, 'nope', d) is d, exc_info()))
    return out


def hasattr_hook_raises(n):
    out = []
    o = Lazy()
    for i in range(n):
        for f in (lambda: hasattr(o, 'boom'),
                  lambda: getattr(o, 'boom', 1)):
            try:
                out.append(f())
            except KeyError as e:
                out.append(describe(e))
    return out


def hasattr_in_handler(n):
    out = []
    o = Lazy()
    for i in range(n):
        try:
            raise ValueError(i)
        except ValueError:
            out.append((hasattr(o, 'nope'), getattr(o, 'nope', 5),
                        exc_info()[0]))
            try:
                o.nope
            except AttributeError as e:
                out.append(describe(e)[:4])
    return out


def hasattr_any(n):
    out = []
    s = Slotted()
    for i in range(n):
        if i % 2:
            s.a = i
        else:
            try:
                del s.a
            except AttributeError:
                pass
        for o in (s, 1, 'x', [], None, Lazy, Lazy()):
            out.append((hasattr(o, 'a'), getattr(o, 'a', 'd'),
                        hasattr(o, 'real'), getattr(o, '__len__', 0) != 0))
    return out


class Property:
    @property
    def p(self):
        raise AttributeError('inside')

    @property
    def q(self):
        raise ValueError('q')


def getattr_property(n):
    out = []
    o = Property()
    for i in range(n):
        out.append((hasattr(o, 'p'), getattr(o, 'p', 'd')))
        try:
            hasattr(o, 'q')
        except ValueError as e:
            out.append(describe(e))
    return out


# a missing attribute of an instance

class NoAttr:
    def __init__(self):
        self.here = 1


class NoAttrLongNameXxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx:
    pass


def attr_details(e):
    return (describe(e), str(e), getattr(e, 'name', 'none'),
            getattr(e, 'obj', 'none') is not 'none')


def attr_miss_as(n):
    out = []
    objs = [NoAttr(), NoAttrLongNameXxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx(),
            Slotted()]
    for i in range(n):
        for o in objs:
            try:
                out.append(o.missing)
            except AttributeError as e:
                out.append(attr_details(e))
                out.append(e.obj is o if hasattr(e, 'obj') else None)
    return out


def attr_miss_unseen(n):
    o = NoAttr()
    c = 0
    for i in range(n):
        try:
            c += o.missing
        except AttributeError:
            c -= 1
        c += o.here
    return c, exc_info()


def attr_miss_callee(o):
    return o.missing


def attr_miss_escapes(n):
    out = []
    o = NoAttr()
    for i in range(n):
        try:
            attr_miss_callee(o)
        except AttributeError as e:
            out.append(attr_details(e))
    return out


def attr_miss_chained(n):
    out = []
    o = NoAttr()
    for i in range(n):
        try:
            try:
                o.missing
            except AttributeError:
                {}[i]
        except KeyError as e:
            out.append((describe(e), attr_details(e.__context__)))
    return out


# a finaliser run by a free in a handler sees the handled exception

class Fin:
    def __init__(self, out):
        self.out = out

    def __del__(self):
        self.out.append(exc_info()[0])


def finaliser_in_handler(n):
    out = []
    for i in range(n):
        x = Fin(out)
        try:
            raise KeyError(i)
        except KeyError:
            x = None
        y = [Fin(out)]
        try:
            raise ValueError(i)
        except ValueError:
            del y
        out.append('after')
    return out


CASES = [
    ('caught_unseen', [(5,)], {}),
    ('caught_as', [(3,)], {}),
    ('caught_class', [(4,)], {}),
    ('caught_with_init', [(3,)], {}),
    ('handled_info', [(3,)], {}),
    ('handled_in_callee', [(3,)], {}),
    ('raised_in_callee', [(3,)], {}),
    ('chained', [(3,)], {}),
    ('from_none', [(4,)], {}),
    ('from_virtual', [(3,)], {}),
    ('reraised', [(3,)], {}),
    ('no_match', [(3,)], {}),
    ('finally_virtual', [(3,)], {}),
    ('with_suppress', [(5,)], {}),
    ('with_records', [(4,)], {}),
    ('real_in_handler', [(3,)], {}),
    ('loop_in_handler', [(3,)], {}),
    ('yield_in_handler', [(3,)], {}),
    ('made_not_raised', [(3,)], {}),
    ('raise_twice', [(3,)], {}),
    ('after_return', [(3,)], {}),
    ('escapes', [(3,)], {}),
    ('nested_virtual', [(3,)], {}),
    ('tracer_events', [(3,)], {}),
    ('dict_miss', [(3,)], {}),
    ('dict_miss_as', [(3,)], {}),
    ('dict_miss_chained', [(3,)], {}),
    ('dict_miss_unseen', [(20,)], {}),
    ('index_misses', [(3,)], {}),
    ('index_unseen', [(20,)], {}),
    ('miss_escapes', [(3,)], {}),
    ('miss_finally', [(3,)], {}),
    ('hasattr_hook', [(3,)], {}),
    ('getattr_default_hook', [(3,)], {}),
    ('hasattr_hook_raises', [(3,)], {}),
    ('hasattr_in_handler', [(3,)], {}),
    ('hasattr_any', [(4,)], {}),
    ('getattr_property', [(3,)], {}),
    ('attr_miss_as', [(3,)], {}),
    ('attr_miss_unseen', [(20,)], {}),
    ('attr_miss_escapes', [(3,)], {}),
    ('attr_miss_chained', [(3,)], {}),
    ('finaliser_in_handler', [(3,)], {}),
]
