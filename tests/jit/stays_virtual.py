"""Reports where warm code makes an instance real, or allocates anything,
on each pass of a loop that should keep its instances virtual: a class call
in an inlined __add__ (fast_class), and one in the loop itself (point),
tested by `in` and `not in` and hashed, calling its __contains__ and
__hash__ (contains_hash);
or a generator or its frame: one consumed by a for loop, its body with two
yields and a loop of its own (for_generator), one summed (sum_generator), an instance's iterated by sum(), list(),
max(), any() and enumerate() (instance_consumers), one max(), min() and
list() take (max_list_generator), and iterator classes',
__getitem__ sequences' and generators' run by any(), `in`, next() with a
default, filter() and zip() of one instance twice (instance_loops),
one that yields from another (yield_from), one with a try away from
its yield (try_generator), one whose body calls a function that makes an
instance (called_in_generator), and
generators a for loop steps through zip (zip_generators), enumerate
(enumerate_generator) and map (map_generator), with no zip, enumerate or
map object either, and a zip of a generator, a tuple and a range
(zip_mixed), and generator expressions a for loop steps over zip
(zip_genexpr) and enumerate (enumerate_genexpr) of a tuple, one summed
(sum_enumerate_genexpr) or given to a function (genexpr_to_call); or a
generator given to a call that isn't inlined (generator_to_call) or to
any() and all() (generator_to_builtins); or a
closure given to a call that isn't inlined (closure_to_call); or a
generator with two yields that list.extend()
(extend_generator) or dict() (dict_generator) runs, or max() with a key
and a default (max_key_generator) or set.update() (update_generator); or
a tree of instances built in a loop and walked by recursive generators
given its nodes (generator_walk); or a tree of instances built in a loop
and walked, which stays compact, out
of CPython's heap, even where the eval breaker's handler runs
(compact_tree), with large ints and floats kept unboxed in their slots
(compact_tree, compact_floats), and one returned compact by the function
that built it (returned_tree); or instances whose id() is taken, compared
and hashed (id_compare), and a tree of them, which stays compact
(id_compact_tree); a list built and walked on each pass of an outer loop,
whose loop heads reach their cap so that calls past it aren't inlined
(rebuilt_walk); a tree walked as its children are unlinked
(unlinked_walk); a compact local dead at a loop head past its cap
(dead_at_head); a list of a class whose __init__, never inlined, sets the
attributes of the compact instance it is given (branched_init); or a list
of instances appended to and walked (node_list), made by a comprehension,
stored into, sliced and unpacked (comprehension_list), returned compact
(returned_list), or made empty by an __init__ and filled by a method
(filled_later); or a list of ints (int_list) or floats (float_list),
kept raw, appended to, stored into and walked, or rotated by storing
slices of itself into a slice of it (rotated_list); or a list of tuples of an
int and an instance, unpacked (tuple_list), or walked backwards by reversed()
(reversed_list), and such a tuple stored in an
instance's slot and read back (tuple_slot); or characters of a str or bytes scanned, indexed and compared
(char_scan, char_index, bytes_scan); or a set of ints added to,
tested and iterated (int_set), or made with set(), as list(), dict()
and tuple() make theirs, each as its empty display does
(empty_constructors), or of the id()s of instances in a list,
which stay compact, iterated too (id_set), or of the instances
themselves, hashed by id() (instance_set) or by their own __hash__ and
__eq__ (hashed_set); or an instance a with
statement enters and leaves, not bound to a name, which a frame with
handlers would make real (with_block), hasattr() asks about
(hasattr_block) or an attribute of which is deleted (del_block); or
instances of a class whose __setattr__, inlined, checks the name and calls
object.__setattr__, stored with two names (setattr_hook); or
instances passed to an inlined body whose branches meet again
(joined_calls); or instances whose __class__ is read (class_read), made
by an __init__ that calls super().__init__() up to object's
(super_init), by a frozen dataclass (frozen_dataclass), by a class with a
__new__ of its own (own_new) and by a class method calling
super(C, cls).__new__(cls) (new_in_classmethod); or instances of a class
with __slots__ made by a class call (slots_point), linked and walked
(slots_tree), made by object.__new__ with members left unset, read by
getattr() and hasattr() and deleted (slots_unset), and made by a class
method of a class whose metaclass is abc.ABCMeta (abc_classmethod); or a
slice and a strip searched by startswith, endswith, find, rfind, count and
`in` (str_search); or str views, slices, strip() and partition()'s,
passed to inlined and compiled helpers and returned by one (str_parser),
and bytes slices so (bytes_parser); or strings built by +, f-strings,
str(), % and str.format and only measured and compared (built_measured),
made once a pass where C reads them (built_escapes, which EXPECT allows
one allocation a pass), or grown by += (grown).
Counts the object
allocator's allocations outside compiles (testing.c:le_allocs_begin),
blocks made real, and blocks C code made, after the loops are warm. That is speed, not a result:
a loop that allocates is listed, and only a crash fails.

    python3.X tests/jit/stays_virtual.py [-v]
"""
import ctypes, dataclasses, importlib.machinery, os, sys
import abc
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
sys.path.insert(0, ROOT)
import lejit
if not hasattr(lejit._core, '_stats'):
    sys.exit('lejit was not built for tests: build it with LEJIT_DEV_TRACE=1')
lejit.start()

VERBOSE = '-v' in sys.argv
core = ctypes.PyDLL(os.path.join(
    ROOT, 'lejit', '_core' + importlib.machinery.EXTENSION_SUFFIXES[0]))
core.le_allocs_end.restype = ctypes.c_long
PASSES = 10000


class Test:
    def __init__(self, number):
        self.number = number

    def __add__(self, other):
        return Test(self.number + other.number)


def fast_class(n):
    a = Test(1)
    for i in range(n):
        a += Test(1)
    return a.number


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def point(n):
    a = 0
    for i in range(n):
        p = Point(i, 2)
        a += p.x + p.y
    return a


class Span:
    def __init__(self, lo, hi):
        self.lo = lo
        self.hi = hi

    def __contains__(self, x):
        return self.lo <= x < self.hi

    def __hash__(self):
        return self.lo * 31 + self.hi


def contains_hash(n):
    a = 0
    for i in range(n):
        s = Span(i, i + 2)
        if i in s:
            a += 1
        if i + 5 not in s:
            a += hash(s)
    return a


def pairs(n):
    i = 0
    while i < n:
        yield i
        yield -i
        i += 1


def for_generator(n):
    a = 0
    for i in range(n):
        for x in pairs(3):
            a += x
    return a


def squares(n):
    i = 0
    while i < n:
        yield i * i
        i += 1


def sum_generator(n):
    a = 0
    for i in range(n):
        a += sum(squares(4))
    return a


class Pair:
    def __init__(self, a):
        self.a = a

    def __iter__(self):
        yield self.a
        yield 2


def instance_consumers(n):
    a = 0
    for i in range(n):
        a += sum(Pair(i)) + len(list(Pair(i))) + max(Pair(i)) + any(Pair(i))
        for k, v in enumerate(Pair(i)):
            a += k
    return a


class Countdown:
    def __init__(self, n):
        self.n = n

    def __iter__(self):
        return self

    def __next__(self):
        if self.n <= 0:
            raise StopIteration
        self.n -= 1
        return self.n


class Seq:
    def __init__(self, a):
        self.a = a

    def __getitem__(self, i):
        if i > 2:
            raise IndexError
        return self.a + i


def instance_loops(n):
    # none ends by an exception, which CPython allocates too
    a = 0
    for i in range(n):
        a += any(Countdown(2)) + (1 in Countdown(3)) + (i + 1 in Seq(i))
        a += (9 in Pair(i)) + next(Countdown(1), 5)
        for v in filter(None, Pair(i)):
            a += v
        for x, y in zip(Pair(i), Pair(i)):
            a += x - y
    return a


def two(i):
    yield i
    yield 2


def max_list_generator(n):
    a = 0
    for i in range(n):
        a += max(two(i)) + min(two(i)) + len(list(two(i)))
    return a


def inner():
    yield 1
    yield 2


def outer():
    yield from inner()
    yield from inner()


def yield_from(n):
    a = 0
    for i in range(n):
        for x in outer():
            a += x
    return a


def tried(n):
    i = 0
    while i < n:
        try:
            v = 10 // (i + 1)
        except ZeroDivisionError:
            v = 0
        yield v
        i += 1


def try_generator(n):
    a = 0
    for i in range(n):
        for x in tried(3):
            a += x
    return a


def moved(p):
    return Point(p.x + 1, p.y)


def stepped(ps):
    for p in ps:
        yield moved(p)


def called_in_generator(n):
    ps = (Point(1, 2), Point(3, 4))
    a = 0
    for i in range(n):
        for q in stepped(ps):
            a += q.x
    return a


def zip_generators(n):
    a = 0
    for i in range(n):
        for x, y in zip(pairs(2), squares(3)):
            a += x * y
    return a


def enumerate_generator(n):
    a = 0
    for i in range(n):
        for k, x in enumerate(pairs(2), 1):
            a += k * x
    return a


def map_generator(n):
    a = 0
    for i in range(n):
        for x in map(abs, pairs(2)):
            a += x
    return a


def zip_mixed(n):
    a = 0
    t = (1, 2, 3)
    for i in range(n):
        for x, y, z in zip(pairs(2), t, range(5)):
            a += x * y + z
    return a


def zip_genexpr(n):
    a = 0
    t = (1, 2, 3)
    for i in range(n):
        for v in (x * y for x, y in zip(t, range(3))):
            a += v
    return a


def enumerate_genexpr(n):
    a = 0
    t = (1, 2, 3)
    for i in range(n):
        for v in (k * x for k, x in enumerate(t)):
            a += v
    return a


def sum_enumerate_genexpr(n):
    a = 0
    t = (1, 2, 3)
    for i in range(n):
        a += sum(1 for k, x in enumerate(t) if x > k)
    return a


def consumed(it):
    s = 0
    for x in it:
        s += x
    return s


def consumed_deep(it, depth):
    # recursive, so not inlined into the caller
    if depth:
        return consumed_deep(it, depth - 1)
    s = 0
    for x in it:
        s += x
    return s


def generator_to_call(n):
    a = 0
    for i in range(n):
        a += consumed_deep(pairs(3), 0)
    return a


def generator_to_builtins(n):
    a = 0
    for i in range(n):
        a += any(pairs(3)) + all(pairs(3))
    return a


def genexpr_to_call(n):
    a = 0
    t = (1, 2, 3)
    for i in range(n):
        a += consumed(1 for k, x in enumerate(t) if x > k)
    return a


def applied(f, x, depth):
    if depth:
        return applied(f, x, depth - 1)
    return f(x)


def closure_to_call(n):
    a = 0
    for i in range(n):
        a += applied(lambda x: x + i, 1, 2)
    return a


def extend_generator(n):
    l = []
    for i in range(n):
        l.extend(pairs(2))
        l.clear()


# str keys: CPython 3.11-3.13 reuse a small dict's table only for str
# keys, and allocate any other from the object allocator
def items(n):
    for i in range(n):
        yield ('a', i)
        yield ('b', i)


def dict_generator(n):
    a = 0
    for i in range(n):
        a += len(dict(items(2)))
    return a


def max_key_generator(n):
    a = 0
    for i in range(n):
        a += max(pairs(2), key=lambda v: -v, default=0)
    return a


def update_generator(n):
    s = set()
    for i in range(n):
        s.update(pairs(2))
        s.clear()


class Tree:
    def __init__(self, left, right, v):
        self.left = left
        self.right = right
        self.v = v


class Walked:
    def __init__(self, left, v, right):
        self.left = left
        self.v = v
        self.right = right

    def __iter__(self):
        if self.left is not None:
            yield from self.left
        yield self.v
        if self.right is not None:
            yield from self.right


def walked_of(lo, hi):
    if lo >= hi:
        return None
    mid = (lo + hi) // 2
    return Walked(walked_of(lo, mid), mid, walked_of(mid + 1, hi))


def generator_walk(n):
    s = 0
    for r in range(n // 100):
        for v in walked_of(0, 100):
            s += v
    return s


def compact_tree(n):
    t = None
    for i in range(n):
        # ints of any size, kept unboxed in their slots
        t = Tree(t, Tree(None, None, i * 1000), 1)
    s = 0
    while t is not None:
        s += t.v + t.right.v
        t = t.left
    return s


class Body:
    def __init__(self, x, v, next):
        self.x = x
        self.v = v
        self.next = next


def compact_floats(n):
    b = None
    for i in range(n):
        b = Body(i * 0.5, 1.5, b)
    e = 0.0
    while b is not None:
        b.x += b.v * 0.01
        e += b.x * b.x
        b = b.next
    return e


def id_compare(n):
    a = 0
    for i in range(n):
        p = Point(i, 2)
        q = Point(i, 3)
        r = id(p)
        if id(p) != id(q) and r == id(p) and hash(r) == hash(id(p)):
            a += p.x
    return a


def tree_of(n):
    t = None
    for i in range(n):
        t = Tree(t, Tree(None, None, i & 7), 1)
    return t


def returned_tree(n):
    t = tree_of(n)
    s = 0
    while t is not None:
        s += t.v + t.right.v
        t = t.left
    return s


class Node:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def node_list(n):
    out = []
    for i in range(n):
        out.append(Node(i & 7, 1))
    s = 0
    for node in out:
        s += node.x
    return s + len(out)


def comprehension_list(n):
    out = [Node(i & 7, 1) for i in range(n)]
    out[0] = Node(2, 2)
    a, b = out[:2]
    return a.x + b.y + out[-1].x


def list_of(n):
    return [Node(i & 7, 1) for i in range(n)]


def returned_list(n):
    s = 0
    for node in list_of(n):
        s += node.x
    return s


class Scene:
    def __init__(self):
        self.objects = []

    def add(self, o):
        self.objects.append(o)


def filled_later(n):
    scene = Scene()
    for i in range(n):
        scene.add(Node(i & 7, 1))
    s = 0
    for node in scene.objects:
        s += node.x
    return s


def int_list(n):
    out = []
    for i in range(n):
        out.append(i * 3)
    out[0] = n
    s = 0
    for x in out:
        s += x
    return s


def rotated_list(n):
    # nqueens' permutations: a compact list of ints rotated by a slice
    # assignment of a concatenation of its slices, and its items swapped
    indices = list(range(6))
    s = 0
    for k in range(n):
        i = k % 5
        indices[i:] = indices[i + 1:] + indices[i:i + 1]
        indices[i], indices[-1] = indices[-1], indices[i]
        s += indices[0]
    return s


def float_list(n):
    out = []
    for i in range(n):
        out.append(i * 0.5)
    out[-1] = 2.5
    s = 0.0
    for x in out:
        s += x
    return s


def tuple_list(n):
    out = []
    for i in range(n):
        out.append((i & 7, Node(i & 7, 1)))
    s = 0
    for i, node in out:
        s += i + node.y
    return s


def reversed_list(n):
    s = 0
    for i in range(n):
        undo = [(i & 7, Node(i, 1)), (2, Node(1, i & 3))]
        undo.append((3, Node(0, 0)))
        for a, node in reversed(undo):
            s += a - node.y
    return s


def tuple_slot(n):
    keep = Node(None, None)
    s = 0
    for i in range(n):
        keep.x = (i & 7, Node(1, 2))
        a, node = keep.x
        s += a + node.y
    return s


def id_compact_tree(n):
    t = Tree(None, None, 0)
    a = 0
    for i in range(n):
        u = Tree(t, None, i & 7)
        if id(u) != id(t) and id(u.left) == id(t):
            a += u.v
        t = u
    s = 0
    while t is not None:
        s += t.v
        t = t.left
    return a + s


def rebuilt_walk(n):
    s = 0
    for r in range(10):
        t = None
        for i in range(n // 10):
            t = Tree(t, None, i & 7)
        while t is not None:
            s += t.v
            t = t.left
    return s


def unlinked_walk(n):
    t = None
    for i in range(n):
        t = Tree(t, Tree(None, None, i & 7), 1)
    s = 0
    while t is not None:
        s += t.v + t.right.v
        left = t.left
        t.left = None
        t = left
    return s


def dead_at_head(n):
    s = 0
    # 200 nodes a list: past its cap, the loop head boxes its dead 'i'
    for r in range(n // 200):
        t = None
        for i in range(200):
            t = Tree(t, None, i & 7)
            old = t.left
            if old is not None:
                s += old.v
        while t is not None:
            s += t.v
            t = t.left
    return s


class Branched:
    @lejit._core._not_inlined
    def __init__(self, a, b):
        if a:
            self.y = b
            self.x = a
        else:
            self.x = a
            self.y = b


def branched_init(n):
    s = 0
    for r in range(n // 200):
        head = None
        for i in range(200):
            head = Branched(i & 1, head)
        while head is not None:
            s += head.x
            head = head.y
    return s


def larger(p, q):
    return p if p.x > q.x or p.y > q.y else q


def joined_calls(n):
    t = 0
    for i in range(n):
        p = Point(i, i & 3)
        q = Point(3, i)
        t += larger(p, q).y
    return t


def int_set(n):
    s = 0
    for r in range(n // 100):
        seen = set()
        for i in range(100):
            seen.add(i * 7 & 63)
        for k in seen:
            s += k in seen
        s += len(seen)
    return s


def empty_constructors(n):
    s = 0
    for i in range(n):
        seen = set()
        items = list()
        table = dict()
        seen.add(i & 7)
        items.append(i)
        table['k'] = i
        s += len(seen) + len(items) + len(table) + len(tuple())
    return s


def id_set(n):
    s = 0
    for r in range(n // 100):
        nodes = []
        for i in range(10):
            nodes.append(Node(i, i))
        seen = set()
        for i in range(100):
            p = nodes[i * 7 % 10]
            k = id(p)
            if k not in seen:
                seen.add(k)
                s += p.x
        for k in seen:
            s += k in seen
        s += len(seen)
    return s


class Managed:
    def __init__(self, x):
        self.x = x

    def __enter__(self):
        return self

    def __exit__(self, tp, value, tb):
        return False


def with_block(n):
    a = 0
    for i in range(n):
        with Managed(i):
            a += i
    return a


def hasattr_block(n):
    a = 0
    for i in range(n):
        p = Point(i, 2)
        a += hasattr(p, 'x') + hasattr(p, 'z')
    return a


def del_block(n):
    a = 0
    for i in range(n):
        p = Point(i, 2)
        p.z = i
        del p.x
        a += p.z + hasattr(p, 'x')
    return a


def instance_set(n):
    s = 0
    for r in range(n // 100):
        nodes = []
        for i in range(10):
            nodes.append(Node(i, i))
        seen = set()
        for i in range(100):
            p = nodes[i * 7 % 10]
            if p not in seen:
                seen.add(p)
                s += p.x
        for p in seen:
            s += p.y
        seen.discard(nodes[0])
        s += len(seen)
    return s


class Hashed:
    def __init__(self, k):
        self.k = k

    def __hash__(self):
        return self.k & 3

    def __eq__(self, other):
        return self.k == other.k


def hashed_set(n):
    s = 0
    for r in range(n // 100):
        seen = set()
        for i in range(100):
            seen.add(Hashed(i * 7 % 13))
        for p in seen:
            s += p.k
        s += Hashed(5) in seen
        seen.discard(Hashed(6))
        s += len(seen)
    return s


class Checked:
    def __setattr__(self, name, value):
        if name not in ('a', 'b'):
            raise AttributeError(name)
        object.__setattr__(self, name, value)


def str_search(n):
    # startswith, endswith, find, rfind, count and 'in' on a slice and a
    # strip, searched without making them real; results as words
    s = 'key = value; other = thing'
    c = 0
    for i in range(n):
        v = s[i % 4:]
        w = v.strip('k ')
        if v.startswith('ey') or w.endswith(('ing', 'x')):
            c += 1
        if '=' in v:
            c += v.find('=') + v.rfind('e', 1, -1) + w.count('e')
        c += w.find('val', 2) + v.count('th')
    return c


def setattr_hook(n):
    c = 0
    for i in range(n):
        s = Checked()
        if i % 2:
            s.a = 5
        else:
            s.b = 1
        c += hasattr(s, 'a')
    return c


class SuperInitBase:
    def __init__(self):
        super().__init__()


class SuperInit(SuperInitBase):
    def __init__(self, v):
        super().__init__()
        self.v = v


def class_read(n):
    c = 0
    for i in range(n):
        p = SuperInit(i)
        c += p.__class__ is SuperInit
    return c


def super_init(n):
    c = 0
    for i in range(n):
        c += SuperInit(i).v
    return c


@dataclasses.dataclass(frozen=True)
class FrozenPoint:
    x: int
    y: int = 0


def frozen_dataclass(n):
    c = 0
    for i in range(n):
        c += FrozenPoint(i).x
    return c


class OwnNew:
    def __new__(cls, n, d=1):
        self = super().__new__(cls)
        self.n = n
        self.d = d
        return self

    def __add__(self, other):
        return OwnNew(self.n * other.d + other.n * self.d, self.d * other.d)

    @classmethod
    def made(cls, n):
        self = super(OwnNew, cls).__new__(cls)
        self.n = n
        self.d = 1
        return self


def own_new(n):
    t = OwnNew(0)
    for i in range(n):
        t = t + OwnNew(1)
    return t.n


def new_in_classmethod(n):
    c = 0
    for i in range(n):
        c += OwnNew.made(i).n
    return c


# strings built from parts (pstrbuild.c): only measured and compared,
# never made (built_measured); made once a pass, where C reads them
# (built_escapes, EXPECT); grown by += in a buffer that is made again only
# as it fills (grown)
def built_measured(n):
    a = 'ab'
    c = 0
    for i in range(n):
        s = a + str(i % 10)
        t = f'{a}-{i}'
        u = '%s=%d' % (a, i)
        v = '{}:{}'.format(i, a)
        if s == 'ab3' or t == 'ab-7' or v == '1:ab':
            c += 1
        c += len(s) + len(t) + len(u) + len(v) + (s[0] == 'a')
    return c


def built_escapes(n):
    a = 'ab'
    c = 0
    for i in range(n):
        c += hash(f'{a}-{i}-{a}') & 1
    return c


def grown(n):
    s = ''
    for i in range(n):
        s += 'ab'
        s += str(i % 10)
    return len(s)


LINES = ['  name = value one  ', 'key=v', ' x =  y z ', 'caf\xe9 = cr\xe8me']


def field_width(w):
    return len(w) + (w == 'key')


@lejit._core._not_inlined
def field_far(w):
    return len(w) + (w == 'v')


@lejit._core._not_inlined
def trimmed_far(w):
    return w.strip()


def str_parser(n):
    t = 0
    for i in range(n):
        line = LINES[i & 3]
        k, sep, v = line.partition('=')
        t += field_width(k.strip()) + field_far(v.strip())
        t += field_far(line[1:5]) + len(trimmed_far(line[0:-1]))
    return t


PACKETS = [b'GET /a HTTP/1.1\r\n', b'\x00\x01\x02\x03payload', b'abcd']


@lejit._core._not_inlined
def chunk_far(c):
    return len(c) + (c == b'GET ') + c[0]


def chunk_head(c):
    return c[0:2]


def bytes_parser(n):
    t = 0
    for i in range(n):
        data = PACKETS[i % 3]
        head = data[0:4]
        t += chunk_far(head) + chunk_far(data[1:]) + len(chunk_head(head))
        t += head == b'abcd'
    return t


class SlotPoint:
    __slots__ = ('x', 'y')

    def __init__(self, x, y):
        self.x = x
        self.y = y


def slots_point(n):
    a = 0
    for i in range(n):
        p = SlotPoint(i, 2)
        p.y += 1
        a += p.x + p.y
    return a



class SlotOpen(SlotPoint):
    """members and a dict"""


def slots_mixed(n):
    a = 0
    for i in range(n):
        p = SlotOpen(i, 2)
        p.z = i
        p.y += p.z
        a += p.x + p.y
    return a

class SlotNode:
    __slots__ = ('value', 'next')

    def __init__(self, value, next):
        self.value = value
        self.next = next


def slots_tree(n):
    a = 0
    for i in range(n):
        head = None
        for k in range(4):
            head = SlotNode(k, head)
        while head is not None:
            a += head.value
            head = head.next
    return a


def slots_unset(n):
    a = 0
    for i in range(n):
        p = object.__new__(SlotPoint)
        p.x = i
        a += getattr(p, 'y', 1) + hasattr(p, 'y')
        p.y = 2
        del p.x
        a += p.y + getattr(p, 'x', 3)
    return a


class AbcNumber(metaclass=abc.ABCMeta):
    __slots__ = ('_numerator', '_denominator')

    @classmethod
    def from_coprime(cls, numerator, denominator):
        obj = super(AbcNumber, cls).__new__(cls)
        obj._numerator = numerator
        obj._denominator = denominator
        return obj


def abc_classmethod(n):
    a = 0
    for i in range(n):
        a += AbcNumber.from_coprime(i, 3)._numerator
    return a



TEXT_WIDE = 'the year 1984 began early, é€😀 ' * 2
TEXT_ASCII = 'the year 1984 began early ' * 2
TEXT_BYTES = b'the year 1984 began early ' * 2
SEPARATORS = frozenset(' ,.;')


def char_scan(n):
    t = 0
    for i in range(n):
        for ch in TEXT_ASCII:
            if ch == 'a' or '0' <= ch <= '9' or ch in SEPARATORS:
                t += 1
        for ch in TEXT_WIDE:
            if ch in 'aeiou€' or ord(ch) > 1000:
                t += 1
    return t


def char_index(n):
    t = 0
    s = TEXT_WIDE
    for i in range(n):
        j = 0
        while j < len(s):
            c = s[j]
            if c == 'e' or c == '😀':
                t += ord(c)
            j += 1
        t += chr(97 + i % 26) == 'q'
    return t


def bytes_scan(n):
    t = 0
    for i in range(n):
        for x in TEXT_BYTES:
            if x == 97 or x in b' ,.':
                t += 1
        t += TEXT_BYTES[i % 10] + (TEXT_BYTES == b'the')
    return t


LOOPS = [char_scan, char_index, bytes_scan, fast_class, point, contains_hash, id_compare, id_compact_tree, for_generator, sum_generator, instance_consumers, max_list_generator, instance_loops,
         zip_generators,
         enumerate_generator, map_generator, yield_from, try_generator,
         called_in_generator, zip_mixed, zip_genexpr, enumerate_genexpr,
         sum_enumerate_genexpr, genexpr_to_call, generator_to_call,
         generator_to_builtins, closure_to_call,
         extend_generator, dict_generator, max_key_generator,
         update_generator, generator_walk, compact_tree, compact_floats, returned_tree,
         rebuilt_walk, unlinked_walk, dead_at_head, branched_init, joined_calls,
         node_list, comprehension_list, returned_list, filled_later, int_list,
         rotated_list,
         float_list, tuple_list, reversed_list, tuple_slot, int_set, empty_constructors, id_set,
         with_block,
         hasattr_block, del_block, setattr_hook, instance_set, hashed_set,
         class_read, super_init, frozen_dataclass, own_new, new_in_classmethod,
         slots_point, slots_mixed, slots_tree, slots_unset, abc_classmethod,
         str_search, str_parser, bytes_parser, built_measured, built_escapes,
         grown]
# loops that make a block real each pass for now: not checked for it
MAKE_REAL = {branched_init}
# loops that allocate this many objects a pass, and no more
EXPECT = {built_escapes: 1}
# loops whose blocks C code must not make each pass either
NO_BLOCKS = {rotated_list}
allocating = 0
for loop in LOOPS:
    for _ in range(5):
        loop(1000)
    stats = lejit._core._stats()
    made_real, made = stats['blocks_real'], stats['blocks_made']
    core.le_allocs_begin()
    loop(PASSES)
    allocs = core.le_allocs_end()
    stats = lejit._core._stats()
    made_real = stats['blocks_real'] - made_real
    made = stats['blocks_made'] - made
    # a few one-off allocations are allowed, not one a pass
    expect = EXPECT.get(loop, 0) * PASSES
    ok = expect <= allocs < expect + PASSES // 100 and (loop in MAKE_REAL or
                                          made_real < PASSES // 100)
    if loop in NO_BLOCKS:
        ok = ok and made < PASSES // 100
    if VERBOSE or not ok:
        print('%s %s: %d allocations, %d blocks made real, %d made by C in '
              '%d passes' % ('ok  ' if ok else 'MORE', loop.__name__, allocs,
                             made_real, made, PASSES))
    allocating += not ok
print('%d of %d loops allocate or make blocks real each pass' % (allocating, len(LOOPS)))
