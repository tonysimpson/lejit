import subprocess
import sys

import pytest


def test_call(run_compiled):
    def add(a, b):
        return a + b

    def call_add(a):
        return add(a, 5)

    assert run_compiled(call_add, 1, uses=[add]) == 6


def test_call_with_default_argument(run_compiled):
    def add(a, b=10):
        return a + b

    def call_add(a):
        return add(a)

    assert run_compiled(call_add, 1, uses=[add]) == 11


def test_call_with_missing_argument(run_compiled):
    def add(a, b):
        return a + b

    def call_add(a):
        return add(a)

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(call_add, 1, uses=[add])


def test_recursion(run_compiled):
    def fib(n):
        if n < 2:
            return n
        return fib(n - 1) + fib(n - 2)

    assert run_compiled(fib, 15) == 610


def test_call_inner_function(run_compiled):
    def call_inner():
        def add_5(a):
            return a + 5

        return add_5(1)

    assert run_compiled(call_inner) == 6


def test_pass_inner_function(run_compiled):
    def map_inner():
        def add_5(a):
            return a + 5

        return list(map(add_5, [1]))

    assert run_compiled(map_inner) == [6]


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_inner_functions_keep_their_defaults(run_compiled):
    def make_function(x):
        def get_default(a=x):
            return a

        return get_default

    def call_functions(count):
        functions = list(map(make_function, range(count)))
        return [function() for function in functions]

    result = run_compiled(call_functions, 100, uses=[make_function])
    assert result == list(range(100))


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_calls_do_not_leak_arguments(run_compiled):
    def do_nothing(x):
        return None

    def count_leaked_references():
        from sys import getrefcount

        x = object()
        before = getrefcount(x)
        list(map(do_nothing, [x] * 100))
        return getrefcount(x) - before

    assert run_compiled(count_leaked_references, uses=[do_nothing]) == 0


def test_caller_line_during_a_call(run_compiled):
    def line_in_caller():
        from sys import _getframe

        caller = _getframe(1)
        return caller.f_lineno - caller.f_code.co_firstlineno

    def caller():
        return line_in_caller()

    assert run_compiled(caller, uses=[line_in_caller]) == 1


def test_warning_from_the_caller_line(run_compiled):
    def warn_caller():
        import warnings
        from sys import _getframe

        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter("always")
            warnings.warn("from the caller", stacklevel=2)
        return caught[0].lineno - _getframe(1).f_code.co_firstlineno

    def caller():
        return warn_caller()

    assert run_compiled(caller, uses=[warn_caller]) == 1


def recursion_depth(lejit):
    """The deepest call that works with the recursion limit at 100."""
    script = f"""
import sys
{"import lejit" if lejit else ""}

def down(n):
    if n == 0:
        return 0
    return down(n - 1) + 1

sys.setrecursionlimit(100)
n = 1
while True:
    try:
        down(n)
    except RecursionError:
        break
    n = n + 1
print(n, {"lejit.is_compiled(down)" if lejit else "True"})
"""
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.returncode == 0, process.stderr
    return process.stdout


def test_recursion_limit():
    assert recursion_depth(lejit=True) == recursion_depth(lejit=False)


def test_deep_recursion_does_not_crash():
    script = """
import sys
import lejit

def down(n):
    if n == 0:
        return 0
    return down(n - 1) + 1

sys.setrecursionlimit(1000000)
try:
    print(down(200000))
except RecursionError:
    print("RecursionError")
"""
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=60
    )
    assert process.returncode == 0, process.stderr
    assert process.stdout in ("200000\n", "RecursionError\n")


def test_call_with_many_arguments(run_compiled):
    def call_max(a):
        return max(a, a + 1, 3, a + 7, 4, 5, a + 2, 6, 1)

    assert run_compiled(call_max, 1) == 8


def test_call_a_bound_method(run_compiled):
    # a bound method's vectorcall puts self in the slot before the arguments
    class Adder:
        def __init__(self, n):
            self.n = n

        def add(self, a, b):
            return self.n + a + b

    def call_bound(n):
        add = Adder(n).add
        return add(1, 2), add(3, 4)

    assert run_compiled(call_bound, 10, uses=[Adder]) == (13, 17)


def test_arguments_are_not_put_in_a_tuple():
    script = """
import gc
import lejit

marker = []  # tracked, so a tuple holding it is too

def tuple_holding_marker(argument):
    return any(
        type(o) is tuple and any(item is marker for item in o)
        for o in gc.get_objects()
    )

def call(marker):
    return tuple_holding_marker(marker)

for _ in range(2):
    found = call(marker)
assert lejit.is_compiled(call)
assert not found
"""
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.returncode == 0, process.stderr


def test_call_with_keywords(run_compiled):
    def describe(name, size=1, colour="red"):
        return (name, size, colour)

    def call_describe(n):
        return describe("box", colour="blue"), describe(name="cup", size=n)

    expected = (("box", 1, "blue"), ("cup", 3, "red"))
    assert run_compiled(call_describe, 3, uses=[describe]) == expected


def test_call_builtin_with_keywords(run_compiled):
    def sort_and_join(a, b):
        return sorted([a, b, 2], reverse=True), "-".join(["x", "y"])

    assert run_compiled(sort_and_join, 5, 1) == ([5, 2, 1], "x-y")


def test_call_method_with_keywords(run_compiled):
    class Box:
        def __init__(self, size):
            self.size = size

        def grow(self, by=1, times=1):
            return self.size + by * times

    def call_grow(n):
        box = Box(size=n)
        return box.grow(times=3), box.grow(2, times=n)

    assert run_compiled(call_grow, 4, uses=[Box]) == (7, 12)


def test_call_with_unexpected_keyword(run_compiled):
    def takes_one(a):
        return a

    def call_wrongly():
        return takes_one(1, b=2)

    with pytest.raises(RuntimeError, match="unexpected keyword argument 'b'"):
        run_compiled(call_wrongly, uses=[takes_one])


def test_inner_function_with_defaults(run_compiled):
    def make_and_call(x):
        def scale(a, factor=x, *, offset=1):
            return a * factor + offset

        return scale(2), scale(2, 10), scale(2, offset=0)

    assert run_compiled(make_and_call, 3) == (7, 21, 6)


def test_inner_function_attributes(run_compiled):
    def make():
        def inner(a: int, b=5) -> str:
            "Its docstring."
            return a

        return (
            inner.__name__,
            inner.__qualname__,
            inner.__doc__,
            inner.__defaults__,
            inner.__annotations__ == {"a": int, "return": str},
        )

    expected = ("inner", "make.<locals>.inner", "Its docstring.", (5,), True)
    assert run_compiled(make) == expected


def test_each_def_makes_a_new_function(run_compiled):
    def two_functions():
        made = []
        for n in range(2):

            def inner(a=n):
                return a

            made.append(inner)
        return made[0] is made[1], made[0]() + made[1]()

    assert run_compiled(two_functions) == (False, 1)


def test_builtins_called_by_their_meta_versions(run_compiled):
    # len, abs and divmod known while compiling are made by their meta
    # versions, with CPython's results and errors
    def call_builtins():
        found = [len([1, 2]), len("abc"), abs(-3), abs(-2.5), divmod(-7, 2)]
        for bad in (lambda: len(5), lambda: abs("x"), lambda: divmod(1)):
            try:
                bad()
            except TypeError as error:
                found.append(str(error))
        return found

    assert run_compiled(call_builtins) == [
        2,
        3,
        3,
        2.5,
        (-4, 1),
        "object of type 'int' has no len()",
        "bad operand type for abs(): 'str'",
        "divmod expected 2 arguments, got 1",
    ]


def test_len_after_its_class_changes():
    # a class can gain or change __len__ after len() of it is compiled
    script = """
import lejit

class Plain:
    pass

class Items(list):
    pass

def size(obj):
    try:
        return len(obj)
    except TypeError as error:
        return str(error)

for _ in range(2):
    assert size(Plain()) == "object of type 'Plain' has no len()"
    assert size(Items([1, 2])) == 2
assert lejit.is_compiled(size)
Plain.__len__ = lambda self: 7
Items.__len__ = lambda self: 99
assert size(Plain()) == 7
assert size(Items([1, 2])) == 99
"""
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.returncode == 0, process.stderr


def run_script(script):
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.returncode == 0, process.stderr
    return process.stdout


def test_a_direct_call_has_one_site():
    # the call is compiled more than once: in the loop's compiles, and in the
    # branch that compiles the callee on the first call
    script = """
import ctypes
import lejit

site_count = ctypes.PyDLL(lejit.__file__).test_direct_call_site_count
site_count.restype = ctypes.c_ssize_t

def add(a, b):
    return a + b

def call(n):
    total = 0
    for i in range(n):
        total = add(total, i)
    return total

before = site_count()
for _ in range(5):
    call(100)
print(site_count() - before)
"""
    assert run_script(script) == "1\n"


def test_the_ways_out_of_a_direct_call_join():
    # The first call takes the slow way, which compiles add_one, and later
    # calls go into its compiled code. What follows the call is compiled
    # once, for both.
    script = """
import ctypes
import dis
import lejit

versions = ctypes.PyDLL(lejit.__file__).test_merge_point_versions
versions.argtypes = [ctypes.py_object, ctypes.c_int]
versions.restype = ctypes.c_ssize_t

def add_one(a):
    return a + 1

def call(a):
    b = add_one(a)
    return b * 2

for _ in range(5):
    call(1)
assert lejit.is_compiled(call)
instructions = list(dis.get_instructions(call))
after_call = next(
    following.offset
    for instruction, following in zip(instructions, instructions[1:])
    if instruction.opname == "CALL"
)
print(versions(call.__code__, after_call))
"""
    assert run_script(script) == "1\n"


def test_direct_call_after_the_code_changes():
    # a compiled call of a function goes on calling its new code
    script = """
import lejit

def add(a, b):
    return a + b

def times(a, b):
    return a * b

def call(a):
    return add(a, 10)

for _ in range(3):
    assert call(2) == 12
assert lejit.is_compiled(call) and lejit.is_compiled(add)
add.__code__ = times.__code__
assert call(2) == 20
"""
    run_script(script)


def test_direct_call_of_a_function_with_other_globals():
    # functions of one code can have other globals than those its code was
    # compiled for
    script = """
import types
import lejit

SCALE = 2

def scaled(a):
    return a * SCALE

other = types.FunctionType(scaled.__code__, {"SCALE": 100})
function = scaled

def call(a):
    return function(a)

for _ in range(3):
    assert call(3) == 6
assert lejit.is_compiled(call) and lejit.is_compiled(scaled)
function = other
for _ in range(3):
    assert call(3) == 300
"""
    run_script(script)


def test_profiler_turned_on_before_a_direct_call():
    # a running compiled function turns a profiler on, and the profiler sees
    # the function it then calls
    script = """
import sys
import lejit

events = []

def profile(frame, event, arg):
    if frame.f_code is add.__code__:
        events.append(event)

def add(a, b):
    return a + b

def call(a, turn_on):
    if turn_on:
        sys.setprofile(profile)
    return add(a, 1)

for _ in range(3):
    call(1, False)
assert lejit.is_compiled(call) and lejit.is_compiled(add)
call(1, True)
sys.setprofile(None)
print(*events)
"""
    assert run_script(script) == "call return\n"


def test_direct_calls_in_the_traceback():
    script = """
import traceback
import lejit

def inner(a):
    return 1 // a

def outer(a):
    return inner(a) + 1

for _ in range(3):
    outer(1)
assert lejit.is_compiled(outer) and lejit.is_compiled(inner)
try:
    outer(0)
except ZeroDivisionError as error:
    frames = traceback.extract_tb(error.__traceback__)
    print(*[(frame.name, frame.line) for frame in frames[1:]])
"""
    assert run_script(script) == (
        "('outer', 'return inner(a) + 1') ('inner', 'return 1 // a')\n"
    )


def test_a_frame_kept_after_a_direct_call():
    # the frames of inner and middle are in their callers' machine stacks:
    # their frame objects keep copies, which later calls don't overwrite
    script = """
import sys
import lejit

kept = []

def inner(a):
    b = a * 2
    kept.append(sys._getframe())
    return b

def middle(a):
    return inner(a) + 1

def outer(a):
    return middle(a) + middle(a + 1)

for _ in range(3):
    outer(1)
assert lejit.is_compiled(outer) and lejit.is_compiled(middle)
kept.clear()
outer(5)
outer(100)
frame = kept[0]
print(frame.f_locals, frame.f_back.f_code.co_name, frame.f_back.f_locals,
      frame.f_back.f_back.f_code.co_name)
"""
    assert run_script(script) == ("{'a': 5, 'b': 10} middle {'a': 5} outer\n")


def test_a_kept_frame_shows_the_locals_at_its_return():
    # each frame changes a local after its frame object is made: the frame
    # keeps the value it had when it returned, called directly or not. A
    # traceback gives only its own frame a frame object.
    script = """
import lejit

kept = []

def inner(a):
    try:
        1 / 0
    except ZeroDivisionError as error:
        kept.append(error.__traceback__.tb_frame)
    a = a + 100
    return a

def outer(a):
    return inner(a)

for _ in range(3):
    outer(1)
    inner(1)
assert lejit.is_compiled(outer) and lejit.is_compiled(inner)
kept.clear()
outer(5)
inner(7)
print([frame.f_locals for frame in kept])
"""
    assert run_script(script) == "[{'a': 105}, {'a': 107}]\n"


def test_function_called_while_it_is_compiled():
    # Compiling can run Python code, here a key's __eq__ when the compiler
    # looks a global up. That code calls the function being compiled, so
    # it must not be compiled a second time inside the first.
    script = """
import lejit

inner_calls = []
armed = False

class SameHashAsG:
    def __hash__(self):
        return hash("g")

    def __eq__(self, other):
        global armed
        if armed:
            armed = False
            inner_calls.append(f(1))
        return False

globals()[SameHashAsG()] = None

def g(a):
    return a + 1

def f(a):
    return g(a)

armed = True
print(f(10), inner_calls, lejit.is_compiled(f))
"""
    assert run_script(script) == "11 [2] True\n"


def test_direct_call_of_a_generator_function():
    # calling it makes a generator, and runs none of its code yet
    script = """
import lejit

def numbers(a):
    yield a
    yield a + 1

def call(a):
    return numbers(a)

for _ in range(3):
    made = call(1)
assert lejit.is_compiled(call)
print(type(made).__name__, list(made))
"""
    assert run_script(script) == "generator [1, 2]\n"
