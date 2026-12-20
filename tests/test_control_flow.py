import pytest


@pytest.mark.parametrize("n, expected", [(-5, -1), (0, 0), (5, 1)])
def test_if(run_compiled, n, expected):
    def sign(n):
        if n < 0:
            return -1
        elif n == 0:
            return 0
        return 1

    assert run_compiled(sign, n) == expected


@pytest.mark.parametrize("n", [0, 100000])
def test_while_loop(run_compiled, n):
    def count(n):
        i = 0
        while i < n:
            i = i + 1
        return i

    assert run_compiled(count, n) == n


@pytest.mark.parametrize(
    "items, expected",
    [
        ([1, 2, 3], 6),
        ((1, 2), 3),
        (range(10), 45),
    ],
)
def test_for_loop(run_compiled, items, expected):
    def total(items):
        t = 0
        for item in items:
            t = t + item
        return t

    assert run_compiled(total, items) == expected


def test_nested_for_loop(run_compiled):
    def count_pairs(first, second):
        pairs = 0
        for a in first:
            for b in second:
                pairs = pairs + 1
        return pairs

    assert run_compiled(count_pairs, [1, 2, 3], (4, 5)) == 6


@pytest.mark.parametrize("items, expected", [([1, 5, 2], 5), ([1, 2], None)])
def test_return_from_for_loop(run_compiled, items, expected):
    def first_above_3(items):
        for item in items:
            if item > 3:
                return item

    assert run_compiled(first_above_3, items) == expected


@pytest.mark.parametrize("items, expected", [([1, 5, 2], "found"), ([1, 2], "none")])
def test_for_else(run_compiled, items, expected):
    def find_5(items):
        for item in items:
            if item == 5:
                result = "found"
                break
        else:
            result = "none"
        return result

    assert run_compiled(find_5, items) == expected


def test_list_grows_in_for_loop(run_compiled):
    def double(n):
        items = [n]
        for item in items:
            if item < 100:
                items += [item * 2]
        return items

    assert run_compiled(double, 30) == [30, 60, 120]


def test_for_loop_over_non_iterable(run_compiled):
    def loop(items):
        for item in items:
            pass

    with pytest.raises(RuntimeError, match="'int' object is not iterable"):
        run_compiled(loop, 5)


@pytest.mark.parametrize(
    "start, stop, step, expected",
    [
        (0, 5, 1, [0, 1, 2, 3, 4]),
        (0, 10, 3, [0, 3, 6, 9]),
        (3, 0, -1, [3, 2, 1]),
        (5, 0, 1, []),
    ],
)
@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_range(run_compiled, start, stop, step, expected):
    def make_list(start, stop, step):
        result = []
        for i in range(start, stop, step):
            result = result + [i]
        return result

    assert run_compiled(make_list, start, stop, step) == expected


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_nested_range(run_compiled):
    def count(n):
        total = 0
        for i in range(n):
            for j in range(i):
                total = total + 1
        return total

    assert run_compiled(count, 6) == 15
