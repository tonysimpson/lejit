# Ints, bools and floats a compiled callee returns without making them:
# each kind, a callee whose kind changes from call to call, more kinds at
# one call site than it compiles for, an exception from such a callee,
# calls from C (sort keys, map, filter), recursion, and a callee whose
# frame is kept, so its return goes through the frame's release. Each
# callee has a loop, so it is called, not inlined.
import sys


def half(x):
    for _ in range(1):
        pass
    return x * 0.5


def plus_one(n):
    for _ in range(1):
        pass
    return n + 1


def is_big(n):
    for _ in range(1):
        pass
    return n > 10


def floats(n):
    total = 0.0
    for i in range(n):
        total += half(i)
    return total


def ints(n):
    total = 0
    for i in range(n):
        total += plus_one(i)
    return total


def bools(n):
    count = 0
    for i in range(n):
        if is_big(i):
            count += 1
    return count


def held(n):
    # the results stored, not used at once
    out = []
    for i in range(n):
        out.append(half(i))
        out.append(plus_one(i))
        out.append(is_big(i))
    return out


def int_or_float(i):
    for _ in range(1):
        pass
    if i % 2:
        return i * 2
    return i * 1.5


def alternating(n):
    total = 0
    for i in range(n):
        total += int_or_float(i)
    return total


def many_kinds(i):
    # more kinds than a call site compiles for: ints, floats, bools, big
    # ints (made in the callee), None and strings
    for _ in range(1):
        pass
    k = i % 7
    if k == 0:
        return i + 1
    if k == 1:
        return i * 0.25
    if k == 2:
        return i > 3
    if k == 3:
        return i * 2 ** 70
    if k == 4:
        return None
    if k == 5:
        return -i - 0.5
    return str(i)


def past_the_cap(n):
    out = []
    for i in range(n):
        out.append(many_kinds(i))
    return out


def ratio(a, b):
    for _ in range(1):
        pass
    return a / b


def ratios(n):
    out = []
    for i in range(n):
        try:
            out.append(ratio(1.0, i % 3))
        except ZeroDivisionError as e:
            out.append(str(e))
    return out


def checked_int(n):
    for _ in range(1):
        pass
    if n == 5:
        raise ValueError(n)
    return n * 3


def raising(n):
    out = []
    for i in range(n):
        try:
            out.append(checked_int(i))
        except ValueError as e:
            out.append(('error', e.args))
    return out


def key_float(x):
    for _ in range(1):
        pass
    return -x * 1.5


def key_int(x):
    for _ in range(1):
        pass
    return x % 5


def odd(x):
    for _ in range(1):
        pass
    return x % 2 == 1


def from_c(n):
    data = list(range(n))
    return (sorted(data, key=key_float), sorted(data, key=key_int),
            list(map(key_float, data)), list(filter(odd, data)),
            min(data, key=key_float), max(data, key=key_int))


def fib(n):
    if n < 2:
        return n * 1.0
    return fib(n - 1) + fib(n - 2)


def recursion(n):
    return [fib(i) for i in range(n)]


def kept_frame(x, frames):
    # a frame kept past its call: the return goes through its release,
    # with the value's word still in a register
    for _ in range(1):
        pass
    frames.append(sys._getframe())
    return x * 0.5 + 1.0


def kept_frames(n):
    frames = []
    total = 0.0
    for i in range(n):
        total += kept_frame(i, frames)
    return total, [f.f_code.co_name for f in frames], len(frames)


def kept_caller(x, frames):
    for _ in range(1):
        pass
    frames.append(sys._getframe(1))
    return x + 7


def caller_frames(n):
    # the caller's frame is seen from inside the callee, then read after
    # the call: its locals don't hold the value in flight
    frames = []
    total = 0
    for i in range(n):
        total += kept_caller(i, frames)
    return total, sorted(frames[-1].f_locals), frames[-1].f_locals['i']


CASES = [
    ('floats', [(0,), (5,), (40,)], {}),
    ('ints', [(5,), (40,)], {}),
    ('bools', [(5,), (40,)], {}),
    ('held', [(6,)], {}),
    ('alternating', [(9,), (40,)], {}),
    ('past_the_cap', [(30,)], {}),
    ('ratios', [(7,)], {}),
    ('raising', [(9,)], {}),
    ('from_c', [(12,)], {}),
    ('recursion', [(12,)], {}),
    ('kept_frames', [(5,)], {}),
    ('caller_frames', [(5,)], {}),
]
