# The pool generators' tiny stacks come from (generators.c): under LeJIT a
# checked build's test hook hands out stacks of several sizes, lists them,
# gives them back and hands them out again; plain, there is nothing to
# check.
import sys


def pool(n):
    lejit = sys.modules.get('lejit')
    ok = 0
    for i in range(n):
        if lejit is not None and lejit._started:
            lejit._core._gen_stacks_check()
        ok += 1
    return ok


CASES = [
    ('pool', [(3,)], {'checked': 'the pool check is a checked build hook'}),
]
