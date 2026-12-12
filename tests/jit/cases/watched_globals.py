# Where dicts have watchers, a cached global or builtin load runs no guard:
# LeJIT's dict watcher turns its spot in the code into a jump when the
# name changes in globals or builtins, or the dict is cleared, refilled or
# freed (pycompiler.c:load_cached). Every way the name can change under
# compiled code, running or paused, must give CPython's result.
import builtins
import types

G = 1
COUNT = 0
S = 'same'
A = object()
B = object()
FLAG = A


def _rebind(v):
    global G
    G = v


def _rebind_slow(v):
    # big enough that it isn't inlined
    global G
    t = 0
    for i in range(3):
        try:
            t += len(str(i)) * 2 + abs(-i)
        except ValueError:
            t -= 1
    G = v
    return t


def running_loop(n):
    # the loop reads G while a callee rebinds it half way
    out = []
    for i in range(n):
        out.append(G)
        if i == n // 2:
            _rebind(i)
    _rebind(1)
    return out


def paused_in_call(n):
    # G read before and after a call, not inlined, that rebinds it
    out = []
    for i in range(n):
        a = G
        _rebind_slow(i)
        out.append((a, G))
    _rebind(1)
    return out


def inlined_rebind(n):
    out = []
    for i in range(n):
        a = G
        _rebind(i * 10)
        out.append((a, G))
    _rebind(1)
    return out


def _gen(n):
    for i in range(n):
        yield G + len('ab')


def in_generator(n):
    # the generator's body is paused while its globals and builtins change
    out = []
    try:
        for i, v in enumerate(_gen(n)):
            out.append(v)
            if i == 1:
                _rebind(50)
            elif i == 3:
                builtins.len = lambda s: 100
            elif i == 5:
                globals()['len'] = lambda s: 1000
            elif i == 7:
                del globals()['len']
    finally:
        builtins.len = _len
        globals().pop('len', None)
        _rebind(1)
    return out


_len = len


def _use_len(s):
    return len(s)


def builtin_rebound(n):
    # a builtin replaced in builtins, then shadowed and unshadowed in globals
    out = []
    try:
        for i in range(n):
            out.append(_use_len('abc'))
            if i == 2:
                builtins.len = lambda s: -1
            elif i == 4:
                globals()['len'] = lambda s: -2
            elif i == 6:
                del globals()['len']
            elif i == 8:
                builtins.len = _len
    finally:
        builtins.len = _len
        globals().pop('len', None)
    return out


def _read_g():
    return G


def deleted(n):
    # G deleted and defined again under compiled code
    global G
    out = []
    for i in range(n):
        try:
            out.append(_read_g())
        except NameError as e:
            out.append(str(e))
        if i == 2:
            del G
        elif i == 4:
            G = 'back'
    G = 1
    return out


SRC = '''
def f():
    return K + len('ab')
'''


def _module():
    m = types.ModuleType('watched_globals_mod')
    m.__dict__['K'] = 5
    exec(SRC, m.__dict__)
    return m


MOD = _module()
MOD_F = MOD.f


def cleared(n):
    # the module's dict cleared, then refilled from another dict
    d = MOD.__dict__
    d.update({'K': 5, 'f': MOD_F})
    out = []
    for i in range(n):
        try:
            out.append(MOD_F())
        except NameError as e:
            out.append(str(e))
        if i == 2:
            d.clear()
        elif i == 4:
            d.update({'K': 7, 'f': MOD_F})
    return out


def reused_addresses():
    # globals dicts that die; new ones often reuse the address, holding the
    # same value or another
    code = compile(SRC, 'src', 'exec').co_consts[0]
    out = []
    for k in range(30):
        d = {'K': k % 3, '__builtins__': builtins}
        out.append(types.FunctionType(code, d)())
        del d
    return out


def _tick():
    global COUNT
    COUNT += 1


def _count():
    return COUNT


def counter(n):
    # a global changed on every pass, read by an inlined callee
    global COUNT
    COUNT = 0
    t = 0
    for i in range(n):
        _tick()
        t += _count()
    return t


def _flip():
    global FLAG
    FLAG = B if FLAG is A else A


def _flag():
    return FLAG is A


def toggled(n):
    # a global that alternates between two objects every pass
    global FLAG
    FLAG = A
    out = []
    for i in range(n):
        _flip()
        out.append(_flag())
    return out


def _same():
    global S
    S = S


def _s():
    return S


def rebound_same(n):
    # a global bound again to the object it holds, every pass
    out = []
    for i in range(n):
        _same()
        out.append(_s())
    return out


CASES = [
    ('running_loop', [(10,), (11,)], {}),
    ('paused_in_call', [(6,), (7,)], {}),
    ('inlined_rebind', [(6,), (7,)], {}),
    ('in_generator', [(10,), (10,)], {}),
    ('builtin_rebound', [(10,), (10,)], {}),
    ('deleted', [(7,), (7,)], {}),
    ('cleared', [(7,), (7,)], {}),
    ('reused_addresses', [()], {'compiles_each_call': 'calls exec'}),
    ('counter', [(50,), (60,)], {}),
    ('toggled', [(50,), (51,)], {}),
    ('rebound_same', [(50,), (51,)], {}),
]
