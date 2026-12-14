# A class changed for every object made (a counter in a class attribute),
# while many paused generators wait in cycles for the collector, as
# sympy's Dummy does under its preorder_traversal generators: results
# are CPython's, and the run stays fast. A class that changes that often
# stops being relied on (pobject.c:class_watched), so its changes hand
# nothing off (frames.c:class_changed), and records of frames handed off
# are found by frame base, not by a walk of them all (frames.c:rec_at).
import gc


class Counted:
    count = 0

    def __init__(self, v):
        Counted.count += 1
        self.v = v
        self.n = Counted.count


class Node:
    def __init__(self, v, kids):
        self.v = v
        self.kids = kids
        self.walker = None


def walk(node):
    yield node.v
    for kid in node.kids:
        yield from walk(kid)


# CPython gives a class 1000 version tags and from then on tells of no
# change to it, so only the first call is big
first_call = {'big': True}


def paused_in_cycles(paused, made):
    """'paused' generators paused in cycles, then 'made' objects made, the
    collector run now and then, which visits each generator"""
    if not first_call.pop('big', False):
        paused, made = 100, 20
    Counted.count = 0
    nodes = []
    total = 0
    for i in range(paused):
        node = Node(i, [Node(i * 2, [Node(i * 3, [])])])
        g = walk(node)
        total += next(g)
        # a cycle: the paused generator is freed only by the collector
        node.walker = g
        nodes.append(node)
    for i in range(made):
        total += Counted(i).n
        if i % 8 == 0:
            gc.collect()
    for node in nodes:
        total += sum(node.walker)
    nodes = None
    gc.collect()
    return total, Counted.count


CASES = [
    ('paused_in_cycles', [(10000, 1100)],
     {'freed': 'the class changes hand the call to ceval before it is '
               'relied on no more, and its code is freed'}),
]
