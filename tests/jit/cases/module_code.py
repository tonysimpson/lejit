# Module code, run by exec with its globals as its locals mapping, as an
# import runs it: compiled, its names loaded and stored as globals
# (eval_hook.c:le_code_to_run). Each case runs one module's code in the same
# dict every call, emptied first, so that the compiled code is entered
# again (it is compiled for one globals dict). Class bodies, exec with
# locals of their own, and a dict subclass as globals stay interpreted.
import builtins
import ctypes
import sys
import types

run = exec   # called by another name: exec named in a case would keep the
             # case itself interpreted, which doesn't matter, but this way
             # every call goes through the same compiled caller

# a module for `from m import *`: one with __all__, one without
star_all = types.ModuleType('le_star_all')
star_all.__all__ = ['alpha', 'beta']
star_all.alpha, star_all.beta, star_all.gamma = 1, 2, 3
sys.modules['le_star_all'] = star_all
star_dict = types.ModuleType('le_star_dict')
star_dict.one, star_dict._hidden, star_dict.two = 1, 2, 3
sys.modules['le_star_dict'] = star_dict
star_bad = types.ModuleType('le_star_bad')
star_bad.__all__ = ['ok', 3]
star_bad.ok = 1
sys.modules['le_star_bad'] = star_bad
sys.modules['le_star_none'] = 7  # no __all__ and no __dict__

# another module that writes the module's dict while its loop runs
poker = types.ModuleType('le_poker')
exec('''
def poke(ns, i):
    ns['step'] = ns.get('step', 0) + i
    if i == 5:
        ns['late'] = 'defined by another module'
''', poker.__dict__)
sys.modules['le_poker'] = poker

# a class module code changes while it runs, handing it off to ceval
handed = types.ModuleType('le_handed')
exec('''
class Changed:
    def one(self):
        return 1
    def two(self):
        return 2
    m = one
''', handed.__dict__)
sys.modules['le_handed'] = handed

G = {}


def module(name, src):
    """a case function running src as module code in G"""
    code = compile(src, '<%s>' % name, 'exec')

    def case():
        G.clear()
        G['__builtins__'] = builtins
        G['__name__'] = name
        try:
            run(code, G)
        except Exception as e:
            return 'raised %s: %s' % (type(e).__name__, e)
        return G.get('result')
    case.__name__ = name
    case.compiled_code = code
    globals()[name] = case


module('numeric_loop', '''
total = 0
for i in range(1000):
    total += i * i % 7
result = total, i
''')

module('string_loop', '''
words = ('alpha beta gamma delta ' * 20).split()
counts = {}
for w in words:
    u = w.upper()
    counts[u] = counts.get(u, 0) + len(u)
out = []
for w in words:
    if w.startswith('a'):
        out.append(w[::-1])
result = sorted(counts.items()), out[:3]
''')

module('functions_called_in_a_loop', '''
def f(x):
    return x * 2 + 1
class P:
    def __init__(self, x):
        self.x = x
    def get(self):
        return self.x + offset
offset = 10
acc = 0
for i in range(200):
    acc += f(i)
    acc += P(i).get()
    if i == 100:
        offset = -1
result = acc
''')

module('star_import_all', '''
from le_star_all import *
result = alpha + beta, 'gamma' in globals()
''')

module('star_import_dict', '''
from le_star_dict import *
result = one + two, '_hidden' in globals()
''')

module('star_import_math', '''
from math import *
total = 0.0
for i in range(50):
    total += sqrt(i) + floor(i / 3)
result = total
''')

module('star_import_not_str', '''
from le_star_bad import *
''')

module('star_import_no_dict', '''
from le_star_none import *
''')

module('annotations', '''
x: int = 1
y: 'str'
if x:
    z: bytes = b''
for i in range(3):
    x += i
result = x, sorted(k for k in globals() if 'annot' in k)
''')

module('annotations_kept', '''
__annotations__ = {'kept': 1}
z: float = 2.0
result = sorted(globals().get('__annotations__', {}))
''')

# an annotation is recorded in __conditional_annotations__ (3.14+), which
# the module may rebind to something not a set
module('annotations_rebound', '''
__conditional_annotations__ = {}
x: int
result = 'recorded'
''')

# an import the module names in __lazy_modules__ is lazy (3.15+): a proxy
# until the name is used
module('lazy_modules', '''
__lazy_modules__ = ['colorsys']
import colorsys
import sys
result = type(globals()['colorsys']).__name__, 'colorsys' in sys.modules
''')

module('del_of_a_global', '''
a = 1
b = 2
del a
for i in range(3):
    b += i
del i
result = 'a' in globals(), 'i' in globals(), b
''')

module('del_of_a_missing_name', '''
del never_bound
''')

module('missing_name', '''
x = 1
result = x + not_defined_anywhere
''')

module('comprehensions', '''
squares = [i * i % 7 for i in range(500)]
pairs = {k: v for k, v in zip('abc', range(3))}
total = sum(x for x in squares if x)
result = len(squares), pairs, total, sum(squares)
''')

module('dict_written_by_another_module', '''
import le_poker
step = 0
seen = []
for i in range(10):
    le_poker.poke(globals(), i)
    seen.append(step)
result = seen, late
''')

module('globals_writes', '''
g = globals()
for i in range(5):
    g['made_%d' % i] = i
    if i == 2:
        g['i'] = 100
total = made_0 + made_4
result = total, i
''')

module('global_written_by_a_function', '''
count = 0
def bump():
    global count
    count += 3
for i in range(10):
    bump()
    count += 1
result = count
''')

module('builtins_replaced_and_changed', '''
import builtins
__builtins__ = {'len': lambda o: -1}
first = len('abc')
real_len = builtins.len
builtins.len = lambda o: 42
try:
    second = len('abc')
finally:
    builtins.len = real_len
result = first, second, len('abcd')
''')

module('name_shadows_a_builtin', '''
seen = []
for i in range(4):
    seen.append(len('ab'))
    if i == 1:
        len = lambda o: 'mine'
del len
seen.append(len('abc'))
result = seen
''')

module('import_sees_its_locals', '''
import builtins
seen = []
real = builtins.__import__
def hook(name, globals=None, locals=None, fromlist=(), level=0):
    seen.append(locals is globals and locals is not None)
    return real(name, globals, locals, fromlist, level)
builtins.__import__ = hook
try:
    import sys
    from sys import maxsize
finally:
    builtins.__import__ = real
result = seen, maxsize > 0
''')

module('traceback_lines', '''
import sys
lines = []
for i in range(3):
    try:
        1 / (i - 1)
    except ZeroDivisionError:
        lines.append(sys.exc_info()[2].tb_lineno)
result = lines
''')

module('locals_named', '''
x = 1
result = sorted(k for k in locals() if not k.startswith('__'))
''')

# a display whose keys are tuples of names loaded each time, as
# sympy.polys.rootisolation's tables: each item's type is found once, before
# the dict is made, not by starting the display again for each key
module('tuple_key_display', '''
A = 'A'
B = 'B'
d = {''' + ', '.join('(A, B, %d): %d' % (i, i) for i in range(12)) + '''}
e = {''' + ', '.join('(A, %d): B' % i for i in range(12)) + '''}
result = sorted(d.items()), sorted(e.items())
''')

# the same code run with locals of its own, as exec and class bodies do:
# its names are the locals mapping's
SEPARATE = compile('''
x = 5
for i in range(3):
    x += i
result = x, 'x' in globals()
''', '<separate>', 'exec')


def separate_locals():
    G.clear()
    G['__builtins__'] = builtins
    ns = {}
    run(SEPARATE, G, ns)
    return ns['result'], sorted(ns)


separate_locals.compiled_code = SEPARATE


class Recording(dict):
    """a globals dict that sees its stores"""
    def __setitem__(self, k, v):
        dict.__setitem__(self, k, v if k != 'x' else v * 10)


SUBCLASSED = compile('''
x = 1
result = x
''', '<subclassed>', 'exec')


def dict_subclass_globals():
    ns = Recording(__builtins__=builtins)
    run(SUBCLASSED, ns)
    return ns['result']


dict_subclass_globals.compiled_code = SUBCLASSED

SHARED = compile('''
y = 2
for i in range(4):
    y = y * 2
result = y
''', '<shared>', 'exec')


def same_code_both_ways():
    G.clear()
    G['__builtins__'] = builtins
    run(SHARED, G)
    first = G['result']
    ns = {}
    run(SHARED, G, ns)
    return first, ns['result'], G['result'], sorted(ns)


same_code_both_ways.compiled_code = SHARED


# Module code that rebinds names and runs a loop in a function inlined into
# it: the module code's own stores make it load those names at run time,
# but the inlined functions keep the module's class and function as
# constants, so the loop's instances stay virtual: it allocates less than
# once a pass (testing.c:le_allocs_begin, counted at one warm call site;
# the counter's own call may allocate). Each run rebinds the same objects,
# so no guard fails.
ALLOCS = []


def _allocs_counter():
    lejit = sys.modules.get('lejit')
    if lejit is None or not lejit._started or \
            not hasattr(lejit._core, '_stats'):
        return (lambda: None), (lambda: 0)
    if not ALLOCS:
        core = ctypes.PyDLL(lejit._core.__file__)
        core.le_allocs_end.restype = ctypes.c_long
        ALLOCS[:] = core.le_allocs_begin, core.le_allocs_end
    return ALLOCS


INLINED_LOOP = compile('''
Rect = Rect
area = area
for j in range(20):
    allocs_begin()
    total = loop(50)
    made = allocs_end()
result = total, made < 25
''', '<inlined_loop>', 'exec')

# a module that names its class and functions, so they aren't taken for
# short-lived ones (codemanager.c:looks_short_lived)
own = types.ModuleType('le_inlined_names')
sys.modules['le_inlined_names'] = own
OWN = own.__dict__
OWN['__builtins__'] = builtins
exec('''
class Rect:
    def __init__(self, w, h):
        self.w = w
        self.h = h
def area(s):
    return s.w * s.h
def make(i):
    return area(Rect(i, 2))
def loop(n):
    total = 0
    for i in range(n):
        total = (total + make(i)) & 127
    return total
''', OWN)


def inlined_functions_keep_module_names():
    OWN['allocs_begin'], OWN['allocs_end'] = _allocs_counter()
    run(INLINED_LOOP, OWN)
    return OWN['result']


inlined_functions_keep_module_names.compiled_code = INLINED_LOOP



# One module's code run again in a new module dict, as runpy or a reload
# runs it: each dict gets code compiled for it, its names constants there
# (eval_hook.c:le_code_to_run), so each run's loop keeps its instances
# virtual, not only the first's.
FRESH = compile('''
class Rect:
    def __init__(self, w, h):
        self.w = w
        self.h = h
def area(s):
    return s.w * s.h
def loop(n):
    total = 0
    for i in range(n):
        total = (total + area(Rect(i, 2))) & 127
    return total
for j in range(20):
    allocs_begin()
    total = loop(50)
    made = allocs_end()
result = total, made < 25
''', '<fresh_dicts>', 'exec')


def fresh_dicts():
    results = []
    for k in range(3):
        m = types.ModuleType('le_fresh_dicts')
        sys.modules['le_fresh_dicts'] = m
        d = m.__dict__
        d['__builtins__'] = builtins
        d['allocs_begin'], d['allocs_end'] = _allocs_counter()
        run(FRESH, d)
        results.append(d['result'])
    del sys.modules['le_fresh_dicts']
    return results


fresh_dicts.compiled_code = FRESH


def _feature(name):
    try:
        import lejit._core
    except ImportError:
        return False
    return bool(dict(lejit._core._build['features']).get(name))

# the same names bound by module code, read by functions of another module
# (this one's) inlined into it
class Rect:
    def __init__(self, w, h):
        self.w = w
        self.h = h


def area(s):
    return s.w * s.h


def make(i):
    return area(Rect(i, 2))


def loop(n):
    total = 0
    for i in range(n):
        total = (total + make(i)) & 127
    return total


OTHER = {'__builtins__': builtins, 'Rect': Rect, 'area': area, 'loop': loop}


def another_module_keeps_its_names():
    OTHER['allocs_begin'], OTHER['allocs_end'] = _allocs_counter()
    run(INLINED_LOOP, OTHER)
    return OTHER['result']


another_module_keeps_its_names.compiled_code = INLINED_LOOP

# handed off while its code holds the frame object of a traceback entry:
# ceval goes on in that object, storing its names in the same dict
module('stores_after_handoff', '''
import sys
from le_handed import Changed
o = Changed()
try:
    raise ValueError(1)
except ValueError:
    tb = sys.exc_info()[2]
before = o.m()
Changed.m = Changed.two
after = o.m()
Changed.m = Changed.one
class Made:
    x = after
f = tb.tb_frame
del tb
result = (before, after, Made.x, f.f_locals is globals(),
          f.f_globals is globals(), f.f_locals.get('after'))
del f
''')


CASES = [
    ('numeric_loop', [()], {}),
    ('string_loop', [()], {}),
    ('functions_called_in_a_loop', [()],
     {'warmup': (40, 'each run makes a new class, and its call sites go on '
                     'specialising for some rounds')}),
    ('star_import_all', [()], {}),
    ('star_import_dict', [()], {}),
    ('star_import_math', [()], {}),
    ('star_import_not_str', [()], {}),
    ('star_import_no_dict', [()], {}),
    ('annotations', [()], {}),
    ('annotations_kept', [()], {}),
    ('annotations_rebound', [()], {}),
    ('lazy_modules', [()], {}),
    ('del_of_a_global', [()], {}),
    ('del_of_a_missing_name', [()], {}),
    ('missing_name', [()], {}),
    ('comprehensions', [()], {}),
    ('dict_written_by_another_module', [()], {}),
    ('globals_writes', [()], {}),
    ('global_written_by_a_function', [()], {}),
    ('builtins_replaced_and_changed', [()], {}),
    ('name_shadows_a_builtin', [()], {}),
    ('import_sees_its_locals', [()], {}),
    ('traceback_lines', [()], {}),
    ('tuple_key_display', [()], {}),
    ('locals_named', [()],
     {'interpreted': 'names locals(), which inside a comprehension shows '
                     'the frame\'s own locals on 3.12+'}),
    ('separate_locals', [()],
     {'interpreted': 'its names are a locals mapping of their own'}),
    ('dict_subclass_globals', [()],
     {'interpreted': 'a dict subclass\'s __setitem__ sees the stores'}),
    ('same_code_both_ways', [()],
     {}),
    ('inlined_functions_keep_module_names', [()] * 3, {}),
    ('another_module_keeps_its_names', [()] * 3, {}),
    ('stores_after_handoff', [()] * 3, {}),
    ('fresh_dicts', [()] * 2,
     dict({'compiles_each_call': 'each run of the module code is in a new '
                                 'dict'},
          **({} if _feature('LE_HAS_DICT_WATCHERS') else
             {'xfail': 'a dict\'s freeing isn\'t seen, so code is '
                       'compiled for one module\'s dict only'}))),
]
