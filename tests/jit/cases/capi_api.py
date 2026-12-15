# LeJIT's experimental C API (src/include/lejit_capi.h), through the test
# extension tests/jit/capi/capitest.c: the plain run takes the CPython
# path (real dicts and lists, boxed numbers), the LeJIT run calls the
# LeValue functions from compiled code, which build compact blocks and
# pass and return raw ints and floats. Results are the same: raw numbers
# returned, dicts and lists read in compiled code, made real when
# returned to the caller or for C code, refcounts of what they hold,
# errors raised, keys of any type, and a call from C (map), which runs
# the CPython path under LeJIT too.
import sys
from capi_lib import capitest


def raw_numbers(n):
    t = 0.0
    k = 0
    for i in range(n):
        t += capitest.norm2(i * 0.5, 1.0)
        k += capitest.incr(i)
    return t, k, type(capitest.norm2(1.0, 2.0)), type(capitest.incr(1))


def args_of_each_kind():
    big = 10 ** 30
    try:
        capitest.incr(big)
    except OverflowError as e:
        over = str(e)
    return (capitest.norm2(3, 4), capitest.incr(True), capitest.point(1, 2.5),
            capitest.norm2(2 ** 40, 0.5), capitest.incr(-7), over)


def rows_read(n):
    rows = capitest.rows(n)
    total = 0.0
    names = []
    for r in rows:
        total += r['id'] + r['score'] + r['tags'][1]
        if r['ok']:
            names.append(r['name'])
        if r['none'] is not None:
            total = -1
    return total, names, len(rows), list(rows[-1]), len(rows[0])


def rows_returned(n):
    return capitest.rows(n)


def points(n):
    t = 0.0
    for i in range(n):
        p = capitest.point(i, i * 0.25)
        t += p['x'] * p['y']
    return t, capitest.point(1, 2)


def lists_of_kinds():
    x = capitest.mixed()
    a, b = x
    return repr(x), [type(v).__name__ for v in a], sum(b), len(a), b[1]


def made_real_for_c(n):
    return capitest.shown(n)


def refcounts():
    s = ''.join(['refcounted'] * 3)
    before = sys.getrefcount(s)
    r = capitest.keep(s)
    held = sys.getrefcount(s) - before
    d, l = r
    same = d['v'] is s and l[0] is s
    del r, d, l
    return held, sys.getrefcount(s) - before, same


def errors(n):
    out = []
    for f, args in ((capitest.fail, ('boom',)), (capitest.silent, ()),
                    (capitest.point, ('x', 1)), (capitest.incr, (1.5,)),
                    (capitest.incr, (n * 0.5,)), (capitest.norm2, (n, []))):
        try:
            f(*args)
            out.append('no error')
        except Exception as e:
            out.append((type(e).__name__, str(e)))
    return out


def keys_of_any_type():
    return (capitest.keyed(1, 'a'), capitest.keyed('s', [1]),
            capitest.keyed((1, 2), None), capitest.keyed('n', 2))


def _stat(name):
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return None
    return lejit._core._stats()[name]


def stays_compact(n):
    # under LeJIT the dicts and lists are blocks read in compiled code,
    # none made real; counted in the second round, once compiled
    for rounds in range(2):
        made, real = _stat('blocks_made'), _stat('blocks_real')
        t = 0.0
        for i in range(n):
            p = capitest.point(i, 0.5)
            t += p['x'] + capitest.norm2(p['y'], 1.0)
            for r in capitest.rows(2):
                t += r['id'] + r['tags'][1]
        counts = [True, 0] if made is None else [
            _stat('blocks_made') - made >= 3 * n, _stat('blocks_real') - real]
    return t, counts


def called_from_c(n):
    return list(map(capitest.incr, range(n))), list(map(capitest.rows, [1, 2]))


CASES = [
    ('raw_numbers', [(10,), (200,)], {}),
    ('args_of_each_kind', [()], {}),
    ('rows_read', [(1,), (30,)], {}),
    ('rows_returned', [(3,)], {}),
    ('points', [(50,)], {}),
    ('lists_of_kinds', [()], {}),
    ('made_real_for_c', [(3,)], {}),
    ('refcounts', [()], {}),
    ('errors', [(3,)], {}),
    ('keys_of_any_type', [()], {}),
    ('called_from_c', [(4,)], {}),
    ('stays_compact', [(20,)], {'checked': 'reads lejit._core._stats'}),
]
