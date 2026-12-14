# str views (slices, strip, partition, split items, lower and upper) cross
# calls virtual: into an inlined body, which shares them, and into a
# separately compiled call, which shares an identity word with the caller.
# Made real on both sides, a view is one object, as CPython's one slice is;
# a view of a view taking all of it is that view. A view returned, held
# while a C call or a compiled call that doesn't take it runs Python, read
# from a frame there, or kept after its source string's last name is gone
# keeps its value. A view a callee was given, returned or passed on to
# another, is the caller's. Too many views for one call's words are made
# real first.
import gc, sys
from not_inlined import not_inlined

TEXTS = ['  key = some value here  ', 'caf\xe9 = cr\xe8me ', '日本 = 語 ',
         'emoji \U0001f600 = x\U0001f600 ', 'a=b', ' = ']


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
def strip_far(w):
    return w.strip()


@not_inlined
def slice_far(s):
    return s[2:7].strip()


def same(out):
    return [out[i] is out[i + 1] for i in range(0, len(out) - 1, 2)]


def inlined(texts):
    res = []
    for s in texts:
        out = []
        w = s[1:6]
        n = keep(out, w)
        out.append(w)
        k = s.strip()
        n += keep(out, k)
        out.append(k)
        res.append((n, out, same(out)))
    return res


def far(texts):
    res = []
    for s in texts:
        out = []
        w = s[1:6]
        n = keep_far(out, w)
        out.append(w)
        k = s.strip()
        n += length_far(k)
        out.append(k)
        out.append(k)
        u = s.lower()
        n += keep_far(out, u)
        out.append(u)
        res.append((n, out, same(out)))
    return res


def caller_first(texts):
    # the callee only reads it; the caller makes it, twice
    res = []
    for s in texts:
        w = s[2:]
        n = length_far(w)
        out = [w, w]
        res.append((n, out, same(out)))
    return res


def whole_child(texts):
    # c takes all of p, so CPython's c is p, whichever is made first
    res = []
    for s in texts:
        p = s[1:-1]
        c = p[:]
        out = []
        keep_far(out, c)
        out.append(p)
        d = s[2:-2]
        e = d.strip()
        keep_far(out, d)
        out.append(e)
        res.append((out, same(out), c is p, e is d or e == d))
    return res


def returned(texts):
    res = []
    for s in texts:
        r = slice_far(s)
        t = strip_far(s[1:-1])
        i = ident_far(s[1:4])
        out = [r, r, t, t, i, i]
        res.append((len(r), r, t, i, same(out)))
    return res


def peek(name):
    return sys._getframe(2).f_locals[name]


@not_inlined
def peek_far(name):
    return sys._getframe(1).f_locals[name]


def held_c(texts):
    # sorted() runs the key in Python while the views wait
    res = []
    for s in texts:
        w = s[1:5]
        k, sep, v = s.partition('=')
        keys = sorted([2, 1], key=lambda x: (peek('w'), peek('k')))
        res.append((keys, w, k, v, peek_far('v'), peek_far('w') == w))
    return res


def held_compiled(texts):
    res = []
    for s in texts:
        w = s[2:6]
        u = s.upper()
        n = length_far(s)
        res.append((n, w, u, peek_far('w'), peek_far('u')))
    return res


def split_items(texts):
    res = []
    for s in texts:
        out = []
        for word in s.split():
            keep_far(out, word)
            out.append(word)
        res.append((out, same(out)))
    return res


def source_gone(n):
    res = []
    for i in range(n):
        s = ('xy' * (i + 3)) + str(i) + ' tail '
        w = s[1:-2]
        p = s.partition(' ')[2]
        del s
        gc.collect()
        junk = ['%d-%d' % (i, j) for j in range(50)]
        res.append((length_far(w), w, p.strip(), len(junk)))
    return res


@not_inlined
def many_far(a, b, c, d, e, f, g, h, i, j):
    return [a, b, c, d, e, f, g, h, i, j]


def many(texts):
    res = []
    for s in texts:
        vs = [s[k:] for k in range(10)]
        r = many_far(s[0:], s[1:], s[2:], s[3:], s[4:], s[5:], s[6:],
                     s[7:], s[8:], s[9:])
        res.append((r, vs == r))
    return res


@not_inlined
def mid_far(out, w, t):
    # passes on what its caller shares, and returns it and views of it
    a = ident_far(w)
    b = strip_far(t)
    keep_far(out, t[1:])
    return a, b, t, w[1:]


def passed_on(texts):
    res = []
    for s in texts:
        out = []
        w = s[1:7]
        t = s.partition('=')[2]
        a, b, t2, w1 = mid_far(out, w, t)
        out += [a, w, t2, t]
        res.append((a, b, t2, w1, out, same(out), w1 == w[1:]))
    return res


@not_inlined
def raises_far(w):
    raise ValueError(w)


def raised(texts):
    res = []
    for s in texts:
        w = s[1:4]
        try:
            raises_far(w)
        except ValueError as e:
            res.append((e.args[0], e.args[0] is w))
    return res


CASES = [
    ('inlined', [(TEXTS,)], {}),
    ('far', [(TEXTS,)], {}),
    ('caller_first', [(TEXTS,)], {}),
    ('whole_child', [(TEXTS,)], {}),
    ('returned', [(TEXTS,)], {}),
    ('held_c', [(TEXTS,)], {}),
    ('held_compiled', [(TEXTS,)], {}),
    ('split_items', [(TEXTS,)], {}),
    ('source_gone', [(20,)], {}),
    ('many', [(TEXTS,)], {}),
    ('raised', [(TEXTS,)], {}),
    ('passed_on', [(TEXTS,)], {}),
]
