# A loop head past its merge point's cap, where a dead local holds a
# virtual value live state holds too: another local, a list item, or the
# value stack, from the load to the store of 'text = text + ...'. The
# value stays virtual there, as live state keeps it in every state
# anyway; frame reads, tracebacks and a hand-off see CPython's values.
# 's += x' on a str that comes in real, held elsewhere or not, interned,
# or a str subclass, gives CPython's results, and appends stay linear:
# the budget cases fail if each append copies the whole string.
import sys
import time

from not_inlined import not_inlined


class Obj:
    def meth(self):
        return 1


def _past_cap(fn):
    """whether a loop head of fn has passed its cap (True run plainly)"""
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started or \
            not hasattr(lejit._core, '_merge_capped'):
        return True
    return any(c[2] for c in lejit._core._merge_capped(fn.__code__).values())


# the bits of i give each pass's state its own dead locals' kinds
def local_alias(n):
    out = []
    b = None
    for i in range(n):
        out.append(b)
        if i & 1:
            chars = [i]
            add = chars.append
            add(i + 1)
        if i & 2:
            pair = (i, str(i))
            out.append(pair[1])
        if i & 4:
            m = Obj().meth
            out.append(m())
        if i & 8:
            out.append('x')
        a = (i, str(-i))
        b = a
    return out, _past_cap(local_alias)


def list_alias(n):
    out = []
    held = [None]
    for i in range(n):
        out.append(held[0])
        if i & 1:
            chars = [i]
            add = chars.append
            add(i + 1)
        if i & 2:
            pair = (i, str(i))
            out.append(pair[1])
        if i & 4:
            m = Obj().meth
            out.append(m())
        if i & 8:
            out.append('x')
        a = (i, [i])
        held = [a]
    return out, _past_cap(list_alias)


# 'text' is dead from its load to its store; on 3.12+ the comprehension's
# loop head lies between them
def stack_alias(words):
    out = []
    text = ''
    for i, w in enumerate(words):
        if i & 1:
            chars = [i]
            add = chars.append
            add(i + 1)
        if i & 2:
            pair = (i, str(i))
            out.append(pair[1])
        if i & 4:
            m = Obj().meth
            out.append(m())
        text += w
        text = text + ''.join([c.upper() for c in w if c != 'e'])
        out.append(len(text))
    return out, text


WORDS = ['alpha', 'beta', 'gamma', 'delta', 'epsilon', 'zeta', 'eta',
         'theta', 'iota', 'kappa', 'lambda', 'mu'] * 6


def frame_read(n):
    out = []
    b = None
    for i in range(n):
        if i & 1:
            chars = [i]
            add = chars.append
            add(i + 1)
        if i & 2:
            pair = (i, str(i))
            out.append(pair[1])
        if i & 4:
            m = Obj().meth
            out.append(m())
        # a virtual value read from a running frame is shown through a
        # proxy that dies with the frame
        loc = sys._getframe().f_locals
        out.append(repr((loc.get('a'), loc.get('b'), loc.get('held'))))
        a = (i, str(i))
        b = a
        held = [a, i]
    return out


def traceback_read(n):
    out = []
    b = None
    for i in range(n):
        if i & 1:
            chars = [i]
            add = chars.append
            add(i + 1)
        if i & 2:
            pair = (i, str(i))
            out.append(pair[1])
        if i & 4:
            m = Obj().meth
            out.append(m())
        try:
            if i % 3 == 0:
                raise ValueError(i)
        except ValueError as e:
            loc = e.__traceback__.tb_frame.f_locals
            out.append((loc.get('a'), loc.get('b'), loc.get('held')))
        a = (i, str(i))
        b = a
        held = [a, i]
    return out


@not_inlined
def _start(tracer, i, k):
    if i == k:
        sys._getframe(1).f_trace = tracer
        sys.settrace(tracer)


def _tracer(frame, event, arg):
    return _tracer


def handed_off(n, k):
    out = []
    b = None
    try:
        for i in range(n):
            if i & 1:
                chars = [i]
                add = chars.append
                add(i + 1)
            if i & 2:
                pair = (i, str(i))
                out.append(pair[1])
            if i & 4:
                m = Obj().meth
                out.append(m())
            _start(_tracer, i, k)
            out.append(b)
            a = (i, str(i))
            b = a
            held = [a]
        out.append(held)
    finally:
        sys.settrace(None)
    return out


def grow(s, pieces):
    for p in pieces:
        s += p
    return s


def grow_aliased(s, pieces):
    keep = []
    for p in pieces:
        keep.append(s)
        s += p
    return s, keep, [k is s for k in keep]


def real_arg(n):
    pieces = ['p%d,' % i for i in range(n)]
    s = ''.join(['st', 'art'])
    r = grow(s, pieces)
    empty = ''.join(['ab', 'c'])
    return r, s, grow(empty, []) is empty, grow(empty, ['']) is empty


def real_arg_aliased(n):
    pieces = ['p%d,' % i for i in range(n)]
    s = ''.join(['st', 'art'])
    r, keep, same = grow_aliased(s, pieces)
    return r, s, keep, same, keep[0] is s


def interned(n):
    pieces = ['p%d,' % i for i in range(n)]
    r = grow('start', pieces)
    s = sys.intern(''.join(['ke', 'y']))
    t = grow(s, pieces)
    return r, t, 'start', s, s is sys.intern('key')


class S(str):
    pass


def subclass(n):
    pieces = ['p%d,' % i for i in range(n)]
    s = S('start')
    r = grow(s, pieces)
    return r, type(r).__name__, s, type(s).__name__, \
        type(grow(S('x'), [])).__name__


def _best(fn, *args):
    best = None
    for _ in range(3):
        t = time.perf_counter()
        fn(*args)
        t = time.perf_counter() - t
        best = t if best is None or t < best else best
    return best


# 16 times the appends must take well under 16 * 16 times as long
def appends_linear():
    small = ['p%d,' % (i % 10) for i in range(2000)]
    big = small * 16
    s = ''.join(['st', 'art'])
    grow(s, small)
    grow(s, big)
    return _best(grow, s, big) < 48 * _best(grow, s, small)


ESCAPES = {'"': '\\"', '\\': '\\\\', '\n': '\\n'}


def enc_str(s, text, before, after):
    text += before
    n = len(s)
    start = 0
    i = 0
    while i < n:
        c = s[i]
        if c in ESCAPES:
            text += s[start:i]
            text += ESCAPES[c]
            start = i + 1
        i += 1
    text += s[start:] if start else s
    return text + after


def enc_value(o, text):
    t = type(o)
    if t is str:
        return enc_str(o, text, '"', '"')
    if t is int:
        return text + str(o)
    if t is dict:
        text += '{'
        before = '"'
        for key in o:
            text = enc_str(key, text, before, '": ')
            text = enc_value(o[key], text)
            before = ', "'
        return text + '}'
    if t is list:
        text += '['
        first = True
        for value in o:
            if first:
                first = False
            else:
                text += ', '
            text = enc_value(value, text)
        return text + ']'
    return text + 'null'


def _doc(n):
    return [{'k%d' % i: 'v "%d"\n' % i, 'n': i, 'l': [i, None]}
            for i in range(n)]


# the text passed down through the encoder's calls grows in place: CPython
# copies it at each append here (the caller holds it too), so only
# LeJIT's time is checked
def encoder_linear():
    lejit = sys.modules.get('lejit')
    small, big = _doc(200), _doc(3200)
    r = enc_value(small, '')
    if lejit is None or not lejit._started:
        return len(r)
    enc_value(big, '')
    ok = _best(enc_value, big, '') < 48 * _best(enc_value, small, '')
    return len(r) if ok else -1


CASES = [
    ('local_alias', [(64,), (5,)], {}),
    ('list_alias', [(64,)], {}),
    ('stack_alias', [(WORDS,), ([],)], {}),
    ('frame_read', [(48,)], {}),
    ('traceback_read', [(48,)], {}),
    ('handed_off', [(48, 40), (48, 47)], {}),
    ('real_arg', [(1000,), (0,)], {}),
    ('real_arg_aliased', [(50,)], {}),
    ('interned', [(100,)], {}),
    ('subclass', [(100,)], {}),
    ('appends_linear', [()], {}),
    ('encoder_linear', [()], {}),
]
