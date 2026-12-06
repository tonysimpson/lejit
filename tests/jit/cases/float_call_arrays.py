# A float a C call returns through an array on the stack, a division's,
# is not put in the frame_obj word's slot (codegen.h:psyco_emit_header),
# where a path compiled later stores NULL. rgb_to_hls is colorsys's.


def rgb_to_hls(r, g, b):
    maxc = max(r, g, b)
    minc = min(r, g, b)
    sumc = maxc + minc
    rangec = maxc - minc
    l = sumc / 2.0
    if minc == maxc:
        return 0.0, l, 0.0
    if l <= 0.5:
        s = rangec / sumc
    else:
        s = rangec / (2.0 - maxc - minc)
    rc = (maxc - r) / rangec
    bc = (maxc - b) / rangec
    return 2.0 + rc - bc, l, s


def frange(start, stop, step):
    while start <= stop:
        yield start
        start += step


def warm():
    for rgb in [(1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (0.0, 0.0, 1.0)]:
        rgb_to_hls(*rgb)


def loops():
    out = []
    for g in frange(0.0, 1.0, 0.2):
        for b in frange(0.0, 1.0, 0.2):
            out.append(rgb_to_hls(0.0, g, b))
    return out


def kept_across_paths(n):
    # each branch first, then the loops, rgb_to_hls inlined in them: a
    # later path through it is compiled from a stub that sets the word
    warm()
    return [loops() for i in range(n)]


CASES = [
    ('kept_across_paths', [(3,)], {}),
]
