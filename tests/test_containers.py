import subprocess
import sys

import pytest


def test_dict(run_compiled):
    def make_dict(a, b):
        return {a: 1, b: 2}

    assert run_compiled(make_dict, "x", "y") == {"x": 1, "y": 2}


def test_dict_with_repeated_key(run_compiled):
    def make_dict(a, b):
        return {a: 1, b: 2}

    assert run_compiled(make_dict, "x", "x") == {"x": 2}


def test_dict_with_unhashable_key(run_compiled):
    def make_dict(key):
        return {key: 1}

    with pytest.raises(RuntimeError, match="unhashable"):
        run_compiled(make_dict, [])


def test_tuple(run_compiled):
    def make_tuple(a, b):
        c = a + b
        return (a, c, 7, b)

    assert run_compiled(make_tuple, 1, 2) == (1, 3, 7, 2)


def test_long_tuple(run_compiled):
    # more items than there are registers, so some are on the stack
    def make_tuple(a):
        b = a + 1
        c = b + 1
        d = c + 1
        e = d + 1
        f = e + 1
        g = f + 1
        h = g + 1
        i = h + 1
        j = i + 1
        k = j + 1
        m = k + 1
        return (a, b, c, d, e, f, 99, g, h, i, j, k, m)

    expected = (1, 2, 3, 4, 5, 6, 99, 7, 8, 9, 10, 11, 12)
    assert run_compiled(make_tuple, 1) == expected


def test_tuple_tracked_only_if_it_can_be_in_a_cycle():
    # as in CPython, the garbage collector only tracks a tuple if one of its
    # items could be part of a cycle
    script = """
import gc
import lejit

def make_tuples(a):
    return (a, a + 1), (a, [a])

for _ in range(2):
    untracked, has_a_list = make_tuples(1)
assert lejit.is_compiled(make_tuples)
assert not gc.is_tracked(untracked)
assert gc.is_tracked(has_a_list)
"""
    process = subprocess.run(
        [sys.executable, "-c", script], capture_output=True, text=True, timeout=30
    )
    assert process.returncode == 0, process.stderr
