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
