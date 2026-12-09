"""Builtins written in Python, compiled in their place (_internal.standin).

Each does what CPython's C does, in the same order: it iterates each argument
once and calls into Python where the C does. A call the C would reject calls
the builtin itself, before anything is evaluated, for CPython's own error.

The common path, which compiled code inlines, has no loop, no comprehension,
no call with *args (before 3.12 either keeps a function from being inlined)
and no place two paths join: no `and`, `or` or if/else that meets again,
only ifs that return. Rare paths are functions of their own.
"""
import builtins
import operator

from . import _core


def _forward(name):
    """A method of the builtin's that the standin doesn't define: the object
    is made real and the builtin's method called."""
    def method(self, *args, **kwargs):
        return getattr(_core._real(self), name)(*args, **kwargs)
    method.__name__ = name
    return method


from ._internal import standin  # noqa: E402

_map, _filter, _zip, _enumerate = (
    builtins.map, builtins.filter, builtins.zip, builtins.enumerate)
_min, _max, _any, _all = builtins.min, builtins.max, builtins.any, builtins.all
_index = operator.index
_NONE = object()


def _message(name):
    """CPython's message `name` as tools/features/strings.py read it from
    this interpreter, as a % format; None where it has no such case."""
    m = _core._build['messages'].get('LE_MSG_' + name)
    return None if m is None else m.replace('%zd', '%d')


# argument i + 1 of a strict zip() or map() ended before, or outlasted, the
# first i; absent where the builtin takes no strict
_ZIP_SHORTER = _message('ZIP_STRICT_SHORTER')
_ZIP_LONGER = _message('ZIP_STRICT_LONGER')
_MAP_SHORTER = _message('MAP_STRICT_SHORTER')
_MAP_LONGER = _message('MAP_STRICT_LONGER')
_STRICT_ONE = _message('STRICT_ONE')
_STRICT_MANY = _message('STRICT_MANY')
# where zip() puts its own message on an argument iter() rejects
_ZIP_NOT_ITERABLE = _message('ZIP_ARG_NOT_ITERABLE')
# the argument count zip's common path takes: none where that message
# needs _zip_iters
_ZIP_FAST = 2 if _ZIP_NOT_ITERABLE is None else -1


class _IterWrapper:
    """An iterator handed to a builtin that calls iter() on its arguments:
    the builtin gets the iterator itself, without running its __iter__
    again. A standin's __real__ makes the builtin's object this way."""
    __slots__ = ('it',)

    def __init__(self, it):
        self.it = it

    def __iter__(self):
        return self.it


def _wrapped(iters):
    return [_IterWrapper(it) for it in iters]


def _builtin(f, args, kwargs):
    return f(*args, **kwargs)


def _strict(kwargs, f, args, shorter):
    """The strict keyword of a zip() or map() call, as bool(): kwargs may
    hold nothing else, and the builtin must take it."""
    if shorter is None or len(kwargs) != 1 or 'strict' not in kwargs:
        _builtin(f, args, kwargs)
    return bool(kwargs['strict'])


def _iters(args):
    return tuple([iter(a) for a in args])


def _next_each(iters, strict, shorter, longer):
    """The next item of each iterator; where one ends, StopIteration, or
    under strict the ValueError if the others don't end with it."""
    items = []
    ended = -1
    for i in range(len(iters)):
        try:
            items.append(next(iters[i]))
        except StopIteration:
            ended = i
            break
    if ended < 0:
        return items
    if strict:
        _strict_check(iters, ended, shorter, longer)
    raise StopIteration


def _strict_check(iters, i, shorter, longer):
    # bltinmodule.c zip_next and map_next: raised outside the except, so the
    # ValueError has no StopIteration as its context
    if i:
        raise ValueError(shorter % (i + 1, _STRICT_ONE if i == 1 else
                                    _STRICT_MANY, i))
    for j in range(1, len(iters)):
        try:
            next(iters[j])
        except StopIteration:
            continue
        raise ValueError(longer % (j + 1, _STRICT_ONE if j == 1 else
                                   _STRICT_MANY, j))


def _map_init(self, args, kwargs):
    # map_new: strict first, then the count, then each iterator in turn
    strict = _strict(kwargs, _map, args, _MAP_SHORTER) if kwargs else False
    if len(args) < 2:
        _builtin(_map, args, {})
    self.func = args[0]
    self.iters = _iters(args[1:])
    self.strict = strict


def _map_next(func, iters, strict):
    return func(*_next_each(iters, strict, _MAP_SHORTER, _MAP_LONGER))


@standin(builtins.map)
class map:
    def __init__(self, *args, **kwargs):
        if kwargs:
            return _map_init(self, args, kwargs)
        if len(args) != 2:
            return _map_init(self, args, kwargs)
        self.func = args[0]
        self.iters = (iter(args[1]),)
        self.strict = False

    def __iter__(self):
        return self

    def __next__(self):
        iters = self.iters
        if len(iters) == 1:
            return self.func(next(iters[0]))
        return _map_next(self.func, iters, self.strict)

    def __real__(self):
        real = _map(self.func, *_wrapped(self.iters))
        if self.strict:
            real.__setstate__(True)
        return real


@standin(builtins.filter)
class filter:
    def __init__(self, *args, **kwargs):
        if kwargs:
            return _builtin(_filter, args, kwargs)
        if len(args) != 2:
            return _builtin(_filter, args, kwargs)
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
        return _filter(self.func, _IterWrapper(self.it))


def _zip_iters(args):
    if _ZIP_NOT_ITERABLE is None:
        return _iters(args)
    iters = []
    for i in range(len(args)):
        try:
            iters.append(iter(args[i]))
        except TypeError:
            break
    if len(iters) < len(args):
        # zip_new replaces the TypeError, which isn't its context
        raise TypeError(_ZIP_NOT_ITERABLE % (len(iters) + 1))
    return tuple(iters)


def _zip_init(self, args, kwargs):
    # zip_new: strict first, then each iterator in turn
    self.strict = _strict(kwargs, _zip, args, _ZIP_SHORTER) if kwargs else False
    self.iters = _zip_iters(args)


def _zip_next(iters, strict):
    if not iters:
        raise StopIteration
    return tuple(_next_each(iters, strict, _ZIP_SHORTER, _ZIP_LONGER))


@standin(builtins.zip)
class zip:
    def __init__(self, *args, **kwargs):
        if kwargs:
            return _zip_init(self, args, kwargs)
        if len(args) != _ZIP_FAST:
            return _zip_init(self, args, kwargs)
        self.strict = False
        self.iters = (iter(args[0]), iter(args[1]))

    def __iter__(self):
        return self

    def __next__(self):
        iters = self.iters
        if self.strict:
            return _zip_next(iters, True)
        if len(iters) != 2:
            return _zip_next(iters, False)
        return (next(iters[0]), next(iters[1]))

    def __real__(self):
        real = _zip(*_wrapped(self.iters))
        if self.strict:
            real.__setstate__(True)
        return real


def _enumerate_signature(iterable, start=_NONE):
    return iterable, start


def _enumerate_init(self, args, kwargs):
    # enum_new: (iterable, start=0), by position or name; the start as an
    # exact int before the iterator is taken
    try:
        iterable, start = _enumerate_signature(*args, **kwargs)
    except TypeError:
        iterable = _NONE
    if iterable is _NONE:
        _builtin(_enumerate, args, kwargs)
    self.n = 0 if start is _NONE else int.__index__(_index(start))
    self.it = iter(iterable)


@standin(builtins.enumerate)
class enumerate:
    def __init__(self, *args, **kwargs):
        if kwargs:
            return _enumerate_init(self, args, kwargs)
        if len(args) != 1:
            return _enumerate_init(self, args, kwargs)
        self.n = 0
        self.it = iter(args[0])

    def __iter__(self):
        return self

    def __next__(self):
        n = self.n
        x = next(self.it)
        self.n = n + 1
        return (n, x)

    def __real__(self):
        return _enumerate(_IterWrapper(self.it), self.n)


def _key_none():
    try:
        _max((0,), key=None)
    except TypeError:
        return False
    return True


_KEY_NONE = _key_none()


def _min_max(f, args, kwargs, is_max):
    # bltinmodule.c min_max: one iterable or several arguments, key and
    # default by name (default with one iterable only); each item's key
    # compared with the best's, > for max and < for min, the first of
    # equals kept
    key = kwargs.get('key')
    default = kwargs.get('default', _NONE)
    if (not args or len(kwargs) > ('key' in kwargs) + ('default' in kwargs) or
            (len(args) > 1 and default is not _NONE) or
            (key is None and 'key' in kwargs and not _KEY_NONE)):
        return _builtin(f, args, kwargs)
    best = bestkey = _NONE
    for item in (args[0] if len(args) == 1 else args):
        k = item if key is None else key(item)
        if best is _NONE or ((k > bestkey) if is_max else (k < bestkey)):
            best = item
            bestkey = k
    if best is not _NONE:
        return best
    if default is not _NONE:
        return default
    return _builtin(f, ((),), {})


@standin(builtins.max)
def max(*args, **kwargs):
    if kwargs:
        return _min_max(_max, args, kwargs, True)
    if len(args) != 2:
        return _min_max(_max, args, kwargs, True)
    a = args[0]
    b = args[1]
    return b if b > a else a


@standin(builtins.min)
def min(*args, **kwargs):
    if kwargs:
        return _min_max(_min, args, kwargs, False)
    if len(args) != 2:
        return _min_max(_min, args, kwargs, False)
    a = args[0]
    b = args[1]
    return b if b < a else a


@standin(builtins.any)
def any(*args, **kwargs):
    if kwargs:
        return _builtin(_any, args, kwargs)
    if len(args) != 1:
        return _builtin(_any, args, kwargs)
    for x in args[0]:
        if x:
            return True
    return False


@standin(builtins.all)
def all(*args, **kwargs):
    if kwargs:
        return _builtin(_all, args, kwargs)
    if len(args) != 1:
        return _builtin(_all, args, kwargs)
    for x in args[0]:
        if not x:
            return False
    return True
