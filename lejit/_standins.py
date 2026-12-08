"""Builtins written in Python, compiled in their place (_internal.standin).
Each does what CPython's C does, in the same order: iterating its argument
once and calling into Python as the C does. A call with the wrong arguments
calls the builtin, for CPython's own error."""
import builtins

from . import _core


def _forward(name):
    """A builtin's method the standin doesn't define: the object is made
    real, and the builtin's object's method called."""
    def method(self, *args, **kwargs):
        return getattr(_core._real(self), name)(*args, **kwargs)
    method.__name__ = name
    return method


from ._internal import standin  # noqa: E402

_map, _filter, _real_over = builtins.map, builtins.filter, _core._real_over


@standin(builtins.map)
class map:
    def __init__(self, *args):
        if len(args) < 2:
            _map(*args)  # CPython's error
        self.func = args[0]
        if len(args) == 2:
            self.iters = (iter(args[1]),)
        else:
            self.iters = tuple([iter(i) for i in args[1:]])

    def __iter__(self):
        return self

    def __next__(self):
        iters = self.iters
        if len(iters) == 1:
            return self.func(next(iters[0]))
        return self.func(*[next(i) for i in iters])

    def __real__(self):
        return _real_over(_map, self.func, self.iters)


@standin(builtins.filter)
class filter:
    def __init__(self, *args):
        if len(args) != 2:
            _filter(*args)  # CPython's error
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
