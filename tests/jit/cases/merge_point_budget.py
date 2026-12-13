# A merge point stops compiling new blocks once they have written more
# machine code than its budget, a number of bytes for each instruction of
# the code it is in, or once it has a ceiling's count of them
# (vcompiler.c:mp_capped); a state that arrives after that is generalised,
# as past the old fixed count. A loop whose versions are small keeps more
# than six of them; one whose versions are big passes its budget and goes
# on generalised, with CPython's results.
import sys


def _head(fn):
    """(blocks, code bytes, past the cap) at the loop head with the most
    blocks, or None run plainly"""
    lejit = sys.modules.get('lejit')
    if lejit is None:
        return None
    return max(lejit._core._merge_capped(fn.__code__).values())


# Counters that each stay their first constant until their branch is
# taken: the orders of the items reach the loop head with eight states.
def counters(items):
    a = b = c = d = 0
    e = f = g = h = 1
    for x in items:
        if x == 1:
            a += x
        elif x == 2:
            b += x
        elif x == 3:
            c += x
        elif x == 4:
            d += x
        elif x == 5:
            e *= x
        elif x == 6:
            f -= x
        elif x == 7:
            g = x
        elif x == 8:
            h = -x
        else:
            a, h = h, a
    return a + b + c + d + e + f + g + h


# inlined into each version: much machine code for few instructions of
# the loop's own code
def _spread(x):
    y = x * 3 + 1
    z = (y * 5 + 2) * (y - 7) + (y * 11 - 3) * (y + 13) - (y * 17 + 5) * (y - 19)
    w = (z * 23 + y) * (z - 29) + (z * 31 - y) * (z + 37) - (z * 41 + y) * (z - 43)
    return (w + z * y - x * 47) * (w - z + 53)


def counters_big(items):
    a = b = c = d = 0
    e = f = g = h = 1
    for x in items:
        if x == 1:
            a += x
        elif x == 2:
            b += x
        elif x == 3:
            c += x
        elif x == 4:
            d += x
        elif x == 5:
            e *= x
        elif x == 6:
            f -= x
        elif x == 7:
            g = x
        elif x == 8:
            h = -x
        else:
            a, h = h, a
        e += (_spread(x) + _spread(x + 1) + _spread(x + 2) + _spread(x + 3) +
              _spread(x + 4) + _spread(x + 5))
    return a + b + c + d + e + f + g + h


def _orders(fn, n):
    out = []
    for i in range(1, 10):
        for j in range(1, 10):
            out.append(fn([i, j] * n))
    # a display: list(range(10)) of a virtual range, known better, reaches
    # the loop head in fewer states
    out.append(fn([0, 1, 2, 3, 4, 5, 6, 7, 8, 9] * n))
    return out


def small_versions_kept():
    out = _orders(counters, 3)
    head = _head(counters)
    return out, head is None or head[0] > 6


def _rule_kept(fn):
    """whether each merge point of fn is past its cap exactly when it has
    32 blocks, or 6 that wrote 64 bytes for each instruction of fn
    (vcompiler.c:MP_BLOCK_CAP, MP_BLOCKS_KEPT, MP_CODE_PER_INSTR)"""
    lejit = sys.modules.get('lejit')
    if lejit is None:
        return True
    import dis
    instrs = sum(1 for i in dis.get_instructions(fn)
                 if i.opname != 'EXTENDED_ARG')
    return all(capped == (blocks >= 32 or
                          (blocks >= 6 and nbytes >= 64 * instrs))
               for blocks, nbytes, capped in
               lejit._core._merge_capped(fn.__code__).values())


def big_versions_stop():
    """versions with much inlined code: past the budget where they pass
    it, and CPython's results after"""
    out = _orders(counters_big, 3) + _orders(counters, 3)
    return out, _rule_kept(counters_big) and _rule_kept(counters)


CASES = [
    ('small_versions_kept', [()], {'checked': 'reads lejit._core._merge_capped'}),
    ('big_versions_stop', [()], {'checked': 'reads lejit._core._merge_capped'}),
]
