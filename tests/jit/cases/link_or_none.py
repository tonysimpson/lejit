# A slot that has held a compact block and None holds a link or None (0
# for None): reads give a block or None, tested where the program tests
# `is None` or needs the block. Made real, read from C, listed by the gc
# and read through a frame, the 0 is None.
import gc
import sys


class Node:
    def __init__(self, value, next):
        self.value = value
        self.next = next


class Tree:
    def __init__(self, left, value, right):
        self.left = left
        self.value = value
        self.right = right


def build(n):
    head = None
    for i in range(n):
        head = Node(i, head)
    return head


def walk(node):
    total = 0
    while node is not None:
        total += node.value
        node = node.next
    return total


# a list built and walked in compiled code, many times
def list_walks(n):
    head = build(n)
    return [walk(head) for _ in range(5)]


# the other test: while the node is something
def list_walk_truth(n):
    node = build(n)
    total = 0
    while node:
        total += node.value
        node = node.next
    return total


def insert(t, value):
    if t is None:
        return Tree(None, value, None)
    if value < t.value:
        t.left = insert(t.left, value)
    else:
        t.right = insert(t.right, value)
    return t


def find(t, value):
    while t is not None:
        if value == t.value:
            return True
        t = t.left if value < t.value else t.right
    return False


def tree_sum(t):
    if t is None:
        return 0
    return tree_sum(t.left) + t.value + tree_sum(t.right)


def in_order(t, out):
    if t is not None:
        in_order(t.left, out)
        out.append(t.value)
        in_order(t.right, out)
    return out


def tree_walks(values):
    t = None
    for v in values:
        t = insert(t, v)
    return ([find(t, v) for v in range(-1, 18)], tree_sum(t),
            in_order(t, []))


# None stored, then a node, then None again, each read back
def none_replaced(n):
    a = Node(1, None)
    out = [a.next is None]
    for i in range(n):
        a.next = Node(i, None)
        out.append((a.next is None, a.next.value))
        a.next = None
        out.append(a.next is None)
    b = Node(2, a)
    b.next = None
    out.append((b.next is None, a.next is None))
    return out


# `is None` and `is not None` both ways round, and in each branch
def is_none_tests(n):
    head = build(n)
    out = []
    node = head
    while True:
        nxt = node.next
        out.append((nxt is None, nxt is not None, None is nxt,
                    None is not nxt, nxt is node, nxt == None))
        if None is nxt:
            break
        node = nxt
    return out


# a link or None stored into other slots, a list and a tuple, and passed
# to a call and returned
def passed_on(n):
    head = build(n)
    holder = Node(-1, None)
    items = []
    node = head
    while node is not None:
        holder.next = node.next
        items.append(node.next)
        pair = (node.next, node.value)
        node = same(pair[0])
    return ([x.value if x is not None else None for x in items],
            holder.next is None)


def same(x):
    return x


# made real: the block's real object and its attributes, the None among
# them; read by C code
def made_real(n):
    head = build(n)
    keep = [head]
    node = head
    out = []
    while node is not None:
        out.append(sorted(node.__dict__.items())
                   if node.next is None else node.value)
        node = node.next
    out.append(repr(keep[0].next.next.value))
    return out


# read through a frame: the local that holds a link or None
def frame_read(n):
    head = build(n)
    node = head.next
    seen = []
    while True:
        f = sys._getframe().f_locals
        seen.append(f['node'] is node)
        seen.append(f['node'].value if f['node'] is not None else None)
        del f
        if node is None:
            break
        node = node.next
    return seen


# gc.get_referents of a node whose link is None, and of one whose link is
# a node
def referents(n):
    head = build(n)
    last = head
    while last.next is not None:
        last = last.next
    out = []
    for x in (head, last):
        refs = gc.get_referents(x)
        out.append(sorted(type(r).__name__ for r in refs))
        out.append(any(r is None or (type(r) is dict and
                                      r.get('next', 0) is None)
                       for r in refs))
    return out


# the slot widened past a link or None: a str stored into it; blocks that
# held None move, reading None
def widened(n):
    nodes = []
    for i in range(n):
        nodes.append(Node(i, nodes[-1] if nodes else None))
    nodes[n // 2].next = 'end'
    out = []
    for x in nodes:
        out.append(x.next.value if isinstance(x.next, Node) else x.next)
    return out


# a cycle through a link or None slot, freed by gc.collect()
def cycle(n):
    a = Node(1, None)
    b = Node(2, a)
    a.next = b
    for i in range(n):
        c = Node(i, None)
        c.next = c
    del a, b, c
    return gc.collect() >= 0


CASES = [
    ('list_walks', [(0,), (1,), (7,), (40,)], {}),
    ('list_walk_truth', [(0,), (1,), (7,)], {}),
    ('tree_walks', "[([8, 4, 12, 2, 6, 10, 14, 1, 3, 5, 7, 9, 11, 13, 15],),"
                   " ([3, 1, 2],), ([],)]", {}),
    ('none_replaced', [(0,), (3,)], {}),
    ('is_none_tests', [(1,), (5,)], {}),
    ('passed_on', [(1,), (6,)], {}),
    ('made_real', [(3,), (6,)], {}),
    ('frame_read', [(1,), (5,)], {}),
    ('referents', [(1,), (4,)], {}),
    ('widened', [(4,), (9,)], {}),
    ('cycle', [(3,)], {}),
]
