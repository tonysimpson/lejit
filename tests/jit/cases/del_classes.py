# Instances of classes with __del__ may be virtual or compact. As one
# dies its __del__ runs on it, compiled, made real only where self escapes:
# once (PEP 442), with every attribute, an error in it reported as
# unraisable, and a resurrected object kept, real, with its state. A
# finaliser may run from the object's last use on, and no later than the
# next call, return or loop back edge after it was dropped; finalisers of
# objects dying together run in no promised order, so logs read at those
# points are sorted. Cycles are finalised by gc.collect(), as CPython's.
import gc, io, re, sys, threading, weakref
from not_inlined import not_inlined

LOG = []
KEEP = []


class D:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('del', self.k))


class Node:
    def __init__(self, k):
        self.k = k
        self.prev = None
        self.next = None

    def __del__(self):
        LOG.append(('del', self.k))


class Slotted:
    __slots__ = ('k', 'other')

    def __init__(self, k):
        self.k = k
        self.other = None

    def __del__(self):
        LOG.append(('del', self.k))


class Base:
    def __del__(self):
        LOG.append(('del', type(self).__name__, self.k))


class Sub(Base):
    def __init__(self, k):
        self.k = k


class SeesAll:
    def __init__(self, k):
        self.k = k
        self.name = 'n%d' % k
        self.items = [k, k + 1]
        self.f = k / 2

    def __del__(self):
        LOG.append(('del', sorted(vars(self).items())))


@not_inlined
def touch(o):
    return o.k


def sorted_log():
    out = sorted(LOG, key=repr)
    del LOG[:]
    return out


def pair_back_linked(n):
    del LOG[:]
    for i in range(n):
        a = Node(i)
        b = Node(-i)
        a.next = b
        b.prev = a
    del a, b
    gc.collect()
    return sorted_log()


def pair_touched(n):
    del LOG[:]
    for i in range(n):
        a = Node(i)
        b = Node(-i)
        a.next = b
        b.prev = a
        touch(a)
    del a, b
    gc.collect()
    return sorted_log()


def ring(n):
    del LOG[:]
    out = []
    for r in range(3):
        first = last = Node((r, 0))
        for i in range(1, n):
            node = Node((r, i))
            last.next = node
            node.prev = last
            last = node
        last.next = first
        first.prev = last
        del first, last, node
        gc.collect()
        out.append(sorted_log())
    return out


def dlist(n):
    # a doubly linked list taken apart from the front: each node dies as
    # it is unlinked, before the next pass of the loop
    del LOG[:]
    head = None
    for i in range(n):
        node = Node(i)
        node.next = head
        if head is not None:
            head.prev = node
        head = node
    del node
    seen = []
    while head is not None:
        nxt = head.next
        if nxt is not None:
            nxt.prev = None
        head.next = None
        head = nxt
        seen.append(len(LOG))
    seen.append(sorted_log())
    return seen


def parent_children(n):
    del LOG[:]
    out = []
    for r in range(3):
        parent = D(('p', r))
        parent.children = [D((r, i)) for i in range(n)]
        touch(parent)
        parent = None
        out.append(sorted_log())
    return out


def rebound_in_loop(n):
    del LOG[:]
    out = []
    o = D(-1)
    for i in range(n):
        out.append(len(LOG))
        o = D(i)
        o.x = i * 2
    out.append(len(LOG))
    del o
    out.append(sorted_log())
    return out


def returned_and_dropped(n):
    del LOG[:]
    out = []
    for i in range(n):
        make_one(i)
        out.append(len(LOG))
    return out, sorted_log()


@not_inlined
def make_one(i):
    o = D(i)
    o.y = i
    return o


class Resurrects:
    def __init__(self, k):
        self.k = k
        self.data = [k]

    def __del__(self):
        LOG.append(('del', self.k, self.data))
        KEEP.append(self)


def resurrect_once(n):
    del LOG[:], KEEP[:]
    for i in range(n):
        o = Resurrects(i)
        o.data.append(i + 1)
        del o
    kept = [(o.k, o.data, type(o).__name__) for o in KEEP]
    finalised = [gc.is_finalized(o) for o in KEEP] if hasattr(
        gc, 'is_finalized') else None
    del KEEP[:]
    # dropped again: __del__ doesn't run a second time
    return kept, finalised, sorted_log()


class ResurrectsTwice:
    def __init__(self, k):
        self.k = k
        self.times = 0

    def __del__(self):
        self.times += 1
        LOG.append(('del', self.k, self.times))
        KEEP.append(self)


def resurrect_twice(n):
    del LOG[:], KEEP[:]
    for i in range(n):
        o = ResurrectsTwice(i)
        del o
    first = [(o.k, o.times) for o in KEEP]
    held = KEEP[:]
    del KEEP[:]
    for o in held:
        o.times += 10
    del held, o
    return first, [(o.k, o.times) for o in KEEP], sorted_log()


class IntoContainer:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('del', self.k))
        HOLDER[self.k] = self


HOLDER = {}


def resurrect_into_container(n):
    del LOG[:]
    HOLDER.clear()
    for i in range(n):
        o = IntoContainer(i)
        del o
    got = sorted((k, v.k) for k, v in HOLDER.items())
    HOLDER.clear()
    return got, sorted_log()


class Raises:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('del', self.k))
        raise ValueError('bad %d' % self.k)


def raises(n):
    del LOG[:]
    seen = []
    old = getattr(sys, 'unraisablehook', None)

    def hook(u):
        seen.append((type(u.exc_value).__name__, str(u.exc_value),
                     getattr(u.object, '__qualname__', None), u.err_msg))

    if old is not None:
        sys.unraisablehook = hook
    else:
        # before 3.8: written to sys.stderr
        err, sys.stderr = sys.stderr, io.StringIO()
    try:
        for i in range(n):
            o = Raises(i)
            o.x = i
            del o
            LOG.append(('after', i))
    finally:
        if old is not None:
            sys.unraisablehook = old
        else:
            err, sys.stderr = sys.stderr, err
            seen = [re.sub(' at 0x[0-9a-f]+', '', line)
                    for line in err.getvalue().splitlines()]
    return LOG[:], sorted(seen)


class Breeds:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('del', self.k))
        if self.k > 0:
            child = Breeds(self.k - 1)
            child.k = self.k - 1


def creates_same_class(n):
    del LOG[:]
    for i in range(n):
        o = Breeds(i % 4)
        del o
        LOG.append('next')
    return LOG[:]


def slots(n):
    del LOG[:]
    out = []
    for i in range(n):
        a = Slotted(i)
        b = Slotted(-i)
        a.other = b
        b.other = a
        touch(a)
        out.append(len(LOG))
    del a, b
    gc.collect()
    for i in range(n):
        a = Slotted(i)
        a = None
        out.append(len(LOG))
    return out, sorted_log()


def weakrefs(n):
    del LOG[:]
    out = []
    for i in range(n):
        o = WithRef(i)
        r = weakref.ref(o, lambda w, i=i: LOG.append(('cb', i)))
        o.r = r
        out.append(r() is o)
        del o
        out.append(r() is None)
    return out, LOG[:]


class WithRef:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        # weakrefs are cleared after __del__ runs, as in CPython
        LOG.append(('del', self.k, self.r() is self))


def in_collect(n):
    del LOG[:]
    out = []
    for i in range(n):
        a = D(i)
        a.me = a
        del a
        out.append(len(LOG))
        gc.collect()
        out.append(len(LOG))
    return out


class CycleResurrects:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('del', self.k))
        if self.k == 0:
            KEEP.append(self)


def cycle_resurrects(n):
    del LOG[:], KEEP[:]
    a = CycleResurrects(0)
    b = CycleResurrects(1)
    a.other = b
    b.other = a
    del a, b
    gc.collect()
    first = sorted_log()
    kept = [(o.k, o.other.k, o.other.other is o) for o in KEEP]
    del KEEP[:]
    gc.collect()
    return first, kept, sorted_log()


def gen_holding(n):
    del LOG[:]
    out = []
    for i in range(n):
        g = holder(i)
        out.append(next(g))
        out.append(len(LOG))
        del g
        out.append(sorted_log())
    return out


def holder(i):
    o = D(i)
    o.v = i
    yield o.k
    yield o.v


def threads(n):
    del LOG[:]

    def work(t):
        for i in range(n):
            a = D((t, i))
            b = D((t, -i))
            a.b = b
            b = None
            a = None

    ts = [threading.Thread(target=work, args=(t,)) for t in range(4)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    gc.collect()
    return sorted_log()


class Changes:
    def __init__(self, k):
        self.k = k


def changed_del(n):
    # a class gains __del__ while instances are held, then loses it
    del LOG[:]
    held = [Changes(i) for i in range(n)]
    touch(held[0])
    Changes.__del__ = lambda self: LOG.append(('del', self.k))
    del held
    gained = sorted_log()
    held = [Changes(i) for i in range(n)]
    del Changes.__del__
    del held
    lost = sorted_log()
    return gained, lost


def changed_del_local(n):
    # a local alive as its class gains __del__
    del LOG[:]
    one = Changes(-1)
    touch(one)
    Changes.__del__ = lambda self: LOG.append(('del', self.k))
    del one
    gained = sorted_log()
    del Changes.__del__
    return gained


def made_after_change(n):
    del LOG[:]
    out = []
    for r in range(3):
        if r == 1:
            Changes.__del__ = lambda self: LOG.append(('del', self.k))
        if r == 2:
            del Changes.__del__
        for i in range(n):
            o = Changes((r, i))
            o.x = i
            del o
        out.append(sorted_log())
    return out


class ListSub(list):
    def __del__(self):
        LOG.append(('del', len(self)))


def builtin_subclass(n):
    del LOG[:]
    for i in range(n):
        o = ListSub(range(i))
        o.append(i)
        del o
    return LOG[:]


def inherited(n):
    del LOG[:]
    for i in range(n):
        o = Sub(i)
        o.x = i
        o = None
    return LOG[:]


def sees_all(n):
    del LOG[:]
    for i in range(n):
        o = SeesAll(i)
        o.extra = i
        del o
    return LOG[:]


def kept_in_list(n):
    del LOG[:]
    out = []
    items = []
    for i in range(n):
        items.append(D(i))
    touch(items[0])
    while items:
        items.pop()
        out.append(len(LOG))
    return out, sorted_log()


def container_stores(n):
    # dropped from a container by a store, pop, del or clear: finalised by
    # the loop's next pass
    del LOG[:]
    out = []
    items = [D(i) for i in range(n)]
    d = {i: D(('d', i)) for i in range(n)}
    touch(items[0])
    for i in range(n):
        out.append(len(LOG))
        items[i] = None
        d[i] = D(('again', i))
    out.append(len(LOG))
    for i in range(n):
        out.append(len(LOG))
        del d[i]
    out.append(len(LOG))
    items = [D(i) for i in range(n)]
    out.append(len(LOG))
    items.clear()
    for i in range(2):
        out.append(len(LOG))
    s = {D(i) for i in range(n)}
    s.pop()
    s = None
    for i in range(2):
        out.append(len(LOG))
    return out, sorted_log()


def thread_container_stores(n):
    # the same in another thread, while this one waits
    del LOG[:]
    out = []

    def work():
        items = [D(i) for i in range(n)]
        touch(items[0])
        for i in range(n):
            out.append(len(LOG))
            items[i] = None
        out.append(len(LOG))

    t = threading.Thread(target=work)
    t.start()
    t.join()
    return out, sorted_log()


def at_exit(n):
    # dropped from containers just before the program ends: finalised
    # before it exits, as in CPython
    import subprocess
    code = ('import sys; sys.path[:0] = %r\n'
            'import lejit; lejit.start()\n'
            'class D:\n'
            '    def __del__(self): print("del", self.k)\n'
            'def make(k):\n'
            '    o = D(); o.k = k; o.other = D(); o.other.k = -k\n'
            '    return o\n'
            'def run(n):\n'
            '    for r in range(n):\n'
            '        items = [make(i) for i in range(3)]\n'
            '        items[0] = None\n'
            '        items.clear()\n'
            '    held = [make(i) for i in range(3)]\n'
            '    held[1] = None\n'
            '    held.clear()\n'
            'run(20)\n' % (sys.path[:2],))
    if 'lejit' not in sys.modules:
        code = code.replace('import lejit; lejit.start()', '')
    r = subprocess.run([sys.executable, '-c', code], capture_output=True,
                       text=True, timeout=60)
    return r.returncode, sorted(r.stdout.split('\n')), r.stderr


class Home:
    def __init__(self):
        self.items = []


class StoresSelf:
    def __init__(self, k, home):
        self.k = k
        self.home = home

    def __del__(self):
        LOG.append(('del', self.k))
        self.home.items.append(self)


def stored_by_finaliser(n):
    # __del__ stores self into a container that lives on: the object
    # lives on, and dropped again it isn't finalised again
    del LOG[:]
    home = Home()
    for i in range(n):
        o = StoresSelf(i, home)
        o.x = i
        del o
    kept = [o.k for o in home.items]
    first = sorted_log()
    home.items = []
    return kept, first, sorted_log()


class Escapes:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('del', self.k, len(repr(self)) > 0, self.k in [self.k]))
        SEEN.append(type(self).__name__)


SEEN = []


def escapes_in_finaliser(n):
    # self given to C code in __del__ (repr) but kept by nothing: freed,
    # and finalised once
    del LOG[:], SEEN[:]
    for i in range(n):
        o = Escapes(i)
        o.v = [i]
        del o
    pair = [Escapes('a'), Escapes('b')]
    pair[0].other, pair[1].other = pair[1], pair[0]
    del pair
    gc.collect()
    return sorted(SEEN), sorted_log()


def _closure_class(tag):
    class Closed:
        def __init__(self, k):
            self.k = k

        def __del__(self):
            LOG.append((tag, self.k))
    return Closed


Closed = _closure_class('closed')


def closure_finaliser(n):
    # a __del__ that reads a free variable runs on the real object
    del LOG[:]
    for i in range(n):
        o = Closed(i)
        o.x = i
        del o
    a, b = Closed('a'), Closed('b')
    a.other, b.other = b, a
    del a, b
    gc.collect()
    return sorted_log()


def runs_on_block(n):
    # a dying block's __del__ runs on the block, compiled, not on a real
    # object made of it: alone, and in a dead cycle; one whose death finds
    # the eval breaker due is made real, for CPython's dealloc to run it
    import lejit._core
    del LOG[:]
    before = lejit._core._stats()['dels']
    for i in range(n):
        o = D(i)
        o.x = i
        o = None
        a, b = D(('a', i)), D(('b', i))
        a.other, b.other = b, a
        a = b = None
    gc.collect()
    after = lejit._core._stats()['dels']
    # some may die another way (made real by a collection's callbacks
    # or by C code meanwhile): most run on their blocks
    on_block = after['on_block'] - before['on_block']
    return len(LOG), on_block >= n


class Replaced:
    def __init__(self, k):
        self.k = k

    def __del__(self):
        LOG.append(('first', self.k))


def _second(self):
    LOG.append(('second', self.k))


def _third(self):
    LOG.append(('third', self.k))


def replaced_del(n):
    # the class's __del__ replaced, then that function's code, between
    # deaths of blocks of one layout
    del LOG[:]
    was = Replaced.__dict__['__del__']
    try:
        for i in range(n):
            o = Replaced(i)
            o = None
        Replaced.__del__ = _second
        for i in range(n):
            o = Replaced(i)
            o = None
        code = _second.__code__
        _second.__code__ = _third.__code__
        try:
            for i in range(n):
                o = Replaced(i)
                o = None
        finally:
            _second.__code__ = code
    finally:
        Replaced.__del__ = was
    return LOG[:]


def _feature(name):
    try:
        import lejit._core
    except ImportError:
        return False
    return bool(dict(lejit._core._build['features']).get(name))


# where no type watcher hands the frame off as its class changes
CLASS_UNWATCHED = {} if _feature('LE_HAS_TYPE_WATCHERS') else {
    'xfail': 'an instance alive as its class gains __del__ dies without '
             'running it (KNOWN_BUGS)'}

CASES = [
    ('pair_back_linked', "[(10,)]", {}),
    ('pair_touched', "[(10,)]", {}),
    ('ring', "[(5,)]", {}),
    ('dlist', "[(10,)]", {}),
    ('parent_children', "[(5,)]", {}),
    ('rebound_in_loop', "[(10,)]", {}),
    ('returned_and_dropped', "[(10,)]", {}),
    ('resurrect_once', "[(5,)]", {}),
    ('resurrect_twice', "[(5,)]", {}),
    ('resurrect_into_container', "[(5,)]", {}),
    ('raises', "[(5,)]", {}),
    ('creates_same_class', "[(8,)]", {}),
    ('slots', "[(5,)]", {}),
    ('weakrefs', "[(5,)]", {}),
    ('in_collect', "[(5,)]", {}),
    ('cycle_resurrects', "[(1,)]", {}),
    ('gen_holding', "[(5,)]", {}),
    ('threads', "[(50,)]", {}),
    ('changed_del', "[(5,)]", {}),
    ('changed_del_local', "[(1,)]", CLASS_UNWATCHED),
    ('made_after_change', "[(5,)]", {}),
    ('builtin_subclass', "[(5,)]", {}),
    ('inherited', "[(5,)]", {}),
    ('sees_all', "[(5,)]", {}),
    ('kept_in_list', "[(10,)]", {}),
    ('container_stores', "[(5,)]", {}),
    ('thread_container_stores', "[(5,)]", {}),
    ('replaced_del', "[(5,)]", {}),
    ('stored_by_finaliser', "[(5,)]", {}),
    ('escapes_in_finaliser', "[(5,)]", {}),
    ('closure_finaliser', "[(5,)]", {}),
    ('runs_on_block', "[(20,)]",
     {'checked': 'it reads the counts of a checked build',
      'expected': [(60, True)]}),
    ('at_exit', "[(1,)]", {'leaks': 'it runs a child process',
                           'objects': 'it runs a child process',
                           'timeout': (90, 'it runs a child process for '
                                           'each call, in every round')}),
]
