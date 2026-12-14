# Slices of an exact bytes are views (pbytesobject.c), made only when
# something other than len, an index, a slice or == and != reads them: the
# identities bytes_subscript gives (the bytes itself when nothing is taken
# off, the shared b'' and cached single bytes, a view of a view taking all
# of it is that view), bounds clipped and negative, subclasses, and errors.
# Views cross calls as str views do: into an inlined body, which shares
# them, and into a separately compiled call, sharing an identity word, so
# both sides made real are one object; returned, held across calls that
# run Python, read from a frame there, and kept after their source's last
# name is gone.
import gc, sys
from not_inlined import not_inlined


class B(bytes):
    pass


DATA = [b'', b'a', b'GET /index.html HTTP/1.1\r\n', b'\x00\xff\x80abc\r\n',
        bytes(range(256)), b'  spaced  ']
BOUNDS = [(None, None), (0, None), (1, None), (None, -1), (2, 5), (-3, None),
          (5, 2), (0, 1), (100, 200), (-100, 3), (1, 2)]


def slices(datas):
    out = []
    for d in datas:
        for i, j in BOUNDS:
            w = d[i:j]
            out.append((w, len(w), w == d, w != b'', w is d, w is d[i:j]))
            if len(w) > 1:
                out.append((w[0], w[-1], w[1:], w[:-1], w[:] is w,
                            w[0:len(w)] is w, w[1:][0], w == d[i:j]))
    return out


def single_bytes(datas):
    out = []
    for d in datas:
        for k in range(len(d)):
            w = d[k:k + 1]
            out.append((w, w is d[k:k + 1], w == b'a'))
    return out


def subclass(n):
    d = B(b'hello world')
    out = []
    for i in range(n):
        w = d[0:]
        out.append((w, type(w).__name__, w is d, d[1:3], d[1:3] == b'el'))
    return out


def errors(n):
    out = []
    d = b'abc'
    for i in range(n):
        try:
            d[3 + i]
        except IndexError as e:
            out.append(str(e))
        w = d[1:]
        try:
            w[5]
        except IndexError as e:
            out.append(str(e))
        out.append((w[-1], w[-2]))
    return out


def keep(out, w):
    out.append(w)
    return len(w)


@not_inlined
def keep_far(out, w):
    out.append(w)
    return len(w)


@not_inlined
def length_far(w):
    return len(w)


@not_inlined
def ident_far(w):
    return w


@not_inlined
def head_far(d):
    return d[0:4]


@not_inlined
def tail_far(w):
    return w[1:]


def same(out):
    return [out[i] is out[i + 1] for i in range(0, len(out) - 1, 2)]


def crossing(datas):
    res = []
    for d in datas:
        out = []
        w = d[1:6]
        n = keep(out, w)
        out.append(w)
        v = d[2:]
        n += keep_far(out, v)
        out.append(v)
        u = d[:-1]
        n += length_far(u)
        out.append(u)
        out.append(u)
        p = d[1:-1]
        c = p[:]
        keep_far(out, c)
        out.append(p)
        r = head_far(d)
        t = tail_far(d[1:])
        i = ident_far(d[0:2])
        out += [r, r, t, t, i, i]
        res.append((n, out, same(out), c is p))
    return res


@not_inlined
def peek_far(name):
    return sys._getframe(1).f_locals[name]


def held(datas):
    res = []
    for d in datas:
        w = d[1:5]
        keys = sorted([2, 1], key=lambda x: peek_far('w'))
        n = length_far(d)
        res.append((keys, n, w, peek_far('w')))
    return res


def source_gone(n):
    res = []
    for i in range(n):
        d = (b'xy' * (i + 3)) + bytes([i]) + b' tail'
        w = d[1:-2]
        del d
        gc.collect()
        junk = [b'%d-%d' % (i, j) for j in range(50)]
        res.append((length_far(w), w, w[1:3] == b'yx', len(junk)))
    return res


def ord_and_repeat(datas):
    # ord() reads a view's byte, and * repeats it, without making it real
    out = []
    for d in datas:
        for k in range(-3, len(d) + 2):
            w = d[k:k + 1]
            try:
                out.append(ord(w))
            except TypeError as e:
                out.append(str(e))
            try:
                out.append(ord(d[k:k + 2]))
            except TypeError as e:
                out.append(str(e))
            out.append((w * 3, w * 0, w * -1, w * 1 is w, w * 1 is d[k:k + 1],
                        d[k:] * 1 is d[k:], d[:] * 1 is d, d[k:] * 2))
        out.append(ord(d[:1]) if d else None)
    return out


def moving_bounds(datas):
    # bounds known only at run time, inside and outside the length
    out = []
    for d in datas:
        n = len(d)
        for i in range(-n - 2, n + 3, 2):
            for j in (i - 1, i, i + 1, i + 3, n, n + 5, -1):
                w = d[i:j]
                out.append((w, len(w), d[i:], d[:j]))
    return out


CASES = [
    ('slices', [(DATA,)], {}),
    ('single_bytes', [(DATA[2:4],)], {}),
    ('subclass', [(5,)], {}),
    ('errors', [(3,)], {}),
    ('crossing', [(DATA,)], {}),
    ('held', [(DATA,)], {}),
    ('source_gone', [(20,)], {}),
    ('ord_and_repeat', [(DATA,)], {}),
    ('moving_bounds', [(DATA[:4],)], {}),
]
