# A generator, coroutine or async generator that compiled code made and
# handed out, stepped by CPython's own code (Python/genreal.c): C that
# iterates (list, sum, zip, map, sorted), the interpreter's yield from and
# await of one, asyncio, the coroutine wrapper of __await__, freeing one
# that is paused, a cycle through a paused one that only the collector
# frees, the exception the body sees while its caller handles one, and the
# settings that record a coroutine's origin. Each case returns what CPython
# shows.
import asyncio, gc, sys, weakref


def caught(f):
    try:
        return ('ok', f())
    except BaseException as e:
        return ('exc', type(e).__name__, str(e))


def from_c(n):
    out = []
    for i in range(n):
        def count(k):
            for j in range(k):
                yield j * i

        out.append(list(count(4)))
        out.append(sum(count(5)))
        out.append(list(zip(count(3), count(3))))
        out.append(list(map(str, count(3))))
        out.append(sorted(count(4), reverse=True))
        out.append(dict.fromkeys(count(2)))
    return out


def interpreted_yield_from(n):
    # the outer one is the interpreter's, from exec, so CPython's own
    # bytecode steps the inner one made by compiled code
    out = []
    ns = {}
    exec('def outer(inner):\n'
         '    r = yield from inner\n'
         '    yield ("returned", r)\n', ns)
    for i in range(n):
        def inner():
            x = yield 1
            y = yield x
            return y

        gen = ns['outer'](inner())
        out.append(next(gen))
        out.append(gen.send('a'))
        out.append(gen.send('b'))
        out.append(caught(lambda: next(gen)))
        gen = ns['outer'](inner())
        next(gen)
        out.append(caught(lambda: gen.throw(KeyError('k'))))
    return out


class Pause:
    def __await__(self):
        return (yield 'paused')


def awaits(n):
    out = []
    for i in range(n):
        async def leaf(v):
            r = await Pause()
            return v + r

        async def mid(v):
            return await leaf(v) * 2

        co = mid(i)
        out.append(co.send(None))
        out.append(caught(lambda: co.send(10)))
        w = leaf(i).__await__()
        out.append((type(w).__name__, next(w)))
        out.append(caught(lambda: w.send(1)))
        w = leaf(i).__await__()
        next(w)
        out.append(caught(lambda: w.throw(ValueError('v'))))
        w = leaf(i).__await__()
        next(w)
        out.append(w.close())
    return out


def with_asyncio(n):
    out = []
    for i in range(n):
        async def tick(v):
            await asyncio.sleep(0)
            return v

        async def agen(k):
            for j in range(k):
                await asyncio.sleep(0)
                yield j

        async def main():
            r = await asyncio.gather(tick(1), tick(2))
            r.append([v async for v in agen(3)])
            return r

        out.append(asyncio.run(main()))
    return out


def freed_paused(n):
    out = []
    for i in range(n):
        def g():
            try:
                yield 1
                yield 2
            finally:
                out.append('finally')

        gen = g()
        next(gen)
        r = weakref.ref(gen)
        del gen
        out.append(r() is None)

        def never():
            out.append('ran')
            yield 1

        gen = never()
        del gen
    return out


def cycle_through_paused(n):
    out = []
    for i in range(n):
        class Box:
            pass

        def g(box):
            try:
                yield box
            finally:
                out.append('closed')

        box = Box()
        box.gen = g(box)
        next(box.gen)
        r = weakref.ref(box)
        del box
        gc.collect()
        out.append(r() is None)
    return out


def exception_seen(n):
    out = []
    for i in range(n):
        def g():
            yield sys.exc_info()[0]
            try:
                raise KeyError('mine')
            except KeyError:
                yield sys.exc_info()[0]
            yield sys.exc_info()[0]

        gen = g()
        try:
            raise ValueError('caller')
        except ValueError:
            out.append(next(gen))
            out.append(next(gen))
            out.append(sys.exc_info()[0])
        out.append(next(gen))
        out.append(sys.exc_info()[0])
    return out


def origin_tracked(n):
    out = []
    for i in range(n):
        async def c():
            return i

        sys.set_coroutine_origin_tracking_depth(2)
        try:
            co = c()
        finally:
            sys.set_coroutine_origin_tracking_depth(0)
        origin = co.cr_origin
        out.append(len(origin))
        out.append(origin[0][2])
        co.close()
        co = c()
        out.append(co.cr_origin)
        co.close()
    return out


CASES = [
    ('from_c', [(2,)], {}),
    ('interpreted_yield_from', [(2,)], {}),
    ('awaits', [(2,)], {}),
    ('with_asyncio', [(2,)],
     {'leaks': "on 3.13 and 3.15 what LeJIT's run keeps settles only over some "
               '500 rounds (about 100, 80, 60, 50 blocks a 100 rounds), past '
               "the leak check's repeats",
      'objects': "what LeJIT's run records goes on growing for some 300 "
                 "rounds on 3.14 as asyncio's paths compile, a few dicts a "
                 '100 rounds'}),
    ('freed_paused', [(2,)], {}),
    ('cycle_through_paused', [(2,)], {}),
    ('exception_seen', [(2,)], {}),
    ('origin_tracked', [(2,)], {}),
]
