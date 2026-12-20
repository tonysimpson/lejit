import pytest


def test_swap(run_compiled):
    def swap(a, b):
        a, b = b, a
        return a, b

    assert run_compiled(swap, 1, 2) == (2, 1)


def test_replace_argument(run_compiled):
    def replace(a, b):
        c = a
        a = b
        return a, c

    assert run_compiled(replace, 1, 2) == (2, 1)


def test_deleted_local(run_compiled):
    def use_deleted(a):
        del a
        return a

    with pytest.raises(RuntimeError, match="UnboundLocalError"):
        run_compiled(use_deleted, 1)


def test_constants(run_compiled):
    def constants():
        return None, True, False, "", -1, 0, 1000, 2.5

    assert run_compiled(constants) == (None, True, False, "", -1, 0, 1000, 2.5)


def test_return_none(run_compiled):
    def do_nothing():
        pass

    assert run_compiled(do_nothing) is None


def test_many_arguments(run_compiled):
    def reverse(a, b, c, d, e, f, g, h, i, *args, **kwargs):
        return kwargs, args, i, h, g, f, e, d, c, b, a

    expected = ({}, (10, 11), 9, 8, 7, 6, 5, 4, 3, 2, 1)
    assert run_compiled(reverse, *range(1, 12)) == expected
