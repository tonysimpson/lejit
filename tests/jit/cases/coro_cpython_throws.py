# A coroutine the interpreter runs (one with except*, which LeJIT doesn't
# compile, where the language has it) awaiting a compiled one, itself
# paused awaiting another, under coroutine origin tracking so each is a
# real object. A throw into the outer is passed down the chain by CPython
# itself, which then steps the middle one with the innermost's outcome:
# raised, or returned after catching the throw.
import sys


class Pause:
    def __await__(self):
        yield self


class Thrown(Exception):
    pass


class Ended(Exception):
    pass


async def raises():
    try:
        await Pause()
    except Thrown:
        pass
    raise Ended('end')


async def returns():
    try:
        await Pause()
    except Thrown:
        return 'caught inside'


async def middle(inner):
    return await inner()


try:
    exec('async def outer(inner):\n'
         '    r = "none"\n'
         '    try:\n'
         '        r = await middle(inner)\n'
         '    except* Ended:\n'
         '        r = "caught"\n'
         '    return r\n')
except SyntaxError:
    exec('async def outer(inner):\n'
         '    r = "none"\n'
         '    try:\n'
         '        r = await middle(inner)\n'
         '    except Ended:\n'
         '        r = "caught"\n'
         '    return r\n')


def drive(c):
    c.send(None)
    try:
        c.throw(Thrown())
    except StopIteration as e:
        return 'returned', e.value
    except BaseException as e:
        return type(e).__name__, str(e)
    return 'yielded'


def thrown_down(n):
    old = sys.get_coroutine_origin_tracking_depth()
    sys.set_coroutine_origin_tracking_depth(1)
    try:
        return [(drive(outer(raises)), drive(outer(returns)))
                for _ in range(n)]
    finally:
        sys.set_coroutine_origin_tracking_depth(old)


CASES = [
    ('thrown_down', [(1,), (20,)], {}),
]
