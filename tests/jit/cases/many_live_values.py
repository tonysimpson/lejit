# Loops with more live values than four registers: five and six ints,
# objects, and floats mixed with ints, kept across loop heads, calls,
# yields, calls from C and recursion. Locals dead at a loop head (rebound
# before they are read again) keep their values for frame readers: f_locals
# read from a callee, a traceback's frame and locals() reached by another
# name see the value of the pass before, as CPython's frame has it. A tool
# turned on mid-loop hands the frame to ceval with every value where it was.
import sys
from not_inlined import not_inlined

LOCALS = locals


@not_inlined
def peek(*names):
    f_locals = sys._getframe(1).f_locals
    return tuple(f_locals.get(name, 'unbound') for name in names)


def five_live(n):
    a = b = c = d = e = 1
    for i in range(n):
        a = (a + i) & 0xFFFF
        b = (b ^ a) + 3
        c += b & 7
        d = (d * 3 + c) % 1000003
        e += a - d
    return a, b, c, d, e


def six_live(n, s):
    a, b, c, d, e = 0, 1, 2, 3, 4
    out = []
    for i in range(n):
        ch = s[i % len(s)]
        a += ord(ch)
        b = (b * 31 + a) & 0xFFFFFF
        c ^= b
        d += c % 13
        e = e + d - a
        out.append(ch)
    return a, b, c, d, e, ''.join(out[-5:])


def floats_and_ints(n):
    x, y, z = 0.5, -1.25, 3.0
    k, m = 1, 7
    for i in range(n):
        f = x * 1.5 + i
        x = (x + y * 0.25) % 97.0
        y = y * 0.999 + k
        z = z + f / (m + 1)
        k = (k * 5 + i) % 101
        m = m + (k & 3)
    return x, y, z, k, m, f


# the dead locals 't', 'u' and 'f' read before they are rebound: the
# previous pass's values
def dead_seen(n):
    out = []
    a = b = c = d = 0
    w = 0.0
    for i in range(n):
        if i % 3 == 0:
            out.append(peek('t', 'u', 'f', 'a', 'd'))
        t = i * 7 + a
        u = t ^ b
        f = w * 0.5 + t
        a += u & 15
        b += t % 11
        c += a ^ b
        d += c & 7
        w += 1.25
    return out, a, b, c, d, w


def dead_in_traceback(n):
    out = []
    a = b = c = d = 0
    for i in range(n):
        if i % 4 == 1:
            try:
                1 / (i - i)
            except ZeroDivisionError as e:
                fl = e.__traceback__.tb_frame.f_locals
                out.append((fl.get('t', 'unbound'), fl.get('u', 'unbound'),
                            fl['a'], fl['i']))
        t = i * 5 + b
        u = t - c
        a += u & 31
        b += t % 7
        c += a ^ b
        d += c & 3
    return out, a, b, c, d


def dead_in_locals(n):
    out = []
    a = b = c = d = 0
    for i in range(n):
        if i % 4 == 2:
            seen = LOCALS()
            out.append((seen.get('t', 'unbound'), seen.get('u', 'unbound'),
                        seen['c'], seen['i']))
        t = i * 3 + c
        u = t + d
        a += u & 15
        b += t % 5
        c += a ^ b
        d += c & 7
    return out, a, b, c, d


def watch(*fns):
    codes = {f.__code__ for f in fns}
    events = []

    def tracer(frame, event, arg):
        co = frame.f_code
        if co in codes:
            events.append((event, co.co_name,
                           frame.f_lineno - co.co_firstlineno))
        return tracer
    return events, tracer


@not_inlined
def start(tracer):
    if tracer is not None:
        sys._getframe(1).f_trace = tracer
        sys.settrace(tracer)


def loop_handed(tracer, n):
    a = b = c = d = e = 0
    x = 0.5
    for i in range(n):
        t = i ^ a
        a += i
        b += a ^ t
        c += b & 255
        d += c % 7
        e += d + a
        x = x * 1.5 % 10.0
        if i == n // 2:
            start(tracer)
    return a, b, c, d, e, t, x


# handed to ceval mid-loop with five live values and a dead one
def handoff_mid_loop(n):
    for k in range(20):
        loop_handed(None, n)
    events, tracer = watch(loop_handed)
    try:
        r = loop_handed(tracer, n)
    finally:
        sys.settrace(None)
    return r, len(events), events[:12], events[-4:]


def gen_five(n):
    a = b = c = d = e = 1
    for i in range(n):
        a = (a + i) & 0xFFFF
        b = (b ^ a) + 3
        c += b & 7
        d = (d * 3 + c) % 1000003
        e += a - d
        sent = yield a + b + c + d + e
        if sent is not None:
            a += sent


def gen_floats(n):
    x, y = 0.5, 2.0
    k = m = j = 1
    for i in range(n):
        x = x * 0.75 + k
        y = y + x / (m + 1)
        k = (k * 3 + i) % 17
        m += k & 1
        j ^= k
        yield x, y, k + m + j


# paused with five live values, stepped from a caller holding five of its
# own, and read while paused
@not_inlined
def gen_paused(n):
    g = gen_five(n)
    a = b = c = d = e = 0
    out = []
    for i in range(n):
        v = next(g) if i % 3 else g.send(i)
        a += v & 255
        b ^= v
        c += a % 7
        d += b & 3
        e += c - d
        if i == n // 2:
            fl = g.gi_frame.f_locals
            out.append((fl['a'], fl['e'], fl['i']))
    out.append((a, b, c, d, e))
    out.append(list(gen_floats(n))[-3:])
    out.append(sum(v for _, _, v in gen_floats(n)))
    return out


def key_five(v):
    a = v
    b = v * 3
    c = b ^ a
    d = c + 7
    e = 0
    for i in range(4):
        a, b, c, d = b + i, c ^ i, d + a, a - c
        e += a & 15
    return e - d % 5, a, b


# compiled code entered from C while its caller holds five live values
def from_c(n):
    a = b = c = d = e = 0
    out = []
    for i in range(n):
        r = sorted(range(i % 5 + 2), key=key_five)
        m = list(map(key_five, range(i % 3 + 1)))
        a += r[0]
        b ^= m[-1][0]
        c += a + b
        d += c & 7
        e += d - a
        out.append(r[-1])
    return a, b, c, d, e, out[-6:]


def descend(n, a, b, c, d):
    if n <= 0:
        return a + b + c + d
    e = (a ^ n) + 1
    x = descend(n - 1, b, c, d, e)
    y = descend(n - 2, e, a, c, b) if n % 4 == 0 else 0
    return x + a * 3 + b - c + d + e + y


def recursion(n):
    return [descend(k, 1, 2, 3, 4) for k in range(n)]


CASES = [
    ('five_live', [(50,), (1000,)], {}),
    ('six_live', [(40, 'hello, world')], {}),
    ('floats_and_ints', [(60,)], {}),
    ('dead_seen', [(20,)], {}),
    ('dead_in_traceback', [(12,)], {}),
    ('dead_in_locals', [(12,)], {}),
    ('handoff_mid_loop', [(30,)], {}),
    ('gen_paused', [(30,)], {}),
    ('from_c', [(30,)], {}),
    ('recursion', [(14,)], {}),
]
