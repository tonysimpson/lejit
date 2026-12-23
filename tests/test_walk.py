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
