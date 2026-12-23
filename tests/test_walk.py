"""The walk finds the compiled calls running on this thread (src/x64/iwalk.c),
innermost first, from where compiled code last called into C."""

import subprocess
import sys

import pytest

SCRIPT = """
import ctypes
import lejit

compiled_codes = ctypes.PyDLL(lejit.__file__).test_compiled_codes
compiled_codes.restype = ctypes.py_object

{test}

for _ in range(3):  # later calls run compiled
    found = run()
print([code.co_name for code in found])
"""


def walked(test):
    command = [sys.executable, "-c", SCRIPT.format(test=test)]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    return process.stdout


def test_nested_calls():
    assert walked("""
def inner():
    return compiled_codes()

def run():
    return inner()
""") == "['inner', 'run']\n"


def test_through_c_that_calls_back():
    assert walked("""
def key(item):
    seen.append(compiled_codes())
    return item

def run():
    sorted([2, 1], key=key)
    return seen[-1]

seen = []
""") == "['key', 'run']\n"


def test_in_a_del_run_mid_call():
    assert walked("""
class Dies:
    def __del__(self):
        seen.append(compiled_codes())

def run():
    dies = Dies()
    del dies
    return seen[-1]

seen = []
""") == "['__del__', 'run']\n"


def test_nothing_compiled_running():
    command = [
        sys.executable,
        "-c",
        "import ctypes, lejit\n"
        "codes = ctypes.PyDLL(lejit.__file__).test_compiled_codes\n"
        "codes.restype = ctypes.py_object\n"
        "print(codes())",
    ]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.stdout == "[]\n", process.stderr


def test_a_closure_called_where_it_was_made():
    assert walked("""
def run():
    def helper():
        return compiled_codes()
    return helper()
""") == "['helper', 'run']\n"


LOCALS_SCRIPT = """
import ctypes
import dis
import lejit

compiled_locals = ctypes.PyDLL(lejit.__file__).test_compiled_locals
compiled_locals.restype = ctypes.py_object

{test}

def calls(code):
    return [i.offset for i in dis.get_instructions(code) if i.opname == "CALL"]

for _ in range(3):  # later calls run compiled
    found = run()
for code, position, locals, not_known in found:
    print(code.co_name, position in calls(code), locals, not_known)
"""


def walked_locals(test):
    command = [sys.executable, "-c", LOCALS_SCRIPT.format(test=test)]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    return process.stdout


def test_locals_at_a_call():
    # c is only in a register until the call stores it; later isn't set yet
    assert walked_locals("""
def adds(a, b):
    c = a + b
    k = 5
    found = compiled_locals()
    later = 1
    return found

def run():
    return adds("a", "b")[:1]
""") == "adds True {'a': 'a', 'b': 'b', 'c': 'ab', 'k': 5} []\n"


def test_locals_of_each_call():
    assert walked_locals("""
def inner(x):
    return compiled_locals()

def doubles(a):
    y = a * 2
    return inner(y)

def run():
    return doubles("a")[:2]
""") == ("inner True {'x': 'aa'} []\ndoubles True {'a': 'a', 'y': 'aa'} []\n")


def test_a_local_deleted_is_unbound_while_its_value_is_freed():
    assert walked_locals("""
class Dies:
    def __del__(self):
        seen.append(compiled_locals())

def run(a=1):
    dies = Dies()
    del dies
    return seen[-1]

seen = []
""").splitlines()[1] == "run False {'a': 1} []"


def test_virtual_locals_are_made_from_their_parts():
    # read from inside a + call, which doesn't make the locals real first
    assert (
        walked_locals("""
class Adds:
    def __add__(self, other):
        seen.append(compiled_locals())
        return 0

    def method(self):
        return "method"

def virtuals(adds, a, f):
    pair = (a.upper(), a)
    nested = (pair, (a,))
    float = f * 2.0
    method = adds.method
    builtin = a.upper
    items = [a]
    adds + 1
    locals = seen[-1][1][2]
    locals["method"] = locals["method"]()
    locals["builtin"] = locals["builtin"]()
    del locals["adds"]
    return seen[-1][1][:2] + (locals, seen[-1][1][3])

def run():
    return [virtuals(Adds(), "a", 1.5)]

seen = []
""")
        == (
            "virtuals False {'a': 'a', 'f': 1.5, 'pair': ('A', 'a'),"
            " 'nested': (('A', 'a'), ('a',)), 'float': 3.0, 'method': 'method',"
            " 'builtin': 'A'} ['items']\n"
        )
    )


FRAMES_SCRIPT = """
import ctypes
import lejit

frame_codes = ctypes.PyDLL(lejit.__file__).test_compiled_frame_codes
frame_codes.restype = ctypes.py_object

{test}

for _ in range(3):  # later calls run compiled
    found = run()
print([code and code.co_name for code in found])
"""


def walked_frames(test):
    command = [sys.executable, "-c", FRAMES_SCRIPT.format(test=test)]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    return process.stdout


def test_a_direct_call_has_no_frame_until_one_is_needed():
    # run is entered from CPython, with its frame; inner is called directly
    assert walked_frames("""
def inner():
    return frame_codes()

def run():
    return inner()
""") == "[None, 'run']\n"


def test_a_reader_sets_up_the_frame_of_a_direct_call():
    assert walked_frames("""
import sys

def inner():
    sys._getframe()
    return frame_codes()

def run():
    return inner()
""") == "['inner', 'run']\n"


def test_a_closure_has_its_frame():
    # COPY_FREE_VARS reads the function from the frame, so a closure's frame
    # is set up at every call
    assert walked_frames("""
def run():
    def helper():
        return frame_codes()
    return helper()
""") == "['helper', 'run']\n"


def run_compiled(script):
    """Runs 'script', in which run() returns what to print, three times so
    that the last runs compiled."""
    script = script + "\nfor _ in range(3):\n    found = run()\nprint(found)\n"
    command = [sys.executable, "-c", "import lejit\n" + script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    return process.stdout


def test_a_frame_read_is_brought_up_to_date():
    # nothing stores the locals or the line at a +: the reader's update does
    assert run_compiled("""
import sys

class Adds:
    def __add__(self, other):
        caller = sys._getframe(1)
        locals = dict(caller.f_locals, adder=...)
        return (locals, caller.f_lineno - caller.f_code.co_firstlineno)

def adds(a, adder):
    before = a.upper()  # the last call that stores the locals
    line_2 = 2
    return adder + 1

def run():
    return adds("a", Adds())
""") == "({'a': 'a', 'adder': Ellipsis, 'before': 'A', 'line_2': 2}, 3)\n"


def test_a_mutable_local_is_made_real_for_a_reader():
    # a list, an iterator, a function and an exception have no maker that
    # could build them for a reader at run time
    assert run_compiled("""
import sys

def caller_locals():
    return sys._getframe(1).f_locals

def makes():
    items = [1, 2]
    numbers = iter(items)
    def inner():
        pass
    error = ValueError("v")
    found = caller_locals()
    return (found["items"], next(found["numbers"]),
            found["inner"].__name__, found["error"].args)

def run():
    return makes()
""") == "([1, 2], 1, 'inner', ('v',))\n"


def test_a_frame_is_not_skipped_before_anything_reads_it():
    # the frame of 'raises' finds its f_back when it ends, with no patch
    # between. CPython skips a frame that hasn't reached its first traceable
    # instruction, which comes after the free variables are copied.
    assert run_compiled("""
def raises():
    raise ValueError

def make_catches(name):
    def catches():
        try:
            raises()
        except ValueError as error:
            back = error.__traceback__.tb_next.tb_frame.f_back
            return back.f_code.co_name, name
    return catches

catches = make_catches("free")

def run():
    return catches()
""") == "('catches', 'free')\n"


def test_a_frame_read_once_keeps_no_dropped_value():
    # as in ceval, a value the code has dropped is freed, though a reader
    # put it in the frame before
    assert run_compiled("""
import weakref

class Thing:
    pass

def drops():
    thing = Thing()
    gone = weakref.ref(thing)
    locals()
    del thing
    return gone()

def run():
    return drops()
""") == "None\n"


def test_a_frame_written_without_a_frame_object_keeps_no_dropped_value():
    # exec with its own globals makes no frame object, and the call after
    # the del is to Python
    assert run_compiled("""
import weakref

class Thing:
    pass

def is_gone(reference):
    return reference() is None

def drops():
    thing = Thing()
    gone = weakref.ref(thing)
    exec("pass", {})
    del thing
    return is_gone(gone)

def run():
    return drops()
""") == "True\n"


def test_a_subinterpreter_reads_only_its_own_runs():
    # warnings.warn reads the frames in the subinterpreter, on the thread
    # where a run of the main one waits below
    assert run_compiled("""
import atexit
from concurrent import interpreters

interpreter = interpreters.create()
atexit.register(interpreter.close)

def enters():
    here = [1, 2]
    interpreter.exec("import warnings; warnings.warn('w')")
    return here

def run():
    return enters()
""") == "[1, 2]\n"


def test_a_reader_sees_every_direct_call_as_a_frame():
    # inner, middle and outer are called directly, so they have no frames
    # until the reader sets them up and links them in order
    assert run_compiled("""
import sys

def inner():
    frame = sys._getframe()
    names = []
    while frame is not None:
        names.append(frame.f_code.co_name)
        frame = frame.f_back
    return names

def middle():
    return inner()

def outer():
    return middle()

def run():
    return outer()
""") == "['inner', 'middle', 'outer', 'run', '<module>']\n"


def test_a_frame_cpython_pushes_points_at_the_direct_call():
    # list() runs the generator in CPython's interpreter, in a frame pushed
    # while called had none. The reader sets up called's frame and links it
    # in behind the generator's.
    assert run_compiled("""
import sys

def names():
    frame = sys._getframe()
    yield [frame.f_code.co_name, frame.f_back.f_code.co_name,
           frame.f_back.f_back.f_code.co_name]

def called():
    return list(names())[0]

def run():
    return called()
""") == "['names', 'called', 'run']\n"


def test_an_exception_caught_in_a_direct_call():
    # The traceback sets up called's frame. When called returns, its frame
    # object keeps a copy whose f_back must be middle's frame, so middle's
    # frame is set up then.
    assert run_compiled("""
def called(a):
    try:
        1 / 0
    except ZeroDivisionError as error:
        frame = error.__traceback__.tb_frame
    a = a + 1
    return frame

def middle():
    return called(1)

def run():
    frame = middle()
    return (frame.f_code.co_name, frame.f_locals["a"],
            frame.f_back.f_code.co_name, frame.f_back.f_back.f_code.co_name)
""") == "('called', 2, 'middle', 'run')\n"


def test_a_closure_frame_kept_finds_its_caller():
    # A closure's frame is set up at its call and linked to run's, as middle
    # has none. When called returns, its frame object keeps a copy whose
    # f_back must be middle's frame, so middle's frame is set up then.
    assert run_compiled("""
def make_called():
    kept = []

    def called():
        try:
            1 / 0
        except ZeroDivisionError as error:
            kept.append(error.__traceback__.tb_frame)

    return called, kept

called, kept = make_called()

def middle():
    called()

def run():
    kept.clear()
    middle()
    frame = kept[0]
    return [frame.f_code.co_name, frame.f_back.f_code.co_name,
            frame.f_back.f_back.f_code.co_name]
""") == "['called', 'middle', 'run']\n"
