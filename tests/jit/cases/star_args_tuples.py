# f(a, *t) and (a, *t) with t an exact tuple: the tuple CPython makes
# through a list is made at once (pycompiler.c:tuple_after_items); anything
# else goes through the list as CPython's does.


def gather(*args):
    return args


class Tup(tuple):
    def __iter__(self):
        return iter((9,))


class Holder:
    def __init__(self, callback, args):
        self._callback = callback
        self._args = args

    def run(self):
        # asyncio's Handle._run
        return gather(self._callback, *self._args)


def calls(n):
    out = []
    empty = ()
    for i in range(n):
        t = (i, 'x', None)
        out.append(gather(i, *t))
        out.append(gather(i, i + 1, *t))
        out.append(gather(i, *empty))
        out.append(gather(i, *[i, 2]))
        out.append(gather(i, *Tup((1, 2))))
        out.append(gather(i, *(j for j in range(2))))
        out.append(gather([i], *({'k': i},)))
        out.append(Holder(len, ([i],)).run())
        out.append(Holder(len, ()).run())
        r = gather(*t)
        out.append((r, r is t))
    return out


def displays(n):
    out = []
    for i in range(n):
        t = (i, 2)
        a = (i, *t)
        b = (*t,)
        c = (*(),)
        d = (i, [i], *t)
        out.append((a, b, c, d, b is t, c is (), type(b)))
        out.append((i, *Tup((5,))))
        out.append((i, *'ab'))
    return out


def errors(n):
    out = []
    for i in range(n):
        for bad in (1, None):
            try:
                out.append(gather(i, *bad))
            except TypeError as e:
                out.append(str(e))
            try:
                out.append((i, *bad))
            except TypeError as e:
                out.append(str(e))
    return out


CASES = [
    ('calls', [(3,)], {}),
    ('displays', [(3,)], {}),
    ('errors', [(2,)], {}),
]
