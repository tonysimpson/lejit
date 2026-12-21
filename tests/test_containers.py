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


def test_dict_lookup(run_compiled):
    def lookup(key):
        return {"x": 1, 2: "two"}[key]

    assert run_compiled(lookup, "x") == 1
    assert run_compiled(lookup, 2.0) == "two"


def test_dict_lookup_missing(run_compiled):
    def lookup(key):
        try:
            return {"x": 1}[key]
        except KeyError as error:
            return "missing", error.args

    assert run_compiled(lookup, "y") == ("missing", ("y",))
    # a tuple is wrapped, so that KeyError shows it as one key
    assert run_compiled(lookup, (1, 2)) == ("missing", ((1, 2),))


def missing_in_inner(key):
    table = {"x": 1}
    return table[key]


def test_dict_lookup_missing_leaves(run_compiled):
    # the KeyError leaves the function, showing where it was raised
    def lookup(key):
        try:
            missing_in_inner(key)
        except KeyError as error:
            tb = error.__traceback__
            while tb.tb_next is not None:
                tb = tb.tb_next
            code = tb.tb_frame.f_code
            return error.args, code.co_name, tb.tb_lineno - code.co_firstlineno

    assert run_compiled(lookup, "y", uses=[missing_in_inner]) == (
        ("y",),
        "missing_in_inner",
        2,
    )


def test_dict_lookup_missing_while_handling(run_compiled):
    # raised in a handler, the KeyError has the exception handled there as
    # its context
    def lookup(key):
        try:
            raise ValueError("first")
        except ValueError:
            try:
                return {"x": 1}[key]
            except KeyError as error:
                return repr(error.__context__)

    assert run_compiled(lookup, "y") == "ValueError('first')"


def test_dict_lookup_unhashable(run_compiled):
    def lookup(key):
        return {"x": 1}[key]

    with pytest.raises(RuntimeError, match="unhashable"):
        run_compiled(lookup, [])


def test_dict_lookup_comparison_fails():
    # comparing the keys raises, which isn't a missing key
    run("""
class Key:
    def __hash__(self):
        return 1

    def __eq__(self, other):
        raise ValueError("no comparing")

def lookup(table, key):
    try:
        return table[key]
    except ValueError as error:
        return str(error)

for _ in range(2):
    assert lookup({Key(): 1}, Key()) == "no comparing"
assert lejit.is_compiled(lookup)
""")


def test_dict_subclass_lookup():
    # a subclass can have __missing__
    run("""
import collections

class Default(dict):
    def __missing__(self, key):
        return key * 2

def lookup(table, key):
    return table[key]

for _ in range(2):
    assert lookup(Default(), 3) == 6
    counts = collections.defaultdict(int)
    assert lookup(counts, "new") == 0
    assert counts == {"new": 0}
assert lejit.is_compiled(lookup)
""")


def run(script):
    process = subprocess.run(
        [sys.executable, "-c", "import lejit\n" + script],
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert process.returncode == 0, process.stderr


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


def test_index_too_big_for_a_sequence(run_compiled):
    # an index that doesn't fit a C ssize_t is an IndexError, as CPython's
    # PyNumber_AsSsize_t(index, PyExc_IndexError) gives
    def too_big():
        found = []
        for items in ([1, 2], (1, 2), "ab"):
            try:
                found.append(items[10**30])
            except IndexError as error:
                found.append(str(error))
        try:
            [1, 2][10**30] = 0
        except IndexError as error:
            found.append(str(error))
        return found

    message = "cannot fit 'int' into an index-sized integer"
    assert run_compiled(too_big) == [message] * 4
