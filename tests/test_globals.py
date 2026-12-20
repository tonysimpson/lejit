"""Reads globals and builtins, as they change."""

import subprocess
import sys

SCRIPT = """
import lejit

limit = 10

def read_limit():
    return limit

def read_len():
    return len

def read_missing():
    return missing

{test}
"""


def check(test):
    command = [sys.executable, "-c", SCRIPT.format(test=test)]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr


def test_global():
    check("""
assert read_limit() == 10
assert lejit.is_compiled(read_limit)
""")


def test_global_changes():
    check("""
assert read_limit() == 10
limit = 20
assert read_limit() == 20
""")


def test_builtin():
    check("""
assert read_len() is len
assert lejit.is_compiled(read_len)
""")


def test_global_hides_a_builtin():
    check("""
assert read_len() is len
len = 5
assert read_len() == 5
del len
assert read_len() is read_limit.__builtins__["len"]
""")


def test_missing():
    check("""
for _ in range(2):
    try:
        read_missing()
    except NameError as e:
        assert str(e) == "name 'missing' is not defined", e
        assert e.name == "missing"
    else:
        raise SystemExit("no exception")
missing = 1
assert read_missing() == 1
assert lejit.is_compiled(read_missing)
""")


def test_builtins_of_the_function():
    check("""
namespace = {"__builtins__": {"len": 7}}
exec("def read_len():\\n    return len", namespace)
assert namespace["read_len"]() == 7
assert lejit.is_compiled(namespace["read_len"])
""")


def test_lazy_import():
    check("""
lazy import json

def read_json():
    return json

assert read_json().dumps(1) == "1"
assert type(globals()["json"]) is type(lejit)
assert lejit.is_compiled(read_json)
""")
