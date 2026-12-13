# A generator's body that goes on in ceval (here at a type test of nodes of
# many classes) and pauses there inside a for over a list: from 3.15 ceval
# keeps the list and an index, a tagged int and no object, on the frame's
# stack, which the collector's walk of the generator and its freeing must
# pass over.
import gc


class Node:
    parent = None

    def __init__(self, **args):
        self.args = args
        for v in args.values():
            for n in v if isinstance(v, list) else [v]:
                if isinstance(n, Node):
                    n.parent = self

    def dfs(self, parent=None, key=None):
        parent = parent or self.parent
        yield self, parent, key
        for k, v in self.args.items():
            nodes = v if isinstance(v, list) else [v]
            for node in nodes:
                if isinstance(node, Node):
                    yield from node.dfs(self, k)


KINDS = [type('K%d' % i, (Node,), {}) for i in range(30)]


def tree(d, i=0):
    kind = KINDS[(d * 7 + i) % len(KINDS)]
    if d == 0:
        return kind(this='x')
    return kind(this=tree(d - 1, i), kids=[tree(d - 1, i + j) for j in range(3)])


def walk_collecting(n):
    t = tree(4)
    out = []
    for _ in range(n):
        seen = 0
        for node, parent, key in t.dfs():
            seen += 1
            if seen % 37 == 0:
                gc.collect()
        out.append(seen)
    # one left paused in ceval inside its loop, then freed
    g = t.dfs()
    for _ in range(50):
        next(g)
    del g
    return out


HANDED_OFF_WHY = ('its frame goes to ceval as a generator it holds is made '
                  'real, and the collections it makes free its compiled code')

CASES = [
    ('walk_collecting', [(10,)], {'freed': HANDED_OFF_WHY}),
]
