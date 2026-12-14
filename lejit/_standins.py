"""Builtins written in Python, compiled in their place (_internal.standin).

Each does what CPython's C does, in the same order: it iterates each argument
once and calls into Python where the C does. A call the C would reject calls
the builtin itself, before anything is evaluated, for CPython's own error.

The common path, which compiled code inlines, has no loop, no comprehension,
no call with *args (before 3.12 either keeps a function from being inlined)
and no place two paths join: no `and`, `or` or if/else that meets again,
only ifs that return. Rare paths are functions of their own.

The builtins a standin reads are a copy taken when this module loads, as
CPython's C names its types and functions directly: a program that replaces
builtins.int doesn't change what sum() does. Compiled code takes this
module's globals and builtins, and its functions' code and defaults, as
constants with no guard: nothing changes them after it loads.
An int constant held in a local is made run-time at a loop head, so such
values are bools or literals in the code (the C long's limits).
"""
import builtins
# the C module: operator.py replaces its own classes with these, leaving
# them to the user's next gc.collect()
import _operator

from . import _core

__builtins__ = dict(builtins.__dict__)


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
_index = _operator.index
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


def _next_each(iters, strict, shorter, longer, range=range, len=len,
               next=next, StopIteration=StopIteration):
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
    items = _next_each(iters, strict, _MAP_SHORTER, _MAP_LONGER)
    r = func(*items)
    # map_next lets its items go first to last; a list's last goes first
    items.reverse()
    return r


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


def _min_max(f, args, kwargs, is_max, _NONE=_NONE):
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


@standin(builtins.any, keywords=False)
def any(*args, **kwargs):
    if kwargs:
        return _builtin(_any, args, kwargs)
    if len(args) != 1:
        return _builtin(_any, args, kwargs)
    for x in args[0]:
        if x:
            return True
    return False


@standin(builtins.all, keywords=False)
def all(*args, **kwargs):
    if kwargs:
        return _builtin(_all, args, kwargs)
    if len(args) != 1:
        return _builtin(_all, args, kwargs)
    for x in args[0]:
        if not x:
            return False
    return True


# --- consumers: builtins and methods that iterate what they are given.
# Each iterates a generator or an instance of a class (whose iteration may
# run Python) itself, in a compiled for loop, and gives anything else to
# the builtin, which may have a fast path for it.

def _gen():
    yield


_GENERATOR = type(_gen())
del _gen
_list, _tuple, _set, _frozenset, _dict = (
    builtins.list, builtins.tuple, builtins.set, builtins.frozenset,
    builtins.dict)
_str, _bytes, _sorted, _sum = (
    builtins.str, builtins.bytes, builtins.sorted, builtins.sum)
_list_extend, _set_update, _dict_update = _list.extend, _set.update, _dict.update
_str_join, _bytes_join = _str.join, _bytes.join
_join = _core._join
_length_hint = _operator.length_hint
_int_value = int.__index__
_float_value = float.__float__
_object_getattribute = object.__getattribute__
_ANYSET = (_set, _frozenset)


def _feature(name):
    return bool(_core._build['features']['LE_HAS_' + name])


_LIST_INIT_SIZES = _feature('LIST_INIT_SIZES')
_TUPLE_LENGTH_HINT = _feature('TUPLE_LENGTH_HINT')
_LIST_REVITER_ENDS_KEEPING_LIST = _feature('LIST_REVITER_ENDS_KEEPING_LIST')
_SUM_COMPENSATED = _feature('SUM_COMPENSATED')
_SUM_INT_AS_DOUBLE = _feature('SUM_INT_AS_DOUBLE')
_SUM_COMPLEX = _feature('SUM_COMPLEX_COMPENSATED')
_SUM_EXACT_NUMBERS = _feature('SUM_EXACT_NUMBERS')
_ITEM_FIRST = _feature('ITERSEARCH_ITEM_FIRST')
_KEEPS_ERRORS = _feature('ITERSEARCH_KEEPS_ERRORS')
_DICT_ITEM_LENGTH = _message('DICT_ITEM_LENGTH')
_DICT_ITEM_NOT_SEQUENCE = _message('DICT_ITEM_NOT_SEQUENCE')
_DICT_ITEM_NOT_ITERABLE = _message('DICT_ITEM_NOT_ITERABLE')
_DICT_ITEM_NOTE = _message('DICT_ITEM_NOTE')
_JOIN_NOT_ITERABLE = _message('JOIN_NOT_ITERABLE')
_BYTES_JOIN_NOT_ITERABLE = _message('BYTES_JOIN_NOT_ITERABLE')
_CONTAINS_NOT_ITERABLE = _message('CONTAINS_NOT_ITERABLE')


# whether a consumer iterates x here: a generator or an instance of a
# class, read in C, as a type that never went through PyType_Ready can't
# be looked at from Python
_stepped = _core._stepped


def _one(args, kwargs):
    """The argument of a call with one and no keywords, else _NONE."""
    if kwargs:
        return _NONE
    if len(args) != 1:
        return _NONE
    return args[0]


def _on(args, kwargs, tp):
    """The argument of a method call with self of exact type tp and one
    argument, no keywords; else _NONE."""
    if kwargs:
        return _NONE
    if len(args) != 2:
        return _NONE
    if type(args[0]) is not tp:
        return _NONE
    return args[1]


def _hinted(tp):
    """Whether PyObject_LengthHint can run Python for an object of type
    tp, an instance of a class."""
    return hasattr(tp, '__len__') or hasattr(tp, '__length_hint__')


def _extend(r, x, hint):
    """list_extend(r, x), x _stepped: iter(x), then where 'hint' x's length
    hint, then each item appended to list r."""
    if type(x) is _GENERATOR:
        for v in x:
            r.append(v)
    elif hint and _hinted(type(x)):
        it = iter(x)
        _hint(x)
        for v in _IterWrapper(it):
            r.append(v)
    else:
        for v in x:
            r.append(v)


def _hint(x):
    """PyObject_LengthHint(x), x _stepped, for what it runs: a reverse
    iterator's own in Python, a list's reading nothing Python sees."""
    tp = type(x)
    if tp is list_reverseiterator:
        return
    if tp is reversed_iterator:
        return _reversed_hint(x)
    _length_hint(x)


def _reversed_hint(x):
    # PyObject_LengthHint drops the TypeError of a __length_hint__
    try:
        x.__length_hint__()
    except TypeError:
        pass


def _size_first(x):
    # list___init___impl's PyObject_Size before it extends the list
    if type(x) is not _GENERATOR and hasattr(type(x), '__len__'):
        try:
            len(x)
        except TypeError:
            pass


def _list_of(x):
    if _LIST_INIT_SIZES:
        _size_first(x)
    r = []
    _extend(r, x, True)
    return r


@standin(builtins.list, keywords=False)
def list(*args, **kwargs):
    x = _one(args, kwargs)
    if x is _NONE:
        return _builtin(_list, args, kwargs)
    if _stepped(x):
        return _list_of(x)
    return _list(x)


def _tuple_of(x):
    # PySequence_Tuple
    r = []
    _extend(r, x, _TUPLE_LENGTH_HINT)
    return _tuple(r)


@standin(builtins.tuple, keywords=False)
def tuple(*args, **kwargs):
    x = _one(args, kwargs)
    if x is _NONE:
        return _builtin(_tuple, args, kwargs)
    if _stepped(x):
        return _tuple_of(x)
    return _tuple(x)


def _sorted_of(x):
    # builtin_sorted: PySequence_List, then its sort()
    r = []
    _extend(r, x, True)
    r.sort()
    return r


def _sorted_by(x, kwargs):
    r = []
    _extend(r, x, True)
    r.sort(key=kwargs.get('key'), reverse=kwargs.get('reverse', False))
    return r


def _sorted_call(args, kwargs):
    # list.sort's keywords passed as keywords, so the builtin is called
    # directly; anything else goes to it as given, for its error
    if len(args) != 1:
        return _builtin(_sorted, args, kwargs)
    if ('key' in kwargs) + ('reverse' in kwargs) != len(kwargs):
        return _builtin(_sorted, args, kwargs)
    x = args[0]
    if _stepped(x):
        return _sorted_by(x, kwargs)
    return _sorted(x, key=kwargs.get('key'),
                   reverse=kwargs.get('reverse', False))


@standin(builtins.sorted)
def sorted(*args, **kwargs):
    x = _one(args, kwargs)
    if x is _NONE:
        return _sorted_call(args, kwargs)
    if _stepped(x):
        return _sorted_of(x)
    return _sorted(x)


@standin(_list.extend)
def list_extend(*args, **kwargs):
    x = _on(args, kwargs, _list)
    if x is _NONE:
        return _builtin(_list_extend, args, kwargs)
    if _stepped(x):
        return _extend(args[0], x, True)
    return _list_extend(args[0], x)


def _set_stepped(x):
    # set_update_internal takes any set or frozenset by its fast path
    if not _stepped(x):
        return False
    return not issubclass(type(x), _ANYSET)


def _add_each(s, x):
    # set_update_internal's loop
    for v in x:
        s.add(v)


def _set_of(x):
    s = _set()
    _add_each(s, x)
    return s


def _frozenset_of(x):
    s = _set()
    _add_each(s, x)
    if not s:
        return _frozenset()
    return _core._frozen(s)


@standin(builtins.set, keywords=False)
def set(*args, **kwargs):
    x = _one(args, kwargs)
    if x is _NONE:
        return _builtin(_set, args, kwargs)
    if _set_stepped(x):
        return _set_of(x)
    return _set(x)


@standin(builtins.frozenset, keywords=False)
def frozenset(*args, **kwargs):
    x = _one(args, kwargs)
    if x is _NONE:
        return _builtin(_frozenset, args, kwargs)
    if _set_stepped(x):
        return _frozenset_of(x)
    return _frozenset(x)


@standin(_set.update)
def set_update(*args, **kwargs):
    x = _on(args, kwargs, _set)
    if x is _NONE:
        return _builtin(_set_update, args, kwargs)
    if _set_stepped(x):
        return _add_each(args[0], x)
    return _set_update(args[0], x)


def _seq2(x):
    """Whether dict_update_arg takes x as a sequence of pairs, iterated here:
    an exact list, a generator, or an instance whose 'keys' is found
    nowhere, a lookup that runs no Python."""
    if type(x) is _list:
        return True
    if not _stepped(x):
        return False
    tp = type(x)
    if tp is _GENERATOR:
        return True
    if (tp.__getattribute__ is not _object_getattribute or
            hasattr(tp, '__getattr__') or hasattr(tp, 'keys')):
        return False
    return getattr(x, 'keys', _NONE) is _NONE


def _pair_length(i, n):
    raise ValueError(_DICT_ITEM_LENGTH % (i, n))


def _item_pair(item, i):
    """PySequence_Fast(item) for dict_merge_from_seq2's element i, with
    its error for one that isn't iterable."""
    failed = False
    try:
        it = iter(item)
    except TypeError:
        failed = True
    if not failed:
        r = []
        try:
            _list_extend(r, it)
        except TypeError as e:
            if _DICT_ITEM_NOTE is None:
                failed = True
            else:
                e.add_note(_DICT_ITEM_NOTE % i)
                raise
        if not failed:
            return r
        raise TypeError(_DICT_ITEM_NOT_SEQUENCE % i)
    if _DICT_ITEM_NOTE is None:
        raise TypeError(_DICT_ITEM_NOT_SEQUENCE % i)
    e = TypeError(_DICT_ITEM_NOT_ITERABLE)
    e.add_note(_DICT_ITEM_NOTE % i)
    raise e


def _merge_seq2(d, x, type=type, len=len, _tuple=_tuple, _list=_list,
                _item_pair=_item_pair, _pair_length=_pair_length):
    # dict_merge_from_seq2 with override
    i = 0
    for item in x:
        if type(item) is not _tuple and type(item) is not _list:
            item = _item_pair(item, i)
        if len(item) != 2:
            _pair_length(i, len(item))
        d[item[0]] = item[1]
        i += 1


def _dict_of(x):
    d = {}
    _merge_seq2(d, x)
    return d


@standin(builtins.dict, keywords=False)
def dict(*args, **kwargs):
    x = _one(args, kwargs)
    if x is _NONE:
        return _builtin(_dict, args, kwargs)
    if _seq2(x):
        return _dict_of(x)
    return _dict(x)


@standin(_dict.update)
def dict_update(*args, **kwargs):
    x = _on(args, kwargs, _dict)
    if x is _NONE:
        return _builtin(_dict_update, args, kwargs)
    if _seq2(x):
        return _merge_seq2(args[0], x)
    return _dict_update(args[0], x)


def _seq_fast(x, message):
    """PySequence_Fast(x) of an x _stepped: a list of its items."""
    r = []
    if type(x) is _GENERATOR:
        for v in x:
            r.append(v)
        return r
    failed = False
    try:
        it = iter(x)
    except TypeError:
        failed = True
    if failed:
        raise TypeError(message)
    # PySequence_List(it)
    if _stepped(it):
        _extend(r, it, True)
    else:
        _list_extend(r, it)
    return r


def _str_join_of(sep, x):
    return _str_join(sep, _seq_fast(x, _JOIN_NOT_ITERABLE))


def _bytes_join_of(sep, x):
    return _bytes_join(sep, _seq_fast(x, _BYTES_JOIN_NOT_ITERABLE))


@standin(_str.join)
def str_join(*args, **kwargs):
    x = _on(args, kwargs, _str)
    if x is _NONE:
        return _builtin(_str_join, args, kwargs)
    if _stepped(x):
        return _str_join_of(args[0], x)
    return _join(args[0], x)


@standin(_bytes.join)
def bytes_join(*args, **kwargs):
    x = _on(args, kwargs, _bytes)
    if x is _NONE:
        return _builtin(_bytes_join, args, kwargs)
    if _stepped(x):
        return _bytes_join_of(args[0], x)
    return _join(args[0], x)


def _sum_rejects(start):
    # builtin_sum_impl's TypeError for a start it won't add to
    tp = type(start)
    return (issubclass(tp, _str) or issubclass(tp, _bytes) or
            issubclass(tp, bytearray))


def _sum_of(iterable, total):
    if _SUM_COMPENSATED:
        return _sum_phases(iterable, total)
    # builtin_sum_impl's loops for exact ints and floats give what + gives
    for x in iterable:
        total = total + x
    return total


def _sum_call(args, kwargs):
    # sum(iterable, start) by position, or a call the builtin takes
    if kwargs:
        return _builtin(_sum, args, kwargs)
    if len(args) != 2:
        return _builtin(_sum, args, kwargs)
    if _sum_rejects(args[1]):
        return _builtin(_sum, args, kwargs)
    return _sum_of(args[0], args[1])


@standin(builtins.sum)
def sum(*args, **kwargs):
    x = _one(args, kwargs)
    if x is _NONE:
        return _sum_call(args, kwargs)
    return _sum_of(x, 0)


def _cs_value(hi, lo):
    # cs_to_double: the compensation where it is finite
    if lo and lo - lo == 0.0:
        return hi + lo
    return hi


def _sum_phase(total, after, type=type, int=int, float=float,
               complex=complex, _SUM_COMPLEX=_SUM_COMPLEX):
    """The loop of builtin_sum_impl's that 'total' goes on in, after loop
    'after': 1 ints, 2 floats, 3 complex numbers, 4 plain +."""
    if (after < 1 and type(total) is int and
            -0x8000000000000000 <= total <= 0x7fffffffffffffff):
        return 1
    if after < 2 and type(total) is float:
        return 2
    if after < 3 and _SUM_COMPLEX and type(total) is complex:
        return 3
    return 4


def _sum_int(x, type=type, int=int, float=float, issubclass=issubclass,
             _SUM_EXACT_NUMBERS=_SUM_EXACT_NUMBERS, _int_value=_int_value):
    """An int item's double, in the float or complex loop where it takes
    it by PyLong_AsDouble; None where the loop ends."""
    if type(x) is int:
        return float(x)
    if not _SUM_EXACT_NUMBERS and issubclass(type(x), int):
        return float(_int_value(x))
    return None


def _sum_phases(iterable, total, type=type, int=int, bool=bool, float=float,
                complex=complex, abs=abs, issubclass=issubclass,
                _SUM_INT_AS_DOUBLE=_SUM_INT_AS_DOUBLE,
                _SUM_EXACT_NUMBERS=_SUM_EXACT_NUMBERS, _int_value=_int_value,
                _float_value=_float_value, _sum_phase=_sum_phase,
                _sum_int=_sum_int, _cs_value=_cs_value):
    # builtin_sum_impl where it compensates float sums: one loop after
    # another, never back to an earlier one; hi and lo the compensated
    # float sum, of the real parts in the complex loop, im_hi and im_lo
    # the imaginary parts'
    phase = _sum_phase(total, 0)
    hi = lo = im_hi = im_lo = 0.0
    if phase == 2:
        hi = total
    elif phase == 3:
        hi = total.real
        im_hi = total.imag
    for x in iterable:
        if phase == 1:
            total = total + x
            if type(x) is int or type(x) is bool:
                # the C long builtin_sum_impl's int loop adds in
                if (-0x8000000000000000 <= x <= 0x7fffffffffffffff and
                        -0x8000000000000000 <= total <= 0x7fffffffffffffff):
                    continue
                phase = 4
                continue
            phase = _sum_phase(total, 1)
            if phase == 2:
                hi = total
                lo = 0.0
            elif phase == 3:
                hi = total.real
                im_hi = total.imag
            continue
        if phase == 2:
            if type(x) is float:
                d = x
            elif _SUM_INT_AS_DOUBLE:
                d = _sum_int(x)
            else:
                d = None
                if issubclass(type(x), int):
                    v = _int_value(x)
                    if -0x8000000000000000 <= v <= 0x7fffffffffffffff:
                        hi = hi + float(v)
                        continue
            if d is not None:
                t = hi + d
                if abs(hi) >= abs(d):
                    lo += (hi - t) + d
                else:
                    lo += (d - t) + hi
                hi = t
                continue
            total = _cs_value(hi, lo) + x
            phase = _sum_phase(total, 2)
            if phase == 3:
                hi = total.real
                lo = 0.0
                im_hi = total.imag
            continue
        if phase == 3:
            im = 0.0
            if type(x) is complex:
                d = x.real
                im = x.imag
            elif type(x) is float or (not _SUM_EXACT_NUMBERS and
                                      issubclass(type(x), float)):
                d = _float_value(x)
            else:
                d = _sum_int(x)
            if d is not None:
                t = hi + d
                if abs(hi) >= abs(d):
                    lo += (hi - t) + d
                else:
                    lo += (d - t) + hi
                hi = t
                if type(x) is complex:
                    t = im_hi + im
                    if abs(im_hi) >= abs(im):
                        im_lo += (im_hi - t) + im
                    else:
                        im_lo += (im - t) + im_hi
                    im_hi = t
                continue
            total = complex(_cs_value(hi, lo), _cs_value(im_hi, im_lo)) + x
            phase = 4
            continue
        total = total + x
    if phase == 2:
        return _cs_value(hi, lo)
    if phase == 3:
        return complex(_cs_value(hi, lo), _cs_value(im_hi, im_lo))
    return total


@standin('contains')
def contains(seq, x, type=type, _GENERATOR=_GENERATOR,
             _ITEM_FIRST=_ITEM_FIRST):
    """x in seq, seq a generator or an instance of a class with no
    __contains__: _PySequence_IterSearch."""
    if type(seq) is _GENERATOR:
        it = seq
    else:
        it = _contains_iter(seq)
    for item in it:
        if item is x:
            return True
        if _ITEM_FIRST:
            if item == x:
                return True
        elif x == item:
            return True
    return False


def _contains_iter(seq):
    failed = False
    try:
        it = iter(seq)
    except TypeError:
        failed = True
    except BaseException:
        if _KEEPS_ERRORS:
            raise
        failed = True
    if failed:
        raise TypeError(_CONTAINS_NOT_ITERABLE % type(seq).__name__)
    return _IterWrapper(it)


# --- reversed(): the list's reverse iterator for an exact list, reversed's
# object for a sequence with no __reversed__, the object __reversed__ gives
# for anything else. The builtin's call may give another type's object, so
# a function stands for the call and a class for each type's objects. A
# class a standin's code calls is a default argument: a class read from a
# global is called by CPython, its object made real.

_reversed = builtins.reversed
_range = builtins.range
_LIST_REVERSEITER = type(_reversed([]))
_REVERSED_LIST = _list.__dict__['__reversed__']
_NOT_REVERSIBLE = _message('NOT_REVERSIBLE')
_function = type(_one)
_type_mro = type.__dict__['__mro__'].__get__
_type_dict = type.__dict__['__dict__'].__get__
_type_name = type.__dict__['__name__'].__get__
_reverse_iter = _core._reverse_iter


def _type_lookup(tp, name):
    """_PyType_Lookup: name in the dict of the first class of tp's MRO
    that has it, else _NONE."""
    for c in _type_mro(tp):
        d = _type_dict(c)
        if name in d:
            return d[name]
    return _NONE


def _reverse_ended(it):
    # listreviter_next and reversed_next: an ended iterator lets go of its
    # sequence. Its caller raises StopIteration itself, so that where it is
    # compiled into a for loop the loop just ends.
    it.index = -1
    it.seq = None


def _list_reverse_ends(i, seq):
    # listreviter_next: past the first item, or past the end of a list
    # that got shorter
    if i < 0:
        return True
    return i >= len(seq)


def _list_reverse_ended(it, i):
    # past the first item, where listreviter_next keeps the list, it
    # changes nothing
    if i >= 0:
        return _reverse_ended(it)
    if _LIST_REVITER_ENDS_KEEPING_LIST:
        return
    return _reverse_ended(it)


def _reverse_setstate(it, tp, state):
    # the builtin's __setstate__ on a copy, for its checks and its clamping
    # of the index to the sequence's length; then the copy's index, which
    # its __reduce__ leaves out where it is -1 and the iterator has ended
    copy = _reverse_iter(tp, it.seq, it.index)
    copy.__setstate__(state)
    if it.seq is None:
        return
    reduced = copy.__reduce__()
    if len(reduced) < 3:
        it.index = -1
        return
    it.index = reduced[2]


@standin(_LIST_REVERSEITER)
class list_reverseiterator:
    def __init__(self, seq):
        self.seq = seq
        self.index = len(seq) - 1

    def __iter__(self):
        return self

    def __next__(self):
        # the list's length read at every step, as it may change
        i = self.index
        seq = self.seq
        if _list_reverse_ends(i, seq):
            _list_reverse_ended(self, i)
            raise StopIteration
        self.index = i - 1
        return seq[i]

    def __length_hint__(self):
        seq = self.seq
        if seq is None:
            return 0
        n = self.index + 1
        if len(seq) < n:
            return 0
        return n

    def __setstate__(self, state):
        _reverse_setstate(self, _LIST_REVERSEITER, state)

    def __real__(self):
        return _reverse_iter(_LIST_REVERSEITER, self.seq, self.index)


@standin(_LIST_REVERSEITER)
def list_reverseiterator_call(*args, **kwargs):
    # only reversed() makes one: a call of the type is CPython's error
    return _builtin(_LIST_REVERSEITER, args, kwargs)


def _reversed_item(it, i):
    # reversed_next: PySequence_GetItem, whose IndexError or StopIteration
    # ends the iterator, cleared: then _NONE
    ended = False
    try:
        item = it.seq[i]
    except (IndexError, StopIteration):
        ended = True
    if ended:
        _reverse_ended(it)
        return _NONE
    it.index = i - 1
    return item


def _reversed_step(it):
    # reversed_next: the next item, or _NONE where it has ended
    i = it.index
    if i < 0:
        _reverse_ended(it)
        return _NONE
    if it.plain:
        it.index = i - 1
        return it.seq[i]
    return _reversed_item(it, i)


@standin(_reversed)
class reversed_iterator:
    def __init__(self, seq, n, plain):
        self.seq = seq
        self.index = n - 1
        # an exact tuple, str or bytes: every index below its length holds
        # an item
        self.plain = plain

    def __iter__(self):
        return self

    def __next__(self):
        item = _reversed_step(self)
        if item is _NONE:
            raise StopIteration
        return item

    def __length_hint__(self):
        seq = self.seq
        if seq is None:
            return 0
        n = len(seq)
        if n < self.index + 1:
            return 0
        return self.index + 1

    def __setstate__(self, state):
        _reverse_setstate(self, _reversed, state)

    def __real__(self):
        return _reverse_iter(_reversed, self.seq, self.index)


def _not_reversible(seq):
    raise TypeError(_NOT_REVERSIBLE % _type_name(type(seq)))


def _reversed_of(seq, reversed_iterator=reversed_iterator):
    """reversed_new_impl for anything but an exact list, tuple, str, bytes or
    range: the C builtin for an object of a static type, whose slots Python
    can't read; else as the C does, in Python."""
    if not _stepped(seq):
        return _reversed(seq)
    tp = type(seq)
    m = _type_lookup(tp, '__reversed__')
    if m is None:
        return _not_reversible(seq)
    if m is _REVERSED_LIST:
        # a list's subclass: the list's own iterator, which reads the list
        # past any __len__ or __getitem__ the subclass has
        return _REVERSED_LIST(seq)
    if m is not _NONE:
        if type(m) is _function:
            return m(seq)
        get = _type_lookup(type(m), '__get__')
        if get is not _NONE:
            m = get(m, seq, tp)
        return m()
    # PySequence_Check: not a dict, and a __getitem__ (a class's sq_item)
    if _dict in _type_mro(tp):
        return _not_reversible(seq)
    if _type_lookup(tp, '__getitem__') is _NONE:
        return _not_reversible(seq)
    return reversed_iterator(seq, len(seq), False)


def _reversed_sequence(seq, type=type, len=len, _tuple=_tuple, _str=_str,
                       _bytes=_bytes, _range=_range,
                       _range_reversed=_range.__reversed__,
                       reversed_iterator=reversed_iterator):
    tp = type(seq)
    if tp is _tuple:
        return reversed_iterator(seq, len(seq), True)
    if tp is _str:
        return reversed_iterator(seq, len(seq), True)
    if tp is _bytes:
        return reversed_iterator(seq, len(seq), True)
    if tp is _range:
        return _range_reversed(seq)
    return _reversed_of(seq)


def _reversed_call(args, kwargs, len=len, type=type, _list=_list,
                   list_reverseiterator=list_reverseiterator,
                   _reversed_sequence=_reversed_sequence):
    if kwargs:
        return _builtin(_reversed, args, kwargs)
    if len(args) != 1:
        return _builtin(_reversed, args, kwargs)
    seq = args[0]
    if type(seq) is _list:
        return list_reverseiterator(seq)
    return _reversed_sequence(seq)


@standin(builtins.reversed)
def reversed(*args, **kwargs):
    return _reversed_call(args, kwargs)


# --- heapq: _heapq's functions call each comparison's __lt__ from C. These
# do what Modules/_heapqmodule.c does, in the same order: a sift swaps two
# items in place, reading both again after each comparison, and checks the
# list's size after it. A heap that isn't exactly a list (the C reads a
# subclass's items directly) goes to the builtin, as does any call it
# would reject. The max-heap functions are standins only where _heapq has
# them: private before 3.14.
import _heapq  # noqa: E402

_heappush, _heappop, _heapreplace, _heappushpop, _heapify = (
    _heapq.heappush, _heapq.heappop, _heapq.heapreplace, _heapq.heappushpop,
    _heapq.heapify)


def _heap_builtin(name):
    f = getattr(_heapq, name, None)
    return getattr(_heapq, '_' + name, None) if f is None else f


_heappush_max, _heappop_max, _heapreplace_max, _heappushpop_max, \
    _heapify_max = [_heap_builtin(name) for name in (
        'heappush_max', 'heappop_max', 'heapreplace_max', 'heappushpop_max',
        'heapify_max')]
_HEAP_CHANGED = 'list changed size during iteration'
_HEAP_EMPTY = 'index out of range'


def _heap_of(args, kwargs, n):
    """The heap of a call with n arguments, none by keyword, the first an
    exact list; else _NONE."""
    if kwargs:
        return _NONE
    if len(args) != n:
        return _NONE
    heap = args[0]
    if type(heap) is not _list:
        return _NONE
    return heap


# a sift's positions stay below the size it starts with, as any change of
# size raises, so the C's own index test never fails

def _siftdown(heap, startpos, pos):
    size = len(heap)
    while pos > startpos:
        parentpos = (pos - 1) >> 1
        stays = not (heap[pos] < heap[parentpos])
        if size != len(heap):
            raise RuntimeError(_HEAP_CHANGED)
        if stays:
            return
        parent = heap[parentpos]
        heap[parentpos] = heap[pos]
        heap[pos] = parent
        pos = parentpos


def _siftup(heap, pos):
    endpos = len(heap)
    startpos = pos
    limit = endpos >> 1
    while pos < limit:
        childpos = 2 * pos + 1
        if childpos + 1 < endpos:
            if not (heap[childpos] < heap[childpos + 1]):
                childpos += 1
            if endpos != len(heap):
                raise RuntimeError(_HEAP_CHANGED)
        child = heap[childpos]
        heap[childpos] = heap[pos]
        heap[pos] = child
        pos = childpos
    _siftdown(heap, startpos, pos)


def _siftdown_max(heap, startpos, pos):
    size = len(heap)
    while pos > startpos:
        parentpos = (pos - 1) >> 1
        stays = not (heap[parentpos] < heap[pos])
        if size != len(heap):
            raise RuntimeError(_HEAP_CHANGED)
        if stays:
            return
        parent = heap[parentpos]
        heap[parentpos] = heap[pos]
        heap[pos] = parent
        pos = parentpos


def _siftup_max(heap, pos):
    endpos = len(heap)
    startpos = pos
    limit = endpos >> 1
    while pos < limit:
        childpos = 2 * pos + 1
        if childpos + 1 < endpos:
            if not (heap[childpos + 1] < heap[childpos]):
                childpos += 1
            if endpos != len(heap):
                raise RuntimeError(_HEAP_CHANGED)
        child = heap[childpos]
        heap[childpos] = heap[pos]
        heap[pos] = child
        pos = childpos
    _siftdown_max(heap, startpos, pos)


def _heap_pop(heap, siftup):
    # heappop_internal
    if not heap:
        raise IndexError(_HEAP_EMPTY)
    last = heap.pop()
    if not heap:
        return last
    top = heap[0]
    heap[0] = last
    siftup(heap, 0)
    return top


def _heap_replace(heap, item, siftup):
    # heapreplace_internal
    if not heap:
        raise IndexError(_HEAP_EMPTY)
    top = heap[0]
    heap[0] = item
    siftup(heap, 0)
    return top


def _heap_push_pop(heap, item, siftup):
    # the caller has compared item with the top, which must move: the
    # comparison may have emptied the heap
    if not heap:
        raise IndexError(_HEAP_EMPTY)
    top = heap[0]
    heap[0] = item
    siftup(heap, 0)
    return top


def _heapify_rows(heap, siftup):
    # cache_friendly_heapify: each sibling pair's parent sifted as soon as
    # the pair is
    m = len(heap) >> 1
    leftmost = (1 << ((m + 1).bit_length() - 1)) - 1
    mhalf = m >> 1
    i = leftmost - 1
    while i >= mhalf:
        _heapify_up(heap, i, siftup)
        i -= 1
    i = m - 1
    while i >= leftmost:
        _heapify_up(heap, i, siftup)
        i -= 1


def _heapify_up(heap, j, siftup):
    siftup(heap, j)
    while j & 1:
        j >>= 1
        siftup(heap, j)


def _heap_build(heap, siftup):
    # heapify_internal
    n = len(heap)
    if n > 2500:
        return _heapify_rows(heap, siftup)
    i = (n >> 1) - 1
    while i >= 0:
        siftup(heap, i)
        i -= 1


@standin(_heappush, keywords=False)
def heappush(*args, **kwargs):
    heap = _heap_of(args, kwargs, 2)
    if heap is _NONE:
        return _builtin(_heappush, args, kwargs)
    heap.append(args[1])
    _siftdown(heap, 0, len(heap) - 1)


@standin(_heappop, keywords=False)
def heappop(*args, **kwargs):
    heap = _heap_of(args, kwargs, 1)
    if heap is _NONE:
        return _builtin(_heappop, args, kwargs)
    return _heap_pop(heap, _siftup)


@standin(_heapreplace, keywords=False)
def heapreplace(*args, **kwargs):
    heap = _heap_of(args, kwargs, 2)
    if heap is _NONE:
        return _builtin(_heapreplace, args, kwargs)
    return _heap_replace(heap, args[1], _siftup)


@standin(_heappushpop, keywords=False)
def heappushpop(*args, **kwargs):
    heap = _heap_of(args, kwargs, 2)
    if heap is _NONE:
        return _builtin(_heappushpop, args, kwargs)
    item = args[1]
    if not heap:
        return item
    if not (heap[0] < item):
        return item
    return _heap_push_pop(heap, item, _siftup)


@standin(_heapify, keywords=False)
def heapify(*args, **kwargs):
    heap = _heap_of(args, kwargs, 1)
    if heap is _NONE:
        return _builtin(_heapify, args, kwargs)
    _heap_build(heap, _siftup)


def heappush_max(*args, **kwargs):
    heap = _heap_of(args, kwargs, 2)
    if heap is _NONE:
        return _builtin(_heappush_max, args, kwargs)
    heap.append(args[1])
    _siftdown_max(heap, 0, len(heap) - 1)


def heappop_max(*args, **kwargs):
    heap = _heap_of(args, kwargs, 1)
    if heap is _NONE:
        return _builtin(_heappop_max, args, kwargs)
    return _heap_pop(heap, _siftup_max)


def heapreplace_max(*args, **kwargs):
    heap = _heap_of(args, kwargs, 2)
    if heap is _NONE:
        return _builtin(_heapreplace_max, args, kwargs)
    return _heap_replace(heap, args[1], _siftup_max)


def heappushpop_max(*args, **kwargs):
    heap = _heap_of(args, kwargs, 2)
    if heap is _NONE:
        return _builtin(_heappushpop_max, args, kwargs)
    item = args[1]
    if not heap:
        return item
    if not (item < heap[0]):
        return item
    return _heap_push_pop(heap, item, _siftup_max)


def heapify_max(*args, **kwargs):
    heap = _heap_of(args, kwargs, 1)
    if heap is _NONE:
        return _builtin(_heapify_max, args, kwargs)
    _heap_build(heap, _siftup_max)


for _f, _b in ((heappush_max, _heappush_max), (heappop_max, _heappop_max),
               (heapreplace_max, _heapreplace_max),
               (heappushpop_max, _heappushpop_max),
               (heapify_max, _heapify_max)):
    if _b is not None:
        standin(_b, keywords=False)(_f)
del _f, _b
