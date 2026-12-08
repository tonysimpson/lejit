# What __anext__(), asend(), athrow() and aclose() of an async generator
# give (Python/genasync.c), driven by hand through send(), throw() and
# close() as an event loop drives them: a value the body yields ends the
# awaitable with StopIteration, what an await in it yields passes through;
# "already running" while it is paused in an await; "cannot reuse" after
# it ends; aclose() of a body that ignores GeneratorExit; athrow() into a
# finished one; ag_running as each step leaves it. Results are what CPython
# shows on each version (the (type, exc, tb) forms' warnings, close()
# throwing in on 3.13+, ...).
import inspect, sys, warnings


class Pause:
    """an awaitable that yields 'paused' once"""

    def __await__(self):
        return (yield 'paused')


def step(f):
    with warnings.catch_warnings(record=True) as w:
        warnings.simplefilter('always')
        try:
            r = ('ok', f())
        except StopIteration as e:
            r = ('stop', e.value)
        except BaseException as e:
            r = ('exc', type(e).__name__, str(e))
    return r + tuple(x.category.__name__ for x in w)


def values(n):
    out = []
    for i in range(n):
        async def ag():
            x = yield i
            out.append(('sent', x))
            await Pause()
            yield i + 1

        a = ag()
        nxt = a.__anext__()
        out.append(type(nxt).__name__)
        out.append(step(lambda: nxt.send(None)))
        out.append(step(lambda: nxt.send(None)))
        out.append(a.ag_running)
        snd = a.asend('hello')
        out.append(step(lambda: snd.send(None)))
        out.append(a.ag_running)
        out.append(step(lambda: snd.send(None)))
        out.append(a.ag_running)
        last = a.__anext__()
        out.append(step(lambda: last.send(None)))
        out.append(step(lambda: last.send(None)))
    return out


def already_running(n):
    out = []
    for i in range(n):
        async def ag():
            await Pause()
            yield 1

        a = ag()
        first = a.__anext__()
        out.append(step(lambda: first.send(None)))
        out.append(a.ag_running)
        second = a.__anext__()
        out.append(step(lambda: second.send(None)))
        third = a.__anext__()
        out.append(step(lambda: third.throw(KeyError)))
        out.append(step(lambda: a.athrow(KeyError).send(None)))
        out.append(step(lambda: a.aclose().send(None)))
        out.append(step(lambda: first.send(None)))
        out.append(step(lambda: second.send(None)))
    return out


def aclose_paths(n):
    out = []
    for i in range(n):
        async def ends():
            try:
                yield 1
            finally:
                out.append('ends finally')

        async def ignores():
            try:
                yield 1
            except GeneratorExit:
                yield 2

        async def awaits_in_cleanup():
            try:
                yield 1
            finally:
                await Pause()
                out.append('cleaned')

        for f in (ends, ignores, awaits_in_cleanup):
            a = f()
            step(lambda: a.__anext__().send(None))
            c = a.aclose()
            out.append((f.__name__, step(lambda: c.send(None))))
            out.append(step(lambda: c.send(None)))
            out.append(step(lambda: c.send(None)))
            out.append(step(lambda: a.aclose().send(None)))
            out.append(step(lambda: a.__anext__().send(None)))
    return out


def athrow_paths(n):
    out = []
    for i in range(n):
        async def catches():
            while True:
                try:
                    yield 'value'
                except KeyError as e:
                    out.append(('caught', repr(e)))

        a = catches()
        step(lambda: a.__anext__().send(None))
        out.append(step(lambda: a.athrow(KeyError).send(None)))
        out.append(step(lambda: a.athrow(KeyError('x')).send(None)))
        out.append(step(lambda: a.athrow(KeyError, KeyError('y'), None).send(None)))
        t = a.athrow(KeyError)
        out.append(step(lambda: t.send('not None')))
        with warnings.catch_warnings():
            warnings.simplefilter('ignore')
            t = None
        out.append(step(lambda: a.athrow().send(None)))
        out.append(step(lambda: a.aclose().send(None)))
        out.append(step(lambda: a.athrow(KeyError).send(None)))
        out.append(step(lambda: a.__anext__().send(None)))
    return out


def awaitable_methods(n):
    out = []
    for i in range(n):
        async def ag():
            try:
                await Pause()
                yield 1
            finally:
                out.append('closed')

        a = ag()
        nxt = a.__anext__()
        out.append(step(lambda: next(nxt)))
        out.append(step(nxt.close))
        out.append(step(lambda: nxt.send(None)))
        out.append(step(lambda: nxt.throw(KeyError)))

        b = ag()
        nb = b.__anext__()
        out.append(step(lambda: nb.throw(KeyError('into'))))
        out.append(step(lambda: nb.send(None)))
        out.append(nb.__await__() is nb)
        out.append(iter(nb) is nb)
        with warnings.catch_warnings():
            warnings.simplefilter('ignore')
            a = b = nxt = nb = None
    return out


def unawaited(n):
    out = []
    for i in range(n):
        async def ag():
            yield 1

        a = ag()

        def drop(make):
            x = make()
            del x
        out.append(step(lambda: drop(lambda: a.asend(None))))
        out.append(step(lambda: drop(a.aclose)))
        out.append(step(lambda: drop(lambda: a.athrow(KeyError))))
        out.append(step(lambda: drop(a.__anext__)))
    return out


def athrow_bad_args(n):
    # athrow() with no exception: CPython 3.8-3.14 find out at its first
    # send, having marked the generator running, and leave it so
    out = []
    for i in range(n):
        async def ag():
            yield 1
            yield 2

        a = ag()
        out.append(step(lambda: a.__anext__().send(None)))
        t = step(a.athrow)
        if t[0] == 'ok':
            t = t[1]
            out.append(step(lambda: t.send(None)))
        else:
            out.append(t)
        out.append(a.ag_running)
        out.append(step(lambda: a.__anext__().send(None)))
        out.append(step(lambda: a.athrow(KeyError).send(None)))
        out.append(a.ag_running)
        if not isinstance(t, tuple):
            # its next send steps the generator, which clears the mark
            out.append(step(lambda: t.send(None)))
            out.append(a.ag_running)
        with warnings.catch_warnings():
            warnings.simplefilter('ignore')
            t = None
            out.append(step(lambda: a.aclose().send(None)))
            a = None
    return out


def athrow_order(n):
    # the order athrow()'s and aclose()'s first send checks what is sent,
    # whether the generator runs and whether it is closed; and whether a
    # send after one that ended the awaitable sends again
    out = []
    for i in range(n):
        async def ag():
            try:
                await Pause()
                yield 1
            except KeyError:
                await Pause()
                yield 'after'
            yield 2

        a = ag()
        first = a.__anext__()
        out.append(step(lambda: first.send(None)))
        out.append(step(lambda: a.aclose().send('x')))
        out.append(step(lambda: a.athrow(KeyError).send('x')))
        out.append(step(lambda: first.send(None)))
        t = a.athrow(KeyError)
        out.append(step(lambda: t.send(None)))
        out.append(step(lambda: t.send(None)))
        out.append(step(lambda: t.send(None)))
        out.append(a.ag_running)
        b = ag()
        out.append(step(lambda: b.aclose().send(None)))
        out.append(step(lambda: b.aclose().send('x')))
        with warnings.catch_warnings():
            warnings.simplefilter('ignore')
            a = b = first = t = None
    return out


def warned_by_cpython(n):
    # the warnings CPython gives itself where warnings._warn_unawaited_
    # coroutine is gone: the coroutine's name, cut to 50 characters before
    # 3.9, and its source; and an async generator's method never awaited
    out = []
    for i in range(n):
        async def a_coroutine_whose_qualified_name_is_long_enough_to_cut():
            pass

        async def ag():
            yield 1

        real = warnings._warn_unawaited_coroutine
        del warnings._warn_unawaited_coroutine
        try:
            with warnings.catch_warnings(record=True) as w:
                warnings.simplefilter('always')
                co = a_coroutine_whose_qualified_name_is_long_enough_to_cut()
                del co
                gen = ag()
                x = gen.asend(None)
                del x
        finally:
            warnings._warn_unawaited_coroutine = real
        out.append([(x.category.__name__, str(x.message),
                     type(x.source).__name__) for x in w])
    return out


class Ignores:
    """an awaitable that catches GeneratorExit and yields again"""

    def __init__(self, log):
        self.log = log

    def __await__(self):
        try:
            yield 'paused'
        except GeneratorExit:
            self.log.append('inner caught GeneratorExit')
            yield 'again'
        self.log.append('inner resumed')


def throw_in(n):
    # aclose() and athrow(GeneratorExit) throw GeneratorExit into what the
    # body awaits without closing it (CPython's _gen_throw with
    # close_on_genexit 0): an inner that catches it and yields again is
    # left suspended, and the body goes on when it ends. A throw() that
    # fails before it resumes the body leaves it in its await, not marked
    # running, so that aclose() reaches it on every version.
    out = []
    for i in range(n):
        async def ag():
            try:
                await Ignores(out)
                yield 1
            finally:
                out.append('agen finally')

        for how in ('aclose', 'athrow'):
            a = ag()
            nxt = a.__anext__()
            out.append(step(lambda: nxt.send(None)))
            inner = a.ag_await
            out.append(step(lambda: nxt.throw()))
            out.append(a.ag_running)
            c = a.aclose() if how == 'aclose' else a.athrow(GeneratorExit)
            out.append((how, step(lambda: c.send(None))))
            out.append((inspect.getgeneratorstate(inner), a.ag_running))
            out.append(step(lambda: c.send(None)))
            out.append((inspect.getgeneratorstate(inner), a.ag_running))
            out.append(step(lambda: c.send(None)))
            with warnings.catch_warnings():
                warnings.simplefilter('ignore')
                a = nxt = c = inner = None
    return out


CASES = [
    ('values', [(2,)], {}),
    ('already_running', [(2,)], {}),
    ('aclose_paths', [(2,)], {}),
    ('athrow_paths', [(2,)], {}),
    ('awaitable_methods', [(2,)], {}),
    ('unawaited', [(2,)], {}),
    ('athrow_bad_args', [(2,)], {}),
    ('athrow_order', [(2,)], {}),
    ('warned_by_cpython', [(2,)], {}),
    ('throw_in', [(2,)], {}),
]
