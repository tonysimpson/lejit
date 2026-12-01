# Structures that grow on every pass of a loop: the newest instance stays
# virtual and the older ones go compact, out of CPython's heap. Whatever
# reaches them from outside compiled code finds the objects CPython would
# have made: C functions, containers, identity, the collector and its
# functions, and finalisers.
import gc, io, threading, weakref


class Node:
    def __init__(self, x, next):
        self.x = x
        self.next = next

    def __repr__(self):
        return 'Node(%r)' % (self.x,)


class Tree:
    def __init__(self, left, right, v):
        self.left = left
        self.right = right
        self.v = v


class Held:
    pass


DELETED = []


class Finalised:
    def __init__(self, x, next):
        self.x = x
        self.next = next

    def __del__(self):
        DELETED.append(self.x)


def walk(node):
    out = []
    while node is not None:
        out.append(node.x)
        node = node.next
    return out


def built(n):
    node = None
    for i in range(n):
        node = Node(i, node)
    return walk(node)


def tree(n):
    t = None
    for i in range(n):
        t = Tree(t, Tree(None, None, -i), i)
    out = []
    while t is not None:
        out.append((t.v, t.right.v, t.right.left))
        t = t.left
    return out


def read_in_loop(n):
    node = None
    total = 0
    for i in range(n):
        node = Node(i, node)
        if node.next is not None:
            total += node.next.x
            if node.next.next is not None:
                total += node.next.next.x
    return total


def written_in_loop(n):
    node = None
    for i in range(n):
        node = Node(i, node)
        if i > 2:
            node.next.next.x = -i
            node.next.next.next = node.next.next.next.next
    return walk(node)


def printed(n):
    out = io.StringIO()
    node = None
    for i in range(n):
        node = Node(i, node)
        if i % 3 == 2:
            print(node.next, node.next.next, file=out)
    print(node, walk(node), file=out)
    return out.getvalue()


def stored_in_list(n):
    kept = []
    node = None
    for i in range(n):
        node = Node(i, node)
        if node.next is not None:
            kept.append(node.next)
    return [k.x for k in kept], all(a.next is b for a, b in zip(kept[1:], kept))


def c_function(n):
    node = None
    for i in range(n):
        node = Node(i, node)
    return (sorted(node.next.__dict__), getattr(node.next.next, 'x'),
            isinstance(node.next, Node), len(node.__dict__))


def identity(n):
    node = None
    for i in range(n):
        node = Node(i, node)
    a = node.next
    kept = [a]
    b = node.next
    return (kept[0] is b, a is b, id(a) == id(node.next), node.next.next is kept[0].next)


def collected(n):
    held = Held()
    w = weakref.ref(held)
    node = None
    for i in range(n):
        node = Node(held if i == 1 else i, node)
    gc.collect()
    alive = w() is not None
    del held, node
    gc.collect()
    return alive, w() is None


def collected_in_loop(n):
    node = None
    for i in range(n):
        node = Node(i, node)
        if i % 10 == 9:
            gc.collect()
    return walk(node)


def referrers(n):
    marker = Held()
    node = None
    for i in range(n):
        node = Node(marker if i % 2 else i, node)
    found = len(gc.get_referrers(marker))
    inner = node.next.next
    refs = sorted(type(r).__name__ for r in gc.get_referents(inner))
    del node, inner
    return found, refs, len(gc.get_referrers(marker))


def held_dies(n):
    held = Held()
    w = weakref.ref(held)

    def build():
        node = None
        for i in range(n):
            node = Node(held if i == 2 else i, node)
        return node.x

    x = build()
    del held
    gc.collect()
    return x, w() is None


def finalised(n):
    del DELETED[:]
    node = None
    for i in range(n):
        node = Finalised(i, node)
    first = list(DELETED)
    del node
    gc.collect()
    return first, sorted(DELETED)


def on_threads(n):
    out = []

    def work(k):
        out.append((k, built(n)[:3], len(tree(n // 2))))

    threads = [threading.Thread(target=work, args=(k,)) for k in range(3)]
    for t in threads:
        t.start()
    work(3)
    for t in threads:
        t.join()
    return sorted(out)


CASES = [
    ('built', "[(0,), (1,), (2,), (3,), (50,)]", {}),
    ('tree', "[(0,), (1,), (2,), (30,)]", {}),
    ('read_in_loop', "[(50,)]", {}),
    ('written_in_loop', "[(20,)]", {}),
    ('printed', "[(10,)]", {}),
    ('stored_in_list', "[(20,)]", {}),
    ('c_function', "[(10,)]", {}),
    ('identity', "[(10,)]", {}),
    ('collected', "[(10,)]", {}),
    ('collected_in_loop', "[(30,)]", {}),
    ('referrers', "[(10,)]", {}),
    ('held_dies', "[(10,)]", {}),
    ('finalised', "[(10,)]", {}),
    ('on_threads', "[(3000,)]", {}),
]
