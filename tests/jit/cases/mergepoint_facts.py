# What a comparison shows is part of the state at merge points and in
# snapshots (codegen.c "facts", dispatcher.c "Facts"): a block compiled
# knowing i < n is entered only by a state that knows it too. Each case
# here gives a wrong result or a crash if a fact reached code where it
# doesn't hold: s[i] without its bounds check, i + 1 without its overflow
# check, a negative index taken as non-negative.
import sys

BIG = sys.maxsize


# an 'and'/'or' chain in a character loop: each test is a branch, and the
# chain's joins are merge points
def skip_chain(s, i):
    n = len(s)
    while i < n and (s[i] == ' ' or s[i] == '\t' or s[i] == '\n'):
        i += 1
    return i


def word_chain(s, i):
    n = len(s)
    out = []
    while i < n and s[i] != ' ' and (s[i] < '0' or s[i] > '9' or i > 3):
        out.append(s[i])
        i += 1
    return ''.join(out), i


def chains():
    out = []
    for s in ('', ' ', '  \t\nx', 'ab12 c', 'é😀 \t', 'x' * 20, '   '):
        for i in (0, 1, 2, len(s) - 1, len(s), len(s) + 1, -1, -len(s),
                  -len(s) - 1):
            try:
                out.append((skip_chain(s, i), word_chain(s, i)))
            except IndexError as e:
                out.append(str(e))
    return out


# an if/else join where one side learns a fact and the other doesn't: the
# join's block must not take the fact from the side that knew it
def one_side(s, i, flip):
    n = len(s)
    if flip:
        if i < n:
            k = 1
        else:
            k = 2
    else:
        k = 3
    try:
        return k, s[i], i + 1
    except IndexError as e:
        return k, str(e)


def one_side_loop(s, i):
    n = len(s)
    out = []
    for flip in (1, 0, 1, 0, 0, 1):
        if flip and i < n:
            j = i
        else:
            j = i + 5
        try:
            out.append(s[j])
        except IndexError as e:
            out.append(str(e))
        i += 1
    return out


def joins():
    out = []
    for s in ('abc', 'é😀x', ''):
        for i in (0, 2, 3, 4, -1, -3, -4, BIG, -BIG - 1):
            for flip in (True, False):
                out.append(one_side(s, i, flip))
            out.append(one_side_loop(s, i))
    return out



# a conditional expression's two arms meet at the store that kills the
# value they tested: what each arm knew of it doesn't split the join
def dead_tested(t):
    t = t * 3 + 1 if t < 1001 else t - 1
    t = t * 3 + 2 if t < 1002 else t - 2
    t = t * 3 + 3 if t < 1003 else t - 3
    t = t * 3 + 4 if t < 1004 else t - 4
    return t


def dead_tested_all():
    out = [dead_tested(t) for t in (1, 5000, 2, 600, 300, 7000, 400, -9)]
    lejit = sys.modules.get('lejit')
    blocks = (lejit._core._merge_capped(dead_tested.__code__).values()
              if lejit is not None else [(1, 0, False)])
    out.append(max(n for n, _, _ in blocks) == 1)
    return out

# while loops: from 3.10 to 3.13 the test is also at the bottom, and
# jumps back to the head knowing it
def while_bottom(s, i):
    n = len(s)
    out = []
    while i < n:
        out.append(s[i])
        i += 1
    return out, i


def while_continue(s, i):
    n = len(s)
    out = []
    while i < n:
        c = s[i]
        i += 1
        if c == ' ':
            continue
        out.append(c)
    return out, i


def while_down(s, i):
    # the fact is about i > -1, and the loop goes down
    out = []
    while i > -1:
        out.append(s[i])
        i -= 1
    return out


def while_le(s, i, n):
    # i <= n, n not the length: s[i] past the end raises
    out = []
    try:
        while i <= n:
            out.append(s[i])
            i += 1
    except IndexError as e:
        out.append(str(e))
    return out, i


def whiles():
    out = []
    for s in ('', 'a', 'abc', 'é😀x', 'x y z'):
        for i in (0, 1, len(s), -1, -len(s), -len(s) - 1, -100):
            try:
                out.append((while_bottom(s, i), while_continue(s, i)))
            except IndexError as e:
                out.append(str(e))
            try:
                out.append(while_down(s, min(i, len(s) - 1)))
            except IndexError as e:
                out.append(str(e))
            out.append(while_le(s, i, len(s)))
            out.append(while_le(s, i, len(s) - 2))
    return out


# a value generalised after a fact about it: the counter is a constant on
# the first passes, then run-time; a fact about the old value must not
# speak for the new one
def regeneralised(s, k):
    n = len(s)
    out = []
    i = 0
    for step in range(k):
        if i < n:
            out.append(s[i])
        i = (i + step) % (n + 3) - 1
        try:
            out.append(s[i])
        except IndexError as e:
            out.append(str(e))
    return out


def regeneralised_all():
    return [regeneralised(s, k) for s in ('abc', 'é😀xyz', '', 'q')
            for k in (1, 5, 30)]


# replays after a promotion inside a loop with facts: the item's type is
# promoted under i < n, and a branch first taken late recompiles from the
# block's snapshot, which must give the same facts
class P:
    def __init__(self, v):
        self.v = v


def promoted(items, start):
    n = len(items)
    out = []
    i = start
    while i < n:
        x = items[i]
        if type(x) is int:
            out.append(x + i)
        elif type(x) is str:
            out.append(x + str(i))
        elif x is None:
            out.append(items[i - 1] if i else None)
        else:
            out.append(x.v)
        i += 1
    return out


def promoted_all():
    out = []
    lists = [[1, 2, 3] * 5, [1, 'a', 2, 'b'] * 3,
             [1] * 20 + [None, 'z', P(7), 3, None],
             [P(1), P(2), 5, 'q', None] * 4]
    for items in lists:
        for start in (0, 3, -2, len(items) - 1):
            out.append(promoted(items, start))
    return out


# negative and huge indices against facts about the same values
def bounds(s, i, j):
    out = []
    if i < j:
        try:
            out.append(s[i])
        except IndexError as e:
            out.append(str(e))
        if j < len(s):
            out.append(s[j])
            out.append(i + 1)
        out.append(j - i)
    if i >= 0:
        try:
            out.append(s[i])
        except IndexError as e:
            out.append(str(e))
    if i < 5:
        out.append(i + 1)
    if i <= BIG - 1:
        out.append(i + 1)
    return out


def bounds_all():
    vals = (0, 1, 3, -1, -3, -4, 5, BIG, BIG - 1, -BIG - 1, -BIG)
    return [bounds('abcd', i, j) for i in vals for j in vals]


# many versions at one merge point: each value's type gives the loop head
# a version, past its cap, while facts about the index are known
def many(items, s):
    n = len(s)
    out = []
    i = 0
    acc = 0
    for x in items:
        if i < n:
            try:
                out.append(s[i])
            except IndexError as e:
                out.append(str(e))
        acc = x
        out.append(type(acc).__name__)
        i += 1
        if i > n + 2:
            i = -2
    return out, acc


class A0: pass
class A1: pass
class A2: pass
class A3: pass
class A4: pass
class A5: pass
class A6: pass
class A7: pass


def many_all():
    kinds = [1, 'a', 2.5, None, (), [], b'x', 1j, True, A0(), A1(), A2(),
             A3(), A4(), A5(), A6(), A7(), frozenset(), {}, set(), range(1),
             slice(1), object(), P(1), bytearray()]
    out = []
    for s in ('abc', 'é😀x' * 3, ''):
        out.append(many(kinds * 3, s))
        out.append(many(kinds[::-1] * 2, s))
    return out


CASES = [
    ('chains', [()], {}),
    ('joins', [()], {}),
    ('dead_tested_all', [()],
     {'checked': 'reads lejit._core._merge_capped'}),
    ('whiles', [()], {}),
    ('regeneralised_all', [()], {}),
    ('promoted_all', [()], {}),
    ('bounds_all', [()], {}),
    ('many_all', [()], {}),
]
