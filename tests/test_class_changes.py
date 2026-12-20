"""Compiled code notices when a class is given new methods."""

import subprocess
import sys

import pytest

SCRIPT = """
import lejit

class Changing:
    pass

def use(value):
    {statement}

def try_to_use():
    try:
        print(use(Changing()))
    except (AttributeError, TypeError) as error:
        print(type(error).__name__)

try_to_use()
{change}
try_to_use()
assert lejit.is_compiled(use)
"""


def check(statement, change, expected):
    script = SCRIPT.format(statement=statement, change=change)
    command = [sys.executable, "-c", script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    assert process.stdout.split() == expected.split()


@pytest.mark.parametrize(
    "expression, change, expected",
    [
        ("not value", "Changing.__bool__ = lambda self: False", "False True"),
        ("value == 1", "Changing.__eq__ = lambda self, other: True", "False True"),
        ("1 == value", "Changing.__eq__ = lambda self, other: True", "False True"),
        ("-value", "Changing.__neg__ = lambda self: 1", "TypeError 1"),
        ("value + 1", "Changing.__add__ = lambda self, other: 1", "TypeError 1"),
        ("1 + value", "Changing.__radd__ = lambda self, other: 1", "TypeError 1"),
        ("value * 1", "Changing.__mul__ = lambda self, other: 1", "TypeError 1"),
        ("value % 1", "Changing.__mod__ = lambda self, other: 1", "TypeError 1"),
        ("value[0]", "Changing.__getitem__ = lambda self, key: 1", "TypeError 1"),
    ],
)
def test_expression(expression, change, expected):
    check("return " + expression, change, expected)


@pytest.mark.parametrize(
    "statement, change, expected",
    [
        (
            "for item in value: return item",
            "Changing.__iter__ = lambda self: iter([1])",
            "TypeError 1",
        ),
        (
            "value += 1",
            "Changing.__iadd__ = lambda self, other: self",
            "TypeError None",
        ),
        (
            "value *= 1",
            "Changing.__imul__ = lambda self, other: self",
            "TypeError None",
        ),
        (
            "value -= 1",
            "Changing.__isub__ = lambda self, other: self",
            "TypeError None",
        ),
        (
            "value[0] = 1",
            "Changing.__setitem__ = lambda self, key, item: None",
            "TypeError None",
        ),
        (
            "del value[0]",
            "Changing.__delitem__ = lambda self, key: None",
            "TypeError None",
        ),
        (
            "del value.x",
            "Changing.__delattr__ = lambda self, name: None",
            "AttributeError None",
        ),
    ],
)
def test_statement(statement, change, expected):
    check(statement, change, expected)


def test_contains():
    script = """
import lejit

class Changing(list):
    pass

def contains(item, container):
    return item in container

print(contains(1, Changing()))
Changing.__contains__ = lambda self, item: True
print(contains(1, Changing()))
assert lejit.is_compiled(contains)
"""
    command = [sys.executable, "-c", script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    assert process.stdout.split() == ["False", "True"]
