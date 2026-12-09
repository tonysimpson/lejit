# A case that needs a compiled call, not one inlined into its caller, marks
# the callee @not_inlined. child.py marks them once LeJIT has started
# (lejit._core._not_inlined, a test build's); the plain run and a release
# build call them as written.
FUNCTIONS = []


def not_inlined(f):
    FUNCTIONS.append(f)
    return f


def mark(core):
    mark_one = getattr(core, '_not_inlined', None)
    if mark_one is not None:
        for f in FUNCTIONS:
            mark_one(f)
