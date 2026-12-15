# A generator or coroutine that CPython made itself, without LeJIT: from C
# (map, functools.partial) or while a tracer runs, which LeJIT leaves to
# ceval. Its first step makes it LeJIT's (Python/genreal.c:le_gen_adopt):
# its parameters, a parameter its body keeps in a cell, its free
# variables, then what CPython shows of it as it runs, pauses and ends. A
# throw() before its first step stays CPython's. An async generator is made
# LeJIT's by its first __anext__, asend, athrow or aclose, before any
# awaitable of CPython's exists. Each case returns what CPython shows.
import asyncio, functools, inspect, sys


def caught(f):
    try:
        return ('ok', f())
    except BaseException as e:
        return ('exc', type(e).__name__, str(e))


def traced(make):
    # made while a tracer runs, stepped once it is gone
    sys.settrace(lambda *a: None)
    try:
        return make()
    finally:
        sys.settrace(None)


def made_by_c(n):
    out = []
    for i in range(n):
        def g(a, b=2):
            yield a
            yield a + b

        out.append([list(gen) for gen in map(g, range(3))])
        out.append(list(functools.partial(g, b=10)(i)))
    return out


def made_traced(n):
    out = []
    for i in range(n):
        k = i * 100

        def g(a, *rest, **kw):
            def inner():
                return a
            x = yield inner() + k
            a = x
            yield (inner(), rest, sorted(kw))

        gen = traced(lambda: g(i, 1, 2, z=3))
        out.append(inspect.getgeneratorstate(gen))
        out.append(next(gen))
        out.append(inspect.getgeneratorstate(gen))
        out.append(gen.gi_frame.f_locals.get('x'))
        out.append(gen.send(7))
        out.append(caught(lambda: next(gen)))
        out.append((inspect.getgeneratorstate(gen), gen.gi_frame))
    return out


def closed_and_freed(n):
    out = []
    for i in range(n):
        def g():
            try:
                yield 1
                yield 2
            finally:
                out.append('finally')

        gen = traced(g)
        out.append(next(gen))
        out.append(gen.close())
        out.append(inspect.getgeneratorstate(gen))
        gen = traced(g)
        out.append(next(gen))
        del gen
        gen = traced(g)
        del gen
    return out


def thrown_first(n):
    out = []
    for i in range(n):
        def g():
            yield 1

        gen = traced(g)
        out.append(caught(lambda: gen.throw(KeyError('k'))))
        out.append(inspect.getgeneratorstate(gen))
    return out


class Pause:
    def __await__(self):
        return (yield 'paused')


def coroutines(n):
    out = []
    for i in range(n):
        async def c(v):
            r = await Pause()
            return v + r

        co = traced(lambda: c(i))
        out.append(co.send(None))
        out.append(type(co.cr_await).__name__)
        out.append(caught(lambda: co.send(5)))
        out.append(inspect.getcoroutinestate(co))
    return out


def async_generators(n):
    out = []
    for i in range(n):
        async def ag(v):
            try:
                x = yield v
                yield (v, x)
            finally:
                out.append('finally')

        a = traced(lambda: ag(i))
        out.append(caught(lambda: a.__anext__().send(None)))
        out.append(caught(lambda: a.asend('sent').send(None)))
        out.append(caught(lambda: a.__anext__().send(None)))
        a = traced(lambda: ag(i))
        out.append(caught(lambda: a.asend(None).send(None)))
        out.append(caught(lambda: a.athrow(KeyError('k')).send(None)))
        out.append(a.ag_frame)
        a = traced(lambda: ag(i))
        out.append(caught(lambda: a.athrow(KeyError('k')).send(None)))
        a = traced(lambda: ag(i))
        out.append(caught(lambda: a.aclose().send(None)))
        out.append(caught(lambda: a.__anext__().send(None)))
        a = traced(lambda: ag(i))

        async def main():
            return [v async for v in a]

        out.append(asyncio.run(main()))
    return out


CASES = [
    ('made_by_c', [(2,)], {}),
    ('made_traced', [(2,)], {}),
    ('closed_and_freed', [(2,)], {}),
    ('thrown_first', [(2,)], {}),
    ('coroutines', [(2,)], {}),
    ('async_generators', [(2,)],
     {'leaks': "plain CPython's own count after the rounds moves by up to "
               "about 110 blocks with where the environment and stack lie, "
               "which leaves no object alive"}),
]
