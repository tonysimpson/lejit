# throw() into a generator or coroutine (Python/genclose.c:le_gen_throw,
# le_gen_throw_args): the thrown exception checked and set as CPython's
# _gen_throw does it (a class, an instance, a bad traceback, a value with
# an instance, something not an exception, the count of arguments), and
# the state's answer: not started (raised in the body's frame), paused,
# finished, a finished coroutine. Warnings are recorded, so the (type, exc,
# tb) form's deprecation shows where CPython has it.
import sys, warnings


def caught(f):
    with warnings.catch_warnings(record=True) as w:
        warnings.simplefilter('always')
        try:
            r = ('ok', f())
        except BaseException as e:
            tb = e.__traceback__
            names = []
            while tb is not None:
                names.append(tb.tb_frame.f_code.co_name)
                tb = tb.tb_next
            r = ('exc', type(e).__name__, str(e), names[1:])
    return r + tuple(x.category.__name__ for x in w)


def arguments(n):
    out = []
    for i in range(n):
        def g():
            while True:
                try:
                    yield 1
                except KeyError as e:
                    out.append(('caught', repr(e)))

        gen = g()
        next(gen)
        out.append(caught(lambda: gen.throw(KeyError)))
        out.append(caught(lambda: gen.throw(KeyError('one'))))
        out.append(caught(lambda: gen.throw(KeyError, 'two')))
        out.append(caught(lambda: gen.throw(KeyError, KeyError('three'), None)))
        out.append(caught(lambda: gen.throw(KeyError('x'), 'value')))
        out.append(caught(lambda: gen.throw(KeyError, None, 'not a tb')))
        out.append(caught(lambda: gen.throw(42)))
        out.append(caught(lambda: gen.throw()))
        out.append(caught(lambda: gen.throw(KeyError, None, None, None)))
        gen.close()
    return out


def states(n):
    out = []
    for i in range(n):
        def g():
            yield 1

        new = g()
        out.append(caught(lambda: new.throw(ValueError('new'))))
        out.append(caught(lambda: next(new)))

        done = g()
        list(done)
        out.append(caught(lambda: done.throw(ValueError('done'))))
        out.append(caught(lambda: done.throw(42)))

        async def c():
            return 5

        co = c()
        try:
            co.send(None)
        except StopIteration as e:
            out.append(('returned', e.value))
        out.append(caught(lambda: co.throw(ValueError('coro'))))
        out.append(caught(lambda: co.throw(42)))

        unstarted = c()
        out.append(caught(lambda: unstarted.throw(ValueError('first'))))
    return out


def handled(n):
    # the body catches what is thrown and goes on: throw() gives what it
    # yields next, or StopIteration with what it returns
    out = []
    for i in range(n):
        def g():
            try:
                yield 1
            except ValueError:
                yield 'handled'
            try:
                yield 2
            except ValueError:
                return 'returned'

        gen = g()
        next(gen)
        out.append(caught(lambda: gen.throw(ValueError)))
        out.append(caught(lambda: next(gen)))
        out.append(caught(lambda: gen.throw(ValueError)))
    return out


CASES = [
    ('arguments', [(2,)], {}),
    ('states', [(2,)], {}),
    ('handled', [(2,)], {}),
]
