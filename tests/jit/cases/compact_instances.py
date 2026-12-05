# Structures that grow on every pass of a loop: the newest instance stays
# virtual and the older ones go compact, out of CPython's heap. Whatever
# reaches them from outside compiled code finds the objects CPython would
# have made: C functions, containers, identity, the collector and its
# functions, and finalisers.
import ctypes, gc, io, sys, threading, weakref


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


def identity_kept(n):
    """is and is not on compact instances, before and after C code made
    them real"""
    node = None
    for i in range(n):
        node = Node(i, node)
    a = node.next
    b = node.next
    c = node.next.next
    fresh = Node(-1, None)
    before = (a is b, a is c, a is not c, a is None, c is not None,
              node is fresh, fresh is a, node.next.next.next is c.next)
    kept = [node]
    return before + (a is b, a is kept[0].next, kept[0].next.next is c,
                     c is a.next, node.next is not b, kept[0] is node)


def walked_with_c(n):
    """a walk that calls C functions that run no Python, with others
    compact all along"""
    t = None
    for i in range(n):
        t = Tree(t, Tree(None, None, -i), i)
    out = []
    words = []
    s = 'a,b,c'
    while t is not None:
        if isinstance(t, Tree) and not isinstance(t, Node):
            out.append(t.v)
        if isinstance(t.right, (Node, Tree)):
            out.append(len((t.v, 1)) + len(s) + len({1: 2}) + len('xy'))
        words.append(s.split(',')[t.v % 3].upper())
        t = t.left
    out.reverse()
    return out, words


class Meta(type):
    def __instancecheck__(cls, obj):
        return True


class Anything(metaclass=Meta):
    pass


class Disguised:
    def __init__(self, x, next):
        self.x = x
        self.next = next

    @property
    def __class__(self):
        return Node


class SubNode(Node):
    pass


def isinstance_kinds(n):
    node = None
    for i in range(n):
        node = (SubNode if i % 2 else Node)(i, node)
    d = None
    for i in range(n):
        d = Disguised(i, d)
    return (isinstance(node.next, Node), isinstance(node.next, SubNode),
            isinstance(node.next.next, SubNode), isinstance(node.next, Tree),
            isinstance(node.next, Anything), isinstance(node.next, object),
            isinstance(d.next, Node), isinstance(d.next, Disguised),
            isinstance(d.next, Tree), walk(node))


def pieces_and_append(n):
    """a list's slice not made yet, then the list changed by a C function
    that runs no Python"""
    items = list(range(n))
    node = None
    for i in range(n):
        node = Node(i, node)
    part = items[1:4]
    items.append(node.next.x)
    items.reverse()
    return part, items[:3], walk(node)


class Index:
    def __init__(self, v):
        self.v = v

    def __index__(self):
        DELETED.append(self.v)
        return self.v


def str_method_index(n):
    """a str method whose argument runs Python, while instances are
    compact"""
    node = None
    for i in range(n):
        node = Node(i, node)
    del DELETED[:]
    found = 'abcabc'.find('c', Index(3))
    return found, list(DELETED), walk(node)


class Key:
    """a sort key that runs Python, which reads and changes the caller's
    locals while sorted() runs"""
    def __init__(self, v):
        self.v = v

    def __lt__(self, other):
        caller = sys._getframe(1)
        while caller.f_code is not held_frame_read.__code__:
            caller = caller.f_back
        node = caller.f_locals['node']
        node.next.x += 1000
        SEEN.append(node.next.next.x)
        return self.v < other.v


SEEN = []


def held_frame_read(n):
    """instances held across a C call that runs Python: the frame read
    inside it makes them real, and the frame goes on with them"""
    del SEEN[:]
    node = None
    for i in range(n):
        node = Node(i, node)
    other = Node(-1, node.next)
    keys = sorted([Key(3), Key(1), Key(2)])
    seen = list(SEEN)
    return ([k.v for k in keys], walk(node), walk(other), seen,
            other.next is node.next)


def held_unread(n):
    """instances held across a C call that runs Python without reading
    the frame: they are read and written after it as before"""
    node = None
    for i in range(n):
        node = Node(i, node)
    keys = sorted([Key2(3), Key2(1), Key2(2)])
    node.next.x = -1
    return [k.v for k in keys], walk(node)


class Key2:
    def __init__(self, v):
        self.v = v

    def __lt__(self, other):
        return self.v < other.v


def referrers_held(n):
    """gc.get_referrers on an object a compact instance holds, from a C
    call the instance is held across"""
    marker = Held()
    node = None
    for i in range(n):
        node = Node(marker if i == 2 else i, node)
    refs = gc.get_referrers(marker)
    holders = [r for r in refs if type(r) is Node or
               (type(r) is dict and r.get('x') is marker)]
    objs = sum(1 for o in gc.get_objects() if type(o) is Node)
    return len(holders), objs >= n, walk(node)[:2]


def nodes_listed():
    return sum(1 for o in gc.get_objects() if type(o) is Node)


def stack_held_listed(n):
    """gc.get_objects from a call made while compact instances are held
    only on the value stack, as items of a tuple being built"""
    node = None
    for i in range(n):
        node = Node(i, node)
    return (Node(-1, None), nodes_listed())[1] - n, walk(node)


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


class Dies:
    """held in compact instances' slots: its __del__ and weakref callbacks
    say when the last one goes"""
    def __init__(self, k):
        self.k = k

    def __del__(self):
        DELETED.append(self.k)


def dying_list(n):
    node = None
    for i in range(n):
        node = Node(Dies(i), node)
    return node


def built_dying(n):
    node = dying_list(n)
    return node.next.x.k


def freed_at_callee_return(n):
    """the blocks a callee made die as it returns, with what they hold"""
    del DELETED[:]
    k = built_dying(n)
    return k, sorted(DELETED)


def weakref_callbacks(n):
    """weakref callbacks of what a callee's dead blocks held run as it
    returns"""
    called = []
    targets = [Held() for i in range(n)]
    refs = [weakref.ref(t, lambda r, i=i: called.append(i))
            for i, t in enumerate(targets)]

    def build():
        node = None
        for i in range(n):
            node = Node(targets[i], node)
        return node.next.x is targets[n - 2]

    del targets[:]
    same = build()
    return same, sorted(called), sum(r() is None for r in refs)


def walked_returned(n):
    node = dying_list(n)
    total = 0
    while node is not None:
        total += node.x.k
        node = node.next
    return total


def returned_compact(n):
    """a compact list returned to a compiled caller stays compact there;
    its blocks die as that caller returns"""
    del DELETED[:]
    total = walked_returned(n)
    return total, sorted(DELETED)


def returned_virtual(n):
    """a new instance returned holding a returned list"""
    return Node(-1, dying_list(n))


def used_nested(n):
    head = returned_virtual(n)
    return [d.k for d in walk(head.next)[:3]], head.x, head.next.next.x.k


def returned_nested(n):
    del DELETED[:]
    out = used_nested(n)
    return out, sorted(DELETED)


def returned_to_c(n):
    """returned to C code, the list is real"""
    del DELETED[:]
    lists = list(map(dying_list, [n, n + 1]))
    lens = [len(walk(l)) for l in lists]
    kinds = [type(l.next).__name__ for l in lists]
    del lists
    return lens, kinds, sorted(DELETED)


def raises_after_building(n):
    node = dying_list(n)
    raise KeyError(node.next.x.k)


def freed_after_exception(n):
    """a frame left by an exception: what its blocks held lives as long
    as the traceback that holds the frame"""
    del DELETED[:]
    try:
        raises_after_building(n)
    except KeyError as e:
        k = e.args[0]
    return k, sorted(DELETED)



def rebuilt_walks(n):
    """a list built and walked again on each pass of an outer loop: the
    loop head's blocks reach their cap"""
    out = []
    for r in range(4):
        node = None
        for i in range(n):
            node = Node(i * r, node)
        total = 0
        while node is not None:
            total += node.x
            node = node.next
        out.append(total)
    return out


def unlinked_walk(n):
    """a tree walked as its children are unlinked: from the third pass the
    node is read from a slot, its number of slots known only at run time"""
    t = None
    for i in range(n):
        t = Tree(t, Tree(None, None, i), -i)
    kept = t
    out = []
    while t is not None:
        out.append(t.v * 2 + t.right.v)
        left = t.left
        t.left = None
        t.right.v = 0
        t = left
    return out, kept.left, kept.right.v, kept.v, sorted(kept.__dict__)


def dead_at_loop_head(n):
    """'old', compact, is dead at the loop head, which reaches its cap"""
    out = []
    for r in range(4):
        t = None
        for i in range(n):
            t = Tree(t, Tree(None, None, i), r)
            old = t.left
            if old is not None:
                out.append(old.right.v)
        while t is not None:
            out.append(t.v)
            t = t.left
    return out


class Branched:
    def __init__(self, a, b):
        # a join: the body is never inlined
        if a:
            self.y = b
            self.x = a
        else:
            self.x = a
            self.y = b


def init_with_branch(n):
    """an __init__ not inlined sets the attributes of a compact instance
    it is given, in either order"""
    head = None
    for i in range(n):
        head = Branched(i & 1, head)
    total = 0
    node = head
    while node is not None:
        total += node.x
        node = node.y
    if n < 3:
        return total, list(head.__dict__)
    return total, [list(head.__dict__), list(head.y.__dict__),
                   list(head.y.y.__dict__)]
class Slots:
    def __init__(self, a, b, c, next):
        self.a = a
        self.b = b
        self.c = c
        self.next = next


def slots_of(head):
    out = []
    while head is not None:
        out.append((head.a, type(head.a).__name__, repr(head.b), head.c))
        head = head.next
    return out


def raw_kinds(n):
    """ints of any size that fit a word, floats, None, True and False kept
    in their slots, and big ints boxed"""
    head = None
    for i in range(n):
        head = Slots(i * 1000003 - 7, i * 0.5 - 1.0,
                     None if i % 3 == 0 else i % 3 == 1, head)
    big = None
    for i in range(n):
        big = Slots(2 ** 70 + i, -i, 2 ** 63 - 1 + i, big)
    return slots_of(head), slots_of(big)


def float_values(n):
    """NaN, signed zeros and infinities read back from float slots"""
    values = [float('nan'), -0.0, 0.0, float('inf'), -float('inf'), 1e308,
              5e-324]
    head = None
    for i in range(n):
        head = Slots(values[i % 7] * 1.0, i, values[(i + 3) % 7] + 0.0, head)
    out = []
    while head is not None:
        a = head.a
        out.append((repr(a), a == a, repr(head.c), head.a is head.a, a is a))
        head = head.next
    return out


def nan_slots_made_real(n):
    """a NaN in a float slot made real: its bits are a NaN's, whatever
    they look like"""
    values = [float('nan'), -0.0, 0.0, float('inf'), -float('inf'), 1e308,
              5e-324]
    head = None
    for i in range(n):
        head = Slots(values[i % 7] * 1.0, i, values[(i + 3) % 7] + 0.0, head)
    t = 0
    node = head
    while node is not None:
        t += node.b
        node = node.next
    return t, head


def nan_slots_check(n):
    t, head = nan_slots_made_real(n)
    out = [t]
    while head is not None:
        d = head.__dict__
        out.append((repr(d['a']), repr(d['c'])))
        head = d['next']
    return out


def widened(n):
    """a store of another kind gives a block another layout: the block
    stays compact, others keep theirs"""
    head = None
    for i in range(n):
        head = Slots(i * 1000, i * 1.5, None, head)
    k = 0
    node = head
    while node is not None:
        if k % 4 == 0:
            node.a = node.a * 0.25
        elif k % 4 == 1:
            node.b = 'b%d' % k
        elif k % 4 == 2:
            node.c = node
        else:
            node.a = 2 ** 80
        k += 1
        node = node.next
    out = []
    node = head
    while node is not None:
        out.append((node.a, node.b, node.c is node, node.c is None))
        node = node.next
    return out


def aliased(n):
    """two values read from the same slot: a store through one widens the
    block, and the other finds the new layout"""
    head = None
    for i in range(n):
        head = Slots(i * 1000, i * 1.5, True, head)
    out = []
    node = head
    while node is not None and node.next is not None:
        a = node.next
        b = node.next
        x = b.a
        a.a = 'now a str'
        a.c = 7.5
        out.append((x, b.a, b.c, b.b))
        node = node.next.next
    return out


def change_kind(node, i):
    node.a = i * 0.5 if i % 2 else 'odd'


def callee_widens(n):
    """a callee given the block changes a slot's kind"""
    head = None
    for i in range(n):
        head = Slots(i * 1000, i, False, head)
    out = []
    node = head
    i = 0
    while node is not None:
        before = node.a
        change_kind(node, i)
        out.append((before, node.a, node.b + 1, node.c))
        i += 1
        node = node.next
    return out


def same_values(n):
    """o.x is o.x stays True for a value read from a raw slot"""
    head = None
    for i in range(n):
        head = Slots(i * 1000003, i * 0.1, None, head)
    out = []
    node = head
    while node is not None:
        a = node.a
        b = node.a
        out.append((node.a is node.a, a is b, node.b is node.b,
                    node.c is node.c, node.a is node.b))
        node = node.next
    return out


def made_real(n):
    """conversion boxes each raw slot, small ints from CPython's cache, in
    the order the attributes were set"""
    head = None
    for i in range(n):
        head = Slots(i - 3, i * 0.5, i % 2 == 0, head)
    kept = []
    node = head
    while node is not None:
        kept.append(node)
        node = node.next
    out = []
    for k in kept:
        out.append((list(k.__dict__), k.a, k.a is (k.a + 0), k.b, type(k.b),
                    k.c is True))
    return out


class Firsts:
    def __init__(self, i, next):
        # a join: the body is never inlined
        if i % 3:
            self.f = float('nan') if i % 5 == 0 else i * 0.5
            self.n = i * 1000003 - 7
        else:
            self.n = None
        self.flag = i % 2 == 0
        if i % 4 == 0:
            self.late = 'late'
        self.next = next


def first_stores(n):
    """an __init__ not inlined stores ints, floats, NaN, None, True and
    False into a compact instance's unset slots, some only on one path:
    read back, missing ones fall back to the class, in CPython's order"""
    head = None
    for i in range(n):
        head = Firsts(i, head)
    out = []
    node = head
    while node is not None:
        f = getattr(node, 'f', 'unset')
        out.append((repr(f), f is f, node.n, node.flag,
                    getattr(node, 'late', None), hasattr(node, 'f')))
        node = node.next
    return out, [list(k.__dict__) for k in (head, head.next, head.next.next)]


def many_layouts(n):
    """more layouts at one site than are compiled for"""
    kinds = [None, True, False, 1, 1.5, 'x', 10 ** 30]
    head = None
    for i in range(n):
        head = Slots(kinds[i % 7], kinds[(i // 7) % 7],
                     kinds[(i // 49) % 7], head)
    out = []
    while head is not None:
        out.append((head.a, head.b, head.c))
        head = head.next
    return out


# id(): an instance whose id was taken goes compact keeping that
# address, and a compact one is given the address it has once real
def ids_kept_compact(n):
    node = None
    ids = []
    for i in range(n):
        node = Node(i, node)
        ids.append(id(node) - 0 == id(node))
        if i == 1:
            first = id(node)
    second = node
    while second.next is not None and second.next.next is not None:
        second = second.next
    return (ids.count(True), first == id(second),
            ctypes.cast(first, ctypes.py_object).value is second,
            walk(node)[-3:])


def ids_compared(n):
    t = None
    same = 0
    for i in range(n):
        u = Tree(t, None, i)
        if t is not None and id(u.left) == id(t) and id(u) != id(t):
            same += 1
        t = u
    return same, t.left.left.v


def id_of_compact(n):
    node = None
    for i in range(n):
        node = Node(i, node)
    a = node.next.next
    i = id(a)
    j = id(node.next.next) + 8
    return (i == j - 8, ctypes.cast(i, ctypes.py_object).value is a,
            a is node.next.next, repr(a), walk(node)[:3])


IDSEEN = []


class IdKey:
    """a sort key that reads an id from the caller's frame"""
    def __init__(self, v):
        self.v = v

    def __lt__(self, other):
        caller = sys._getframe(1)
        while caller.f_code is not id_frame_read.__code__:
            caller = caller.f_back
        k = caller.f_locals['k']
        IDSEEN.append(ctypes.cast(k, ctypes.py_object).value.x)
        return self.v < other.v


def id_frame_read(n):
    del IDSEEN[:]
    node = None
    for i in range(n):
        node = Node(i, node)
    k = id(node.next) + 0
    keys = sorted([IdKey(2), IdKey(1)])
    return (list(IDSEEN), k == id(node.next), [k.v for k in keys],
            walk(node)[:2])


def id_slots_freed(n):
    # many compact instances with ids, all dying, then again
    out = []
    for r in range(3):
        node = None
        for i in range(n):
            node = Node(i, node)
            out.append(id(node) == id(node))
        out.append(len(walk(node)))
    return out.count(True), out[-1]


CASES = [
    ('built', "[(0,), (1,), (2,), (3,), (50,)]", {}),
    ('tree', "[(0,), (1,), (2,), (30,)]", {}),
    ('read_in_loop', "[(50,)]", {}),
    ('written_in_loop', "[(20,)]", {}),
    ('printed', "[(10,)]", {}),
    ('stored_in_list', "[(20,)]", {}),
    ('c_function', "[(10,)]", {}),
    ('identity', "[(10,)]", {}),
    ('identity_kept', "[(10,)]", {}),
    ('walked_with_c', "[(0,), (1,), (20,)]", {}),
    ('isinstance_kinds', "[(10,)]", {}),
    ('pieces_and_append', "[(10,)]", {}),
    ('str_method_index', "[(10,)]", {}),
    ('held_frame_read', "[(3,), (10,)]", {}),
    ('held_unread', "[(10,)]", {}),
    ('referrers_held', "[(10,)]", {}),
    ('stack_held_listed', "[(3,), (10,)]", {}),
    ('collected', "[(10,)]", {}),
    ('collected_in_loop', "[(30,)]", {}),
    ('referrers', "[(10,)]", {}),
    ('held_dies', "[(10,)]", {}),
    ('finalised', "[(10,)]", {}),
    ('on_threads', "[(3000,)]", {}),
    ('freed_at_callee_return', "[(3,), (20,)]", {}),
    ('weakref_callbacks', "[(3,), (20,)]", {}),
    ('returned_compact', "[(3,), (20,)]", {}),
    ('returned_nested', "[(3,), (20,)]", {}),
    ('returned_to_c', "[(3,), (20,)]", {}),
    ('freed_after_exception', "[(3,), (20,)]", {}),
    ('rebuilt_walks', "[(0,), (3,), (200,)]", {}),
    ('unlinked_walk', "[(1,), (5,), (200,)]", {}),
    ('dead_at_loop_head', "[(1,), (200,)]", {}),
    ('init_with_branch', "[(1,), (3,), (200,)]", {}),
    ('raw_kinds', "[(1,), (10,)]", {}),
    ('float_values', "[(14,)]", {}),
    ('nan_slots_check', "[(14,)]", {}),
    ('widened', "[(3,), (20,)]", {}),
    ('aliased', "[(10,)]", {}),
    ('callee_widens', "[(10,)]", {}),
    ('same_values', "[(10,)]", {}),
    ('made_real', "[(10,)]", {}),
    ('first_stores', "[(3,), (40,)]", {}),
    ('many_layouts', "[(400,)]", {}),
    ('ids_kept_compact', "[(3,), (20,)]", {}),
    ('ids_compared', "[(3,), (20,)]", {}),
    ('id_of_compact', "[(3,), (20,)]", {}),
    ('id_frame_read', "[(3,), (10,)]", {}),
    ('id_slots_freed', "[(300,)]", {}),
]
