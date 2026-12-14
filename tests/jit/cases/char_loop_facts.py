# What a run-time comparison of ints shows the path after its branch
# (codegen.c "facts"), and the signs a loop head keeps (vcompiler.c): a
# character loop's 'i < n' with n = len(s) leaves out the bounds check of
# s[i] and the overflow check of 'i += 1', and a counter that only grows
# needs no test for a negative index. Loops whose bound is and isn't the
# string's length, strings of every kind and changing kind, negative and
# huge indexes and bounds, near and past sys.maxsize, counters that go
# down, the index used after the loop and read through the frame, and
# comparisons of values made only for the comparison.
import sys

TEXTS = ['', ' ', 'abc', '  x', 'é tête', '  Ωμέγα ', '日本 語', ' 😀 x😀',
         'a' * 50 + 'b', '\t\n\r z']


def skip(s, i):
    n = len(s)
    while i < n:
        c = s[i]
        if c != ' ' and c != '\n' and c != '\r' and c != '\t':
            break
        i += 1
    return i


def scan(s, i):
    n = len(s)
    start = i
    while i < n:
        c = s[i]
        if c == '"' or c == '\\' or c < ' ':
            return s[start:i], i
        i += 1
    return None, i


def digits(s, i):
    n = len(s)
    value = 0
    while i < n and '0' <= s[i] <= '9':
        value = value * 10 + (ord(s[i]) - 48)
        i += 1
    return value, i


def known_bounds(texts):
    out = []
    for s in texts:
        for start in range(0, len(s) + 2):
            out.append((skip(s, start), scan(s + '"', start),
                        digits(s + '123', start)))
    return out


def other_bound(s, n):
    # the bound isn't s's length: past it, s[i] raises
    out = []
    i = 0
    try:
        while i < n:
            out.append(s[i])
            i += 1
    except IndexError as e:
        out.append((i, str(e)))
    return out


def other_bounds():
    out = []
    for s in ('abc', 'ab😀', ''):
        for n in (-3, 0, 2, 3, 4, 10):
            out.append(other_bound(s, n))
    return out


def two_strings(a, b):
    # the bound is one string's length, the index read from both
    out = []
    i = 0
    n = len(a)
    try:
        while i < n:
            out.append((a[i], b[i]))
            i += 1
    except IndexError as e:
        out.append((i, str(e)))
    return out


def two_strings_all():
    return [two_strings(a, b) for a in ('abc', 'xy', '') for b in
            ('abc', 'é', 'pqrst')]


def changing_kind(n):
    # the same loop over strings of each kind, and a string rebound to
    # another kind inside the loop
    out = []
    s = 'ab cd'
    for k in range(n):
        i = 0
        m = len(s)
        while i < m:
            c = s[i]
            out.append((k, i, c))
            if c == ' ':
                s = ['é ü', '日 本', '😀 😀', 'ab cd'][k % 4]
                m = len(s)
            i += 1
    return out


def negative_start(s, i):
    # a negative index reads from the end, as CPython does
    n = len(s)
    out = []
    while i < n:
        out.append(s[i])
        i += 1
        if len(out) > 20:
            break
    return out


def negative_starts():
    return [negative_start(s, i) for s in ('abcd', 'é😀x')
            for i in (-1, -3, -4, -5, -100)]


def going_down(s):
    # a counter that goes down past 0 into negative indexes
    out = []
    i = len(s) - 1
    try:
        while i > -len(s) - 2:
            out.append((i, s[i]))
            i -= 1
    except IndexError as e:
        out.append((i, str(e)))
    return out


def going_down_all():
    return [going_down(s) for s in ('', 'a', 'abc', 'é😀x')]


def huge(i, n):
    # bounds near the word's limits: i + 1 past sys.maxsize is a long int
    out = []
    while i < n:
        i += 1
        out.append(i)
        if len(out) > 5:
            break
    j = i
    while j <= n:
        j += 1
        out.append(j)
        if len(out) > 10:
            break
    return out, i, j


def huge_all():
    big = sys.maxsize
    return [huge(i, n) for i, n in ((big - 3, big), (big - 1, big),
                                    (big, big), (-big - 1, -big + 2),
                                    (big - 2, big + 5), (0, 3), (-2, 2))]


def long_counters():
    big = sys.maxsize
    return [huge(i, n) for i, n in ((big * 4, big * 4 + 3), (0, 3))]


def huge_index(s):
    out = []
    for i in (sys.maxsize, -sys.maxsize - 1):
        n = i + 1
        try:
            while i < n:
                out.append(s[i])
                i += 1
        except IndexError as e:
            out.append(str(e))
    return out


def long_index(s):
    out = []
    for i in (sys.maxsize * 2, 2 ** 70):
        n = i + 1
        try:
            while i < n:
                out.append(s[i])
                i += 1
        except IndexError as e:
            out.append(str(e))
    return out


def after_loop(s):
    # the index is used after the loop, and read through the frame in it
    i = 0
    n = len(s)
    seen = []
    while i < n:
        c = s[i]
        if c == 'x':
            loc = sys._getframe().f_locals
            seen.append((loc['i'], loc['c'], loc['n']))
        i += 1
    return i, s[i - 1] if i else None, seen, c if n else None


def after_loops():
    return [after_loop(s) for s in ('', 'x', 'axbx', 'é x😀x')]


def raising(s):
    # a traceback's frame shows the locals as the loop left them
    i = 0
    n = len(s)
    c = None
    try:
        while i < n:
            c = s[i]
            if c == '!':
                raise ValueError(i)
            i += 1
    except ValueError:
        loc = sys.exc_info()[2].tb_frame.f_locals
        return loc['i'], loc['c'], loc['n']
    return i, c


def raising_all():
    return [raising(s) for s in ('', 'ab!', '!', 'é😀!x')]


def length(s):
    return len(s)


def plus(i, k):
    return i + k


def made_for_compare(s):
    # the compared values are made for the comparison alone
    out = []
    i = 0
    while plus(i, 0) < length(s):
        out.append(s[plus(i, 0)])
        i = plus(i, 1)
    k = 0
    while k + 1 < len(s) + 1:
        out.append(s[k])
        k += 1
    return out


def made_for_compare_all():
    return [made_for_compare(s) for s in ('', 'ab', 'é😀x')]


def compared_kept(a, b):
    # a comparison's result kept, not branched on at once
    lt = a < b
    ge = a >= b
    out = [lt, ge]
    if lt:
        out.append(a + 1)
    if not ge:
        out.append(a + 1)
    if b > a:
        out.append(b - a)
    return out


def compared_kept_all():
    big = sys.maxsize
    return [compared_kept(a, b) for a, b in ((1, 2), (2, 1), (big - 1, big),
                                             (big, big), (-5, 0), (0, -5))]


CASES = [
    ('known_bounds', [(TEXTS,)], {}),
    ('other_bounds', [()], {}),
    ('two_strings_all', [()], {}),
    ('changing_kind', [(9,)], {}),
    ('negative_starts', [()], {}),
    ('going_down_all', [()], {}),
    ('huge_all', [()], {}),
    ('huge_index', [('abc',), ('',)], {}),
    ('long_counters', [()],
     {'xfail': 'a long int counter is computed as its low word'}),
    ('long_index', [('abc',), ('',)],
     {'xfail': 'a long int index is read as its low word'}),
    ('after_loops', [()], {}),
    ('raising_all', [()], {}),
    ('made_for_compare_all', [()], {}),
    ('compared_kept_all', [()], {}),
]
