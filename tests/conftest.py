import ast
import ctypes
import importlib.util
import inspect
import subprocess
import sys
import textwrap

import pytest
from setuptools import Distribution, Extension
from setuptools.command.build_ext import build_ext

SCRIPT = """
{source}

import lejit

try:
    # the first call compiles, and later calls reuse the compiled code
    results = [repr({name}{args}) for _ in range(3)]
finally:
    if not lejit.is_compiled({name}):
        raise SystemExit('not compiled')
if len(set(results)) > 1:
    raise SystemExit(f'calls differ: {{results}}')
print(results[-1])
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


@pytest.fixture(scope="module")
def compile_c(tmp_path_factory):
    """Compile C code that uses LeJIT's headers, and load it with ctypes."""

    def compile_and_load(source):
        directory = tmp_path_factory.mktemp("compiled")
        (directory / "test.c").write_text(source)
        extension = Extension(
            "test",
            [str(directory / "test.c")],
            include_dirs=["src", "src/x64"],
            define_macros=[("LE_TRACE", 0), ("ALL_CHECKS", 0)],
        )
        # setuptools knows how to use the compiler on each system
        build = build_ext(Distribution({"ext_modules": [extension]}))
        build.build_lib = build.build_temp = str(directory)
        build.ensure_finalized()
        build.run()
        return ctypes.PyDLL(build.get_outputs()[0])

    return compile_and_load


@pytest.fixture(scope="session")
def lejit_testing():
    """The functions in src/testing.c."""
    # loading LeJIT without importing it doesn't turn it on
    library = ctypes.PyDLL(importlib.util.find_spec("lejit").origin)
    library.test_init()
    return library
