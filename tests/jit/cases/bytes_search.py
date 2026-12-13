# startswith, endswith, find, rfind, index, count and 'in' on bytes
# (psearch.c): one helper call each, for exact bytes and a subclass, with
# bytes needles constant and run-time, one byte or longer, empty, int
# needles constant and run-time (in range or not), constant tuples for
# startswith and endswith, and start and end constant or run-time,
# negative, past either end, None and huge. Needles of other types
# (bytearray, memoryview, str, bool) and bounds of other types
# call the method, so their errors are CPython's.


class B(bytes):
    pass


class Idx:
    def __init__(self, i):
        self.i = i

    def __index__(self):
        return self.i


TEXTS = [b'hello world', b'', b'a', b'aaaa', b'abababab', b'xyz xyz xy',
         b'\x00\xff\x00ab\xff', b'a' * 40 + b'b' + b'a' * 40,
         bytes(range(256))]
NEEDLES = [b'', b'a', b'o', b'ab', b'aa', b'xyz', b'\x00', b'\xff',
           b'\xff\x00', b'zz', b'hello world!', b'b']
INTS = [0, 97, 98, 255, 111]
BOUNDS = [None, 0, 1, 2, -1, -2, -3, 5, 11, 12, 100, -100,
          2 ** 70, -2 ** 70]


def runtime_needles(texts, needles, ints):
    out = []
    for s in texts:
        for t in needles:
            out.append((s.startswith(t), s.endswith(t), s.find(t),
                        s.rfind(t), s.count(t), t in s))
            try:
                out.append(s.index(t))
            except ValueError as e:
                out.append(str(e))
        for i in ints:
            out.append((s.find(i), s.rfind(i), s.count(i), i in s))
            try:
                out.append(s.index(i, 1))
            except ValueError as e:
                out.append(str(e))
    return out


def constant_needles(s):
    return ((s.startswith(b'he'), s.startswith(b''), s.endswith(b'ld'),
             s.endswith(b'\xff'), s.endswith(b'')),
            (s.find(b'o'), s.find(b'ab'), s.find(b''), s.find(b'\x00'),
             s.find(111), s.find(0), s.find(255), s.find(b'zz')),
            (s.rfind(b'o'), s.rfind(b'ab'), s.rfind(b''), s.rfind(97),
             s.rfind(b'a')),
            (s.count(b'a'), s.count(b'ab'), s.count(b''), s.count(b'aa'),
             s.count(97), s.count(0)),
            (b'w' in s, b'a' in s, 97 in s, 0 in s, 255 in s, b'' in s,
             b'ab' in s, b'\x00\xff' in s))


def bounds(texts, bounds):
    out = []
    for s in texts:
        for i in bounds:
            for j in bounds:
                out.append((s.startswith(b'a', i, j), s.endswith(b'b', i, j),
                            s.startswith(b'', i, j), s.endswith(b'', i, j),
                            s.find(b'a', i, j), s.rfind(b'a', i, j),
                            s.find(b'', i, j), s.rfind(b'', i, j),
                            s.find(b'ab', i, j), s.rfind(b'ab', i, j),
                            s.count(b'a', i, j), s.count(b'', i, j),
                            s.count(b'ab', i, j), s.find(97, i, j),
                            s.count(97, i, j)))
            out.append((s.startswith(b'a', i), s.find(b'a', i),
                        s.count(b'', i), s.rfind(b'', i)))
    return out


def tuples(s):
    return (s.startswith((b'x', b'he', b'a')), s.startswith(()),
            s.endswith((b'd', b'b', b'\xff')), s.endswith((b'zz', b'')),
            s.endswith((b'ab', b'ld'), 0, -1), s.startswith((b'', b'q'), 100))


def slices(s):
    # a slice is real bytes: searched as any
    v = s[1:-1]
    return (v.startswith(b'a'), v.find(b'b'), v.rfind(b'ab'), v.count(b'a'),
            b'a' in v, 98 in v, v.find(b'a', -3), v.endswith(b'', 0, 100))


def subclasses(s):
    t = B(s)
    return (t.startswith(b'a'), t.endswith(B(b'b')), t.find(b'a'),
            t.find(B(b'ab')), t.rfind(b'a', 1), t.count(b'a'), b'a' in t,
            B(b'a') in t, 97 in t, s.startswith(B(b'a')), s.count(B(b'')),
            t.startswith((b'a', B(b'b'))), s.endswith(B(s)))


def other_needles(s):
    # buffers and int-likes: the method's own paths
    return (s.find(bytearray(b'a')), s.startswith(memoryview(b'ab')),
            s.count(bytearray(b'')), bytearray(b'b') in s,
            memoryview(b'a') in s, s.find(True), True in s, s.count(Idx(97)),
            s.endswith((bytearray(b'b'), b'x')), s.find(b'a', Idx(1)))


def errors(s):
    out = []
    calls = [lambda: s.startswith(97), lambda: s.startswith((b'a', 1)),
             lambda: s.endswith('a'), lambda: s.find('a'),
             lambda: s.find(256), lambda: s.count(-1), lambda: 256 in s,
             lambda: -1 in s, lambda: s.index(b'zz'), lambda: s.index(255),
             lambda: s.find(2 ** 70), lambda: s.rfind(None),
             lambda: s.find(b'a', 'x'),
             lambda: 'a' in s, lambda: None in s, lambda: s.find(),
             lambda: s.index(b'a', 1, 1), lambda: s.find(1.5)]
    for f in calls:
        try:
            out.append(f())
        except (TypeError, ValueError, OverflowError) as e:
            out.append((type(e).__name__, str(e)))
    return out


def runtime_ints(s, ints):
    out = []
    for i in ints:
        try:
            out.append((s.find(i), s.count(i), i in s, s.rfind(i, 1)))
        except (ValueError, OverflowError) as e:
            out.append((type(e).__name__, str(e)))
    return out


def in_loop(s, n):
    c = 0
    for i in range(n):
        if s.startswith(b'ab'):
            c += 1
        if b'w' in s or 120 in s:
            c += 2
        c += s.find(b'o') + s.count(b'a') + s.rfind(b'b', 1, -1)
        if s.endswith((b'x', b'yz')):
            c += 3
    return c


CASES = [
    ('runtime_needles', [(TEXTS, NEEDLES, INTS)], {}),
    ('constant_needles', [(t,) for t in TEXTS], {}),
    ('bounds', [([b'hello world', b'abababab', b'', b'\xffa\x00 b'],
                 BOUNDS)], {}),
    ('tuples', [(t,) for t in TEXTS], {}),
    ('slices', [(t,) for t in TEXTS], {}),
    ('subclasses', [(b'abcab',), (b'',)], {}),
    ('other_needles', [(b'abcab',), (b'',)], {}),
    ('errors', [(b'abcab',), (b'',)], {}),
    ('runtime_ints', [(b'abc\xff\x00', [0, 97, 255, 256, -1, 2 ** 70]),
                      (b'', [0, 300])], {}),
    ('in_loop', [(b'abcdwxyz', 50), (b'hello world', 50)], {}),
]
