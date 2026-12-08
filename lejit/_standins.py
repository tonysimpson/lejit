"""Builtins written in Python, compiled in their place (_internal.standin).
Each does what CPython's C does, in the same order: iterating its argument
once and calling into Python as the C does. A call with the wrong arguments
calls the builtin, for CPython's own error."""
import builtins
import operator

from . import _core


def _forward(name):
    """A builtin's method the standin doesn't define: the object is made
    real, and the builtin's object's method called."""
    def method(self, *args, **kwargs):
        return getattr(_core._real(self), name)(*args, **kwargs)
    method.__name__ = name
    return method


from ._internal import standin  # noqa: E402

_map, _filter, _zip, _enumerate = (
    builtins.map, builtins.filter, builtins.zip, builtins.enumerate)
_min, _max, _any, _all = builtins.min, builtins.max, builtins.any, builtins.all
_real_over = _core._real_over
_index = operator.index
_NONE = object()


# The rare paths are functions of their own, so that the common one, which
# compiled code inlines, has no comprehension or call with *args (either
# keeps a function from being inlined where comprehensions are functions).
# A call the standin can't take calls the builtin, for CPython's error.

def _builtin(f, args, kwargs):
    return f(*args, **kwargs)


def _iters(args):
    return tuple([iter(i) for i in args])


def _map_call(func, iters):
    return func(*[next(i) for i in iters])


def _zip_next(iters):
    if not iters:
        raise StopIteration
    return tuple([next(i) for i in iters])


@standin(builtins.map)
class map:
    def __init__(self, *args):
        if len(args) == 2:
            self.func = args[0]
            self.iters = (iter(args[1]),)
        else:
            if len(args) < 2:
                _builtin(_map, args, {})
            iters = _iters(args[1:])
            self.func = args[0]
            self.iters = iters

    def __iter__(self):
        return self

    def __next__(self):
        iters = self.iters
        if len(iters) == 1:
            return self.func(next(iters[0]))
        return _map_call(self.func, iters)

    def __real__(self):
        return _real_over(_map, self.func, self.iters)


@standin(builtins.filter)
class filter:
    def __init__(self, *args):
        if len(args) != 2:
            _builtin(_filter, args, {})
        self.func = args[0]
        self.it = iter(args[1])

    def __iter__(self):
        return self

    def __next__(self):
        f = self.func
        it = self.it
        if f is None or f is bool:
            while True:
                x = next(it)
                if x:
                    return x
        while True:
            x = next(it)
            if f(x):
                return x

    def __real__(self):
        return _real_over(_filter, self.func, (self.it,))


@standin(builtins.zip)
class zip:
    def __init__(self, *args):
        if len(args) == 2:
            self.iters = (iter(args[0]), iter(args[1]))
        else:
            self.iters = _iters(args)

    def __iter__(self):
        return self

    def __next__(self):
        iters = self.iters
        if len(iters) == 2:
            return (next(iters[0]), next(iters[1]))
        return _zip_next(iters)

    def __real__(self):
        return _real_over(_zip, None, self.iters)


def _enumerate_start(args):
    if len(args) != 2:
        _builtin(_enumerate, args, {})
    # enum_new: the start as an exact int, before the iterator is taken
    return int.__index__(_index(args[1]))


@standin(builtins.enumerate)
class enumerate:
    def __init__(self, *args):
        if len(args) == 1:
            self.n = 0
            self.it = iter(args[0])
        else:
            n = _enumerate_start(args)
            self.n = n
            self.it = iter(args[0])

    def __iter__(self):
        return self

    def __next__(self):
        n = self.n
        x = next(self.it)
        self.n = n + 1
        return (n, x)

    def __real__(self):
        return _real_over(_enumerate, self.n, (self.it,))


def _max_items(args):
    # bltinmodule.c min_max: one iterable, or the arguments; each item
    # compared with the best, the first of equals kept
    if not args:
        return _builtin(_max, args, {})
    best = _NONE
    for x in (args[0] if len(args) == 1 else args):
        if best is _NONE or x > best:
            best = x
    if best is _NONE:
        return _builtin(_max, ((),), {})
    return best


def _min_items(args):
    if not args:
        return _builtin(_min, args, {})
    best = _NONE
    for x in (args[0] if len(args) == 1 else args):
        if best is _NONE or x < best:
            best = x
    if best is _NONE:
        return _builtin(_min, ((),), {})
    return best


@standin(builtins.max)
def max(*args):
    if len(args) == 2:
        a = args[0]
        b = args[1]
        return b if b > a else a
    return _max_items(args)


@standin(builtins.min)
def min(*args):
    if len(args) == 2:
        a = args[0]
        b = args[1]
        return b if b < a else a
    return _min_items(args)


@standin(builtins.any)
def any(*args):
    if len(args) != 1:
        return _builtin(_any, args, {})
    for x in args[0]:
        if x:
            return True
    return False


@standin(builtins.all)
def all(*args):
    if len(args) != 1:
        return _builtin(_all, args, {})
    for x in args[0]:
        if not x:
            return False
    return True
