# Instances that stay blocks across generator steps and pauses: the
# caller's own across a step, one given to a generator as a parameter
# (its block holds the block's word, its body starts with it), and the
# body's across its yields. Each is read through frames and the
# collector while it is a block, made real by another holder while the
# body is paused, and changed by the caller between steps; a cycle from a
# parameter back to its generator is made real and freed.
import gc, sys, weakref


class Node:
    def __init__(self, left, value, right):
        self.left = left
        self.value = value
        self.right = right

    def __iter__(self):
        if self.left is not None:
            yield from self.left
        yield self.value
        if self.right is not None:
            yield from self.right


def tree(lo, hi):
    if lo >= hi:
        return None
    mid = (lo + hi) // 2
    return Node(tree(lo, mid), mid, tree(mid + 1, hi))


def walked(n):
    out = []
    for k in range(n):
        out.append(list(tree(0, k)) == list(range(k)))
        t = tree(0, k + 3)
        s = 0
        for v in t:
            s += v
        out.append(s)
    return out


def walked_real_first(n):
    # the body's first start with a real node, then with blocks
    out = [list(tree(0, 5))]
    for k in range(n):
        out.append(sum(v for v in tree(0, k + 2)))
        total = 0
        for v in tree(0, k + 4):
            total += v
        out.append(total)
    return out


def reads(box):
    yield box.a
    yield box.a + 1


def caller_held(n):
    # the caller's block across the step, read from the body's caller
    # frame, and changed by the caller between steps
    def peek(box):
        f = sys._getframe(1)
        yield f.f_locals['box'].a
        yield box.a

    out = []
    for i in range(n):
        box = Node(None, i, None)
        box.a = i
        g = peek(box)
        out.append(next(g))
        box.a = i * 10
        out.append(next(g))
    return out


def param_frames(n):
    # the parameter read through the paused body's frame and the
    # generator's referents, and the unstarted one's frame
    out = []
    for i in range(n):
        box = Node(None, i, None)
        box.a = i
        g = reads(box)
        out.append(g.gi_frame.f_locals['box'].a)
        out.append(next(g))
        out.append(g.gi_frame.f_locals['box'] is box)
        box.a = 100
        out.append(next(g))
    return out


def param_referents(n):
    out = []
    for i in range(n):
        box = Node(None, i, None)
        box.a = i
        g = reads(box)
        out.append(next(g))
        # CPython 3.9 and earlier list the frame, which lists the locals
        near = gc.get_referents(g)
        out.append(any(r is box for r in near + [r for x in near
                                                 for r in gc.get_referents(x)]))
        box.a = 100
        out.append(next(g))
    return out


def made_real_while_paused(n):
    # the caller makes the block real (a C function holds it) while the
    # body holding it is paused; both go on with the same object
    out = []
    keep = []
    for i in range(n):
        box = Node(None, i, None)
        box.a = i
        g = reads(box)
        out.append(next(g))
        keep.append(box)
        box.a = -i
        out.append(next(g))
        out.append(keep[-1] is box)
    return out


def held_in_body(n):
    # a block the body makes, held across its yields and read by a
    # frame walk from the resumer
    def body(k):
        mine = Node(None, k, None)
        for j in range(3):
            mine.value += j
            yield mine.value
        yield mine

    out = []
    for i in range(n):
        g = body(i)
        out.append(next(g))
        out.append(g.gi_frame.f_locals['mine'].value)
        out.append(next(g))
        out.extend(x if isinstance(x, int) else x.value for x in g)
    return out


def param_cycle(n):
    out = []
    for i in range(n):
        box = Node(None, i, None)
        g = reads(box)
        box.a = i
        box.g = g
        out.append(next(g))
        watch = weakref.ref(box)
        del box, g
        gc.collect()
        out.append(watch() is None)
    return out


# the same cycle with nothing watching it: the collector frees both (the
# leak check)
def param_cycle_unwatched(n):
    out = []
    for i in range(n):
        box = Node(None, i, None)
        g = reads(box)
        box.a = i
        box.g = g
        out.append(next(g))
        del box, g
        gc.collect()
    return out


def param_cycle_unstarted(n):
    out = []
    for i in range(n):
        box = Node(None, i, None)
        g = reads(box)
        box.g = g
        f = g.gi_frame
        out.append(f.f_locals['box'].value)
        del f
        watch = weakref.ref(box)
        del box, g
        gc.collect()
        out.append(watch() is None)
    return out


HANDED_OFF_WHY = ('its frame goes to ceval as a generator it holds is made '
                  'real, and the collections it makes free its compiled code')

CASES = [
    ('walked', [(12,)], {}),
    ('walked_real_first', [(8,)], {}),
    ('caller_held', [(5,)], {}),
    ('param_frames', [(5,)], {}),
    ('param_referents', [(5,)], {}),
    ('made_real_while_paused', [(5,)], {}),
    ('held_in_body', [(5,)], {}),
    ('param_cycle', [(3,)], {}),
    ('param_cycle_unwatched', [(3,)], {}),
    ('param_cycle_unstarted', [(3,)], {'freed': HANDED_OFF_WHY}),
]
