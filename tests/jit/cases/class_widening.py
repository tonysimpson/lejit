# A class's compact blocks share one layout, whose slot formats widen as
# values of other kinds are stored: an int slot then given a str, True then
# False, None then an instance. Blocks made before a widening move to the
# wider layout when compiled code next checks them; their values stay as
# they were.
import sys


class Pair:
    def __init__(self, a, b, nxt):
        self.a = a
        self.b = b
        self.next = nxt


class Seven:
    def __init__(self, i, nxt):
        self.a = self.b = self.c = self.d = self.e = self.f = self.g = i
        self.next = nxt


class Flag:
    def __init__(self, on):
        self.on = on
        self.next = None


class Many:
    def __init__(self, i):
        self.s0 = self.s1 = self.s2 = self.s3 = self.s4 = i
        self.s5 = self.s6 = self.s7 = self.s8 = self.s9 = i


def int_then_str(n):
    """blocks of an int slot, then one given a str: the older ones are read
    after the widening"""
    head = None
    for i in range(n):
        head = Pair(i, i * 2, head)
        if i == n // 2:
            head.a = 'half'
    out = []
    node = head
    while node is not None:
        out.append((node.a, node.b))
        node = node.next
    return out


def stored_after(n):
    """a block widened by a store while others of its class are held"""
    head = None
    for i in range(n):
        head = Pair(i, 0.5 * i, head)
    node = head
    k = 0
    while node is not None:
        if k % 3 == 0:
            node.a = str(node.a)
        if k % 4 == 0:
            node.b = None
        node = node.next
        k += 1
    out = []
    node = head
    while node is not None:
        out.append((node.a, node.b))
        node = node.next
    return out


def seven_widenings(k):
    """each call widens another slot of one class: a read site sees them
    all"""
    head = None
    for i in range(10):
        head = Seven(i, head)
        if k == 1: head.a = 'a'
        elif k == 2: head.b = 'b'
        elif k == 3: head.c = 'c'
        elif k == 4: head.d = 'd'
        elif k == 5: head.e = 'e'
        elif k == 6: head.f = 'f'
        elif k == 7: head.g = 'g'
    out = []
    n = head
    while n is not None:
        out.append((n.a, n.b, n.c, n.d, n.e, n.f, n.g))
        n = n.next
    return out


def flags(n):
    """True and False in one slot widen to a raw bool"""
    head = None
    for i in range(n):
        f = Flag(i % 3 == 0)
        f.next = head
        head = f
    out = []
    node = head
    while node is not None:
        out.append(node.on)
        node.on = not node.on
        node = node.next
    node = head
    while node is not None:
        out.append(node.on is True)
        node = node.next
    return out


def none_then_link(n):
    """a slot that held None, then an instance"""
    head = Flag(0)
    for i in range(1, n):
        f = Flag(i)
        f.next = head
        head = f
    out = []
    node = head
    while node is not None:
        out.append(node.on)
        node = node.next
    return out


def bailed(n):
    """a class widened more often than the ladder allows: every slot then
    holds any object"""
    held = []
    for i in range(n):
        m = Many(i)
        setattr(m, 's%d' % (i % 10), 'w%d' % i)
        held.append(m)
    out = []
    for m in held:
        out.append((m.s0, m.s3, m.s9))
        m.s5 = 1.5
    for m in held:
        out.append(m.s5 + i)
    return out


def nan_signs(n):
    """NaNs of both signs kept in float slots of blocks made in a loop keep
    their sign, as constants keep their identity"""
    import math
    nan = float('nan')
    head = None
    for i in range(n):
        head = Pair(nan * (1.0 if i % 2 else -1.0), 0.25, head)
    out = []
    node = head
    while node is not None:
        out.append((math.copysign(1.0, node.a), node.b is head.b))
        node = node.next
    return out


def block_moves():
    lejit = sys.modules.get('lejit')
    if lejit is None:
        return 0
    return lejit._core._stats()['block_moves']


class Late:
    def __init__(self, a, nxt):
        self.a = a
        self.next = nxt


def make_late(n):
    """each block made where it is stored into the one before"""
    head = Late(0, None)
    tail = head
    for i in range(1, n):
        node = Late(i, None)
        tail.next = node
        tail = node
    return head


def make_late_back(n):
    """each block made at the loop head, as the list grows"""
    head = None
    for i in range(n):
        head = Late(i, head)
    return head


def walk_late(head):
    s = 0
    while head is not None:
        s += 1
        head = head.next
    return s


def widen_late(head, a):
    head.a = a
    return head


def made_after_widening(n):
    """code compiled to make blocks before their class widens makes them in
    the wider layout after it, so they needn't be moved when read"""
    for _ in range(5):
        walk_late(widen_late(make_late(n), 1))
        walk_late(widen_late(make_late_back(n), 1))
    walk_late(widen_late(make_late(1), 'wide'))
    before = block_moves()
    walked = [walk_late(make_late(n)) for _ in range(3)]
    walked += [walk_late(make_late_back(n)) for _ in range(3)]
    return walked, block_moves() - before < n

CASES = [
    ('int_then_str', "[(10,), (30,)]", {}),
    ('stored_after', "[(12,)]", {}),
    ('seven_widenings', "[(k,) for k in range(8)]", {}),
    ('flags', "[(9,)]", {}),
    ('none_then_link', "[(6,)]", {}),
    ('bailed', "[(25,)]", {}),
    ('nan_signs', "[(6,)]", {}),
    ('made_after_widening', "[(20,)]",
     {'checked': 'reads lejit._core._stats'}),
]
