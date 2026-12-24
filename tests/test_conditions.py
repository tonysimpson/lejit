import pytest


@pytest.mark.parametrize(
    "value, expected",
    [
        (True, "true"),
        (False, "false"),
        (None, "false"),
        (0, "false"),
        (2**70, "true"),
        (0.0, "false"),
        ("", "false"),
        ("a", "true"),
        ([], "false"),
        ([0], "true"),
        ({}, "false"),
    ],
)
def test_truth(run_compiled, value, expected):
    def truth(value):
        if value:
            return "true"
        return "false"

    assert run_compiled(truth, value) == expected


def test_compare_ints(run_compiled):
    def compare(a, b):
        return a < b, a <= b, a == b, a != b, a > b, a >= b

    assert run_compiled(compare, 1, 2) == (True, True, False, True, False, False)


def test_compare_different_types(run_compiled):
    def compare(a, b):
        return a == b, a != b

    assert run_compiled(compare, 1, "a") == (False, True)


def test_cannot_compare(run_compiled):
    def less_than(a, b):
        return a < b

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(less_than, 1, "a")


def test_chained_comparison(run_compiled):
    def between(low, value, high):
        return low < value < high

    assert run_compiled(between, 1, 2, 3) is True
    assert run_compiled(between, 1, 3, 3) is False
    assert run_compiled(between, 1, 1, 3) is False


@pytest.mark.parametrize("value, expected", [(None, (True, False)), (0, (False, True))])
def test_is_none(run_compiled, value, expected):
    def is_none(value):
        return value is None, value is not None

    assert run_compiled(is_none, value) == expected


@pytest.mark.parametrize("value, expected", [(None, "none"), (0, "something")])
def test_if_none(run_compiled, value, expected):
    def describe(value):
        if value is None:
            return "none"
        if value is not None:
            return "something"

    assert run_compiled(describe, value) == expected


@pytest.mark.parametrize("value, expected", [(2, (True, False)), (5, (False, True))])
@pytest.mark.parametrize("container", [[1, 2], (1, 2), {1: 1, 2: 2}])
def test_in(run_compiled, value, container, expected):
    def contains(value, container):
        return value in container, value not in container

    assert run_compiled(contains, value, container) == expected


def test_in_not_a_container(run_compiled):
    def contains(value, container):
        return value in container

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(contains, 1, 2)


@pytest.mark.parametrize("a, b", [(0, 2), (1, 2), (1, 0), ("", [])])
def test_and_or_not(run_compiled, a, b):
    def combine(a, b):
        return a and b, a or b, not a

    assert run_compiled(combine, a, b) == (a and b, a or b, not a)


def test_conditional_expression(run_compiled):
    def largest(a, b):
        c = a if a > b else b
        return c

    assert run_compiled(largest, 1, 2) == 2
    assert run_compiled(largest, 2, 1) == 2


def test_forgetting_a_type_does_not_loop_forever(run_compiled):
    # used to test d's type, forget it, and go back to test it again
    def branches(a, d):
        if d != a:
            a = d and (0 // a)
            if not (d + d):
                return 1
        return 2

    assert run_compiled(branches, "%s", []) == 1


# a < b, a <= b, a == b, a != b, a > b and a >= b
@pytest.mark.parametrize(
    "a, b, expected",
    [
        (1, 2, [True, True, False, True, False, False]),
        (2, 1, [False, False, False, True, True, True]),
        (3, 3, [False, True, True, False, False, True]),
        (-1, 1, [True, True, False, True, False, False]),
        (1, -1, [False, False, False, True, True, True]),
        (-5, -7, [False, False, False, True, True, True]),
        (2**30 + 5, 2**30 + 4, [False, False, False, True, True, True]),
        (10**20, 10**20 + 1, [True, True, False, True, False, False]),
        (True, 1, [False, True, True, False, False, True]),
        (5, 5.5, [True, True, False, True, False, False]),
        (0, -0.0, [False, True, True, False, False, True]),
    ],
)
def test_compare_ints(run_compiled, a, b, expected):
    def compare(a, b):
        return [a < b, a <= b, a == b, a != b, a > b, a >= b]

    assert run_compiled(compare, a, b) == expected


def test_compare_words_past_one_digit(run_compiled):
    def compare():
        x = 1
        for _ in range(62):
            x = x + x
        return [x > 2**61, -x < -(2**61), x == 2**62, x + 1 > x, -x - 1 < -x]

    assert run_compiled(compare) == [True, True, True, True, True]


def test_count_down_with_compares(run_compiled):
    def count(n):
        steps = 0
        while n != 1:
            if n % 2 == 0:
                n = n // 2
            else:
                n = 3 * n + 1
            if n > 100:
                steps = steps + 1
        return steps

    assert run_compiled(count, 27) == 86
