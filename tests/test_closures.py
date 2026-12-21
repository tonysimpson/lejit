"""Inner functions that share variables with the function around them."""

import subprocess
import sys

import pytest


def check(script):
    process = subprocess.run(
        [sys.executable, "-c", "import lejit\n" + script],
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert process.returncode == 0, process.stderr


def test_closure(run_compiled):
    def make_adder(x):
        def add_x(a):
            return a + x

        return add_x

    def add_with_closure(a):
        return make_adder(5)(a)

    assert run_compiled(add_with_closure, 1, uses=[make_adder]) == 6


def test_both_functions_compile():
    check("""
def make_adder(x):
    def add_x(a):
        return a + x
    return add_x

add_x = make_adder(5)
for _ in range(2):
    assert add_x(1) == 6
assert lejit.is_compiled(make_adder)
assert lejit.is_compiled(add_x)
""")


def test_nonlocal(run_compiled):
    def count_up(times):
        count = 0

        def step(by):
            nonlocal count
            count = count + by

        for i in range(times):
            step(i)
        return count

    assert run_compiled(count_up, 5) == 10


def test_cell_changed_by_a_call(run_compiled):
    # the outer function reads the cell again after each call
    def read_around_a_call():
        value = 1

        def change():
            nonlocal value
            value = 2

        before = value
        change()
        return before, value

    assert run_compiled(read_around_a_call) == (1, 2)


def test_nested_closures(run_compiled):
    def outer(a):
        def middle(b):
            def inner(c):
                return a + b + c

            return inner

        return middle(10)(100)

    assert run_compiled(outer, 1) == 111


def test_functions_made_in_a_loop_share_the_cell(run_compiled):
    def make_all():
        made = []
        for i in range(3):

            def get():
                return i

            made.append(get)
        return made[0](), made[1](), made[2]()

    assert run_compiled(make_all) == (2, 2, 2)


def test_free_variable_not_yet_bound(run_compiled):
    def too_early():
        def inner():
            return later

        result = inner()
        later = 1
        return result

    with pytest.raises(RuntimeError, match="cannot access free variable 'later'"):
        run_compiled(too_early)


def test_deleted_cell(run_compiled):
    def delete_then_read():
        value = 1

        def read():
            return value

        del value
        return read()

    with pytest.raises(RuntimeError, match="cannot access free variable 'value'"):
        run_compiled(delete_then_read)


def test_cells_in_locals():
    check("""
def outer(a):
    b = a + 1
    def inner():
        return a + b
    return locals()

for _ in range(2):
    names = outer(1)
assert lejit.is_compiled(outer)
assert names["a"] == 1 and names["b"] == 2, names
""")
