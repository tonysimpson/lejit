# A generator held compact by the compiled frame that steps it is seen
# running while it runs, by whatever reaches it: a read through its
# holder's frame (a proxy's attribute read, inspect's state), its own
# frame, and a step of it, which raises "generator already executing",
# whether it was reached through an object holding it or made real
# during the step by a frame read. Yields at more than one site keep
# their order. Each with the holder's yield from, for loop and a step
# inlined in it.
import dis
import inspect
import sys


class Box:
    pass


def state_of(g):
    return (g.gi_running, inspect.getgeneratorstate(g),
            g.gi_frame is not None and g.gi_frame.f_code.co_name)


def seen_by_holder(k, at, out):
    for i in range(k):
        if i == at:
            # the holder's local, read through its frame
            yield state_of(sys._getframe(out).f_locals['it'])
        yield i


def deeper(out):
    return state_of(sys._getframe(out + 2).f_locals['it'])


def seen_deeper(k, at, out):
    for i in range(k):
        if i == at:
            # from a call the generator makes
            yield deeper(out)
        yield i


def made_real_then_stepped(k, at, out):
    for i in range(k):
        if i == at:
            it = sys._getframe(out).f_locals['it']
            hash(it)  # any use but a read makes it real
            try:
                next(it)
                yield 'no error'
            except ValueError as e:
                yield str(e)
        yield i


def holder_yield_from(make, k, at):
    it = make(k, at, 1)
    yield from it
    yield 'end'


def holder_for(make, k, at):
    it = make(k, at, 1)
    for x in it:
        yield x
    yield 'end'


def step(it):
    return next(it, 'done')


def holder_inlined(make, k, at, out=1):
    # step is inlined: out=1 reads its locals, out=2 the holder's
    it = make(k, at, out)
    while True:
        x = step(it)
        if x == 'done':
            break
        yield x
    yield 'end'


def run(make, n):
    out = []
    for k in range(n):
        for holder in (holder_yield_from, holder_for, holder_inlined):
            out.append(list(holder(make, k, k // 2)))
        out.append(list(holder_inlined(make, k, k // 2, 2)))
    return out


def state_seen(n):
    return run(seen_by_holder, n)


def state_seen_deeper(n):
    return run(seen_deeper, n)


def reentered_made_real(n):
    return run(made_real_then_stepped, n)


def boxed(b, k):
    for i in range(k):
        if i == k // 2:
            try:
                next(b.g)
                yield 'no error'
            except ValueError as e:
                yield str(e)
        yield i


def listed(b, k):
    for i in range(k):
        if i == k // 2:
            try:
                next(b[0])
                yield 'no error'
            except ValueError as e:
                yield str(e)
        yield i


def through_box(b, k):
    yield from boxed(b, k)


def reentered_through_box(n):
    out = []
    for k in range(1, n + 1):
        b = Box()
        g = boxed(b, k)
        b.g = g
        out.append(list(g))
        b = Box()
        g = through_box(b, k)
        b.g = g
        out.append(list(g))
    return out


def through_list(b, k):
    yield from listed(b, k)


def reentered_through_list(n):
    out = []
    for k in range(1, n + 1):
        b = [None]
        g = through_list(b, k)
        b[0] = g
        out.append(list(g))
    return out


def sent_in(k):
    got = yield 'started'
    for i in range(k):
        try:
            next(got)
            yield 'no error'
        except ValueError as e:
            yield str(e)


def sent_itself(n):
    out = []
    for k in range(n):
        g = sent_in(k)
        out.append(next(g))
        out.append(g.send(g) if k else None)
    return out


def two_sites(k):
    for i in range(k):
        yield i
        if i % 3 == 0:
            yield -i


def chain(depth, k):
    if depth == 0:
        yield from two_sites(k)
    else:
        yield depth
        yield from chain(depth - 1, k)
        yield -depth


def yield_sites(n):
    return [list(chain(d, k)) for d in range(4) for k in range(n)]


# where a generator's frame is made by RETURN_GENERATOR, a compact
# generator sent itself crashes
SENT_WHY = 'a compact generator sent itself crashes as its step makes it real'
SENT_ITSELF = ({'xfail': SENT_WHY} if 'RETURN_GENERATOR' in dis.opmap
               else {})

CASES = [
    ('state_seen', [(3,), (8,)], {}),
    ('state_seen_deeper', [(3,), (8,)], {}),
    ('reentered_made_real', [(3,), (8,)], {}),
    ('reentered_through_box', [(3,), (8,)], {}),
    ('reentered_through_list', [(3,), (8,)], {}),
    ('yield_sites', [(3,), (10,)], {}),
    ('sent_itself', [(3,)], SENT_ITSELF),
]
