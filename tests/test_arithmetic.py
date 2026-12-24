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
def test_add_different_types(run_compiled, a, b, expected):
    def add(a, b):
        return a + b

    assert run_compiled(add, a, b) == expected


def test_int_operations_leave_other_types_to_their_slots(run_compiled):
    class Right:
        def __radd__(self, other):
            return ("radd", other)

        def __rtruediv__(self, other):
            return ("rtruediv", other)

    def operations(n):
        return [(n + 1) * [0], [0] * (n + 1), (n + 1) + Right(), n / Right()]

    assert run_compiled(operations, 2, uses=[Right]) == [
        [0, 0, 0],
        [0, 0, 0],
        ("radd", 3),
        ("rtruediv", 2),
    ]


def test_int_plus_str_is_a_type_error(run_compiled):
    def add(n):
        return (n + 1) + "a"

    with pytest.raises(RuntimeError, match="unsupported operand type"):
        run_compiled(add, 2)


@pytest.mark.parametrize("a, b", [(1.0, 0.0), (1.5, 0), (1, 0.0), (1, 0)])
def test_divide_by_zero(run_compiled, a, b):
    def divide(a, b):
        return a / b

    with pytest.raises(RuntimeError, match="ZeroDivisionError"):
        run_compiled(divide, a, b)


def test_divide_constant_by_zero(run_compiled):
    def divide():
        a = 1.0
        b = 0.0
        return a / b

    with pytest.raises(RuntimeError, match="ZeroDivisionError"):
        run_compiled(divide)


@pytest.mark.parametrize("a, b, expected", [(7.5, 2.5, 3.0), (-1.0, 1.0, -1.0)])
def test_divide(run_compiled, a, b, expected):
    def divide(a, b):
        return a / b

    assert run_compiled(divide, a, b) == expected


def test_result_of_minus_one_is_not_an_error(run_compiled):
    def weighted_sum(a, b):
        return a * 3.0 + b * 1.0

    assert run_compiled(weighted_sum, 2.5, -1) == 6.5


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
def test_add_overflow(run_compiled, a, b, expected):
    def add(a, b):
        return a + b

    assert run_compiled(add, a, b) == expected


@pytest.mark.parametrize(
    "a, b, expected",
    [
        (2**30 + 5, 1, 2**30 + 6),
        (-(2**30) - 5, 1, -(2**30) - 4),
        (2**30, -(2**30), 0),
    ],
)
def test_add_ints_of_more_than_one_digit(run_compiled, a, b, expected):
    def add(a, b):
        return a + b

    assert run_compiled(add, a, b) == expected


@pytest.mark.parametrize("start, expected", [(1, 2**70), (-1, -(2**70))])
def test_doubling_in_a_loop_overflows_the_word(run_compiled, start, expected):
    def double(start):
        x = start
        for _ in range(70):
            x = x + x
        return x

    assert run_compiled(double, start) == expected


def test_subtracting_in_a_loop_overflows_the_word(run_compiled):
    def subtract():
        x = 0
        step = 1
        for _ in range(70):
            x = x - step
            step = step + step
        return x

    assert run_compiled(subtract) == 1 - 2**70


# the results are written out, because the tests themselves may run
# compiled, by the same code
@pytest.mark.parametrize(
    "a, b, expected",
    [
        (6, 7, [42, 6, 7, 1, -6, 6, -7]),
        (-6, 7, [-42, 2, -1, -3, 6, 6, 5]),
        (6, -7, [-42, 0, -1, -1, -6, 6, -7]),
        (0, 5, [0, 0, 5, 5, 0, 0, -1]),
        (
            2**30 + 5,
            3,
            [
                3 * (2**30 + 5),
                1,
                2**30 + 7,
                2**30 + 6,
                -(2**30) - 5,
                2**30 + 5,
                -(2**30) - 6,
            ],
        ),
        (2**20, 2**20, [2**40, 2**20, 2**20, 0, -(2**20), 2**20, -(2**20) - 1]),
        (-1, -1, [1, -1, -1, 0, 1, 1, 0]),
    ],
)
def test_int_operations(run_compiled, a, b, expected):
    def operations(a, b):
        return [a * b, a & b, a | b, a ^ b, -a, abs(a), ~a]

    assert run_compiled(operations, a, b) == expected


def test_bool_operations_give_ints(run_compiled):
    def operations(a):
        return [-a, abs(a), ~a, a * a]

    result = run_compiled(operations, True)
    assert result == [-1, 1, -2, 1]
    assert [type(x) for x in result] == [int] * 4


def test_squaring_in_a_loop_overflows_the_word(run_compiled):
    def square():
        x = 3
        for _ in range(7):
            x = x * x
        return x

    assert run_compiled(square) == 3**128


@pytest.mark.parametrize(
    "sign, expected",
    [(1, [-(2**63), 2**63, 2**63]), (-1, [2**63, 2**63, -(2**63)])],
)
def test_negating_the_lowest_word_overflows(run_compiled, sign, expected):
    def negate(sign):
        x = sign
        for _ in range(63):
            x = x + x
        return [-x, abs(x), -(-x)]

    assert run_compiled(negate, sign) == expected


@pytest.mark.parametrize(
    "a, b, expected",
    [
        (7, 2, "3.5"),
        (-7, 2, "-3.5"),
        (1, 3, "0.3333333333333333"),
        (0, -5, "-0.0"),
        (2**30 + 5, 2, "536870914.5"),
        (2**53 + 1, 3, "3002399751580331.0"),
        (10**30, 7, "1.4285714285714285e+29"),
    ],
)
def test_true_divide_ints(run_compiled, a, b, expected):
    def divide(a, b):
        return repr(a / b)

    assert run_compiled(divide, a, b) == expected


# 2**60 + 32 and 2**60 + 65 aren't exact doubles, and rounding them first
# would give a different result
def test_true_divide_words_past_53_bits(run_compiled):
    def divide():
        x = 1
        for _ in range(60):
            x = x + x
        return [repr((x + 32) / 3), repr(1 / (x + 65))]

    assert run_compiled(divide) == ["3.843071682022824e+17", "8.6736173798840345e-19"]


def test_true_divide_int_by_zero(run_compiled):
    def divide(a, b):
        return a / b

    with pytest.raises(RuntimeError, match="ZeroDivisionError: division by zero"):
        run_compiled(divide, 5, 0)


def test_unary_positive(run_compiled):
    class Positive:
        def __pos__(self):
            return "pos"

    def positive(n, x, b):
        return [+n, +(n + 1), +x, +b, +Positive()]

    result = run_compiled(positive, 2**30 + 5, -1.5, True, uses=[Positive])
    assert result == [2**30 + 5, 2**30 + 6, -1.5, 1, "pos"]
    assert type(result[3]) is int


# a // b, a % b, and by the constants 3, 10 and -1; Python floors, where C
# rounds toward zero
@pytest.mark.parametrize(
    "a, b, expected",
    [
        (7, 2, [3, 1, 2, 7, -7]),
        (-7, 2, [-4, 1, -3, 3, 7]),
        (7, -2, [-4, -1, 2, 7, -7]),
        (-7, -2, [3, -1, -3, 3, 7]),
        (6, 3, [2, 0, 2, 6, -6]),
        (-6, 3, [-2, 0, -2, 4, 6]),
        (0, -5, [0, 0, 0, 0, 0]),
        (-5, 7, [-1, 2, -2, 5, 5]),
        (2**30 + 5, -3, [-357913943, 0, 357913943, 9, -(2**30) - 5]),
        (10**20, 7, [14285714285714285714, 2, 33333333333333333333, 0, -(10**20)]),
        (True, 2, [0, 1, 0, 1, -1]),
    ],
)
def test_floor_divide_and_modulo(run_compiled, a, b, expected):
    def divide(a, b):
        return [a // b, a % b, a // 3, a % 10, a // -1]

    assert run_compiled(divide, a, b) == expected


def test_floor_divide_the_lowest_word_by_minus_one(run_compiled):
    def divide(minus_one):
        x = -1
        for _ in range(63):
            x = x + x
        return [x // minus_one, x % minus_one, x // 2, x % 3]

    assert run_compiled(divide, -1) == [2**63, 0, -(2**62), 1]


@pytest.mark.parametrize("operation", ["//", "%"])
def test_int_floor_divide_by_zero(run_compiled, operation):
    def floor_divide(a, b):
        return a // b

    def modulo(a, b):
        return a % b

    function = floor_divide if operation == "//" else modulo
    with pytest.raises(RuntimeError, match="ZeroDivisionError"):
        run_compiled(function, 5, 0)


# a << b, a >> b, and by the constants 4, 2 and 70
@pytest.mark.parametrize(
    "a, b, expected",
    [
        (5, 3, [40, 0, 80, 1, 0]),
        (-5, 3, [-40, -1, -80, -2, -1]),
        (5, 0, [5, 5, 80, 1, 0]),
        (1, 62, [2**62, 0, 16, 0, 0]),
        (1, 63, [2**63, 0, 16, 0, 0]),
        (-1, 63, [-(2**63), -1, -16, -1, -1]),
        (3, 62, [3 * 2**62, 0, 48, 0, 0]),
        (1, 64, [2**64, 0, 16, 0, 0]),
        (0, 100, [0, 0, 0, 0, 0]),
        (2**30 + 5, 40, [(2**30 + 5) * 2**40, 0, 17179869264, 268435457, 0]),
        (-7, 100, [-7 * 2**100, -1, -112, -2, -1]),
        (10**20, 3, [8 * 10**20, 125 * 10**17, 16 * 10**20, 25 * 10**18, 0]),
    ],
)
def test_shifts(run_compiled, a, b, expected):
    def shift(a, b):
        return [a << b, a >> b, a << 4, a >> 2, a >> 70]

    assert run_compiled(shift, a, b) == expected


@pytest.mark.parametrize("operation", ["<<", ">>"])
def test_negative_shift_count(run_compiled, operation):
    def left(a, b):
        return a << b

    def right(a, b):
        return a >> b

    function = left if operation == "<<" else right
    with pytest.raises(RuntimeError, match="ValueError: negative shift count"):
        run_compiled(function, 5, -1)


def test_multiply_overflow(run_compiled):
    def multiply(a, b):
        return a * b

    assert run_compiled(multiply, 2**40, 2**40) == 2**80


@pytest.mark.parametrize(
    "a, b, expected", [(1.0, 2.0, True), (2.0, 1.0, False), (1.0, 1.0, False)]
)
def test_compare_floats(run_compiled, a, b, expected):
    def less_than(a, b):
        return a < b

    assert run_compiled(less_than, a, b) == expected


@pytest.mark.parametrize("n, expected", [(3, 4.5), (-1, 0.5), (0, 1.5)])
def test_int_plus_float(run_compiled, n, expected):
    # C converts -1 to -1.0, which can also mean an exception
    def add(n):
        return n + 1.5

    assert run_compiled(add, n) == expected


# a word past 53 bits rounds to the nearest double, and a tie to the even
# one, as PyLong_AsDouble rounds it; doubles near 2**60 are 256 apart
def test_word_to_float_rounds_to_nearest(run_compiled):
    def to_float():
        x = 1
        for _ in range(60):
            x = x + x
        return [
            int(x + 200 + 0.0) - x,
            int(x - 200 + 0.0) - x,
            int(x + 128 + 0.0) - x,
            int(x + 384 + 0.0) - x,
        ]

    assert run_compiled(to_float) == [256, -256, 0, 512]


def test_float_with_words(run_compiled):
    def mixed(n):
        t = 0.0
        for i in range(n):
            t = t + i * i * 0.5 - i / 4
        return t

    assert run_compiled(mixed, 10) == 131.25


def test_int_too_large_for_float(run_compiled):
    def add(n):
        return n + 1.5

    with pytest.raises(RuntimeError, match="OverflowError: int too large"):
        run_compiled(add, 10**400)
