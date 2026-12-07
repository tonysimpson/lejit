# gc.get_referents of a running compiled frame, with a collection started
# inside the call by every allocation: up to 3.10 the frame is read
# through a stand-in for its words, which the collection visits through
# the arguments it was given. Frames of several sizes put the stand-in in
# several of the allocator's size classes.
import gc
import sys


def _seen(marker):
    return any(r is marker for r in gc.get_referents(sys._getframe(1)))


def _with_locals(count):
    names = ['v%d' % i for i in range(count)]
    src = 'def f(marker, n):\n'
    for name in names:
        src += '    %s = n\n' % name
    src += '    t = 0\n'
    src += '    for i in range(n):\n'
    src += '        t += _seen(marker)\n'
    src += '    return t%s\n' % ''.join(' + %s' % name for name in names)
    space = {'_seen': _seen}
    exec(src, space)
    return space['f']


FUNCTIONS = [_with_locals(count) for count in range(12)]


def collecting(n):
    was = gc.get_threshold()
    gc.set_threshold(1)
    try:
        return [f([n], n) for f in FUNCTIONS]
    finally:
        gc.set_threshold(*was)


CASES = [
    ('collecting', [(60,)], {}),
]
