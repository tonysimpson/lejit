import subprocess
import sys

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
        return lejit.is_compiled(add_x)

    assert run_compiled(is_closure_compiled, uses=[make_adder]) is False


def test_raise_in_a_generator_started_before_lejit():
    script = """
def numbers():
    try:
        yield 1
    except KeyError:
        yield 2

generator = numbers()
next(generator)
import lejit
assert generator.throw(KeyError) == 2
"""
    command = [sys.executable, "-c", script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
