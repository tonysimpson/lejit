# A function that its module doesn't name (made by exec(), or a lambda in
# module code) and that compiled code promoted dies once rebinding the
# name that held it drops the last reference, as plainly: what the code
# compiled for it holds is held by a group of its own (codemanager.h,
# le_group_t), and the call site doesn't promote its code, which its
# compiled code's globals would keep it alive through.
import gc
import weakref

SOURCE = '''
def f%d(n):
    t = 0
    for i in range(n):
        t += i * %d
    return t
'''


def made(k):
    ns = {}
    exec(SOURCE % (k, k), ns)
    return ns['f%d' % k]


def module_lambda(k):
    ns = {}
    exec('g = lambda n: n * %d' % k, ns)
    return ns['g']


def calls(n, make):
    refs = []
    t = 0
    for k in range(n):
        f = make(k)
        t += f(10)
        refs.append(weakref.ref(f))
    del f
    return t, refs


def die_after_rebinding(make):
    t, refs = calls(20, make)
    gc.collect()
    return t, sum(r() is not None for r in refs)


def exec_functions_die():
    return die_after_rebinding(made)


def lambdas_die():
    return die_after_rebinding(module_lambda)


def die_while_running(n):
    # each round rebinds f: only the one it holds is alive at each collect
    refs = []
    alive = []
    for k in range(n):
        f = made(k)
        f(10)
        refs.append(weakref.ref(f))
        gc.collect()
        alive.append(sum(r() is not None for r in refs))
    return alive


NEW_EACH_CALL = {'compiles_each_call': 'it makes new functions on every call',
                 'objects': 'compiling the new functions allocates',
                 'warmup': (20, 'the call sites, and those in the code '
                                'compiled for each function, specialise '
                                'until they go megamorphic')}
CASES = [
    ('exec_functions_die', [()],
     NEW_EACH_CALL),
    ('lambdas_die', [()],
     NEW_EACH_CALL),
    ('die_while_running', [(20,)],
     NEW_EACH_CALL),
]
