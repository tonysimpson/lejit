# Small bodies with try/except, try/finally and with inlined into their
# compiled callers: an exception raised in the body, or in what it calls,
# is caught by the body's own handlers, else goes on to the caller's.
# Results, tracebacks, frame lines, sys.exc_info(), __context__ and
# __cause__ must be CPython's.
import sys
import traceback

import lejit
from not_inlined import not_inlined

DEFAULTS = {'timeout': 30, 'retries': 3}


def lines_of(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name,
                    tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno))
        tb = tb.tb_next
    return out


def described(e):
    return (type(e).__name__, str(e), lines_of(e),
            type(e.__context__).__name__, type(e.__cause__).__name__,
            e.__suppress_context__)


def get_or(d, k):
    try:
        return d[k]
    except KeyError:
        return -1


def caught_inside(n):
    d = {1: 'one', 3: 'three'}
    return [get_or(d, k) for k in range(n)]


def get_index(d, k):
    try:
        return d[k]
    except IndexError:
        return -1


def not_caught(n):
    out = []
    d = {0: 'zero'}
    for k in range(n):
        try:
            out.append(get_index(d, k))
        except KeyError as e:
            out.append(described(e))
    return out


def get_reraised(d, k):
    try:
        return d[k]
    except KeyError:
        raise


def reraised(n):
    out = []
    for k in range(n):
        try:
            out.append(get_reraised({0: 1}, k))
        except KeyError as e:
            out.append(described(e))
    return out


def default(name):
    try:
        return DEFAULTS[name]
    except KeyError:
        raise AttributeError(name) from None


def raise_from_none(n):
    out = []
    for name in ['timeout', 'verbose', 'retries', 'x'][:n]:
        try:
            out.append(default(name))
        except AttributeError as e:
            out.append(described(e))
    return out


def converted(s):
    try:
        return int(s)
    except ValueError as e:
        raise LookupError(s) from e


def raise_from(n):
    out = []
    for s in ['1', 'x', '22', ''][:n]:
        try:
            out.append(converted(s))
        except LookupError as e:
            out.append(described(e) + (lines_of(e.__cause__),))
    return out


def replaced(k):
    try:
        return 10 // k
    except ZeroDivisionError:
        raise ValueError(k)


def context_kept(n):
    out = []
    for k in range(n):
        try:
            out.append(replaced(k & 1))
        except ValueError as e:
            out.append(described(e) + (lines_of(e.__context__),))
    return out


def safe_total(xs):
    t = 0
    for x in xs:
        try:
            t += 10 // x
        except ZeroDivisionError:
            t -= 1
    return t


def in_a_loop(n):
    return [safe_total([k, k - 1, 2, 0]) for k in range(n)]


def fails(k):
    return 10 // k


def inner_catches(k):
    try:
        return fails(k)
    except ZeroDivisionError:
        return 'inner'


def outer_catches(k):
    try:
        return inner_raises(k)
    except ZeroDivisionError as e:
        return 'outer', lines_of(e)


def inner_raises(k):
    try:
        return fails(k)
    except KeyError:
        return 'never'


@not_inlined
def compiled_fails(k):
    return 10 // k


def catches_compiled(k):
    try:
        return compiled_fails(k)
    except ZeroDivisionError as e:
        return lines_of(e)


def passes_compiled(k):
    try:
        return compiled_fails(k)
    except KeyError:
        return 'never'


def compiled_callee(n):
    out = []
    for k in range(n):
        out.append(catches_compiled(k & 1))
        try:
            out.append(passes_compiled(k & 1))
        except ZeroDivisionError as e:
            out.append(lines_of(e))
    return out


def outer_of_inner(k):
    try:
        return inner_catches(k)
    except ZeroDivisionError:
        return 'outer'


def two_deep(n):
    return [(outer_catches(k & 1), outer_of_inner(k & 1)) for k in range(n)]


def handled_info(k):
    try:
        return 10 // k
    except ZeroDivisionError:
        return sys.exc_info()


def info_seen(info):
    if not isinstance(info, tuple):
        return info
    t, v, tb = info
    return (t.__name__, str(v), type(v.__context__).__name__,
            tb.tb_lineno - tb.tb_frame.f_code.co_firstlineno)


def exc_info_inside(n):
    out = []
    for k in range(n):
        out.append(info_seen(handled_info(k & 1)))
        # the caller's own handled exception is the context, and is back
        # after the call
        try:
            raise KeyError(k)
        except KeyError:
            out.append((info_seen(handled_info(0)),
                        type(sys.exc_info()[1]).__name__))
        out.append(sys.exc_info())
    return out


def with_finally(k, log):
    try:
        log.append('try')
        return 10 // k
    finally:
        log.append('finally')


def finally_runs(n):
    out = []
    for k in range(n):
        log = []
        try:
            out.append(with_finally(k & 1, log))
        except ZeroDivisionError as e:
            out.append(lines_of(e))
        out.append(log)
    return out


def finally_returns(k):
    try:
        return 10 // k
    finally:
        return 'finally'  # noqa: B012


def return_in_finally(n):
    return [finally_returns(k & 1) for k in range(n)]


class Suppress:
    def __init__(self, log):
        self.log = log

    def __enter__(self):
        self.log.append('enter')
        return self

    def __exit__(self, t, v, tb):
        self.log.append(('exit', t and t.__name__))
        return True


class Passes(Suppress):
    def __exit__(self, t, v, tb):
        self.log.append(('exit', t and t.__name__))
        return False


def with_suppress(k, log):
    with Suppress(log):
        log.append(10 // k)
    return 'after'


def with_passes(k, log):
    with Passes(log):
        log.append(10 // k)
    return 'after'


def withs(n):
    out = []
    for k in range(n):
        log = []
        out.append(with_suppress(k & 1, log))
        try:
            out.append(with_passes(k & 1, log))
        except ZeroDivisionError as e:
            out.append(lines_of(e))
        out.append(log)
    return out


def extracted():
    return [(f.name, f.lineno) for f in traceback.extract_tb(sys.exc_info()[2])]


def tb_printed(k):
    try:
        return 10 // k
    except ZeroDivisionError:
        return extracted()


def stack_names():
    return [(f.name, f.lineno) for f in traceback.extract_stack()][-4:]


def stack_seen(k):
    try:
        return 10 // k
    except ZeroDivisionError:
        return stack_names()


def where():
    f = sys._getframe(1)
    b = f.f_back
    return (f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
            b.f_code.co_name, b.f_lineno - b.f_code.co_firstlineno)


def frame_in_handler(k):
    try:
        return 10 // k
    except ZeroDivisionError:
        return where()


def frame_in_try(k):
    try:
        return where(), 10 // k
    except ZeroDivisionError:
        return 'caught'


def caught_frame(e):
    f = e.__traceback__.tb_frame
    return (f.f_code.co_name, f.f_lineno - f.f_code.co_firstlineno,
            sorted(f.f_locals.items()))


def caught_frame_locals(k):
    x = k * 2
    try:
        return 10 // k
    except ZeroDivisionError as e:
        return caught_frame(e), x


def frames_inside(n):
    out = []
    for k in range(n):
        out.append((tb_printed(k & 1), stack_seen(k & 1),
                    frame_in_handler(k & 1), frame_in_try(k & 1),
                    caught_frame_locals(k & 1)))
    return out


def inlinable(n):
    # calls of these are inlined
    return [lejit._core._inlinable(f.__code__) for f in
            (get_or, get_index, get_reraised, default, converted, replaced,
             safe_total, inner_catches, inner_raises, catches_compiled,
             passes_compiled, handled_info,
             with_finally, finally_returns, with_suppress, with_passes,
             tb_printed, stack_seen, frame_in_handler, frame_in_try,
             caught_frame_locals)]


def get_or_else(d, k):
    try:
        return d[k]
    except KeyError:
        return -1


def site_inlined(n):
    # inlined: its code has no entry point of its own
    d = {1: 'one'}
    out = [get_or_else(d, k) for k in range(n)]
    return out, lejit._core._code_info(get_or_else.__code__)


CASES = [
    ('caught_inside', [(5,)], {}),
    ('not_caught', [(4,)], {}),
    ('reraised', [(4,)], {}),
    ('raise_from_none', [(4,)], {}),
    ('raise_from', [(4,)], {}),
    ('context_kept', [(4,)], {}),
    ('in_a_loop', [(5,)], {}),
    ('two_deep', [(4,)], {}),
    ('compiled_callee', [(4,)], {}),
    ('exc_info_inside', [(4,)], {}),
    ('finally_runs', [(4,)], {}),
    ('return_in_finally', [(4,)], {}),
    ('withs', [(4,)], {}),
    ('frames_inside', [(4,)], {}),
    ('inlinable', [(1,)], {'checked': 'reads what LeJIT inlines',
                           'expected': [[True] * 21]}),
    ('site_inlined', [(4,)], {'checked': 'reads what LeJIT inlines',
                              'expected': [(['one' if k == 1 else -1
                                             for k in range(4)],
                                            'no entry point')]}),
]
