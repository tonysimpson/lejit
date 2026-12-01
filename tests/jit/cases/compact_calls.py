# Instances passed to a compiled call that isn't inlined: they go compact,
# and the caller and the callee read and write the one block. Whatever
# looks from outside compiled code meanwhile finds the object CPython would
# have made: C functions, containers, identity, frames and tracers.
import ctypes, sys, threading


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class Node:
    def __init__(self, x, next):
        self.x = x
        self.next = next



# recursive, so not inlined into the caller
def bump(p, n):
    if n > 0:
        return bump(p, n - 1)
    p.x += 1
    p.y = p.x * 2
    return p.x


def callee_writes(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        r = bump(p, 3)
        out.append((r, p.x, p.y))
    return out


KEPT = []


def keep(p, n):
    if n > 0:
        return keep(p, n - 1)
    KEPT.append(p)
    return len(KEPT)


def callee_stores(n):
    del KEPT[:]
    out = []
    for i in range(n):
        p = P(i, -i)
        keep(p, 2)
        p.x += 100
        out.append((KEPT[-1] is p, KEPT[-1].x, p.y))
    del KEPT[:]
    return out


def fail(p, n):
    if n > 0:
        return fail(p, n - 1)
    p.x = 'set'
    raise ValueError(p.y)


def callee_raises(n):
    out = []
    for i in range(n):
        p = P(i, i * 3)
        try:
            fail(p, 2)
        except ValueError as e:
            out.append((p.x, e.args[0]))
    return out


def depth(node, acc):
    if node is None:
        return acc
    node.x += 1
    return depth(node.next, acc + node.x)


def recursion(n):
    node = None
    for i in range(n):
        node = Node(i, node)
    total = depth(node, 0)
    xs = []
    while node is not None:
        xs.append(node.x)
        node = node.next
    return total, xs


def ident(p, n):
    if n > 0:
        return ident(p, n - 1)
    return id(p)


def identity(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        a = id(p)
        b = ident(p, 2)
        out.append((a == b, id(p) == a))
    return out


def by_address(p, n):
    if n > 0:
        return by_address(p, n - 1)
    q = ctypes.cast(id(p), ctypes.py_object).value
    q.y = 'through ctypes'
    return q is p


def cast_inside(n):
    out = []
    for i in range(n):
        p = P(i, 0)
        same = by_address(p, 2)
        out.append((same, p.y, p.x))
    return out


def look_back(p, n):
    if n > 0:
        return look_back(p, n - 1)
    # the caller's frame, which holds q and p
    f = sys._getframe(n + 3)
    q = f.f_locals['q']
    q.x += 1000
    return f.f_locals['p'] is p, q.y


def frame_sees(n):
    out = []
    for i in range(n):
        q = P(i, 'q')
        p = P(-i, 'p')
        r = look_back(p, 2)
        out.append((r, q.x, q.y, p.y))
    return out


SEEN = []


def tracer(frame, event, arg):
    if event == 'call' and frame.f_code is noted.__code__:
        caller = frame.f_back.f_back.f_back
        q = caller.f_locals.get('q')
        SEEN.append(None if q is None else (q.x, q.y))
    return None


def noted():
    return 1


def traced_callee(p, n):
    if n > 0:
        return traced_callee(p, n - 1)
    old = sys.gettrace()
    sys.settrace(tracer)
    try:
        noted()
    finally:
        sys.settrace(old)
    return p.x


def tracer_sees(n):
    del SEEN[:]
    out = []
    for i in range(n):
        q = P(i, 'traced')
        out.append(traced_callee(q, 1))
    seen = list(SEEN)
    del SEEN[:]
    return out, seen


def worker(results, k, n):
    total = 0
    for i in range(n):
        p = P(i, k)
        total += bump(p, 5) + p.y
    results[k] = total


def threads(n):
    results = {}
    old = sys.getswitchinterval()
    sys.setswitchinterval(1e-6)
    try:
        ts = [threading.Thread(target=worker, args=(results, k, n))
              for k in range(3)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
    finally:
        sys.setswitchinterval(old)
    return sorted(results.items())


CASES = [
    ('callee_writes', "[(20,)]", {}),
    ('callee_stores', "[(20,)]", {}),
    ('callee_raises', "[(20,)]", {}),
    ('recursion', "[(0,), (1,), (30,)]", {}),
    ('identity', "[(20,)]", {}),
    ('cast_inside', "[(20,)]", {}),
    ('frame_sees', "[(20,)]", {}),
    ('tracer_sees', "[(10,)]", {}),
    ('threads', "[(300,)]",
     {'objects': 'threads allocate as they are scheduled',
      'leaks': 'at this switch interval the eval_breaker paths compiled during '
               'the rounds depend on the threads\' timing, and a release '
               'build can\'t run the rounds again when they do'}),
]
