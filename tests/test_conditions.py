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


# a comparison's bool is made only where something needs it
def test_bools_from_comparisons(run_compiled):
    def use(a, b):
        less = a < b
        return [
            less,
            not less,
            (a < b) + (a > b) * 2 + 10,
            (a < b) is True,
            (a == b) is False,
            -(a < b),
        ]

    assert run_compiled(use, 1, 2) == [True, False, 11, True, True, -1]
    assert run_compiled(use, 2, 1) == [False, True, 12, False, True, 0]


def test_bool_from_a_comparison_kept_across_a_loop(run_compiled):
    def keep(a, b):
        less = a < b
        total = 0
        for i in range(3):
            total = total + i
        if less:
            return total
        return -total

    assert run_compiled(keep, 1, 2) == 3
    assert run_compiled(keep, 2, 1) == -3


def test_bool_from_a_comparison_read_from_a_frame(run_compiled):
    def caller_flag():
        import sys

        return sys._getframe(1).f_locals["less"]

    def read(a, b):
        less = a < b
        return caller_flag()

    assert run_compiled(read, 1, 2, uses=[caller_flag]) is True


# 2 // False branches on the bool's own condition, and the first call takes
# the respawn, which comes back without the flags
def test_divide_by_a_bool_from_comparisons(run_compiled):
    def divide(b):
        try:
            return b // ((not b) is not (b == 1))
        except ZeroDivisionError:
            return "zero"

    assert run_compiled(divide, 2) == "zero"


# adding 2**53 to check a / b fits a double is an add, not a lea, so it must
# save the flags that not (a == 1) lives in
def test_divide_by_not_a_comparison(run_compiled):
    def divide(a):
        try:
            return a / (not (a == 1))
        except ZeroDivisionError:
            return "zero"

    assert run_compiled(divide, 1) == "zero"


# the first 2.5 % 0 respawns, and the replay must settle d > c the same way
# the first compile did after // tested it
def test_respawn_after_dividing_by_a_comparison(run_compiled):
    def divide(c, d):
        d = d // (d > c)
        try:
            return 2.5 % c
        except ZeroDivisionError:
            return d

    assert run_compiled(divide, 0, 1) == 1


# 1 <= i <= 3 jumps with the first bool on the stack to where the second one
# arrives in the flags, and the code that joins them changes the flags
def test_chained_comparisons_in_a_loop(run_compiled):
    def chained(items):
        out = []
        for i in items:
            out.append(1 <= i <= 3)
        return out

    assert run_compiled(chained, [0, 1, 2, 3, 4]) == [False, True, True, True, False]
