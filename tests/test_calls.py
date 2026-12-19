import os

import pytest

TRACE = os.environ.get("LEJIT_DEV_TRACE") == "1"


def test_call(run_compiled):
    def add(a, b):
        return a + b

    def call_add(a):
        return add(a, 5)

    assert run_compiled(call_add, 1, uses=[add]) == 6


def test_call_with_default_argument(run_compiled):
    def add(a, b=10):
        return a + b

    def call_add(a):
        return add(a)

    assert run_compiled(call_add, 1, uses=[add]) == 11


def test_call_with_missing_argument(run_compiled):
    def add(a, b):
        return a + b

    def call_add(a):
        return add(a)

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(call_add, 1, uses=[add])


def test_recursion(run_compiled):
    def fib(n):
        if n < 2:
            return n
        return fib(n - 1) + fib(n - 2)

    assert run_compiled(fib, 15) == 610


def test_call_inner_function(run_compiled):
    def call_inner():
        def add_5(a):
            return a + 5

        return add_5(1)

    assert run_compiled(call_inner) == 6


@pytest.mark.xfail(TRACE, strict=True, reason="fails an assertion in vcompiler.c")
def test_pass_inner_function(run_compiled):
    def map_inner():
        def add_5(a):
            return a + 5

        return list(map(add_5, [1]))

    assert run_compiled(map_inner) == [6]
