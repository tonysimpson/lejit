import subprocess
import sys

import pytest


def unpack(values):
    a, b = values
    return a, b


@pytest.mark.parametrize("values", [(1, 2), [1, 2], {1: "a", 2: "b"}])
def test_unpack(run_compiled, values):
    assert run_compiled(unpack, values) == (1, 2)


def test_unpack_new_tuple(run_compiled):
    def swap_twice(a, b):
        a, b, c = b, a, b
        pair = a, c
        a, c = pair
        return a, b, c

    assert run_compiled(swap_twice, 1, 2) == (2, 1, 2)


# a list and a str are unpacked by a C call, with nowhere to put the items
@pytest.mark.parametrize("values", [(), [], ""])
def test_unpack_nothing(run_compiled, values):
    def unpack_nothing(values):
        [] = values
        return "empty"

    assert run_compiled(unpack_nothing, values) == "empty"


@pytest.mark.parametrize(
    "values, error",
    [
        ((1,), "ValueError: not enough values to unpack (expected 2, got 1)"),
        ([1], "ValueError: not enough values to unpack (expected 2, got 1)"),
        ("a", "ValueError: not enough values to unpack (expected 2, got 1)"),
        ((1, 2, 3), "ValueError: too many values to unpack (expected 2, got 3)"),
        ([1, 2, 3], "ValueError: too many values to unpack (expected 2, got 3)"),
        ("abc", "ValueError: too many values to unpack (expected 2)"),
        (5, "TypeError: cannot unpack non-iterable int object"),
    ],
)
def test_unpack_error(run_compiled, values, error):
    with pytest.raises(RuntimeError) as raised:
        run_compiled(unpack, values)
    assert error in str(raised.value)


@pytest.mark.parametrize("base", ["tuple", "list"])
def test_unpack_class_with_its_own_iter(base):
    script = f"""
import lejit

class Own({base}):
    def __iter__(self):
        return iter("ab")

def unpack(values):
    a, b = values
    return a + b

print(unpack(Own([1, 2])))
assert lejit.is_compiled(unpack)
"""
    command = [sys.executable, "-c", script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
    assert process.stdout == "ab\n"
