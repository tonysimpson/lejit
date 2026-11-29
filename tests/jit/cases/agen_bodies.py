# An async generator's body runs compiled through the eval hook, as a
# coroutine's does; each yield wraps its value for asend() to tell it from
# what an await in the body yields. Each
# case drives async generators by hand (asend, athrow, aclose) or with
# asyncio and returns what CPython shows of them; compiled() says whether
# their bodies were compiled.
import asyncio, gc, sys, traceback

from coro_bodies import HOOKED_TRACE, compiled, pause, work

def run(aw, sends=('s1', 's2', 's3')):
    # an awaitable run to its end: what it yields to the driver, then its
    # result or exception
    out = []
    sends = list(sends)
    try:
        v = aw.send(None)
        while True:
            out.append(v)
            v = aw.send(sends.pop(0) if sends else None)
    except StopIteration as e:
        out.append(('value', e.value))
    except BaseException as e:
        out.append(('exc', type(e).__name__, str(e), tb_lines(e),
                    type(e.__cause__).__name__,
                    type(e.__context__).__name__))
    return out


def tb_lines(e):
    return [(f.name, f.lineno) for f in traceback.extract_tb(e.__traceback__)]


async def counting(n, suspend):
    total = 0
    for i in range(n):
        if suspend:
            got = await pause(('await', i))
            total += work(i)
        sent = yield i * 10
        total += 1
        if sent is not None:
            yield ('sent', sent)
    yield ('total', total)


async def returns_early(k):
    yield 1
    if k:
        return
    yield 2


def drain(g, sends=()):
    out = []
    sends = list(sends)
    for _ in range(20):
        r = run(g.asend(sends.pop(0) if sends else None))
        out.append(r)
        if r[-1][0] == 'exc':
            break
    return out


def basics(n):
    out = []
    for suspend in (False, True):
        out.append(drain(counting(n, suspend)))
        out.append(drain(counting(n, suspend), ['x', None, 'y']))
    for k in (0, 1):
        out.append(drain(returns_early(k)))
    g = counting(2, True)
    out.append((g.ag_running, g.ag_frame.f_lineno, g.ag_await))
    out.append(run(g.__anext__()))
    out.append((g.ag_running, g.ag_frame.f_lineno))
    out.append(run(g.aclose()))
    out.append(g.ag_frame)
    return out, compiled(counting, returns_early)


async def raising(k):
    yield 'first'
    await pause('in between')
    if k == 0:
        raise StopIteration('si')
    if k == 1:
        raise StopAsyncIteration('sai')
    if k == 2:
        raise KeyError(k)
    yield 'second'


def errors(n):
    out = []
    for k in (0, 1, 2, 3):
        out.append(drain(raising(k)))
    return out, compiled(raising)


async def guarded(log):
    try:
        while True:
            try:
                v = yield 'ready'
                log.append(('got', v))
            except ValueError as e:
                log.append(('caught', str(e)))
                yield 'recovered'
    finally:
        log.append(('finally', sys.exc_info()[0]))


def thrown(n):
    out = []
    log = []
    g = guarded(log)
    out.append(run(g.asend(None)))
    out.append(run(g.athrow(ValueError('v'))))
    out.append(run(g.asend('a')))
    out.append(run(g.athrow(KeyError('k'))))
    out.append(run(g.asend(None)))
    g = guarded(log)
    out.append(run(g.asend(None)))
    out.append(run(g.aclose()))
    out.append(run(g.aclose()))
    out.append(log)
    return out, compiled(guarded)


HOOKED = []


def firstiter(g):
    HOOKED.append(('first', g.__name__))


def finalizer(g):
    HOOKED.append(('final', g.__name__))
    # what asyncio does: close it
    run(g.aclose())


def hooks(n):
    old = sys.get_asyncgen_hooks()
    sys.set_asyncgen_hooks(firstiter, finalizer)
    try:
        g = guarded([])
        r = run(g.asend(None))
        del g
        g = counting(3, True)
        r = (r, drain(g))
        del g
    finally:
        sys.set_asyncgen_hooks(*old)
    out = HOOKED[:]
    del HOOKED[:]
    return [r, out]


async def ticks(n):
    for i in range(n):
        await asyncio.sleep(0)
        yield i


async def consume(n):
    out = [v async for v in ticks(n)]
    g = ticks(n)
    async for v in g:
        if v == 1:
            break
    await g.aclose()
    return out


def with_asyncio(n):
    return asyncio.run(consume(n)), compiled(ticks)


# async for over an async generator, in a compiled body: each await of
# __anext__() steps the generator's body directly, doing what asend() does
async def watched(n, holder):
    for i in range(n):
        g = holder[0]
        yield (i, g.ag_running, g.ag_await)
        if i == 1:
            got = await pause(('paused', i))
            yield ('got', got)
    yield 'last'


async def reenters(holder):
    yield 1
    try:
        await holder[0].__anext__()
    except BaseException as e:
        yield (type(e).__name__, str(e))
    try:
        raise StopAsyncIteration('in the body')
    except StopAsyncIteration:
        pass
    yield 2
    raise StopAsyncIteration('sai')


class Tree:
    def __init__(self, left, value, right):
        self.left, self.value, self.right = left, value, right

    async def __aiter__(self):
        if self.left:
            async for i in self.left:
                yield i
        yield self.value
        if self.right:
            async for i in self.right:
                yield i


def tree(values):
    if not values:
        return None
    i = len(values) // 2
    return Tree(tree(values[:i]), values[i], tree(values[i + 1:]))


async def stepping(n, log):
    holder = []
    g = watched(n, holder)
    holder.append(g)
    async for v in g:
        log.append((v, g.ag_running, g.ag_await))
    log.append(('done', g.ag_running, g.ag_frame))
    a = g.__anext__()
    for _ in 0, 1:
        try:
            await a
        except BaseException as e:
            log.append((type(e).__name__, str(e)))
    log.append([v async for v in tree(list(range(n * 5)))])
    del holder[:]
    g = reenters(holder)
    holder.append(g)
    try:
        async for v in g:
            log.append(v)
    except BaseException as e:
        log.append((type(e).__name__, str(e), type(e.__cause__).__name__))
    g = raising(2)
    try:
        async for v in g:
            log.append(v)
    except BaseException as e:
        log.append((type(e).__name__, str(e)))
    g = counting(4, False)
    async for v in g:
        if v == 10:
            break
    log.append((await g.asend('x'), await g.__anext__()))
    await g.aclose()
    log.append(g.ag_frame)
    return len(log)


def stepped(n):
    log = []
    return run(stepping(n, log)), log, compiled(stepping, watched,
                                                Tree.__aiter__)


# async for steps with no __anext__() awaitable or yield wrapper made where
# nothing can see them: where something can, they are there. The hooks run
# at a generator's first step, and one that raises stops the async for; an
# await in the body that pauses leaves the consumer awaiting the awaitable,
# holding the generator.
async def pausing(n):
    for i in range(n):
        if i == 1:
            yield ('got', await pause(('paused', i)))
        yield i


def raising_firstiter(g):
    HOOKED.append(('first', g.__name__))
    if g.__name__ == 'returns_early':
        raise KeyError('hook')


async def consuming(n, log):
    g = pausing(n)
    async for v in g:
        log.append(v)
    try:
        async for v in returns_early(0):
            log.append(v)
    except KeyError as e:
        log.append(('KeyError', str(e)))
    async for v in counting(n, False):
        log.append(v)
        if v == 10:
            break
    return len(log)


def awaited(n):
    log = []
    old = sys.get_asyncgen_hooks()
    sys.set_asyncgen_hooks(raising_firstiter, finalizer)
    try:
        c = consuming(n, log)
        out = [c.send(None)]
        aw = c.cr_await
        out.append((type(aw).__name__, [type(o).__name__ for o in
                                        gc.get_referents(aw)]))
        del aw
        out.append(run(c, ['sent']))
    finally:
        sys.set_asyncgen_hooks(*old)
    out.append(log)
    out.append(HOOKED[:])
    del HOOKED[:]
    return out, compiled(consuming, pausing)


TRACED = []


def tracer(frame, event, arg):
    if frame.f_code is counting.__code__:
        TRACED.append((event, frame.f_lineno))
    return tracer


def tracing(n):
    # tracing set while the generator is suspended: the rest is traced
    g = counting(2, True)
    out = [run(g.asend(None))]
    sys.settrace(tracer)
    try:
        out.append(drain(g))
    finally:
        sys.settrace(None)
    out.append(TRACED[:])
    del TRACED[:]
    return out


CASES = [
    ('basics', [(3,)], {}),
    ('errors', [(0,)], {}),
    ('thrown', [(0,)], {}),
    ('hooks', [(0,)], {}),
    ('with_asyncio', [(3,)],
     {'warmup': (60, "asyncio's paths go on compiling for some rounds"),
      'leaks_with_aslr': 'what plain CPython itself keeps after the rounds '
                         'varies with addresses, by tens of blocks'}),
    ('tracing', [(0,)], HOOKED_TRACE),
    ('stepped', [(3,)], {}),
    ('awaited', [(3,)], {}),
]
