# A generator not started yet whose frame object was asked for (gi_frame)
# keeps that frame object for its body (Python/frames.c:
# le_gen_unstarted_frame), and the frame object holds the call's
# arguments: a cycle through an argument back to the generator is found
# and freed by the collector, as CPython frees it.
import gc, weakref


class Box:
    pass


def gen(box, n):
    yield box
    yield n


def cycle(n):
    out = []
    for i in range(n):
        box = Box()
        g = gen(box, i)
        box.g = g
        f = g.gi_frame
        out.append((f.f_code.co_name, f.f_locals['n']))
        del f
        watch = weakref.ref(box)
        del box, g
        gc.collect()
        out.append(watch() is None)
    return out


def cycle_started_after(n):
    # the frame object asked for unstarted, then the body started: the
    # body takes it over, and the cycle is freed all the same
    out = []
    for i in range(n):
        box = Box()
        g = gen(box, i)
        box.g = g
        f = g.gi_frame
        out.append(next(g) is box)
        out.append(f.f_locals['n'])
        del f
        watch = weakref.ref(box)
        del box, g
        gc.collect()
        out.append(watch() is None)
    return out


HANDED_OFF_WHY = ('its frame goes to ceval as a generator it holds is made '
                  'real, and the collections it makes free its compiled code')

CASES = [
    ('cycle', [(3,)], {'freed': HANDED_OFF_WHY}),
    ('cycle_started_after', [(3,)], {'freed': HANDED_OFF_WHY}),
]
