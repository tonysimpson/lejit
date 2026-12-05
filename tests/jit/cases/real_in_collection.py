# Making a compact block real allocates its real object, which can start a
# collection; a gc callback run there can make other blocks real, each in
# its own block's place, before the first is done.
import gc

KEEP = []


class N:
    def __init__(s, v):
        s.v = v
        s.w = None


def make(n):
    out = []
    ids = []
    for i in range(n):
        a = N(i)
        a.w = N(-i)
        ids.append(id(a))
        out.append(a)
    KEEP.append(out)
    return [id(a) for a in out] == ids


def made_in_callback(rounds):
    seen = []

    def callback(phase, info):
        if phase == 'start':
            seen.append(make(3))
            del KEEP[:]

    was = gc.get_threshold()
    gc.callbacks.append(callback)
    gc.set_threshold(5)
    try:
        same = [make(20) for r in range(rounds)]
        del KEEP[:]
    finally:
        gc.set_threshold(*was)
        gc.callbacks.remove(callback)
    return all(same), all(seen), len(seen) > 0


CASES = [
    ('made_in_callback', "[(50,)]", {}),
]
