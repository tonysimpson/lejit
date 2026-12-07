# Compiled code on a stack segment makes each C call on the thread's own
# stack (x64/iencoding.h:LE_SWITCHES_C). Under LeJIT, run() compiles its
# function for a segment and runs it on a small one, through a checked
# build's test hook; plain, it calls f itself. Each case checks, from C
# called there, that C runs on the thread's stack, and that what runs there
# behaves as it does plain.
import gc
import signal
import sys


def run(f, *args):
    lejit = sys.modules.get('lejit')
    on_segment = lejit is not None and lejit._started
    return lejit._core._run_on_segment(f, *args) if on_segment else f(*args)


def off_segment():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return True
    return lejit._core._c_on_thread_stack()


class _Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def norm(self):
        return abs(self.x) + abs(self.y)


def _callee(a, b):
    return a * b + len(str(a))


def _c_calls(n):
    t = 0
    words = []
    ok = True
    for i in range(n):
        words.append(str(i) * 3)
        t += len(words[-1]) + _callee(i, 3)
        d = {'k': i, str(i): t}
        t += len(d) + sorted([i, 3, 1])[1]
        ok = ok and off_segment()
    return t, ' '.join(words)[:40], ok


def c_calls(n):
    return run(_c_calls, n)


def _instances(n):
    pts = [_Point(i, -i) for i in range(n)]
    gc.collect()
    total = 0
    for p in pts:
        total += p.norm()
    return total, off_segment()


def instances(n):
    return run(_instances, n)


def _raises(n):
    out = []
    for i in range(n):
        try:
            out.append(10 // (i - 1))
        except ZeroDivisionError as e:
            out.append(str(e))
        try:
            {}[i]
        except KeyError as e:
            out.append(repr(e))
    return out, off_segment()


def raises(n):
    return run(_raises, n)


def _nested_repr(n):
    x = []
    for i in range(n):
        x = [x, i]
    return len(repr(x)), off_segment()


def deep_c(n):
    return run(_nested_repr, n)


def _locals_seen(a):
    b = a + 1
    f = sys._getframe(1)
    return f.f_code.co_name, sorted(k for k in f.f_locals if k != 'f')


def _frames(a):
    here = a * 2
    return _locals_seen(here), here


def frames(n):
    return [run(_frames, i) for i in range(n)]


class _Box:
    pass


def _spin(box):
    i = 0
    while box.n < 5 and i < 50000000:
        i += 1
        box.k = len(str(i))
    return box.n >= 5


def signals(n):
    out = []
    for i in range(n):
        box = _Box()
        box.n = 0

        def handler(signum, frame):
            box.n += 1
        old = signal.signal(signal.SIGALRM, handler)
        try:
            signal.setitimer(signal.ITIMER_REAL, 0.0005, 0.0005)
            out.append(run(_spin, box))
        finally:
            signal.setitimer(signal.ITIMER_REAL, 0)
            signal.signal(signal.SIGALRM, old)
    return out


SA_ONSTACK = 0x08000000
SS_DISABLE = 2


def _flags(libc, sig):
    import ctypes
    buf = ctypes.create_string_buffer(152)  # glibc's x86-64 struct sigaction
    libc.sigaction(sig, None, buf)
    return int.from_bytes(buf.raw[136:140], 'little'), buf


def onstack(n):
    # every handler has SA_ONSTACK and the thread an alternate stack: one
    # Python installs, and one installed without the flag through C, once a
    # collection has run (LeJIT's runs once it has made a compact block)
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started:
        return [True] * 3
    import ctypes
    libc = ctypes.CDLL(None, use_errno=True)
    out = []
    old = signal.signal(signal.SIGUSR1, lambda s, f: None)
    try:
        out.append(bool(_flags(libc, signal.SIGUSR1)[0] & SA_ONSTACK))
        flags, buf = _flags(libc, signal.SIGUSR1)

        raw = bytearray(buf.raw)
        raw[136:140] = (flags & ~SA_ONSTACK).to_bytes(4, 'little')
        libc.sigaction(signal.SIGUSR1, bytes(raw), None)
        for i in range(n):
            [_Point(i, j) for j in range(1000)]
        gc.collect()
        out.append(bool(_flags(libc, signal.SIGUSR1)[0] & SA_ONSTACK))
    finally:
        signal.signal(signal.SIGUSR1, old)
    ss = ctypes.create_string_buffer(24)
    libc.sigaltstack(None, ss)
    out.append(not (int.from_bytes(ss.raw[8:12], 'little') & SS_DISABLE))
    return out


def _again(k):
    if k == 0:
        return off_segment()
    return run(_again, k - 1) and off_segment()


def nested(k):
    return run(_again, k)


class _Late:
    # stores to self in an __init__ fill the instance's next empty slot;
    # the second releases the first one's value, in a frame large enough
    # that the release's code is long: past a short jump's reach where the
    # code lies out of a relative call's reach of the release's glue. No
    # comprehension reads x, which would make it a cell before 3.12, and
    # _run_on_segment runs no function with cells.
    def __init__(self, x):
        p = [str(k) for k in range(x, x + 3)]
        q = [str(k) for k in range(0, 3 * x, x or 1)]
        r = [str(k) for k in range(x, x - 3, -1)]
        t = [str(k) for k in (x ^ 0, x ^ 1, x ^ 2)]
        self.x = x
        self.y = [x]
        self.y = (x, str(x))
        self.seen = off_segment()
        self.rest = (p, q, r, t)


def fills(n):
    out = []
    for i in range(n):
        a = _Late.__new__(_Late)
        run(_Late.__init__, a, i)
        out.append((a.x, a.y, a.seen))
    return out


CASES = [
    ('c_calls', [(20,)], {'checked': 'needs lejit._core._run_on_segment'}),
    ('instances', [(50,)], {'checked': 'needs lejit._core._run_on_segment'}),
    ('raises', [(4,)], {'checked': 'needs lejit._core._run_on_segment'}),
    ('deep_c', [(200,)], {'checked': 'needs lejit._core._run_on_segment'}),
    ('frames', [(3,)], {'checked': 'needs lejit._core._run_on_segment'}),
    ('signals', [(2,)], {'checked': 'needs lejit._core._run_on_segment',
                         'objects': 'what the handler makes depends on timing'}),
    ('nested', [(4,)], {'checked': 'needs lejit._core._run_on_segment'}),
    ('fills', [(12,)], {'checked': 'needs lejit._core._run_on_segment'}),
    ('onstack', [(1,)], {'leaks': 'ctypes caches what it loads',
                          'objects': 'ctypes, only under LeJIT'}),
]
