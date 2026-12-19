import ast
import inspect
import subprocess
import sys
import textwrap

import pytest

SCRIPT = """
{source}

import lejit

try:
    for _ in range(3):  # later calls reuse the compiled code
        result = {name}{args}
finally:
    if {name}.__code__ not in lejit.co_to_entry_point:
        raise SystemExit('not compiled')
print(repr(result))
"""


@pytest.fixture
def run_compiled():
    return _run_compiled


def _run_compiled(func, *args, uses=()):
    """Run func with LeJIT in a new Python process and return its result.

    Raises RuntimeError with the traceback if the process fails.

    uses lists any other functions and classes that func needs.
    """
    source = "\n".join(textwrap.dedent(inspect.getsource(x)) for x in [*uses, func])
    script = SCRIPT.format(source=source, name=func.__name__, args=args)
    process = subprocess.run(
        [sys.executable, "-c", script],
        timeout=30,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        universal_newlines=True,
    )
    if process.returncode != 0:
        raise RuntimeError(f"exit status {process.returncode}\n{process.stderr}")
    return ast.literal_eval(process.stdout)
