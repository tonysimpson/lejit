import subprocess
import sys

import pytest


def test_keyword_only_argument(run_compiled):
    def add(a, *, b=2):
        return a + b

    with pytest.raises(RuntimeError, match="not compiled"):
        run_compiled(add, 1)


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


def test_code_too_big_to_snapshot_stays_in_ceval():
    # 1000 locals times about 2000 instructions is past the limit
    script = """
import lejit
names = [f"a{i}" for i in range(1000)]
exec("def add(" + ", ".join(names) + "):\\n    return " + " + ".join(names))
for _ in range(3):
    total = add(*range(1000))
assert not lejit.is_compiled(add)
assert total == 499500, total
"""
    command = [sys.executable, "-c", script]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
