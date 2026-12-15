# How LeJIT finds an extension's LeInit_<name> (Modules/pcapi.c): capitest
# and lejson are imported before lejit.start() (capi_lib), found by the
# scan at start; the cases here import capitest's file again after start,
# as a package's submodule and from a file whose name isn't the module's,
# found through _imp.create_dynamic, which LeJIT wraps. The LeJIT run
# calls the found functions from compiled code (blocks made, none made
# real); the wrapper looks and fails as CPython's own does; a module with
# no LeInit_<name> imports and runs as it does plainly.
import importlib
import importlib.machinery
import importlib.util
import os
import sys
import traceback
import _imp
from capi_lib import OUT, RENAMED, capitest

SUFFIX = importlib.machinery.EXTENSION_SUFFIXES[0]


def _stat(name):
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return None
    return lejit._core._stats()[name]


def _compact(module, n):
    # dicts the found module's point() builds, read in compiled code: under
    # LeJIT blocks, none made real; counted in the second round
    for rounds in range(2):
        made, real = _stat('blocks_made'), _stat('blocks_real')
        t = 0.0
        for i in range(n):
            p = module.point(i, 0.5)
            t += p['x'] + module.norm2(p['y'], 1.0) + module.incr(i)
        counts = [True, 0] if made is None else [
            _stat('blocks_made') - made >= n, _stat('blocks_real') - real]
    return t, counts


def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def imported_before_start(n):
    return _compact(capitest, n)


def package_submodule(n):
    from capipkg import capitest as sub
    return sub.__name__, sub is not capitest, _compact(sub, n)


def renamed_file(n):
    module = _load('capitest', os.path.join(OUT, RENAMED))
    return module.__name__, module is not capitest, _compact(module, n)


def reloaded(n):
    from capipkg import capitest as sub
    again = importlib.reload(sub)
    return again is sub, _compact(again, n)


def without_leinit(n):
    # a stdlib extension: nothing for LeJIT to find; it runs as CPython's
    for name in ('_bisect', '_heapq', '_csv', '_struct', 'array', 'cmath'):
        spec = importlib.util.find_spec(name)
        if spec is not None and isinstance(
                spec.loader, importlib.machinery.ExtensionFileLoader):
            break
    else:
        return None
    module = importlib.import_module(name)
    t = 0
    for i in range(n):
        if name == '_bisect':
            t += module.bisect_right([1, 2, 3], i)
        elif name == '_heapq':
            t += module.nsmallest(1, [i, 3])[0]
    return t


def wrapper_looks_the_same():
    f = _imp.create_dynamic
    seen = [f.__name__, f.__qualname__, f.__module__, f.__self__ is _imp,
            f.__doc__, f.__text_signature__, type(f).__name__]
    # (a bad spec leaks in CPython 3.15's own create_dynamic)
    for args in [(), (1, 2, 3)]:
        try:
            f(*args)
        except Exception as e:
            seen.append((type(e).__name__, str(e)))
    return seen


def broken_extension():
    # the same error and the same frames in its traceback as plainly
    sys.modules.pop('capibroken', None)
    try:
        import capibroken  # noqa: F401
    except ImportError as e:
        return (type(e).__name__, e.name,
                [(os.path.basename(f.filename), f.name)
                 for f in traceback.extract_tb(e.__traceback__)])


CASES = [
    ('imported_before_start', [(20,)], {'checked': 'reads lejit._core._stats'}),
    ('package_submodule', [(20,)], {'checked': 'reads lejit._core._stats'}),
    ('renamed_file', [(20,)], {'checked': 'reads lejit._core._stats'}),
    ('reloaded', [(20,)], {'checked': 'reads lejit._core._stats'}),
    ('without_leinit', [(30,)], {}),
    ('wrapper_looks_the_same', [()], {}),
    ('broken_extension', [()], {}),
]
