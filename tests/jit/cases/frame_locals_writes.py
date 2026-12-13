# A compiled frame's locals read and written through its frame object's
# f_locals while it runs, as CPython sees them: where f_locals is a
# frame-locals proxy (PEP 667) a write is the frame's, elsewhere it is a
# dict that the frame never reads back. Each case checks both by matching
# the interpreter without LeJIT.
import ctypes
import sys


def written_then_read(a):
    x = a
    sys._getframe().f_locals['x'] = a * 10
    return x


def kept_then_changed(a):
    x = a
    d = sys._getframe().f_locals
    x = a + 1
    return d['x'], x


def updated(a):
    x = a
    y = a + 1
    sys._getframe().f_locals.update({'x': 5, 'y': 6})
    return x, y


def set_default_and_pop(a):
    x = a
    d = sys._getframe().f_locals
    d.setdefault('x', 9)
    return x, sorted(k for k in d if k != 'd')


def caller_written(a):
    x = a
    set_callers_x(a * 3)
    return x


def set_callers_x(v):
    sys._getframe(1).f_locals['x'] = v


def written_in_loop(n):
    total = 0
    for i in range(n):
        x = i
        if i == 2:
            sys._getframe().f_locals['x'] = 100
        total += x
    return total


def written_through_kept_proxy(n):
    # the same f_locals each round, so its type is known after the first
    x = -1
    d = sys._getframe().f_locals
    total = 0
    for i in range(n):
        d['x'] = i
        total = total * 10 + x
    return total


def written_after_list_store(items, n):
    # a store into a list, whose type is known, then one through f_locals
    x = 0
    d = sys._getframe().f_locals
    total = 0
    for i in range(n):
        items[0] = i
        d['x'] = items[0] * 2
        total = total * 10 + x
    return total, items


def extra_key_deleted(n):
    x = n
    d = sys._getframe().f_locals
    d['extra'] = 1
    del d['extra']
    d['x'] = n + 1
    return x, 'extra' in d


# a list local compiled code keeps virtual, which the proxy can't read,
# goes on in ceval with the write
def written_beside_a_list(n):
    x = -1
    out = []
    for i in range(n):
        sys._getframe().f_locals['x'] = i
        out.append(x)
    return out



# a cell's contents: read, written by the frame itself and by a callee
# (the closure called before the frame goes on sees the write at once)
def cell_read(a):
    c = a * 2

    def inner():
        return c
    return sys._getframe().f_locals['c'], inner()


def cell_written(a):
    c = a

    def inner():
        return c
    sys._getframe().f_locals['c'] = a + 100
    return inner(), c


def cell_written_by_callee(a):
    c = a

    def inner():
        return c
    set_callers('c', a + 100, inner)
    return inner(), c


def set_callers(name, v, closure):
    sys._getframe(1).f_locals[name] = v
    return closure()


# a write into the locals dict taken into the caller's frame by the C
# API, where it has PyFrame_LocalsToFast
_locals_to_fast = getattr(ctypes.pythonapi, 'PyFrame_LocalsToFast', None)
if _locals_to_fast is not None:
    _locals_to_fast.argtypes = [ctypes.py_object, ctypes.c_int]
    _locals_to_fast.restype = None


def locals_to_fast(a):
    x = a
    write_callers_dict('x', a * 3)
    return x


def cell_locals_to_fast(a):
    c = a

    def inner():
        return c
    write_callers_dict('c', a * 5)
    return c, inner()


def written_by_or(a):
    # the write is made by the proxy's in-place or, an operator's call
    x = a
    p = sys._getframe().f_locals
    p |= {'x': a * 7}
    return x


def written_beside_a_closure(a):
    # a cell that has made a closure over it, then a call out that writes
    x = a
    c = a
    g = lambda: c
    write_callers_dict('x', a * 3)
    return x, g()


def write_callers_dict(name, v):
    if _locals_to_fast is not None:
        f = sys._getframe(1)
        f.f_locals[name] = v
        _locals_to_fast(f, 0)


def write_frames(f, name, v):
    # the frame's own write: the proxy's, or the dict's put back
    f.f_locals[name] = v
    if _locals_to_fast is not None:
        _locals_to_fast(f, 0)


def write_caller(name, v):
    write_frames(sys._getframe(1), name, v)


def _writes_own(n):
    for i in range(n):
        x = i
        write_caller('x', i * 10)
        yield x
        yield x + 1


def gen_body_written(n):
    out = []
    for v in _writes_own(n):
        out.append(v)
    return out


def _same(v):
    return v


def gen_body_written_from_c(n):
    # stepped by map's C code, not compiled into its consumer
    return list(map(_same, _writes_own(n)))


def _called_from_body(i):
    x = i
    write_caller('x', i * 10)
    return x


def _calls_out(n):
    for i in range(n):
        yield _called_from_body(i)


def gen_callee_written(n):
    out = []
    for v in _calls_out(n):
        out.append(v)
    return out


def _paused(n):
    for i in range(n):
        x = i
        yield 0
        yield x


def paused_gen_written(n):
    g = _paused(n)
    out = []
    for i in range(n):
        next(g)
        write_frames(g.gi_frame, 'x', i * 10)
        out.append(next(g))
    return out


def gen_written_then_closed(n):
    g = _writes_own(n)
    out = [next(g), next(g), next(g)]
    g.close()
    return out, g.gi_frame is None


def _nested_writes(n, depth):
    # recursive, so not compiled into its consumer: stepped by compiled
    # code, on a stack of its own where that is built
    for i in range(n):
        x = i
        write_caller('x', i * 10)
        yield x
        yield _called_from_body(i)
    if depth:
        yield from _nested_writes(n, depth - 1)


def nested_gen_written(n):
    out = []
    for v in _nested_writes(n, 2):
        out.append(v)
    return out


class _Step:
    def __await__(self):
        yield 'step'


async def _coro_writes(n):
    total = 0
    for i in range(n):
        x = i
        write_caller('x', i * 10)
        await _Step()
        total += x
    return total


def coro_body_written(n):
    c = _coro_writes(n)
    steps = 0
    try:
        while True:
            c.send(None)
            steps += 1
    except StopIteration as e:
        return steps, e.value


GEN_SNAPSHOT_WHY = (
    'A frame of a generator compiled into its loop is a snapshot '
    'owned by no generator (accepted, Tony 9 Dec 2026)')

CASES = [
    ('written_then_read', "[(1,), (2,)]", {}),
    ('kept_then_changed', "[(1,), (2,)]", {}),
    ('updated', "[(1,)]", {}),
    ('set_default_and_pop', "[(1,)]", {}),
    ('caller_written', "[(2,)]", {}),
    ('written_in_loop', "[(5,)]", {}),
    ('written_through_kept_proxy', "[(5,)]", {}),
    ('written_after_list_store', "[([0], 5)]", {}),
    ('extra_key_deleted', "[(3,)]", {}),
    ('written_beside_a_list', "[(5,)]", {}),
    ('cell_read', "[(1,), (2,)]", {}),
    ('cell_written', "[(1,), (2,)]", {}),
    ('cell_written_by_callee', "[(1,), (2,)]", {}),
    ('locals_to_fast', "[(1,), (2,)]", {}),
    ('cell_locals_to_fast', "[(1,), (2,)]", {}),
    ('written_by_or', "[(1,), (2,)]", {}),
    ('written_beside_a_closure', "[(1,), (2,)]", {}),
    ('gen_body_written', "[(3,)]", {'xfail': GEN_SNAPSHOT_WHY}),
    ('gen_body_written_from_c', "[(3,)]", {}),
    ('gen_callee_written', "[(3,)]", {
        'xfail': "a write to a running frame's locals, made while it waits "
                 "in a call ceval can't take over (a generator body "
                 "compiled into its consumer's loop), is not seen by the frame"}),
    ('paused_gen_written', "[(3,)]", {}),
    ('gen_written_then_closed', "[(3,)]", {}),
    ('coro_body_written', "[(3,)]", {}),
    ('nested_gen_written', "[(3,)]", {}),
]
