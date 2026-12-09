# Loops whose counter is known when compiled and that run a few times,
# compiled pass by pass: results, a frame read and an exception raised in
# a pass, breaks and continues, loops just past the passes compiled
# straight, and such a loop in a generator stepped by its consumer's loop,
# must be CPython's.
import sys


def counted(n):
    s = 0
    for i in range(n):
        j = 0
        while j < 3:
            j += 1
            s += j * i
    return s


def lengths(n):
    out = []
    for i in range(n):
        for k in range(7):
            j = 0
            while j < k:
                j += 1
            out.append(j)
    return out


def ranges(n):
    s = 0
    for i in range(n):
        for k in range(3):
            s += k * i
        for k in range(1, 6, 2):
            s -= k
    return s


def breaks(n):
    out = []
    for i in range(n):
        j = 0
        while j < 5:
            j += 1
            if j == 2:
                continue
            if j == 4:
                break
            out.append(j)
    return out


def nested(n):
    i = 0
    while i < n:
        j = 0
        while j < 3:
            j += 1
        if i & 1:
            yield i + j
        i += 1


def from_generator(n):
    s = 0
    for v in nested(n):
        s += v
    return s


def frame_read(n):
    seen = []
    for i in range(n):
        j = 0
        while j < 3:
            j += 1
            f_locals = sys._getframe().f_locals
            seen.append((f_locals['i'], f_locals['j']))
    return seen


def raises(n):
    out = []
    for i in range(n):
        j = 0
        try:
            while j < 4:
                j += 1
                out.append(10 // (3 - j - i))
        except ZeroDivisionError as e:
            out.append((j, str(e)))
    return out


def long_counted(n):
    s = 0
    for i in range(n):
        j = 0
        while j < 1000:
            s += j
            j += 1
    return s


CASES = [
    ('counted', [(9,)], {}),
    ('lengths', [(4,)], {}),
    ('ranges', [(9,)], {}),
    ('breaks', [(5,)], {}),
    ('from_generator', [(20,)], {}),
    ('frame_read', [(4,)], {}),
    ('raises', [(4,)], {}),
    ('long_counted', [(3,)], {}),
]
