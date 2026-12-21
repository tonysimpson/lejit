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


def test_next_and_iter_in_compiled_code():
    # next() and iter() known while compiling are made by their meta
    # versions: the end of an iterator raises StopIteration or gives the
    # default, and the iterator iter() gives is the one CPython makes
    check("""
def take(items):
    iterator = iter(items)
    found = [next(iterator), next(iterator, "end"), next(iterator, "end")]
    try:
        next(iterator)
    except StopIteration as stop:
        found.append(stop.args)
    found.append(type(iterator).__name__)
    return found

def kinds():
    found = []
    for items in ([1], (1,), "a", range(1)):
        found.append(type(iter(items)).__name__)
    return found

for _ in range(2):
    assert take([1, 2]) == [1, 2, "end", (), "list_iterator"]
    assert take(Countdown()) == [2, 1, 0, (), "Countdown"]
    assert kinds() == [
        "list_iterator", "tuple_iterator", "str_ascii_iterator",
        "range_iterator"]
assert lejit.is_compiled(take)
assert lejit.is_compiled(kinds)
assert collect([3]) == [3]
""")


def test_finished_list_iterator_stays_finished():
    # CPython's list iterator drops its list at the end: one that finished
    # gives nothing more when the list grows
    check("""
def finish_then_grow(items):
    iterator = iter(items)
    found = [next(iterator, "end"), next(iterator, "end")]
    items.append(2)
    found.append(next(iterator, "end"))
    found.append(iterator.__length_hint__())
    return found

for _ in range(2):
    assert finish_then_grow([1]) == [1, "end", "end", 0]
assert lejit.is_compiled(finish_then_grow)
assert collect([3]) == [3]
""")
