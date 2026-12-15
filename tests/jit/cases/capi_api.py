# LeJIT's experimental C API (src/include/lejit_capi.h), through the test
# extension tests/jit/capi/capitest.c: the plain run takes the CPython
# path (real dicts and lists, boxed numbers), the LeJIT run calls the
# LeValue functions from compiled code, which build compact blocks and
# pass and return raw ints and floats. Results are the same: raw numbers
# returned, dicts and lists read in compiled code, made real when
# returned to the caller or for C code, refcounts of what they hold,
# errors raised, keys of any type, and a call from C (map), which runs
# the CPython path under LeJIT too. The readers read dicts and lists
# passed in (blocks under LeJIT, not made real) and results of the
# builders, raw numbers as they are; a dict passed in and changed by C is
# seen changed; LeObject_Call calls Python in real mode and puts the mode
# back. Typed functions (LE_FUNC, LE_MODULE_FUNC, LE_METHOD) give the same
# results, conversions and errors called directly from compiled code as
# through their CPython entries.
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


def readers(n):
    out = []
    for i in range(n):
        p = capitest.point(i, 0.5)
        out.append((capitest.sumxy(p), capitest.get(p, 'x'),
                    capitest.gets(p, 'y')))
    d = {'x': 1, 'y': 2.5, 's': 'str', 'n': None, 'b': True, 'l': [1, 2]}
    rows = capitest.rows(3)
    out.append((capitest.sumxy(d), capitest.items(d), capitest.get(d, 'l'),
                capitest.items(capitest.point(3, 4)), capitest.size(rows),
                capitest.items(capitest.nth(rows, 1)),
                capitest.get(capitest.nth(rows, 2), 'tags'),
                capitest.size([]), capitest.items({}), d))
    return out


def reader_errors():
    out = []
    for f, args in ((capitest.get, ({'a': 1}, 'z')),
                    (capitest.get, (capitest.point(1, 2), 'z')),
                    (capitest.get, ({'a': 1}, [])),
                    (capitest.get, ({'a': 1}, (1, 2))),
                    (capitest.gets, (capitest.point(1, 2), 'zz')),
                    (capitest.nth, ([1, 2], 2)),
                    (capitest.nth, (capitest.rows(1), -1)),
                    (capitest.sumxy, ({'x': 1},)),
                    (capitest.sumxy, ({'x': 'a', 'y': 1},)),
                    (capitest.missing, ({'a': 1},)),
                    (capitest.missing, (capitest.point(1, 2),)),
                    (capitest.size, ({'a': 1},))):
        try:
            out.append(('ok', f(*args)))
        except Exception as e:
            out.append((type(e).__name__, str(e)))
    return out


def conversions():
    lists = [[7, 8], [0.5], ['\xe9t\xe9'], [None], [{'a': 1}], [2 ** 70],
             [True], [-3, 'x'], [[1.5]]]
    out = [capitest.conv(l, 0) for l in lists]
    a, b = capitest.mixed()
    out += [capitest.conv(a, i) for i in range(4)]
    out += [capitest.conv(b, i) for i in range(2)]
    return out


def forms(n):
    # dicts and lists of each form the header reads in place: int keys, a
    # deleted key, many str keys, repeats, empty
    out = []
    for r in range(n):
        ints = {i: i * 2 for i in range(20)}
        del ints[3]
        wide = {}
        for i in range(40):
            wide['k%d' % i] = i * 0.5
        mixed = {'a': 1, 2: 'b', (3, 4): 5.5}
        rep = [0.5] * 4
        reps = ['s'] * 3
        out.append((capitest.get(ints, 7), capitest.get(ints, 19),
                    capitest.items(ints)[:4], capitest.size(rep),
                    capitest.nth(rep, 3), capitest.nth(reps, 2),
                    capitest.get(wide, 'k39'), capitest.gets(wide, 'k0'),
                    len(capitest.items(wide)), capitest.get(mixed, 2),
                    capitest.get(mixed, (3, 4)), capitest.gets(mixed, 'a'),
                    capitest.items(mixed), capitest.conv(rep, 0),
                    capitest.copy(ints)[19], capitest.size([])))
    errs = []
    for f, args in ((capitest.get, ({1: 2, 3: 4}, 5)),
                    (capitest.get, ({1: 2}, 1.0)),
                    (capitest.get, ({1: 2}, True)),
                    (capitest.gets, ({'a': 1, 'b': 2}, 'c')),
                    (capitest.nth, ([0] * 3, 3))):
        try:
            errs.append(('ok', f(*args)))
        except Exception as e:
            errs.append((type(e).__name__, str(e)))
    return out, errs


def arg_changed(n):
    out = []
    for i in range(n):
        d = {'a': i}
        e = capitest.add(d, i * 2)
        out.append((d['a'], d['added'], len(d), e is d, list(d)))
    p = capitest.point(1, 2)
    capitest.add(p, 9)
    return out, p


def copies():
    return (capitest.copy({'a': 1, 'b': 'x', 'c': 2.5}),
            capitest.copy(capitest.point(1, 2)),
            capitest.copy(capitest.rows(1)[0]))


def _callback(x):
    p = capitest.point(x, 1)
    return p['x'] + len(capitest.rows(2))


def calls(n):
    return ([capitest.call(_callback, i) for i in range(n)],
            capitest.call(capitest.incr, 4), capitest.call(len, [1, 2]))


def readers_stay_compact(n):
    # the reads make nothing real: counted in the second round
    for rounds in range(2):
        real = _stat('blocks_real')
        t = 0.0
        for i in range(n):
            p = capitest.point(i, 0.5)
            t += capitest.sumxy(p) + capitest.get(p, 'y')
            rows = capitest.rows(2)
            t += capitest.size(rows) + capitest.get(capitest.nth(rows, 1), 'id')
        counts = 0 if real is None else _stat('blocks_real') - real
    return t, counts


def _error(f, *args):
    try:
        f(*args)
    except Exception as e:
        return type(e).__name__, str(e)
    return None


def typed(n):
    # typed functions: numbers in registers, results of each kind
    t = 0.0
    k = 0
    v = capitest.vec(3.0, 4.0)
    for i in range(n):
        t += capitest.dist(i * 0.5, 1.0) + capitest.dist(i, 2)
        k += capitest.tadd(i, -3) + capitest.tclamp(i, 5)
        k += capitest.tsix(i, 1, 2, 3, 4, 5)
        t += capitest.thalf(i) + capitest.ttrunc(i * 0.75)
        t += v.vnorm() + v.vdot(i, 0.5) + capitest.troot(float(i))
        t += capitest.tfield({'x': i * 0.25}, 'x')
        t += capitest.ldist(i, 1.0) + v.lvnorm()
    return (t, k, type(capitest.thalf(4)), type(capitest.thalf(3)),
            type(capitest.ttrunc(2.5)), capitest.tadd(True, 2 ** 40),
            capitest.tclamp(False, 1), capitest.dist(2 ** 40, 0))


def typed_objects(n):
    out = []
    for i in range(n):
        d = {'a': i}
        out.append((capitest.tobj(d, 0) is d, capitest.tobj(d, 1),
                    capitest.tobj(None, 2), capitest.tobj(None, 3 + i)))
    v = capitest.vec(1.0, 2.0)
    before = sys.getrefcount(v)
    for i in range(n):
        v.vnorm()
        v.vdot(1.0, i)
    return out, type(v).__name__, sys.getrefcount(v) - before


def typed_errors(n):
    out = []
    for i in range(n):
        out.append((_error(capitest.troot, -1.0 - i),
                    _error(capitest.tfield, {'x': 1.0}, 'y'),
                    _error(capitest.tfield, {'x': 'no'}, 'x'),
                    _error(capitest.tsilent)))
    v = capitest.vec(1.0, 2.0)
    return (out, _error(capitest.dist, 1.0),
            _error(capitest.dist, 'a', 1.0),
            _error(capitest.tadd, 1.5, 1), _error(capitest.tadd, 2 ** 70, 1),
            _error(capitest.tclamp, 2 ** 31, 1),
            _error(capitest.tclamp, -2 ** 31 - 1, 1),
            capitest.tclamp(-2 ** 31, 1), capitest.tclamp(2 ** 31 - 1, 1),
            _error(capitest.dist, 10 ** 400, 1.0),
            _error(v.vdot, 1.0), _error(capitest.Vec.vnorm, 3))


def typed_kinds_change(n):
    # the same call site given an int, then a float, then a str
    out = []
    for x in [1, 2.5, True, 'x', 3] * n:
        out.append(_error(capitest.dist, x, 0.0) or capitest.dist(x, 0.0))
    return out


def kept_strs(n):
    # strs compiled code makes and keeps, as blocks or the str table's,
    # passed to LeValue functions as arguments, keys and values, and
    # returned by them
    out = []
    for i in range(n):
        k = 'key%d' % (i % 3)
        v = 'val%d' % i
        d = {k: v, 'w%d' % i: [v, k + 'x']}
        e = capitest.keyed(k, v)
        r = capitest.call(_same, v)
        out.append((capitest.get(d, k), capitest.gets(d, k),
                    capitest.items(d), capitest.get(e, k), e, r, r is v,
                    capitest.conv([v], 0), capitest.copy(d),
                    capitest.get(d, 'w%d' % i)[1] == k + 'x'))
    return out


def _same(x):
    return x


CASES = [
    ('kept_strs', [(1,), (30,)], {}),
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
    ('readers', [(1,), (30,)], {}),
    ('reader_errors', [()], {}),
    ('conversions', [()], {}),
    ('forms', [(1,), (20,)], {}),
    ('arg_changed', [(1,), (20,)], {}),
    ('copies', [()], {}),
    ('calls', [(3,)], {}),
    ('readers_stay_compact', [(20,)], {'checked': 'reads lejit._core._stats'}),
    ('typed', [(1,), (30,)], {}),
    ('typed_objects', [(1,), (20,)], {}),
    ('typed_errors', [(1,), (10,)], {}),
    ('typed_kinds_change', [(1,), (10,)], {}),
]
