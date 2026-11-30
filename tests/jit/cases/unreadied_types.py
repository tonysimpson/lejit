# Extension types that never went through PyType_Ready, as some don't
# (Mercurial's lazymanifest key iterator): their tp_dict and tp_mro are
# NULL, and CPython calls only their slots. One's ob_type is NULL too
# (typed 0), the other's is type (typed 1). Compiled code that meets them
# must run as CPython does. The iterators are testing.c's, through ctypes
# so the plain run needn't import lejit.
import ctypes
import importlib.machinery
import os

_core = None
# tests/jit/run.py reads every file here for its CASES, with no __file__
if '__file__' in globals():
    _core = ctypes.PyDLL(os.path.join(
        os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
            os.path.abspath(__file__))))), 'lejit',
        '_core' + importlib.machinery.EXTENSION_SUFFIXES[0]))
    _core.le_unreadied_iter.restype = ctypes.py_object
    _core.le_unreadied_iter.argtypes = [ctypes.c_long, ctypes.c_int]


def _iter(n, typed):
    return _core.le_unreadied_iter(n, typed)


def first(n, typed):
    return next(_iter(n, typed))


def first_of_iter(n, typed):
    return next(iter(_iter(n, typed)))


def loop(n, typed):
    total = 0
    for i in _iter(n, typed):
        total += i
    return total


def mixed(n, typed):
    out = []
    for it in [_iter(n, typed), iter([7, 8]), _iter(1, 1 - typed),
               iter((9,))]:
        out.append(next(it))
        out.append(next(it, None))
    return out


def gen(n, typed):
    return list(i * 2 for i in _iter(n, typed))


def generator(n, typed):
    def keys():
        for i in _iter(n, typed):
            yield i
    return list(keys())


def comprehension(n, typed):
    return [i for i in _iter(n, typed) if i % 2]


def unpacked(n, typed):
    a, b = _iter(n, typed)
    return a, b


def builtins(n, typed):
    return (sum(_iter(n, typed)), list(_iter(n, typed)),
            sorted(_iter(n, typed)), tuple(_iter(n, typed)))


def exhausted(n, typed):
    it = _iter(n, typed)
    for i in it:
        pass
    return next(it, 'done')


# Nothing compiled code does with one readies its type, which would give
# it object's attributes: no attribute syntax here, as 3.11's specialising
# interpreter readies the type when it specialises an attribute load on it
def stays_unready(n, typed):
    it = _iter(n, typed)
    first = next(it)
    for i in it:
        first += i
    return (first, getattr(it, '__next__', 'none'),
            getattr(it, '__class__', 'none'))


# Only names it wouldn't have once readied, for that reason
def attributes(n, typed):
    it = _iter(n, typed)
    try:
        it.x
    except AttributeError as e:
        missing = str(e)
    return missing, getattr(it, 'x', 'none'), hasattr(it, 'y'), next(it)


def _error(f, *args):
    try:
        return f(*args)
    except Exception as e:
        return type(e).__name__, str(e)


def _store(it):
    try:
        it.x = 1
    except (TypeError, AttributeError):
        # TypeError while the type isn't readied, AttributeError once 3.11's
        # specialising interpreter has readied it
        return 'raised'


def _delete(it):
    try:
        del it.x
    except (TypeError, AttributeError):
        return 'raised'


def _call_method(it):
    return it.x()


def stored(n, typed):
    it = _iter(n, typed)
    return _error(setattr, it, 'x', 1), _error(delattr, it, 'x')


def stored_syntax(n, typed):
    it = _iter(n, typed)
    return _store(it), _delete(it), _error(_call_method, it)


def operators(n, typed):
    it = _iter(n, typed)
    return (_error(lambda: it + 1), _error(lambda: 1 * it),
            _error(lambda: it[0]), _error(lambda: -it), 2 in it,
            _error(lambda: it < it), next(it, 'end'))


def compared(n, typed):
    a, b = _iter(n, typed), _iter(n, typed)
    return a == a, a == b, a != b, a is a, bool(a), not b, next(a)


def typed_checks(n, typed):
    a, b = _iter(n, typed), _iter(n, typed)
    return (type(a) is type(b), type(a) is int, isinstance(a, int),
            isinstance(a, (str, type(b))), next(b))


def no_len(n, typed):
    try:
        return len(_iter(n, typed))
    except TypeError as e:
        return str(e)


BOTH = [(3, 0), (3, 1), (1, 0), (2, 1)]
CHECKED = {'checked': 'the iterators are in a checked build of lejit._core'}
CASES = [(name, BOTH, CHECKED) for name in [
    'first', 'first_of_iter', 'loop', 'mixed', 'gen', 'generator',
    'comprehension', 'builtins', 'exhausted', 'stays_unready', 'attributes',
    'stored', 'operators', 'compared', 'typed_checks', 'no_len']] + [
    ('unpacked', [(2, 0), (2, 1)], CHECKED),
    ('stored_syntax', BOTH, dict(CHECKED, objects='plain 3.11 and later '
     'ready the type once they specialise the store, and raise another '
     'error from then on')),
]
