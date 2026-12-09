# A frame object that outlives its call gives the line of the return the
# call ended on, as CPython's does, not that of the last call it made:
# called from compiled code (kept or inlined), and called from C (map),
# frameless or on a real frame (one with a cell).
import sys


def _held():
    return sys._getframe(1)


def _nothing():
    pass


def _one_return(a):
    f = _held()
    _nothing()
    return f


def _two_returns(a):
    f = _held()
    if a:
        _nothing()
        return f
    _nothing()
    return f


def _in_finally(a):
    f = _held()
    try:
        _nothing()
        return f
    finally:
        a += 1


def _in_with(a):
    class Ctx:
        def __enter__(self):
            return self

        def __exit__(self, *exc):
            return False

    f = _held()
    with Ctx():
        _nothing()
        return f


def _caught(a):
    f = _held()
    try:
        raise ValueError(a)
    except ValueError:
        _nothing()
    return f


def _with_cell(a):
    f = _held()
    if a:
        _nothing()
        return f
    _nothing()
    return (lambda: a) and f


FUNCTIONS = (_one_return, _two_returns, _in_finally, _in_with, _caught,
             _with_cell)


def lines_after_return(a):
    out = []
    for fn in FUNCTIONS:
        f = fn(a)
        out.append(f.f_lineno - fn.__code__.co_firstlineno)
    return out


def lines_after_return_from_c(a):
    return [f.f_lineno - fn.__code__.co_firstlineno
            for fn in FUNCTIONS for f in map(fn, (a,))]


def _from_held(f):
    return f.f_lineno


def line_seen_by_callee(a):
    f = sys._getframe()
    _nothing()
    first = _from_held(f) - f.f_code.co_firstlineno
    _nothing()
    second = _from_held(f) - f.f_code.co_firstlineno
    return first, second


INLINED_SNAPSHOT_WHY = (
    'A frame of an inlined function is a fresh snapshot for each '
    'request, not updated once it returns (accepted, Tony 9 Dec 2026)')

CASES = [
    ('lines_after_return', "[(0,), (1,)]", {'xfail': INLINED_SNAPSHOT_WHY}),
    ('lines_after_return_from_c', "[(0,), (1,)]",
     {'xfail': INLINED_SNAPSHOT_WHY}),
    ('line_seen_by_callee', "[(0,)]", {}),
]
