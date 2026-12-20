"""Loops over each kind of iterator, as another for loop may go on with it."""

import subprocess
import sys

import pytest

SCRIPT = """
import lejit

class Sequence:
    def __getitem__(self, index):
        if index >= 3:
            raise IndexError
        return index

class Countdown:
    n = 3

    def __iter__(self):
        return self

    def __next__(self):
        if self.n == 0:
            raise StopIteration
        self.n = self.n - 1
        return self.n

class Broken(Countdown):
    def __next__(self):
        raise ValueError

def generator():
    yield 1
    yield 2

def collect(items):
    result = []
    for item in items:
        result = result + [item]
    return result

{test}
assert lejit.is_compiled(collect)
"""


def check(test):
    command = [sys.executable, "-c", SCRIPT.format(test=test)]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr


@pytest.mark.parametrize(
    "items, expected",
    [
        ("{'a': 1, 'b': 2}", "['a', 'b']"),
        ("'abc'", "['a', 'b', 'c']"),
        ("Sequence()", "[0, 1, 2]"),
        ("Countdown()", "[2, 1, 0]"),
        ("generator()", "[1, 2]"),
    ],
)
def test_iterable(items, expected):
    check(f"assert collect({items}) == {expected}")


@pytest.mark.parametrize("items", ["[1, 2, 3]", "(1, 2, 3)", "range(1, 4)"])
def test_continue_an_iterator(items):
    check(f"""
iterator = iter({items})
assert next(iterator) == 1
assert collect(iterator) == [2, 3]
""")


@pytest.mark.parametrize("items", ["[1, 2, 3]", "Sequence()"])
def test_finished_iterator(items):
    check(f"""
iterator = iter({items})
list(iterator)
assert collect(iterator) == []
""")


def test_exception_in_next():
    check("""
try:
    collect(Broken())
except ValueError:
    pass
else:
    raise SystemExit("no exception")
""")


def test_next_is_replaced():
    check("""
assert collect(Countdown()) == [2, 1, 0]
Countdown.__next__ = Broken.__next__
try:
    collect(Countdown())
except ValueError:
    pass
else:
    raise SystemExit("no exception")
""")
