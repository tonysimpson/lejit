# A frame read shows a compiled frame's compact and virtual values through
# proxies (Python/frameproxy.h): reading makes nothing real, str, repr,
# format, len, bool, dir and attribute and item reads go through to the
# value, and a write through a proxy makes the value real and hands its
# frame to ceval, which goes on with what was written: from a regular call,
# an inlined level, a running generator body, and a paused generator or
# coroutine. A proxy used after its frame has gone raises ReferenceError.
# Each case gives plain CPython's results: what only LeJIT does is checked
# inside (proxied, made_real).
import re
import sys
import types

CHECKED = {'checked': 'reads lejit._core._stats'}


def _lejit():
    lejit = sys.modules.get('lejit')
    return lejit if lejit is not None and lejit._started else None


def made_real():
    lejit = _lejit()
    return lejit._core._stats()['blocks_real'] if lejit is not None else 0


def proxied(v):
    # under LeJIT a value its frame holds compact or virtual is a proxy
    return _lejit() is None or type(v).__name__ == 'ProxyLocal'


class P:
    def __init__(self, x, items):
        self.x = x
        self.y = -x
        self.items = items

    def __repr__(self):
        return 'P(%r, %r)' % (self.x, self.items)


class Q:
    def __init__(self, x):
        self.x = x


def look():
    f = sys._getframe(1).f_locals
    p, q, t = f['p'], f['q'], f['t']
    before = made_real()
    out = (proxied(p), proxied(q), p.x, repr(p), str(p), format(p, ''),
           repr(p.items), len(p.items), bool(p.items), p.items[1],
           'x' in dir(p), q.__class__.__name__, repr(q), t[0], repr(t[1]))
    return out, made_real() - before


def reads(n):
    out = []
    for i in range(n):
        p = P(i, [i, i + 1])
        q = Q(i)
        t = (i, P(-i, []))
        seen, real = look()
        out.append((seen[:-4], seen[-4] == '<%s.Q object at %#x>' % (
            __name__, id(q)), seen[-2:], real, p.x, q.x, t[1].x))
    return out


def write():
    p = sys._getframe(1).f_locals['p']
    p.x = 99
    del p.y
    p.items[0] = 'w'
    return proxied(p)


def writes(n):
    out = []
    for i in range(n):
        p = P(i, [i, i])
        was = write()
        # the frame goes on in ceval, where p is real
        out.append((was or i > 0, p.x, hasattr(p, 'y'), p.items))
    return out


def use_then_read():
    # the frame object read goes on showing the frame's locals once a use
    # has handed the frame to ceval
    f = sys._getframe(1)
    f.f_locals['p'].x = 5
    return f.f_locals.get('p', P('missing', [])).x


def read_after_use(n):
    out = []
    for i in range(n):
        p = P(i, [])
        out.append((use_then_read(), p.x))
    return out


def append_through():
    sys._getframe(1).f_locals['l'].append('a')


def list_local(n):
    out = []
    for i in range(n):
        l = [i]
        append_through()
        out.append(l)
    return out


def small(i, w):                      # inlined: no loop, join or global
    p = P(i, [])
    w()
    return p.x


def inlined(n):
    return [small(i, write_inlined) for i in range(n)]


def write_inlined():
    sys._getframe(1).f_locals['p'].x = -1


def body_writes(n):
    p = P(n, [])
    yield p.x
    write()
    yield p.x, p.items


def running_generator(n):
    return [list(body_writes(i)) for i in range(n)]


def paused(n):
    p = P(n, [])
    yield 1
    yield p.x


def paused_generator(n):
    out = []
    for i in range(n):
        g = paused(i)
        next(g)
        p = g.gi_frame.f_locals['p']
        p.x = 42
        out.append((proxied(p), next(g)))
    return out


@types.coroutine
def pause():
    yield


async def waits(n):
    p = P(n, [])
    await pause()
    return p.x


def paused_coroutine(n):
    out = []
    for i in range(n):
        c = waits(i)
        c.send(None)
        p = c.cr_frame.f_locals['p']
        p.x = 7
        try:
            c.send(None)
        except StopIteration as e:
            out.append((proxied(p), e.value))
    return out


def body_reads(n):
    p = P(n, [])
    yield sys._getframe().f_locals['p']
    yield p.x


def across_yield(n):
    # a proxy read in a generator body, used while the body is paused
    out = []
    for i in range(n):
        g = body_reads(i)
        p = next(g)
        p.x = -i
        out.append(next(g))
    return out


KEPT = []


def keep():
    KEPT.append(sys._getframe(1).f_locals['p'])


def kept(i):
    p = P(i, [])
    keep()
    return p.x


def after_return(n):
    out = []
    for i in range(n):
        KEPT.clear()
        x = kept(i)
        p = KEPT.pop()
        if proxied(p) and _lejit() is not None:
            try:
                p.x
                out.append('no error')
            except ReferenceError as e:
                out.append(bool(re.fullmatch('Dead frame 0x[0-9a-f]+:'
                                             '0x[0-9a-f]+', str(e))))
        else:
            out.append(p.x == x)
    return out


def moves(n):
    p = P(n, [])
    yield 1
    p.x = n + 1
    yield 2
    p.x = n + 2


def after_end(n):
    # a proxy read from a paused generator's frame shows the body's
    # current values after a resume, and once the body has ended it is
    # dead
    out = []
    for i in range(n):
        g = moves(i)
        next(g)
        p = g.gi_frame.f_locals['p']
        first = p.x
        next(g)
        second = p.x
        for _ in g:
            pass
        if proxied(p) and _lejit() is not None:
            try:
                p.x
                end = 'no error'
            except ReferenceError as e:
                end = bool(re.fullmatch('Dead frame 0x[0-9a-f]+:'
                                        '0x[0-9a-f]+', str(e)))
        else:
            end = p.x == i + 2
        out.append((first, second, end))
    return out


CASES = [
    ('reads', [(5,)], CHECKED),
    ('writes', [(5,)], {}),
    ('read_after_use', [(5,)], {}),
    ('list_local', [(5,)], {}),
    ('inlined', [(5,)], {}),
    ('running_generator', [(5,)], {}),
    ('paused_generator', [(5,)], {}),
    ('paused_coroutine', [(5,)], {}),
    ('across_yield', [(5,)], {}),
    ('after_return', [(5,)], {}),
    ('after_end', [(5,)], {}),
]
