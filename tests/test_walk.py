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
