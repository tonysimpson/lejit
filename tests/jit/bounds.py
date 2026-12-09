"""Fails if warm code keeps being recompiled on inputs that take paths
already seen.

    python3.X tests/jit/bounds.py [-v]
"""
import os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import math
import lejit
if not hasattr(lejit._core, '_stats'):
    sys.exit('lejit was not built for tests: build it with LEJIT_DEV_TRACE=1')
lejit.start()

VERBOSE = '-v' in sys.argv


def buffers():
    return lejit._core._stats()['code_buffers']


# A loop whose condition is a chain of popping jumps back to the loop head
# (POP_JUMP_IF_TRUE to FOR_ITER): the target's merge point must be used, or
# every back-edge compiles a new copy of the body.
def place(n, row, cols, d1, d2):
    if row == n:
        return 1
    count = 0
    for c in range(n):
        if not cols[c] and not d1[row + c] and not d2[row - c + n]:
            cols[c] = True; d1[row + c] = True; d2[row - c + n] = True
            count += place(n, row + 1, cols, d1, d2)
            cols[c] = False; d1[row + c] = False; d2[row - c + n] = False
    return count


def nqueens(n):
    return place(n, 0, [False] * n, [False] * (2 * n), [False] * (2 * n + 1))


def while_continue(n):
    i = t = 0
    while i < n:
        i += 1
        if i % 3 == 0 or i % 5 == 0:
            continue
        t += i
    return t


# Eight counters, each still its first constant or run-time depending on
# the paths taken: every combination is a new state at the loop head. The
# cap per merge point (vcompiler.c:mp_capped) bounds the copies: about
# 75 buffers with it, 440 without.
def counters8(items):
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


def counter_orders(n):
    for i in range(1, 10):
        for j in range(1, 10):
            counters8([i, j] * n)
    counters8(list(range(10)) * n)


# sympy's monomial_mul: two tuples unpacked and their items added. An int
# that is zero must not take a path of its own, or every combination of
# zero and non-zero items compiles the rest of the function again.
def monomial_mul(A, B):
    a0, a1, a2, a3, a4, a5, a6, a7, a8, a9 = A
    b0, b1, b2, b3, b4, b5, b6, b7, b8, b9 = B
    return (a0 + b0, a1 + b1, a2 + b2, a3 + b3, a4 + b4, a5 + b5, a6 + b6,
            a7 + b7, a8 + b8, a9 + b9)


def zero_items(start):
    # each item 0 or 1, from the bits of k
    for k in range(start * 1000, start * 1000 + 1000):
        monomial_mul(tuple(k >> i & 1 for i in range(10)),
                     tuple(k >> i & 1 for i in range(10, 20)))


# A class whose slots widen one by one (an int slot given a str): its
# blocks share one layout, widened in place, and a read site's case for
# the old layout is replaced, not added to, so no site goes megamorphic and
# the versions stop once every slot has widened.
class Wide7:
    def __init__(self, i, nxt):
        self.a = self.b = self.c = self.d = self.e = self.f = self.g = i
        self.next = nxt


def widening7(k):
    head = None
    for i in range(20):
        head = Wide7(i, head)
        if k == 1: head.a = 'a'
        elif k == 2: head.b = 'b'
        elif k == 3: head.c = 'c'
        elif k == 4: head.d = 'd'
        elif k == 5: head.e = 'e'
        elif k == 6: head.f = 'f'
        elif k == 7: head.g = 'g'
    t = 0
    n = head
    while n is not None:
        t += (hash(n.a) + hash(n.b) + hash(n.c) + hash(n.d) + hash(n.e) +
              hash(n.f) + hash(n.g))
        n = n.next
    return t


CHECKS = [
    # name, function, warm-up arguments, then arguments that must add at
    # most 'allow' code buffers in total. New argument values may compile a
    # little (about 10 here); the bug these guard against gave 150000.
    ('popping back-edges', nqueens, [(6,), (7,)], [(8,), (9,), (10,)], 50),
    ('while/continue', while_continue, [(100,)], [(1000,), (10000,)], 50),
    ('merge-point cap', counter_orders, [], [(1,), (2,), (3,)], 150),
    ('zero items', zero_items, [(0,)], [(1,), (2,), (3,)], 20),
    ('class widening', widening7, [(k,) for k in range(8)] * 2,
     [(k,) for k in range(8)] * 2, 10),
]


# the liveness analysis itself: what is dead at each merge point
def dead_before_loop(n, flag):
    y = 1.5 if flag else 'abc'
    z = len(str(y))
    t = 0
    for i in range(n):
        t += i * z
    return t


def check_dead_locals():
    import dis
    code = dead_before_loop.__code__
    dead = lejit._core._dead_locals(code)
    # at the loop head (FOR_ITER) only t and z are needed; after the loop, t,
    # where a merge point follows it (3.7's SETUP_LOOP target; from 3.8 the
    # loop's exit has one way in and is none)
    head = next(x.offset for x in dis.get_instructions(code)
                if x.opname == 'FOR_ITER')
    after = [set(v) for k, v in dead.items() if k > head]
    ok = set(dead.get(head, ())) == {'n', 'flag', 'y', 'i'} and all(
        s == {'n', 'flag', 'y', 'z', 'i'} for s in after)
    if not ok or VERBOSE:
        print('%-4s dead locals: %r' % ('ok' if ok else 'FAIL', dead))
    return 0 if ok else 1


# which code is inlined: small code, with loops or globals or not
def small(a, b):
    return a + b


def with_loop(n):
    for i in range(n):
        pass


def uses_global(a):
    return len(a)


# 16 arithmetic operations, the most an inlined body may have, and 17
def at_cap(a, b):
    return ((a + b) * (a - b) + (a * b) - (a + 1) * (b + 1) + (a - 1) *
            (b - 1) + a * 2 + b)


def past_cap(a, b):
    return ((a + b) * (a - b) + (a * b) - (a + 1) * (b + 1) + (a - 1) *
            (b - 1) + a * 2 + b + a)


# branches that meet again: two if/elses make four paths to one return,
# three copies of what follows; three make eight, seven copies, too many
def two_joins(a, b):
    x = 1 if a else 2
    y = 1 if b else 2
    return x + y


def three_joins(a, b, c):
    x = 1 if a else 2
    y = 1 if b else 2
    z = 1 if c else 2
    return x + y + z


def check_inlinable():
    got = tuple(lejit._core._inlinable(f.__code__) for f in
                (small, with_loop, uses_global, at_cap, past_cap, two_joins,
                 three_joins))
    ok = got == (True, True, True, True, False, True, False)
    if not ok or VERBOSE:
        print('%-4s inlinable small/with_loop/uses_global/at_cap/past_cap/'
              'two_joins/three_joins: %r' % ('ok' if ok else 'FAIL', got))
    return 0 if ok else 1


def check_metas_registered():
    # a meta written for other ml_flags isn't registered
    got = lejit._core._unregistered_metas()
    if got or VERBOSE:
        print('%-4s unregistered metas: %r' % ('FAIL' if got else 'ok', got))
    return 1 if got else 0


def fast_calls(xs, s):
    # METH_FASTCALL with 0, 2 and 3 arguments, no meta
    return xs.pop(), math.gcd(len(xs), 6), getattr(s, 'zz', None)


def kw_call(xs):
    return sorted(xs, reverse=True)


def check_fastcall_direct():
    # a METH_FASTCALL builtin is called with an array, not through
    # PyCFunction_Call, with keywords as without. Called by eval,
    # so they are compiled here, not inlined into this function earlier
    s0 = lejit._core._stats()
    eval("fast_calls([1, 2], 'a')")
    s1 = lejit._core._stats()
    eval('kw_call([1, 2])')
    s2 = lejit._core._stats()
    got = (s1['cfunc_fast'] - s0['cfunc_fast'],
           s1['cfunc_proxy'] - s0['cfunc_proxy'],
           s2['cfunc_proxy'] - s1['cfunc_proxy'])
    ok = got[0] >= 3 and got[1] == 0 and got[2] == 0
    if not ok or VERBOSE:
        print('%-4s fastcall direct/residual, keyword residual: %r'
              % ('ok' if ok else 'FAIL', got))
    return 0 if ok else 1


# A local that is a compact block on one path and a real object on another
# gets a version of its own for each form below the merge point's cap, so
# no block is made real to join the real object's, and no merge point
# compiles more blocks than its cap (vcompiler.c:MP_BLOCK_CAP). The real
# object first, the block first, and carried round the loop head.
class JoinNode:
    def __init__(self, v):
        self.v = v


def join_real_first(n, real):
    keep = []
    t = 0
    for i in range(n):
        keep.append(JoinNode(i))
        if i & 1:
            x = keep[-1]
        else:
            x = real
        t += x.v
    return t


def join_compact_first(n, real):
    keep = []
    t = 0
    for i in range(n):
        keep.append(JoinNode(i))
        if i % 3 != 2:
            x = keep[-1]
        else:
            x = real
        t += x.v
    return t


def join_carried(n, real):
    keep = []
    x = real
    t = 0
    for i in range(n):
        t += x.v
        keep.append(JoinNode(i))
        if i % 3:
            x = keep[-1]
        else:
            x = real
    return t


# made by the module's code, so a real object (one made in compiled code
# and passed on would be a block), and read from a list, so not a constant
JOIN_REAL = [JoinNode(1000)]


def join_opaque(o):
    # a compiled call that isn't inlined: o goes compact across it
    for _ in range(2):
        pass
    return o


# a block local the loop doesn't assign keeps the layout it was made with
# round the loop head, so its reads in the loop promote no layout
def join_unchanged(n):
    p = JoinNode(5)
    join_opaque(p)
    t = 0
    for i in range(n):
        t += p.v
    return t


def check_unchanged_layout():
    before = lejit._core._stats()['layout_promotions']
    for _ in range(2):
        join_unchanged(40)
    got = lejit._core._stats()['layout_promotions'] - before
    ok = got == 0
    if not ok or VERBOSE:
        print('%-4s unchanged block local: %d layout promotions'
              % ('ok' if ok else 'FAIL', got))
    return 0 if ok else 1


# A tree whose __iter__ yields from its children (pyperformance
# generators): listing a small tree first compiles the walk for a real
# node, which a big tree of blocks walked after it must not join, made
# real on every step.
class TreeNode:
    def __init__(self, left, value, right):
        self.left = left
        self.value = value
        self.right = right

    def __iter__(self):
        if self.left:
            yield from self.left
        yield self.value
        if self.right:
            yield from self.right


def tree_build(values):
    n = len(values)
    if n == 0:
        return None
    i = n // 2
    return TreeNode(tree_build(values[:i]), values[i],
                    tree_build(values[i + 1:]))


def tree_walks(loops):
    assert list(tree_build(range(10))) == list(range(10))
    t = tree_build(range(200))
    before = lejit._core._stats()['blocks_real']
    for _ in range(loops):
        for _ in t:
            pass
    return lejit._core._stats()['blocks_real'] - before


def check_tree_walk():
    tree_walks(2)
    got = tree_walks(3)
    ok = got == 0
    if not ok or VERBOSE:
        print('%-4s tree of blocks walked by generators: %d blocks made real'
              % ('ok' if ok else 'FAIL', got))
    return 0 if ok else 1


# A linked structure ending in None: the slot holds a link or None. Once
# warm, a walk makes no node real, and its loop head stays within its cap.
class LinkNode:
    def __init__(self, left, value, right):
        self.left = left
        self.value = value
        self.right = right


def link_build(n):
    head = None
    for i in range(n):
        head = LinkNode(None, i, head)
    return head


def link_walk(node):
    t = 0
    while node is not None:
        t += node.value
        node = node.right
    return t


def link_insert(t, value):
    if t is None:
        return LinkNode(None, value, None)
    if value < t.value:
        t.left = link_insert(t.left, value)
    else:
        t.right = link_insert(t.right, value)
    return t


def link_find(t, value):
    while t is not None:
        if value == t.value:
            return True
        t = t.left if value < t.value else t.right
    return False


def link_runs(n):
    t = None
    for v in (8, 4, 12, 2, 6, 10, 14, 1, 3, 5, 7, 9, 11, 13, 15):
        t = link_insert(t, v)
    found = 0
    for v in range(n):
        found += link_find(t, v)
    return link_walk(link_build(n)) + found


def check_link_or_none():
    for n in (5, 20):
        link_runs(n)
    before = lejit._core._stats()['blocks_real']
    link_runs(40)
    real = lejit._core._stats()['blocks_real'] - before
    # both are inlined into link_runs, each of whose versions has their
    # loops to itself: their own code, called from C, is what is bounded
    t = None
    for v in (8, 4, 12, 2, 6, 10, 14, 1, 3, 5, 7, 9, 11, 13, 15):
        t = link_insert(t, v)
    for n in (5, 20, 40):
        list(map(link_find, (t,) * n, range(n)))
        list(map(link_walk, (link_build(n),)))
    got = [max(lejit._core._merge_blocks(fn.__code__).values())
           for fn in (link_walk, link_find)]
    ok = real == 0 and max(got) <= 6
    if not ok or VERBOSE:
        print('%-4s link or None: %d blocks made real, most blocks at a loop '
              'head %r (allowed 0, 6)' % ('ok' if ok else 'FAIL', real, got))
    return 0 if ok else 1


def check_joins():
    def run(fn):
        before = lejit._core._stats()['blocks_real']
        for _ in range(2):
            fn(40, JOIN_REAL[0])
        # fn is inlined into run: its blocks are run's call site's
        return (lejit._core._stats()['blocks_real'] - before,
                max(lejit._core._merge_blocks(fn.__code__,
                                              run.__code__).values()))
    got = [run(fn) for fn in (join_real_first, join_compact_first,
                              join_carried)]
    ok = all(real == 0 and blocks <= 6 for real, blocks in got)
    if not ok or VERBOSE:
        print('%-4s compact joins real: (blocks made real, most blocks at a '
              'merge point) %r (allowed 0, 6)' % ('ok' if ok else 'FAIL', got))
    return 0 if ok else 1


def main():
    failed = (check_dead_locals() + check_inlinable() +
              check_metas_registered() + check_fastcall_direct() +
              check_joins() + check_unchanged_layout() +
              check_link_or_none() + check_tree_walk())
    for name, fn, warm, more, allow in CHECKS:
        for args in warm:
            fn(*args)
        before = buffers()
        for args in more:
            fn(*args)
        grew = buffers() - before
        bad = grew > allow
        failed += bad
        if bad or VERBOSE:
            print('%-4s %s: %d new code buffers after warm-up (allowed %d)'
                  % ('FAIL' if bad else 'ok', name, grew, allow))
    print('%d compile-bound checks, %d failed' % (len(CHECKS) + 8, failed))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
