import pytest


def test_keyword_only_argument(run_compiled):
    def add(a, *, b=2):
        return a + b

    with pytest.raises(RuntimeError, match="not compiled"):
        run_compiled(add, 1)


def test_creating_a_closure(run_compiled):
    def make_adder(x):
        def add_x(a):
            return a + x

        return add_x

    with pytest.raises(RuntimeError, match="not compiled"):
        run_compiled(make_adder, 5)


@pytest.mark.xfail(strict=True, reason="not compiled on 3.15 yet")
def test_closure(run_compiled):
    def make_adder(x):
        def add_x(a):
            return a + x

        return add_x

    def is_closure_compiled():
        add_x = make_adder(5)
        list(map(add_x, [1]))  # LeJIT only records functions called from C
        return add_x.__code__ in lejit.co_to_entry_point

    assert run_compiled(is_closure_compiled, uses=[make_adder]) is False
