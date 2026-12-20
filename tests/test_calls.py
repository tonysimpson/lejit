import pytest


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_call(run_compiled):
    def add(a, b):
        return a + b

    def call_add(a):
        return add(a, 5)

    assert run_compiled(call_add, 1, uses=[add]) == 6


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_call_with_default_argument(run_compiled):
    def add(a, b=10):
        return a + b

    def call_add(a):
        return add(a)

    assert run_compiled(call_add, 1, uses=[add]) == 11


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_call_with_missing_argument(run_compiled):
    def add(a, b):
        return a + b

    def call_add(a):
        return add(a)

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(call_add, 1, uses=[add])


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_recursion(run_compiled):
    def fib(n):
        if n < 2:
            return n
        return fib(n - 1) + fib(n - 2)

    assert run_compiled(fib, 15) == 610


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_call_inner_function(run_compiled):
    def call_inner():
        def add_5(a):
            return a + 5

        return add_5(1)

    assert run_compiled(call_inner) == 6


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_pass_inner_function(run_compiled):
    def map_inner():
        def add_5(a):
            return a + 5

        return list(map(add_5, [1]))

    assert run_compiled(map_inner) == [6]


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_inner_functions_keep_their_defaults(run_compiled):
    def make_function(x):
        def get_default(a=x):
            return a

        return get_default

    def call_functions(count):
        functions = list(map(make_function, range(count)))
        return [function() for function in functions]

    result = run_compiled(call_functions, 100, uses=[make_function])
    assert result == list(range(100))


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_calls_do_not_leak_arguments(run_compiled):
    def do_nothing(x):
        return None

    def count_leaked_references():
        from sys import getrefcount

        x = object()
        before = getrefcount(x)
        list(map(do_nothing, [x] * 100))
        return getrefcount(x) - before

    assert run_compiled(count_leaked_references, uses=[do_nothing]) == 0
