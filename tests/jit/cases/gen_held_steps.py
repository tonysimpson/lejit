# Generators stepped where the compiler holds them in an unusual way: a
# generator the compiled code knows as a constant (a module global), and
# one held both by a local and by a tuple a loop goes over. And a
# generator expression's code called as a function, whose call takes the
# iterator of its argument where the version does that at the call; and
# an unstarted generator whose arguments are written through gi_frame.
import dis, types


def counter(n):
    for i in range(n):
        yield i


KNOWN = counter(10 ** 9)


def known_global(n):
    return [next(KNOWN) * 0 for _ in range(n)]


def known_global_send(n):
    out = []
    for _ in range(n):
        out.append(KNOWN.send(None) * 0)
    return out


def held_twice(n):
    out = []
    for _ in range(n):
        first = counter(2)
        second = counter(3)
        for g in first, second:
            out.append(next(g))
    return out


def held_twice_yield_from(n):
    def outer(k):
        first = counter(k)
        second = counter(k + 1)
        for g in first, second:
            yield from g
    return [list(outer(k)) for k in range(n)]


def genexpr_code_called(n):
    code = (x for x in range(3)).gi_code
    ops = [i.opname for i in dis.get_instructions(code)]
    # where the body takes no iterator, one that isn't can crash CPython
    if ('RETURN_GENERATOR' in ops and
            'GET_ITER' in ops[:ops.index('RETURN_GENERATOR')]):
        objs = (None, 42, [1, 2], iter([3]))
    else:
        objs = (iter([1, 2]), iter([3]))
    out = []
    for _ in range(n):
        for obj in objs:
            try:
                g = types.FunctionType(code, {})(obj)
            except TypeError as e:
                out.append(('made', 'TypeError', str(e)))
                continue
            try:
                out.append(list(g))
            except TypeError as e:
                out.append(('stepped', 'TypeError', str(e)))
    return out


def written_unstarted(n):
    def gen(it):
        for x in it:
            yield x

    def genexpr():
        return (x for x in range(3))

    out = []
    for _ in range(n):
        for obj in ([1, 2], (), None):
            g = gen(range(3))
            g.gi_frame.f_locals['it'] = obj
            try:
                out.append(list(g))
            except TypeError as e:
                out.append(('TypeError', str(e)))
            g = genexpr()
            g.gi_frame.f_locals['.0'] = obj
            try:
                out.append(list(g))
            except TypeError as e:
                out.append(('TypeError', str(e)))
    return out


CASES = [
    ('known_global', [(3,), (50,)], {}),
    ('known_global_send', [(3,), (50,)], {}),
    ('held_twice', [(3,), (50,)], {}),
    ('held_twice_yield_from', [(3,), (20,)], {}),
    ('genexpr_code_called', [(1,), (20,)], {}),
    ('written_unstarted', [(1,), (20,)], {}),
]
