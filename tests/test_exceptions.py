import os

import pytest

TRACE = os.environ.get("LEJIT_DEV_TRACE") == "1"


def test_exception(run_compiled):
    def add(a, b):
        return a + b

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(add, 1, "b")


def test_finally(run_compiled):
    def add(a, b):
        try:
            a = a + b
        finally:
            b = 0
        return a + b

    assert run_compiled(add, 1, 2) == 3


@pytest.mark.xfail(TRACE, strict=True, reason="fails an assertion in vcompiler.c")
def test_finally_with_exception(run_compiled):
    def add(a, b):
        try:
            a = a + b
        finally:
            b = 0
        return a + b

    with pytest.raises(RuntimeError, match="TypeError"):
        run_compiled(add, 1, "b")


def test_except(run_compiled):
    def add(a, b):
        try:
            return a + b
        except TypeError:
            return None

    assert run_compiled(add, 1, 2) == 3


@pytest.mark.xfail(strict=True, reason="crashes in cimpl_set_exc_info")
def test_except_with_exception(run_compiled):
    def add(a, b):
        try:
            return a + b
        except TypeError:
            return None

    assert run_compiled(add, 1, "b") is None
