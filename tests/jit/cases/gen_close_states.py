# close() of a generator or coroutine in each state its call address can
# say (Python/genclose.c:le_gen_close): not started, paused, running,
# finished; what the body does with GeneratorExit (ends, raises something
# else, yields again, returns a value: close() gives it back on CPythons
# that do); and a yield in no try block, which CPython 3.13+ clears without
# running. Each case returns what CPython shows.
import inspect, sys


def caught(f):
    try:
        return ('ok', f())
    except BaseException as e:
        return ('exc', type(e).__name__, str(e))


def states(n):
    out = []
    for i in range(n):
        def g():
            try:
                yield 1
                yield 2
            finally:
                out.append('finally')

        new = g()
        out.append(caught(new.close))
        out.append(inspect.getgeneratorstate(new))
        out.append(caught(lambda: next(new)))

        paused = g()
        next(paused)
        out.append(caught(paused.close))
        out.append(inspect.getgeneratorstate(paused))
        out.append(caught(paused.close))

        done = g()
        list(done)
        out.append(caught(done.close))
    return out


def running(n):
    out = []
    for i in range(n):
        def g():
            out.append(caught(me.close))
            out.append(caught(lambda: me.throw(KeyError)))
            yield 1

        me = g()
        out.append(caught(lambda: next(me)))
        me = None
    return out


def body_answers(n):
    out = []
    for i in range(n):
        def raises():
            try:
                yield 1
            except GeneratorExit:
                raise KeyError('k')

        def yields_again():
            try:
                yield 1
            except GeneratorExit:
                yield 2

        def returns():
            try:
                yield 1
            except GeneratorExit:
                return 'value'

        def stops():
            try:
                yield 1
            finally:
                out.append('cleanup')

        for f in (raises, yields_again, returns, stops):
            gen = f()
            next(gen)
            out.append((f.__name__, caught(gen.close),
                        inspect.getgeneratorstate(gen)))
            if f is yields_again:
                # left paused at the second yield, as CPython leaves it
                out.append(caught(lambda: next(gen)))
    return out


def plain_yield(n):
    # paused in no try block: CPython 3.13+ clears it without running the
    # body; earlier ones raise GeneratorExit at the yield. Either way
    # nothing of the body runs, and the frame's place is what a tool sees.
    out = []
    for i in range(n):
        def g():
            x = [i]
            yield x
            out.append('after')

        gen = g()
        held = next(gen)
        out.append(caught(gen.close))
        out.append(inspect.getgeneratorstate(gen))
        out.append(gen.gi_frame is None)
        out.append(held)
    return out


def coroutines(n):
    out = []
    for i in range(n):
        class Pause:
            def __await__(self):
                yield 'paused'

        async def c():
            try:
                await Pause()
            finally:
                out.append('coro finally')

        co = c()
        out.append(caught(co.close))
        out.append(inspect.getcoroutinestate(co))

        co = c()
        out.append(co.send(None))
        out.append(caught(co.close))
        out.append(inspect.getcoroutinestate(co))
        out.append(caught(lambda: co.send(None)))
    return out


def in_yield_from(n):
    # close() of the outer closes the inner first, whose finally runs
    # before the outer's
    out = []
    for i in range(n):
        def inner():
            try:
                yield 1
            finally:
                out.append('inner')

        def outer():
            try:
                yield from inner()
            finally:
                out.append('outer')

        gen = outer()
        next(gen)
        out.append(caught(gen.close))
        out.append(inspect.getgeneratorstate(gen))
    return out


CASES = [
    ('states', [(2,)], {}),
    ('running', [(2,)], {}),
    ('body_answers', [(2,)], {}),
    ('plain_yield', [(2,)], {}),
    ('coroutines', [(2,)], {}),
    ('in_yield_from', [(2,)], {}),
]
