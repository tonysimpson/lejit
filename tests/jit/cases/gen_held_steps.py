# Generators stepped where the compiler holds them in an unusual way: a
# generator the compiled code knows as a constant (a module global), and
# one held both by a local and by a tuple a loop goes over.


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


CASES = [
    ('known_global', [(3,), (50,)], {}),
    ('known_global_send', [(3,), (50,)], {}),
    ('held_twice', [(3,), (50,)], {}),
    ('held_twice_yield_from', [(3,), (20,)], {}),
]
