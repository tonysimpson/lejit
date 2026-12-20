"""Compiled code notices when a class is given new methods."""

import subprocess
import sys

import pytest

SCRIPT = """
import lejit

class Changing:
    pass

def use(value):
    return {expression}

print(use(Changing()))
{change}
print(use(Changing()))
assert use.__code__ in lejit.co_to_entry_point
"""


@pytest.mark.parametrize(
    "expression, change, expected",
    [
        ("not value", "Changing.__bool__ = lambda self: False", "False True"),
        ("value == 1", "Changing.__eq__ = lambda self, other: True", "False True"),
        ("1 == value", "Changing.__eq__ = lambda self, other: True", "False True"),
    ],
)
def test_new_method(expression, change, expected):
    script = SCRIPT.format(expression=expression, change=change)
    command = [sys.executable, "-c", script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    assert process.stdout.split() == expected.split()


def test_new_contains():
    script = """
import lejit

class Changing(list):
    pass

def contains(item, container):
    return item in container

print(contains(1, Changing()))
Changing.__contains__ = lambda self, item: True
print(contains(1, Changing()))
assert contains.__code__ in lejit.co_to_entry_point
"""
    command = [sys.executable, "-c", script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    assert process.stdout.split() == ["False", "True"]
