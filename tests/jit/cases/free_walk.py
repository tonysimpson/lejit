# Compact blocks freed with what they alone hold: finalisers that run
# Python, make and free blocks, collect and resurrect; weakref callbacks;
# chains and nestings too deep for a recursive free; and big lists and
# dicts of floats and strs. Finalisers run in no promised order among
# those freed together (unordered), but before the next statement.
import gc, weakref

LOG = []
KEPT = []
WREFS = []


def unordered(log):
    # each run of entries between markers (strs) sorted
    out, run = [], []
    for e in log + [None]:
        if isinstance(e, tuple):
            run.append(e)
            continue
        out += sorted(run)
        run = []
        if e is not None:
            out.append(e)
    return out


class Node:
    def __init__(self, item, next):
        self.item = item
        self.next = next


class Pair:
    def __init__(self, a, b):
        self.a = a
        self.b = b


# recursive, so not inlined: what it is given goes compact
def touch(b, n):
    if n > 0:
        return touch(b, n - 1)
    return b


def chain_sum(n):
    c = None
    for j in range(n):
        c = Node(j * 0.5, c)
    touch(c, 1)
    total = 0.0
    while c is not None:
        total += c.item
        c = c.next
    return total


class Fin:
    def __init__(self, k):
        self.k = k
        self.name = 'fin%d' % k

    def __del__(self):
        # makes and frees blocks, and collects, while blocks are freed
        LOG.append(('del', self.k, chain_sum(self.k % 7), len(self.name)))
        if self.k % 5 == 2:
            gc.collect()
        if self.k % 3 == 0:
            KEPT.append(self)


class Fl(float):
    def __del__(self):
        LOG.append(('fl', float(self)))


def dels_touch_others(n):
    del LOG[:]
    del KEPT[:]
    for r in range(3):
        # shallow, as CPython's own frees of deep nestings run late
        held = []
        for i in range(n):
            held.append(Node(Fin(i + 10 * r),
                             Node(i * 0.25, Node(Pair('s%d' % i, Fl(i)), None))))
        touch(held, 1)
        held = None
        LOG.append('freed')
    kept = sorted((f.k, f.name) for f in KEPT)
    del KEPT[:]
    LOG.append('let go')
    return unordered(LOG), kept


def callback(ref):
    LOG.append(('cb', WREFS.index(ref) if ref in WREFS else -1,
                chain_sum(3)))


def weakref_callbacks(n):
    del LOG[:]
    del WREFS[:]
    for r in range(2):
        head = None
        for i in range(n):
            head = Node(i, head)
            WREFS.append(weakref.ref(head, callback))
            head = Node(Fin(i), head)
        touch(head, 1)
        head = None
        LOG.append(('dead', sum(w() is None for w in WREFS)))
        LOG.append('freed')
        del WREFS[:]
    del KEPT[:]
    return unordered(LOG)


def deep_chain(n):
    out = []
    for r in range(2):
        head = None
        for i in range(n):
            head = Node(i, head)
        touch(head, 1)
        out.append(head.item)
        head = None
    return out


def deep_lists(n):
    out = []
    x = []
    for i in range(n):
        x = [x, i * 1.5]
    touch(x, 1)
    out.append(x[1])
    x = None
    t = ()
    for i in range(n):
        t = (t, 'k')
    touch(t, 1)
    out.append(len(t))
    t = None
    d = {}
    for i in range(n):
        d = {'d': d, 'f': i * 0.5}
    touch(d, 1)
    out.append(d['f'])
    d = None
    p = None
    for i in range(n):
        p = Pair([p], (i, str(i)))
    touch(p, 1)
    out.append(p.b)
    p = None
    return out


def big_containers(n):
    out = []
    shared = 'shared'
    kept = []
    for r in range(3):
        floats = [i * 0.5 + r for i in range(n)]
        strs = [str(i + r) for i in range(n)]
        mixed = [i * 0.5 if i % 2 else str(i) for i in range(n)]
        by_str = {str(i): i * 0.5 for i in range(n)}
        by_float = {i * 0.5: str(i) + shared for i in range(n)}
        pairs = [(i * 0.25, str(i)) for i in range(n)]
        nodes = [Node(i * 0.5, 'n%d' % i) for i in range(n)]
        kept.append(strs[r])
        kept.append(mixed[2])
        touch(nodes, 1)
        out.append((sum(floats), len(''.join(strs)), len(mixed),
                    sum(by_str.values()), len(by_float), pairs[-1],
                    nodes[-1].next))
        floats = strs = mixed = by_str = by_float = pairs = nodes = None
    out.append(kept)
    return out


CASES = [
    ('dels_touch_others', "[(1,), (12,)]", {}),
    ('weakref_callbacks', "[(1,), (8,)]", {}),
    ('deep_chain', "[(200000,)]", {}),
    ('deep_lists', "[(100000,)]", {}),
    ('big_containers', "[(10,), (20000,)]", {}),
]
