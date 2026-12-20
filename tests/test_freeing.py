"""Functions are freed as usual after LeJIT has compiled them."""

import subprocess
import sys

START = """
import _interpreters
import ctypes
import gc
import weakref

import lejit

class Canary:
    pass

def make_function():
    namespace = {"canary": Canary()}
    exec("def add(a, b): return a + b", namespace)
    add = namespace["add"]
    assert add(1, 2) == 3
    assert lejit.is_compiled(add)
    return add
"""


def run(script):
    command = [sys.executable, "-c", START + script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr


def test_free_function():
    script = """
add = make_function()
code = weakref.ref(add.__code__)
canary = weakref.ref(add.__globals__["canary"])
del add
gc.collect()
assert code() is None
assert canary() is None
"""
    run(script)


def test_same_code_with_other_globals():
    script = """
from types import FunctionType

def set_x(value):
    global x
    x = value

first = {}
second = {}
FunctionType(set_x.__code__, first)(1)
FunctionType(set_x.__code__, second)(2)
assert first["x"] == 1
assert second["x"] == 2
"""
    run(script)


def test_free_code_in_another_interpreter():
    script = """
# this interpreter's cleanup functions aren't the ones that run
code = make_function().__code__
dead = weakref.ref(code)
address = id(code)
ctypes.pythonapi.Py_IncRef(ctypes.py_object(code))
del code
gc.collect()
assert dead() is not None

interpreter = _interpreters.create("legacy")
error = _interpreters.run_string(
    interpreter,
    f"import ctypes; ctypes.pythonapi.Py_DecRef(ctypes.c_void_p({address}))",
)
assert error is None, error.formatted
assert dead() is None
_interpreters.destroy(interpreter)
"""
    run(script)
