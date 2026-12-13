# A function compiled code made, called by code of other globals that it
# was passed to: a builtin's standin given a key, or a function of another
# module. The callee reads its own globals and builtins, which may change
# between calls, and many functions of different globals reach one site.

K = 1

HELPER = {}
exec('def apply_all(f, it):\n'
     '    t = 0\n'
     '    for x in it:\n'
     '        t += f(x)\n'
     '    return t\n', HELPER)
apply_all = HELPER['apply_all']


def pairs(n):
    i = 0
    while i < n:
        yield i
        yield -i
        i += 1


def max_key(n):
    """a key given by name to max's standin"""
    a = 0
    for i in range(n):
        a += max(pairs(3), key=lambda v: -v + K, default=0)
    return a


def applied(n):
    """passed by position to a function of other globals, reading this
    module's globals and a builtin"""
    global K
    out = []
    for i in range(n):
        out.append(apply_all(lambda v: abs(v) * K + i, pairs(2)))
        K = i
    K = 1
    return out


def shadowed(n):
    """a builtin shadowed by a module global between calls"""
    global abs
    out = []
    for i in range(n):
        out.append(apply_all(lambda v: abs(v), pairs(2)))
        if i == n // 2:
            abs = lambda v: 100
    del abs
    return out


MAKERS = []
for j in range(12):
    g = {'J': j}
    exec('def make():\n    return lambda v: v * J\n', g)
    MAKERS.append(g['make'])


def many_globals(n):
    """functions of many globals at one call site"""
    out = []
    for i in range(n):
        for make in MAKERS:
            out.append(apply_all(make(), pairs(2)))
    return out


CASES = [
    ('max_key', "[(5,)]", {}),
    ('applied', "[(6,)]", {}),
    ('shadowed', "[(6,)]", {}),
    ('many_globals', "[(2,)]", {}),
]
