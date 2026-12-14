# A compact block is freed as its last local and the last slot referring
# to it go, at the instruction CPython frees the object: the real objects
# its slots hold go then too, so their __del__ and weakref callbacks run
# at the same point in each case's log as in CPython, in no promised order
# among those freed together (unordered).
import gc, weakref
from not_inlined import not_inlined

LOG = []


def unordered(log):
    # each run of finalisers in log sorted: their order isn't promised
    out, run = [], []
    for e in log + [None]:
        if isinstance(e, tuple) and e[0] == 'del':
            run.append(e)
            continue
        out += sorted(run)
        run = []
        if e is not None:
            out.append(e)
    return out


class Res:
    # a class with __del__ is never compact: the blocks hold it real
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('del', self.k))


class N:
    def __init__(self, r, next):
        self.r = r
        self.next = next


class Tree:
    def __init__(self, left, right, r):
        self.left = left
        self.right = right
        self.r = r


class Stack:
    def __init__(self):
        self.head = None


# recursive, so not inlined: what it is given goes compact
def touch(b, n):
    if n > 0:
        return touch(b, n - 1)
    return b.r.k


def none_in_loop(n):
    del LOG[:]
    b = None
    for i in range(n):
        b = N(Res(i), None)
        touch(b, 1)
        b = None
        LOG.append(i)
    return LOG[:]


def del_local(n):
    del LOG[:]
    for i in range(n):
        b = N(Res(i), None)
        touch(b, 1)
        LOG.append(('before', i))
        del b
        LOG.append(i)
    return LOG[:]


def replaced(n):
    del LOG[:]
    b = N(Res(-1), None)
    for i in range(n):
        touch(b, 1)
        b = N(Res(i), None)
        LOG.append(i)
    touch(b, 1)
    b = None
    LOG.append('end')
    return LOG[:]


def build(n):
    head = None
    for i in range(n):
        head = N(Res(i), head)
    return head


def list_deleted(n):
    del LOG[:]
    for round in range(3):
        head = None
        for i in range(n):
            head = N(Res(i), head)
        touch(head, 1)
        LOG.append('built')
        del head
        LOG.append(('deleted', round))
    return unordered(LOG)


def popped_inline(n):
    del LOG[:]
    head = None
    for i in range(n):
        head = N(Res(i), head)
    touch(head, 1)
    while head is not None:
        LOG.append(('pop', head.r.k))
        head = head.next
    LOG.append('end')
    return LOG[:]


def pop(st):
    node = st.head
    st.head = node.next
    return node.r.k


def pop_far(st, n):
    if n > 0:
        return pop_far(st, n - 1)
    node = st.head
    st.head = node.next
    return node.r.k


def popped_helper(n):
    del LOG[:]
    st = Stack()
    for i in range(n):
        st.head = N(Res(i), st.head)
    touch(st.head, 1)
    while st.head is not None:
        LOG.append(('pop', pop(st)))
    LOG.append('end')
    return LOG[:]


def popped_far(n):
    del LOG[:]
    st = Stack()
    for i in range(n):
        st.head = N(Res(i), st.head)
    while st.head is not None:
        LOG.append(('pop', pop_far(st, 1)))
    LOG.append('end')
    return LOG[:]


def unlinked(n):
    del LOG[:]
    t = None
    for i in range(n):
        t = Tree(t, Tree(None, None, Res(-i)), Res(i))
    touch(t, 1)
    node = t
    while node is not None:
        node.right = None
        LOG.append(('cut', node.r.k))
        node = node.left
    t = node = None
    LOG.append('end')
    return unordered(LOG)


def unlinked_kept(n):
    del LOG[:]
    t = None
    for i in range(n):
        t = Tree(t, Tree(None, None, Res(-i)), Res(i))
    touch(t, 1)
    node = t
    while node is not None:
        right = node.right
        node.right = None
        LOG.append(('cut', right.r.k))
        right = None
        LOG.append('dropped')
        node = node.left
    t = None
    LOG.append('end')
    return unordered(LOG)


def calls(n):
    def cb(ref):
        LOG.append('callback')
    del LOG[:]
    refs = []
    for i in range(n):
        r = Res(i)
        refs.append(weakref.ref(r, cb))
        b = N(r, None)
        r = None
        touch(b, 1)
        b = None
        LOG.append(i)
    return LOG[:]


KEPT = []


def kept_by_c(n):
    del LOG[:]
    for i in range(n):
        b = N(Res(i), None)
        touch(b, 1)
        KEPT.append(b)
        b = None
        LOG.append(i)
    LOG.append('kept')
    del KEPT[:]
    LOG.append('end')
    return LOG[:]


def make_cycle(i):
    a = N(Res(i), None)
    b = N(Res(-i), a)
    a.next = b
    touch(a, 1)
    return i


def cycles(n):
    # freed at the return here, by the collector in CPython: only what is
    # freed by the collect is compared
    del LOG[:]
    for i in range(n):
        make_cycle(i)
    gc.collect()
    return sorted(LOG)


# called, not inlined: what they return reaches the caller compact
@not_inlined
def pairs_made(i):
    out = []
    for k in ('a', 'b'):
        out.append((k, str(i)))
    return out


@not_inlined
def nodes_made(i):
    out = []
    for k in range(2):
        out.append(N(None, i + k))
    return out


def shown(x):
    for _ in range(2):
        r = repr(x)
    return len(r)


def item_outlives_its_list(n):
    # the list goes as the item is read, the item still a local's; the
    # callee that makes it real must not forget it
    total = []
    for i in range(n):
        x = pairs_made(i)[1]
        shown(x)
        total.append(x[1])
        y = nodes_made(i)[1]
        shown(y)
        total.append(y.next)
    return total


def found_in(c):
    return [('a', 1), ('t', (c, 2))]


def found(key, whole):
    # the list goes with its iterator, popped before the return, while the
    # inner tuple read through an item of it is still a local's
    for k, v in found_in(key):
        if k == 't':
            if whole:
                return v
            break
    return k


def item_of_item_outlives_its_list(n):
    return [(found(i, True), found(i, False)) for i in range(n)]


class Raw:
    pass


def given_back(x):
    return touch_back(x, 1)


def touch_back(x, n):
    if n > 0:
        return touch_back(x, n - 1)
    return x


def returned_as_given(n):
    # the callee returns the block it was given: dropping one value of it
    # leaves the other
    total = 0
    for i in range(n):
        a = Raw()
        a.v = i
        b = given_back(a)
        a = None
        total += b.v
        a = Raw()
        a.v = i
        a.w = 'w'
        b = given_back(a)
        a = None
        total += b.v
    return total


def cycles_counted(n):
    # dead cycles of compact blocks are made real for gc.collect(), which
    # counts them as CPython's does; the first collection keeps an automatic
    # one out of the loop, which would take some of them in a plain run
    gc.collect()
    for i in range(n):
        l = []
        t = (l,)
        l.append(t)
    l = t = None
    return gc.collect() >= n


def cycle_counted_exactly():
    # what compiled code left on the stack or in registers doesn't keep it
    l = []
    t = (l,)
    l.append(t)
    gc.collect()
    del t
    del l
    return gc.collect()


class Lock:
    def __init__(self):
        self.locked = False

    def acquire(self):
        self.locked = True


class OtherLock(Lock):
    pass


class Condition:
    def __init__(self, lock):
        self._lock = lock
        self.acquire = lock.acquire
        try:
            self._release_save = lock._release_save
        except AttributeError:
            pass


def given_to_init(n):
    # __init__ makes the lock real; the instance made for it still holds
    # the lock's block
    out = []
    for i in range(n):
        out.append(Condition(Lock())._lock.locked)
        out.append(Condition(OtherLock())._lock.locked)
    return out


CASES = [
    ('none_in_loop', "[(20,)]", {}),
    ('del_local', "[(20,)]", {}),
    ('replaced', "[(20,)]", {}),
    ('list_deleted', "[(10,)]", {}),
    ('popped_inline', "[(20,)]", {}),
    ('popped_helper', "[(20,)]", {}),
    ('popped_far', "[(20,)]", {}),
    ('unlinked', "[(10,)]", {}),
    ('unlinked_kept', "[(10,)]", {}),
    ('calls', "[(20,)]", {}),
    ('kept_by_c', "[(20,)]", {}),
    ('cycles', "[(20,)]", {}),
    ('item_outlives_its_list', "[(20,)]", {}),
    ('item_of_item_outlives_its_list', "[(20,)]", {}),
    ('returned_as_given', "[(50,)]", {}),
    ('cycles_counted', "[(50,)]", {}),
    ('cycle_counted_exactly', "[()]", {}),
    ('given_to_init', "[(1,), (5,)]", {}),
]
