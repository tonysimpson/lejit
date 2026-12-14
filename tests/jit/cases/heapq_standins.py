# heapq's functions compiled from LeJIT's Python standins
# (lejit/_standins.py): results, the order of the comparisons and the frame
# each sees as its caller, errors and their messages, an exception from
# __lt__ mid-sift, a list changed during a comparison, list subclasses,
# and the max-heap functions where _heapq has them.
import heapq
import sys

import _heapq

LOG = []


def tb_names(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append(tb.tb_frame.f_code.co_name)
        tb = tb.tb_next
    return out


def run(f):
    try:
        r = f()
        return getattr(r, 'v', r)
    except Exception as e:
        return ('raised', type(e).__name__, str(e), tb_names(e)[1:])


class Item:
    def __init__(self, v):
        self.v = v

    def __lt__(self, other):
        LOG.append((self.v, other.v, sys._getframe(1).f_code.co_name))
        return self.v < other.v

    def __repr__(self):
        return 'Item(%r)' % (self.v,)


def values(heap):
    return [x.v for x in heap]


def items(i, n):
    return [Item((k * 7 + i) % 11) for k in range(n)]


def results(n):
    out = []
    for i in range(n):
        h = []
        for x in items(i, 9):
            heapq.heappush(h, x)
        out.append(values(h))
        out.append([heapq.heappop(h).v for _ in range(4)])
        out.append(heapq.heapreplace(h, Item(i)).v)
        out.append(heapq.heappushpop(h, Item(i - 1)).v)
        out.append(heapq.heappushpop(h, Item(20)).v)
        out.append(heapq.heappushpop([], Item(i)).v)
        h2 = items(i, 12)
        heapq.heapify(h2)
        out.append(values(h2))
        out.append(values(heapq.nsmallest(3, items(i, 10))))
        out.append(values(heapq.nlargest(3, items(i, 10))))
        out.append(values(heapq.merge(sorted(items(i, 4), key=lambda x: x.v),
                                      sorted(items(i + 1, 4),
                                             key=lambda x: x.v))))
        h3 = [i, 3, 1]
        heapq.heapify(h3)
        heapq.heappush(h3, 0)
        out.append([heapq.heappop(h3), h3])
        out.append(LOG[:])
        LOG.clear()
    return out


def big(n):
    """heapify of more than 2500 items: the C sifts row by row"""
    out = []
    for i in range(n):
        h = [Item((k * 7919 + i) % 3001) for k in range(2600)]
        heapq.heapify(h)
        out.append(values(h)[:40])
        out.append(len(LOG))
        out.append(LOG[:20] + LOG[-20:])
        LOG.clear()
    return out


def errors(n):
    out = []
    for i in range(n):
        out.append([run(lambda: heapq.heappush((), 1)),
                    run(lambda: heapq.heappush([])),
                    run(lambda: heapq.heappush([], 1, 2)),
                    run(lambda: heapq.heappop(None)),
                    run(lambda: heapq.heappop([])),
                    run(lambda: heapq.heapreplace([], i)),
                    run(lambda: heapq.heapreplace({}, i)),
                    run(lambda: heapq.heappushpop('ab', i)),
                    run(lambda: heapq.heapify(i)),
                    run(lambda: heapq.heapify()),
                    run(lambda: heapq.heappush(heap=[], item=i)),
                    run(lambda: heapq.heappush([1, 2], 'a')),
                    run(lambda: heapq.heappop([1, 'a', 2])),
                    run(lambda: heapq.heapify([3, 'a', None]))])
    return out


class Fails:
    def __init__(self, v, at):
        self.v = v
        self.at = at

    def __lt__(self, other):
        LOG.append((self.v, other.v))
        if self.v == self.at or other.v == self.at:
            raise ValueError(self.at)
        return self.v < other.v


def raising(n):
    """an exception from __lt__ part way: the list as the C leaves it"""
    out = []
    for i in range(n):
        at = i % 7
        h = [Fails(v, -1) for v in range(8)]
        x = Fails(at - 10, at - 10)
        out.append(run(lambda: heapq.heappush(h, x)))
        out.append(values(h))
        h = [Fails(v, at) for v in range(8)]
        out.append(run(lambda: heapq.heappop(h)))
        out.append(values(h))
        h = [Fails(v, at) for v in range(9, 0, -1)]
        out.append(run(lambda: heapq.heapify(h)))
        out.append(values(h))
        h = [Fails(v, at) for v in range(8)]
        out.append(run(lambda: heapq.heapreplace(h, Fails(5, at))))
        out.append(run(lambda: heapq.heappushpop(h, Fails(at, at))))
        out.append(values(h))
        out.append(LOG[:])
        LOG.clear()
    return out


class Changes:
    """__lt__ changes the heap it is in on the comparison numbered 'at':
    grows or shrinks it, or swaps two of its items"""
    def __init__(self, v, heap, at, how):
        self.v = v
        self.heap = heap
        self.at = at
        self.how = how

    def __lt__(self, other):
        LOG.append((self.v, other.v))
        if len(LOG) == self.at:
            h = self.heap
            if self.how == 'grow':
                h.append(h[0])
            elif self.how == 'shrink':
                h.pop()
            elif self.how == 'swap':
                h[0], h[-1] = h[-1], h[0]
            elif self.how == 'empty':
                del h[:]
        return self.v < other.v


def changed_heap(at, how):
    LOG.clear()
    h = []
    h.extend(Changes(v, h, at, how) for v in (5, 2, 8, 1, 9, 3, 7))
    return h, Changes(4, h, at, how)


def changed(n):
    """each function called by name, as only a call compiled code knows
    is the standin's"""
    out = []
    for i in range(n):
        at = i % 6 + 1
        for how in ('grow', 'shrink', 'swap', 'empty'):
            h, x = changed_heap(at, how)
            out.append((run(lambda: heapq.heappush(h, x)), values(h),
                        LOG[:]))
            h, x = changed_heap(at, how)
            out.append((run(lambda: heapq.heappop(h)), values(h),
                        LOG[:]))
            h, x = changed_heap(at, how)
            out.append((run(lambda: heapq.heapify(h)), values(h),
                        LOG[:]))
            h, x = changed_heap(at, how)
            out.append((run(lambda: heapq.heapreplace(h, x)), values(h),
                        LOG[:]))
            h, x = changed_heap(at, how)
            out.append((run(lambda: heapq.heappushpop(h, x)), values(h),
                        LOG[:]))
    return out


class SubList(list):
    def __getitem__(self, i):
        LOG.append(('getitem', i))
        return list.__getitem__(self, i)

    def __len__(self):
        LOG.append('len')
        return list.__len__(self)


def subclasses(n):
    out = []
    for i in range(n):
        h = SubList([5, i, 3])
        heapq.heapify(h)
        heapq.heappush(h, 1)
        out.append([heapq.heappop(h), heapq.heapreplace(h, 7),
                    heapq.heappushpop(h, 0), list(h)])
        out.append(LOG[:])
        LOG.clear()
    return out


heappush_max, heappop_max, heapreplace_max, heappushpop_max, heapify_max = [
    getattr(_heapq, name, None) or getattr(_heapq, '_' + name, None)
    for name in ('heappush_max', 'heappop_max', 'heapreplace_max',
                 'heappushpop_max', 'heapify_max')]


def max_heaps(n):
    out = []
    for i in range(n):
        h = items(i, 10)
        heapify_max(h)
        out.append(values(h))
        out.append(heappop_max(h).v)
        out.append(heapreplace_max(h, Item(i)).v)
        out.append(run(lambda: heappop_max([])))
        out.append(run(lambda: heapreplace_max((), 1)))
        out.append(LOG[:])
        LOG.clear()
    return out


def max_heaps_public(n):
    """the max-heap functions public since 3.14"""
    out = []
    for i in range(n):
        h = items(i, 10)
        heapq.heapify_max(h)
        heapq.heappush_max(h, Item(i + 3))
        out.append(heapq.heappushpop_max(h, Item(i - 2)).v)
        out.append(heapq.heappushpop_max(h, Item(30)).v)
        out.append(run(lambda: heapq.heappush_max(None, 1)))
        out.append(run(lambda: heapq.heappushpop_max([], Item(i))))
        out.append(values(h))
        out.append(LOG[:])
        LOG.clear()
    return out


CASES = [
    ('results', [(30,)], {}),
    ('big', [(2,)], {}),
    ('errors', [(30,)], {}),
    ('raising', [(30,)], {}),
    ('changed', [(30,)], {}),
    ('subclasses', [(30,)], {}),
    ('max_heaps', [(30,)], {}),
] + ([('max_heaps_public', [(30,)], {})]
     if hasattr(heapq, 'heappush_max') else [])
