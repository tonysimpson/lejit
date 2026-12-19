"""Builds the C extension, pyproject.toml has everything else."""
import os
import platform
import sys
import sysconfig
from glob import glob

from setuptools import Extension, setup

if not sys.platform.startswith("linux") or platform.machine() != "x86_64":
    sys.exit("LeJIT only supports x86-64 Linux")
if sysconfig.get_config_var("Py_GIL_DISABLED"):
    sys.exit("LeJIT doesn't support free-threaded Python")

# LEJIT_DEV_TRACE=1 builds with debugger trace points and extra checks
TRACE = os.environ.get("LEJIT_DEV_TRACE") == "1"

compile_args = [
    "-Wall",
    "-Werror",
    # pyenv turns these errors into warnings, which -Werror doesn't undo
    "-Werror=implicit-function-declaration",
    "-Werror=incompatible-pointer-types",
    "-Werror=int-conversion",
]
if TRACE:
    compile_args += ["-O0", "-g3", "-fno-stack-protector"]
else:
    compile_args += ["-O3"]

setup(
    ext_modules=[
        Extension(
            name="lejit",
            sources=sorted(glob("src/**/*.c", recursive=True)),
            depends=["setup.py"] + sorted(glob("src/**/*.h", recursive=True)),
            include_dirs=["src/x64"],
            define_macros=[("LE_TRACE", int(TRACE)), ("ALL_CHECKS", int(TRACE))],
            libraries=["ffi"],
            extra_compile_args=compile_args,
        )
    ],
)
