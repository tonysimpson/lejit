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


def test_free_class():
    # compiled code checks the type of 'self', and doesn't keep the class
    script = """
def make_class():
    class Point:
        def __init__(self, x):
            self.x = x
    return Point

Point = make_class()
for _ in range(3):
    Point(1)
assert lejit.is_compiled(Point.__init__)
point_class = weakref.ref(Point)
del Point
gc.collect()
assert point_class() is None
"""
    run(script)


def test_new_class_where_a_freed_one_was():
    # a new class often gets the address of the one freed before it: the
    # code compiled for the old one mustn't be used for it
    script = """
def make_class(value):
    class Number:
        def __add__(self, other):
            return value
    return Number

def add(a, b):
    return a + b

addresses = set()
for i in range(200):
    Number = make_class(i)
    addresses.add(id(Number))
    assert add(Number(), 1) == i
    del Number
assert lejit.is_compiled(add)
assert len(addresses) < 200, "no address was reused"
"""
    run(script)
