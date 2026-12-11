# What CPython reads of a generator, coroutine or async generator that
# compiled code made and handed out (Python/genreal.c): its state before,
# during and after running, what it waits on, its frame, code and names,
# and the type's own methods called directly. Each case returns what
# CPython shows.
import inspect, sys, types


def caught(f):
    try:
        return ('ok', f())
    except BaseException as e:
        return ('exc', type(e).__name__, str(e))


def states(n):
    out = []
    for i in range(n):
        seen = []

        def g(a, b=2):
            seen.append(inspect.getgeneratorstate(gen))
            seen.append(gen.gi_running)
            x = yield a
            yield x + b

        gen = g(i)
        out.append(inspect.getgeneratorstate(gen))
        out.append((gen.gi_running, getattr(gen, 'gi_suspended', None)))
        out.append(next(gen))
        out.append(inspect.getgeneratorstate(gen))
        out.append(getattr(gen, 'gi_suspended', None))
        out.append(gen.send(10))
        out.append(caught(lambda: next(gen)))
        out.append(inspect.getgeneratorstate(gen))
        out.append((gen.gi_running, gen.gi_frame))
        out.append(seen)
    return out


def names_and_code(n):
    out = []
    for i in range(n):
        class K:
            def method(self):
                yield i

        def plain():
            yield i

        for gen in (K().method(), plain()):
            out.append((gen.__name__, gen.__qualname__.split('.')[-1],
                        gen.gi_code.co_name, type(gen).__name__))
            gen.__name__ = 'renamed'
            out.append((gen.__name__, repr(gen).split(' ')[1]))
            out.append(list(gen))
    return out


def yieldfrom(n):
    out = []
    for i in range(n):
        def inner():
            yield 1
            yield 2

        def outer():
            r = yield from inner()
            yield 'after'

        gen = outer()
        out.append(gen.gi_yieldfrom)
        out.append(next(gen))
        out.append(type(gen.gi_yieldfrom).__name__)
        out.append(next(gen))
        out.append(next(gen))
        out.append(gen.gi_yieldfrom)
        out.append(caught(lambda: next(gen)))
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

        co = c(i)
        out.append(inspect.getcoroutinestate(co))
        out.append(co.cr_await)
        out.append(co.send(None))
        out.append(inspect.getcoroutinestate(co))
        out.append(type(co.cr_await).__name__)
        out.append((co.cr_running, co.cr_frame is not None))
        out.append(caught(lambda: co.send(5)))
        out.append(inspect.getcoroutinestate(co))
        out.append((co.cr_await, co.cr_frame))
    return out


def frames(n):
    out = []
    for i in range(n):
        def g(a):
            b = a * 2
            yield b
            c = b + 1
            yield c

        gen = g(i)
        next(gen)
        f = gen.gi_frame
        out.append((f.f_code.co_name, f.f_locals.get('b'), f is gen.gi_frame))
        next(gen)
        out.append(gen.gi_frame.f_locals.get('c'))
        list(gen)
        out.append(gen.gi_frame)
    return out


def type_methods(n):
    out = []
    for i in range(n):
        def g():
            x = yield 1
            yield x

        gen = g()
        out.append(type(gen).__next__(gen))
        out.append(types.GeneratorType.send(gen, 7))
        out.append(caught(lambda: types.GeneratorType.throw(gen, ValueError('v'))))
        out.append(types.GeneratorType.close(gen))
        out.append(inspect.getgeneratorstate(gen))
    return out


def just_started(n):
    out = []
    for i in range(n):
        def g():
            yield 1

        async def c():
            return 1

        gen = g()
        out.append(caught(lambda: gen.send(1)))
        out.append(next(gen))
        co = c()
        out.append(caught(lambda: co.send(1)))
        co.close()
    return out


def stop_iteration_in_body(n):
    out = []
    for i in range(n):
        def g():
            yield 1
            raise StopIteration('inner')

        gen = g()
        out.append(next(gen))
        try:
            next(gen)
        except RuntimeError as e:
            out.append((type(e).__name__, str(e), type(e.__cause__).__name__))
        out.append(inspect.getgeneratorstate(gen))
    return out


def async_generators(n):
    out = []
    for i in range(n):
        async def ag(v):
            yield v
            yield v + 1

        a = ag(i)
        out.append((a.ag_running, a.ag_frame is not None, a.ag_await))
        aw = a.__anext__()
        out.append(caught(lambda: aw.send(None)))
        out.append(a.ag_running)
        out.append(caught(lambda: a.asend(None).send(None)))
        out.append(caught(lambda: a.athrow(KeyError('k')).send(None)))
        out.append(caught(lambda: a.aclose().send(None)))
        out.append(a.ag_frame)
    return out


CASES = [
    ('states', [(2,)], {}),
    ('names_and_code', [(2,)], {}),
    ('yieldfrom', [(2,)], {}),
    ('coroutines', [(2,)], {}),
    ('frames', [(2,)], {}),
    ('type_methods', [(2,)], {}),
    ('just_started', [(2,)], {}),
    ('stop_iteration_in_body', [(2,)], {}),
    ('async_generators', [(2,)], {}),
]

# accepted differences of snapshot frames (snapshot_frames.py)
from snapshot_frames import marked, IDENTITY
CASES = marked(CASES, {
    'frames': IDENTITY,
})
