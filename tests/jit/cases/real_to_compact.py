# A real object that compiled code alone holds, read out of a compact
# instance's slot, becomes a block at its own place: its id, attributes,
# identity of what it holds, weak references, finalisers, the collector and
# anything else that holds it see what CPython shows. Objects held twice,
# weakly referenced, with a __dict__ held elsewhere or with a finaliser
# stay real.
import gc
import weakref


class Node:
    def __init__(self, v, nxt):
        self.v = v
        self.next = nxt


class Holder:
    def __init__(self):
        self.head = None


class Dying(Node):
    def __del__(self):
        dead.append(self.v)


dead = []


def chain(n, cls=Node):
    head = None
    for i in range(n):
        head = cls(i * 1000, head)
    return head


def walk(h):
    s = 0
    n = h.head
    while n is not None:
        s += n.v
        n = n.next
    return s


def node_ids(h):
    out = []
    n = h.head
    while n is not None:
        out.append(id(n))
        n = n.next
    return out


def held(store):
    h = Holder()
    h.head = store.pop()
    return h


def walked_again(n):
    store = [chain(n)]
    first = store[0]
    ids = []
    x = first
    while x is not None:
        ids.append(id(x))
        x = x.next
    del x, first
    h = held(store)
    sums = [walk(h) for _ in range(4)]
    after = node_ids(h)
    store.append(h.head)
    del h
    again = []
    x = store[0]
    while x is not None:
        again.append((id(x), x.v))
        x = x.next
    return sums, after == ids, [i for i, v in again] == ids, \
        [v for i, v in again]


def values_kept(n):
    out = []
    for i in range(n):
        node = Node(i + 0.5, None)
        node.flag = i % 2 == 0
        node.none = None
        node.big = 10 ** 20 + i
        node.text = 'x%d' % i
        h = Holder()
        h.head = [node].pop()
        del node
        got = h.head
        out.append((got.v, got.flag, got.none, got.big, got.text,
                    got.big is h.head.big))
    return out


def shared_stays_real(n):
    store = [chain(n)]
    second = store[0].next
    h = held(store)
    first = walk(h)
    second.v = -1
    return first, walk(h), second.v, h.head.next is second


def weakly_held(n):
    store = [chain(n)]
    refs = []
    x = store[0]
    while x is not None:
        refs.append(weakref.ref(x))
        x = x.next
    del x
    h = held(store)
    s = walk(h)
    alive = [r() is not None for r in refs]
    del h
    return s, alive, [r() is None for r in refs]


def dict_held_elsewhere(n):
    store = [chain(n)]
    d = store[0].next.__dict__
    h = held(store)
    first = walk(h)
    d['v'] = 7
    return first, walk(h), h.head.next.v


def finalisers_run(n):
    del dead[:]
    store = [chain(n, Dying)]
    h = held(store)
    s = walk(h)
    del h
    return s, list(dead)


def freed_in_order(n):
    store = [chain(n)]
    refs = []
    x = store[0]
    while x is not None:
        refs.append(weakref.ref(x))
        x = x.next
    del x
    h = held(store)
    s = walk(h)
    gone = []
    h.head = None
    gone.append([r() is None for r in refs])
    return s, gone


def collected(n):
    store = [chain(n)]
    h = held(store)
    s = walk(h)
    last = h.head
    while last.next is not None:
        last = last.next
    last.next = h.head
    del last, h
    return s, gc.collect() >= 0


def made_real(n):
    """Nodes made by C, each holding a float and a big int CPython made"""
    store, floats, ints = [], [], []
    for i in range(n):
        node = Node.__new__(Node)
        vars(node).update(v=float(i) + 0.5, next=None, big=10 ** 20 + i)
        floats.append(node.v)
        ints.append(node.big)
        store.append(node)
    return store, floats, ints


def float_identity(n):
    """a float attribute is the same object after its holder is made
    compact, as an int CPython doesn't cache is"""
    store, floats, ints = made_real(n)
    holders = [Holder() for _ in range(n)]
    for i in range(n):
        holders[i].head = store.pop()
    out = []
    for i in range(n):
        got = holders[i].head
        out.append((got.v is floats[n - 1 - i], got.big is ints[n - 1 - i],
                    id(got.v) == id(floats[n - 1 - i]), got.v))
    return out

CASES = [
    ('walked_again', "[(1,), (5,), (40,)]", {}),
    ('values_kept', "[(1,), (5,)]", {}),
    ('float_identity', "[(1,), (5,)]", {}),
    ('shared_stays_real', "[(2,), (6,)]", {}),
    ('weakly_held', "[(1,), (6,)]", {}),
    ('dict_held_elsewhere', "[(2,), (6,)]", {}),
    ('finalisers_run', "[(1,), (6,)]", {}),
    ('freed_in_order', "[(1,), (6,)]", {}),
    ('collected', "[(1,), (6,)]", {}),
]
