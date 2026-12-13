# Constant tuples a compiled callee returns as a pattern its caller knows:
# alone or from a callee that also returns a virtual tuple, nested and
# holding None, ints, floats and complex numbers, with other constants
# (returned as objects) at the same call site, more kinds there than it
# compiles for, the same object every time (as CPython's constant is),
# held by the caller (in a list: an equal tuple, as a constant tuple
# stored in a container is), returned to C (map, sort keys), and through
# recursion. Each callee but stats is called, not inlined.

from not_inlined import not_inlined


@not_inlined
def empty_stats(node):
    if node is None:
        return 0, 0.0, 0
    return node, node * 0.5, node + 1


@not_inlined
def kinds(i):
    k = i % 7
    if k == 0:
        return None
    if k == 1:
        return True
    if k == 2:
        return 3
    if k == 3:
        return 2.5
    if k == 4:
        return 1j
    if k == 5:
        return (1, (2.0, None))
    return 'seven'


def mixed(n):
    total = 0.0
    for i in range(n):
        count, weight, height = empty_stats(i if i % 3 else None)
        total += count + weight + height
    return total


def many_kinds(n):
    out = []
    for i in range(n):
        out.append(kinds(i))
    return out


def same_object(n):
    first = empty_stats(None)
    same = 0
    for i in range(n):
        if empty_stats(None) is first:
            same += 1
    return same, any(c is first for c in empty_stats.__code__.co_consts)


def held(n):
    out = []
    for i in range(n):
        out.append(empty_stats(None))
    return len(out), all(t == (0, 0.0, 0) for t in out), type(out[-1])


def from_c(n):
    return (list(map(kinds, range(n))),
            sorted(range(n), key=lambda i: kinds(i) is None),
            list(map(empty_stats, [None, 2, None])))


class Node:
    def __init__(self, key, left=None, right=None):
        self.key = key
        self.left = left
        self.right = right


def stats(node):
    if node is None:
        return 0, 0.0, 0
    left_count, left_weight, left_height = stats(node.left)
    right_count, right_weight, right_height = stats(node.right)
    return (left_count + right_count + 1,
            left_weight + right_weight + node.key * 0.25,
            max(left_height, right_height) + 1)


def make_tree(n):
    if n == 0:
        return None
    return Node(n, make_tree(n // 2), make_tree(n - 1 - n // 2))


def tree(n):
    root = make_tree(n)
    return [stats(root) for _ in range(3)], stats(None)


def raising(n):
    out = []
    for i in range(n):
        try:
            if kinds(i) is None:
                raise ValueError(i)
            out.append(kinds(i))
        except ValueError as e:
            out.append(('raised', e.args))
    return out


CASES = [
    ('mixed', [(1,), (12,)], {}),
    ('many_kinds', [(3,), (30,)], {}),
    ('same_object', [(5,)], {}),
    ('held', [(6,)], {}),
    ('from_c', [(10,)], {}),
    ('tree', [(1,), (20,)], {}),
    ('raising', [(15,)], {}),
]
