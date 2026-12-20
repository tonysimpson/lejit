import sys

import pytest


@pytest.mark.parametrize(
    "a, b, expected",
    [
        (1, 2, 3),
        (1.5, 2.0, 3.5),
        ("a", "b", "ab"),
        ([1], [2], [1, 2]),
    ],
)
@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_add(run_compiled, a, b, expected):
    def add(a, b):
        return a + b

    assert run_compiled(add, a, b) == expected


@pytest.mark.parametrize(
    "a, b, expected",
    [
        (1.5, 2, 3.5),
        (2, 1.5, 3.5),
        (True, 2, 3),
    ],
)
@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_add_different_types(run_compiled, a, b, expected):
    def add(a, b):
        return a + b

    assert run_compiled(add, a, b) == expected


@pytest.mark.parametrize("a, b", [(1.0, 0.0), (1.5, 0), (1, 0.0), (1, 0)])
@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_divide_by_zero(run_compiled, a, b):
    def divide(a, b):
        return a / b

    with pytest.raises(RuntimeError, match="ZeroDivisionError"):
        run_compiled(divide, a, b)


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_divide_constant_by_zero(run_compiled):
    def divide():
        a = 1.0
        b = 0.0
        return a / b

    with pytest.raises(RuntimeError, match="ZeroDivisionError"):
        run_compiled(divide)


@pytest.mark.parametrize("a, b, expected", [(7.5, 2.5, 3.0), (-1.0, 1.0, -1.0)])
@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_divide(run_compiled, a, b, expected):
    def divide(a, b):
        return a / b

    assert run_compiled(divide, a, b) == expected


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_result_of_minus_one_is_not_an_error(run_compiled):
    def weighted_sum(a, b):
        return a * 3.0 + b * 1.0

    assert run_compiled(weighted_sum, 2.5, -1) == 6.5


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_format_string(run_compiled):
    def format_number(n):
        return "v%d" % n

    assert run_compiled(format_number, 3) == "v3"


@pytest.mark.parametrize(
    "a, b, expected",
    [
        (sys.maxsize, 1, 2**63),
        (-sys.maxsize, -2, -(2**63) - 1),
    ],
)
@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_add_overflow(run_compiled, a, b, expected):
    def add(a, b):
        return a + b

    assert run_compiled(add, a, b) == expected


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_multiply_overflow(run_compiled):
    def multiply(a, b):
        return a * b

    assert run_compiled(multiply, 2**40, 2**40) == 2**80


@pytest.mark.parametrize(
    "a, b, expected", [(1.0, 2.0, True), (2.0, 1.0, False), (1.0, 1.0, False)]
)
@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_compare_floats(run_compiled, a, b, expected):
    def less_than(a, b):
        return a < b

    assert run_compiled(less_than, a, b) == expected
