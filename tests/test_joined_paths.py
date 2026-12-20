"""Two paths through a function can share the code that follows them."""

import subprocess
import sys

SCRIPT = """
import lejit

def choose(a, b, c):
    if c > 0:
        pass
    a = a if b else b
    if a:
        return a
    return b

assert choose(5, 3, 1) == 5
assert choose(5, 0, 1) == 0  # a and b are now the same value
assert lejit.is_compiled(choose)
"""


def test_variables_become_the_same():
    command = [sys.executable, "-c", SCRIPT]
    process = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert process.returncode == 0, process.stderr
