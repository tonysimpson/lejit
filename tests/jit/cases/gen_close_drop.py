# A generator or coroutine whose last reference goes is closed then
# (Python/genclose.c:le_gen_drop for a compact one, le_gen_finalize for a
# real one): its finally blocks run at that moment; an exception while
# closing is written as unraisable with the generator; one that yields
# again is cleared without running; a coroutine never started warns that
# it was never awaited. sys.unraisablehook and the warnings are recorded,
# without the objects' addresses.
import io, re, sys, warnings


def no_address(text):
    return re.sub(r' at 0x[0-9a-f]+', '', text) if text else text


def recorded(f):
    # what f() returns, the unraisable errors (on 3.7, with no
    # sys.unraisablehook, what is written to stderr) and the warnings
    # while it ran
    errors = []
    old = getattr(sys, 'unraisablehook', None)
    old_stderr = sys.stderr
    if old is not None:
        sys.unraisablehook = lambda u: errors.append(
            (u.exc_type.__name__, str(u.exc_value), no_address(u.err_msg),
             type(u.object).__name__ if u.object is not None else None))
    else:
        sys.stderr = io.StringIO()
    try:
        with warnings.catch_warnings(record=True) as w:
            warnings.simplefilter('always')
            r = f()
    finally:
        if old is not None:
            sys.unraisablehook = old
        else:
            errors.append(no_address(sys.stderr.getvalue()))
            sys.stderr = old_stderr
    return r, errors, [(x.category.__name__, str(x.message)) for x in w]


def finally_at_drop(n):
    log = []
    for i in range(n):
        def g():
            try:
                yield i
                yield i + 1
            finally:
                log.append(('finally', i))

        def run():
            gen = g()
            log.append(next(gen))
            del gen
            log.append('dropped')
            return list(log)
        log.append(recorded(run))
    return log


def error_at_drop(n):
    out = []
    for i in range(n):
        def raises():
            try:
                yield 1
            finally:
                raise KeyError('closing')

        def yields_again():
            try:
                yield 1
            except GeneratorExit:
                yield 2

        def run(f):
            gen = f()
            next(gen)
            del gen
            return 'dropped'
        out.append(recorded(lambda: run(raises)))
        out.append(recorded(lambda: run(yields_again)))
    return out


def locals_at_drop(n):
    # a generator that ignored GeneratorExit as it was dropped lets go of
    # its locals without running
    out = []
    for i in range(n):
        class D:
            def __del__(self):
                out.append('local freed')

        def yields_again():
            d = D()
            try:
                yield 1
            except GeneratorExit:
                yield 2
            out.append('not reached')

        def run():
            gen = yields_again()
            next(gen)
            del gen
            out.append('dropped')
        out.append(recorded(run))
    return out


def never_awaited(n):
    out = []
    for i in range(n):
        async def c():
            return i

        def run():
            co = c()
            del co
            return 'dropped'

        def started():
            co = c()
            try:
                co.send(None)
            except StopIteration as e:
                return e.value
        out.append(recorded(run))
        out.append(recorded(started))
    return out


def agen_at_drop(n):
    # an async generator with no hooks is closed as a generator is
    out = []
    for i in range(n):
        async def ag():
            try:
                yield i
            finally:
                out.append('agen finally')

        def run():
            a = ag()
            try:
                a.__anext__().send(None)
            except StopIteration as e:
                out.append(('yielded', e.value))
            del a
            return 'dropped'
        out.append(recorded(run))
    return out


def agen_returns_at_drop(n):
    # an async generator that returns as it is closed: CPython before 3.15
    # writes StopAsyncIteration as unraisable
    out = []
    for i in range(n):
        async def ag():
            try:
                yield i
            except GeneratorExit:
                return

        def run():
            a = ag()
            try:
                a.__anext__().send(None)
            except StopIteration:
                pass
            del a
            return 'dropped'
        out.append(recorded(run))
    return out


CASES = [
    ('finally_at_drop', [(2,)], {}),
    ('error_at_drop', [(2,)], {}),
    ('locals_at_drop', [(2,)], {}),
    ('never_awaited', [(2,)], {}),
    ('agen_at_drop', [(2,)], {}),
    ('agen_returns_at_drop', [(2,)], {}),
]
