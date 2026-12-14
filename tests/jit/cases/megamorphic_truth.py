# Truth tests and comparisons of values of many classes at one site (past
# MEGAMORPHIC_MAX types): CPython's own call decides them, in a function
# and in a generator's body, which goes on compiled. Classes answer through
# __bool__, __len__, neither, or by raising; __eq__ answers, declines or
# raises. isinstance of many classes goes on in the site's megamorphic
# version, builtins it sees later included.


class Plain:
    def __init__(self, k):
        self.k = k
        self.parent = None

    # not the default's address, which a run's allocations can move
    def __repr__(self):
        return '<%s %d>' % (type(self).__name__, self.k)


def _bool(self):
    if self.k == 13:
        raise ValueError('bool', self.k)
    return self.k % 3 != 0


def _len(self):
    return self.k % 4


def _eq(self, other):
    if self.k == 17:
        raise KeyError('eq', self.k)
    if self.k % 5 == 0:
        return NotImplemented
    return self.k % 2 == 0


def _kind(k):
    ns = {}
    if k % 3 == 0:
        ns['__bool__'] = _bool
    elif k % 3 == 1:
        ns['__len__'] = _len
    if k % 2 == 0:
        ns['__eq__'] = _eq
        ns['__hash__'] = None
    return type('M%d' % k, (Plain,), ns)


KINDS = [_kind(k) for k in range(20)]
VALUES = [KINDS[k](k) for k in range(20)] + [0, 1, '', 'x', [], [1], None,
                                             (), 2.5, {}]


def truths(n):
    out = []
    for i in range(n):
        v = VALUES[i % len(VALUES)]
        try:
            out.append('t' if v else 'f')
            out.append(not v)
            out.append(v or 'other')
        except ValueError as e:
            out.append(e.args)
    return out


def compares(n):
    out = []
    for i in range(n):
        v = VALUES[i % len(VALUES)]
        w = VALUES[(i * 7) % len(VALUES)]
        try:
            out.append(v == [])
            out.append(v != w)
            out.append([] == v)
        except KeyError as e:
            out.append(e.args)
    return out


class Node(Plain):
    def __init__(self, k, kids):
        Plain.__init__(self, k)
        self.kids = kids
        for c in kids:
            c.parent = self

    def walk(self, parent=None):
        # 'parent or ...' tests a node of any class
        parent = parent or self.parent
        yield self.k, parent is None
        for c in self.kids:
            if c != [] and isinstance(c, Plain):
                yield from c.walk(self)


NODES = [type('N%d' % k, (Node,), {}) for k in range(12)]


def _tree(d, i=0):
    kind = NODES[(d * 5 + i) % len(NODES)]
    if d == 0:
        return kind(i, [])
    return kind(i, [_tree(d - 1, i + j) for j in range(3)])


TREE = _tree(3)


def kinds(n):
    # isinstance of values of many classes, heap types and then builtins
    # the site hasn't seen
    out = []
    for i in range(n):
        v = VALUES[i % 20] if i < 60 else VALUES[20 + i % 10]
        out.append((isinstance(v, Plain), isinstance(v, (int, str))))
    return out


def walk(n):
    return [list(TREE.walk()) for _ in range(n)]


CASES = [
    ('truths', [(90,)], {}),
    ('compares', [(90,)], {}),
    ('kinds', [(90,)], {}),
    ('walk', [(4,)], {}),
]
